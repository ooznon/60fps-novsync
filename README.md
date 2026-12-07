# 60fps-novsync

Fullscreen **60fps with no vsync latency** for SOUND VOLTEX NABLA
(`soundvoltex.dll`, KFC builds), injected into spice2x with `-k`.

One DLL does two things:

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

## Build

Requires [Zig](https://ziglang.org) (tested with 0.17.1):

```
zig cc -target x86_64-windows-gnu -shared -Os -o sv_novsync.dll sv_novsync.c
```

## Test

```
python test.py
```

Needs `pefile` (`pip install pefile`) and Zig. It rebuilds the mod, scans the
real NABLA `soundvoltex.dll` files for the signature (skipped if not present
on this machine), then loads the mod against a stand-in game DLL that creates
a real D3D9Ex device and presents through swapchain 0 - asserting the byte
patch lands and the cap holds ~60fps (`paced 300 frames in ~5000ms`).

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
| `60fps cap active` | Present hook engaged |
| `paced 300 frames in ~5000ms, presented N, skipped M` | locked 60.0 fps (one line every 300 frames) |
| `patch site not found` / `log string missing` | game update moved the code - re-derive the signature |

## Game updates

The patch site is found by code pattern, not fixed address, so the same DLL
usually keeps working across game versions (verified on KFC-2026071400,
KFC-2026080500, KFC-2026102700). If the log says the site was not found, the
signature in `find_site()` needs updating for the new build - nothing is
patched in that case, the game just runs unmodified.

## Notes

- Works with or without spice2x's `Valkyrie 60fps mod` patch: the DLL
  overwrites the same byte and accepts either starting state (`74` or `75`).
  The patcher's version of this patch removes vsync *without* replacing the
  pacing, which is why it alone gives the 800fps runaway.
- The cap is a fixed 60 (`FPS_CAP` in `sv_novsync.c`). NABLA's logic is
  per-frame, so a higher cap would run the game logic fast - 60 is the
  correct rate for this game.
