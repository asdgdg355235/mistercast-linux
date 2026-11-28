"""Embed validated SPIR-V words so a consumer can run from any directory."""
import pathlib
import struct
import sys

words = struct.iter_unpack("<I", pathlib.Path(sys.argv[1]).read_bytes())
pathlib.Path(sys.argv[2]).write_text(
    f"static constexpr uint32_t {sys.argv[3]}Code[] = {{\n" +
    ",\n".join(hex(word) for word, in words) + "\n};\n")
