#!/usr/bin/env python3
"""Run an RDP desktop with a dedicated PulseAudio-compatible playback sink.

This does not change the server's default sink or capture its microphone.
Only audio routed to the new sink is forwarded. All PCM is kept in memory.
"""
import argparse
import os
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import uuid

BLOCK = 960 * 4


def capture(proc, path, stop):
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        sock.setblocking(False)
        while not stop.is_set():
            data = proc.stdout.read(BLOCK)
            if len(data) != BLOCK:
                if not stop.is_set():
                    print("RDP audio: capture ended", flush=True)
                return
            try:
                sock.sendto(data, path)
            except (FileNotFoundError, ConnectionRefusedError, BlockingIOError):
                # No listener yet, disconnected, or congested: never queue
                # old audio. Keep consuming from the sink monitor.
                continue
            except OSError as exc:
                if not stop.is_set():
                    print("RDP audio: send failed:", exc, flush=True)
                return


def terminate(proc):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("supply the Wine desktop command after --")
    for tool in ("pactl", "parec"):
        if not shutil.which(tool):
            parser.error(tool + " is required (install pulseaudio-utils)")
    if os.geteuid() == 0:
        parser.error("run as the ordinary Wine user")

    sink = "wine_rdp_" + uuid.uuid4().hex
    module = None
    recorder = desktop = None
    worker = None
    stop = threading.Event()
    # Avoid deeply nested runtime paths exceeding sockaddr_un.sun_path.
    with tempfile.TemporaryDirectory(prefix="wine-rdp-audio-", dir="/tmp") as directory:
        path = os.path.join(directory, "pcm")
        env = os.environ.copy()
        env["WINE_RDP_AUDIO_NATIVE"] = "0"  # explicitly select legacy PCM bridge
        env["WINE_RDP_AUDIO_SOCKET"] = path
        env["PULSE_SINK"] = sink
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        # SIGTERM follows the same cleanup path as Ctrl-C.
        def interrupted(signum, frame):
            raise KeyboardInterrupt
        old_term = signal.signal(signal.SIGTERM, interrupted)
        try:
            module = subprocess.check_output(
                ["pactl", "load-module", "module-null-sink", "sink_name=" + sink,
                 "format=s16le", "rate=48000", "channels=2",
                 "sink_properties=device.description=Wine_RDP"],
                text=True, timeout=10).strip()
            if not module.isdecimal():
                raise RuntimeError("pactl returned an invalid module ID")
            print("RDP audio sink:", sink, flush=True)
            recorder = subprocess.Popen(
                ["parec", "--raw", "--device=" + sink + ".monitor",
                 "--format=s16le", "--rate=48000", "--channels=2",
                 "--latency-msec=20"], stdout=subprocess.PIPE)
            worker = threading.Thread(target=capture, args=(recorder, path, stop),
                                      daemon=True)
            worker.start()
            desktop = subprocess.Popen(command, env=env)
            return desktop.wait()
        except KeyboardInterrupt:
            return 130
        finally:
            stop.set()
            terminate(desktop)
            terminate(recorder)
            if worker:
                worker.join(timeout=3)
            if recorder:
                recorder.stdout.close()
            if module and module.isdecimal():
                try:
                    subprocess.run(["pactl", "unload-module", module], check=False,
                                   timeout=10)
                except (OSError, subprocess.TimeoutExpired) as exc:
                    print("RDP audio: unable to unload sink:", exc, flush=True)
            signal.signal(signal.SIGTERM, old_term)


if __name__ == "__main__":
    raise SystemExit(main())
