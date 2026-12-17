#!/usr/bin/env python3
"""Inspect native RV64 PE companion images before creating a Wine prefix.

Run from the Wine build directory. No Wine execution or third-party
Python modules are required. This checks the resources used by SetupAPI,
not the native ELF implementations or runtime registration.
"""
import argparse
import pathlib
import struct
import sys


def u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def pe_resources(path):
    data = path.read_bytes()
    if data[:2] != b"MZ":
        raise ValueError("not an MZ image")
    pe = u32(data, 0x3c)
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("missing PE signature")
    machine = u16(data, pe + 4)
    count = u16(data, pe + 6)
    opt_size = u16(data, pe + 20)
    opt = pe + 24
    if machine != 0x5064 or u16(data, opt) != 0x20b:
        raise ValueError(f"expected RV64 PE32+, machine={machine:#x}, magic={u16(data, opt):#x}")
    if opt_size < 112:
        raise ValueError("truncated optional header")
    if u32(data, opt + 108) <= 2:
        return []
    if opt_size < 136:
        raise ValueError("truncated resource directory entry")
    base = u32(data, opt + 128)
    length = u32(data, opt + 132)
    if not base or not length:
        return []

    sections = []
    for i in range(count):
        off = opt + opt_size + 40 * i
        va, raw_size, raw = struct.unpack_from("<III", data, off + 12)
        sections.append((va, raw_size, raw))

    def rva_offset(rva, size):
        for va, raw_size, raw in sections:
            if va <= rva and size <= raw_size and rva - va <= raw_size - size:
                off = raw + rva - va
                if off + size <= len(data):
                    return off
        raise ValueError(f"unmapped resource RVA {rva:#x} size {size:#x}")

    def resource_offset(rel, size):
        if rel > length or size > length - rel:
            raise ValueError("resource directory offset outside declared size")
        return rva_offset(base + rel, size)

    def walk(rel, names):
        if len(names) >= 3:
            raise ValueError("unexpected resource directory depth")
        off = resource_offset(rel, 16)
        count = u16(data, off + 12) + u16(data, off + 14)
        entries = resource_offset(rel + 16, count * 8)
        for i in range(count):
            key, child = struct.unpack_from("<II", data, entries + 8 * i)
            if key & 0x80000000:
                rel_name = key & 0x7fffffff
                chars = u16(data, resource_offset(rel_name, 2))
                start = resource_offset(rel_name + 2, chars * 2)
                key = data[start:start + chars * 2].decode("utf-16le")
            if child & 0x80000000:
                yield from walk(child & 0x7fffffff, names + (key,))
            else:
                entry = resource_offset(child, 16)
                rva, size = struct.unpack_from("<II", data, entry)
                start = rva_offset(rva, size)
                yield names + (key,), data[start:start + size]

    return list(walk(0, ()))


def audit(root):
    checks = [
        ("dlls/actxprxy/riscv64-windows/actxprxy.dll", "WINE_REGISTRY", True),
        ("dlls/comctl32_v6/riscv64-windows/comctl32_v6.dll", 24, True),
        ("dlls/wineusb.sys/riscv64-windows/wineusb.sys", "WINE_DATA_FILE", False),
        ("dlls/atl100/riscv64-windows/atl100.dll", None, True),
        ("dlls/mountmgr.sys/riscv64-windows/mountmgr.sys", None, True),
        ("programs/rpcss/riscv64-windows/rpcss.exe", None, True),
    ]
    failures = 0
    for name, required_type, mandatory in checks:
        path = root / name
        if not path.is_file() and not mandatory:
            print(f"SKIP {name}: optional module not built")
            continue
        try:
            resources = pe_resources(path)
            matching = [(keys, blob) for keys, blob in resources
                        if keys and keys[0] == required_type]
            if required_type is not None and not matching:
                raise ValueError(f"missing resource type {required_type!r}")
            if "actxprxy.dll" in name:
                iid = b"6d5140c1-7436-11ce-8034-00aa006009fa"
                clsid = b"b8da6310-e19b-11d0-933c-00a0c90dcaa9"
                if not any(iid in blob.lower() and clsid in blob.lower()
                           for _, blob in matching):
                    raise ValueError("IServiceProvider registry script missing expected IID/CLSID")
            if "comctl32_v6" in name:
                if not any(len(keys) > 1 and isinstance(keys[1], str)
                           and keys[1].startswith("WINE_MANIFEST")
                           and b"microsoft.windows.common-controls" in blob.lower()
                           for keys, blob in matching):
                    raise ValueError("Common Controls assembly manifest missing")
            if "wineusb.sys" in name and not any(len(keys) > 1 and keys[1] == 1
                                                 and blob for keys, blob in matching):
                raise ValueError("wineusb.inf resource ID 1 missing or empty")
            print(f"PASS {name}: RV64 PE32+, {len(resources)} resource entries")
        except (OSError, ValueError, struct.error) as exc:
            print(f"FAIL {name}: {exc}")
            failures += 1
    print(f"{failures} companion image audit failure(s)")
    return bool(failures)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", nargs="?", default=".", type=pathlib.Path)
    sys.exit(audit(parser.parse_args().build_dir))
