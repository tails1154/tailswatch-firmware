"""Create a build-local archive with one overridable ESP-IDF symbol."""
from pathlib import Path
import struct
import sys

source, target = map(Path, sys.argv[1:3])
symbol_name = sys.argv[3].encode() if len(sys.argv) > 3 else b"ieee80211_raw_frame_sanity_check"
replacement = sys.argv[4].encode() if len(sys.argv) > 4 else symbol_name
if len(replacement) != len(symbol_name):
    raise ValueError("Replacement symbol must have the same length")
data = bytearray(source.read_bytes())
if data[:8] != b"!<arch>\n":
    raise ValueError("Expected a regular ar archive")
changed = 0
member = 8
while member + 60 <= len(data):
    size = int(data[member + 48:member + 58])
    start = member + 60
    if data[start:start + 6] == b"\x7fELF\x01\x01":
        section_table = struct.unpack_from("<I", data, start + 32)[0]
        entry_size, count = struct.unpack_from("<HH", data, start + 46)
        sections = [struct.unpack_from("<10I", data, start + section_table + i * entry_size)
                    for i in range(count)]
        for section in sections:
            if section[1] != 2:
                continue
            strings = sections[section[6]]
            names = data[start + strings[4]:start + strings[4] + strings[5]]
            for offset in range(section[4], section[4] + section[5], section[9]):
                symbol = start + offset
                name_offset = struct.unpack_from("<I", data, symbol)[0]
                name_end = names.find(0, name_offset)
                if names[name_offset:name_end] == symbol_name:
                    if data[symbol + 12] >> 4 != 1:
                        raise ValueError("Unexpected driver symbol binding")
                    data[symbol + 12] = 0x20 | (data[symbol + 12] & 15)
                    data[start + strings[4] + name_offset:
                         start + strings[4] + name_offset + len(replacement)] = replacement
                    changed += 1
    member = start + size + (size & 1)
if changed != 1:
    raise ValueError(f"Expected one definition of {symbol_name!r}, found {changed}")
target.write_bytes(data)
