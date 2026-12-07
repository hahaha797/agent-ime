#!/usr/bin/python3
"""Capture screenshots and recordings locally with Xiaodeng IME (小灯输入法)."""

import argparse
from contextlib import suppress
from datetime import datetime
from html import escape
import os
from pathlib import Path
import shutil
import sys
import tempfile
from uuid import uuid4

import gi
from gi.repository import Gio, GLib


APP_ID = "io.github.hahaha797.AgentIME.Capture"
APP_NAME = "小灯输入法"
DESKTOP = "org.freedesktop.portal.Desktop"
DESKTOP_PATH = "/org/freedesktop/portal/desktop"
REQUEST = "org.freedesktop.portal.Request"
SESSION = "org.freedesktop.portal.Session"
SCREENSHOT = "org.freedesktop.portal.Screenshot"
SCREENCAST = "org.freedesktop.portal.ScreenCast"
NOTIFICATIONS = "org.freedesktop.Notifications"
NOTIFICATIONS_PATH = "/org/freedesktop/Notifications"
GNOME_SCREENSHOT = "/usr/bin/gnome-screenshot"
CALL_TIMEOUT = 5000
CLIPBOARD_TIMEOUT = 4
CLIPBOARD_MODE = "_clipboard-image"
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


class CaptureError(Exception):
    """A short local error suitable for the desktop notification."""


def variant(signature, value):
    return GLib.Variant(signature, value)


def capture_directory(video):
    special = GLib.UserDirectory.DIRECTORY_VIDEOS if video else GLib.UserDirectory.DIRECTORY_PICTURES
    configured = GLib.get_user_special_dir(special)
    base = Path(configured) if configured else Path.home()
    if base == Path.home():
        base /= "Videos" if video else "Pictures"
    directory = base / "Agent IME"
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    return directory


def capture_name(video):
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    prefix = "录屏" if video else "截图"
    extension = ".webm" if video else ".png"
    return capture_directory(video) / f"{prefix}-{stamp}-{uuid4().hex[:12]}{extension}"


def save_screenshot(uri):
    path = Gio.File.new_for_uri(uri).get_path()
    if not path:
        raise CaptureError("桌面没有返回本地截图。")
    with open(path, "rb") as source:
        if source.read(len(PNG_SIGNATURE)) != PNG_SIGNATURE:
            raise CaptureError("桌面没有返回 PNG 截图。")
        target = capture_name(False)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".screenshot-", delete=False) as output:
                temporary = Path(output.name)
                output.write(PNG_SIGNATURE)
                shutil.copyfileobj(source, output)
            temporary.replace(target)
        finally:
            if temporary is not None:
                with suppress(OSError):
                    temporary.unlink(missing_ok=True)
    return target


def start_clipboard_owner(path):
    return Gio.Subprocess.new(
        [sys.executable, str(Path(__file__).resolve()), CLIPBOARD_MODE, str(path)],
        Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_SILENCE,
    )


def own_image_clipboard(path):
    """Serve the image after the capture command exits, until its selection is replaced."""
    try:
        gi.require_version("Gdk", "3.0")
        gi.require_version("GdkPixbuf", "2.0")
        gi.require_version("Gtk", "3.0")
        from gi.repository import Gdk, GdkPixbuf, Gtk

        initialized, _args = Gtk.init_check([])
        if not initialized:
            raise CaptureError("无法连接桌面剪贴板。")
        display = Gdk.Display.get_default()
        selection = Gdk.SELECTION_CLIPBOARD
        clipboard = Gtk.Clipboard.get_for_display(display, selection)
        clipboard.set_image(GdkPixbuf.Pixbuf.new_from_file(path))
        owner = Gdk.selection_owner_get_for_display(display, selection)
        if owner is None:
            raise CaptureError("桌面未接受剪贴板图片。")

        def owner_changed(_clipboard, _event):
            if Gdk.selection_owner_get_for_display(display, selection) != owner:
                Gtk.main_quit()

        clipboard.connect("owner-change", owner_changed)
        print("ready", flush=True)
        Gtk.main()
        return 0
    except (CaptureError, GLib.Error, ImportError, OSError, ValueError) as error:
        print(f"agent-ime: {error}", file=sys.stderr)
        return 1


class Portal:
    def __init__(self, connection):
        self.connection = connection

    def call(self, interface, method, signature, args, reply=None):
        result = self.connection.call_sync(
            DESKTOP, DESKTOP_PATH, interface, method, variant(signature, args),
            GLib.VariantType.new(reply) if reply else None, Gio.DBusCallFlags.NONE,
            CALL_TIMEOUT, None,
        )
        return result.unpack()

    def property(self, interface, name):
        return self.call("org.freedesktop.DBus.Properties", "Get", "(ss)", (interface, name), "(v)")[0]

    def request(self, interface, method, signature, args, options, callback):
        return PortalRequest(self, interface, method, signature, args, options, callback)

    def close(self, interface, path):
        self.connection.call(DESKTOP, path, interface, "Close", None, None,
                             Gio.DBusCallFlags.NONE, CALL_TIMEOUT, None, None)

    def open_stream(self, session):
        values, fds = self.connection.call_with_unix_fd_list_sync(
            DESKTOP, DESKTOP_PATH, SCREENCAST, "OpenPipeWireRemote", variant("(oa{sv})", (session, {})),
            GLib.VariantType.new("(h)"), Gio.DBusCallFlags.NONE, CALL_TIMEOUT, None, None,
        )
        return fds.get(values.unpack()[0])


class PortalRequest:
    def __init__(self, portal, interface, method, signature, args, options, callback):
        self.portal = portal
        self.callback = callback
        self.subscription = portal.connection.signal_subscribe(
            DESKTOP, REQUEST, "Response", None, None, Gio.DBusSignalFlags.NONE, self.on_response,
        )
        options = {**options, "handle_token": variant("s", f"agentime_{uuid4().hex}")}
        try:
            self.path = portal.call(interface, method, signature, (*args, options), "(o)")[0]
        except GLib.Error:
            self.unsubscribe()
            raise

    def unsubscribe(self):
        self.portal.connection.signal_unsubscribe(self.subscription)

    def on_response(self, _connection, _sender, path, _interface, _signal, parameters):
        if path != self.path:
            return
        self.unsubscribe()
        self.callback(*parameters.unpack())

    def cancel(self):
        self.unsubscribe()
        self.portal.close(REQUEST, self.path)


def load_gstreamer():
    try:
        gi.require_version("Gst", "1.0")
        from gi.repository import Gst
    except (ImportError, ValueError):
        raise CaptureError("录屏需要 GStreamer 的 Python 绑定。") from None
    Gst.init(None)
    required = ("pipewiresrc", "queue", "videoconvert", "vp8enc", "webmmux", "filesink")
    if any(Gst.ElementFactory.find(name) is None for name in required):
        raise CaptureError("录屏缺少 GStreamer 的 PipeWire 或 VP8/WebM 插件。")
    return Gst


class Recording:
    def __init__(self, app):
        self.app = app
        self.portal = app.portal
        self.gst = None
        self.request = None
        self.session = None
        self.closed_subscription = None
        self.fd = None
        self.pipeline = None
        self.bus = None
        self.bus_handler = None
        self.output = None
        self.temporary = None
        self.notification = 0
        self.stop_timeout = None
        self.finished = False

    def start(self):
        self.gst = load_gstreamer()
        self.source_types = self.portal.property(SCREENCAST, "AvailableSourceTypes") & 3
        if not self.source_types:
            raise CaptureError("当前桌面不支持录制屏幕或窗口。")
        self.make_request("CreateSession", "(a{sv})", (), {
            "session_handle_token": variant("s", f"agentime_{uuid4().hex}"),
        }, self.select_sources)

    def make_request(self, method, signature, args, options, on_success):
        def response(code, result):
            self.request = None
            if code:
                self.finish("录屏已取消" if code == 1 else "桌面未能启动录屏")
                return
            try:
                on_success(result)
            except (CaptureError, GLib.Error, OSError) as error:
                self.fail(error)

        self.request = self.portal.request(SCREENCAST, method, signature, args, options, response)

    def select_sources(self, result):
        self.session = result.get("session_handle")
        if (not isinstance(self.session, str) or not GLib.Variant.is_object_path(self.session)
                or not self.session.startswith(f"{DESKTOP_PATH}/session/")):
            self.session = None
            raise CaptureError("桌面未返回有效的录屏会话。")
        self.closed_subscription = self.portal.connection.signal_subscribe(
            DESKTOP, SESSION, "Closed", self.session, None, Gio.DBusSignalFlags.NONE, self.session_closed,
        )
        options = {"types": variant("u", self.source_types), "multiple": variant("b", False)}
        with suppress(GLib.Error):
            if self.portal.property(SCREENCAST, "AvailableCursorModes") & 2:
                options["cursor_mode"] = variant("u", 2)
        self.make_request("SelectSources", "(oa{sv})", (self.session,), options, self.choose_source)

    def choose_source(self, _result):
        self.make_request("Start", "(osa{sv})", (self.session, ""), {}, self.start_stream)

    def start_stream(self, result):
        streams = result.get("streams", [])
        if not isinstance(streams, list) or len(streams) != 1:
            raise CaptureError("请选择一个屏幕或窗口。")
        node_id, _properties = streams[0]
        self.fd = self.portal.open_stream(self.session)
        self.output = capture_name(True)
        file_descriptor, name = tempfile.mkstemp(dir=self.output.parent, prefix=".recording-", suffix=".part")
        self.temporary = Path(name)
        os.close(file_descriptor)
        self.pipeline = self.gst.parse_launch(
            "pipewiresrc name=capture keepalive-time=1000 ! queue ! videoconvert ! "
            "vp8enc deadline=1 cpu-used=8 ! webmmux ! filesink name=output"
        )
        source = self.pipeline.get_by_name("capture")
        source.set_property("fd", self.fd)
        source.set_property("path", str(node_id))
        self.pipeline.get_by_name("output").set_property("location", str(self.temporary))
        self.bus = self.pipeline.get_bus()
        self.bus.add_signal_watch()
        self.bus_handler = self.bus.connect("message", self.on_pipeline_message)
        if self.pipeline.set_state(self.gst.State.PLAYING) == self.gst.StateChangeReturn.FAILURE:
            raise CaptureError("无法启动录屏视频流。")
        self.notification = self.app.notify(
            "正在录屏", "再次运行录屏命令可停止。", actions=("stop", "停止录屏"), timeout=0,
        )

    def session_closed(self, *_args):
        self.session = None
        self.stop()

    def stop(self):
        if self.pipeline is None:
            self.finish("录屏已取消")
        elif self.stop_timeout is None:
            self.stop_timeout = GLib.timeout_add_seconds(6, self.stop_expired)
            if not self.pipeline.send_event(self.gst.Event.new_eos()):
                self.finish("无法正常结束录屏")

    def stop_expired(self):
        self.stop_timeout = None
        self.finish("录屏结束超时")
        return GLib.SOURCE_REMOVE

    def on_pipeline_message(self, _bus, message):
        if message.type == self.gst.MessageType.EOS:
            self.finish("录屏已保存", save=True)
        elif message.type == self.gst.MessageType.ERROR:
            error, _debug = message.parse_error()
            self.fail(error)

    def fail(self, error):
        print(f"agent-ime: {error}", file=sys.stderr)
        self.finish("录屏失败", str(error) if isinstance(error, CaptureError) else "无法使用桌面的录屏服务。")

    def finish(self, title, detail="", *, save=False):
        if self.finished:
            return
        self.finished = True
        if self.stop_timeout is not None:
            GLib.source_remove(self.stop_timeout)
            self.stop_timeout = None
        if self.bus is not None:
            if self.bus_handler is not None:
                self.bus.disconnect(self.bus_handler)
                self.bus_handler = None
            self.bus.remove_signal_watch()
            self.bus = None
        if self.pipeline is not None:
            self.pipeline.set_state(self.gst.State.NULL)
            self.pipeline = None
        if self.fd is not None:
            with suppress(OSError):
                os.close(self.fd)
            self.fd = None
        if self.request is not None:
            self.request.cancel()
            self.request = None
        if self.closed_subscription is not None:
            self.portal.connection.signal_unsubscribe(self.closed_subscription)
            self.closed_subscription = None
        if self.session is not None:
            self.portal.close(SESSION, self.session)
            self.session = None
        if self.temporary is not None:
            try:
                if save:
                    if not self.temporary.stat().st_size:
                        raise CaptureError("录屏还没有生成视频帧。")
                    self.temporary.replace(self.output)
                    detail = str(self.output)
            except (CaptureError, OSError) as error:
                print(f"agent-ime: {error}", file=sys.stderr)
                title, detail = "无法保存录屏", "请检查视频目录和磁盘空间。"
            finally:
                with suppress(OSError):
                    self.temporary.unlink(missing_ok=True)
                self.temporary = None
        self.app.notify(title, detail, replace=self.notification)
        self.app.recording = None
        self.app.release()


class CaptureApp(Gio.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.HANDLES_COMMAND_LINE)
        self.portal = None
        self.screenshot = None
        self.recording = None

    def do_command_line(self, command_line):
        try:
            if self.portal is None:
                connection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
                self.portal = Portal(connection)
                connection.signal_subscribe(
                    NOTIFICATIONS, NOTIFICATIONS, "ActionInvoked", NOTIFICATIONS_PATH, None,
                    Gio.DBusSignalFlags.NONE, self.on_notify_action,
                )
        except GLib.Error as error:
            print(f"agent-ime: 无法连接桌面会话 ({error})", file=sys.stderr)
            return 1
        action = command_line.get_arguments()[1]
        if action == "screenshot":
            return self.take_screenshot()
        if action == "region-screenshot":
            return self.take_region_screenshot()
        return self.toggle_recording()

    def notify(self, title, detail="", *, actions=(), timeout=-1, replace=0):
        try:
            result = self.portal.connection.call_sync(
                NOTIFICATIONS, NOTIFICATIONS_PATH, NOTIFICATIONS, "Notify",
                variant("(susssasa{sv}i)", (APP_NAME, replace, "camera-photo", title, escape(detail),
                                             list(actions), {}, timeout)),
                GLib.VariantType.new("(u)"), Gio.DBusCallFlags.NONE, CALL_TIMEOUT, None,
            )
            return result.unpack()[0]
        except GLib.Error:
            print(f"agent-ime: {title} {detail}", file=sys.stderr)
            return 0

    def on_notify_action(self, _connection, _sender, _path, _interface, _signal, parameters):
        notification_id, action = parameters.unpack()
        if self.recording and notification_id == self.recording.notification and action == "stop":
            self.recording.stop()

    def take_screenshot(self):
        if self.screenshot:
            self.notify("请完成当前截图选择")
            return 0
        self.hold()
        try:
            if self.portal.property(SCREENSHOT, "version") < 2:
                raise CaptureError("当前桌面不支持交互式截图。")
            self.screenshot = self.portal.request(SCREENSHOT, "Screenshot", "(sa{sv})", ("",), {
                "interactive": variant("b", True), "modal": variant("b", True),
            }, self.screenshot_response)
            return 0
        except (CaptureError, GLib.Error) as error:
            self.screenshot_error(error)
            self.release()
            return 1

    def take_region_screenshot(self):
        if self.screenshot:
            self.notify("请完成当前截图选择")
            return 0
        self.hold()
        scratch = None
        try:
            scratch = tempfile.TemporaryDirectory(prefix="agent-ime-region-", ignore_cleanup_errors=True)
            target = Path(scratch.name) / "region.png"
            self.screenshot = Gio.Subprocess.new(
                [GNOME_SCREENSHOT, "--area", f"--file={target}"], Gio.SubprocessFlags.STDOUT_SILENCE,
            )
            self.screenshot.wait_async(None, self.region_screenshot_finished, scratch)
            return 0
        except (GLib.Error, OSError) as error:
            self.screenshot = None
            if scratch is not None:
                scratch.cleanup()
            self.screenshot_error(error)
            self.release()
            return 1

    def region_screenshot_finished(self, process, result, scratch):
        try:
            process.wait_finish(result)
            if not process.get_successful():
                raise CaptureError("无法使用 GNOME 区域截图。")
            target = Path(scratch.name) / "region.png"
            code = 0 if target.is_file() else 1
            self.screenshot_response(code, {"uri": target.as_uri()})
        except (CaptureError, GLib.Error, OSError) as error:
            self.screenshot_error(error)
            self.finish_screenshot()
        finally:
            scratch.cleanup()

    def screenshot_error(self, error):
        print(f"agent-ime: {error}", file=sys.stderr)
        message = str(error) if isinstance(error, CaptureError) else "请检查桌面截图服务和图片目录。"
        self.notify("截图失败", message)

    def screenshot_response(self, code, result):
        try:
            if code == 1:
                self.notify("截图已取消")
            elif code != 0 or not isinstance(result.get("uri"), str):
                raise CaptureError("桌面没有返回截图。")
            else:
                self.copy_screenshot(save_screenshot(result["uri"]))
                return
        except (CaptureError, GLib.Error, OSError) as error:
            self.screenshot_error(error)
        self.finish_screenshot()

    def finish_screenshot(self):
        self.screenshot = None
        self.release()

    def copy_screenshot(self, path):
        try:
            process = start_clipboard_owner(path)
        except GLib.Error as error:
            print(f"agent-ime: {error}", file=sys.stderr)
            self.screenshot_copied(path, copied=False)
            return
        stream = Gio.DataInputStream.new(process.get_stdout_pipe())
        cancellable = Gio.Cancellable()
        timeout = GLib.timeout_source_new_seconds(CLIPBOARD_TIMEOUT)
        timeout.set_callback(self.clipboard_timeout, cancellable)
        timeout.attach(None)
        stream.read_line_async(GLib.PRIORITY_DEFAULT, cancellable, self.clipboard_ready,
                               (path, process, timeout))

    @staticmethod
    def clipboard_timeout(cancellable):
        cancellable.cancel()
        return GLib.SOURCE_REMOVE

    def clipboard_ready(self, stream, result, pending):
        path, process, timeout = pending
        timeout.destroy()
        try:
            line, _length = stream.read_line_finish_utf8(result)
            copied = line == "ready"
        except GLib.Error:
            copied = False
        if not copied:
            process.force_exit()
        self.screenshot_copied(path, copied=copied)

    def screenshot_copied(self, path, *, copied):
        title = "截图已保存并复制" if copied else "截图已保存，无法复制到剪贴板"
        self.notify(title, str(path))
        self.finish_screenshot()

    def toggle_recording(self):
        if self.recording is not None:
            self.recording.stop()
            return 0
        self.hold()
        self.recording = Recording(self)
        try:
            self.recording.start()
            return 0
        except (CaptureError, GLib.Error, OSError) as error:
            self.recording.fail(error)
            return 1


def main():
    if len(sys.argv) == 3 and sys.argv[1] == CLIPBOARD_MODE:
        return own_image_clipboard(sys.argv[2])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("screenshot", "region-screenshot", "record"))
    args = parser.parse_args()
    return CaptureApp().run(["agent-ime-capture", args.action])


if __name__ == "__main__":
    raise SystemExit(main())
