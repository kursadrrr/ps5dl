#!/usr/bin/env python3
import sys

if len(sys.argv) != 4:
    print("Usage: gen_asset.py <input_file> <output_header> <symbol_name>")
    sys.exit(1)

in_path, out_path, sym = sys.argv[1], sys.argv[2], sys.argv[3]
with open(in_path, "rb") as f:
    data = f.read()

with open(out_path, "w", encoding="utf-8") as f:
    guard = sym.upper() + "_H"
    f.write(f"#ifndef {guard}\n#define {guard}\n#include <stddef.h>\n\n")
    f.write(f"static const unsigned char {sym}[] = {{\n")
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        f.write("  " + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
    f.write("  0x00\n};\n")
    f.write(f"static const size_t {sym}_len = {len(data)};\n")
    f.write(f"#endif /* {guard} */\n")
print(f"Generated {out_path} ({len(data)} bytes)")
