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
                            "--publish-width", "1000", "--publish-height", "800"],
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
    offline_ready = until(lambda item: item[0] == 1 and item[1].get("event") == "offline-ready")
    assert offline_ready[1]["sdk_initialized"] and offline_ready[1]["join_attempted"] is False
    def check_crop(output_size, crop_size, left_color, right_color, letterbox=False):
        width, height = output_size
        source_width, source_height = crop_size
        row = bytes((*left_color, 255)) * (source_width // 2) + bytes((*right_color, 255)) * (source_width // 2)
        write(2, struct.pack(">II", source_width, source_height) + row * source_height)
        # This event is emitted only after the real SDK's synchronous I420 input
        # call, and carries the exact frame dimensions used by that call.
        ingress = until(lambda item: item[0] == 1 and item[1].get("event") == "native-input")
        assert (ingress[1]["width"], ingress[1]["height"]) == output_size, ingress
        for attempt in range(20):
            command("probe-frame")
            kind, frame = until(lambda item: item[0] == 2 or (item[0] == 1 and item[1].get("event") == "probe-frame-pending"))
            if kind == 1:
                time.sleep(.03)
                continue
            uid_size = struct.unpack(">I", frame[:4])[0]
            assert frame[4:4 + uid_size] == b"2"
            actual_size = struct.unpack(">II", frame[4 + uid_size:12 + uid_size])
            if actual_size != output_size:
                time.sleep(.03)
                continue
            pixels = frame[12 + uid_size:]
            assert len(pixels) == width * height * 4
            pixel = lambda x, y: tuple(pixels[(y * width + x) * 4:(y * width + x) * 4 + 3])
            close = lambda actual, expected: all(abs(a - b) <= 16 for a, b in zip(actual, expected))
            if not (close(pixel(width // 2 - width // 8, height // 2), left_color) and
                    close(pixel(width // 2 + width // 8, height // 2), right_color)):
                time.sleep(.03)
                continue
            # Sample the full crop at all edges and through its center. This
            # rejects stale rectangles, mixed old/new planes and aspect stretch.
            for y in (2, height // 4, height // 2, height - 3):
                for x in (width // 2 - width // 8, width // 2 + width // 8):
                    assert close(pixel(x, y), left_color if x < width // 2 else right_color), (output_size, x, y, pixel(x, y))
            if letterbox:
                for x in (2, width - 3):
                    assert close(pixel(x, height // 2), (0, 0, 0)), (output_size, x, pixel(x, height // 2))
            else:
                assert close(pixel(2, 2), left_color) and close(pixel(width - 3, height - 3), right_color), output_size
            # Once the new frame is visible, subsequent readback cannot regress
            # to an earlier size/content without any more submitted input.
            command("probe-frame")
            _, stable = until(lambda item: item[0] == 2)
            assert stable == frame, "native source regressed after live resize"
            return
        raise AssertionError(("crop never reached actual I420/native OBS source frame path", output_size))

    check_crop((1000, 800), (500, 400), (0, 0, 255), (255, 0, 0))
    # In-call format changes reuse the service and media input: no Connect/Join.
    for size, crop, left, right, letterbox in (
        ((640, 720), (320, 360), (0, 255, 0), (0, 255, 255), False),
        ((720, 1280), (360, 640), (255, 255, 0), (255, 0, 255), False),
        ((640, 720), (360, 640), (0, 255, 0), (0, 255, 255), True),
        ((1280, 720), (640, 360), (0, 0, 255), (255, 0, 0), False),
    ):
        command("set-publish-size", width=size[0], height=size[1])
        command("set-publish-size", width=size[0], height=size[1])  # idempotent
        check_crop(size, crop, left, right, letterbox)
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
