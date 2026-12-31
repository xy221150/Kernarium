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
MEMORY = re.compile(r"Kernarium: (scene memory|memory tick|footprint(?! peak)) ")
SCENE = re.compile(
    r"\d+\.\d+ s footprint (\d+\.\d+) MiB peak (\d+\.\d+) MiB graphics (\d+\.\d+) MiB"
)
GRAPHICS = re.compile(
    r"\d+\.\d+ s \d+\.\d+ MiB graphics (\d+\.\d+) MiB remaining \d+\.\d+ MiB"
    r"(?: cpu \d+\.\d+ s energy \d+\.\d+ J pcore \d+\.\d+ s)?"
)
TICK = re.compile(
    r"footprint (\d+\.\d+) MiB peak (\d+\.\d+) MiB wired \d+(?:\.\d+)? MiB"
    r"(?: virtual \d+\.\d+ MiB in-use \d+\.\d+ MiB allocated \d+\.\d+ MiB"
    r" aot-resident \d+\.\d+ MiB)?"
)
ILLEGAL = re.compile(r"\b(?:SIGILL|illegal instruction|signal 4)\b", re.IGNORECASE)
DISPLAY = re.compile(
    r"Native display onscreen: shown (\d+\.\d+)/s missed (\d+)/total "
    r"shown-gap-ms <10 (\d+) 10-14 (\d+) 14-20 (\d+) 20-50 (\d+) >=50 (\d+) "
    r"\| totals shown (\d+)(?: max-gap-ms (\d+\.\d+) >=100 (\d+))?\r?\n"
)
DISPLAY_MARKER = re.compile(r"Native display (frames|onscreen):")
SCANOUT = re.compile(
    r"Native display frames: guest (\d+\.\d+)/s presented \d+\.\d+/s "
    r"dropped \d+\.\d+/s \(\d+\.\d+%\) cpu-fallback \d+\.\d+/s "
    r"\| totals guest (\d+) presented (\d+) dropped (\d+) cpu-fallback (\d+)\r?\n"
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
    result = {
        "unit": "kB",
        **memory,
        "usedMiB": (memory["MemTotal"] - memory["MemAvailable"]) / 1024,
    }
    # Some builds restrict the shell's access to process or zram statistics.
    # Keep unavailable readings distinct from an idle device.
    for name in ("SwapTotal", "SwapFree", "VmHWM", "VmRSS", "VmSwap"):
        matches = re.findall(rf"^{name}:[ \t]+(\d+) kB[ \t]*$", text, re.MULTILINE)
        if len(matches) > 1:
            raise SceneError("duplicate memory counter")
        if matches:
            result[name] = int(matches[0])
    if "SwapTotal" in result and "SwapFree" in result:
        if result["SwapFree"] > result["SwapTotal"]:
            raise SceneError("bad guest swap reading")
        result["swapUsedMiB"] = (result["SwapTotal"] - result["SwapFree"]) / 1024
    zram = re.findall(
        r"^[ \t]*ZRAM:[ \t]+(\d+(?:,\d{3})*)K physical used for[ \t]+(\d+(?:,\d{3})*)K in swap\b",
        text,
        re.MULTILINE,
    )
    if len(zram) > 1:
        raise SceneError("duplicate zram reading")
    if zram:
        physical, swapped = (int(value.replace(",", "")) for value in zram[0])
        result["zramPhysicalKiB"] = physical
        result["zramSwapKiB"] = swapped
    return result


def process_memory(text: str) -> dict:
    values = re.findall(r"\bTOTAL (PSS|RSS):\s*(\d+(?:,\d{3})*)(?=\s|$)", text)
    readings = {key: int(raw.replace(",", "")) for key, raw in values}
    if len(values) != 2 or set(readings) != {"PSS", "RSS"} or min(readings.values()) <= 0:
        raise SceneError("bad scene process memory reading")
    return {"unit": "kB", **readings}


def _host_memory(
    text: str, *, scene_only: bool | None = None, live: bool = False
) -> list[tuple[float, float, float]]:
    """The legacy reporter writes graphics then a tick, possibly across a poll boundary."""
    samples = []
    pending_graphics = None
    first = True
    for line in text.splitlines(keepends=True):
        marker = MEMORY.search(line)
        if not marker:
            continue
        if not line.endswith("\n"):
            if live:
                break  # A live transcript can still be receiving the last line.
            raise SceneError("truncated iOS memory record")
        kind = marker[1]
        if scene_only is None:
            scene_only = kind == "scene memory"
        if scene_only != (kind == "scene memory"):
            raise SceneError("mixed iOS memory reporters")
        fields = line[marker.end() :].rstrip("\r\n")
        if scene_only:
            if not (row := SCENE.fullmatch(fields)):
                raise SceneError("invalid scene memory record")
            footprint, peak, graphics = map(float, row.groups())
        elif kind == "footprint":
            if pending_graphics is not None or not (row := GRAPHICS.fullmatch(fields)):
                raise SceneError("invalid or unpaired iOS graphics record")
            pending_graphics = float(row[1])
            continue
        else:
            if not (row := TICK.fullmatch(fields)):
                raise SceneError("invalid iOS memory tick")
            if pending_graphics is None:
                if first:
                    # Its graphics line preceded this window.
                    first = False
                    continue
                raise SceneError("unpaired iOS memory tick")
            footprint, peak = map(float, row.groups())
            graphics, pending_graphics = pending_graphics, None
        if not 0 < footprint <= peak or not math.isfinite(peak) or not math.isfinite(graphics):
            raise SceneError("invalid host footprint")
        samples.append((footprint, peak, graphics))
        first = False
    return samples


def host_sample(text: str, *, scene_only: bool | None = None) -> dict | None:
    """Last complete recovery sample, or None while waiting for the first one."""
    samples = _host_memory(text, scene_only=scene_only, live=True)
    if not samples:
        return None
    footprint, peak, graphics = samples[-1]
    return {"footprintMiB": footprint, "lifetimePeakMiB": peak, "graphicsMiB": graphics}


def _physical_gaps(rows: list[tuple[str, ...]], shown: list[list[int]]) -> dict:
    extended = bool(rows[0][8])
    longest = 0.0
    stalls = 0
    for index, (before, after) in enumerate(pairwise(shown), start=1):
        # The first frame ever shown starts the clock. Every subsequent
        # frame completes one interval, even if it straddles two windows.
        expected = max(0, after[-1] - 1) - max(0, before[-1] - 1)
        if sum(after[1:6]) != expected:
            raise SceneError("incomplete physical display gap histogram")
        maximum, count = rows[index][8:]
        if bool(maximum) != extended:
            raise SceneError("mixed physical display gap formats")
        if extended:
            gap, frames = float(maximum), int(count)
            # Rounding to microseconds can print either edge of the last
            # occupied bin. The counter still uses the unrounded interval.
            bounds = (0, 10, 14, 20, 50, math.inf)
            last = max((i for i in range(1, 6) if after[i]), default=0)
            if (
                not math.isfinite(gap)
                or frames > after[5]
                or (frames and gap < 100)
                or (not frames and gap > 100)
                or (last and not bounds[last - 1] <= gap <= bounds[last])
                or (not last and gap)
            ):
                raise SceneError("inconsistent physical display gap statistics")
            longest = max(longest, gap)
            stalls += frames
    if not extended:
        return {}
    return {"shownMaxGapMs": longest, "shownAtLeast100Ms": stalls}


def _display_windows(text: str) -> tuple[list[tuple[str, ...]], list[tuple[str, ...]]]:
    """The reporter emits scanout then onscreen. A console slice may split an edge pair."""
    scanouts = []
    displays = []
    pending = None
    for index, marker in enumerate(DISPLAY_MARKER.finditer(text)):
        scanout = marker[1] == "frames"
        row = (SCANOUT if scanout else DISPLAY).match(text, marker.start())
        if not row:
            raise SceneError("incomplete display record")
        if scanout:
            if pending is not None:
                raise SceneError("missing onscreen record")
            pending = row.groups()
        elif pending is not None:
            scanouts.append(pending)
            displays.append(row.groups(""))
            pending = None
        elif index != 0:
            raise SceneError("missing scanout record")
    return scanouts, displays


def host_figures(text: str) -> dict:
    """Only complete reporting windows following the first marker are steady."""
    samples = _host_memory(text)
    scanout_rows, display_rows = _display_windows(text)
    shown = [list(map(int, r[1:8])) for r in display_rows]
    flushes = [list(map(int, r[1:])) for r in scanout_rows]
    if len(samples) < 2 or len(shown) < 2:
        raise SceneError("missing iOS memory or physical display samples")
    for stream in (flushes, [[s[0], s[-1]] for s in shown]):
        for before, after in pairwise(stream):
            if any(a < b for a, b in zip(after, before, strict=True)):
                raise SceneError("display counter reset during the scene")
    physical = _physical_gaps(display_rows, shown)
    bins = [sum(row[i] for row in shown[1:]) for i in range(1, 6)]
    if not sum(bins) or shown[-1][-1] <= shown[0][-1] or flushes[-1][0] <= flushes[0][0]:
        raise SceneError("no onscreen frames")
    return {
        "steadyFootprintMiB": samples[len(samples) // 2][0],
        "maxSampledFootprintMiB": max(f for f, _, _ in samples),
        "lifetimePeakMiB": max(p for _, p, _ in samples),
        "maxSampledGraphicsMiB": max(g for _, _, g in samples),
        # Each reporter uses its own actual interval. Neither series spans
        # the entire Android submission window, even at a nominal 1 Hz.
        "guestFramesPerSecond": [float(r[0]) for r in scanout_rows[1:]],
        "shownPerSecond": [float(r[0]) for r in display_rows[1:]],
        "shown": shown[-1][-1] - shown[0][-1],
        "missed": shown[-1][0] - shown[0][0],
        "shownGapCountsMs": dict(
            zip(("<10", "10-14", "14-20", "20-50", ">=50"), bins, strict=True)
        ),
        **physical,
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

    def sample(point: str, process: str | None = None) -> None:
        query = "cat /proc/meminfo || exit 1"
        # A full system summary is slow and can disturb the frame distribution.
        # Use it only outside rendering. Android restricts direct zram reads.
        if point in ("before", "closed"):
            query += "; dumpsys meminfo -s | grep ZRAM || true"
        if process:
            query += f"; cat /proc/{process}/status 2>/dev/null || true"
        reading = guest_memory(command("shell", query))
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
                    sample("steady", pid)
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
            window = transcript[len(prefix) :]
            result["host"] = host_figures(window)
            scene_only = "Kernarium: scene memory " in window
        raw = subprocess.run(
            [adb.program, "-s", adb.serial, "exec-out", "screencap"],
            capture_output=True,
            timeout=remaining(30),
            check=True,
        ).stdout
        result["display"] = check_image(raw, result["lastTexture"])
        sample("finished", pid)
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
            recovered = host_sample(after[len(before) :], scene_only=scene_only)
            if recovered is not None:
                result["host"]["closed"] = recovered
                break
        else:
            raise SceneError("missing iOS memory sample after stopping the scene")
    sample("closed")
    result["closedAfterSeconds"] = round(time.monotonic() - closed, 3)
    records()
    result["guestMemory"] = memory
    peaks = [m["VmHWM"] for m in memory if "VmHWM" in m]
    if peaks:
        result["processPeakRssMiB"] = max(peaks) / 1024
    result["maxSampledGuestUsedMiB"] = max(m["usedMiB"] for m in memory)
    return result
