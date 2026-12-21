#!/usr/bin/env python3
# Optional development provisioning helper. Not needed by the RDP server.
# Uses OpenSSL only for the NT password hash required by the WinPR SAM.
import getpass
import os
import re
import subprocess
import sys

def main():
    if len(sys.argv) != 3 or not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", sys.argv[1]):
        raise SystemExit("Usage: python3 create-sam.py USER /absolute/path/to/SAM")
    user, path = sys.argv[1:]
    if not os.path.isabs(path) or not sys.stdin.isatty():
        raise SystemExit("Use an absolute SAM path and an interactive terminal.")
    password = getpass.getpass("New RDP password: ")
    if len(password) < 12 or password != getpass.getpass("Confirm RDP password: "):
        raise SystemExit("Use a matching password of at least 12 characters.")
    data = password.encode("utf-16-le")
    for args in (["openssl", "dgst", "-md4", "-binary"],
                 ["openssl", "dgst", "-provider", "legacy", "-md4", "-binary"]):
        result = subprocess.run(args, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode == 0 and len(result.stdout) == 16:
            break
    else:
        raise SystemExit("OpenSSL MD4 unavailable; use your distribution's WinPR SAM provisioning tools.")
    # The SAM entry is password-equivalent secret material. No plaintext
    # or hash is printed, and existing files are never overwritten.
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="ascii") as output:
        output.write(f"{user}:::{result.stdout.hex()}:::\n")
    print("Created private RDP SAM file.")

if __name__ == "__main__":
    main()
