#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Adversarial scene captures and a complete run with a scripted guest."""

import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "perf"))

import android_scene as scene  # noqa: E402
import run_ios_device_android as runner  # noqa: E402

MEMINFO = "MemTotal:  2048 kB\nMemFree:  256 kB\nMemAvailable:  1024 kB\n"
TOKEN = "123456789abcdeff"
START = f"{TOKEN} start\n"
LOG = (
    START
    + f"{TOKEN} samples 0 -16000 10000 50000 1123000\n"
    + f"{TOKEN} samples 4 -33801000\n{TOKEN} done 5 1\n"
)


def display(n: int) -> str:
    return (
        f"Kernarium: footprint {n}.1 s 100.2 MiB graphics 43.2 MiB remaining 124.5 MiB\n"
        f"Kernarium: memory tick footprint {100 + n}.5 MiB peak 133.7 MiB wired 44 MiB\n"
        "Native display frames: guest 30.0/s presented 29.0/s dropped 1.0/s (3.3%) "
        f"cpu-fallback 0.0/s | totals guest {30 * n} presented {29 * n} dropped {n} cpu-fallback 0\n"
        "Native display onscreen: shown 28.0/s missed 1/total shown-gap-ms <10 0 "
        f"10-14 0 14-20 20 20-50 7 >=50 1 | totals shown {28 * n}\n"
    )


def screencap(generation=1) -> bytes:
    pixel = bytearray(20 * 20 * 4)
    palette = (0xFF, 0xFF00, 0xFF0000, 0xFFFF)
    for i in range(8):
        colour = generation + i if i < 4 else generation // 4 ** (i - 4)
        struct.pack_into("<I", pixel, (203 + i * 2) * 4, palette[colour % 4])
    return struct.pack("<4I", 20, 20, 1, 1) + pixel


class SceneTests(unittest.TestCase):
    def test_distribution_retains_outliers_and_uploads(self):
        result = scene.timing("stale done 23 1\n" + LOG, TOKEN)
        self.assertEqual(result["durationUs"], 35_000_000)
        self.assertEqual(result["submit"]["p50Ms"], 50)
        self.assertEqual(result["submit"]["atLeast50Ms"], 3)
        self.assertEqual(result["textureUpdates"]["maxMs"], 33801)
        timing = scene.distribution([16_000] * 95 + [32_000] * 4 + [1_000_000])
        self.assertEqual((timing["p95Ms"], timing["p99Ms"], timing["maxMs"]), (16, 32, 1000))

    def test_missing_samples_repeats_lost_start_and_short_intervals_are_invalid(self):
        for bad in (
            LOG.replace("samples 4", "samples 3"),
            LOG.replace("samples 4", "samples 5"),
            LOG.replace("done 5", "done 6"),
            LOG.replace("33801000", "17000"),
            LOG.replace("-33801000", "33801000"),
            LOG.replace("done 5 1", "done 5 5"),
            LOG.replace("10000", "0"),
            LOG.replace(START, ""),
            LOG + LOG,
            START + TOKEN + " error EGL",
        ):
            with self.subTest(bad=bad), self.assertRaises(scene.SceneError):
                scene.timing(bad, TOKEN)

    def test_black_or_previous_texture_cannot_pass(self):
        good = screencap()
        self.assertEqual(scene.check_image(good, 1), [20, 20])
        for raw in (good[:4], good[:-1], good[:16] + bytes(1600), screencap(0), screencap(5)):
            with self.assertRaises(scene.SceneError):
                scene.check_image(raw, 1)

    def test_memory_and_physical_display_are_not_submissions(self):
        self.assertEqual(scene.guest_memory(MEMINFO)["usedMiB"], 1)
        self.assertEqual(scene.process_memory("TOTAL PSS: 1,024 TOTAL RSS: 2048")["PSS"], 1024)
        with self.assertRaises(scene.SceneError):
            scene.process_memory("TOTAL RSS: 2048")
        for bad in ("", MEMINFO * 2, MEMINFO.replace("1024", "2050"), MEMINFO.replace("kB", "B")):
            with self.assertRaises(scene.SceneError):
                scene.guest_memory(bad)
        first = display(1).replace("30.0/s", "8.0/s").replace("28.0/s", "7.0/s")
        record = scene.host_figures(first + display(2) + display(3))
        self.assertEqual(record["guestFramesPerSecond"], [30.0, 30.0])
        self.assertEqual(record["shownPerSecond"], [28.0, 28.0])
        self.assertEqual(record["guestFrames"], 60)
        self.assertEqual(record["gpuCompleted"], 58)
        self.assertEqual(record["shown"], 56)
        self.assertEqual(record["shownGapCountsMs"][">=50"], 2)
        self.assertEqual(record["lifetimePeakMiB"], 133.7)
        for partial in (display(1), display(3) + display(1), display(2) * 2):
            with self.assertRaises(scene.SceneError):
                scene.host_figures(partial)

    def test_scene_rejects_unproved_engine_and_console_faults(self):
        ready = "Andarium: JIT ready\n"
        fallback = "Andarium: Started without JIT: no debugger.\n"
        self.assertIsNone(runner.scene_problem("jit", ready, None))
        self.assertIsNone(runner.scene_problem("gadgets", fallback, None))
        self.assertIsNotNone(runner.scene_problem("gadgets", ready, None))
        for text in ("", fallback, ready + fallback, ready + "Illegal instruction"):
            self.assertIsNotNone(runner.scene_problem("jit", text, None))
        self.assertIsNotNone(runner.scene_problem("jit", ready, "truncated"))

    def test_driver_preserves_host_gates_and_stops_on_a_fault(self):
        with tempfile.TemporaryDirectory() as folder:
            apk = Path(folder) / "scene.apk"
            with zipfile.ZipFile(apk, "w") as package:
                for name in ("AndroidManifest.xml", "classes.dex", "lib/arm64-v8a/libscene.so"):
                    package.writestr(name, "fixture")
            args = runner.parse_arguments(
                [
                    "--device",
                    "test-device",
                    "--setting",
                    "ANDARIUM_GUEST_INSTANCE=scene",
                    "--scene",
                    "vulkan",
                    "--scene-apk",
                    str(apk),
                ]
            )
            plan = runner.prepare(args)
            settings = runner.run_settings(args, 32000)
            self.assertEqual(settings["UML_GPU_FRAME_STATS"], "1")
            self.assertEqual(settings["KERNARIUM_FOOTPRINT_LOG_MS"], "1000")
            args.setting.append("KERNARIUM_FOOTPRINT_LOG_MS=0")
            with self.assertRaises(runner.andarium.AndariumError):
                runner.run_settings(args, 32000)
            args.scene_apk = None
            with self.assertRaises(runner.andarium.AndariumError):
                runner.prepare(args)
            for fault in ("", "launch", "early", "running", "host", "done", "after"):
                adb = mock.Mock(program="adb", serial="guest")
                reports = iter([START, START, LOG, LOG, LOG])
                pids = iter(["" if fault == "early" else "321", "321", "321", "321"])
                failed = {"launch": 0, "early": 0, "running": 1, "done": 2, "after": 4}.get(fault)
                polls = 0

                def run(*cmd, timeout, reports=reports, pids=pids, failed=failed, fault=fault):
                    nonlocal polls
                    self.assertGreater(timeout, 0)
                    if cmd[0] == "logcat":
                        self.assertIn("-T", cmd)
                        self.assertIn("crash", cmd)
                        reply = next(reports)
                        if polls == failed:
                            reply += "signal 4 (SIGILL)\n"
                        polls += 1
                    elif cmd[0] == "install":
                        reply = "Success"
                    elif cmd[1].startswith("grep"):
                        reply = "2"
                    elif cmd[1].startswith("pidof"):
                        reply = next(pids)
                    elif cmd[1].startswith("am start"):
                        if fault == "launch":
                            return subprocess.CompletedProcess(cmd, 1, "")
                        reply = "Status: ok"
                    elif cmd[1].startswith("date"):
                        reply = "1234.000000001"
                    elif cmd[1].startswith("dumpsys"):
                        reply = "TOTAL PSS: 123 TOTAL RSS: 456"
                    else:
                        reply = MEMINFO
                    return subprocess.CompletedProcess(cmd, 0, reply)

                adb.run.side_effect = run
                adb.shell.return_value.returncode = 0
                active = "boot" + display(1) + display(2)
                partial = active + display(3).splitlines()[0]
                during = active + "Illegal instruction" if fault == "host" else active
                console = mock.Mock(
                    side_effect=[
                        "boot",
                        "boot",
                        during,
                        active,
                        active,
                        partial,
                        active + display(3),
                    ]
                )
                with (
                    mock.patch.object(scene.secrets, "token_hex", return_value=TOKEN),
                    mock.patch.object(scene.time, "sleep"),
                    mock.patch.object(scene.subprocess, "run") as grab,
                ):
                    grab.return_value.stdout = screencap()
                    inputs = (
                        adb,
                        "vulkan",
                        apk,
                        plan.scene_digest,
                        2,
                        scene.time.monotonic() + 150,
                    )
                    if fault:
                        with self.assertRaisesRegex(scene.SceneError, "SIGILL"):
                            scene.measure(*inputs, console)
                        if fault != "after":
                            grab.assert_not_called()
                    else:
                        result = scene.measure(*inputs, console)
                        self.assertEqual(result["vcpus"], 2)
                        self.assertEqual(result["host"]["shown"], 28)
                        self.assertEqual(result["steadyProcessMemory"]["RSS"], 456)
                        self.assertEqual(result["host"]["closed"]["footprintMiB"], 103.5)
                        self.assertEqual(result["guestMemory"][-1]["point"], "closed")
                adb.shell.assert_called_once_with(f"am force-stop {scene.PACKAGE}", timeout=12)


if __name__ == "__main__":
    unittest.main()
