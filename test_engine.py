#!/usr/bin/python3
"""Exercise the engine on an isolated IBus bus and a local mock API.

Run after ``make`` using /usr/bin/python3 test_engine.py. No user IBus service,
input-source settings, model credentials, or remote API is used.
"""

import json
import os
from pathlib import Path
import re
import shlex
import stat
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
LONG_PINYIN = "nihao" * 52
LONG_PREDICTION = "你好" * 48 + "，这是完整的长输入预测。"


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

    def test_prediction_continues_after_tab_and_learns_committed_text(self):
        self.run_session("personalized")

    def test_prediction_handles_long_pinyin_and_empty_rime_candidates(self):
        self.run_session("long-input")

    def test_prediction_retries_rime_duplicates_and_shows_novel_candidate(self):
        self.run_session("duplicate-model")

    def test_capture_shortcuts_only_launch_once_and_do_not_share_model_settings(self):
        self.run_session("capture-shortcuts")

    def test_local_correction_candidates_selection_and_cancellation(self):
        self.run_session("correction")

    def test_local_correction_can_be_disabled(self):
        self.run_session("correction-disabled")

    def test_english_mode_switching_passthrough_and_shift_guards(self):
        self.run_session("english")

    def test_english_mode_can_be_selected_at_startup(self):
        self.run_session("english-startup")


def session(scenario):
    with tempfile.TemporaryDirectory(prefix="agent-ime-test-") as directory:
        base = Path(directory)
        for kind in ("config", "data", "cache", "components"):
            (base / kind).mkdir()
        settings = base / "config/agent-ime"
        settings.mkdir()
        if scenario in ("enabled", "personalized", "long-input", "duplicate-model", "english"):
            (settings / "settings.ini").write_text("[prediction]\nenabled=true\ndelay_ms=250\n")
        elif scenario == "english-startup":
            (settings / "settings.ini").write_text(
                "[input]\nmode=english\n\n[prediction]\nenabled=true\ndelay_ms=250\n")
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
                    first_pinyin = not any(item["pinyin"] == pinyin for item in requests)
                    requests.append(payload)
                # Leave enough time to change composition or focus while a request runs.
                if scenario == "personalized" and not pinyin:
                    time.sleep(0.35)
                else:
                    time.sleep(0.8 if pinyin == "nihao" else 0.1)
                if scenario == "long-input":
                    predictions = [LONG_PREDICTION] if pinyin == LONG_PINYIN else ["试试这样输入。"]
                elif scenario == "duplicate-model":
                    predictions = payload["candidates"][:2] if pinyin and first_pinyin else ["你好呀，今天方便聊聊吗？"]
                elif scenario == "personalized":
                    if not pinyin:
                        predictions = ["交付时间。"] if payload["context"].endswith("确认一下") else ["请明天回复。"]
                    elif pinyin == "nihao" and first_pinyin:
                        predictions = ["你好，我想确认一下"]
                    else:
                        predictions = ["你好，模型的另一条建议"]
                else:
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
        if not os.environ.get("AGENT_IME_TEST_DISPLAY"):
            os.environ["GDK_BACKEND"] = "x11"
        if (RUNTIME / "share/rime-data").is_dir():
            os.environ["AGENT_IME_RIME_DATA"] = str(RUNTIME / "share/rime-data")
        if (RUNTIME / "lib/x86_64-linux-gnu").is_dir():
            os.environ["LD_LIBRARY_PATH"] = str(RUNTIME / "lib/x86_64-linux-gnu") + ":" + os.environ.get("LD_LIBRARY_PATH", "")
        for name in (("AGENT_IME_API_KEY",) if os.environ.get("AGENT_IME_TEST_DISPLAY")
                     else ("DISPLAY", "WAYLAND_DISPLAY", "AGENT_IME_API_KEY")):
            os.environ.pop(name, None)

        capture_log = base / "capture.jsonl"
        if scenario == "capture-shortcuts":
            helper = base / "capture.py"
            helper.write_text(
                "import json, os, sys\n"
                f"with open({str(capture_log)!r}, 'a', encoding='utf-8') as log:\n"
                "    log.write(json.dumps([sys.argv[1], 'AGENT_IME_API_KEY' in os.environ, "
                "'AGENT_IME_CONFIG' in os.environ]) + '\\n')\n",
                encoding="utf-8",
            )
            os.environ["AGENT_IME_CAPTURE"] = str(helper)
            os.environ["AGENT_IME_API_KEY"] = "not-a-real-key"

        # Recent IBus may launch engines through systemd without the test environment.
        engine_env = {name: value for name, value in os.environ.items()
                      if name.startswith(("IBUS_", "XDG_", "AGENT_IME_")) or
                      name in ("DISPLAY", "WAYLAND_DISPLAY", "GDK_BACKEND", "LD_LIBRARY_PATH")}
        engine_command = shlex.join(["/usr/bin/env", *[f"{k}={v}" for k, v in engine_env.items()], str(ENGINE)])
        (base / "components/agent-ime.xml").write_text(f"""<?xml version="1.0"?>
<component><name>org.freedesktop.IBus.AgentIME</name>
<description>Isolated integration test</description><exec>{escape(engine_command)}</exec>
<version>0.1.1</version><author>test</author><license>GPL-3.0-or-later</license>
<engines><engine><name>agent-ime</name><longname>Agent IME Test</longname>
<description>test</description><language>zh_CN</language><layout>default</layout>
</engine></engines></component>""")

        import gi
        gi.require_version("IBus", "1.0")
        gi.require_version("Gtk", "3.0")
        from gi.repository import Gio, GLib, IBus, Gtk

        # A headless fallback exercises signals without opening windows on the desktop.
        assert Gtk.init_check()[0] == bool(os.environ.get("AGENT_IME_TEST_DISPLAY"))
        IBus.init()
        log_path = base / "ibus.log"
        with log_path.open("w+") as log:
            daemon = subprocess.Popen([
                "ibus-daemon", "--single", "--panel=disable", "--config=disable",
                "--emoji-extension=disable", "--cache=none",
                f"--address={os.environ['IBUS_ADDRESS']}",
            ], stdout=log, stderr=log)
            bus = None
            engine_process = None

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
                engine_process = subprocess.Popen([str(ENGINE), "--register"], stdout=log, stderr=log)
                pump(0.5)
                context = bus.create_input_context("agent-ime-integration-test")
                context.set_capabilities(int(
                    IBus.Capabilite.PREEDIT_TEXT | IBus.Capabilite.AUXILIARY_TEXT |
                    IBus.Capabilite.LOOKUP_TABLE | IBus.Capabilite.FOCUS |
                    IBus.Capabilite.SURROUNDING_TEXT))
                commits = []
                candidate_pages = []
                latest_lookup = {"visible": False, "candidates": [], "labels": []}
                preedit = {"visible": False, "text": ""}
                auxiliary = {"visible": False, "text": ""}
                mode_property = {"label": "", "symbol": ""}
                mode_updates = []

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

                def record_property(_context, prop):
                    if prop.get_key() == "InputMode":
                        label, symbol = prop.get_label(), prop.get_symbol()
                        mode_property.update(label=label.get_text() if label else "",
                                             symbol=symbol.get_text() if symbol else "")
                        mode_updates.append(dict(mode_property))

                def record_properties(_context, properties):
                    index = 0
                    while properties.get(index) is not None:
                        record_property(_context, properties.get(index))
                        index += 1

                context.connect("commit-text", lambda _context, text: commits.append(text.get_text()))
                context.connect("update-lookup-table", record_lookup)
                context.connect("hide-lookup-table", lambda _context:
                                latest_lookup.update(visible=False))
                context.connect("update-preedit-text", record_preedit)
                context.connect("hide-preedit-text", lambda _context:
                                preedit.update(visible=False))
                context.connect("update-auxiliary-text", lambda _context, text, visible:
                                auxiliary.update(visible=visible, text=text.get_text()))
                context.connect("hide-auxiliary-text", lambda _context:
                                auxiliary.update(visible=False))
                context.connect("register-properties", record_properties)
                context.connect("update-property", record_property)
                if scenario in ("english", "english-startup"):
                    # IBus routes property notifications to its panel; a headless
                    # InputContext does not necessarily receive those signals.
                    # Observe the engine's public D-Bus property signals directly.
                    def engine_property_signal(_connection, _sender, _path, _interface,
                                               signal, parameters, *_unused):
                        serialized = parameters.get_child_value(0)
                        if serialized.get_type_string() == "v":
                            serialized = serialized.get_variant()
                        value = IBus.Serializable.deserialize_object(serialized)
                        if signal == "RegisterProperties":
                            record_properties(context, value)
                        else:
                            record_property(context, value)

                    for signal in ("RegisterProperties", "UpdateProperty"):
                        bus.get_connection().signal_subscribe(
                            "org.freedesktop.IBus.AgentIME", "org.freedesktop.IBus.Engine",
                            signal, None, None, Gio.DBusSignalFlags.NONE, engine_property_signal,
                        )
                context.focus_in()
                bus.set_global_engine("agent-ime")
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

                if scenario in ("english", "english-startup"):
                    shift = IBus.ModifierType.SHIFT_MASK
                    release = IBus.ModifierType.RELEASE_MASK
                    control = IBus.ModifierType.CONTROL_MASK

                    def current_mode():
                        return mode_property["symbol"] or mode_property["label"]

                    def expect_mode(expected):
                        wait_for(lambda: current_mode() == expected,
                                 f"InputMode property did not become {expected!r}: {mode_property}")

                    def shift_tap(which=IBus.KEY_Shift_L):
                        context.process_key_event(which, 0, 0)
                        pump(0.02)
                        context.process_key_event(which, 0, shift | release)
                        pump(0.05)

                    def set_mode(expected):
                        if current_mode() != expected:
                            key(IBus.KEY_space, control)
                        expect_mode(expected)

                    def native_text(text):
                        for char in text:
                            value = {"\t": IBus.KEY_Tab, "\n": IBus.KEY_Return}.get(char, ord(char))
                            modifiers = shift if char.isupper() else 0
                            before = len(commits)
                            handled = key(value, modifiers)
                            emitted = commits[before:]
                            if handled:
                                assert emitted == [char], f"English key {char!r} was swallowed or changed: {emitted}"
                            else:
                                assert not emitted, f"English key {char!r} was both passed and committed: {emitted}"
                            assert current_mode() == "EN", mode_property
                            assert not latest_lookup["visible"], latest_lookup
                            assert not preedit["visible"], preedit

                    expect_mode("EN" if scenario == "english-startup" else "中")
                    if scenario == "english-startup":
                        native_text("Hello, nihao! 123\t\n")
                        pump(0.4)
                        assert request_count() == 0, "English startup made a Chinese AI request"
                        set_mode("中")
                        before = len(commits)
                        type_pinyin("nihao")
                        key(IBus.KEY_space)
                        wait_for(lambda: len(commits) > before, "Chinese input did not resume from English startup")
                        assert commits[before:] == ["你好"], commits[before:]
                        print("PASS: configured English startup passes native text and switches back to Chinese")
                        return

                    shift_tap()
                    expect_mode("EN")
                    native_text("Hello, World! 123; nihap nihaoo?'\t\n")
                    pump(0.4)
                    assert request_count() == 0, "English typing requested Chinese predictions"
                    assert not correction_options(), latest_lookup

                    # A real Shift+A chord types a capital, rather than toggling language.
                    context.process_key_event(IBus.KEY_Shift_L, 0, 0)
                    native_text("A")
                    context.process_key_event(IBus.KEY_Shift_L, 0, shift | release)
                    pump(0.05)
                    expect_mode("EN")
                    shift_tap(IBus.KEY_Shift_R)
                    expect_mode("中")
                    before = len(commits)
                    type_pinyin("nihao")
                    key(IBus.KEY_space)
                    wait_for(lambda: len(commits) > before, "Chinese Space input did not resume")
                    assert commits[before:] == ["你好"], commits[before:]
                    key(IBus.KEY_space, control)
                    expect_mode("EN")

                    # Repeat presses and a duplicate release may produce at most one toggle.
                    for held in (False, True):
                        set_mode("EN")
                        before_updates = len(mode_updates)
                        context.process_key_event(IBus.KEY_Shift_L, 0, 0)
                        if held:
                            pump(0.7)
                        else:
                            context.process_key_event(IBus.KEY_Shift_L, 0, shift)
                            context.process_key_event(IBus.KEY_Shift_L, 0, shift)
                        context.process_key_event(IBus.KEY_Shift_L, 0, shift | release)
                        pump(0.05)
                        after_first_release = current_mode()
                        assert after_first_release == ("EN" if held else "中"), (
                            f"Shift hold/repeat did not follow the tap rule: held={held}, {mode_property}")
                        context.process_key_event(IBus.KEY_Shift_L, 0, shift | release)
                        pump(0.05)
                        assert current_mode() == after_first_release, "Repeated Shift release toggled twice"
                        previous, changes = "EN", []
                        for item in mode_updates[before_updates:]:
                            observed = item["symbol"] or item["label"]
                            if observed != previous:
                                changes.append(observed)
                                previous = observed
                        assert len(changes) <= 1, f"Held/repeated Shift toggled multiple times: {changes}"

                    set_mode("中")
                    before = len(commits)
                    type_pinyin("nihao")
                    shift_tap(IBus.KEY_Shift_R)
                    expect_mode("EN")
                    assert commits[before:] == ["nihao"], (
                        f"Switching with a pending composition changed or lost raw Pinyin: {commits[before:]}")
                    assert not latest_lookup["visible"] and not preedit["visible"]

                    # A press left behind in an old target cannot toggle in a new target.
                    context.process_key_event(IBus.KEY_Shift_L, 0, 0)
                    context.focus_out()
                    pump(0.05)
                    context.focus_in()
                    pump(0.05)
                    context.process_key_event(IBus.KEY_Shift_L, 0, shift | release)
                    pump(0.05)
                    expect_mode("EN")
                    for purpose, hints in ((IBus.InputPurpose.PASSWORD, 0),
                                           (IBus.InputPurpose.FREE_FORM, int(IBus.InputHints.PRIVATE))):
                        context.process_key_event(IBus.KEY_Shift_R, 0, 0)
                        context.set_content_type(purpose, hints)
                        pump(0.05)
                        context.process_key_event(IBus.KEY_Shift_R, 0, shift | release)
                        shift_tap()
                        context.set_content_type(IBus.InputPurpose.FREE_FORM, 0)
                        pump(0.05)
                        expect_mode("EN")

                    set_mode("中")
                    key(IBus.KEY_j, control | IBus.ModifierType.MOD1_MASK)
                    shift_tap()
                    expect_mode("中")
                    key(IBus.KEY_Escape)
                    expect_mode("中")
                    before = len(commits)
                    type_pinyin("nihao")
                    key(IBus.KEY_space)
                    wait_for(lambda: len(commits) > before, "Draft Shift affected normal Chinese input")
                    assert commits[before:] == ["你好"], commits[before:]
                    pump(0.4)
                    assert request_count() == 0, "Mode switching or English input requested Chinese AI"
                    print("PASS: Shift and Ctrl+Space toggle observable input modes; English passes text; chords, repeats, focus, privacy and draft guards hold")
                    return

                if scenario == "capture-shortcuts":
                    shortcut = IBus.ModifierType.CONTROL_MASK | IBus.ModifierType.MOD1_MASK

                    def invocations():
                        if not capture_log.exists():
                            return []
                        return [json.loads(line) for line in capture_log.read_text().splitlines()]

                    assert context.process_key_event(IBus.KEY_p, 0, shortcut)
                    assert context.process_key_event(IBus.KEY_p, 0, shortcut)
                    wait_for(lambda: len(invocations()) == 1, "Screenshot shortcut did not launch")
                    assert context.process_key_event(
                        IBus.KEY_p, 0, shortcut | IBus.ModifierType.RELEASE_MASK)
                    pump(0.1)
                    assert invocations() == [["screenshot", False, False]], invocations()
                    for total in (2, 3):
                        assert key(IBus.KEY_r, shortcut)
                        wait_for(lambda: len(invocations()) == total, "Record toggle did not launch")
                    assert invocations()[1:] == [["record", False, False]] * 2, invocations()

                    for purpose, hints in (
                        (IBus.InputPurpose.PASSWORD, 0),
                        (IBus.InputPurpose.FREE_FORM, int(IBus.InputHints.PRIVATE)),
                        (IBus.InputPurpose.TERMINAL, 0),
                    ):
                        context.set_content_type(purpose, hints)
                        pump(0.1)
                        key(IBus.KEY_p, shortcut)
                        key(IBus.KEY_r, shortcut)
                        pump(0.15)
                        assert len(invocations()) == 3, "Capture opened in a protected input field"

                    fresh()
                    type_pinyin("nihao")
                    key(IBus.KEY_space)
                    wait_for(lambda: commits == ["你好"], "Offline Pinyin stopped working after capture")
                    assert request_count() == 0
                    print("PASS: screenshot, recording toggle, repeat guard, and protected field shortcuts")
                    return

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

                if scenario == "duplicate-model":
                    novel = "你好呀，今天方便聊聊吗？"
                    type_pinyin("nihao")
                    wait_for(lambda: auxiliary["visible"] and novel in auxiliary["text"],
                             "The duplicate-only reply prevented a live AI candidate")
                    with request_lock:
                        assert len(requests) == 2 and requests[0] == requests[1], requests
                        assert requests[0]["pinyin"] == "nihao" and requests[0]["candidates"], requests
                    assert key(IBus.KEY_Tab)
                    wait_for(lambda: commits == [novel], "Tab did not accept the distinct retry result")
                    print("PASS: unchanged Pinyin retries a duplicate-only model reply once")
                    return

                if scenario == "long-input":
                    type_pinyin(LONG_PINYIN)
                    wait_for(lambda: any(r["pinyin"] == LONG_PINYIN for r in requests),
                             "Prediction did not submit the complete long Pinyin composition")
                    with request_lock:
                        sent = next(r for r in requests if r["pinyin"] == LONG_PINYIN)
                        assert all(len(item) <= 240 for item in sent["candidates"]), sent
                    wait_for(lambda: auxiliary["visible"] and LONG_PREDICTION in auxiliary["text"],
                             "Full long result did not reach the AI candidate row")
                    assert key(IBus.KEY_Tab)
                    wait_for(lambda: commits == [LONG_PREDICTION], "Tab truncated the long prediction")

                    fresh()
                    type_pinyin("vvvvvvvv")
                    wait_for(lambda: any(r["pinyin"] == "vvvvvvvv" for r in requests),
                             "An empty Rime menu prevented the AI request")
                    with request_lock:
                        assert next(r for r in requests if r["pinyin"] == "vvvvvvvv")["candidates"] == []
                    wait_for(lambda: auxiliary["visible"] and "试试这样输入。" in auxiliary["text"],
                             "No AI-only suggestion was displayed")
                    assert key(IBus.KEY_Tab)
                    wait_for(lambda: commits == [LONG_PREDICTION, "试试这样输入。"],
                             "Tab did not select a prediction without Rime candidates")
                    print("PASS: long Pinyin and empty Rime menus support full Tab commits")
                    return

                if scenario == "personalized":
                    first = "你好，我想确认一下"
                    second = "交付时间。"
                    history = base / "data/agent-ime/prediction-history.sqlite3"
                    existing_text = "应用原有的文字："

                    def expect_top(text):
                        wait_for(lambda: auxiliary["visible"] and text in auxiliary["text"],
                                 f"AI first candidate did not become {text!r}: {auxiliary}")

                    def report_surrounding(cursor=None):
                        text = existing_text + "".join(commits)
                        position = len(text) if cursor is None else cursor
                        context.set_surrounding_text(IBus.Text.new_from_string(text), position, position)
                        pump()

                    report_surrounding()
                    type_pinyin("zhongguo")
                    key(IBus.KEY_space)
                    wait_for(lambda: commits == ["中国"], "Ordinary Rime commit failed")
                    report_surrounding()
                    wait_for(history.is_file, "Ordinary confirmed typing did not create local history")
                    assert stat.S_IMODE(history.stat().st_mode) == 0o600
                    assert request_count() == 0, "Recording ordinary typing made a network request"

                    type_pinyin("nihao")
                    expect_top(first)
                    assert context.process_key_event(IBus.KEY_Tab, 0, 0)
                    wait_for(lambda: commits == ["中国", first], "Tab did not commit the prediction once")
                    report_surrounding()
                    expect_top(second)
                    with request_lock:
                        assert requests[-1] == {"pinyin": "", "candidates": [], "context": f"中国{first}"}

                    # Holding the key must not accept the new suggestion as it arrives.
                    context.process_key_event(IBus.KEY_Tab, 0, 0)
                    pump()
                    assert commits == ["中国", first], commits
                    context.process_key_event(IBus.KEY_Tab, 0, IBus.ModifierType.RELEASE_MASK)
                    key(IBus.KEY_Tab)
                    wait_for(lambda: commits == ["中国", first, second], "Second explicit Tab did not commit")
                    report_surrounding()
                    expect_top("请明天回复。")
                    report_surrounding(cursor=0)
                    key(IBus.KEY_Tab)
                    assert commits == ["中国", first, second], "Continuation survived a caret move"
                    context.focus_out()
                    pump(0.1)
                    fresh()
                    key(IBus.KEY_Tab)
                    assert commits == ["中国", first, second], "Continuation survived focus-out"

                    count = request_count()
                    type_pinyin("nihao")
                    wait_for(lambda: request_count() > count, "New composition did not request predictions")
                    expect_top(first)  # The mock API now returns a different result.
                    with request_lock:
                        assert requests[-1]["context"] == "", "Context leaked across input focus"
                        assert requests[-1]["pinyin"] == "nihao"
                        assert first not in requests[-1]["candidates"], "Local history was sent to the model"
                    assert key(IBus.KEY_Tab), "Tab did not accept the personalized candidate"
                    assert not key(IBus.KEY_Tab), "Tab was trapped while no suggestion was available"
                    print("PASS: ordinary typing is learned privately, each explicit Tab refreshes, and learned suggestions take priority")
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
                if engine_process is not None:
                    engine_process.terminate()
                    engine_process.wait(timeout=5)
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
