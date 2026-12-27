# Contributing & GitHub Workflow (`UNBURGER-Xenoblade-Recomp-Launcher-XTended`)

This repository is a feature-specific fork of [`rsc-pl/UNBURGER-Xenoblade-Recomp-Launcher`](https://github.com/rsc-pl/UNBURGER-Xenoblade-Recomp-Launcher) focused on **Xenoblade Chronicles X: Definitive Edition – Nintendo Switch 2 Edition (`2.0.0`)** (notably Wii U GamePad second-screen support), maintained by **Momotye** with AI assistance.

## Core Rules

1. **No Game Assets:** Never commit or distribute original game files, extracted assets, `.bdat`, `.wilay`, `.seg`, `.wux`, `.nup`, `.ard`, `.cpk`, `.rpx`, encryption keys, or copyrighted textures/audio. All game data must be read locally at runtime from the user's own legally obtained copy.
2. **Branch-First Workflow:**
   - Do not develop directly on `master`. Create a focused branch (e.g., `feat/...`, `fix/...`, `docs/...`) from `master`.
   - Verify builds before merging or opening a PR to `master`:
     - Runtime (`xcx_rt.dll`): `..\tools\build_xcx_rt.cmd` (from `e:\xcx modding`)
     - Launcher: `cargo check --workspace` / `cargo test --workspace` (in `launcher/`)
   - Keep `master` clean and buildable.
3. **Remotes & Upstream Sync:**
   - `origin` → `https://github.com/Momotye/UNBURGER-Xenoblade-Recomp-Launcher-XTended.git`
   - `upstream` → `https://github.com/rsc-pl/UNBURGER-Xenoblade-Recomp-Launcher.git`
   - Keep fork-specific changes scoped cleanly so `upstream/master` updates can be merged or rebased without unnecessary conflicts.
4. **Keep Build Artifacts Out of Git:** Never commit `build-win-runtime/`, `launcher/target/`, `*.log`, or local `nxrt.ini` / save files.
