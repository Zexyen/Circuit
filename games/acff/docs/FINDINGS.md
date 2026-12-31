# Findings

## The disc

- `PSP_GAME/SYSDIR/BOOT.BIN` is the whole program, unencrypted. `EBOOT.BIN` is the same thing encrypted, so nothing has
  to be decrypted. It's a relocatable PRX with section headers but no symbols, loaded at `0x08804000`.
- Its executable segment also holds `.rodata` and `.data`. Only the sections marked as code are translated.
- 499,000 instructions are translated into 156 C++ files. The only ones that aren't lowered are `break 7`, the
  compiler's divide by zero traps.
- The game opens `umd1:` and reads the disc by sector instead of by file. Positions and sizes are in sectors there.
- `prx151/` and `prx152/` are the PSP's own libraries. The port loads none of them.
- Data is in `acff_psp.bnd` and `acff_common.bnd`, each with a `.fat` index. Music is ATRAC3+, movies are PSMF.

## The kernel side

- 196 functions are imported. All of them have an answer in the port, the ad hoc and USB ones only a refusal or an empty
  success.
- The movie decoder thread polls in a loop that only makes system calls, so system calls have to cost time or the main
  thread never gets to run.
- When a movie ends, the same thread waits at `0x08A0DAC8` for its last pictures to be shown, in a loop without any system
  calls. The port notices that the registers repeat and moves its clock to the next event.
- The save screens are the PSP's own dialog in its list modes (4 load, 5 save, 6 delete), with eight slots called `S000`
  to `S007`. The port draws its own.
- The scratchpad at `0x00010000` is used in matches.

## Graphics

- Two framebuffers of 512x272 at `0x000000` and `0x088000` in video memory, in 32-bit color, and the depth buffer at
  `0x110000`.
- An AC's shadow is drawn into 64x64 16-bit targets at `0x198000`, `0x19A000` and `0x19C000`, saved to RAM with a block
  copy and put back before it's used. The port keeps the copies on the GPU.
- The lens flare copies 16x16 pixels of the depth buffer through the mirror at `0x04600000` to see if the sun is
  covered. The port answers with values from a few frames earlier so it never waits for the GPU.
- Menus, the match display and full screen effects are drawn through an orthographic projection of 480x272, the world
  through a perspective one. That's how the port knows what to stretch over the edges in other aspect ratios.
- The glow is made from the framebuffer in 240x136 pixels at `0x154000`, then added on top.
- What the camera can't see isn't drawn. `0x088634B8` turns the camera (field of view in degrees at `0xC0`, near and far at
  `0xC4` and `0xC8`, aspect ratio at `0xCC`) into the four sides of its view. The port replaces it so the view includes the
  margins.
- Matches run at the PSP's 59.94 Hz, in step with the match clock.

## Not worked out yet

- Whether any stage uses curved surfaces, logic operations or partial framebuffer copies. The port prints a `[ge]` line
  the first time one shows up.
- The real presets of the reverb.
