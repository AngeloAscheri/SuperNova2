# Building SuperNova2 on Windows (x86-64)

Super Mario Galaxy 2 (the Nintendo Switch version, v1.2.0, v1.3.1 or v1.4.0), recompiled to run as a PC program. You need your own copy of the
game: nothing of it is in this repository. Which game a checkout builds is in `runtime/project.h`.

## One-time setup
Run in PowerShell from the repo root:

    powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1

This installs MSYS2 (UCRT64: clang, lld, make, SDL3, FFmpeg, Vulkan loader + headers, shaderc, validation layers) and
Python 3.12 for the tools (`tools\venv`: unicorn, capstone, lz4).

## Game files
The game's extracted `exefs` and `romfs` (its update applied):

    extracted\smg2\exefs, extracted\smg2\romfs

## Build
From an MSYS2 UCRT64 shell, or Git Bash with MSYS2 first on PATH:

    export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
    make gen        # once, and after changes to tools/: the game's code to C, from extracted/smg2/exefs (half a minute)
    make -j         # -> build/nova2recomp.exe and build/smg2/novagame.dll

## Run
From a shell with `C:\msys64\ucrt64\bin` on PATH, in the repo root:

    build/nova2recomp.exe --play

The first start builds the game's 4500 to 6000 graphics pipelines (about half a minute); later ones take them from
`cache/`. Saves are in `user/save/smg2`, logs in `user/logs`.

## How it's put together
- `tools/gen.py` turns the AArch64 code of `main` (the game) and `sdk` (Nintendo's SDK) into C. The other modules
  aren't used: the movie library is FFmpeg (`runtime/hle/movie.c`), the Vulkan driver the PC's.
- `main` is Galaxy's own code built for the Switch, with Hagi, Nintendo's library for running Wii software, for the
  Wii's graphics and sound. Hagi draws with Vulkan, so there's no console GPU to translate: `runtime/vk/guest.c` and
  `guest_cmd.c` give the game the PC's Vulkan, made valid where the console's driver was lenient.
- `tools/patches.py` changes single instructions of the game as it's turned into C: the picture's width, steering with the
  stick, skipping cutscenes, cheats. Their counterparts are in `runtime/hle`.
- More than 60 pictures a second: `runtime/vk/tape.c` records what each frame of the game's draws, `runtime/vk/between.c`
  draws it again with everything part of the way from the frame before.
- `main` has 3 GB of zeroed memory (the Wii's, and Hagi's buffers): it sits above everything else (`runtime/rt.h`).

## Tests
- `tools/run_game.ps1 <log> <seconds> LARECOMP_HIDDEN=1 LARECOMP_NO_AUDIO=1 ...`: a hidden, muted run.
- `LARECOMP_VK_VALIDATION=1` with `VK_ADD_LAYER_PATH=C:\msys64\ucrt64\bin`: the Khronos validation layer.
  `LARECOMP_GPU=1`: the second GPU. `LARECOMP_VK_TRACE=1` or `2`: what the game asks of Vulkan.
- `LARECOMP_WARP=<stage>:<star>`: another galaxy in place of the first one a file goes to, e.g. `TropicalResortGalaxy:3`.
- `LARECOMP_INPUT`, `LARECOMP_HOST_INPUT`: scripted input (`runtime/hle/input.c`); `LARECOMP_SHOT_AT=<frame>,...`: pictures.
