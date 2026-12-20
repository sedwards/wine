#!/usr/bin/env python3
"""Report headless graphics capabilities without changing host configuration."""
import glob
import os
import shutil
import subprocess


def run(args, env):
    print("\n$", " ".join(args), flush=True)
    if not shutil.which(args[0]):
        print("Not installed")
        return
    try:
        result = subprocess.run(args, env=env, timeout=20, check=False)
        print("Exit status:", result.returncode)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print("Probe failed:", exc)


def main():
    env = os.environ.copy()
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    env["EGL_PLATFORM"] = "surfaceless"
    nodes = sorted(glob.glob("/dev/dri/renderD*"))
    print("DRM render nodes:", ", ".join(nodes) or "none")
    for node in nodes:
        sysfs = "/sys/class/drm/" + os.path.basename(node) + "/device/"
        for name in ("vendor", "device"):
            try:
                with open(sysfs + name, encoding="ascii") as file:
                    print(node, name, file.read().strip())
            except OSError:
                pass
        try:
            fd = os.open(node, os.O_RDWR | os.O_CLOEXEC)
            os.close(fd)
            print(node, "accessible")
        except OSError as exc:
            print(node, exc)
    run(["vulkaninfo", "--summary"], env)
    run(["eglinfo", "-B"], env)
    for node in nodes:
        run(["vainfo", "--display", "drm", "--device", node], env)
    run(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv"], env)
    print("\nInspect device type, VK_EXT_headless_surface, EGL renderer and")
    print("video encode entry points. GPU presence alone does not establish")
    print("Wine presentation or FreeRDP hardware encoding compatibility.")


if __name__ == "__main__":
    main()
