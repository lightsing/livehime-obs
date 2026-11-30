"""Current official SDK initialization and offline media probes; no Connect or Join."""
import json
import os
import pathlib
import struct
import subprocess
import sys
import queue
import threading
import time

host, runtime, obs = map(pathlib.Path, sys.argv[1:4])
if str(runtime) == "." or not runtime.exists():
    raise SystemExit(77)
env = os.environ.copy()
env["PATH"] = str(host.parent) + ";" + str(obs / "bin/64bit") + ";" + env.get("SystemRoot", "C:/Windows") + "/System32"


def run(*extra):
    process = subprocess.run([str(host), "--runtime-root", str(runtime), "--obs-root", str(obs), *extra],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             timeout=15, env=env)
    raw, events = process.stdout, []
    while raw:
        assert len(raw) >= 5
        size = struct.unpack(">I", raw[:4])[0]
        assert 0 < size <= 32 * 1024 * 1024 and len(raw) >= size + 4
        assert raw[4] == 1
        events.append(json.loads(raw[5:size + 4]))
        raw = raw[size + 4:]
    return process.returncode, events


code, events = run("--probe-module")
assert code == 0, (code, events)
probe = next(event for event in events if event.get("event") == "module-probe")
assert probe["package_version"] == "8.15.0.11311" and probe["sdk_version"] == "2.7.10.65"
assert all(probe["stages"][key] for key in ("module_loaded", "sdk_loaded", "source_registered", "encoder_registered", "native_service_required"))
assert not any(probe["stages"][key] for key in ("sdk_initialized", "join_attempted", "native_media_verified"))
assert events[-1]["event"] == "stopped"
for width, height in ((1280, 720), (720, 1280)):
    code, events = run("--probe-native-init", "--publish-width", str(width), "--publish-height", str(height))
    assert code == 0, (code, events)
    probe = next(event for event in events if event.get("event") == "module-probe")
    assert all(probe["stages"][key] for key in ("sdk_initialized", "native_source_created", "private_input_scope", "native_source_frame_readback", "bitrate_configured"))
    assert probe["stages"]["native_media_callback_frames"] > 0
    assert (probe["stages"]["width"], probe["stages"]["height"]) == (width, height)
    assert probe["stages"]["source_frame_origin"] == "offline-obs-i420-source-input"
    assert not probe["stages"]["join_attempted"] and not probe["stages"]["native_media_verified"]
    assert events[-1]["event"] == "stopped"
# Availability requires the actual native initialization and I420 media-input
# probe, rather than module registration alone.
code, events = run("--self-test")
assert code == 0
assert any(event.get("event") == "self-test" and event.get("backend") == "native-colive-8.15" for event in events)

process = subprocess.Popen([str(host), "--runtime-root", str(runtime), "--obs-root", str(obs), "--probe-native-ipc",
                            "--publish-width", "720", "--publish-height", "1280"],
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
received = queue.Queue()


def read():
    try:
        while True:
            header = process.stdout.read(4)
            if not header:
                break
            size = struct.unpack(">I", header)[0]
            assert 0 < size <= 32 * 1024 * 1024
            raw = process.stdout.read(size)
            assert len(raw) == size
            received.put((raw[0], json.loads(raw[1:]) if raw[0] == 1 else raw[1:]))
    finally:
        received.put((0, None))


threading.Thread(target=read, daemon=True).start()


def until(predicate):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        item = received.get(timeout=max(.01, deadline - time.monotonic()))
        assert item[0] != 0, "unexpected helper exit"
        if predicate(item):
            return item
    raise AssertionError("helper timeout")


def write(kind, body):
    process.stdin.write(struct.pack(">I", 1 + len(body)) + bytes([kind]) + body)
    process.stdin.flush()


def command(op, **fields):
    write(1, json.dumps({"op": op, **fields}).encode())


try:
    until(lambda item: item[0] == 1 and item[1].get("event") == "offline-ready")
    row = bytes((0, 255, 0, 255)) * 180 + bytes((0, 255, 255, 255)) * 180
    write(2, struct.pack(">II", 360, 640) + row * 640)
    for attempt in range(15):
        command("probe-frame")
        kind, frame = until(lambda item: item[0] == 2 or (item[0] == 1 and item[1].get("event") == "probe-frame-pending"))
        if kind == 1:
            time.sleep(.05)
            continue
        uid_size = struct.unpack(">I", frame[:4])[0]
        assert frame[4:4 + uid_size] == b"2"
        width, height = struct.unpack(">II", frame[4 + uid_size:12 + uid_size])
        if (width, height) != (720, 1280):
            time.sleep(.05)
            continue
        pixels = frame[12 + uid_size:]
        pixel = lambda x, y: pixels[(y * width + x) * 4:(y * width + x) * 4 + 4]
        left, right = pixel(0, 0), pixel(719, 1279)
        if left[1] > 240 and left[2] < 16 and right[1] > 240 and right[2] > 240:
            assert left[0] < 16 and right[0] < 16
            break
        time.sleep(.05)
    else:
        raise AssertionError("external portrait ROI never reached actual I420/native OBS source frame path")
    command("probe-peer", uid="3")
    until(lambda item: item[0] == 1 and item[1].get("event") == "error")
    until(lambda item: item[0] == 1 and item[1].get("event") == "stopped")
    assert process.wait(timeout=5) == 0
finally:
    if process.poll() is None:
        process.kill(); process.wait(timeout=5)
code, events = run("--probe-native-ipc")
assert code == 0 and events[-1]["event"] == "stopped"
print("Official 8.15 SDK initialized, I420 media input called, native OBS source frame readback and shutdown; join untested: PASS")
