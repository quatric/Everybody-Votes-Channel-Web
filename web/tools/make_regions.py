"""Writes web/data/regions.js: for each country of the Americas (Wii country codes), its regions with their
coordinates, from AnyGlobe Changer's region_info.h (https://github.com/fishguy6564/AnyGlobe-Changer, GPL).
The Wii's region setting is a country code, a region number in it (1 is the country itself) and a place on the map.

    python3 web/tools/make_regions.py path/to/region_info.h
"""

import json
import re
import sys
from pathlib import Path

COUNTRY_CODES = [
    8,
    9,
    10,
    11,
    12,
    13,
    14,
    15,
    16,
    17,
    18,
    19,
    20,
    21,
    22,
    23,
    24,
    25,
    26,
    27,
    28,
    29,
    30,
    31,
    32,
    33,
    34,
    35,
    36,
    37,
    39,
    40,
    41,
    42,
    43,
    44,
    45,
    46,
    47,
    48,
    49,
    50,
    51,
    52,
]

text = Path(sys.argv[1]).read_text(encoding="latin-1")
names = {int(i): n for i, n in re.findall(r'regionData\[(\d+)\]\.name, "([^"]*)"', text)}
regions = {}
for code in COUNTRY_CODES:
    index = code - 1  # The table is in country-code order, from 1.
    found = {}
    for number, field, quoted, plain in re.findall(
        rf'regionData\[{index}\]\.sub\[(\d+)\]\.(name|lat|lon)(?:, "([^"]*)"|\s*=\s*(-?[0-9.]+))', text
    ):
        found.setdefault(int(number), {})[field] = quoted if field == "name" else float(plain)
    regions[code] = [names[index]] + [
        [found[i]["name"], found[i].get("lat", 0), found[i].get("lon", 0)] for i in sorted(found)
    ]
Path(__file__).resolve().parents[1].joinpath("data/regions.js").write_text(
    "// Made by web/tools/make_regions.py from AnyGlobe Changer's region_info.h (GPL): [country name, [region name, latitude, longitude]...] by Wii country code; region 1 is the country.\n"
    "var WII_REGIONS = " + json.dumps(regions, separators=(",", ":"), ensure_ascii=True) + ";\n"
)
print(sum(len(v) - 1 for v in regions.values()), "regions in", len(regions), "countries")
