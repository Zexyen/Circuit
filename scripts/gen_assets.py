#!/usr/bin/env python3
"""Turns the shaders, launcher/settings.json, the fonts, the icon and the logo into headers, and the icon into an .ico. CMake runs this."""
import json
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PORT = ROOT / "games/acff/port"
glslc, out = sys.argv[1], Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
quote = json.dumps

for shader in ("ge", "probe"):
    for stage in ("vert", "frag"):
        words = subprocess.run([glslc, "-O", "-mfmt=num", PORT / f"shaders/{shader}.{stage}", "-o", "-"],
                               check=True, capture_output=True, text=True).stdout
        (out / f"{shader}_{stage}_spv.h").write_text(
            f"#pragma once\n#include <cstdint>\nconstexpr std::uint32_t k{shader.title()}{stage.title()}[] = {{\n{words}}};\n")

KINDS = {"choice": "Choice", "slider": "Slider", "key": "Key"}
text = "#pragma once\nnamespace circuit {\n"
for tab in json.loads((ROOT / "launcher/settings.json").read_text())["tabs"]:
    rows = "".join(
        f"    {{{quote(r['key'])}, {quote(r['label'])}, {quote(r['help'])}, SettingKind::{KINDS[r['kind']]}, {quote(r['default'])}, "
        f"{{{', '.join(map(quote, r.get('values', [])))}}}, {{{', '.join(map(quote, r.get('labels', [])))}}}, "
        f"{r.get('min', 0)}, {r.get('max', 0)}, {r.get('step', 1)}}},\n" for r in tab["rows"])
    text += f"inline const std::vector<SettingRow> kRows_{tab['id']} = {{\n{rows}}};\n"
tabs = json.loads((ROOT / "launcher/settings.json").read_text())["tabs"]
text += "inline const std::vector<SettingTab> kSettingTabs = {" + ", ".join(f"{{{quote(t['title'])}, &kRows_{t['id']}}}" for t in tabs) + "};\n}\n"
(out / "settings_catalog.h").write_text(text)

data = "#pragma once\n"
for name, file in (("kFontWide", PORT / "fonts/orbitron-700.ttf"), ("kFontText", PORT / "fonts/rajdhani-600.ttf"), ("kIcon", ROOT / "assets/icon.png"),
                   ("kLogo", ROOT / "assets/logo-light.png")):
    data += f"inline const unsigned char {name}[] = {{{','.join(map(str, file.read_bytes()))}}};\n"
(out / "embedded.h").write_text(data)

# An .ico can hold a PNG as it is, it only needs a header. 0x0 means 256x256.
png = (ROOT / "assets/icon.png").read_bytes()
(out / "circuit.ico").write_bytes(struct.pack("<3H4B2H2I", 0, 1, 1, 0, 0, 0, 0, 1, 32, len(png), 22) + png)
