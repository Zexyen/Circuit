<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo-dark.svg">
    <img src="assets/logo-light.svg" width="480" alt="Circuit">
  </picture>
</h1>

A native PC port of *Armored Core: Formula Front International* (PSP, ULJS-19001), built by static recompilation.
The game's MIPS code is translated to C++ with [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp) and
compiled into a normal executable. It runs directly on your machine, not in an emulator.

> **You need your own disc image of the game.** This repository holds no game code, assets or disc images. The AppImage on
> the releases page does contain the game's translated code, but none of its assets, and it won't start without your disc.

## Status

An early build. A new game, the garage, saving and loading, the lecture movies and a full league match against the
first opponent all work, with music, sound effects and movies.

- Only the first stage has been tested, as the others unlock later in the game.
- Ad hoc multiplayer, USB and importing teams from the original *Formula Front* don't work.
- Reverb is an approximation.
- It's been tested on Linux with an AMD GPU. The Windows build has only been tested under Wine, not on Windows itself.

It can draw at up to 8x the PSP's resolution (4K) and in any aspect ratio, see [below](#aspect-ratio). What's known about the game is in
[games/acff/docs/FINDINGS.md](games/acff/docs/FINDINGS.md).

## Download

1. Get the AppImage from the [latest release](https://github.com/Zexyen/Circuit/releases/latest). It needs Linux x86-64
   with glibc 2.38 or newer (about as new as Ubuntu 24.04) and a GPU with Vulkan.
2. Put it in the same folder as your disc image.
3. Make it executable and start it:

   ```sh
   chmod +x Circuit-*-x86_64.AppImage
   ./Circuit-*-x86_64.AppImage
   ```

[Play](#play) has the controls and settings.

## Build

You need Linux x86-64, Python 3, clang, CMake, Ninja, `glslc`, SDL 3.4 or newer, FFmpeg's libraries and a GPU with
Vulkan. On Arch:

```sh
sudo pacman -S clang cmake ninja shaderc sdl3 ffmpeg
```

1. Get the source and the engine:

   ```sh
   git clone --recursive https://github.com/Zexyen/Circuit
   cd Circuit
   ```

2. Put your disc image in this folder as `Armored Core - Formula Front International (Japan) (En,Ja).iso`. A link works
   too. The name is set in `games/acff/game.json`.

3. Build everything, from the disc to `build/circuit`:

   ```sh
   python3 scripts/build_circuit.py pipeline
   ```

   This takes a minute or two. After a change in `games/acff/port/`, `build` on its own is enough.

`python3 scripts/boot_test.py` then plays a new game up to the middle of a match and checks that it's drawn. It also checks
that the launcher finds your disc and starts the game.

`scripts/build_appimage.sh` packs the result into `build/appimage/`. It needs Docker and
[appimagetool](https://github.com/AppImage/appimagetool), and compiles the game again in an Ubuntu 24.04 container. An
AppImage made from `build/circuit` would only run on systems as new as yours.

`scripts/build_windows.sh` makes the Windows version from Linux, as a zip in `build/windows/`. It needs MinGW-w64's GCC and
NASM (`sudo pacman -S mingw-w64-gcc nasm` on Arch).

## Play

```sh
build/circuit
```

This opens the Affogato launcher, and so does the AppImage. It looks for your disc image in the folder you start it from,
next to `circuit` and in `~/.local/share/circuit`, checks that it's the right version and remembers where it is. If yours
is somewhere else, choose it under **ASSEMBLY**. **SORTIE** then starts the game in the same window.

Settings are under **SYSTEM**, and F9 (or both sticks pressed in) opens them while playing. F11 switches fullscreen.

The game is Japanese, so **Circle confirms and Cross goes back**. It starts in Japanese as well: pick NEW GAME, then
ENGLISH in the options that open.

| PSP | Keyboard | Gamepad |
|---|---|---|
| Circle (confirm) | L | right face button |
| Cross (back) | K | bottom face button |
| Square, Triangle | J, I | left and top face buttons |
| D-pad | arrow keys | D-pad |
| Analog stick | W A S D | left stick |
| L, R | Q, E | shoulder buttons |
| Start, Select | Enter, Backspace | Start, Back |

The mouse works too:

| Mouse | In the game |
|---|---|
| Left, right button | Circle (confirm), Cross (back) |
| Wheel | D-pad up and down |
| Hold the middle button and move | Analog stick |
| Side buttons | L, R |

The keys and mouse buttons can be changed under **SYSTEM**. There's no pointer in the game's own menus, so you move with
the wheel or keys and click to confirm. The launcher and settings can be pointed at, and a right click goes back.

Saves and `pc_settings.ini` are kept in `~/.local/share/circuit`, which **DATA FOLDER** opens. On Windows that's
`%APPDATA%\circuit`.

### Aspect ratio

The picture takes the shape of the window. A wider or taller one shows more of the arena, nothing is stretched. Menus and
the match display stay in the middle at their usual size, with their backgrounds drawn out to the edges, and movies keep
the PSP's shape.

**SYSTEM** can also hold it at a fixed ratio. For one that isn't listed, set it in `pc_settings.ini`, for example
`aspect = 2.39:1`. Anything from 0.3:1 to 7:1 works. `30:17` is the PSP's own.

`build/circuit --help` lists the options. `--no-launcher --disc <image>` goes straight into the game.

## Layout

```text
engine/              PSPRecomp (submodule): the recompiler and its runtime
games/acff/
  game.json          the disc, the executable and its checksum
  port/              the PSP side of the port: kernel, graphics, sound, movies, saves, launcher
  docs/              what's known about the game
launcher/            settings.json, every setting the launcher and F9 show
scripts/             build_circuit.py, boot_test.py, build_appimage.sh and build_windows.sh
```

The game's translated code (`games/acff/src/`), its executable and all build output come from your disc and are never
committed.

## Credits

- [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp) (MIT) does the recompilation. `engine/` is
  [a fork](https://github.com/Zexyen/PSPRecomp) with the few fixes this game needed. The sound mixer's envelopes
  and ADPCM decoder come from its Vice City Stories profile.
- [stb_truetype](https://github.com/nothings/stb) (public domain), and the Orbitron and Rajdhani fonts (SIL Open Font
  License, see `games/acff/port/fonts/`).

## Legal

This is an unofficial fan project, not affiliated with or endorsed by FromSoftware or Sony Interactive Entertainment.
*Armored Core* is a trademark of FromSoftware, Inc. and all other trademarks belong to their owners.

The code and documentation in this repository are licensed under the MIT License, see [LICENSE](LICENSE). That doesn't
cover the game, its code or its assets.
