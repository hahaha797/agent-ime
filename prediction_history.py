"""Private local prediction memory backed by a bounded SQLite database."""

from collections import Counter
from contextlib import closing
from hashlib import blake2s
import json
import math
import os
from pathlib import Path
import sqlite3
import stat
import time
import unicodedata


ENTRY_LIMIT = 1000
CONTEXT_LIMIT = 96
LOCK_TIMEOUT = 0.3


def database_path():
    data_home = os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share"
    return Path(data_home).absolute() / "agent-ime" / "prediction-history.sqlite3"


def normalize_pinyin(pinyin):
    pinyin = unicodedata.normalize("NFKC", pinyin).casefold().replace("ü", "v")
    return "".join(char for char in pinyin if char.isalpha())


def normalize_context(context):
    context = unicodedata.normalize("NFKC", context).casefold()
    return "".join(char for char in context if char.isalnum())[-CONTEXT_LIMIT:]


def context_vector(context):
    """Hash short character n-grams into buckets, weighting the latest text twice."""
    features = Counter()
    for size in (2, 3):
        for index in range(len(context) - size + 1):
            gram = context[index:index + size]
            bucket = blake2s(gram.encode("utf-8"), digest_size=3).hexdigest()
            features[bucket] += 1 + (index >= len(context) - 12)
    return features


def similarity(query, stored):
    if not query or not stored:
        return 0.0
    dot = sum(weight * stored.get(key, 0) for key, weight in query.items())
    return dot / math.hypot(*query.values()) / math.hypot(*stored.values())


def ensure_private_file(path, *, create):
    if create:
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    if create:
        flags |= os.O_CREAT
    descriptor = os.open(path, flags, 0o600)
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid():
            raise PermissionError("Unsafe prediction history file")
        if stat.S_IMODE(info.st_mode) != 0o600:
            if not create:
                raise PermissionError("Prediction history file is not private")
            os.fchmod(descriptor, 0o600)
    finally:
        os.close(descriptor)


def remember(pinyin, context, text):
    pinyin = normalize_pinyin(pinyin)
    context = normalize_context(context)
    if not pinyin and not context:
        return
    vector = json.dumps(context_vector(context), separators=(",", ":"))
    path = database_path()
    ensure_private_file(path, create=True)
    with closing(sqlite3.connect(path, timeout=LOCK_TIMEOUT)) as database, database:
        database.execute("PRAGMA secure_delete = ON")
        database.execute("""CREATE TABLE IF NOT EXISTS history (
            id INTEGER PRIMARY KEY,
            pinyin TEXT NOT NULL,
            context TEXT NOT NULL,
            text TEXT NOT NULL,
            vector TEXT NOT NULL,
            frequency INTEGER NOT NULL,
            touched INTEGER NOT NULL,
            UNIQUE (pinyin, context, text)
        )""")
        database.execute("""INSERT INTO history (pinyin, context, text, vector, frequency, touched)
            VALUES (?, ?, ?, ?, 1, ?)
            ON CONFLICT (pinyin, context, text) DO UPDATE SET
                frequency = MIN(frequency + 1, 100000), touched = excluded.touched
            """, (pinyin, context, text, vector, time.time_ns()))
        database.execute("""DELETE FROM history WHERE id IN (
            SELECT id FROM history ORDER BY touched DESC, id DESC LIMIT -1 OFFSET ?
        )""", (ENTRY_LIMIT,))


def best_matches(pinyin, context):
    """Return previously accepted phrases, ranked only among relevant entries."""
    query = normalize_pinyin(pinyin)
    context = normalize_context(context)
    if not query and (pinyin or len(context) < 2):
        return []
    path = database_path()
    try:
        ensure_private_file(path, create=False)
        with closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True,
                                     timeout=LOCK_TIMEOUT)) as database:
            rows = database.execute("""SELECT pinyin, context, text, vector, frequency, touched
                FROM history ORDER BY touched DESC, id DESC LIMIT ?""", (ENTRY_LIMIT,)).fetchall()
    except (OSError, sqlite3.Error):
        return []
    query_vector = context_vector(context)
    scores = {}
    for saved_pinyin, saved_context, text, raw_vector, frequency, touched in rows:
        pinyin_score = 0.0
        if query:
            if saved_pinyin == query:
                pinyin_score = 5.0
            elif len(query) >= 3 and saved_pinyin.startswith(query):
                pinyin_score = 2 + len(query) / len(saved_pinyin)
            else:
                continue
        same_context = bool(context) and saved_context == context
        relatedness = 1.0 if same_context else 0.0
        if query_vector and not same_context:
            try:
                relatedness = similarity(query_vector, json.loads(raw_vector))
            except (ValueError, TypeError, AttributeError, ZeroDivisionError):
                continue
        similar_tail = (
            len(context) >= 4 and relatedness >= 0.56 and saved_context.endswith(context[-3:])
        )
        if not query and not (same_context or similar_tail):
            continue
        if 0 < pinyin_score < 2.5 and not (same_context or similar_tail):
            continue
        rank = (pinyin_score + 2 * relatedness + 0.25 * math.log1p(frequency), touched)
        if text not in scores or rank > scores[text]:
            scores[text] = rank
    return sorted(scores, key=scores.__getitem__, reverse=True)
