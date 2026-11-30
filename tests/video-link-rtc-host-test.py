"""Offline real-module and inherited-pipe checks. No Connect/JoinChannel calls."""
import json
import os
import pathlib
import queue
import struct
import subprocess
import sys
import tempfile
import threading
import time
import base64

host, runtime, obs = map(pathlib.Path, sys.argv[1:4])
if not str(runtime) or str(runtime) == "." or not runtime.exists():
    print("Optional official RTC runtime is not configured")
    raise SystemExit(77)
env = os.environ.copy()
env["PATH"] = str(host.parent) + ";" + str(obs / "bin/64bit") + ";" + env.get("SystemRoot", "C:/Windows") + "/System32"


def packets(raw):
    result = []
    while raw:
        assert len(raw) >= 5
        size = struct.unpack(">I", raw[:4])[0]
        assert 0 < size <= 32 * 1024 * 1024 and len(raw) >= size + 4
        kind, body = raw[4], raw[5:size + 4]
        result.append((kind, json.loads(body) if kind == 1 else body))
        raw = raw[size + 4:]
    return result


def command(op, **kwargs):
    body = b"\x01" + json.dumps({"op": op, **kwargs}).encode()
    return struct.pack(">I", len(body)) + body


def run(extra, root=runtime, input_bytes=b""):
    return subprocess.run([str(host), "--runtime-root", str(root), "--obs-root", str(obs), *extra],
                          input=input_bytes, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env, timeout=15)


test = run(["--self-test"])
assert test.returncode == 0, test.returncode
events = [body for kind, body in packets(test.stdout) if kind == 1]
event = next(item for item in events if item.get("event") == "self-test")
assert event["initialize"]["status"] == 0
assert all(event["media"][key] for key in ("scope", "pixels", "raw_output_started", "raw_output_active", "private_audio_rebound"))
assert event["media"]["frames"] > 0
assert events[-1]["event"] == "stopped"

portrait = run(["--self-test", "--publish-width", "720", "--publish-height", "1280"])
assert portrait.returncode == 0, portrait.returncode
portrait_event = next(body for kind, body in packets(portrait.stdout) if kind == 1 and body.get("event") == "self-test")
assert (portrait_event["media"]["width"], portrait_event["media"]["height"]) == (720, 1280)
assert all(portrait_event["media"][key] for key in ("scope", "pixels", "full_frame", "raw_output_started", "raw_output_active"))
assert portrait_event["media"]["frames"] > 0
for width, height in ((1920, 1920), (721, 1280), (0, 720)):
    invalid_size = run(["--self-test", "--publish-width", str(width), "--publish-height", str(height)])
    assert invalid_size.returncode == 2
    assert all(body.get("event") != "ready" for kind, body in packets(invalid_size.stdout) if kind == 1)

with tempfile.TemporaryDirectory() as folder:
    root = pathlib.Path(folder)
    (root / "obs-bilirtc").mkdir()
    (root / "plugins").mkdir()
    (root / "obs-bilirtc/obs-bilirtc.dll").write_bytes(b"not a DLL")
    (root / "plugins/bilibili-rtc.dll").write_bytes(b"not a DLL")
    invalid = run(["--self-test"], root)
    assert invalid.returncode != 0
    assert all(body.get("event") != "ready" for kind, body in packets(invalid.stdout) if kind == 1)

process = subprocess.Popen([str(host), "--runtime-root", str(runtime), "--obs-root", str(obs), "--self-test-ipc",
                            "--publish-width", "720", "--publish-height", "1280"],
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
received = queue.Queue()


def read():
    try:
        while True:
            header = process.stdout.read(4)
            if not header:
                break
            assert len(header) == 4
            size = struct.unpack(">I", header)[0]
            assert 0 < size <= 32 * 1024 * 1024
            raw = process.stdout.read(size)
            assert len(raw) == size
            received.put((raw[0], json.loads(raw[1:]) if raw[0] == 1 else raw[1:]))
    finally:
        received.put((0, None))


thread = threading.Thread(target=read, daemon=True)
thread.start()


def until(predicate):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        item = received.get(timeout=max(.01, deadline - time.monotonic()))
        assert item[0] != 0, "unexpected helper exit"
        if predicate(item):
            return item
    raise AssertionError("helper timeout")


try:
    until(lambda item: item[0] == 1 and item[1].get("event") == "offline-ready")
    def microphone_probe():
        process.stdin.write(command("probe-microphone")); process.stdin.flush()
        result = until(lambda item: item[0] == 1 and item[1].get("event") == "probe-microphone")[1]
        assert result["private_clock"] and result["official_output_active"]
        return base64.b64decode(result["pcm"])
    marker = struct.pack("<6h", 0, 32767, -32768, 1000, -2000, 12345) * 160
    def microphone(enabled):
        process.stdin.write(command("set-microphone", enabled=enabled))
        body = b"\x03" + struct.pack(">Q", 0) + marker
        process.stdin.write(struct.pack(">I", len(body)) + body); process.stdin.flush()
    microphone_probe()
    microphone(False); time.sleep(.08)
    assert not any(microphone_probe()), "disabled microphone published non-silence"
    microphone(True); time.sleep(.08)
    assert marker in microphone_probe(), "synthetic mic PCM did not reach private official raw output clock unchanged"
    microphone(False); time.sleep(.08)
    assert not any(microphone_probe()), "microphone disable retained stale speech"
    remote_pcm = struct.pack("<h", 12000) * 960
    def remote(uid="2", expected=960, **fields):
        process.stdin.write(command("probe-remote-audio", uid=uid, pcm=base64.b64encode(remote_pcm).decode(), **fields)); process.stdin.flush()
        result = until(lambda item: item[0] == 1 and item[1].get("event") == "probe-remote-audio")[1]
        assert result["injected"] and result["accepted_samples"] == expected, result
        if expected:
            _, payload = until(lambda item: item[0] == 3)
            assert struct.unpack(">Q", payload[:8])[0] == 2 and payload[8:] == remote_pcm
    remote()
    remote(uid="3", expected=0)
    remote(index=1, expected=0)
    remote(video_muted=True)
    remote(audio_muted=True, expected=0)
    remote(audio_muted=False)
    time.sleep(.05)
    assert not any(microphone_probe()), "remote peer audio leaked into microphone publication"
    # The inherited input pipe carries a cropped portrait ROI with distinguishable colors.
    row = bytes((0, 255, 0, 255)) * 180 + bytes((0, 255, 255, 255)) * 180
    body = b"\x02" + struct.pack(">II", 360, 640) + row * 640
    process.stdin.write(struct.pack(">I", len(body)) + body)
    process.stdin.flush()
    until(lambda item: item[0] == 1 and item[1].get("event") == "legacy-input")
    # A live capture supplies a timestamped image continuously. Drive the same
    # 30fps cadence after audio tests have introduced a gap in async video.
    for attempt in range(30):
        process.stdin.write(struct.pack(">I", len(body)) + body)
        process.stdin.write(command("probe-frame")); process.stdin.flush()
        response = until(lambda item: item[0] == 1 and item[1].get("event") == "probe-frame")
        _, frame = until(lambda item: item[0] == 2)
        uid_size = struct.unpack(">I", frame[:4])[0]
        assert frame[4:4 + uid_size] == b"2"
        width, height = struct.unpack(">II", frame[4 + uid_size:12 + uid_size])
        assert (width, height) == (720, 1280)
        pixels = frame[12 + uid_size:]
        pixel = lambda x, y: pixels[(y * width + x) * 4:(y * width + x) * 4 + 4]
        if pixel(180, 640) == bytes((0, 255, 0, 255)) and pixel(540, 640) == bytes((0, 255, 255, 255)):
            assert pixel(0, 0) == bytes((0, 255, 0, 255)) and pixel(719, 1279) == bytes((0, 255, 255, 255))
            break
        time.sleep(.033)
    else:
        raise AssertionError(("external ROI never reached the real official source through stdin", response, width, height, pixel(180, 640), pixel(540, 640)))
    # 5.15 keeps its live encoder dimensions, while the newly approved crop is
    # fitted whole into that canvas. Its old portrait rectangle cannot persist.
    process.stdin.write(command("set-publish-size", width=1000, height=800))
    row = bytes((255, 255, 0, 255)) * 250 + bytes((255, 0, 255, 255)) * 250
    body = b"\x02" + struct.pack(">II", 500, 400) + row * 400
    process.stdin.write(struct.pack(">I", len(body)) + body); process.stdin.flush()
    for attempt in range(30):
        process.stdin.write(struct.pack(">I", len(body)) + body)
        process.stdin.write(command("probe-frame")); process.stdin.flush()
        until(lambda item: item[0] == 1 and item[1].get("event") == "probe-frame")
        _, frame = until(lambda item: item[0] == 2)
        uid_size = struct.unpack(">I", frame[:4])[0]
        width, height = struct.unpack(">II", frame[4 + uid_size:12 + uid_size])
        assert (width, height) == (720, 1280), "legacy live encoder canvas changed"
        pixels = frame[12 + uid_size:]
        pixel = lambda x, y: pixels[(y * width + x) * 4:(y * width + x) * 4 + 4]
        if pixel(180, 640) == bytes((255, 255, 0, 255)) and pixel(540, 640) == bytes((255, 0, 255, 255)):
            assert pixel(360, 0) == bytes((0, 0, 0, 255)) and pixel(360, 1279) == bytes((0, 0, 0, 255))
            assert pixel(0, 400) == bytes((255, 255, 0, 255)) and pixel(719, 880) == bytes((255, 0, 255, 255))
            break
        time.sleep(.033)
    else:
        raise AssertionError("legacy live crop update never reached its fixed encoder canvas")
    process.stdin.write(command("probe-peer", uid="2")); process.stdin.flush()
    assert until(lambda item: item[0] == 1 and item[1].get("event") == "probe-peer")[1]["accepted"]
    process.stdin.write(command("probe-peer", uid="3")); process.stdin.flush()
    until(lambda item: item[0] == 1 and item[1].get("event") == "error")
    until(lambda item: item[0] == 1 and item[1].get("event") == "stopped")
    assert process.wait(timeout=5) == 0
finally:
    if process.poll() is None:
        process.kill(); process.wait(timeout=5)

# Closing the owner pipe before the first frame is a clean, bounded teardown.
closed = run(["--self-test-ipc"])
assert closed.returncode == 0
assert any(kind == 1 and body.get("event") == "stopped" for kind, body in packets(closed.stdout))
print("Official RTC initialize/source/raw output, landscape and portrait pixels, stdin/stdout, peer isolation, wrong files, EOF shutdown: PASS")
