#!/usr/bin/env python3
"""While the Phosh seat is locked, match once.

The session stays armed with the panel off, so the wake press is a new
edge on a sensor calibrated with no finger. A finger already down at
arm is captured by that session. A real AUTH HIT keeps its fid and that
session. logind is asked once the panel is on, or within 4 s of the hit
if DSI was off. The fingerprint path does not turn the panel on. A hit
that leaves the panel off does not unlock. A miss while the panel stays
off is not a strike and does not wake the screen. An all-zero miss keeps
this process, so the next press is matched without calibrating again. A
miss with a nonzero score ends it. Only a hit can unlock. Does not load
qsee_fingerpr and does not use the Phosh PAM stack.
"""

from __future__ import annotations

import collections
import os
import queue
import re
import signal
import subprocess
import threading
import time
from pathlib import Path
from typing import Callable, Iterable

import fp5_qtee_transport
from fp5_qtee_haptic import Haptic

SESSION_CANDIDATES = (
    Path("/usr/libexec/fp5-qtee/fp5-qtee-session"),  # package / sysext
    Path("/home/user/fp5-qtee-keep/session/fp5-qtee-session"),
    Path("/tmp/fp5-qtee/fp5-qtee-session"),
)
LOAD_SCRIPT = Path("/home/user/fp5-qtee-keep/load-qcomtee.sh")
FIRMWARE = os.environ.get("FP5_QTEE_FW_DIR", "/var/lib/firmware/qsee")
LOG_DIR = Path(
    os.environ.get("FP5_QTEE_LOG_DIR")
    or ("/home/user/fp5-qtee-keep/logs" if Path("/home/user/fp5-qtee-keep").is_dir()
        else str(Path.home() / ".local/state/fp5-qtee/logs"))
)
OLD_DRIVER = Path("/sys/module/qsee_fingerpr")
DSI_DPMS = Path("/sys/class/drm")
BACKLIGHT = Path("/sys/class/backlight/ae94000.dsi.0/bl_power")
POISON = {0, 0xAAAAAAAA, 0xA5A5A5A5}
# Panel state is a sysfs read, so it is cheap to look at often. LockedHint
# needs a loginctl process, so it is asked less often.
PANEL_POLL_S = 0.2
LOCK_POLL_S = 1.0
SESSION_ID_TTL_S = 30.0
# The power key is the sensor, so the finger that is already down when the
# first listen after panel-on arms is not a try. The session does not say
# "already down"; it logs AUTH arm and then REAL DOWN. That down is within
# about 300 ms when the IRQ is already pending, and the work-mode command
# sits between the arm line and the wait, so the default grace is 1 s from
# the arm line (not from panel-on). Only that first no-match is ignored,
# and only when every verify score on it was 0. A no-match that already
# scored anything other than 0 is a real try. A later press counts, even
# a quick one. A hit still unlocks.
WAKE_GRACE_S = float(os.environ.get("FP5_QTEE_WAKE_GRACE_MS", "1000")) / 1000.0
# One LockedHint miss while a session is already armed is not a reason to
# drop it. The reading has to stay unlocked or unknown this long.
# A locked -> unlocked change counts as the PIN only after the unlocked
# reading has held this long too. A flicker back does not.
LOCK_FLICKER_S = 2.0
_SCORE = re.compile(r"FtVerifySubTemplate\(\) score = (-?\d+)")
# A wake hit can be printed before sysfs says the panel is on. A miss
# uses this short check. A miss that leaves the panel off is not a strike.
PANEL_WAKE_WAIT_S = 1.0
# A hit while DSI is off keeps its fid and the session that matched.
# Wait this long for the panel. Do not start another session during the
# wait: that runs calibration again. Do not turn the panel on from here.
PANEL_HIT_WAIT_S = 4.0
# One unlock process may stay armed this long. follow() stops it when the
# seat unlocks. A shorter budget resets and calibrates again while a wake
# finger can already be down.
UNLOCK_HOLD_S = 1800
_HIT = re.compile(r"^AUTH HIT (\d+) .* fid=(\d+) ")
_ARM = re.compile(r"^AUTH \d+ arm ")
# auth_once prints these after a real finger-down (itype 0x2):
#   AUTH FAIL <n> itype=0x2 ...   the image was scored and did not match
#   AUTH <n> empty avgv=...       the finger was too light or partial
# An AUTH FAIL with itype 0x0 is the arm command failing, not a press.
_NOMATCH = re.compile(r"^AUTH FAIL \d+ itype=0x2 ")
_PARTIAL = re.compile(r"^AUTH \d+ empty ")
_DOWN = re.compile(r"^AUTH \d+ REAL DOWN ")
# The finger left before any in-range frame (Android: "finger touched but
# is leaving too fast"). Not a strike: nothing was scored.
_TOOFAST = re.compile(r"^AUTH \d+ toofast ")
# Keep the warm session loaded after an unlock (no ~1 s reload on the
# next lock). It is quit as soon as the Finger app is running, which
# needs the sensor to itself. FP5_QTEE_KEEP_WARM=0 restores quit-on-unlock.
KEEP_WARM = os.environ.get("FP5_QTEE_KEEP_WARM", "1") != "0"
# fp5-fprintd (run0/polkit fingerprint) creates this from Claim to Release
# while the seat is unlocked. A kept session is quit when it shows up, like
# for the Finger app, so fprintd's VerifyStart finds the sensor free.
FPRINTD_WANT = Path(os.environ.get("FP5_QTEE_FPRINTD_WANT", "/run/fp5-fprintd/want-sensor"))
APP_SCAN_S = 1.0
# Buzz the wake-press miss (first no-match right after panel-on) instead
# of dropping it silently. It still is not a strike.
WAKE_MISS_BUZZ = os.environ.get("FP5_QTEE_WAKE_MISS_BUZZ", "1") != "0"
# In the dark, a too-fast tap buzzes at most this often (pocket guard).
DARK_TOOFAST_EVERY_S = 10.0
# Named fbcli events. The fingerprint waveforms live in fp5_qtee_haptic
# (one 20 ms click, or two 30 ms pulses). These stay so a drop-in can
# still name an event; an empty name plays nothing through fbcli.
MISS_EVENT = os.environ.get("FP5_QTEE_MISS_EVENT", "bell-terminal")
HIT_EVENT = os.environ.get("FP5_QTEE_HIT_EVENT", "")
FEEDBACK_APP_ID = "org.fp5.qtee"
# Android's lockout (AOSP FingerprintService): 5 rejected fingers lock the
# sensor for 30 s, 20 lock it until the PIN is used.
LOCKOUT_EVERY = 5
LOCKOUT_S = 30.0
LOCKOUT_PERMANENT = 20
# Android also wants the PIN after a restart and at least every 72 h.
PIN_MAX_AGE_S = 72 * 3600.0
# A locked->unlocked change this soon after our own unlock-session is ours,
# not the PIN. Phosh clears LockedHint a little after logind unlocks.
OUR_UNLOCK_GRACE_S = 10.0
REQUIRE_PIN = os.environ.get("FP5_QTEE_REQUIRE_PIN_AFTER_BOOT", "1") != "0"
# The graphical login after boot (greetd, the user's password) counts as
# the PIN, as on Android, where the first unlock after boot is the PIN.
# Only when the watcher finds no PIN yet, logind says the session is
# unlocked, and the session began at most LOGIN_PIN_MAX_AGE_S ago, so a
# watcher restart later in the session gets nothing. 0 turns it off.
LOGIN_PIN = os.environ.get("FP5_QTEE_LOGIN_PIN", "1") != "0"
LOGIN_PIN_MAX_AGE_S = 120.0
# Short, Android-like. Phosh's lock screen shows only the summary.
POLICY_TEXT = {
    "pin-after-boot": "PIN required after restart.",
    "pin-72h": "PIN required for additional security.",
    "lockout": "Too many attempts. Try again in 30 seconds or use PIN.",
    "lockout-permanent": "Too many attempts. Use PIN.",
    "no-state": "Fingerprint off: lockout state can't be saved. Use PIN.",
}
MISS_TEXT = {
    "nomatch": "Not recognized. Try again or use PIN.",
    "partial": "Finger not read. Cover the whole sensor.",
    "toofast": "Finger moved too fast. Try again.",
}
APP_NAME = "Fingerprint"
# Running out of finger tries. These notices are critical: Phosh turns the
# screen on and keeps them on the lock screen until we close them.
LOCKOUT_REASONS = ("lockout", "lockout-permanent")
URGENT_TEXTS = frozenset(POLICY_TEXT[r] for r in LOCKOUT_REASONS)
# Warm mode keeps one "serve" session loaded while the phone is locked,
# so a wake only has to arm the sensor. Opt in until it is proven on more
# phones: FP5_QTEE_WARM=1.
WARM = os.environ.get("FP5_QTEE_WARM", "0") == "1"
# Screen-off arming. Default off: the focaltech IRQ (gpio34) is not a
# wakeup source, so a dark press cannot resume s2idle. The kernel change
# that would make it one is enable_irq_wake() on that IRQ. This tree does
# not patch the kernel. A hit never writes the backlight or DSI power
# files. The power key turns the panel on. A miss never unlocks.
DARK_ARM = os.environ.get("FP5_QTEE_DARK_ARM", "0") == "1"
# Touch-to-wake (fp-wake): needs focaltech_fp_life 0.8-wake, which makes
# the IRQ a wakeup source (enable_irq_wake on gpio34, PDC pin 77). Implies
# warm mode and dark arming. A delay inhibitor makes sure the sensor is
# armed (finger-detect mode) before the system sleeps. FP5_QTEE_WAKE_HOLD_S
# (default 0, off) adds a short block inhibitor after each locked resume;
# off because gsd-power does not retry a refused suspend. A hit in the
# dark unlocks and then asks Phosh to turn the screen on
# (org.gnome.ScreenSaver.SetActive false).
# Phosh also emits WakeUpScreen on every resume, so a focaltech IRQ with
# no finger lights the panel. FP5_QTEE_SPURIOUS_FP_MS (default 1500, 0
# disables) is how long a locked fp-IRQ resume may stay up with no finger
# and no match. Then SetActive(true) blanks again. No buzz, no strike,
# and no resume block inhibitor, so sleep is not held for a glitch.
WAKE = os.environ.get("FP5_QTEE_WAKE", "0") == "1"
if WAKE:
    WARM = True
SLEEP_ARM_WAIT_S = 1.5
try:
    RESUME_HOLD_S = max(0, int(os.environ.get("FP5_QTEE_WAKE_HOLD_S", "0")))
except ValueError:
    RESUME_HOLD_S = 0


def spurious_window_s(raw: str | None, default_ms: float = 1500.0) -> float:
    """Seconds to wait for a finger after an fp-IRQ resume. 0 disables."""
    if raw is None or raw.strip() == "":
        return default_ms / 1000.0
    try:
        ms = float(raw)
    except ValueError:
        return default_ms / 1000.0
    if ms <= 0:
        return 0.0
    return ms / 1000.0


SPURIOUS_FP_S = spurious_window_s(os.environ.get("FP5_QTEE_SPURIOUS_FP_MS"))
_SLEEP_SIGNAL = re.compile(r"PrepareForSleep \((true|false),\)")
# After the panel goes off, ask LockedHint once a second this many times,
# so the session can load while the screen is dark. Then stay quiet.
OFF_LOCK_CHECKS = 10
WARM_RETRY_S = 5.0
# With logind's LockedHint signal, an unlocked phone with the panel on is
# asked only this often (a safety net); the signal makes a lock seen at
# once. Without the signal, a dark phone is asked this often until the
# session is loaded, so a late lock still preloads before the next wake.
UNLOCKED_LOCK_POLL_S = 15.0
DARK_LOCK_POLL_S = 10.0
_LOCK_SIGNAL = re.compile(r"LockedHint|\.Session\.(Lock|Unlock) ")


def should_arm(panel: bool, locked: bool, dark_arm: bool) -> bool:
    """Send auth while the panel is on, or in the dark when opted in."""
    if not locked:
        return False
    return panel or dark_arm


def should_wake_panel(hit: bool, panel_on_now: bool, dark_arm: bool) -> bool:
    """The fingerprint path does not turn the panel on.

    The power key does. A miss never does either. The arguments stay so
    callers can keep the old call shape.
    """
    del hit, panel_on_now, dark_arm
    return False


def request_panel_on(backlight: Path = BACKLIGHT, drm: Path = DSI_DPMS) -> None:
    """Best-effort panel on. This does not wake a suspended CPU.

    bl_power 0 is FB_BLANK_UNBLANK. dpms "on" is the DRM power mode. Until
    enable_irq_wake() is set on the focaltech IRQ (gpio34), a press while
    the CPU is in s2idle never reaches this.
    """
    try:
        backlight.write_text("0")
    except OSError:
        pass
    if not drm.is_dir():
        return
    for path in sorted(drm.glob("card*-DSI-*/dpms")):
        try:
            path.write_text("on\n")
        except OSError:
            pass


def sleep_signal(line: str) -> bool | None:
    """True for PrepareForSleep(true), False for (false), else None."""
    match = _SLEEP_SIGNAL.search(line)
    if match is None:
        return None
    return match.group(1) == "true"


def screen_on_args() -> list[str]:
    """Phosh: SetActive(false) turns power save off. Lock state is kept."""
    return ["gdbus", "call", "--session", "--dest", "org.gnome.ScreenSaver",
            "--object-path", "/org/gnome/ScreenSaver",
            "--method", "org.gnome.ScreenSaver.SetActive", "false"]


def screen_off_args() -> list[str]:
    """Phosh: SetActive(true) blanks. Lock state is kept.

    handle_set_active -> screen_saver_set_active -> phosh_shell_enable_power_save.
    The primary monitor going off drops the suspend delay inhibitor Phosh
    took in on_logind_prepare_for_sleep (notify_active_changed). Writing
    bl_power or dpms would race that path.
    """
    return ["gdbus", "call", "--session", "--dest", "org.gnome.ScreenSaver",
            "--object-path", "/org/gnome/ScreenSaver",
            "--method", "org.gnome.ScreenSaver.SetActive", "true"]


def inhibit_args(mode: str, seconds: int | None) -> list[str]:
    """systemd-inhibit holding a sleep lock until killed (or seconds)."""
    hold = ["sleep", "infinity"] if seconds is None else ["sleep", str(seconds)]
    return ["systemd-inhibit", "--what=sleep", f"--mode={mode}",
            "--who=fp5-qtee-unlock", "--why=fingerprint touch-to-wake",
            *hold]


class Inhibitor:
    """One systemd-inhibit child. take() is idempotent; release() kills it."""

    def __init__(self, mode: str, seconds: int | None = None,
                 spawn: Callable[[list[str]], "subprocess.Popen[bytes]"] | None = None) -> None:
        self.mode = mode
        self.seconds = seconds
        self.proc: subprocess.Popen[bytes] | None = None
        self._spawn = spawn or (lambda argv: subprocess.Popen(
            argv, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL))

    def held(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def take(self) -> bool:
        if self.held():
            return True
        try:
            self.proc = self._spawn(inhibit_args(self.mode, self.seconds))
        except OSError:
            self.proc = None
            return False
        return True

    def release(self) -> None:
        if self.proc is None:
            return
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=2)
        self.proc = None


def hit_fid(line: str) -> int | None:
    match = _HIT.match(line.strip())
    if match is None:
        return None
    fid = int(match.group(2))
    if fid in POISON:
        return None
    return fid


def hit_attempt(line: str) -> int | None:
    """Attempt number on an AUTH HIT line, or None when it is not one."""
    match = _HIT.match(line.strip())
    if match is None:
        return None
    return int(match.group(1))


def armed(line: str) -> bool:
    return _ARM.match(line.strip()) is not None


def is_down(line: str) -> bool:
    return _DOWN.match(line.strip()) is not None


def finger_line(line: str) -> bool:
    """True when this session line means a finger was on the sensor.

    A match, a scored miss, a partial read, a too-fast tap, or REAL DOWN.
    A bare IRQ ("skip leftover") is not a finger. AUTH FAIL itype=0x0 is
    the arm command failing, and miss_kind already ignores it.
    """
    text = line.strip()
    return (is_down(text) or is_toofast(text) or text.startswith("AUTH HIT ")
            or miss_kind(text) is not None)


def wake_press(down_at: float, arm_at: float | None,
               grace_s: float = WAKE_GRACE_S) -> bool:
    """True when finger-down is within grace_s of this listen's arm.

    arm_at is the watcher clock when the AUTH arm line was read. None
    means this press is not the wake press: no arm yet, or not the first
    listen after the panel came on.
    """
    if arm_at is None or grace_s <= 0:
        return False
    return down_at <= arm_at + grace_s


def verify_score(line: str) -> int | None:
    """FtVerifySubTemplate score on this line, or None when it has none."""
    match = _SCORE.search(line)
    if match is None:
        return None
    return int(match.group(1))


def consume_wake(claimed: bool, at: float, arm_at: float | None,
                 grace_s: float = WAKE_GRACE_S, nonzero: bool = False,
                 ) -> tuple[bool, bool]:
    """(ignore this no-match, claimed after).

    Only the first no-match of the first listen after panel-on, and only
    when that finger-down is within grace_s of that listen's arm and no
    verify score on the press was non-zero. The caller passes arm_at for
    that listen and None after it. A later press is a real try, even
    when it is quick. nonzero still claims the wake slot.
    """
    if claimed or not wake_press(at, arm_at, grace_s):
        return False, claimed
    if nonzero:
        return False, True
    return True, True


def armed_hold(armed: bool, reason: str, bad_since: float | None,
               now: float, hold_s: float = LOCK_FLICKER_S,
               ) -> tuple[bool, float | None]:
    """(stop now, bad_since).

    seat-unlocked and lock-unknown have to last hold_s once the session
    has armed. Anything else, and a lock miss before arm, stops at once.
    """
    if not armed or reason not in ("lock unknown", "seat unlocked"):
        return True, None
    if bad_since is None:
        return False, now
    if now - bad_since >= hold_s:
        return True, bad_since
    return False, bad_since


def listen_done_text(outcome: str, why: str | None) -> str:
    """Watcher line for the end of one listen. A stop always names why."""
    if outcome == "stop":
        return f"listen done stop: {why or 'unspecified'}"
    if outcome == "error" and why:
        return f"listen done error: {why}"
    return f"listen done {outcome}"


def await_panel(panel: Callable[[], bool], wait_s: float,
                wanted: Callable[[], bool],
                sleep: Callable[[float], None] = time.sleep,
                clock: Callable[[], float] = time.monotonic) -> bool:
    """True when the panel is on, or comes on within wait_s.

    Stops early when wanted() is false. wait_s <= 0 checks once.
    """
    if panel():
        return True
    if wait_s <= 0:
        return False
    deadline = clock() + wait_s
    while True:
        if not wanted():
            return False
        now = clock()
        if now >= deadline:
            return panel()
        sleep(min(0.05, deadline - now))
        if panel():
            return True


def lock_signal(line: str) -> bool:
    """A gdbus monitor line saying a session's lock state changed."""
    return _LOCK_SIGNAL.search(line) is not None


class LockSignals:
    """logind lock changes, from one idle `gdbus monitor` process.

    Only a hint to ask LockedHint now; the lock state itself is always read
    with loginctl. If gdbus is missing or exits, alive is False and the
    loop falls back to polling.
    """

    def __init__(self, argv: list[str] | None = None) -> None:
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.alive = False
        self.sleep_events: list[bool] = []
        self.proc: subprocess.Popen[str] | None = None
        try:
            self.proc = subprocess.Popen(
                argv or ["gdbus", "monitor", "--system",
                         "--dest", "org.freedesktop.login1"],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
            )
        except OSError:
            return
        self.alive = True
        assert self.proc.stdout is not None
        threading.Thread(
            target=pump_lines, args=(self.proc.stdout, self.lines), daemon=True
        ).start()

    def poll(self) -> bool:
        """True if a lock change was signalled since the last poll."""
        seen = False
        while True:
            try:
                line = self.lines.get_nowait()
            except queue.Empty:
                break
            if line is None:
                self.alive = False
                break
            if lock_signal(line):
                seen = True
            ev = sleep_signal(line)
            if ev is not None:
                self.sleep_events.append(ev)
        return seen

    def take_sleep_events(self) -> list[bool]:
        """PrepareForSleep values seen by poll() since the last call."""
        out, self.sleep_events = self.sleep_events, []
        return out

    def close(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=2)
        if self.proc is not None:
            if self.proc.returncode is None:
                self.proc.wait(timeout=2)
            if self.proc.stdout is not None:
                try:
                    self.proc.stdout.close()
                except (OSError, ValueError):
                    pass
        self.alive = False


def is_toofast(line: str) -> bool:
    return _TOOFAST.match(line.strip()) is not None


def app_running(proc_root: Path = Path("/proc")) -> bool:
    """The Finger app (fp5-qtee-app.py) is running and may want the sensor."""
    try:
        entries = list(proc_root.iterdir())
    except OSError:
        return False
    for entry in entries:
        if not entry.name.isdigit():
            continue
        try:
            raw = (entry / "cmdline").read_bytes()
        except OSError:
            continue
        if b"fp5-qtee-app" in raw:
            return True
    return False


def fprintd_wants(marker: Path | None = None) -> bool:
    """fp5-fprintd holds a claim and asks for the sensor."""
    try:
        return (marker if marker is not None else FPRINTD_WANT).exists()
    except OSError:
        return False


def serve_running(ps_text: str) -> bool:
    """A watcher serve session is in `ps -eo pid,args` output."""
    for line in ps_text.splitlines():
        if "fp5-qtee-session" in line and " serve" in line:
            return True
    return False


def wait_serve_gone(timeout_s: float = 4.0,
                    ps: "Callable[[], str] | None" = None,
                    clock: Callable[[], float] = time.monotonic,
                    nap: Callable[[float], None] = time.sleep) -> bool:
    """For the Finger app: wait until the watcher quit its kept session.

    The watcher sees the app within APP_SCAN_S and quits. True once no
    serve session is left, False if one is still there after timeout_s.
    """
    def read_ps() -> str:
        try:
            return _run(["ps", "-eo", "pid,args"], timeout=3)
        except subprocess.TimeoutExpired:
            return ""

    reader = ps if ps is not None else read_ps
    end = clock() + timeout_s
    while serve_running(reader()):
        if clock() >= end:
            return False
        nap(0.2)
    return True


def take_line(warm: object) -> "str | None":
    """Next queued session line. Raises queue.Empty when there is none."""
    pending = getattr(warm, "pending", None)
    if pending:
        return pending.popleft()
    return warm.lines.get_nowait()  # type: ignore[attr-defined]


def miss_kind(line: str) -> str | None:
    """nomatch or partial for a real press that did not unlock, else None."""
    text = line.strip()
    if _NOMATCH.match(text):
        return "nomatch"
    if _PARTIAL.match(text):
        return "partial"
    return None


def keep_session(kind: str | None, nonzero: bool) -> bool:
    """An all-zero no-match stays in the process that already calibrated.

    A nonzero score, a partial read, and anything that is not a miss
    still end that process. The caller does not turn the panel on.
    """
    return kind == "nomatch" and not nonzero


def feedback_args(event: str) -> list[str] | None:
    """fbcli command for a feedbackd event, or None when turned off."""
    if not event:
        return None
    return ["fbcli", "-A", FEEDBACK_APP_ID, "-E", event]


def boottime() -> float:
    """Seconds since boot, counting suspend. Resets on reboot."""
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def default_pin_marker() -> Path | None:
    run = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    if not os.path.isdir(run):
        return None
    return Path(run) / "fp5-qtee-pin-ok"


def lockout_state_for(marker: Path | None) -> Path | None:
    """The lockout state lives next to the PIN marker, on the same tmpfs."""
    if marker is None:
        return None
    return marker.with_name("fp5-qtee-lockout")


def _write_atomic(path: Path, text: str) -> None:
    """Write a 0600 file so a crash mid-write never leaves half of it."""
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    fd = os.open(str(tmp), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


class UnlockPolicy:
    """When a finger may unlock. Pure state, so it can be tested.

    - The PIN must have been used once this boot, and within the last
      72 h. It is remembered in a file in XDG_RUNTIME_DIR, which is a
      tmpfs, so a reboot forgets it. The file holds CLOCK_BOOTTIME, so a
      wall-clock jump does not change the age.
    - Only a confirmed locked -> unlocked change between two LockedHint
      samples of the same session counts as the PIN, and only after the
      unlocked reading has held for LOCK_FLICKER_S. A return to locked
      or unknown before that drops it. An unknown sample (loginctl timed
      out, failed, or printed nothing) is never an unlock and breaks the
      chain. The first sample is never evidence of the PIN. A change
      within OUR_UNLOCK_GRACE_S of our own unlock is ours.
    - 5 rejected fingers in a row: 30 s lockout. 20: until the PIN.
      The count and the lockout end are kept in a state file next to the
      PIN marker, so a watcher crash or restart does not clear them.
      A state file that cannot be read, or a miss that cannot be saved,
      locks fingerprint unlock until the PIN (fail closed).
    - Only a scored non-match counts. A partial press does not.
    - With no state path the strikes would live only in this process.
      Finger unlock is refused until a path exists.
    """

    def __init__(self, require_pin: bool = REQUIRE_PIN,
                 marker: Path | None = None,
                 clock: Callable[[], float] = boottime,
                 state: Path | None = None) -> None:
        self.require_pin = require_pin
        self.marker = marker
        self.state = state
        self.clock = clock
        self.failed = 0
        self.locked_until = 0.0
        self.prev_locked: bool | None = None
        self._pin_at: float | None = None
        self._our_unlock_at: float | None = None
        # When the current unlocked hold started. None until a confirmed
        # locked -> unlocked sample that is not our own unlock.
        self._unlock_since: float | None = None
        # True while the newest strike count is not on disk.
        self._unsaved = False
        self._load_state()

    # -- persistence -------------------------------------------------

    def _load_state(self) -> None:
        if self.state is None:
            return
        try:
            text = self.state.read_text(encoding="utf-8")
        except FileNotFoundError:
            # No strikes saved. A PIN this boot writes the file, so a
            # PIN marker without it means it was removed: fail closed.
            if self.marker is not None and self.marker.exists():
                self.failed = LOCKOUT_PERMANENT
            return
        except OSError:
            self.failed = LOCKOUT_PERMANENT
            return
        parts = text.split()
        try:
            failed = int(parts[0])
            until = float(parts[1])
        except (IndexError, ValueError):
            self.failed = LOCKOUT_PERMANENT
            return
        if failed < 0:
            failed = LOCKOUT_PERMANENT
        self.failed = failed
        # Never wait longer than one timed lockout from now.
        self.locked_until = min(until, self.clock() + LOCKOUT_S)

    def _save_state(self) -> None:
        if self.state is None:
            self._unsaved = False
            return
        try:
            _write_atomic(self.state, f"{self.failed} {self.locked_until:.3f}\n")
        except OSError:
            self._unsaved = True
            return
        self._unsaved = False

    # -- PIN ---------------------------------------------------------

    def pin_at(self) -> float | None:
        if self.marker is not None:
            try:
                value = float(self.marker.read_text(encoding="utf-8").strip())
            except (OSError, ValueError):
                value = None
            # A value from the future is from an earlier boot.
            if value is not None and value <= self.clock():
                return value
            return None
        return self._pin_at

    def _pin_seen(self) -> None:
        now = self.clock()
        self._pin_at = now
        self.failed = 0
        self.locked_until = 0.0
        self._save_state()
        if self.marker is not None:
            try:
                _write_atomic(self.marker, f"{now:.3f}\n")
            except OSError:
                pass

    def pin_pending(self) -> bool:
        """A PIN unlock was seen and waits for its LOCK_FLICKER_S hold.

        Callers must ask LockedHint again soon (LOCK_POLL_S), or a short
        PIN unlock (unlock, glance, lock) is never credited.
        """
        return self._unlock_since is not None

    def forget_session(self) -> None:
        """A different (or unknown) session: no transition carries over."""
        self.prev_locked = None
        self._unlock_since = None

    def observe_lock(self, is_locked: bool | None) -> None:
        """Feed one LockedHint sample: True, False, or None for unknown."""
        was = self.prev_locked
        self.prev_locked = is_locked
        if is_locked is None or is_locked:
            self._unlock_since = None
            return
        # Unlocked now. The first sample of a hold needs a confirmed
        # locked sample right before it. A later sample credits the PIN
        # only after that hold has lasted LOCK_FLICKER_S.
        if self._unlock_since is not None:
            if self.clock() - self._unlock_since >= LOCK_FLICKER_S:
                self._unlock_since = None
                self._pin_seen()
            return
        if was is not True:
            return
        ours_at = self._our_unlock_at
        self._our_unlock_at = None
        if ours_at is not None and self.clock() - ours_at <= OUR_UNLOCK_GRACE_S:
            return
        self._unlock_since = self.clock()

    def credit_login(self, is_locked: bool | None, age_s: float | None) -> bool:
        """Count a fresh login as the PIN. True when it was credited.

        Only with no PIN on record, a confirmed unlocked session (unknown
        is not unlocked) and a session at most LOGIN_PIN_MAX_AGE_S old.
        Strikes and lockout stay as they are; the state file is written
        so a PIN marker never exists without it.
        """
        if not self.require_pin or self.pin_at() is not None:
            return False
        if is_locked is not False or age_s is None:
            return False
        if not 0.0 <= age_s <= LOGIN_PIN_MAX_AGE_S:
            return False
        now = self.clock()
        self._pin_at = now
        self._save_state()
        if self.marker is not None:
            try:
                _write_atomic(self.marker, f"{now:.3f}\n")
            except OSError:
                pass
        return True

    # -- fingers -----------------------------------------------------

    def on_hit(self) -> None:
        """Our unlock. It must not count as the PIN."""
        self.failed = 0
        self.locked_until = 0.0
        self._our_unlock_at = self.clock()
        self._save_state()

    def on_miss(self) -> None:
        self.failed += 1
        if self.failed % LOCKOUT_EVERY == 0:
            self.locked_until = self.clock() + LOCKOUT_S
        self._save_state()

    def why_not(self) -> str | None:
        """None when a finger may unlock now, else the reason."""
        if self.state is None:
            return "no-state"
        now = self.clock()
        if self.require_pin:
            at = self.pin_at()
            if at is None:
                return "pin-after-boot"
            if now - at > PIN_MAX_AGE_S:
                return "pin-72h"
        if self.failed >= LOCKOUT_PERMANENT:
            return "lockout-permanent"
        if self._unsaved and self.failed:
            # A restart would forget this strike. Do not risk it.
            return "lockout-permanent"
        if now < self.locked_until:
            return "lockout"
        return None


NOTIFY_DEST = ["--session", "--dest", "org.freedesktop.Notifications",
               "--object-path", "/org/freedesktop/Notifications"]


def gvariant_str(text: str) -> str:
    """A GVariant text-format string literal for gdbus call."""
    return "'" + text.replace("\\", "\\\\").replace("'", "\\'") + "'"


def notify_args(text: str, timeout_ms: int, transient: bool = False,
                urgent: bool = False, replaces: int = 0) -> list[str]:
    """gdbus Notify call that puts the message in the summary.

    The Phosh lock screen shows only the summary of a notification, so the
    sentence itself must be the summary. No body is passed. gdbus, not
    notify-send: BengalOS ships no libnotify-bin, and notify-send failing
    silently meant no notice ever appeared. Phosh's own notification
    vibration is turned off (x-phosh-fb-profile none); the watcher plays
    its own pattern. A non-transient notice stays in the lock screen list.
    """
    hints = [
        "'desktop-entry': <'org.fp5.qtee'>",
        "'x-phosh-fb-profile': <'none'>",
        f"'urgency': <byte {2 if urgent else 1}>",
    ]
    if transient:
        hints.append("'transient': <true>")
    return [
        "gdbus", "call", *NOTIFY_DEST,
        "--method", "org.freedesktop.Notifications.Notify",
        gvariant_str(APP_NAME), f"uint32 {max(0, int(replaces))}",
        gvariant_str("auth-fingerprint-symbolic"), gvariant_str(text), "''",
        "@as []", "{" + ", ".join(hints) + "}", f"int32 {int(timeout_ms)}",
    ]


def close_note_args(note_id: int) -> list[str]:
    return ["gdbus", "call", *NOTIFY_DEST,
            "--method", "org.freedesktop.Notifications.CloseNotification",
            f"uint32 {int(note_id)}"]


_NOTE_ID = re.compile(r"\(uint32 (\d+),\)")


def parse_note_id(out: str) -> int | None:
    """gdbus prints `(uint32 7,)` for Notify."""
    match = _NOTE_ID.search(out or "")
    return int(match.group(1)) if match else None


def pump_lines(stream: Iterable[str], out: "queue.Queue[str | None]") -> None:
    """Copy each line into the queue, then None at end of stream."""
    try:
        for line in stream:
            out.put(line)
    except (OSError, ValueError):
        pass
    out.put(None)


class Throttle:
    """Remembers a value and asks again only after ttl seconds."""

    def __init__(self, ttl: float, fetch: Callable[[], object],
                 clock: Callable[[], float] = time.monotonic) -> None:
        self._ttl = ttl
        self._fetch = fetch
        self._clock = clock
        self._at: float | None = None
        self._value: object = None

    def get(self) -> object:
        now = self._clock()
        if self._at is None or now - self._at >= self._ttl:
            self._value = self._fetch()
            self._at = now
        return self._value

    def forget(self) -> None:
        self._at = None


def screen_is_on(dpms: str | None, bl_power: str | None) -> bool:
    """Panel power. dpms Off means do not listen. Missing both means off."""
    if dpms is not None:
        return dpms.strip().lower() == "on"
    if bl_power is not None:
        return bl_power.strip() == "0"
    return False


def choose_phosh(props: dict[str, dict[str, str]]) -> str | None:
    """The seat session Phosh registered, preferring the active one."""
    fallback = None
    for sid, row in props.items():
        if row.get("Desktop") != "phosh":
            continue
        if row.get("Type") not in (None, "", "wayland"):
            continue
        if row.get("Active") == "yes":
            return sid
        fallback = sid
    return fallback


def is_locked(show_text: str) -> bool:
    return parse_locked(show_text) is True


def parse_locked(show_text: str) -> bool | None:
    """LockedHint from loginctl output: True, False, or None if absent."""
    for line in show_text.splitlines():
        line = line.strip()
        if line == "LockedHint=yes":
            return True
        if line == "LockedHint=no":
            return False
    return None


def session_bin() -> Path | None:
    for path in SESSION_CANDIDATES:
        if path.is_file() and os.access(path, os.X_OK):
            return path
    return None


def _run(args: list[str], timeout: float = 5) -> str:
    proc = subprocess.run(
        args, capture_output=True, text=True, timeout=timeout, check=False
    )
    return proc.stdout


def phosh_session_id() -> str | None:
    listed = _run(["loginctl", "list-sessions", "--no-legend"])
    props: dict[str, dict[str, str]] = {}
    for line in listed.splitlines():
        parts = line.split()
        if not parts:
            continue
        sid = parts[0]
        show = _run(
            [
                "loginctl",
                "show-session",
                sid,
                "-p",
                "Desktop",
                "-p",
                "Type",
                "-p",
                "Active",
            ]
        )
        row: dict[str, str] = {}
        for item in show.splitlines():
            if "=" in item:
                key, value = item.split("=", 1)
                row[key] = value
        props[sid] = row
    return choose_phosh(props)


def read_dpms() -> str | None:
    paths = sorted(DSI_DPMS.glob("card*-DSI-*/dpms"))
    if not paths:
        return None
    try:
        return paths[0].read_text(encoding="utf-8").strip()
    except OSError:
        return None


def read_bl_power() -> str | None:
    try:
        return BACKLIGHT.read_text(encoding="utf-8").strip()
    except OSError:
        return None


def panel_on() -> bool:
    return screen_is_on(read_dpms(), read_bl_power())


def locked(sid: str) -> bool | None:
    """LockedHint of sid. None when unknown: loginctl timed out, failed
    (for example a stale session id), or printed no LockedHint. Callers
    must treat None as neither locked nor unlocked."""
    try:
        proc = subprocess.run(
            ["loginctl", "show-session", sid, "-p", "LockedHint"],
            capture_output=True, text=True, timeout=5, check=False,
        )
    except (subprocess.TimeoutExpired, OSError):
        return None
    if proc.returncode != 0:
        return None
    return parse_locked(proc.stdout)


def parse_session_age(show_text: str, now_mono: float) -> float | None:
    """Seconds since the session began, from TimestampMonotonic. None if
    absent or unparsable. CLOCK_MONOTONIC, like logind's value."""
    for line in show_text.splitlines():
        if line.startswith("TimestampMonotonic="):
            try:
                usec = int(line.split("=", 1)[1])
            except ValueError:
                return None
            if usec <= 0:
                return None
            return now_mono - usec / 1e6
    return None


def session_age(sid: str) -> float | None:
    try:
        proc = subprocess.run(
            ["loginctl", "show-session", sid, "-p", "TimestampMonotonic"],
            capture_output=True, text=True, timeout=5, check=False,
        )
    except (subprocess.TimeoutExpired, OSError):
        return None
    if proc.returncode != 0:
        return None
    return parse_session_age(proc.stdout, time.monotonic())


def other_session_running(our_pid: int | None) -> bool:
    try:
        out = _run(["ps", "-eo", "pid,args"], timeout=3)
    except subprocess.TimeoutExpired:
        return False
    for line in out.splitlines():
        if "fp5-qtee-session" not in line:
            continue
        parts = line.split(None, 1)
        if not parts or not parts[0].isdigit():
            continue
        pid = int(parts[0])
        if our_pid is not None and pid == our_pid:
            continue
        return True
    return False


class UnlockWatcher:
    def __init__(self) -> None:
        self._log = None
        self._sid = Throttle(SESSION_ID_TTL_S, phosh_session_id)
        marker = default_pin_marker()
        self.policy = UnlockPolicy(marker=marker, state=lockout_state_for(marker))
        self.haptic = Haptic()
        # main() copies DARK_ARM onto this. Tests leave it off.
        self.dark_arm = False
        self._policy_sid: str | None = None
        self._told_reason: str | None = None
        # The policy notice on screen (lockout, PIN needed), so a new one
        # replaces it and an unlock or the end of a lockout closes it.
        self._note_id: int | None = None
        # The first listen after off -> on may ignore one no-match near
        # its arm line. Closed when that listen finishes after arming, so
        # a later press counts even when its own down is quick.
        self._wake_open = False
        self._arm_at: float | None = None
        self._wake_claimed = False
        self._listen_why: str | None = None
        # Set by listen_once to the throttled LockedHint read. follow()
        # uses it only to name a stop. Tests leave it unset.
        self._lock_state: Callable[[], object] | None = None
        # None until the first sample, so a panel that is already on at
        # start is not treated as a wake.
        self._panel_was_on: bool | None = None
        self._clock: Callable[[], float] = time.monotonic
        # The login-as-PIN check runs once, on the first known LockedHint.
        self.login_pin_on = LOGIN_PIN
        self._login_checked = False
        self._session_age: Callable[[str], float | None] = session_age

    def _note_panel(self, on: bool, saw_arm: bool) -> bool:
        """Record panel state. A rise before this listen arms opens the
        wake window. A rise after arm does not: that press is the one
        the session was already waiting for, and it is scored.
        """
        was = self._panel_was_on
        rose = bool(on and was is False)
        if rose and not saw_arm:
            self._wake_open = True
            self._arm_at = None
            self._wake_claimed = False
        self._panel_was_on = on
        return rose

    def note(self, text: str) -> None:
        now = time.time()
        stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(now))
        stamp += f".{int(now * 1000) % 1000:03d}"
        line = f"{stamp} {text}\n"
        try:
            LOG_DIR.mkdir(parents=True, exist_ok=True)
            with (LOG_DIR / "unlock-watcher.log").open("a", encoding="utf-8") as handle:
                handle.write(line)
        except OSError:
            pass

    def notify(self, text: str) -> None:
        urgent = text in URGENT_TEXTS
        try:
            proc = subprocess.run(
                notify_args(text, 0 if urgent else 6000, urgent=urgent,
                            replaces=self._note_id or 0),
                capture_output=True,
                text=True,
                check=False,
                timeout=3,
            )
        except (OSError, subprocess.TimeoutExpired):
            return
        note_id = parse_note_id(proc.stdout)
        if note_id is not None:
            self._note_id = note_id

    def close_note(self) -> None:
        note_id, self._note_id = self._note_id, None
        if note_id is not None:
            self._background(close_note_args(note_id))

    def tell_policy(self, reason: str) -> None:
        """Say once why the finger is not taken. Lockouts also buzz."""
        self._told_reason = reason
        self.note(f"not listening: {reason}")
        self.notify(POLICY_TEXT[reason])
        if reason in LOCKOUT_REASONS:
            self.tell_lockout()

    def policy_clear(self) -> None:
        """The finger is taken again (or the phone unlocked): drop the notice."""
        if self._told_reason is not None or self._note_id is not None:
            self.close_note()
        self._told_reason = None

    def tell_lockout(self) -> None:
        """Three long pulses, after the 5th miss's double click has ended."""
        def go() -> None:
            time.sleep(0.4)
            self.haptic.play_sync("lockout")
        threading.Thread(target=go, daemon=True).start()

    def _background(self, args: list[str]) -> None:
        def go() -> None:
            try:
                subprocess.run(
                    args,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=False,
                    timeout=5,
                )
            except (OSError, subprocess.TimeoutExpired):
                pass

        threading.Thread(target=go, daemon=True).start()

    def feedback(self, event: str) -> None:
        """Haptic through feedbackd, so the user's profile applies."""
        args = feedback_args(event)
        if args is not None:
            self._background(args)

    def haptic_prepare(self) -> None:
        """Read the feedback profile and open the motor before a match."""
        prepare = getattr(self.haptic, "prepare", None)
        if prepare is not None:
            prepare()

    def tell_hit(self) -> None:
        """The Android confirm click. Nothing extra is added for lockout."""
        self.haptic.play("success")

    def tell_miss(self, kind: str) -> None:
        """A finger was read and did not unlock. Say so right away.

        A partial press uses the same double pulse as a mismatch. The
        silent profile plays nothing. Lockout does not add a third pattern;
        the miss that reached 5 still plays this one.
        """
        self.note(f"miss {kind}")
        self.haptic.play("miss")
        # Transient, so misses do not pile up in the notification list.
        self._background(notify_args(MISS_TEXT[kind], 2500, transient=True))

    def tell_toofast(self) -> None:
        """A short triple tick: the finger left before it could be read."""
        self.note("miss toofast")
        self.haptic.play("toofast")
        self._background(notify_args(MISS_TEXT["toofast"], 2000, transient=True))

    def tell_wake_miss(self) -> None:
        """The wake-press no-match: buzz, but it is not a strike."""
        self.haptic.play("miss")

    def session_id(self) -> str | None:
        sid = self._sid.get()
        if sid is None:
            # Phosh may just have registered. Ask again next time.
            self._sid.forget()
        if sid != self._policy_sid:
            # LockedHint changes of another session say nothing about
            # this one.
            self._policy_sid = sid  # type: ignore[assignment]
            self.policy.forget_session()
        return sid  # type: ignore[return-value]

    def login_pin(self, sid: str | None, state: bool | None) -> None:
        """Once per watcher: a fresh, unlocked login counts as the PIN."""
        if self._login_checked or sid is None or state is None:
            return
        self._login_checked = True
        pol = self.policy
        if not self.login_pin_on or not pol.require_pin or pol.pin_at() is not None:
            return
        if state is not False:
            return
        if pol.credit_login(state, self._session_age(sid)):
            self.note(f"pin credited: fresh login (session {sid})")

    def lock_state(self, sid: str) -> bool | None:
        """locked(sid), feeding the policy. Unknown re-reads the session id."""
        state = locked(sid)
        self.policy.observe_lock(state)
        self.login_pin(sid, state)
        if state is None:
            self._sid.forget()
        return state

    def still_wanted(self, sid: str, lock_check: Throttle) -> bool:
        """Checked while a session waits for a finger.

        The panel is read every time. LockedHint is asked at most once
        per LOCK_POLL_S, because each ask is a loginctl process.
        """
        if OLD_DRIVER.is_dir():
            return False
        # Stay armed while locked with the panel off. The wake press is
        # then a new edge on a sensor calibrated with no finger.
        # Unknown (None) is not locked. follow() holds one flicker of
        # that once the session has armed, then stops and names why.
        return lock_check.get() is True

    def _unwanted_reason(self) -> str:
        """Why wanted() is false. 'not wanted' when the caller gave no lock read."""
        if OLD_DRIVER.is_dir():
            return "qsee_fingerpr loaded"
        get = self._lock_state
        if get is None:
            return "not wanted"
        state = get()
        if state is None:
            return "lock unknown"
        if state is False:
            return "seat unlocked"
        return "not wanted"

    def hold_unwanted(self, armed_now: bool, bad_since: float | None,
                      noted: bool) -> tuple[bool, float | None, bool]:
        """wanted() is already false. (stop, bad_since, noted)."""
        reason = self._unwanted_reason()
        stop, bad_since = armed_hold(
            armed_now, reason, bad_since, self._clock()
        )
        if stop:
            self._listen_why = reason
            return True, bad_since, noted
        if not noted:
            self.note(f"holding armed session: {reason}")
            noted = True
        return False, bad_since, noted

    def screen_on(self) -> None:
        """Ask Phosh to leave power save (screen on). Best effort."""
        try:
            proc = subprocess.run(screen_on_args(), check=False, timeout=3,
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
            self.note(f"screen on (phosh) exit {proc.returncode}")
        except (subprocess.TimeoutExpired, OSError):
            self.note("screen on (phosh) failed")

    def screen_off(self) -> None:
        """Ask Phosh to blank (power save on). Best effort. Stays locked."""
        try:
            proc = subprocess.run(screen_off_args(), check=False, timeout=3,
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
            self.note(f"screen off (phosh) exit {proc.returncode}")
        except (subprocess.TimeoutExpired, OSError):
            self.note("screen off (phosh) failed")

    def wake_panel(self) -> None:
        """Ask the panel to come on. Never called for a miss."""
        request_panel_on()

    def unlock(self, sid: str, fid: int) -> bool:
        """Ask logind to unlock. True only when that command exits 0.

        A timeout or a nonzero status is a failed unlock. The caller
        must not clear strikes, buzz, or record a success.
        """
        self.note(f"unlock session {sid} fid {fid}")
        try:
            proc = subprocess.run(
                ["loginctl", "unlock-session", sid],
                check=False,
                timeout=5,
            )
        except (subprocess.TimeoutExpired, OSError):
            self.note(f"unlock session {sid} failed")
            return False
        if proc.returncode != 0:
            self.note(f"unlock session {sid} exit {proc.returncode}")
            return False
        return True

    def spawn(self, binary: Path) -> subprocess.Popen[str]:
        # BengalOS: socket-activated system service (no sudo). Nura: sudo -n.
        return fp5_qtee_transport.spawn(
            binary, "unlock", FIRMWARE, stdin=False, hold_s=UNLOCK_HOLD_S
        )

    def prepare(self) -> str | None:
        """Load qcomtee if needed. Returns an outcome to stop with, or None."""
        if LOAD_SCRIPT.is_file() and fp5_qtee_transport.transport() == "sudo":
            loaded = subprocess.run(
                ["sudo", "-n", str(LOAD_SCRIPT)],
                check=False,
                timeout=40,
            )
            if loaded.returncode != 0:
                self.note(f"load-qcomtee exit {loaded.returncode}")
                return "error"
        if OLD_DRIVER.is_dir():
            self.note("qsee_fingerpr loaded; not listening")
            return "stop"
        return None

    def listen_once(self, sid: str) -> str:
        """Run one unlock attempt. Returns hit, miss, stop, or error."""
        binary = session_bin()
        if binary is None:
            return "error"
        self._listen_why = None
        self._lock_state = None
        early = self.prepare()
        if early == "stop":
            self._listen_why = "qsee_fingerpr loaded"
            return early
        if early == "error":
            self._listen_why = "qcomtee load failed"
            return early
        if early is not None:
            return early
        lock_check = Throttle(LOCK_POLL_S, lambda: locked(sid))
        self._lock_state = lock_check.get
        return self.follow(
            sid,
            self.spawn(binary),
            lambda: self.still_wanted(sid, lock_check),
            panel=panel_on,
        )

    def follow(self, sid: str, proc: subprocess.Popen[str],
               wanted: Callable[[], bool], poll_s: float = PANEL_POLL_S,
               panel: Callable[[], bool] | None = None,
               wake_wait_s: float = PANEL_WAKE_WAIT_S,
               hit_wait_s: float = PANEL_HIT_WAIT_S,
               sleep: Callable[[float], None] = time.sleep,
               clock: Callable[[], float] = time.monotonic) -> str:
        """Read the session's lines until a hit, its exit, or not wanted.

        The session prints nothing while it waits for a finger, so the
        wait is on a queue with a timeout. Each timeout re-checks the
        lock. Unlocking with the PIN stops the session. The panel going
        off does not: the wake press has to land on an armed sensor.
        panel is None in tests, which score as if the screen were on.
        A hit keeps its fid and this process, and unlocks when the panel
        is on or comes on within hit_wait_s. Nothing here turns the panel
        on. A miss that leaves it off is not a strike. An all-zero miss
        keeps reading this process. A nonzero miss ends when it exits.
        """
        LOG_DIR.mkdir(parents=True, exist_ok=True)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        path = LOG_DIR / f"finger-unlock-{stamp}.txt"
        lines: queue.Queue[str | None] = queue.Queue()
        assert proc.stdout is not None
        reader = threading.Thread(
            target=pump_lines, args=(proc.stdout, lines), daemon=True
        )
        reader.start()
        outcome = "miss"
        down_at: float | None = None
        saw_arm = False
        press_nz = False
        bad_since: float | None = None
        held_note = False
        with path.open("w", encoding="utf-8") as log:
            while True:
                try:
                    line = lines.get(timeout=poll_s)
                except queue.Empty:
                    if panel is not None:
                        self._note_panel(panel(), saw_arm)
                    if not wanted():
                        stop, bad_since, held_note = self.hold_unwanted(
                            saw_arm, bad_since, held_note
                        )
                        if stop:
                            outcome = "stop"
                            break
                        continue
                    bad_since = None
                    held_note = False
                    continue
                if line is None:
                    break
                if panel is not None:
                    self._note_panel(panel(), saw_arm)
                log.write(line)
                log.flush()
                if armed(line):
                    saw_arm = True
                    press_nz = False
                    if self._wake_open and self._arm_at is None:
                        self._arm_at = self._clock()
                        down_at = None
                if is_down(line):
                    down_at = self._clock()
                    self.haptic_prepare()
                    press_nz = False
                score = verify_score(line)
                if score not in (None, 0):
                    press_nz = True
                fid = hit_fid(line)
                if fid is not None:
                    at = self._clock() if down_at is None else down_at
                    if self._wake_open and wake_press(at, self._arm_at):
                        self._wake_claimed = True
                    # PIN unlock, or the seat is no longer one we may listen on.
                    if not wanted():
                        self._listen_why = self._unwanted_reason()
                        outcome = "stop"
                        break
                    # Keep this fid and this process. Another listen would
                    # calibrate again. The power key turns DSI on.
                    if panel is not None and not panel():
                        self.note(f"hit held fid {fid}: waiting for panel")
                    if panel is not None and not await_panel(
                        panel, hit_wait_s, wanted, sleep, clock
                    ):
                        self.note("hit ignored: panel stayed off")
                        self._listen_why = "panel stayed off"
                        outcome = "stop"
                        break
                    if self.policy.why_not() is not None:
                        self._listen_why = self.policy.why_not()
                        outcome = "stop"
                        break
                    # Buzz on the match itself, like the Android HAL, before
                    # logind and the strike file (008a50a moved it after them).
                    self.tell_hit()
                    if not self.unlock(sid, fid):
                        self._listen_why = "unlock failed"
                        outcome = "stop"
                        break
                    outcome = "hit"
                    self.policy.on_hit()
                    break
                kind = miss_kind(line)
                stay = False
                if kind is not None:
                    at = self._clock() if down_at is None else down_at
                    down_at = None
                    stay = keep_session(kind, press_nz)
                    if panel is not None and not await_panel(
                        panel, wake_wait_s, wanted, sleep, clock
                    ):
                        # Touched while the screen stayed off. Not a try.
                        self.note(f"miss {kind} ignored: panel off")
                        kind = None
                        stay = False
                    else:
                        arm_at = self._arm_at if self._wake_open else None
                        ignore, self._wake_claimed = consume_wake(
                            self._wake_claimed, at, arm_at, nonzero=press_nz
                        )
                        press_nz = False
                        if ignore:
                            # The power-key press that woke the panel. Not a try.
                            self.note(f"miss {kind} ignored: wake press")
                            kind = None
                            stay = False
                if kind is not None:
                    # A screen-on press. The strike still counts if the
                    # seat unlocked while it was scored; the notice does not.
                    if kind == "nomatch":
                        self.policy.on_miss()
                    if wanted():
                        self.tell_miss(kind)
                    if self.policy.why_not() is not None:
                        self._listen_why = self.policy.why_not()
                        outcome = "stop"
                        break
                if not wanted():
                    stop, bad_since, held_note = self.hold_unwanted(
                        saw_arm, bad_since, held_note
                    )
                    if stop:
                        outcome = "stop"
                        break
                else:
                    bad_since = None
                    held_note = False
                    if stay:
                        self.note("miss nomatch: same session")
        self._stop(proc)
        reader.join(timeout=2)
        if saw_arm and self._wake_open:
            self._wake_open = False
        self._arm_at = None
        return outcome

    def _stop(self, proc: subprocess.Popen[str]) -> None:
        if proc.poll() is not None:
            return
        fp5_qtee_transport.signal_group(proc, signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            fp5_qtee_transport.signal_group(proc, signal.SIGKILL)
            proc.wait(timeout=5)

    def start_warm(self) -> WarmSession | None:
        """Load qcomtee if needed and start a serve session."""
        if OLD_DRIVER.is_dir():
            return None
        binary = session_bin()
        if binary is None or other_session_running(None):
            return None
        if self.prepare() is not None:
            return None
        LOG_DIR.mkdir(parents=True, exist_ok=True)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.note("warm session start")
        return WarmSession.spawn(binary, LOG_DIR / f"finger-serve-{stamp}.txt")

    def run_warm(self) -> None:
        self.note("watcher start (warm)")
        signals = LockSignals()
        if not signals.alive:
            self.note("no logind signals; polling LockedHint")
        loop = WarmLoop(self, signals=signals, dark_arm=self.dark_arm,
                        touch_wake=WAKE)
        if WAKE:
            loop.delay_lock = Inhibitor("delay")
            if RESUME_HOLD_S:
                loop.resume_lock = Inhibitor("block", RESUME_HOLD_S)
            held = loop.delay_lock.take()
            self.note(f"touch-to-wake on: delay inhibitor={held} {fp_wake_counts()}")
        loop.keep_warm = KEEP_WARM
        loop.wake_buzz = WAKE_MISS_BUZZ
        self.note(f"fast-tap: keep_warm={KEEP_WARM} wake_buzz={WAKE_MISS_BUZZ}")
        try:
            while True:
                loop.step()
                loop.wait(PANEL_POLL_S)
        finally:
            loop.stop()
            signals.close()
            for lock in (loop.delay_lock, loop.resume_lock):
                if lock is not None:
                    lock.release()

    def run(self) -> None:
        """Listen while the seat is locked, including while the panel is off.

        The sensor is calibrated before the wake press. loginctl is asked
        every second while locked or while the panel is on, and slowly
        while unlocked with the panel off. A panel edge asks at once.
        """
        self.note("watcher start")
        last_lock_ask = 0.0
        believed_locked = False
        while True:
            on = panel_on()
            was = self._panel_was_on
            rose = self._note_panel(on, False)
            if rose or (was is True and not on):
                last_lock_ask = 0.0
            now = time.monotonic()
            interval = (
                LOCK_POLL_S
                if (believed_locked or on or self.policy.pin_pending())
                else UNLOCKED_LOCK_POLL_S
            )
            if last_lock_ask and now - last_lock_ask < interval:
                time.sleep(PANEL_POLL_S)
                continue
            last_lock_ask = now
            if OLD_DRIVER.is_dir() or session_bin() is None:
                continue
            sid = self.session_id()
            if sid is None:
                continue
            state = self.lock_state(sid)
            if state is None:
                # loginctl hung, failed, or the id is stale. Neither an
                # unlock nor a reason to listen.
                continue
            if not state:
                believed_locked = False
                self.policy_clear()
                continue
            believed_locked = True
            reason = self.policy.why_not()
            if reason is not None:
                # The sensor is not armed at all, so nothing is spent.
                if reason != self._told_reason:
                    self.tell_policy(reason)
                continue
            self.policy_clear()
            if other_session_running(None):
                time.sleep(LOCK_POLL_S)
                continue
            self.note(f"listen session {sid}")
            began = time.monotonic()
            outcome = self.listen_once(sid)
            self.note(listen_done_text(outcome, self._listen_why))
            last_lock_ask = 0.0
            if outcome == "hit":
                time.sleep(2.0)
            elif outcome == "error":
                time.sleep(5.0)
            elif outcome == "miss" and time.monotonic() - began < 3.0:
                # A session that exits at once is failing, not missing.
                # Do not spin on it.
                time.sleep(1.0)


class WarmSession:
    """One fp5-qtee-session in serve mode. Commands in, lines out."""

    def __init__(self, proc: subprocess.Popen[str], log_path: Path | None) -> None:
        self.proc = proc
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.pending: collections.deque[str | None] = collections.deque()
        self.idle = False
        self.cancel_sent = False
        self._log = None
        if log_path is not None:
            try:
                self._log = log_path.open("w", encoding="utf-8")
            except OSError:
                self._log = None
        assert proc.stdout is not None
        threading.Thread(
            target=pump_lines, args=(proc.stdout, self.lines), daemon=True
        ).start()

    @classmethod
    def spawn(cls, binary: Path, log_path: Path | None) -> "WarmSession":
        proc = fp5_qtee_transport.spawn(binary, "serve", FIRMWARE, stdin=True)
        return cls(proc, log_path)

    def send(self, cmd: str) -> None:
        try:
            assert self.proc.stdin is not None
            self.proc.stdin.write(cmd + "\n")
            self.proc.stdin.flush()
        except (OSError, ValueError, AssertionError):
            pass

    def log(self, line: str) -> None:
        if self._log is not None:
            try:
                self._log.write(line)
                self._log.flush()
            except OSError:
                pass

    def alive(self) -> bool:
        return self.proc.poll() is None

    def wait_line(self, timeout: float) -> bool:
        """Block until a line is queued or timeout. The line stays queued."""
        if self.pending:
            return True
        try:
            self.pending.append(self.lines.get(timeout=timeout))
        except queue.Empty:
            return False
        return True

    def close(self) -> None:
        """quit, then EOF, then signals."""
        self.send("quit")
        try:
            if self.proc.stdin is not None:
                self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            for sig in (signal.SIGTERM, signal.SIGKILL):
                fp5_qtee_transport.signal_group(self.proc, sig)
                try:
                    self.proc.wait(timeout=5)
                    break
                except subprocess.TimeoutExpired:
                    continue
        if self._log is not None:
            self._log.close()
            self._log = None


class WarmLoop:
    """Drives a WarmSession from the panel and lock state.

    - Lock seen (also right after the panel goes off): start the session.
      It loads the trustlet and then blocks on stdin, so a dark locked
      phone spends nothing on it.
    - Panel on and locked: send auth. The panel and LockedHint are read
      again immediately before every auth, so a wake never arms on the
      lock state from before the panel went off. After each result the
      session says "SERVE idle" and can be armed again.
    - Panel off: send cancel, unless dark_arm is set. Unlocked: quit the
      session, which frees the sensor for the Finger app. The next lock (a
      logind LockedHint signal, or a poll) starts a new session at once,
      while unlocked screen-on or dark, so it is warm again before the next
      wake. LockedHint unknown (loginctl timed out, failed, or printed
      nothing): cancel, keep the session, do not arm.
    A hit unlocks only if its AUTH HIT attempt number is the auth we
    just sent and that attempt was not cancelled, the panel is on (or
    dark_arm is set), logind says locked right now, and the policy
    allows it. A scored
    non-match is a strike whatever the panel did meanwhile. It never wakes
    the screen. Feedback in the dark is played only when dark_arm is set.
    """

    def __init__(self, watcher: "UnlockWatcher",
                 panel: Callable[[], bool] = panel_on,
                 is_locked: Callable[[str], bool | None] = locked,
                 clock: Callable[[], float] = time.monotonic,
                 signals: "LockSignals | None" = None,
                 dark_arm: bool = False,
                 wake: Callable[[], None] | None = None,
                 touch_wake: bool = False) -> None:
        self.w = watcher
        self.touch_wake = touch_wake
        self.nap: Callable[[float], None] = time.sleep
        self.delay_lock: Inhibitor | None = None
        self.resume_lock: Inhibitor | None = None
        self.sleeping = False
        # Set on a locked resume whose wakeup IRQ is the fingerprint IRQ.
        # Cleared by a finger, by sleep, or when the window elapses.
        self.spurious_until: float | None = None
        self.spurious_window = SPURIOUS_FP_S
        self.fp_irq: Callable[[], int | None] = read_fp_irq
        self.wakeup_irq: Callable[[], int | None] = read_wakeup_irq
        self.signals = signals
        self.panel = panel
        self.is_locked = is_locked
        self.clock = clock
        self.dark_arm = dark_arm
        self.wake = wake if wake is not None else watcher.wake_panel
        self.warm: WarmSession | None = None
        self.armed = False
        # The auth number we are waiting on. None once that attempt is
        # cancelled, the session reports its result, or it goes idle.
        # A new serve session starts again at 0, matching the session.
        self.attempt_n = 0
        self.live_attempt: int | None = None
        self.believed_locked = False
        self.prev_panel: bool | None = None
        self.off_checks = 0
        self.next_lock_ask = 0.0
        self.retry_at = 0.0
        self.sid: str | None = None
        self._step_no = 0
        self._asked_step = -1
        self.dark_ask_at = 0.0
        # First listen after off -> on. Same rule as UnlockWatcher.
        self.wake_open = False
        self.arm_at: float | None = None
        self.saw_arm = False
        self.wake_claimed = False
        self.down_at: float | None = None
        self.press_nz = False
        # Fast-tap options. run_warm turns them on; tests opt in.
        self.keep_warm = False
        self.wake_buzz = False
        self.app_running: Callable[[], bool] = app_running
        self.fprintd_wants: Callable[[], bool] = fprintd_wants
        self.app_scan_at = 0.0
        # Set when the kept session was given to fp5-fprintd. Once fprintd
        # lets go (still unlocked), the session is loaded again right away,
        # while the 4 MiB fprintd just freed is likely still there, so the
        # lock screen never has to allocate at lock time.
        self.reload_after_yield = False
        self.dark_toofast_at: float | None = None

    def wait(self, timeout: float) -> None:
        """Sleep until the session prints a line, or timeout.

        A hit is handled as soon as it is printed and the next auth goes
        out right after SERVE idle, instead of on the next 0.2 s poll.
        """
        warm = self.warm
        waiter = getattr(warm, "wait_line", None)
        if waiter is None:
            self.nap(timeout)
            return
        waiter(timeout)

    def _signalled(self) -> bool:
        return self.signals is not None and self.signals.poll()

    def _have_signals(self) -> bool:
        return self.signals is not None and self.signals.alive

    def start(self) -> None:
        if self.warm is not None or self.clock() < self.retry_at:
            return
        warm = self.w.start_warm()
        if warm is None:
            self.retry_at = self.clock() + WARM_RETRY_S
            return
        self.warm = warm
        self.armed = False
        self.attempt_n = 0
        self.live_attempt = None

    def stop(self) -> None:
        if self.warm is not None:
            self.w.note("warm session quit")
            self.warm.close()
        self.warm = None
        self.armed = False
        self.live_attempt = None
        self._close_armed_listen()

    def _close_armed_listen(self) -> None:
        """The first armed listen is over. Later presses are real tries."""
        if not self.saw_arm:
            return
        self.wake_open = False
        self.saw_arm = False
        self.arm_at = None

    def cancel(self) -> None:
        """No hit may unlock from the running attempt any more."""
        self.live_attempt = None
        warm = self.warm
        if self.armed and warm is not None and not warm.cancel_sent:
            warm.send("cancel")
            warm.cancel_sent = True

    def drain(self, panel: bool) -> None:
        warm = self.warm
        if warm is None:
            return
        dead = False
        while True:
            try:
                line = take_line(warm)
            except queue.Empty:
                break
            if line is None:
                dead = True
                break
            warm.log(line)
            if line.startswith("SERVE idle"):
                warm.idle = True
                warm.cancel_sent = False
                self.armed = False
                self.live_attempt = None
                self._close_armed_listen()
                continue
            if line.startswith("SERVE result"):
                # That attempt is over. Nothing after this is from it.
                self.live_attempt = None
                self._close_armed_listen()
                continue
            if line.startswith("SERVE reject"):
                self.w.note(f"warm session: {line.strip()}")
                continue
            if finger_line(line):
                # A real press. Leave the screen as Phosh lit it.
                self._end_spurious()
            if armed(line):
                self.saw_arm = True
                self.press_nz = False
                if self.believed_locked:
                    self.w.haptic_prepare()
                if self.wake_open and self.arm_at is None:
                    self.arm_at = self.clock()
                    self.down_at = None
                continue
            if is_down(line):
                self.down_at = self.clock()
                self.press_nz = False
                if self.believed_locked:
                    # Profile + motor ready before the match (~170 ms away).
                    self.w.haptic_prepare()
                continue
            score = verify_score(line)
            if score not in (None, 0):
                self.press_nz = True
                continue
            if is_toofast(line):
                self.down_at = None
                self.press_nz = False
                if self.believed_locked and self.live_attempt is not None:
                    self._toofast(panel)
                continue
            fid = hit_fid(line)
            if fid is not None:
                at = self.clock() if self.down_at is None else self.down_at
                self.down_at = None
                if self.wake_open and wake_press(at, self.arm_at):
                    self.wake_claimed = True
                self.on_hit(fid, panel, hit_attempt(line))
                continue
            kind = miss_kind(line)
            if kind is not None:
                at = self.clock() if self.down_at is None else self.down_at
                self.down_at = None
                arm_at = self.arm_at if self.wake_open else None
                ignore, self.wake_claimed = consume_wake(
                    self.wake_claimed, at, arm_at, nonzero=self.press_nz
                )
                self.press_nz = False
                if ignore:
                    # The power-key press that woke the panel. Not a try,
                    # but say it was read: a silent drop feels like the
                    # sensor ignored a quick tap.
                    buzz = (self.wake_buzz and self.believed_locked
                            and self.live_attempt is not None)
                    self.w.note(f"miss {kind} ignored: wake press"
                                + (" (buzzed)" if buzz else ""))
                    if buzz:
                        self.w.tell_wake_miss()
                    continue
                # A real press was scored for an auth we sent. It counts
                # even if the panel went off or we cancelled meanwhile.
                if kind == "nomatch":
                    self.w.policy.on_miss()
                # A miss never wakes the panel. In the dark the double
                # pulse still plays when dark arming is on.
                if self.believed_locked and self.live_attempt is not None and (
                    panel or self.dark_arm
                ):
                    self.w.tell_miss(kind)
        if dead or not warm.alive():
            self.w.note("warm session ended")
            self.stop()
            self.retry_at = self.clock() + WARM_RETRY_S

    def _toofast(self, panel: bool) -> None:
        """Too-fast tap: a distinct tick, no strike. Rate-limited dark."""
        if not panel:
            if not self.dark_arm:
                return
            now = self.clock()
            if (self.dark_toofast_at is not None
                    and now - self.dark_toofast_at < DARK_TOOFAST_EVERY_S):
                self.w.note("miss toofast (dark, not buzzed)")
                return
            self.dark_toofast_at = now
        self.w.tell_toofast()

    def on_hit(self, fid: int, panel: bool, attempt: int | None = None) -> None:
        if self.live_attempt is None or attempt != self.live_attempt:
            # After cancel, after the result, or a hit from an older auth.
            # A mismatch does not drop the attempt we are waiting on.
            self.w.note("hit refused: attempt was cancelled or stale")
            return
        self.live_attempt = None
        sid = self.sid
        if not self.believed_locked or sid is None:
            return
        if not panel and not self.dark_arm:
            return
        if not self.dark_arm and not self.panel():
            return
        if self.w.policy.why_not() is not None:
            return
        if self.is_locked(sid) is not True:
            return
        # Buzz on the match itself, like the Android HAL: before the wake,
        # loginctl unlock-session, screen on and the fsync'd strike file.
        # A failed unlock still leaves the strikes alone (008a50a).
        self.w.tell_hit()
        if should_wake_panel(True, panel, self.dark_arm):
            self.wake()
        dark = not self.panel()
        if not self.w.unlock(sid, fid):
            return
        if self.touch_wake and dark:
            self.w.screen_on()
        if self.resume_lock is not None:
            self.resume_lock.release()
        self.w.policy.on_hit()
        self.believed_locked = False

    def ask_lock(self) -> bool | None:
        """LockedHint now: True, False, or None when unknown."""
        self.sid = self.w.session_id()
        state = None if self.sid is None else self.is_locked(self.sid)
        self.w.policy.observe_lock(state)
        login_pin = getattr(self.w, "login_pin", None)
        if login_pin is not None:
            login_pin(self.sid, state)
        if state is None:
            sid_cache = getattr(self.w, "_sid", None)
            if sid_cache is not None:
                sid_cache.forget()
        self._asked_step = self._step_no
        return state

    def _unlocked(self) -> None:
        self.spurious_until = None
        self.believed_locked = False
        if self.keep_warm and self.warm is not None and self.warm.alive():
            # Stay loaded for the next lock. Nothing is armed while
            # unlocked; the Finger app check below frees the sensor.
            self.cancel()
            self.live_attempt = None
            self._close_armed_listen()
        else:
            self.stop()
        self.w.policy_clear()

    def _free_for_app(self, now: float) -> None:
        """Unlocked with a kept session: quit it once the Finger app runs
        or fp5-fprintd claims the device (run0/polkit fingerprint), and
        load it again once fprintd is done."""
        if self.believed_locked or now < self.app_scan_at:
            return
        if self.warm is None:
            if not (self.reload_after_yield and self.keep_warm):
                return
            self.app_scan_at = now + APP_SCAN_S
            if self.fprintd_wants() or self.app_running() or other_session_running(None):
                return
            self.w.note("fprintd done: warm session reload")
            self.start()
            if self.warm is not None:
                self.reload_after_yield = False
            return
        self.app_scan_at = now + APP_SCAN_S
        if self.app_running():
            self.w.note("finger app running: warm session quit")
            self.stop()
        elif self.fprintd_wants():
            self.w.note("fprintd wants the sensor: warm session quit")
            self.stop()
            self.reload_after_yield = True

    def _sleep_events(self) -> None:
        """PrepareForSleep from logind, only in touch-wake mode."""
        if not self.touch_wake or self.signals is None:
            return
        take = getattr(self.signals, "take_sleep_events", None)
        if take is None:
            return
        for going in take():
            if going:
                self.before_sleep()
            else:
                self.after_sleep()

    def before_sleep(self) -> None:
        """Arm the sensor (finger-detect) if locked, then let sleep go on."""
        self.sleeping = True
        self.spurious_until = None
        armed_now = False
        if self.warm is not None and self.believed_locked:
            if self.warm.idle and not self.armed:
                self.arm_now()
            # Bounded by steps, not self.clock: logind waits at most
            # InhibitDelayMaxSec (5 s) for the delay lock.
            for _ in range(int(SLEEP_ARM_WAIT_S / 0.05)):
                self.drain(False)
                if self.armed and self.saw_arm:
                    armed_now = True
                    break
                self.nap(0.05)
            armed_now = armed_now or (self.armed and self.saw_arm)
        self.w.note(f"sleep: locked={self.believed_locked} "
                    f"session={self.warm is not None} armed={armed_now}")
        if self.delay_lock is not None:
            self.delay_lock.release()

    def after_sleep(self) -> None:
        self.sleeping = False
        self.w.note(f"resume: armed={self.armed} {fp_wake_counts()}")
        fp = self.fp_irq()
        wake = self.wakeup_irq()
        if (self.believed_locked and self.spurious_window > 0
                and wake_irq_is_fp(wake, fp)):
            # Do not take the block inhibitor yet. A glitch must be able
            # to suspend. A finger before the deadline takes it then.
            self.spurious_until = self.clock() + self.spurious_window
        else:
            self.spurious_until = None
            if self.resume_lock is not None and self.believed_locked:
                self.resume_lock.take()
        if self.delay_lock is not None:
            self.delay_lock.take()

    def _end_spurious(self) -> None:
        """This resume had a finger. Match the usual resume hold."""
        if self.spurious_until is None:
            return
        self.spurious_until = None
        if (self.resume_lock is not None and self.believed_locked
                and not self.sleeping):
            self.resume_lock.take()

    def _reblank_if_spurious(self, now: float) -> None:
        """Blank after an fp-IRQ resume that never saw a finger.

        Called at the end of step(), after a same-step unlock has cleared
        the window. Uses the lock state step() already read. No extra
        loginctl, and no sleep inhibitor.
        """
        deadline = self.spurious_until
        if deadline is None or now < deadline:
            return
        self.spurious_until = None
        if not self.believed_locked:
            return
        self.w.note("spurious fp wake, reblank")
        self.w.screen_off()

    def arm_now(self) -> None:
        warm = self.warm
        if warm is None:
            return
        self.attempt_n += 1
        self.live_attempt = self.attempt_n
        warm.send("auth")
        warm.idle = False
        self.armed = True
        self.down_at = None

    def step(self) -> None:
        self._step_no += 1
        now = self.clock()
        try:
            self._step_locked(now)
        finally:
            # After unlock handling, so a PIN in this step is not blanked.
            self._reblank_if_spurious(self.clock())

    def _step_locked(self, now: float) -> None:
        panel = self.panel()
        signalled = self._signalled()
        self._sleep_events()
        if panel and self.prev_panel is False:
            self.wake_open = True
            self.arm_at = None
            self.saw_arm = False
            self.wake_claimed = False
            self.down_at = None
        self.drain(panel)
        self._free_for_app(now)
        if not panel and not self.dark_arm:
            self.cancel()
            if self.prev_panel:
                self.off_checks = OFF_LOCK_CHECKS
                self.next_lock_ask = now
            self.prev_panel = False
            if self.warm is not None:
                return
            due = False
            if signalled:
                # Locked (or unlocked) while dark: look now.
                due = True
            elif (self.off_checks or self.w.policy.pin_pending()) and now >= self.next_lock_ask:
                if self.off_checks:
                    self.off_checks -= 1
                self.next_lock_ask = now + 1.0
                due = True
            elif not self._have_signals() and now >= self.dark_ask_at:
                due = True
            if due:
                self.dark_ask_at = now + DARK_LOCK_POLL_S
                if self.ask_lock() is True:
                    self.believed_locked = True
                    self.off_checks = 0
                    self.start()
            return
        # Panel on, or dark arming. Ask logind on the first step and on
        # off -> on. Staying dark must not ask on every poll.
        if (panel and not self.prev_panel) or self.prev_panel is None:
            self.next_lock_ask = now
        self.prev_panel = panel
        if signalled:
            self.next_lock_ask = now
        if now >= self.next_lock_ask:
            # Locked: every LOCK_POLL_S, as before. Unlocked with logind
            # signals: a slow safety poll only, except while a PIN unlock
            # waits for its hold. Without that, an unlock shorter than
            # UNLOCKED_LOCK_POLL_S never refreshed the PIN marker, and
            # after 72 h fingerprint unlock stayed off for good.
            slow = (not self.believed_locked and self._have_signals()
                    and not self.w.policy.pin_pending())
            self.next_lock_ask = now + (UNLOCKED_LOCK_POLL_S if slow else LOCK_POLL_S)
            state = self.ask_lock()
            if state is None:
                self.believed_locked = False
                self.cancel()
                return
            self.believed_locked = state
            if not state:
                self._unlocked()
                return
        if not self.believed_locked:
            return
        reason = self.w.policy.why_not()
        if reason is not None:
            self.cancel()
            if reason != self.w._told_reason:
                self.w.tell_policy(reason)
            return
        self.w.policy_clear()
        self.start()
        warm = self.warm
        if warm is None or not warm.idle or self.armed:
            return
        # Immediately before arming: the panel (unless dark arming), and
        # LockedHint unless it was read in this very step.
        if not should_arm(self.panel(), True, self.dark_arm):
            return
        if self._asked_step != self._step_no:
            self.next_lock_ask = now + LOCK_POLL_S
            state = self.ask_lock()
            if state is not True:
                self.believed_locked = False
                if state is False:
                    self._unlocked()
                return
        if self.w.policy.why_not() is not None:
            return
        self.arm_now()


def focaltech_irq_from(text: str) -> int | None:
    """Linux IRQ number of a focaltech line in /proc/interrupts, or None."""
    for line in text.splitlines():
        if "focaltech" not in line.lower():
            continue
        head = line.split(":", 1)[0].strip()
        try:
            n = int(head)
        except ValueError:
            continue
        if n > 0:
            return n
    return None


def wakeup_irq_from(text: str) -> int | None:
    """IRQ in /sys/power/pm_wakeup_irq. 0 and blank mean not an IRQ wake."""
    raw = text.strip()
    if not raw:
        return None
    try:
        n = int(raw)
    except ValueError:
        return None
    return n if n > 0 else None


def wake_irq_is_fp(wakeup: int | None, fp: int | None) -> bool:
    """True when this resume's wakeup IRQ is the fingerprint controller."""
    return wakeup is not None and fp is not None and wakeup == fp and wakeup > 0


def read_fp_irq(path: Path = Path("/proc/interrupts")) -> int | None:
    try:
        text = path.read_text()
    except OSError:
        return None
    return focaltech_irq_from(text)


def read_wakeup_irq(path: Path = Path("/sys/power/pm_wakeup_irq")) -> int | None:
    try:
        text = path.read_text()
    except OSError:
        return None
    return wakeup_irq_from(text)


def fp_wake_counts(base: Path = Path("/sys/class/focaltech_fp/focaltech_fp")) -> str:
    """irq_count/wake_count of the focaltech driver, for the watcher log."""
    out = []
    for name in ("irq_count", "wake_count"):
        try:
            out.append(f"{name}={(base / name).read_text().strip()}")
        except OSError:
            out.append(f"{name}=?")
    try:
        out.append("pm_wakeup_irq=" + Path("/sys/power/pm_wakeup_irq").read_text().strip())
    except OSError:
        pass
    return " ".join(out)


def main() -> None:
    watcher = UnlockWatcher()
    watcher.dark_arm = DARK_ARM or WAKE
    if WARM:
        watcher.run_warm()
    else:
        watcher.run()


if __name__ == "__main__":
    main()
