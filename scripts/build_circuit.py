#!/usr/bin/env python3
"""Builds Circuit from your own disc image.

    python3 scripts/build_circuit.py pipeline       # disc to build/circuit
    python3 scripts/build_circuit.py build          # after a change to games/acff/port/
    python3 scripts/build_circuit.py run -- --mute  # start the game, options go to the port
"""

from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / "games" / "acff"
BUILD = ROOT / "build"
CONFIG = json.loads((GAME / "game.json").read_text(encoding="utf-8"))
EXECUTABLE = GAME / "extracted" / "BOOT.BIN"
SECTOR = 2048


def run(*cmd) -> None:
    print("+", " ".join(map(str, cmd)), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=ROOT, check=True)


def disc() -> Path:
    path = (GAME / CONFIG["iso"]).resolve()
    if not path.is_file():
        raise SystemExit(f"no disc image at {path}")
    return path


def read_from_iso(image: Path, wanted: str) -> bytes:
    with open(image, "rb") as f:
        def read(sector: int, size: int) -> bytes:
            f.seek(sector * SECTOR)
            return f.read(size)

        root = read(16, SECTOR)[156:190]
        sector, size = (int.from_bytes(root[at:at + 4], "little") for at in (2, 10))
        for part in wanted.split("/"):
            directory, at = read(sector, size), 0
            while at < len(directory):
                length = directory[at]
                if not length:
                    at = (at // SECTOR + 1) * SECTOR
                    continue
                name = directory[at + 33:at + 33 + directory[at + 32]].split(b";")[0]
                if name == part.encode():
                    sector, size = (int.from_bytes(directory[at + k:at + k + 4], "little") for k in (2, 10))
                    break
                at += length
            else:
                raise SystemExit(f"{image.name} has no {wanted}")
        return read(sector, size)


def extract(_args) -> None:
    data = read_from_iso(disc(), CONFIG["executable"])
    digest = hashlib.sha256(data).hexdigest()
    if digest != CONFIG["executable_sha256"]:
        raise SystemExit(f"this isn't the supported version of the game, its BOOT.BIN is {digest}")
    EXECUTABLE.parent.mkdir(parents=True, exist_ok=True)
    EXECUTABLE.write_bytes(data)


def lift(_args) -> None:
    folder = BUILD / "tools"
    run("cmake", "-S", ROOT / "engine", "-B", folder, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DPSPRECOMP_PROFILE=")
    run("cmake", "--build", folder, "--target", "psp_recomp")
    run(folder / "psp_recomp", EXECUTABLE, "--auto", GAME / "src" / "lifted", CONFIG["load_base"], "0x4000")


def build(_args) -> None:
    folder = BUILD / "cmake"
    run("cmake", "-S", ROOT, "-B", folder, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_CXX_COMPILER=clang++", "-DPSPRECOMP_BUILD_TESTS=OFF")
    run("cmake", "--build", folder)


def play(args) -> None:
    raise SystemExit(subprocess.run([str(BUILD / "circuit"), "--disc", str(disc()), *args.options], cwd=ROOT).returncode)


def pipeline(args) -> None:
    for step in (extract, lift, build):
        step(args)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    steps = {"pipeline": pipeline, "extract": extract, "lift": lift, "build": build, "run": play}
    parser.add_argument("step", choices=steps)
    parser.add_argument("options", nargs="*", help="for run: passed on to the port")
    args = parser.parse_args()
    try:
        steps[args.step](args)
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"failed: {error}")


if __name__ == "__main__":
    main()
