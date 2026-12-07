#!/usr/bin/python3
"""Install Xiaodeng IME (小灯输入法) for the current GNOME/IBus user without root."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET


def write(path, text, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    path.chmod(0o755 if executable else 0o644)


def copy_atomic(source, target):
    """Replace files safely even while the installed engine is running."""
    target = Path(target)
    with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".agent-ime-", delete=False) as temporary:
        staged = Path(temporary.name)
    try:
        shutil.copy2(source, staged)
        staged.replace(target)
    finally:
        staged.unlink(missing_ok=True)
    return str(target)


def install():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--activate", action="store_true",
                        help="restart IBus and add Xiaodeng IME to GNOME input sources")
    args = parser.parse_args()
    repo = Path(__file__).resolve().parent
    prefix = Path.home() / ".local"
    target = prefix / "lib/agent-ime"
    target.mkdir(parents=True, exist_ok=True)
    copy_atomic(repo / "build/agent-ime", target / "engine")
    for name in ("backend.py", "prediction_history.py", "capture.py"):
        copy_atomic(repo / name, target / name)
    runtime = repo / "build/runtime/usr"
    libdir = target / "lib"
    libdir.mkdir(exist_ok=True)
    # Bundle only libraries missing on this host; GTK and GLib use system packages.
    for name in ("librime.so.1*", "libglog.so.0*", "libgflags.so.2.2*", "libleveldb.so.1*",
                 "libcapnp-*.so", "libkj-*.so"):
        for library in (runtime / "lib/x86_64-linux-gnu").glob(name):
            copy_atomic(library.resolve(), libdir / library.name)
    data_source = runtime / "share/rime-data"
    if not data_source.is_dir():
        data_source = Path("/usr/share/rime-data")
    shutil.copytree(data_source, target / "rime-data", dirs_exist_ok=True, copy_function=copy_atomic)
    write(target / "run-engine", "#!/bin/sh\n"
          'agent_ime_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)\n'
          'export LD_LIBRARY_PATH="$agent_ime_dir/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
          'export AGENT_IME_RIME_DATA="$agent_ime_dir/rime-data"\n'
          'export AGENT_IME_BACKEND="$agent_ime_dir/backend.py"\n'
          'exec "$agent_ime_dir/engine" "$@"\n', executable=True)
    launcher_path = target / "cli"
    copy_atomic(repo / "packaging/agent-ime", launcher_path)
    launcher_path.chmod(0o755)
    write(prefix / "bin/agent-ime", "#!/bin/sh\nexec "
          + shlex.quote(str(launcher_path)) + ' "$@"\n', executable=True)
    component_path = prefix / "share/ibus/component/agent-ime.xml"
    component = ET.parse(repo / "packaging/agent-ime.xml")
    component.find("exec").text = shlex.quote(str(target / "run-engine"))
    component_path.parent.mkdir(parents=True, exist_ok=True)
    component.write(component_path, encoding="utf-8", xml_declaration=True)
    # Give the user's component precedence over a system package with the same engine name.
    component_search_path = os.pathsep.join((str(component_path.parent), "/usr/share/ibus/component"))
    write(Path.home() / ".config/systemd/user/org.freedesktop.IBus.session.GNOME.service.d/agent-ime.conf",
          f'[Service]\nEnvironment="IBUS_COMPONENT_PATH={component_search_path}"\n')
    settings = Path.home() / ".config/agent-ime/settings.ini"
    if not settings.exists():
        write(settings, "[prediction]\nenabled=false\ndelay_ms=500\n\n"
              "[correction]\nenabled=true\n\n[input]\nmode=chinese\n\n"
              "[ibus]\nshortcut=Control+Alt+j\n")
    for name in ("README.md", "README.en.md", "LICENSE"):
        copy_atomic(repo / name, target / name)
    (target / "docs").mkdir(exist_ok=True)
    copy_atomic(repo / "docs/candidates-correction.png", target / "docs/candidates-correction.png")
    env = dict(os.environ, LD_LIBRARY_PATH=str(libdir))
    linked = subprocess.run(["ldd", str(target / "engine")], env=env,
                            check=True, capture_output=True, text=True).stdout
    if "not found" in linked:
        raise SystemExit("Missing runtime libraries:\n" + linked)
    print(f"小灯输入法已安装到 {target}")
    if args.activate:
        from gi.repository import Gio

        subprocess.run(["systemctl", "--user", "daemon-reload"], check=True)
        cache = Path.home() / ".cache/ibus/bus/registry"
        if cache.exists() and not cache.with_suffix(".before-agent-ime").exists():
            shutil.copy2(cache, cache.with_suffix(".before-agent-ime"))
        registry_env = dict(os.environ, IBUS_COMPONENT_PATH=component_search_path)
        subprocess.run(["ibus", "write-cache"], env=registry_env, check=True)
        subprocess.run(["systemctl", "--user", "restart", "org.freedesktop.IBus.session.GNOME.service"], check=True)
        sources = Gio.Settings.new("org.gnome.desktop.input-sources")
        values = sources.get_value("sources").unpack()
        if ("ibus", "agent-ime") not in values:
            from gi.repository import GLib

            sources.set_value("sources", GLib.Variant("a(ss)", values + [("ibus", "agent-ime")]))
            Gio.Settings.sync()
        print("GNOME 输入源已启用小灯输入法，按 Super+Space 切换。")


if __name__ == "__main__":
    install()
