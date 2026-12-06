#!/usr/bin/python3
"""Exercise the engine on an isolated IBus bus and a local mock API.

Run after ``make`` using /usr/bin/python3 test_engine.py. No user IBus service,
input-source settings, model credentials, or remote API is used.
"""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape


ROOT = Path(__file__).resolve().parent
ENGINE = Path(os.environ.get("AGENT_IME_TEST_ENGINE", ROOT / "build/agent-ime")).resolve()
RUNTIME = ROOT / "build/runtime/usr"


class EngineTests(unittest.TestCase):
    def run_session(self, scenario):
        self.assertTrue(ENGINE.is_file(), "Build the engine before running integration tests")
        result = subprocess.run(
            ["dbus-run-session", "--", "/usr/bin/python3", str(Path(__file__).resolve()),
             "--session", scenario],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_offline_candidates_and_prediction_disabled_by_default(self):
        self.run_session("disabled")

    def test_prediction_acceptance_cancellation_and_sensitive_fields(self):
        self.run_session("enabled")

    def test_local_correction_candidates_selection_and_cancellation(self):
        self.run_session("correction")

    def test_local_correction_can_be_disabled(self):
        self.run_session("correction-disabled")


def session(scenario):
    with tempfile.TemporaryDirectory(prefix="agent-ime-test-") as directory:
        base = Path(directory)
        for kind in ("config", "data", "cache", "components"):
            (base / kind).mkdir()
        settings = base / "config/agent-ime"
        settings.mkdir()
        if scenario == "enabled":
            (settings / "settings.ini").write_text("[prediction]\nenabled=true\ndelay_ms=250\n")
        elif scenario == "correction-disabled":
            (settings / "settings.ini").write_text("[correction]\nenabled=false\n")

        requests = []
        request_lock = threading.Lock()

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                payload = json.loads(body["messages"][-1]["content"])
                pinyin = payload["pinyin"]
                with request_lock:
                    requests.append(payload)
                # Leave enough time to change composition or focus while a request runs.
                time.sleep(0.8 if pinyin == "nihao" else 0.1)
                predictions = ["你好吗？"] if pinyin == "nihaoma" else [
                    "你好，最近怎么样？", "你好，很高兴认识你。"]
                raw = json.dumps({"choices": [{"message": {
                    "content": json.dumps(predictions, ensure_ascii=False)
                }}]}, ensure_ascii=False).encode()
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                except (BrokenPipeError, ConnectionResetError):
                    pass  # Canceled engine subprocess closes its socket.

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        (settings / "config.json").write_text(json.dumps({
            "base_url": f"http://127.0.0.1:{server.server_port}/v1",
            "model": "local-integration-test", "api_key": "test-key",
            "allow_insecure_http": True,
        }))

        os.environ.update(
            XDG_CONFIG_HOME=str(base / "config"), XDG_DATA_HOME=str(base / "data"),
            XDG_CACHE_HOME=str(base / "cache"),
            IBUS_ADDRESS=f"unix:path={base}/ibus.sock",
            IBUS_COMPONENT_PATH=str(base / "components"),
            AGENT_IME_CONFIG=str(settings / "config.json"),
            AGENT_IME_BACKEND=str(ROOT / "backend.py"),
        )
        if (RUNTIME / "share/rime-data").is_dir():
            os.environ["AGENT_IME_RIME_DATA"] = str(RUNTIME / "share/rime-data")
        if (RUNTIME / "lib/x86_64-linux-gnu").is_dir():
            os.environ["LD_LIBRARY_PATH"] = str(RUNTIME / "lib/x86_64-linux-gnu") + ":" + os.environ.get("LD_LIBRARY_PATH", "")
        for name in ("DISPLAY", "WAYLAND_DISPLAY", "AGENT_IME_API_KEY"):
            os.environ.pop(name, None)

        (base / "components/agent-ime.xml").write_text(f"""<?xml version="1.0"?>
<component><name>org.freedesktop.IBus.AgentIME</name>
<description>Isolated integration test</description><exec>{escape(str(ENGINE))}</exec>
<version>0.1.1</version><author>test</author><license>GPL-3.0-or-later</license>
<engines><engine><name>agent-ime</name><longname>Agent IME Test</longname>
<description>test</description><language>zh_CN</language><layout>default</layout>
</engine></engines></component>""")

        import gi
        gi.require_version("IBus", "1.0")
        gi.require_version("Gtk", "3.0")
        from gi.repository import GLib, IBus, Gtk

        # A headless fallback exercises signals without opening windows on the desktop.
        assert not Gtk.init_check()[0]
        IBus.init()
        log_path = base / "ibus.log"
        with log_path.open("w+") as log:
            daemon = subprocess.Popen([
                "ibus-daemon", "--single", "--panel=disable", "--config=disable",
                "--emoji-extension=disable", "--cache=none",
                f"--address={os.environ['IBUS_ADDRESS']}",
            ], stdout=log, stderr=log)
            bus = None

            def pump(seconds=0.05):
                end = time.monotonic() + seconds
                while time.monotonic() < end:
                    while GLib.MainContext.default().pending():
                        GLib.MainContext.default().iteration(False)
                    time.sleep(0.005)

            def wait_for(predicate, explanation, timeout=12):
                end = time.monotonic() + timeout
                while time.monotonic() < end:
                    pump()
                    if predicate():
                        return
                    if daemon.poll() is not None:
                        raise AssertionError("IBus daemon exited: " + log_path.read_text())
                raise AssertionError(explanation + "\n" + log_path.read_text())

            def request_count():
                with request_lock:
                    return len(requests)

            try:
                wait_for(lambda: (base / "ibus.sock").exists(), "IBus socket did not start")
                bus = IBus.Bus.new()
                assert bus.is_connected(), "Cannot connect to isolated IBus"
                wait_for(lambda: any(x.get_name() == "agent-ime" for x in bus.list_engines()),
                         "Temporary engine component was not discovered")
                context = bus.create_input_context("agent-ime-integration-test")
                context.set_capabilities(int(
                    IBus.Capabilite.PREEDIT_TEXT | IBus.Capabilite.AUXILIARY_TEXT |
                    IBus.Capabilite.LOOKUP_TABLE | IBus.Capabilite.FOCUS |
                    IBus.Capabilite.SURROUNDING_TEXT))
                commits = []
                candidate_pages = []
                latest_lookup = {"visible": False, "candidates": [], "labels": []}
                preedit = {"visible": False, "text": ""}

                def record_lookup(_context, table, visible):
                    candidates = [table.get_candidate(i).get_text()
                                  for i in range(table.get_number_of_candidates())]
                    labels = []
                    for i in range(min(table.get_page_size(), len(candidates))):
                        label = table.get_label(i)
                        labels.append(label.get_text() if label else str(i + 1))
                    latest_lookup.update(visible=visible, candidates=candidates, labels=labels)
                    if visible:
                        candidate_pages.append(candidates)

                def record_preedit(_context, text, _cursor, visible):
                    preedit.update(visible=visible, text=text.get_text())

                context.connect("commit-text", lambda _context, text: commits.append(text.get_text()))
                context.connect("update-lookup-table", record_lookup)
                context.connect("hide-lookup-table", lambda _context:
                                latest_lookup.update(visible=False))
                context.connect("update-preedit-text", record_preedit)
                context.connect("hide-preedit-text", lambda _context:
                                preedit.update(visible=False))
                context.focus_in()
                context.set_engine("agent-ime")
                wait_for(lambda: context.get_engine() and context.get_engine().get_name() == "agent-ime",
                         "Engine did not attach to the test input context")
                context.set_content_type(IBus.InputPurpose.FREE_FORM, 0)
                context.set_cursor_location(20, 20, 1, 20)
                pump(0.2)

                def key(value, modifiers=0):
                    handled = context.process_key_event(value, 0, modifiers)
                    context.process_key_event(value, 0, modifiers | IBus.ModifierType.RELEASE_MASK)
                    pump(0.02)
                    return handled

                def type_pinyin(text):
                    for char in text:
                        assert key(ord(char)), f"Pinyin key {char!r} was not handled"

                def fresh():
                    context.reset()
                    context.set_content_type(IBus.InputPurpose.FREE_FORM, 0)
                    context.focus_in()
                    pump(0.1)

                def correction_options():
                    if not latest_lookup["visible"]:
                        return []
                    return [(i, text) for i, text in enumerate(latest_lookup["candidates"])
                            if "纠错" in text]

                def correction_label(expected):
                    expected_candidate = f"{expected}〔纠错〕"
                    wait_for(lambda: any(text == expected_candidate for _i, text in correction_options()),
                             f"Missing correction {expected!r}: {latest_lookup}")
                    index = next(i for i, text in correction_options() if text == expected_candidate)
                    assert index >= 5, f"Correction displaced normal candidates: {latest_lookup}"
                    assert index < len(latest_lookup["labels"]), latest_lookup
                    digits = re.findall(r"[1-9]", latest_lookup["labels"][index])
                    assert len(digits) == 1, latest_lookup
                    number = int(digits[0])
                    assert number == index + 1 and number <= 9, latest_lookup
                    return ord(str(number))

                if scenario in ("correction", "correction-disabled"):
                    # A correction adds an explicit choice; ordinary Space keeps its meaning.
                    for spelling, expected in (("nihao", "你好"), ("niao", "鸟"),
                                                ("zhongguo", "中国")):
                        fresh()
                        type_pinyin(spelling)
                        assert latest_lookup["visible"], latest_lookup
                        assert latest_lookup["candidates"][0] == expected, latest_lookup
                        before = len(commits)
                        key(IBus.KEY_space)
                        wait_for(lambda: len(commits) > before, f"Space failed for {spelling}")
                        assert commits[before:] == [expected], commits[before:]

                    typos = (("nihap", "你好"), ("nihso", "你好"), ("nihaoo", "你好"),
                             ("zhongguoo", "中国"), ("woainii", "我爱你"))
                    if scenario == "correction-disabled":
                        for spelling, _expected in typos:
                            fresh()
                            type_pinyin(spelling)
                            pump(0.1)
                            assert not correction_options(), latest_lookup
                        assert request_count() == 0, "Disabling correction unexpectedly requested AI"
                        print("PASS: correction can be disabled; normal candidates and Space remain unchanged")
                        return

                    for spelling, expected in typos:
                        fresh()
                        type_pinyin(spelling)
                        label = correction_label(expected)
                        before = len(commits)
                        key(label)
                        wait_for(lambda: len(commits) > before, f"Correction was not committed: {spelling}")
                        assert commits[before:] == [expected], commits[before:]
                        assert not preedit["visible"], f"Correction left composition active: {preedit}"
                        assert not latest_lookup["visible"], latest_lookup
                        # Without resetting, another composition must start from an empty buffer.
                        type_pinyin("nihao")
                        key(IBus.KEY_space)
                        wait_for(lambda: len(commits) > before + 1, "Input after correction was not committed")
                        assert commits[before:] == [expected, "你好"], commits[before:]

                    for mutation in ("backspace", "input-change", "escape", "focus-out"):
                        fresh()
                        type_pinyin("nihaoo")
                        old_label = correction_label("你好")
                        before = len(commits)
                        if mutation == "backspace":
                            key(IBus.KEY_BackSpace)  # nihao now has its ordinary exact match.
                        elif mutation == "input-change":
                            type_pinyin("ma")
                        elif mutation == "escape":
                            key(IBus.KEY_Escape)
                        else:
                            context.focus_out()
                            pump(0.1)
                            context.focus_in()
                            pump(0.1)
                        key(old_label)
                        assert "你好" not in commits[before:], (
                            f"Old correction survived {mutation}: {commits[before:]} {latest_lookup}")

                    for purpose, hints, name in (
                        (IBus.InputPurpose.PASSWORD, 0, "password"),
                        (IBus.InputPurpose.PIN, 0, "PIN"),
                        (IBus.InputPurpose.FREE_FORM, int(IBus.InputHints.PRIVATE), "private"),
                    ):
                        fresh()
                        type_pinyin("nihap")
                        old_label = correction_label("你好")
                        before = len(commits)
                        context.set_content_type(purpose, hints)
                        pump(0.1)
                        assert not latest_lookup["visible"], f"Correction remained visible in {name}"
                        for char in "nihap":
                            key(ord(char))
                        key(old_label)
                        assert not correction_options(), f"Correction shown in {name} field"
                        assert commits[before:] == [], f"Correction committed in {name} field"
                    assert request_count() == 0, "Local correction unexpectedly made an AI request"
                    print("PASS: local typo choices append after normal candidates; digits commit the full corrected text; changes, focus and privacy cancel old choices")
                    return

                type_pinyin("nihao")
                wait_for(lambda: any(any("你好" in x for x in page) for page in candidate_pages),
                         "Offline Rime candidates did not contain 你好")

                if scenario == "disabled":
                    pump(1.2)
                    assert request_count() == 0, "Default settings unexpectedly made an AI request"
                    key(IBus.KEY_space)
                    wait_for(lambda: commits, "Space did not commit the offline candidate")
                    assert commits == ["你好"], commits
                    print("PASS: offline 你好 candidate and Space commit; AI makes no requests by default")
                    return

                wait_for(lambda: request_count() == 1, "Prediction request did not start")
                pump(1.0)
                key(IBus.KEY_Tab)
                wait_for(lambda: commits, "Tab did not accept AI prediction")
                assert commits == ["你好，最近怎么样？"], commits

                # Replace an in-flight composition; the earlier result must not be usable.
                fresh()
                count = request_count()
                type_pinyin("nihao")
                wait_for(lambda: request_count() > count, "Delayed prediction did not start")
                type_pinyin("ma")
                before = list(commits)
                key(IBus.KEY_Tab)
                assert commits == before, "Stale prediction was committed after input changed"
                wait_for(lambda: any(x["pinyin"] == "nihaoma" for x in requests),
                         "Changed composition did not trigger a fresh prediction")
                pump(0.4)
                key(IBus.KEY_Tab)
                wait_for(lambda: len(commits) > len(before), "Fresh prediction was not accepted")
                assert commits[-1] == "你好吗？", commits

                # A completed response after focus leaves must never commit to a new target.
                fresh()
                count = request_count()
                type_pinyin("nihao")
                wait_for(lambda: request_count() > count, "Focus cancellation request did not start")
                before = list(commits)
                context.focus_out()
                pump(1.1)
                assert commits == before, "Focus-out committed a pending prediction"
                context.focus_in()
                pump(0.1)
                key(IBus.KEY_Tab)
                assert commits == before, "Old prediction survived focus-out"

                for purpose, hints, name in (
                    (IBus.InputPurpose.PASSWORD, 0, "password"),
                    (IBus.InputPurpose.PIN, 0, "PIN"),
                    (IBus.InputPurpose.FREE_FORM, int(IBus.InputHints.PRIVATE), "private"),
                    (IBus.InputPurpose.TERMINAL, 0, "terminal"),
                ):
                    fresh()
                    context.set_content_type(purpose, hints)
                    pump(0.1)
                    count = request_count()
                    before = list(commits)
                    for char in "nihao":
                        key(ord(char))
                    pump(0.6)
                    assert request_count() == count, f"AI requested data from {name} field"
                    if purpose == IBus.InputPurpose.TERMINAL:
                        key(IBus.KEY_space)
                        wait_for(lambda: len(commits) > len(before), "Terminal offline input stopped working")
                        assert commits[-1] == "你好", commits
                    else:
                        assert commits == before, f"Private {name} field committed text"
                print("PASS: Tab accepts AI; changed input and focus-out cancel stale results; sensitive fields stay offline")
            finally:
                if bus and bus.is_connected():
                    bus.exit(False)
                daemon.terminate()
                try:
                    daemon.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
                server.shutdown()
                server.server_close()


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--session":
        session(sys.argv[2])
    else:
        unittest.main()
