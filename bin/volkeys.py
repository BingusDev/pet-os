#!/usr/bin/env python3
# CardputerZero volume keys: fn+D / fn+S / fn+A arrive as KEY_VOLUMEUP / KEY_VOLUMEDOWN /
# KEY_MUTE on the tca8418c keypad. Map them to PipeWire (5% steps, capped at 100%) and
# write "<percent> <muted>" to $XDG_RUNTIME_DIR/pet-os-volume for PET-os's volume bar.
import glob
import os
import re
import struct
import subprocess
import sys
import tempfile
import time

EV_KEY, MUTE, DOWN, UP = 1, 113, 114, 115
EVENT_FMT = "llHHi"
EVENT_SIZE = struct.calcsize(EVENT_FMT)
SINK = "@DEFAULT_AUDIO_SINK@"
ACT = {
    UP: ["wpctl", "set-volume", "-l", "1.0", SINK, "5%+"],
    DOWN: ["wpctl", "set-volume", SINK, "5%-"],
    MUTE: ["wpctl", "set-mute", SINK, "toggle"],
}
STATE_DIR = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
if not os.path.isdir(STATE_DIR):
    STATE_DIR = tempfile.gettempdir()
STATE = os.path.join(STATE_DIR, "pet-os-volume")


def keypad():
    for p in glob.glob("/sys/class/input/event*/device/name"):
        try:
            with open(p, "r", encoding="utf-8", errors="replace") as f:
                if f.read().strip() == "tca8418c":
                    return "/dev/input/" + p.split("/")[4]
        except OSError:
            continue
    raise FileNotFoundError("tca8418c")


def publish():
    out = subprocess.run(
        ["wpctl", "get-volume", SINK],
        capture_output=True,
        text=True,
        timeout=5,
    ).stdout
    m = re.search(r"([\d.]+)", out)
    if not m:
        return
    state_dir = os.path.dirname(STATE) or "."
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", dir=state_dir, prefix=".pet-os-volume.", delete=False
        ) as f:
            tmp = f.name
            f.write(f"{round(float(m.group(1)) * 100)} {1 if 'MUTED' in out else 0}\n")
        os.replace(tmp, STATE)
        tmp = None
    finally:
        if tmp and os.path.exists(tmp):
            try:
                os.unlink(tmp)
            except OSError:
                pass


try:
    publish()
except Exception as exc:
    print(f"volkeys: initial publish failed: {exc}", file=sys.stderr, flush=True)

while True:
    try:
        with open(keypad(), "rb") as f:
            while True:
                raw = f.read(EVENT_SIZE)
                if len(raw) < EVENT_SIZE:
                    break
                _, _, kind, code, value = struct.unpack(EVENT_FMT, raw)
                if kind == EV_KEY and code in ACT and value in (1, 2):
                    subprocess.run(ACT[code], timeout=5)
                    publish()
    except Exception as exc:
        print(f"volkeys: {exc}", file=sys.stderr, flush=True)
        time.sleep(2)
