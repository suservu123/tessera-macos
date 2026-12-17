#!/usr/bin/env python3
import pathlib
import shutil
import struct
import sys

I386_PATCHES = [
    (
        bytes.fromhex("c70137000000c741041e000000c741080c000000"),
        bytes.fromhex("c7017d000000c741041e000000c741080c000000"),
    ),
    (
        bytes.fromhex("c70135000000c7410426000000c741080c000000"),
        bytes.fromhex("c7017b000000c7410426000000c741080c000000"),
    ),
    (
        bytes.fromhex("c70136000000c7410422000000c741080c000000"),
        bytes.fromhex("c7017c000000c7410422000000c741080c000000"),
    ),
    (
        bytes.fromhex("c70135000000c741080c00000066c7410e0100"),
        bytes.fromhex("c7017b000000c741080c00000066c7410e0100"),
    ),
]


def _arm64_seq(words):
    return b"".join(struct.pack("<I", w) for w in words)


AARCH64_PATCHES = [
    (
        _arm64_seq([0xD28006E8, 0x2A1F03E0, 0xF2C003C8]),
        _arm64_seq([0xD2800FA8, 0x2A1F03E0, 0xF2C003C8]),
    ),
    (
        _arm64_seq([0xD28006A8, 0x2A1F03E0, 0xF2C004C8]),
        _arm64_seq([0xD2800F68, 0x2A1F03E0, 0xF2C004C8]),
    ),
    (
        _arm64_seq([0xD28006C8, 0x2A1F03E0, 0xF2C00448]),
        _arm64_seq([0xD2800F88, 0x2A1F03E0, 0xF2C00448]),
    ),
    (
        _arm64_seq([0x528006A8, 0x52800189, 0xB9000048, 0x52800028, 0xB9000849, 0x79001C48]),
        _arm64_seq([0x52800F68, 0x52800189, 0xB9000048, 0x52800028, 0xB9000849, 0x79001C48]),
    ),
]


def patch_dll(path: pathlib.Path, patches):
    if not path.is_file():
        return
    data = bytearray(path.read_bytes())
    already = sum(1 for _, new in patches if data.count(new) > 0)
    needed = sum(1 for old, _ in patches if data.count(old) > 0)
    if needed == 0 and already == len(patches):
        print(f"rgb32 patch: already applied to {path}")
        return
    if needed != len(patches):
        print(f"rgb32 patch: skipped {path} (matched {needed}/{len(patches)} patterns)")
        return
    bak = path.with_suffix(".dll.orig")
    if not bak.exists():
        shutil.copy2(path, bak)
    total = 0
    for old, new in patches:
        idx = 0
        while True:
            pos = data.find(old, idx)
            if pos < 0:
                break
            data[pos : pos + len(old)] = new
            total += 1
            idx = pos + len(new)
    path.write_bytes(data)
    print(f"rgb32 patch: updated {total} R32G32B32 entries in {path}")


def main():
    roots = [pathlib.Path(a) for a in sys.argv[1:]]
    if not roots:
        home = pathlib.Path.home() / "projects/protium-release"
        roots = [home / "runtime-d3d12mtl", home / "runtime-stock"]
    for rt in roots:
        patch_dll(rt / "lib/wine/i386-windows/d3d11.dll", I386_PATCHES)
        patch_dll(rt / "lib/wine/aarch64-windows/d3d11.dll", AARCH64_PATCHES)


if __name__ == "__main__":
    main()
