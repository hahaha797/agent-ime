from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from gi.repository import Gio, GLib

import capture


class RegionTestApp(capture.CaptureApp):
    def __init__(self):
        super().__init__()
        self.loop = GLib.MainLoop()
        self.holds = 0
        self.messages = []
        self.errors = []
        self.clipboard_paths = []
        self.timed_out = False

    def hold(self):
        self.holds += 1

    def release(self):
        self.holds -= 1
        self.loop.quit()

    def notify(self, title, detail="", **_options):
        self.messages.append((title, detail))

    def screenshot_error(self, error):
        self.errors.append(str(error))

    def timeout(self):
        self.timed_out = True
        self.loop.quit()
        return GLib.SOURCE_REMOVE


class RegionCaptureTests(unittest.TestCase):
    def run_picker(self, directory, response, *, try_again=False,
                   clipboard_response='print("ready", flush=True)'):
        scratch_tracking = directory / "scratch-path.txt"
        picker = directory / "gnome-screenshot"
        picker.write_text(
            "#!/usr/bin/python3\n"
            "from pathlib import Path\n"
            "import sys\n"
            "assert sys.argv[1] == '--area' and sys.argv[2].startswith('--file=')\n"
            "output = Path(sys.argv[2].removeprefix('--file='))\n"
            f"Path({str(scratch_tracking)!r}).write_text(str(output.parent))\n"
            f"{response}\n",
            encoding="utf-8",
        )
        picker.chmod(0o700)
        output_directory = directory / "Agent IME"
        output_directory.mkdir()
        app = RegionTestApp()

        def start_owner(path):
            app.clipboard_paths.append(path)
            return Gio.Subprocess.new([sys.executable, "-c", clipboard_response],
                                      Gio.SubprocessFlags.STDOUT_PIPE)

        with (
            patch.object(capture, "GNOME_SCREENSHOT", str(picker)),
            patch.object(capture, "capture_directory", return_value=output_directory),
            patch.object(capture, "start_clipboard_owner", side_effect=start_owner),
        ):
            self.assertEqual(app.take_region_screenshot(), 0)
            self.assertIsNotNone(app.screenshot)
            self.assertEqual(app.holds, 1)
            if try_again:
                self.assertEqual(app.take_region_screenshot(), 0)
                self.assertEqual(app.holds, 1)
            timeout = GLib.timeout_add_seconds(4, app.timeout)
            app.loop.run()
            self.assertFalse(app.timed_out)
            GLib.source_remove(timeout)
        self.assertIsNone(app.screenshot)
        self.assertEqual(app.holds, 0)
        self.assertFalse(Path(scratch_tracking.read_text()).exists())
        return app, list(output_directory.iterdir())

    def test_region_saves_private_png_without_starting_two_pickers(self):
        data = capture.PNG_SIGNATURE + b"synthetic fixture"
        with tempfile.TemporaryDirectory() as directory:
            app, files = self.run_picker(Path(directory), f"output.write_bytes({data!r})", try_again=True)
            self.assertEqual(len(files), 1)
            self.assertEqual(files[0].read_bytes(), data)
            self.assertEqual(files[0].stat().st_mode & 0o777, 0o600)
            self.assertEqual(app.clipboard_paths, [files[0]])
            self.assertEqual(app.messages, [("请完成当前截图选择", ""), ("截图已保存并复制", str(files[0]))])
            self.assertEqual(app.errors, [])

    def test_cancelled_picker_creates_no_file_or_error(self):
        with tempfile.TemporaryDirectory() as directory:
            app, files = self.run_picker(Path(directory), "sys.exit(0)")
            self.assertFalse(files)
            self.assertEqual(app.messages, [("截图已取消", "")])
            self.assertEqual(app.errors, [])
            self.assertEqual(app.clipboard_paths, [])

    def test_invalid_image_reports_failure_and_cleans_scratch(self):
        with tempfile.TemporaryDirectory() as directory:
            app, files = self.run_picker(Path(directory), "output.write_bytes(b'not a PNG')")
            self.assertFalse(files)
            self.assertFalse(app.messages)
            self.assertEqual(app.errors, ["桌面没有返回 PNG 截图。"])
            self.assertEqual(app.clipboard_paths, [])

    def test_clipboard_failure_keeps_saved_png(self):
        data = capture.PNG_SIGNATURE + b"synthetic fixture"
        with tempfile.TemporaryDirectory() as directory:
            app, files = self.run_picker(Path(directory), f"output.write_bytes({data!r})",
                                         clipboard_response="raise SystemExit(1)")
            self.assertEqual(len(files), 1)
            self.assertEqual(files[0].read_bytes(), data)
            self.assertEqual(app.clipboard_paths, [files[0]])
            self.assertEqual(app.messages, [("截图已保存，无法复制到剪贴板", str(files[0]))])
            self.assertEqual(app.errors, [])

    def test_clipboard_timeout_releases_capture_and_keeps_png(self):
        data = capture.PNG_SIGNATURE + b"synthetic fixture"
        with tempfile.TemporaryDirectory() as directory, patch.object(capture, "CLIPBOARD_TIMEOUT", 0):
            app, files = self.run_picker(Path(directory), f"output.write_bytes({data!r})",
                                         clipboard_response="from time import sleep; sleep(10)")
            self.assertEqual(len(files), 1)
            self.assertEqual(app.messages, [("截图已保存，无法复制到剪贴板", str(files[0]))])


if __name__ == "__main__":
    unittest.main()
