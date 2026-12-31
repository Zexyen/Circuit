#!/usr/bin/env python3
"""Starts a new game with no window, saves nothing, and lets the AI fight a league match.

    python3 scripts/boot_test.py            # about 15 seconds, needs your disc image and a GPU

Passes if the port runs the whole way without an error and the match is really being drawn.
It also checks that the launcher finds a disc that moved and starts the game.
The pictures are kept in build/boot_test so you can look at them.
"""

import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

from build_circuit import BUILD, disc

CONFIRM, BACK = "circle", "cross"
KEYS = [(500, CONFIRM), (800, "start"), (1000, CONFIRM),              # skip the movie, NEW GAME
        (1300, "right"), (1450, BACK), (1800, CONFIRM),               # English
        (2000, CONFIRM), (2200, CONFIRM), (2400, BACK), (2500, CONFIRM),  # a team name
        *((2700 + i * 20, "down") for i in range(1, 6)),               # LEAGUE MATCH
        (2850, CONFIRM), (3050, CONFIRM), (3150, "right"), (3250, CONFIRM), (3450, CONFIRM)]
MATCH = range(4800, 5401, 200)


def pixels(png: Path) -> bytes:
    data, at, body = png.read_bytes(), 8, b""
    while at < len(data):
        size = int.from_bytes(data[at:at + 4], "big")
        if data[at + 4:at + 8] == b"IDAT":
            body += data[at + 8:at + 8 + size]
        at += size + 12
    return zlib.decompress(body)


def launcher_problems(folder: Path) -> list[str]:
    """The launcher has to find a disc that moved, past a file that isn't one, and start the game with it."""
    folder.mkdir()
    (folder / "a.iso").write_text("not a disc")
    image, settings = folder / "moved here.ISO", folder / "pc_settings.ini"
    image.symlink_to(disc())
    settings.write_text(f"resolution = 1\ndisc = {folder / 'gone.iso'}\n")
    result = subprocess.run([BUILD / "circuit", "--data", folder, "--headless", "--mute", "--turbo", "--vblanks", "120", "--keys", "20:cross"],
                            capture_output=True, text=True, timeout=60, cwd=folder)
    (folder / "log.txt").write_text(result.stderr)
    problems = [] if "stopped after" in result.stderr else ["SORTIE didn't start the game"]
    return problems + ([] if f"disc = {image}\n" in settings.read_text() else ["the launcher didn't remember the disc it found"])


def main() -> None:
    BUILD.mkdir(exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix="boot_test-", dir=BUILD))
    (folder / "pc_settings.ini").write_text("resolution = 1\n")
    script = ",".join(f"{at}:{key}" for at, key in KEYS)
    result = subprocess.run([BUILD / "circuit", "--disc", disc(), "--data", folder, "--no-launcher", "--headless", "--mute", "--turbo",
                             "--vblanks", str(MATCH[-1]), "--keys", script, "--shots", folder, "--shot-every", "200"],
                            capture_output=True, text=True, timeout=120)
    (folder / "log.txt").write_text(result.stderr)
    problems = [] if result.returncode == 0 else [f"exit code {result.returncode}: {result.stderr.strip().splitlines()[-1]}"]
    problems += [line for line in result.stderr.splitlines() if "isn't supported yet" in line]
    problems += launcher_problems(folder / "launcher")
    frames = [folder / f"{at:06}.png" for at in MATCH]
    if missing := [f.name for f in frames if not f.is_file()]:
        problems.append(f"no picture for {', '.join(missing)}")
    else:
        images = [pixels(f) for f in frames]
        if len(set(images)) != len(images):
            problems.append("the match isn't moving")
        # A menu or a blank screen has few different bytes next to a drawn landscape.
        if any(len(zlib.compress(i, 1)) < 100_000 for i in images):
            problems.append("the match isn't being drawn")
    print("\n".join(problems) or "passed", f"({folder})")
    sys.exit(bool(problems))


if __name__ == "__main__":
    main()
