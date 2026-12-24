#!/usr/bin/env python3
"""Opens your own channel WAD into a Wii storage folder with the channel installed, the
layout recomp/translate/prepare_title.py reads:

    python3 web/tools/extract_wad.py <channel .wad> <output folder>

    <output>/title/<high>/<low>/content/title.tmd
    <output>/title/<high>/<low>/content/<content id>.app    (each one decrypted)

Needs libWiiPy (pip install libWiiPy, in a virtual environment), which holds the keys a WAD
is opened with; none are kept in this project. Each content is checked against the SHA-1
in the channel's own metadata before it is written. The output is Nintendo's, so it stays
on your computer: web/build/ is not for sharing.
"""

import hashlib
import sys
from pathlib import Path


def stop(message):
    sys.exit(f"extract_wad: {message}")


def main():
    if len(sys.argv) != 3:
        stop(__doc__.split("\n\n")[1].strip())
    wad, out = Path(sys.argv[1]), Path(sys.argv[2])
    try:
        import libWiiPy
    except ImportError:
        stop(
            "libWiiPy is needed: python3 -m venv web/.venv && web/.venv/bin/pip install libWiiPy, then run this with web/.venv/bin/python"
        )
    title = libWiiPy.title.Title()
    title.load_wad(wad.read_bytes())
    title_id = title.tmd.title_id
    title_id = f"{title_id:016x}" if isinstance(title_id, int) else str(title_id).lower().replace("-", "")
    if len(title_id) != 16 or title_id[:8] not in ("00010001", "00010002"):
        stop(f"{wad.name} is title {title_id}, not a channel")
    folder = out / "title" / title_id[:8] / title_id[8:]
    content = folder / "content"
    content.mkdir(parents=True, exist_ok=True)
    (folder / "data").mkdir(parents=True, exist_ok=True)
    (content / "title.tmd").write_bytes(title.tmd.dump())
    shared, shared_map = out / "shared1", b""
    for record in title.tmd.content_records:
        data = title.get_content_by_index(record.index)
        expected = bytes(record.content_hash)
        if len(expected) == 40:  # libWiiPy keeps the hash as its hex text.
            expected = bytes.fromhex(expected.decode())
        if hashlib.sha1(data[: record.content_size]).digest() != expected:
            stop(f"content {record.index} doesn't match the hash in the metadata (a damaged or wrong WAD?)")
        if int(record.content_type) & 0x8000:  # Shared: kept in shared1 under a name of its own, listed in content.map.
            shared.mkdir(exist_ok=True)
            name = f"{len(shared_map) // 28:08x}"
            (shared / f"{name}.app").write_bytes(data[: record.content_size])
            shared_map += name.encode() + expected
            print(f"wrote shared1/{name}.app ({record.content_size} bytes)")
            continue
        (content / f"{record.content_id:08x}.app").write_bytes(data[: record.content_size])
        print(f"wrote {record.content_id:08x}.app ({record.content_size} bytes)")
    if shared_map:
        (shared / "content.map").write_bytes(shared_map)


if __name__ == "__main__":
    main()
