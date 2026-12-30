# Quake Live FPS Tuner (`ql-fps-tuner`)

Real-time OpenGL swap-buffer frame-time telemetry and round-by-round adaptive graphics optimizer for Quake Live under Linux / Proton (Wayland EGL & XWayland GLX).

## How It Works (`v1.2.0`)

1. **Zero-Overhead OpenGL Swap-Buffer Profiler (`libql_frametime.so` + `ql-frametime-tool`)**: Hooks `glXSwapBuffers`, `eglSwapBuffers`, and `eglSwapBuffersWithDamageKHR/EXT` via `LD_PRELOAD` and writes `CLOCK_MONOTONIC_RAW` frame deltas into a shared memory-mapped ring buffer (`$XDG_CACHE_HOME/ql-fps-tuner/telemetry.bin`) with ~15 ns overhead, release-fenced ABI header initialization, and zero game-memory inspection. Includes the standalone C utility `ql-frametime-tool --self-test` & `--inspect` (`v1.2.0`).
2. **1% / 0.1% Low Frame-Time Percentiles & Jitter Histogram Telemetry (`v1.2.0`)**: Tails Quake Live's `baseq3/qconsole.log` (`seta logfile "2"`) to correlate exact round boundaries with `Avg FPS`, sustained & raw `1% Low` / `0.1% Low`, frame-time percentiles (`p50`, `p95`, `p99`, `p99.9`, `max`, `stddev`), frame-to-frame jitter metrics (`mean`, `p95`, `p99`, `max`), competitive bucketed frame-time & jitter histograms, `% @250`, and optional NVIDIA GPU SM/power load.
3. **Round-by-Round Fidelity Optimization (`explore` -> `lock`)**: Cycles across a 7-tier visual fidelity ladder (keeping post-process vivid shader modes / `F9` cycling active on `T1`–`T6`, full skybox preserved on `T1`–`T2`, clean viewmodel firing with `cg_muzzleFlash 0` across all tiers, and 4K/2K `r_vertexlight 1` + `r_picmip 0` sweet-spot tiers). Uses 2-frame pair and 4-frame (~16 ms) rolling smoothing to filter 240 Hz vs. 250 FPS XWayland swap beat jitter while catching genuine combat drops (`avg >= 243 FPS`, `1% low >= 210 FPS`, `>= 90%` locked).
4. **Safe Atomic Config Write-Back (`v1.2.0`)**: Validates every Quake cvar name/value against command-injection characters, writes `ql_tuner_apply.cfg` and marker-bounded managed blocks in `autoexec.cfg` (`ql-fps-tuner apply-cfg`) via PID-scoped temp files + `fsync` + `os.replace` + directory `fsync` with automatic `.bak` backups and permission preservation.
5. **Live Mid-Round Guard**: When locked onto a tier, monitors rolling 3-second combat windows and trims non-latched particle/FX cvars (`r_railSegmentLength`, `cg_lightningImpact`, `cg_shadows`, `r_fastSky`) on the fly with zero `vid_restart` if combat dips below 240 FPS.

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

- `ql-fps-tuner status [--json]` — Live FPS, 1% / 0.1% low, p99 frame time, jitter p99, `% @250`, active profile, and current round stats
- `ql-fps-tuner report [--json]` — Ranked comparison table across every tested profile tier
- `ql-fps-tuner inspect [telemetry.bin] [--json]` — Inspect a shared-memory ring buffer with full percentiles & jitter histograms
- `ql-fps-tuner apply-cfg <profile_id> [--cfg-file <path>] [--dry-run] [--json]` — Atomically write a profile's managed cvar block with `.bak` backup
- `ql-fps-tuner self-test [--json]` — Run Python + C ring-buffer, ABI, and percentile self-tests
- `ql-fps-tuner mode explore|monitor|lock|reset [profile_id]` — Switch tuner mode
- `ql-fps-tuner profiles [--json]` — List all 7 fidelity tiers and their cvars
- `ql-frametime-tool --self-test [--so <libql_frametime.so>] [--json]` — Standalone C binary ABI & ring-buffer self-test

## Testing

```bash
make test
```

## License

GPL-3.0-or-later — [labs.yuup.com](https://labs.yuup.com)
