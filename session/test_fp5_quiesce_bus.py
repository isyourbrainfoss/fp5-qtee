#!/usr/bin/env python3
"""Inhibit + PrepareForSleep against a private dbus-daemon.

Skips (exit 0) when dbus-daemon or the python bindings are missing.
Does not talk to the desk's system bus.
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import textwrap
import threading
import time


def main() -> int:
    if not shutil.which("dbus-daemon"):
        print("skip: no dbus-daemon")
        return 0
    try:
        import dbus
        import dbus.mainloop.glib
        import dbus.service
        from gi.repository import GLib
    except ImportError as e:
        print(f"skip: {e}")
        return 0

    here = os.path.dirname(os.path.abspath(__file__))
    helper = os.path.join(here, "test_fp5_quiesce_bus")
    if not os.path.isfile(helper):
        print("skip: test_fp5_quiesce_bus not built")
        return 0

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    tmp = tempfile.mkdtemp(prefix="fp5-qz-bus-")
    sock = os.path.join(tmp, "bus")
    cfg = os.path.join(tmp, "bus.conf")
    with open(cfg, "w", encoding="utf-8") as f:
        f.write(textwrap.dedent(f"""\
            <busconfig>
              <type>system</type>
              <listen>unix:path={sock}</listen>
              <auth>EXTERNAL</auth>
              <apparmor mode="disabled"/>
              <policy context="default">
                <allow own="*"/>
                <allow send_destination="*"/>
                <allow receive_sender="*"/>
                <allow eavesdrop="true"/>
                <allow send_type="signal"/>
              </policy>
            </busconfig>
            """))
    daemon = subprocess.Popen(
        ["dbus-daemon", "--config-file=" + cfg, "--nofork", "--nopidfile"],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    addr = "unix:path=" + sock
    try:
        deadline = time.monotonic() + 5
        while not os.path.exists(sock):
            if daemon.poll() is not None:
                err = daemon.stderr.read().decode("utf-8", "replace")
                print("FAIL dbus-daemon exited", err)
                return 1
            if time.monotonic() > deadline:
                print("FAIL dbus-daemon did not listen")
                return 1
            time.sleep(0.02)
        return run_client(addr, helper, dbus, GLib)
    finally:
        if daemon.poll() is None:
            daemon.send_signal(signal.SIGTERM)
            try:
                daemon.wait(timeout=2)
            except subprocess.TimeoutExpired:
                daemon.kill()
        shutil.rmtree(tmp, ignore_errors=True)


def run_client(addr: str, helper: str, dbus, GLib) -> int:
    bus = dbus.bus.BusConnection(addr)
    released = threading.Event()
    rearmed = threading.Event()
    holds = {"n": 0, "fds": []}

    class Logind(dbus.service.Object):
        def __init__(self, connection):
            super().__init__(connection, "/org/freedesktop/login1")

        @dbus.service.method("org.freedesktop.login1.Manager",
                             in_signature="ssss", out_signature="h",
                             sender_keyword="sender")
        def Inhibit(self, what, who, why, mode, sender=None):
            if what != "sleep" or who != "fp5-qtee" or mode != "delay":
                raise dbus.exceptions.DBusException(
                    "bad inhibit", name="org.fp5.Test.BadInhibit")
            if why != "flush RPMB before suspend":
                raise dbus.exceptions.DBusException(
                    "bad why", name="org.fp5.Test.BadInhibit")
            r, w = os.pipe()
            holds["n"] += 1
            holds["fds"].append(r)
            which = holds["n"]

            def on_hup(fd, cond, n=which):
                if n == 1:
                    released.set()
                else:
                    rearmed.set()
                return False

            # UnixFd dups. Close this write end so HUP means the client
            # dropped the inhibitor fd.
            wrapped = dbus.types.UnixFd(w)
            os.close(w)
            GLib.io_add_watch(r, GLib.IO_HUP | GLib.IO_ERR, on_hup)
            return wrapped

        @dbus.service.signal("org.freedesktop.login1.Manager", signature="b")
        def PrepareForSleep(self, going):
            pass

    name = dbus.service.BusName("org.freedesktop.login1", bus, do_not_queue=True)
    obj = Logind(bus)
    loop = GLib.MainLoop()
    threading.Thread(target=loop.run, daemon=True).start()

    env = os.environ.copy()
    env["DBUS_SYSTEM_BUS_ADDRESS"] = addr
    # Do not inherit a session bus that the helper might prefer.
    env.pop("DBUS_SESSION_BUS_ADDRESS", None)
    child = subprocess.Popen(
        [helper], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1)
    lines = []

    def reader():
        assert child.stdout is not None
        for line in child.stdout:
            lines.append(line.rstrip("\n"))

    threading.Thread(target=reader, daemon=True).start()

    def wait_line(prefix: str, seconds: float) -> str:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            for line in lines:
                if line.startswith(prefix):
                    return line
            if child.poll() is not None:
                break
            time.sleep(0.02)
        print("FAIL waiting for", prefix)
        print("\n".join(lines))
        return ""

    try:
        if not wait_line("HELD", 5):
            return 1
        if holds["n"] != 1:
            print("FAIL inhibit count", holds["n"])
            return 1
        GLib.idle_add(lambda: obj.PrepareForSleep(True) or False)
        if not wait_line("QUEUED", 5):
            return 1
        if not released.wait(3):
            print("FAIL inhibitor not released")
            print("\n".join(lines))
            return 1
        GLib.idle_add(lambda: obj.PrepareForSleep(False) or False)
        got = wait_line("RAN ", 5)
        if not got:
            return 1
        if "queued=1" not in got or "rc=0" not in got:
            print("FAIL", got)
            return 1
        if not rearmed.wait(3) and holds["n"] < 2:
            print("FAIL inhibitor not re-armed", holds["n"])
            print("\n".join(lines))
            return 1
        rc = child.wait(timeout=5)
        if rc != 0:
            print("FAIL helper exit", rc)
            print("\n".join(lines))
            return 1
        text = "\n".join(lines)
        for needle in (
            "quiesce: inhibitor held",
            "quiesce: drained in",
            "quiesce: inhibitor released",
            "quiesce: inhibitor re-armed",
            "quiesce: resume, queued=1",
        ):
            if needle not in text:
                print("FAIL missing log", needle)
                print(text)
                return 1
        print("ok")
        return 0
    finally:
        loop.quit()
        if child.poll() is None:
            child.kill()
        # name and obj stay until process exit
        del name
        del obj


if __name__ == "__main__":
    sys.exit(main())
