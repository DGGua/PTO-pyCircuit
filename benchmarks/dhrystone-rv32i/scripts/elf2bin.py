#!/usr/bin/env python3
"""Flatten an RV32 ELF into the 64 KiB memory image the rv32i EEI expects.

Every PT_LOAD segment is copied to (p_paddr - BASE); .bss stays zero.
Self-contained on purpose: no dependency on pyCircuit's verification code.
"""
import struct
import sys

BASE = 0x80000000
SIZE = 0x10000


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: elf2bin.py <in.elf> <out.bin>", file=sys.stderr)
        return 2
    data = open(sys.argv[1], "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit("not a little-endian ELF32 file")
    (e_phoff,) = struct.unpack_from("<I", data, 0x1C)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x2A)
    image = bytearray(SIZE)
    for i in range(e_phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz, p_memsz, _f, _a = (
            struct.unpack_from("<8I", data, e_phoff + i * e_phentsize)
        )
        if p_type != 1 or p_memsz == 0:
            continue
        start = p_paddr - BASE
        if start < 0 or start + p_memsz > SIZE:
            raise SystemExit(
                f"segment 0x{p_paddr:08x}+{p_memsz} is outside the 64 KiB EEI window"
            )
        image[start : start + p_filesz] = data[p_offset : p_offset + p_filesz]
    open(sys.argv[2], "wb").write(image)
    return 0


if __name__ == "__main__":
    sys.exit(main())
