# SPDX-License-Identifier: GPL-2.0-or-later
"""One diagnostic game scene. Android submission, iOS presentation and memory
are different measurements. Never substitute one of them for a missing one.
"""

from __future__ import annotations

import hashlib
import math
import re
import secrets
import struct
import subprocess
import time
import zipfile
from collections.abc import Callable
from itertools import pairwise
from pathlib import Path

PACKAGE = "org.example.andarium.scene"
# Log lines and screen content only belong to a freshly launched probe.
TICK = re.compile(r"Kernarium: memory tick footprint (\d+\.\d+) MiB peak (\d+\.\d+) MiB")
GRAPHICS = re.compile(r"Kernarium: footprint \d+\.\d+ s \d+\.\d+ MiB graphics (\d+\.\d+) MiB")
ILLEGAL = re.compile(r"\b(?:SIGILL|illegal instruction|signal 4)\b", re.IGNORECASE)
DISPLAY = re.compile(
    r"Native display onscreen: shown (\d+\.\d+)/s missed (\d+)/total "
    r"shown-gap-ms <10 (\d+) 10-14 (\d+) 14-20 (\d+) 20-50 (\d+) >=50 (\d+) "
    r"\| totals shown (\d+)"
)
SCANOUT = re.compile(
    r"Native display frames: guest (\d+\.\d+)/s .*?\| totals guest (\d+) "
    r"presented (\d+) dropped (\d+) cpu-fallback (\d+)"
)


class SceneError(RuntimeError):
    pass


def payload_digest(apk: Path) -> str:
    try:
        with zipfile.ZipFile(apk) as package:
            for name in ("AndroidManifest.xml", "classes.dex", "lib/arm64-v8a/libscene.so"):
                if not package.getinfo(name).file_size:
                    raise SceneError(f"empty scene APK entry {name}")
    except (KeyError, zipfile.BadZipFile) as error:
        raise SceneError("expected an arm64 AndariumScene APK") from error
    with apk.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def distribution(samples: list[int]) -> dict:
    """Nearest ranks in milliseconds. A single large frame stays in the maximum."""
    if not samples or min(samples) <= 0:
        raise SceneError("empty timing stream")
    ordered = sorted(samples)
    return {
        "count": len(samples),
        **{f"p{p}Ms": ordered[math.ceil(p * len(samples) / 100) - 1] / 1000 for p in (50, 95, 99)},
        "maxMs": ordered[-1] / 1000,
        "atLeast50Ms": sum(t >= 50_000 for t in samples),
        "atLeast100Ms": sum(t >= 100_000 for t in samples),
    }


def timing(log: str, token: str) -> dict:
    samples: list[int] = []
    started = False
    done = None
    for line in log.splitlines():
        if not line.startswith(token + " "):
            continue
        parts = line.split()[1:]
        if parts[:1] == ["error"]:
            raise SceneError("scene failed: " + " ".join(parts[1:]))
        if done is not None:
            raise SceneError("extra samples after completion")
        if not started and parts == ["start"]:
            started = True
        elif started and parts[:1] == ["samples"] and 3 <= len(parts) <= 98:
            if parts[1] != str(len(samples)) or not all(
                re.fullmatch(r"-?[1-9]\d{0,7}", v) for v in parts[2:]
            ):
                raise SceneError("missing, repeated or invalid frame times")
            samples.extend(map(int, parts[2:]))
        elif (
            started
            and len(parts) == 3
            and parts[0] == "done"
            and re.fullmatch(r"\d{1,2}", parts[2])
        ):
            if parts[1] != str(len(samples)):
                raise SceneError("incomplete frame sequence")
            done = int(parts[2])
        else:
            raise SceneError("unexpected scene record")
    total = 0
    generation = -1
    for interval in samples:
        second = total // 1_000_000
        if (interval < 0) != (second != generation):
            raise SceneError("inconsistent texture update sequence")
        generation = second
        total += abs(interval)
    durations = list(map(abs, samples))
    updates = [-v for v in samples if v < 0]
    if (
        done != generation
        or done >= 35
        or not 2 <= len(samples) <= 16384
        or total < 35_000_000
        or max(durations) > 60_000_000
    ):
        raise SceneError("incomplete timed interval")
    return {
        "submit": distribution(durations),
        "textureUpdates": distribution(updates),
        "submitFps": round(len(samples) * 1e6 / total, 3),
        "durationUs": total,
        "lastTexture": done,
    }


def check_image(raw: bytes, generation: int) -> list[int]:
    """Sample Android screencap's uncompressed RGBA/RGBX output, outside timing."""
    if len(raw) < 16:
        raise SceneError("short screen capture")
    width, height, fmt, _space = struct.unpack_from("<4I", raw)
    if fmt not in (1, 2) or min(width, height) < 16 or len(raw) != 16 + width * height * 4:
        raise SceneError(f"invalid screen format or dimensions ({fmt}, {width}x{height})")
    palette = ((255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0))
    for index in range(8):
        colour = index + generation if index < 4 else generation >> (2 * (index - 4))
        expected = palette[colour % len(palette)]
        x = width * (3 + 2 * index) // 20
        offset = 16 + (height // 2 * width + x) * 4
        actual = raw[offset : offset + 3]
        if any(abs(a - b) > 48 for a, b in zip(actual, expected, strict=True)):
            raise SceneError(f"black, stale or incorrect texture at colour {index + 1}")
    return [width, height]


def guest_memory(text: str) -> dict:
    values = re.findall(r"^(MemTotal|MemAvailable):\s+(\d+) kB\s*$", text, re.MULTILINE)
    memory = {name: int(kib) for name, kib in values}
    if (
        len(values) != 2
        or len(memory) != 2
        or not 0 <= memory["MemAvailable"] <= memory["MemTotal"]
    ):
        raise SceneError("bad guest memory reading")
    if not memory["MemTotal"]:
        raise SceneError("zero guest RAM")
    return {
        "unit": "kB",
        **memory,
        "usedMiB": (memory["MemTotal"] - memory["MemAvailable"]) / 1024,
    }


def process_memory(text: str) -> dict:
    values = re.findall(r"\bTOTAL (PSS|RSS):\s*(\d+(?:,\d{3})*)(?=\s|$)", text)
    readings = {key: int(raw.replace(",", "")) for key, raw in values}
    if len(values) != 2 or set(readings) != {"PSS", "RSS"} or min(readings.values()) <= 0:
        raise SceneError("bad scene process memory reading")
    return {"unit": "kB", **readings}


def host_sample(text: str) -> dict:
    ticks = TICK.findall(text)
    graphics = GRAPHICS.findall(text)
    if not ticks or not graphics:
        raise SceneError("missing iOS memory sample")
    footprint, peak = map(float, ticks[-1])
    if not 0 < footprint <= peak:
        raise SceneError("invalid host footprint")
    return {"footprintMiB": footprint, "lifetimePeakMiB": peak, "graphicsMiB": float(graphics[-1])}


def host_figures(text: str) -> dict:
    """Only complete reporting windows following the first marker are steady."""
    ticks = [(float(f), float(p)) for f, p in TICK.findall(text)]
    graphics = [float(g) for g in GRAPHICS.findall(text)]
    display_rows = DISPLAY.findall(text)
    scanout_rows = SCANOUT.findall(text)
    shown = [list(map(int, r[1:])) for r in display_rows]
    flushes = [list(map(int, r[1:])) for r in scanout_rows]
    if len(ticks) < 2 or not graphics or len(shown) < 2 or len(flushes) < 2:
        raise SceneError("missing iOS memory or physical display samples")
    for stream in (flushes, [[s[0], s[-1]] for s in shown]):
        for before, after in pairwise(stream):
            if any(a < b for a, b in zip(after, before, strict=True)):
                raise SceneError("display counter reset during the scene")
    if any(not 0 < footprint <= peak for footprint, peak in ticks):
        raise SceneError("invalid host footprint")
    bins = [sum(row[i] for row in shown[1:]) for i in range(1, 6)]
    if not sum(bins) or shown[-1][-1] <= shown[0][-1] or flushes[-1][0] <= flushes[0][0]:
        raise SceneError("no onscreen frames")
    return {
        "steadyFootprintMiB": ticks[len(ticks) // 2][0],
        "maxSampledFootprintMiB": max(f for f, _ in ticks),
        "lifetimePeakMiB": max(p for _, p in ticks),
        "maxSampledGraphicsMiB": max(graphics),
        # Each reporter uses its own actual interval. Neither series spans
        # the entire Android submission window, even at a nominal 1 Hz.
        "guestFramesPerSecond": [float(r[0]) for r in scanout_rows[1:]],
        "shownPerSecond": [float(r[0]) for r in display_rows[1:]],
        "shown": shown[-1][-1] - shown[0][-1],
        "missed": shown[-1][0] - shown[0][0],
        "shownGapCountsMs": dict(
            zip(("<10", "10-14", "14-20", "20-50", ">=50"), bins, strict=True)
        ),
        **dict(
            zip(
                ("guestFrames", "gpuCompleted", "dropped", "cpuFallback"),
                (a - b for a, b in zip(flushes[-1], flushes[0], strict=True)),
                strict=True,
            )
        ),
    }


def measure(
    adb,
    api: str,
    apk: Path,
    digest: str,
    cpus: int,
    deadline: float,
    console: Callable[[], str] | None = None,
) -> dict:
    """Install in the named test guest, drive just this scene and stop it even on failure."""
    token = secrets.token_hex(8)

    def remaining(limit: int) -> float:
        left = deadline - time.monotonic()
        if left <= 0:
            raise SceneError("scene deadline expired")
        return min(limit, left)

    def command(*args: str, limit: int = 12, check_crash: bool = False) -> str:
        result = adb.run(*args, timeout=remaining(limit))
        if result.returncode:
            if check_crash:
                records()
            raise SceneError(f"adb {args[0]} failed ({result.returncode})")
        return result.stdout

    if api not in ("gles", "vulkan") or payload_digest(apk) != digest:
        raise SceneError("unknown API or changed payload")
    if command("shell", "grep -c '^processor' /proc/cpuinfo").strip() != str(cpus):
        raise SceneError("guest vCPU count differs from the run")
    if "Success" not in command("install", "-r", str(apk), limit=90):
        raise SceneError("could not install scene")
    if payload_digest(apk) != digest:
        raise SceneError("scene changed during installation")
    result = {"workload": f"scene-{api}", "vcpus": cpus, "apkSha256": digest}
    memory = []

    def sample(point: str) -> None:
        reading = guest_memory(command("shell", "cat /proc/meminfo"))
        if memory and reading["MemTotal"] != memory[0]["MemTotal"]:
            raise SceneError("guest RAM changed during scene")
        memory.append({"point": point, **reading})

    # Android's crash dumper runs in a different process. Filtering by the
    # application's PID loses early faults and the tombstone's signal line.
    since = command("shell", "date +%s.%N").strip()
    if not re.fullmatch(r"\d+\.\d+", since):
        raise SceneError("missing guest clock")

    def records() -> str:
        log = command(
            "logcat",
            "-d",
            "-T",
            since,
            "-b",
            "main",
            "-b",
            "crash",
            "-v",
            "raw",
            "-s",
            "AndariumScene",
            "libc:F",
            "DEBUG:F",
            "AndroidRuntime:E",
        )
        if ILLEGAL.search(log):
            raise SceneError("SIGILL during Android scene")
        return log

    def host_log() -> str:
        text = console() if console else ""
        if ILLEGAL.search(text):
            raise SceneError("SIGILL in the guest console during the scene run")
        return text

    sample("before")
    cutoff = min(deadline, time.monotonic() + 120)
    try:
        launch = command(
            "shell",
            f"am start -S -W -n {PACKAGE}/.SceneActivity --es api {api} --es token {token}",
            limit=30,
            check_crash=True,
        )
        if "Status: ok" not in launch:
            records()
            raise SceneError("scene did not launch")
        pid = command("shell", f"pidof {PACKAGE} || true").strip()
        if not pid.isdecimal():
            records()
            raise SceneError("scene process missing after launch")
        prefix = None
        live = None
        transcript = ""
        next_sample = 0.0
        while time.monotonic() < cutoff:
            current = host_log()
            log = records()
            if f"{token} error " in log:
                timing(log, token)
            if command("shell", f"pidof {PACKAGE} || true").strip() != pid:
                records()
                raise SceneError("scene exited before measurement completed")
            if f"{token} done " in log:
                break
            if f"{token} start" in log:
                if prefix is None:
                    # Start after the Android marker, never in the warmup.
                    prefix = host_log()
                    # Require another active poll after dumpsys. Once the
                    # scene logs completion its graphics resources can go.
                    info = command("shell", f"dumpsys meminfo -s {pid}", check_crash=True)
                    live = process_memory(info)
                else:
                    result["steadyProcessMemory"] = live
                    if console:
                        # Keep only a host window followed by an active Android poll.
                        transcript = current
                if time.monotonic() >= next_sample:
                    sample("steady")
                    next_sample = time.monotonic() + 5
            time.sleep(min(1, max(0, cutoff - time.monotonic())))
        else:
            raise SceneError("scene did not finish in time")
        result.update(timing(log, token))
        if prefix is None or "steadyProcessMemory" not in result or len(memory) < 2:
            raise SceneError("missed the steady interval")
        if console:
            if not transcript.startswith(prefix):
                raise SceneError("iOS console replaced")
            result["host"] = host_figures(transcript[len(prefix) :])
        raw = subprocess.run(
            [adb.program, "-s", adb.serial, "exec-out", "screencap"],
            capture_output=True,
            timeout=remaining(30),
            check=True,
        ).stdout
        result["display"] = check_image(raw, result["lastTexture"])
        sample("finished")
        records()
    finally:
        stopped = adb.shell(f"am force-stop {PACKAGE}", timeout=12)
    if stopped.returncode:
        raise SceneError("scene cleanup failed")
    closed = time.monotonic()
    sample("stopped")
    # Keep the immediate stop separate from the delayed recovery sample.
    time.sleep(min(remaining(60), max(0, closed + 60 - time.monotonic())))
    if console:
        before = host_log()
        # Console delivery can lag a tick or split the two reporter lines.
        cutoff = time.monotonic() + remaining(8)
        while (left := cutoff - time.monotonic()) > 0:
            time.sleep(min(1, left))
            after = host_log()
            if not after.startswith(before):
                raise SceneError("iOS console replaced")
            fresh = after[len(before) :]
            if GRAPHICS.search(fresh) and TICK.search(fresh):
                result["host"]["closed"] = host_sample(fresh)
                break
        else:
            raise SceneError("missing iOS memory sample after stopping the scene")
    sample("closed")
    result["closedAfterSeconds"] = round(time.monotonic() - closed, 3)
    records()
    result["guestMemory"] = memory
    result["maxSampledGuestUsedMiB"] = max(m["usedMiB"] for m in memory)
    return result
