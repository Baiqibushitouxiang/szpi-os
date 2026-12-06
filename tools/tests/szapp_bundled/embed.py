"""为主机测试生成与 IDF EMBED_FILES 同名的起止符号，包含原包的每个字节。"""
import sys
from pathlib import Path

out = Path(sys.argv[1])
masm = out.suffix == ".asm"
lines = [".const" if masm else ".section .rodata"]
for name in sys.argv[2:]:
    path = Path(name)
    label = "_binary_" + path.stem + "_szapp_"
    for suffix in ("start", "end"):
        sym = label + suffix
        lines.extend(["PUBLIC " + sym, sym + " LABEL BYTE"] if masm else [".global " + sym, sym + ":"])
        if suffix == "start":
            data = path.read_bytes()
            for i in range(0, len(data), 48):
                lines.append(("DB " if masm else ".byte ") + ",".join(map(str, data[i:i+48])))
if masm:
    lines.append("END")
out.write_text("\n".join(lines) + "\n", encoding="ascii")
