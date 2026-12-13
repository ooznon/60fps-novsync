# 60fps-novsync

Fullscreen **60fps with no vsync latency** for SOUND VOLTEX NABLA
(`soundvoltex.dll`, KFC builds), injected into spice2x with `-k`.

One DLL does three things:

1. **Removes the vsync frame of latency.** NABLA builds its present
   parameters with `D3DPRESENT_INTERVAL_ONE`, so fullscreen 60fps on a 60Hz
   panel waits for vblank and costs a frame of input latency. The DLL
   signature-scans the game's file on disk for the branch that chooses
   `IMMEDIATE` and rewrites it (`je` -> `jmp`), so frames appear the instant
   they finish rendering.
2. **Caps the frame rate at 60.** NABLA's game logic is per-frame and has no
   limiter of its own - the vblank wait *was* its pacing. Removing vsync
   alone makes the game run at hundreds of fps ("like flash"). The DLL hooks
   `IDirect3DSwapChain9::Present` (chained under spice2x's own hooks, so
   spice keeps working) and sleeps to the next 1/60s deadline *after* the
   frame is on screen - exactly where the vblank wait used to block, so the
   cap costs no latency.
3. **Replaces the patcher's "Valkyrie Mode 60Hz" patch.** That
   patcher.573.moe memory patch flips three branches (boot code, main-display
   framerate check, InitD3D frame time) so the game runs at 60Hz. One of them
   is the same vsync branch step 1 rewrites; the other two are found by
   signature (`kbt.dll` boot reference, `60000/120000` frame-time pair) and
   flipped `74` -> `75` by this DLL, so the patch option can stay off. The
   log ends the setup with `Valkyrie Mode 60Hz active`.

## Usage (ready-to-use build)

A prebuilt `sv_novsync.dll` is committed in this repo — download it, no build
needed.

1. Copy `sv_novsync.dll` next to `spice64.exe` (your SOUND VOLTEX NABLA
   folder).
2. Launch the game with the DLL injected — add `-k sv_novsync.dll` to your
   spice64 command line (spice2x "Inject DLL Hooks" setting).
3. Play. Then check `sv_novsync.log` (written next to the DLL) — a good run
   ends with:

   ```
   patched rva 0x005b20bb
   valkyrie boot site rva 0x003f7ed8: 74->75
   valkyrie frametime site rva 0x005b29e0: 74->75
   Valkyrie Mode 60Hz active
   60fps cap active
   paced 300 frames in ~5000ms, presented ..., skipped ...
   ```

Result: fullscreen 60fps, no vsync latency, normal game speed — with the
patcher's Valkyrie and FPS patches left alone. The log appends across runs.

### Turn off the patcher's "Valkyrie Mode 60Hz" option

You no longer need it: this DLL performs the same three branch flips itself,
so disabling the option in the patcher gives the same result as turning it
on. If you leave the option enabled anyway, nothing breaks — the DLL notices
the branches are already flipped (`already 75` in the log) — but spice2x will
keep printing its "Valkyrie 60fps mod is bad patch" warning for the shared
vsync byte, which the DLL overwrites with its own version.

### spice2x shows a patch error ("Valkyrie 60fps mod is bad patch")?

Expected and harmless — ignore it, and **you do not need to turn that patch
on** for this mod. What happens: spice2x's patch manager writes its own byte
for the vsync branch, then this DLL overwrites the same byte with its own
version, so the patch manager's later check sees a byte it didn't write and
complains. The DLL does the whole job by itself — it finds and patches the
branch whether the patcher's patch is on or off — so just leave things as
they are and check `sv_novsync.log` instead; if it says `patched rva ...`,
you're good.

## Build (to rebuild from source)

Requires [Zig](https://ziglang.org) (tested with 0.17.1):

```
zig cc -target x86_64-windows-gnu -shared -Os -o sv_novsync.dll sv_novsync.c
```

## Test

```
python test.py
```

Needs `pefile` (`pip install pefile`) and Zig. It rebuilds the mod, scans the
real NABLA `soundvoltex.dll` files for the three signatures (skipped if not
present on this machine), then loads the mod against a stand-in game DLL that
creates a real D3D9Ex device and presents through swapchain 0 - asserting the
byte patch lands and the cap holds ~60fps (`paced 300 frames in ~5000ms`).

## Use

```
spice64.exe -k sv_novsync.dll ...
```

Copy `sv_novsync.dll` next to the game (or anywhere spice can load it) and
inject with spice2x's "Inject DLL Hooks" (`-k`).

Check `sv_novsync.log` (written next to the DLL):

| line | meaning |
|------|---------|
| `patched rva 0x...` | vsync branch found and rewritten |
| `valkyrie boot site rva 0x...: 74->75` | patcher's Valkyrie boot flip, done by the DLL |
| `valkyrie frametime site rva 0x...: 74->75` | patcher's Valkyrie frame-time flip, done by the DLL |
| `... : already 75` | that branch was already flipped (patch option still on) - harmless |
| `Valkyrie Mode 60Hz active` | both Valkyrie flips are in place |
| `60fps cap active` | Present hook engaged |
| `paced 300 frames in ~5000ms, presented N, skipped M` | locked 60.0 fps (one line every 300 frames) |
| `patch site not found` / `log string missing` | game update moved the code - re-derive the signature |

## Game updates

The patch sites are found by code pattern, not fixed address, so the same DLL
usually keeps working across game versions (verified on KFC-2026071400,
KFC-2026080500, KFC-2026102700). If the log says a site was not found, the
signature in `find_site()` / `find_valk_boot()` / `find_valk_frame()` needs
updating for the new build - nothing is patched in that case, the game just
runs unmodified.

## Notes

- Works with or without spice2x's `Valkyrie 60fps mod` patch: the DLL
  overwrites the same byte and accepts either starting state (`74` or `75`).
- The cap is a fixed 60 (`FPS_CAP` in `sv_novsync.c`). NABLA's logic is
  per-frame, so a higher cap would run the game logic fast - 60 is the
  correct rate for this game.
- The patcher's "Game FPS Target" patch (60/120) is separate and untouched;
  the DLL only removes vsync, adds the 60 cap, and does the Valkyrie flips.
- Valkyrie flip signatures are anchored on stable landmarks (the `kbt.dll`
  boot reference, the `60000/120000` frame-time constants), so like the vsync
  site they should survive game updates. Each flip is validated in the loaded
  image: only a real `74` is rewritten, `75` counts as already done, and
  anything else is logged and left alone.
