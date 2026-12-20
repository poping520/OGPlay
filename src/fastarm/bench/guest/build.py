#!/usr/bin/env python3
"""Assembles the guest benchmarks into ../guest_programs.inc.

Needs a clang with the ARM target; the output is checked in, so ordinary builds do not run this.
Usage: python3 build.py [clang]
"""
import pathlib
import struct
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
BASE = 0x00010000
THUMB_BASE = 0x00030000
R_ARM_ABS32, R_ARM_REL32, R_ARM_CALL, R_ARM_JUMP24 = 2, 3, 28, 29
R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS = 43, 44
R_ARM_THM_CALL, R_ARM_THM_JUMP24, R_ARM_THM_JUMP11, R_ARM_THM_JUMP8, R_ARM_THM_JUMP19 = 10, 30, 102, 103, 51
R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS = 47, 48
FLAGS = ["--target=armv7a-none-eabi", "-O2", "-mfloat-abi=soft", "-ffreestanding", "-fno-builtin",
         "-fno-vectorize", "-fno-slp-vectorize", "-fno-exceptions", "-fno-unwind-tables", "-fomit-frame-pointer"]
# As Android builds for armeabi-v7a.
VFP_FLAGS = ["-mfpu=vfpv3-d16", "-mfloat-abi=softfp", "-ffp-contract=off", "-fno-math-errno"]


def thumb_branch_offset(high, low):
    s = high >> 10 & 1
    i1, i2 = ~(low >> 13 ^ s) & 1, ~(low >> 11 ^ s) & 1
    offset = s << 24 | i1 << 23 | i2 << 22 | (high & 0x3FF) << 12 | (low & 0x7FF) << 1
    return offset - (s << 25)


def load_text(path, address):
    """Returns .text and .rodata with relocations applied for `address`, {global symbol: address} and the offsets of
    the words that change when the program moves by a multiple of 64 KiB."""
    elf = path.read_bytes()
    shoff, = struct.unpack_from("<I", elf, 32)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", elf, 46)
    sections = [struct.unpack_from("<10I", elf, shoff + i * shentsize) for i in range(shnum)]

    def string(table, offset):
        start = sections[table][4] + offset
        return elf[start:elf.index(b"\0", start)].decode()

    names = [string(shstrndx, section[0]) for section in sections]
    text_index = names.index(".text")
    text = bytearray(elf[sections[text_index][4]:sections[text_index][4] + sections[text_index][5]])
    starts = {text_index: 0}
    for index, name in enumerate(names):
        if sections[index][5] and name.startswith((".data", ".bss")):
            raise SystemExit(f"{path.name}: unexpected section {name}")
        if sections[index][5] and name.startswith(".rodata"):
            text += b"\0" * (-len(text) % 16)
            starts[index] = len(text)
            text += elf[sections[index][4]:sections[index][4] + sections[index][5]]
    text += b"\0" * (-len(text) % 4)
    absolute = []
    symtab = next(s for s in sections if s[1] == 2)
    symbols = []
    for offset in range(symtab[4], symtab[4] + symtab[5], 16):
        name, value, _size, info, _other, shndx = struct.unpack_from("<IIIBBH", elf, offset)
        symbols.append((string(symtab[6], name), value, info, shndx))
    for section in sections:
        if section[1] != 9 or section[7] not in starts:
            continue
        for offset in range(section[4], section[4] + section[5], 8):
            place, info = struct.unpack_from("<II", elf, offset)
            place += starts[section[7]]
            _name, value, _info, shndx = symbols[info >> 8]
            if shndx not in starts:
                raise SystemExit(f"{path.name}: external reference {_name}")
            value += starts[shndx]
            word, = struct.unpack_from("<I", text, place)
            kind = info & 0xFF
            if kind in (R_ARM_ABS32, R_ARM_MOVT_ABS, R_ARM_THM_MOVT_ABS):
                absolute.append(place)
            if kind in (R_ARM_THM_CALL, R_ARM_THM_JUMP24):
                high, low = word & 0xFFFF, word >> 16
                offset = (value & ~1) - place + thumb_branch_offset(high, low)
                exchange = not value & 1 and kind == R_ARM_THM_CALL
                if exchange:
                    offset = offset + 3 & ~3
                s = offset >> 24 & 1
                j1, j2 = (offset >> 23 ^ s ^ 1) & 1, (offset >> 22 ^ s ^ 1) & 1
                high = high & 0xF800 | s << 10 | offset >> 12 & 0x3FF
                low = (low & 0xC000 | 0 if exchange else low & 0xD000 | 0x1000) | j1 << 13 | j2 << 11 | offset >> 1 & 0x7FF
                struct.pack_into("<HH", text, place, high, low)
                continue
            if kind in (R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS):
                high, low = word & 0xFFFF, word >> 16
                addend = (high & 0xF) << 12 | (high >> 10 & 1) << 11 | (low >> 12 & 7) << 8 | low & 0xFF
                half = (value + address + addend) >> (16 if kind == R_ARM_THM_MOVT_ABS else 0) & 0xFFFF
                high = high & 0xFBF0 | half >> 12 | (half >> 11 & 1) << 10
                low = low & 0x8F00 | (half >> 8 & 7) << 12 | half & 0xFF
                struct.pack_into("<HH", text, place, high, low)
                continue
            if kind == R_ARM_ABS32:
                word = (word + value + address) & 0xFFFFFFFF
            elif kind == R_ARM_REL32:
                word = (word + value - place) & 0xFFFFFFFF
            elif kind in (R_ARM_CALL, R_ARM_JUMP24):
                word = (word & 0xFF000000) | ((word + ((value - place) >> 2)) & 0xFFFFFF)
            elif kind in (R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS):
                addend = (word >> 4 & 0xF000) | (word & 0xFFF)
                half = (value + address + addend) >> (16 if kind == R_ARM_MOVT_ABS else 0) & 0xFFFF
                word = (word & 0xFFF0F000) | (half & 0xF000) << 4 | (half & 0xFFF)
            else:
                raise SystemExit(f"{path.name}: relocation type {kind}")
            struct.pack_into("<I", text, place, word)
    exported = {name: value + address for name, value, info, shndx in symbols if info >> 4 == 1 and shndx == text_index}
    return bytes(text), exported, absolute


def build(clang, base, thumb):
    """Returns the image, its entries and the image words that hold the upper half of an address in game.c."""
    image = bytearray(b"\0\xDF\0\xDF" if thumb else struct.pack("<I", 0xEF000000))  # svc #0: where programs return to
    entries = {}
    with tempfile.TemporaryDirectory() as directory:
        for source in ("micro.s", "mixed.c", "game.c", "conditional.s", "vfp.c", "neon.c"):
            output = pathlib.Path(directory) / (source + ".o")
            flags = [*FLAGS, "-mthumb" if thumb else "-marm"] + (["-DTHUMB"] if thumb else [])
            if source == "vfp.c":
                flags += VFP_FLAGS
            if source == "neon.c":
                flags += ["-mfpu=neon", "-mfloat-abi=softfp", "-ffp-contract=off"]
            language = ["-x", "assembler-with-cpp"] if source.endswith(".s") else []
            subprocess.run([clang, *flags, *language, "-c", str(HERE / source), "-o", str(output)], check=True)
            if source == "neon.c":
                image += b"\0" * (-len(image) % 16)
            start = len(image)
            text, symbols, absolute = load_text(output, base + start)
            image += text
            entries.update(symbols)
            if source == "game.c":
                moved = [start + place for place in absolute]
    return image, entries, moved


def main():
    clang = sys.argv[1] if len(sys.argv) > 1 else "clang"
    lines = ["// Generated by guest/build.py from the sources in guest. Do not edit."]
    for name, base, thumb in (("Guest", BASE, False), ("Thumb", THUMB_BASE, True)):
        image, entries, moved = build(clang, base, thumb)
        prefix = "t" if thumb else "k"
        words = struct.unpack(f"<{len(image) // 4}I", image)
        lines += ["", f"inline constexpr std::uint32_t k{name}Base = 0x{base:08X};", ""]
        lines += [f"inline constexpr std::uint32_t {prefix}_{entry} = 0x{address:08X};"
                  for entry, address in sorted(entries.items())]
        lines += ["", f"inline constexpr std::uint32_t k{name}Image[] = {{"]
        lines += ["    " + " ".join(f"0x{word:08X}," for word in words[i:i + 8]) for i in range(0, len(words), 8)]
        lines += ["};", "", "// Offsets of the instructions that load the upper half of an address, and of pointers, in game.c.",
                  f"inline constexpr std::uint32_t k{name}GameAbsolute[] = {{{', '.join(map(str, moved))}}};"]
    lines += [""]
    (HERE.parent / "guest_programs.inc").write_text("\n".join(lines), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
