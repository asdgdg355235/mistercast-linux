from pathlib import Path
import sys

output, avir, finish = map(Path, sys.argv[1:])
with output.open("w") as header:
    for name, path in [("avirShader", avir), ("finishShader", finish)]:
        header.write(f'inline constexpr char {name}[] = R"shader(\n')
        header.write(path.read_text().split("\n", 1)[1])
        header.write(')shader";\n')
