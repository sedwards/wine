#!/usr/bin/env python3
"""Launch native RDP audio for a Wine desktop, application or regression test."""
import argparse
import os
import subprocess
import tempfile

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("supply a Wine desktop, application or test command after --")
    if os.geteuid() == 0:
        parser.error("run as the ordinary Wine user")
    with tempfile.TemporaryDirectory(prefix="wine-rdp-audio-", dir="/tmp") as directory:
        env = os.environ.copy()
        env["WINE_RDP_AUDIO_NATIVE"] = "1"
        env["WINE_RDP_AUDIO_SOCKET"] = os.path.join(directory, "pcm")
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        try:
            return subprocess.call(command, env=env)
        except KeyboardInterrupt:
            return 130

if __name__ == "__main__":
    raise SystemExit(main())
