#!/usr/bin/env python3
"""
Isolated automated test suite for ql-fps-tuner (v1.2.0).
Covers:
  - C binary `ql-frametime-tool --self-test` & shared library symbol verification
  - Shared-memory mmap binary ABI parity & ring-buffer wrap-around (Python <-> C)
  - 1% / 0.1% low frame-time percentiles, 240Hz/250fps beat jitter filtering & jitter histograms
  - qconsole.log tailer (map loads, combat, round ends, color codes, log truncation)
  - Fidelity profile state machine & latched-cvar vid_restart detection
  - Safe atomic config write-back (`write_apply_cfg` injection defense + `write_managed_cfg_atomic` backups & marker replacement)
  - Isolated CLI commands (`status --json`, `report --json`, `profiles --json`, `apply-cfg`, `inspect`, `self-test`)

Runs strictly in /tmp with zero mutations to live services or ~/.local/bin.
"""

import importlib.machinery
import importlib.util
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TUNER_PATH = REPO_ROOT / "ql-fps-tuner"
C_TOOL_PATH = REPO_ROOT / "build" / "ql-frametime-tool"
LIB64_PATH = REPO_ROOT / "build" / "lib64" / "libql_frametime.so"


def _load_tuner(xdg_cache: Path, xdg_data: Path):
    prev_cache = os.environ.get("XDG_CACHE_HOME")
    prev_data = os.environ.get("XDG_DATA_HOME")
    os.environ["XDG_CACHE_HOME"] = str(xdg_cache)
    os.environ["XDG_DATA_HOME"] = str(xdg_data)
    try:
        mod_name = "ql_fps_tuner_mod"
        loader = importlib.machinery.SourceFileLoader(mod_name, str(TUNER_PATH))
        spec = importlib.util.spec_from_loader(mod_name, loader)
        mod = importlib.util.module_from_spec(spec)
        sys.modules[mod_name] = mod
        loader.exec_module(mod)
        return mod
    finally:
        if prev_cache is None:
            os.environ.pop("XDG_CACHE_HOME", None)
        else:
            os.environ["XDG_CACHE_HOME"] = prev_cache
        if prev_data is None:
            os.environ.pop("XDG_DATA_HOME", None)
        else:
            os.environ["XDG_DATA_HOME"] = prev_data


def _write_synthetic_shm(path: Path, dt_samples: list[int], pid: int = 4242, backend_mask: int = 1) -> None:
    """Create a binary QLFT shared-memory telemetry file matching C `qlft_shm_t`."""
    header_size = 64
    ring_size = 4096
    sample_size = 16
    buf = bytearray(header_size + ring_size * sample_size)
    ts = 1_000_000_000
    for idx, dt in enumerate(dt_samples):
        ts += dt * 1000
        off = header_size + (idx % ring_size) * sample_size
        struct.pack_into("<QII", buf, off, ts, dt, backend_mask)
    struct.pack_into(
        "<IIIIQQQI",
        buf,
        0,
        0x514C4654,  # QLFT
        1,
        pid,
        backend_mask,
        len(dt_samples),
        1_000_000_000,
        ts,
        ring_size,
    )
    path.write_bytes(bytes(buf))


class TestCBinarySelfTestAndShmParity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not C_TOOL_PATH.is_file() or not LIB64_PATH.is_file():
            subprocess.run(["make", "-C", str(REPO_ROOT), "all"], check=True, capture_output=True, text=True)

    def test_c_binary_self_test_json(self):
        res = subprocess.run(
            [str(C_TOOL_PATH), "--self-test", "--json", "--so", str(LIB64_PATH)],
            capture_output=True, text=True, check=True,
        )
        data = json.loads(res.stdout)
        self.assertTrue(data["passed"])
        self.assertTrue(data["checks"]["abi_layout"])
        self.assertTrue(data["checks"]["ring_wraparound"])
        self.assertTrue(data["checks"]["percentile_and_jitter_math"])
        self.assertTrue(data["checks"]["shared_lib_ok"])

        # Quotes and backslashes in --so path must still yield valid escaped JSON on failure
        bad_so = r'/tmp/no"such\lib.so'
        bad_res = subprocess.run(
            [str(C_TOOL_PATH), "--self-test", "--json", "--so", bad_so],
            capture_output=True, text=True,
        )
        self.assertEqual(bad_res.returncode, 1)
        bad_data = json.loads(bad_res.stdout)
        self.assertFalse(bad_data["passed"])
        self.assertFalse(bad_data["checks"]["shared_lib_ok"])
        self.assertIn('no"such\\lib.so', bad_data["checks"]["shared_lib_detail"])

    def test_c_inspect_and_python_telemetry_reader_parity(self):
        with tempfile.TemporaryDirectory(prefix="qlft_par_") as td:
            root = Path(td)
            tuner = _load_tuner(root / "cache", root / "data")
            telem_file = root / "telemetry.bin"
            # Write > 4096 frames to test ring-buffer wraparound in both C and Python
            dts = [10000 if (i % 1000) == 999 else (6000 if (i % 100) == 99 else 4000) for i in range(4500)]
            _write_synthetic_shm(telem_file, dts, pid=9001, backend_mask=3)

            c_res = subprocess.run(
                [str(C_TOOL_PATH), "--inspect", str(telem_file), "--json"],
                capture_output=True, text=True, check=True,
            )
            c_data = json.loads(c_res.stdout)

            py_res = subprocess.run(
                [sys.executable, str(TUNER_PATH), "inspect", str(telem_file), "--json"],
                capture_output=True, text=True, check=True,
            )
            py_data = json.loads(py_res.stdout)["metrics"]

            self.assertEqual(c_data["frames"], 4096)
            self.assertEqual(py_data["frames"], 4096)
            self.assertAlmostEqual(c_data["avg_fps"], py_data["avg_fps"], places=1)
            self.assertAlmostEqual(c_data["raw_p1_low_fps"], py_data["raw_p1_low_fps"], places=1)
            self.assertAlmostEqual(c_data["raw_p01_low_fps"], py_data["raw_p01_low_fps"], places=1)
            self.assertAlmostEqual(c_data["p99_dt_ms"], py_data["p99_dt_ms"], places=3)
            self.assertAlmostEqual(c_data["p999_dt_ms"], py_data["p999_dt_ms"], places=3)
            self.assertAlmostEqual(c_data["jitter_p99_ms"], py_data["jitter_p99_ms"], places=3)

            # TelemetryReader incremental polling & wraparound
            reader = tuner.TelemetryReader(telem_file)
            try:
                frames, info = reader.poll_frames()
                self.assertTrue(info["connected"])
                self.assertEqual(info["pid"], 9001)
                self.assertEqual(info["backend"], "GLX+EGL")
                self.assertEqual(len(frames), 1)  # initial connect starts at write_idx - 1
            finally:
                reader.close()


class TestMetricsPercentilesAndJitterHistogram(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix="qlft_m_")
        self.root = Path(self.td.name)
        self.tuner = _load_tuner(self.root / "cache", self.root / "data")

    def tearDown(self):
        self.td.cleanup()

    def test_empty_and_uniform_250fps(self):
        empty = self.tuner.compute_metrics([])
        self.assertEqual(empty["frames"], 0)
        self.assertEqual(sum(b["count"] for b in empty["frametime_histogram_ms"]), 0)
        self.assertEqual(sum(b["count"] for b in empty["jitter_histogram_ms"]), 0)

        uniform = self.tuner.compute_metrics([4000] * 1000)
        self.assertAlmostEqual(uniform["avg_fps"], 250.0)
        self.assertAlmostEqual(uniform["p1_low_fps"], 250.0)
        self.assertAlmostEqual(uniform["p01_low_fps"], 250.0)
        self.assertAlmostEqual(uniform["pct_locked"], 100.0)
        self.assertEqual(uniform["drop_frames"], 0)
        self.assertAlmostEqual(uniform["jitter_mean_ms"], 0.0)
        self.assertAlmostEqual(uniform["dt_stddev_ms"], 0.0)
        self.assertEqual(uniform["frametime_histogram_ms"][0]["count"], 1000)
        self.assertEqual(uniform["jitter_histogram_ms"][0]["count"], 999)

    def test_240hz_250fps_beat_jitter_smoothing_and_spikes(self):
        # Symmetric beat pattern: 4180 + 3820 = 8000us (avg 4000us = 250 FPS), jitter = 360us
        beat = [4180 if (i % 2 == 0) else 3820 for i in range(1000)]
        mb = self.tuner.compute_metrics(beat)
        self.assertAlmostEqual(mb["pct_locked"], 100.0)
        self.assertEqual(mb["drop_frames"], 0)
        self.assertAlmostEqual(mb["jitter_mean_ms"], 0.36, places=3)
        self.assertAlmostEqual(mb["jitter_p99_ms"], 0.36, places=3)

        # Inject >1% (25 frames at 6000us) and >0.1% (4 frames at 12000us) into 2000 frames
        dts = [4000] * 2000
        for i in range(25):
            dts[50 + i * 75] = 6000
        for pos in (100, 600, 1100, 1600):
            dts[pos] = 12000
        ms = self.tuner.compute_metrics(dts)
        self.assertAlmostEqual(ms["p50_dt_ms"], 4.0)
        self.assertAlmostEqual(ms["p99_dt_ms"], 6.0)
        self.assertAlmostEqual(ms["p999_dt_ms"], 12.0)
        self.assertAlmostEqual(ms["raw_p1_low_fps"], 166.67, places=1)
        self.assertAlmostEqual(ms["raw_p01_low_fps"], 83.33, places=1)
        self.assertEqual(sum(b["count"] for b in ms["frametime_histogram_ms"]), 2000)
        self.assertEqual(sum(b["count"] for b in ms["jitter_histogram_ms"]), 1999)
        self.assertGreaterEqual(ms["jitter_max_ms"], 8.0)


class TestConsoleTailerProfileLadderAndAtomicConfig(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix="qlft_cfg_")
        self.root = Path(self.td.name)
        self.tuner = _load_tuner(self.root / "cache", self.root / "data")

    def tearDown(self):
        self.td.cleanup()

    def test_console_log_tailer_events_and_truncation(self):
        log_file = self.root / "qconsole.log"
        log_file.write_text("initial old line\n", encoding="utf-8")
        tailer = self.tuner.ConsoleLogTailer(log_file)
        # First poll initializes offset at EOF
        self.assertEqual(tailer.poll_events(), [])

        with open(log_file, "a", encoding="utf-8") as fh:
            fh.write("RE_LoadWorldMap: maps/campgrounds\n")
            fh.write("^1Player ^7fragged ^4Enemy\n")
            fh.write("^1RED WINS the round!\n")
        events = tailer.poll_events()
        self.assertEqual([e["type"] for e in events], ["map", "combat", "round_end"])
        self.assertEqual(events[0]["value"], "campgrounds")

        # Truncate file -> tailer resets to offset 0 cleanly
        log_file.write_text("Round Draw!\n", encoding="utf-8")
        events2 = tailer.poll_events()
        self.assertEqual(len(events2), 1)
        self.assertEqual(events2[0]["type"], "round_end")

    def test_profile_ladder_and_latched_cvar_restart(self):
        t1 = self.tuner.PROFILE_MAP["T1_ultra_4k_vivid"]
        t2 = self.tuner.PROFILE_MAP["T2_4k_vivid_clean_fx"]
        t3 = self.tuner.PROFILE_MAP["T3_4k_vivid_vertex"]
        # T1 -> T2 changes only non-latched combat FX -> no vid_restart needed
        self.assertFalse(self.tuner.needs_vid_restart(t1, t2))
        # T2 -> T3 changes r_vertexlight (latched) -> vid_restart required
        self.assertTrue(self.tuner.needs_vid_restart(t2, t3))

        state = self.tuner.default_state()
        # Fail T1 -> steps to T2
        self.tuner.update_profile_stats(state, {"profile": t1.id, "passed": False, "avg_fps": 220, "p1_low_fps": 180, "p01_low_fps": 150, "pct_locked": 70})
        nxt, mode = self.tuner.choose_next_profile(state, just_passed=False)
        self.assertEqual((nxt, mode), (t2.id, "explore"))

        # Pass T2 twice -> locks T2
        state["active_profile"] = t2.id
        for _ in range(2):
            self.tuner.update_profile_stats(state, {"profile": t2.id, "passed": True, "avg_fps": 249, "p1_low_fps": 238, "p01_low_fps": 225, "pct_locked": 98})
        nxt2, mode2 = self.tuner.choose_next_profile(state, just_passed=True)
        self.assertEqual((nxt2, mode2), (t2.id, "lock"))
        self.assertEqual(state["recommended_profile"], t2.id)

    def test_safe_atomic_config_writeback_and_injection_guard(self):
        # Reject injection attempts in cvar name or value (quotes, semicolons, //, \, control chars)
        with self.assertRaises(ValueError):
            self.tuner.write_apply_cfg(self.root, {"bad;quit": "1"}, "ok", False)
        for bad_val in ('0"; quit; //', "1 // comment", r"1\2", "1\t2", "1\x1b[31m", "1\x7f"):
            with self.assertRaises(ValueError, msg=f"Expected ValueError for cvar value {bad_val!r}"):
                self.tuner.validate_cvar_pair("r_picmip", bad_val)

        # Reject unbalanced / corrupted managed markers without modifying disk
        t1 = self.tuner.PROFILE_MAP["T1_ultra_4k_vivid"]
        for name, bad_content in (
            ("dangling_begin.cfg", f"{self.tuner.MANAGED_CFG_BEGIN}\nseta r_picmip \"0\"\n"),
            ("dangling_end.cfg", f"seta r_picmip \"0\"\n{self.tuner.MANAGED_CFG_END}\n"),
            ("reversed.cfg", f"{self.tuner.MANAGED_CFG_END}\n{self.tuner.MANAGED_CFG_BEGIN}\n"),
            ("duplicate.cfg", f"{self.tuner.MANAGED_CFG_BEGIN}\n{self.tuner.MANAGED_CFG_END}\n{self.tuner.MANAGED_CFG_BEGIN}\n{self.tuner.MANAGED_CFG_END}\n"),
        ):
            bad_cfg = self.root / name
            bad_cfg.write_text(bad_content, encoding="utf-8")
            with self.assertRaises(ValueError, msg=f"Expected ValueError for {name}"):
                self.tuner.write_managed_cfg_atomic(bad_cfg, t1, backup=True, dry_run=False)
            self.assertEqual(bad_cfg.read_text(encoding="utf-8"), bad_content)

        # Managed config write-back preserves user lines, creates .bak, and replaces idempotently
        cfg_file = self.root / "autoexec.cfg"
        cfg_file.write_text('bind KP_MINUS "exec ql_tuner_apply.cfg"\nseta sensitivity "2.5"\n', encoding="utf-8")
        os.chmod(cfg_file, 0o640)

        t2 = self.tuner.PROFILE_MAP["T2_4k_vivid_clean_fx"]
        res1 = self.tuner.write_managed_cfg_atomic(cfg_file, t2, backup=True, dry_run=False)
        self.assertEqual(res1["operation"], "appended_managed_block")
        self.assertIsNotNone(res1["backup_path"])
        self.assertTrue(Path(res1["backup_path"]).is_file())
        self.assertEqual(stat.S_IMODE(cfg_file.stat().st_mode), 0o640)

        txt1 = cfg_file.read_text(encoding="utf-8")
        self.assertIn('seta sensitivity "2.5"', txt1)
        self.assertIn(self.tuner.MANAGED_CFG_BEGIN, txt1)
        self.assertIn('seta cg_shadows "0"', txt1)
        self.assertIn(self.tuner.MANAGED_CFG_END, txt1)

        # Second write-back with T5 updates the block in place (no duplicate BEGIN markers!)
        t5 = self.tuner.PROFILE_MAP["T5_2k_vivid_lightmap"]
        res2 = self.tuner.write_managed_cfg_atomic(cfg_file, t5, backup=True, dry_run=False)
        self.assertEqual(res2["operation"], "updated_managed_block")
        txt2 = cfg_file.read_text(encoding="utf-8")
        self.assertEqual(txt2.count(self.tuner.MANAGED_CFG_BEGIN), 1)
        self.assertIn('seta sensitivity "2.5"', txt2)
        self.assertIn('seta r_customWidth "2560"', txt2)
        # Zero leftover temp files
        self.assertEqual(list(self.root.glob(".*.tmp.*")), [])

    def test_cli_self_test_profiles_and_apply_cfg_dry_run(self):
        env = dict(os.environ, XDG_CACHE_HOME=str(self.root / "cache"), XDG_DATA_HOME=str(self.root / "data"))
        st_res = subprocess.run(
            [sys.executable, str(TUNER_PATH), "self-test", "--json", "--c-tool", str(C_TOOL_PATH)],
            capture_output=True, text=True, env=env, check=True,
        )
        st_data = json.loads(st_res.stdout)
        self.assertTrue(st_data["passed"])
        self.assertTrue(st_data["checks"]["c_tool_passed"])

        prof_res = subprocess.run(
            [sys.executable, str(TUNER_PATH), "profiles", "--json"],
            capture_output=True, text=True, env=env, check=True,
        )
        self.assertEqual(len(json.loads(prof_res.stdout)["profiles"]), 7)

        dry_cfg = self.root / "dry_autoexec.cfg"
        app_res = subprocess.run(
            [sys.executable, str(TUNER_PATH), "apply-cfg", "T3_4k_vivid_vertex", "--cfg-file", str(dry_cfg), "--dry-run", "--json"],
            capture_output=True, text=True, env=env, check=True,
        )
        app_data = json.loads(app_res.stdout)
        self.assertTrue(app_data["dry_run"])
        self.assertFalse(dry_cfg.exists())

        # inspect --json on missing and corrupt files must emit structured JSON error with exit 1
        missing_bin = self.root / "missing.bin"
        miss_res = subprocess.run(
            [sys.executable, str(TUNER_PATH), "inspect", str(missing_bin), "--json"],
            capture_output=True, text=True, env=env,
        )
        self.assertEqual(miss_res.returncode, 1)
        miss_data = json.loads(miss_res.stdout)
        self.assertFalse(miss_data["ok"])
        self.assertIn("not found", miss_data["error"])

        corrupt_bin = self.root / "corrupt.bin"
        corrupt_bin.write_bytes(b"\x00" * 65600)
        corr_res = subprocess.run(
            [sys.executable, str(TUNER_PATH), "inspect", str(corrupt_bin), "--json"],
            capture_output=True, text=True, env=env,
        )
        self.assertEqual(corr_res.returncode, 1)
        corr_data = json.loads(corr_res.stdout)
        self.assertFalse(corr_data["ok"])
        self.assertIn("Corrupt", corr_data["error"])

        c_miss = subprocess.run(
            [str(C_TOOL_PATH), "--inspect", str(missing_bin), "--json"],
            capture_output=True, text=True,
        )
        self.assertEqual(c_miss.returncode, 1)
        self.assertFalse(json.loads(c_miss.stdout)["ok"])


if __name__ == "__main__":
    unittest.main()
