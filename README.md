# Quake Live FPS Tuner (`ql-fps-tuner`)

Real-time OpenGL swap-buffer frame-time telemetry and round-by-round adaptive graphics optimizer for Quake Live under Linux / Proton (Wayland EGL & XWayland GLX).

## How It Works

1. **Zero-Overhead OpenGL Swap-Buffer Profiler (`libql_frametime.so`)**: Hooks `glXSwapBuffers`, `eglSwapBuffers`, and `eglSwapBuffersWithDamageKHR/EXT` via `LD_PRELOAD` and writes `CLOCK_MONOTONIC_RAW` frame deltas into a shared memory-mapped ring buffer (`$XDG_CACHE_HOME/ql-fps-tuner/telemetry.bin`) with ~15 ns overhead and zero game-memory inspection.
2. **Live Round & Combat Telemetry (`ql-fps-tuner daemon`)**: Tails Quake Live's `baseq3/qconsole.log` (`seta logfile "2"`) to detect map loads, active combat, and exact round boundaries (`RED/BLUE WINS the round!`, `Round Draw!`), correlating per-round `Avg FPS`, `1% Low`, `0.1% Low`, `% frames >= 248 FPS`, and optional NVIDIA GPU SM/power load.
3. **Round-by-Round Fidelity Optimization (`explore` -> `lock`)**: Cycles across a 7-tier visual fidelity ladder (keeping post-process vivid shader modes / `F9` cycling active on `T1`–`T6`, full skybox preserved on `T1`–`T2`, clean viewmodel firing with `cg_muzzleFlash 0` across all tiers, and 4K/2K `r_vertexlight 1` + `r_picmip 0` sweet-spot tiers). Uses 2-frame pair and 4-frame (~16 ms) rolling smoothing to filter 240 Hz vs. 250 FPS XWayland swap beat jitter while catching genuine combat drops (`avg >= 243 FPS`, `1% low >= 210 FPS`, `>= 90%` locked). Writes `ql_tuner_apply.cfg` and triggers `KP_MINUS` via `ydotoold` at round end (only issuing `vid_restart` when latched cvars change).
4. **Live Mid-Round Guard**: When locked onto a tier, monitors rolling 3-second combat windows and trims non-latched particle/FX cvars (`r_railSegmentLength`, `cg_lightningImpact`, `cg_shadows`, `r_fastSky`) on the fly with zero `vid_restart` if combat dips below 240 FPS.

## Install

```bash
make && make install
systemctl --user daemon-reload
systemctl --user enable --now ql-fps-tuner.service
```

1. Add to your Quake Live `vivid.cfg` / `autoexec.cfg`:
   ```cfg
   seta logfile "2"
   bind KP_MINUS "exec ql_tuner_apply.cfg"
   ```
2. Set Steam Launch Options for Quake Live (`282440`):
   ```text
   gamemoderun %h/.local/bin/ql-fps-launch %command%
   ```
   *(Replace `%h` with `$HOME` or full path if Steam doesn't expand `%h`.)*

## CLI Commands

- `ql-fps-tuner status` — Live FPS, 1% low, 0.1% low, `% @250`, active profile, and current round stats
- `ql-fps-tuner report` — Ranked comparison table across every tested profile tier
- `ql-fps-tuner mode explore` — Resume round-by-round profile discovery
- `ql-fps-tuner mode monitor` — Telemetry logging only (no automatic config changes)
- `ql-fps-tuner mode lock <profile_id>` — Lock onto a specific tier (e.g. `T2_4k_vivid_clean_fx`)
- `ql-fps-tuner mode reset` — Reset experiment history & restart from `T1`
- `ql-fps-tuner profiles` — List all 7 fidelity tiers and their cvars

## License

GPL-3.0-or-later — [labs.yuup.com](https://yuup.com/labs)
