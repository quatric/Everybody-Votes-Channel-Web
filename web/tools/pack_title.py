#!/usr/bin/env python3
"""Copies one channel's own files out of a Wii storage folder for the page: the title's
contents, and the shared ones its metadata names (shared1/content.map says which file each is).

    python3 web/tools/pack_title.py <Wii storage folder> <output folder>
"""

import shutil
import struct
import sys
from pathlib import Path

MAP_NAME_BYTES, MAP_ENTRY_BYTES, SHARED = 8, 28, 0x8000
CONTENT_COUNT, CONTENTS_AT, CONTENT_BYTES = 0x1DE, 0x1E4, 36


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.split("\n\n")[1].strip())
    storage, out = Path(sys.argv[1]), Path(sys.argv[2])
    titles = list(storage.glob("title/000100??/????????/content/title.tmd"))
    if len(titles) != 1:
        sys.exit(f"pack_title: expected one channel under {storage / 'title'}, found {len(titles)}")
    title = titles[0].parents[1]
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(title / "content", out / title.relative_to(storage) / "content")
    tmd = (title / "content/title.tmd").read_bytes()
    count = struct.unpack(">H", tmd[CONTENT_COUNT : CONTENT_COUNT + 2])[0]
    shared_map = (storage / "shared1/content.map").read_bytes() if (storage / "shared1/content.map").exists() else b""
    names = {
        shared_map[at + MAP_NAME_BYTES : at + MAP_ENTRY_BYTES]: shared_map[at : at + MAP_NAME_BYTES].decode()
        for at in range(0, len(shared_map) - MAP_ENTRY_BYTES + 1, MAP_ENTRY_BYTES)
    }
    kept = b""
    for i in range(count):
        record = tmd[CONTENTS_AT + CONTENT_BYTES * i : CONTENTS_AT + CONTENT_BYTES * (i + 1)]
        kind, digest = struct.unpack(">H", record[6:8])[0], record[16:36]
        if not kind & SHARED:
            continue
        if digest not in names:
            sys.exit(f"pack_title: content {i} is shared but isn't in shared1/content.map")
        (out / "shared1").mkdir(exist_ok=True)
        shutil.copy(storage / f"shared1/{names[digest]}.app", out / f"shared1/{names[digest]}.app")
        kept += names[digest].encode() + digest
    if kept:
        (out / "shared1/content.map").write_bytes(kept)


if __name__ == "__main__":
    main()
