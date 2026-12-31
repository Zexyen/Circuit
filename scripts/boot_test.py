#!/usr/bin/env python3
"""Starts a new game with no window, saves nothing, and lets the AI fight a league match.

    python3 scripts/boot_test.py            # about 15 seconds, needs your disc image and a GPU

Plays it twice at once, in the PSP's shape and in 21:9. Passes if the port runs the whole way without an error, the
match is really being drawn and the wide picture has the same match in the middle with more of the arena around it.
A third run stops at the central menu at 4x and checks that the two halves of its map join without a line.
It also checks that the launcher finds a disc that moved and starts the game, and that the opening movie ends without a hang.
The pictures are kept in build/boot_test so you can look at them.
"""

import subprocess
import sys
import tempfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from build_circuit import BUILD, disc

# The mouse does the confirming and moving down, so its default buttons get tested too.
CONFIRM, BACK, DOWN = "mouse_left", "mouse_right", "wheel_down"
KEYS = [(500, CONFIRM), (800, "start"), (1000, CONFIRM),              # skip the movie, NEW GAME
        (1300, "right"), (1450, BACK), (1800, CONFIRM),               # English
        (2000, CONFIRM), (2200, CONFIRM), (2400, BACK), (2500, CONFIRM),  # a team name
        *((2700 + i * 20, DOWN) for i in range(1, 6)),               # LEAGUE MATCH
        (2850, CONFIRM), (3050, CONFIRM), (3150, "right"), (3250, CONFIRM), (3450, CONFIRM)]
MATCH = range(4800, 5401, 200)
MENU = 2700


def pixels(png: Path) -> list[bytes]:
    """The picture's rows, four bytes a pixel."""
    data, at, body = png.read_bytes(), 8, b""
    while at < len(data):
        size = int.from_bytes(data[at:at + 4], "big")
        if data[at + 4:at + 8] == b"IDAT":
            body += data[at + 8:at + 8 + size]
        at += size + 12
    raw, stride = zlib.decompress(body), int.from_bytes(data[16:20], "big") * 4
    rows, above = [], bytes(stride)
    for start in range(0, len(raw), stride + 1):
        kind, row = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride if kind else 0):
            a, b, c = row[i - 4] if i > 3 else 0, above[i], above[i - 4] if i > 3 else 0
            nearest = min((abs(b - c), 0, a), (abs(a - c), 1, b), (abs(a + b - 2 * c), 2, c))[2]
            row[i] = (row[i] + (0, a, b, (a + b) // 2, nearest)[kind]) & 255
        rows.append(above := bytes(row))
    return rows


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


def seam_problems() -> list[str]:
    """The map is two pictures that meet at x = 340. Upscaled, the filter used to leave a dark line there (#6)."""
    folder = Path(tempfile.mkdtemp(prefix="boot_test-", dir=BUILD))
    (folder / "pc_settings.ini").write_text("resolution = 4\naspect = 30:17\n")
    result = subprocess.run([BUILD / "circuit", "--disc", disc(), "--data", folder, "--no-launcher", "--headless", "--mute", "--turbo",
                             "--vblanks", str(MENU), "--keys", ",".join(f"{at}:{key}" for at, key in KEYS), "--shots", folder, "--shot-every", str(MENU)],
                            capture_output=True, text=True, timeout=120)
    (folder / "log.txt").write_text(result.stderr)
    menu = folder / f"{MENU:06}.png"
    if result.returncode or not menu.is_file():
        return [f"4x: no picture of the central menu, see {folder}"]
    # Plain land on both sides here, so nothing but the line can be darker.
    row = pixels(menu)[150 * 4]
    land = [row[x * 4] for x in range(337 * 4, 343 * 4)]
    return [f"4x: there's a line down the map ({folder})"] if land[0] < 200 or max(land) - min(land) > 16 else []


def movie_problems() -> list[str]:
    """The opening movie, not skipped. The game used to hang for many seconds after its last picture, about 5530 vblanks in."""
    folder = Path(tempfile.mkdtemp(prefix="boot_test-", dir=BUILD))
    result = subprocess.run([BUILD / "circuit", "--disc", disc(), "--data", folder, "--no-launcher", "--headless", "--mute", "--turbo",
                             "--vblanks", "5700", "--shots", folder, "--shot-every", "100"], capture_output=True, text=True, timeout=120)
    (folder / "log.txt").write_text(result.stderr)
    times = [f.stat().st_mtime for f in sorted(folder.glob("*.png"))]
    if result.returncode or len(times) != 57:
        return [f"the opening movie didn't play to its end ({folder})"]
    # 100 vblanks are 1.7 seconds on a PSP and take a fraction of that here.
    slowest = max(b - a for a, b in zip(times, times[1:]))
    return [f"the opening movie hung for {slowest:.0f} seconds ({folder})"] if slowest > 3 else []


def play(aspect: str) -> tuple[list[str], list[list[bytes]], Path]:
    folder = Path(tempfile.mkdtemp(prefix="boot_test-", dir=BUILD))
    (folder / "pc_settings.ini").write_text(f"resolution = 1\naspect = {aspect}\n")
    script = ",".join(f"{at}:{key}" for at, key in KEYS)
    result = subprocess.run([BUILD / "circuit", "--disc", disc(), "--data", folder, "--no-launcher", "--headless", "--mute", "--turbo",
                             "--vblanks", str(MATCH[-1]), "--keys", script, "--shots", folder, "--shot-every", "200"],
                            capture_output=True, text=True, timeout=120)
    (folder / "log.txt").write_text(result.stderr)
    problems = [] if result.returncode == 0 else [f"exit code {result.returncode}: {result.stderr.strip().splitlines()[-1]}"]
    problems += [line for line in result.stderr.splitlines() if "isn't supported yet" in line]
    frames = [folder / f"{at:06}.png" for at in MATCH]
    if missing := [f.name for f in frames if not f.is_file()]:
        return [*problems, f"no picture for {', '.join(missing)}"], [], folder
    images = [pixels(f) for f in frames]
    whole = [b"".join(rows) for rows in images]
    if len(set(whole)) != len(whole):
        problems.append("the match isn't moving")
    # A menu or a blank screen has few different bytes next to a drawn landscape.
    if any(len(zlib.compress(i, 1)) < 100_000 for i in whole):
        problems.append("the match isn't being drawn")
    return problems, images, folder


def main() -> None:
    BUILD.mkdir(exist_ok=True)
    with ThreadPoolExecutor() as pool:
        seam, movie = pool.submit(seam_problems), pool.submit(movie_problems)
        (problems, psp, folder), (wide_problems, wide, wide_folder) = pool.map(play, ("30:17", "21:9"))
    problems += [f"21:9: {p}" for p in wide_problems] + seam.result() + movie.result()
    problems += launcher_problems(folder / "launcher")
    for at, small, big in zip(MATCH, psp, wide):
        margin = (len(big[0]) - len(small[0])) // 2
        if len(big) != 272 or margin != 77 * 4:
            problems.append(f"21:9: the picture is {len(big[0]) // 4}x{len(big)}")
            break
        # Blending rounds a little differently, so only count what's clearly another color.
        if sum(abs(p - q) > 8 for s, b in zip(small, big) for p, q in zip(s, b[margin:])) > 5000:
            problems.append(f"21:9: the match went differently by {at}")
        # The arena's ground is textured everywhere, where the game skips it there's one flat color.
        if any(len({row[x:x + 3] for row in big[136:] for x in side}) < 100 for side in (range(0, margin, 4), range(len(big[0]) - margin, len(big[0]), 4))):
            problems.append(f"21:9: nothing beside the PSP's screen at {at}")
    print("\n".join(problems) or "passed", f"({folder}, {wide_folder})")
    sys.exit(bool(problems))


if __name__ == "__main__":
    main()
