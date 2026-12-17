#!/usr/bin/env python3
"""Turn an installed title on a Wii storage folder into the layout the translator reads.

System titles such as the Wii Menu aren't on a disc. Their program is one of the title's
contents, and the menu's is an unusual one: its entry is a physical address, and its code
sits in a section marked as data. This writes a copy with those fixed, plus an empty disc
for the runtime. A channel's boot content is often only Nintendo's loader, which reads
the channel's real program from another content: then that program is written instead.
The storage folder is only read.

Usage: recomp/translate/prepare_title.py <Wii storage folder> <title high> <title low> <output folder>
Example: recomp/translate/prepare_title.py /path/to/NAND 00000001 00000002 recomp/build-menu/disc
"""

import hashlib
import struct
import sys
from pathlib import Path

from modules import find_modules, is_export_list

BOOT_INDEX_OFFSET = 0x1E0
CONTENT_COUNT_OFFSET = 0x1DE
CONTENTS_OFFSET = 0x1E4
CONTENT_BYTES = 36
CONTENT_INDEX_OFFSET = 4

HEADER_WORDS = 64
TEXT_SECTIONS = 7
ALL_SECTIONS = 18
OFFSETS, ADDRESSES, SIZES = 0, 18, 36
ENTRY = 56
CACHED_MEMORY = 0x80000000
BOOT_STUB_TARGET = 0x800037FC  # The stub ends by jumping to the address stored here.

EMPTY_BOOT_BYTES = 0x440
EMPTY_FILE_TABLE = struct.pack(">BBHII", 1, 0, 0, 0, 1) + b"\0"


def boot_content_name(tmd):
    """The boot content's file name, from the title's metadata."""
    boot_index = struct.unpack_from(">H", tmd, BOOT_INDEX_OFFSET)[0]
    count = struct.unpack_from(">H", tmd, CONTENT_COUNT_OFFSET)[0]
    for number in range(count):
        record = CONTENTS_OFFSET + number * CONTENT_BYTES
        if struct.unpack_from(">H", tmd, record + CONTENT_INDEX_OFFSET)[0] == boot_index:
            return f"{struct.unpack_from('>I', tmd, record)[0]:08x}.app"
    raise SystemExit("The title has no boot content")


def next_free_text_section(header):
    for section in range(TEXT_SECTIONS):
        if not header[SIZES + section]:
            return section
    raise SystemExit("No free text section")


def word_at(program, header, address):
    """Reads a word from the program by the address it loads at."""
    for section in range(ALL_SECTIONS):
        start, size = header[ADDRESSES + section], header[SIZES + section]
        if start <= address < start + size:
            return struct.unpack_from(">I", program, header[OFFSETS + section] + address - start)[0]
    raise SystemExit(f"Nothing loads at {address:08x}")


def program_with_code_marked(program):
    """Lists every section holding code as text, and enters at the program's real start."""
    header = list(struct.unpack_from(f">{HEADER_WORDS}I", program))
    for section in range(TEXT_SECTIONS, ALL_SECTIONS):
        if header[SIZES + section]:
            text = next_free_text_section(header)
            for field in (OFFSETS, ADDRESSES, SIZES):
                header[field + text] = header[field + section]
                header[field + section] = 0
    if header[ENTRY] < CACHED_MEMORY:  # A boot stub: start where it would go, as it only sets up memory mapping.
        header[ENTRY] = word_at(program, header, BOOT_STUB_TARGET)
    return struct.pack(f">{HEADER_WORDS}I", *header) + program[HEADER_WORDS * 4 :]


SHARED = 0x8000
MAP_ENTRY_BYTES, MAP_NAME_BYTES = 28, 8


def content_files(storage, tmd, content):
    """(name, bytes) for each of the title's contents, its own and shared ones."""
    shared_map = (
        (storage / "shared1" / "content.map").read_bytes() if (storage / "shared1" / "content.map").exists() else b""
    )
    shared = {
        shared_map[at + MAP_NAME_BYTES : at + MAP_ENTRY_BYTES]: shared_map[at : at + MAP_NAME_BYTES].decode()
        for at in range(0, len(shared_map) - MAP_ENTRY_BYTES + 1, MAP_ENTRY_BYTES)
    }
    count = struct.unpack_from(">H", tmd, CONTENT_COUNT_OFFSET)[0]
    for number in range(count):
        record = CONTENTS_OFFSET + number * CONTENT_BYTES
        content_id, _, kind = struct.unpack_from(">IHH", tmd, record)
        digest = tmd[record + 16 : record + 36]
        path = (
            storage / "shared1" / f"{shared[digest]}.app"
            if kind & SHARED and digest in shared
            else content / f"{content_id:08x}.app"
        )
        if path.exists():
            data = path.read_bytes()
            if hashlib.sha1(data).digest() != digest:
                raise SystemExit(f"{path} doesn't match the title's metadata")
            yield path.name, data


LOADER_FROM = 0x81000000  # A boot program running from here only loads another: Nintendo's channel loader.


def looks_like_program(data):
    """Whether data starts with a plausible DOL header: sections inside the file and MEM1,
    and an entry inside a text section."""
    if len(data) < HEADER_WORDS * 4:
        return False
    header = struct.unpack_from(f">{HEADER_WORDS}I", data)
    text = []
    for section in range(ALL_SECTIONS):
        offset, address, size = header[OFFSETS + section], header[ADDRESSES + section], header[SIZES + section]
        if not size:
            continue
        if (
            offset < HEADER_WORDS * 4
            or offset + size > len(data)
            or not CACHED_MEMORY <= address < CACHED_MEMORY + 0x1800000
        ):
            return False
        if section < TEXT_SECTIONS:
            text.append((address, size))
    return any(start <= header[ENTRY] < start + size for start, size in text)


def loaded_program(storage, tmd, content, boot):
    """The program a channel loader loads, when the boot content is one: Nintendo's NAND
    loader runs from high in MEM1 and reads the title's one other program from its
    contents, then jumps into it. That program is what gets translated. None otherwise."""
    marked = program_with_code_marked(boot)
    header = struct.unpack_from(f">{HEADER_WORDS}I", marked)
    if header[ENTRY] < LOADER_FROM:
        return None
    programs = [
        (name, data)
        for name, data in content_files(storage, tmd, content)
        if data is not boot and looks_like_program(data) and data != boot
    ]
    if len(programs) != 1:
        return None
    print(f"the boot content is a loader; translating {programs[0][0]}, the program it loads")
    return programs[0][1]


def write_if_changed(path, data):
    """Keeps the file's time when nothing changed, so the build doesn't translate the program again."""
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)


def write_modules(storage, tmd, content, system):
    """Code modules the title loads at run time, unpacked, for the translator."""
    folder = system / "modules"
    folder.mkdir(exist_ok=True)
    found = find_modules(list(content_files(storage, tmd, content)))
    kept = {f"{m.name}.{'sel' if is_export_list(m) else 'rso'}" for m in found}
    for old in list(folder.glob("*.rso")) + list(folder.glob("*.sel")):
        if old.name not in kept:
            old.unlink()
    for module in found:
        kind = "sel" if is_export_list(module) else "rso"
        write_if_changed(folder / f"{module.name}.{kind}", module.data)
        print(f"{'export list' if kind == 'sel' else 'module'} {module.name}: {len(module.data)} bytes")


def main():
    storage, high, low, output = Path(sys.argv[1]), sys.argv[2], sys.argv[3], Path(sys.argv[4])
    content = storage / "title" / high / low / "content"
    tmd = (content / "title.tmd").read_bytes()
    system = output / "sys"
    system.mkdir(parents=True, exist_ok=True)
    write_if_changed(output / "tmd.bin", tmd)
    boot = (content / boot_content_name(tmd)).read_bytes()
    loaded = loaded_program(storage, tmd, content, boot)
    write_if_changed(
        system / "main.dol", loaded if loaded else program_with_code_marked(boot)
    )  # A loaded program is a usual one.
    # A channel's disc ID is its title ID as text (HAJE), whose last letter is its region, which sets the console's.
    boot_header = bytearray(EMPTY_BOOT_BYTES)
    boot_header[:4] = bytes.fromhex(low)
    write_if_changed(system / "boot.bin", bytes(boot_header))
    write_if_changed(system / "fst.bin", EMPTY_FILE_TABLE)
    (output / "files").mkdir(exist_ok=True)
    write_modules(storage, tmd, content, system)


if __name__ == "__main__":
    main()
