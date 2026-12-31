// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <mach/mach_time.h>

namespace uml::platform {

/* The scanout flushes the guest makes, for a reader that must not wait on the
 * GPU device: the session record's checkpoint (runtime/session_record.hpp)
 * says how many frames the guest flushed and the longest gap between two of
 * them since the checkpoint before. The device notes each flush of the
 * guest's primary scanout, whichever display shows it, with one counter
 * increment and one reading of the host's clock (mach_absolute_time, about
 * 6 ns): no lock, no thread and no timer. The device has one thread that
 * handles its control queue, which is the only writer of the gap; the reader is
 * any other thread. One copy per image, and the runtime and the GPU device
 * share an image. Times are mach ticks until they are read. */
struct FrameFigures final {
    /* Scanout flushes since the process began. */
    std::uint64_t flushes {};
    /* The longest time in nanoseconds between two flushes since the last
     * take, or from the last flush to the moment of the take when that is
     * longer: a guest that stopped flushing shows the time it has been
     * silent. 0 before the guest's first flush. */
    std::uint64_t longestGapNs {};
    /* Physical presentations are separate from scanout flushes. Counters
     * are cumulative, the maximum covers just the interval being read. */
    std::uint64_t shown {};
    std::uint64_t shownGapNs {};
    std::uint64_t atLeast20Ms {};
    std::uint64_t atLeast50Ms {};
};

namespace detail {
inline std::atomic<std::uint64_t> frameFlushes {0};
/* The clock reading of the last flush; 0 for none. */
inline std::atomic<std::uint64_t> frameLastFlushTicks {0};
inline std::atomic<std::uint64_t> frameLongestGapTicks {0};
inline std::atomic<std::uint64_t> screenSession {0};
inline std::atomic<double> screenLastTime {0};
inline std::atomic<std::uint64_t> screenShown {0};
inline std::atomic<std::uint64_t> screenLongestGapNs {0};
inline std::atomic<std::uint64_t> screenAtLeast20Ms {0};
inline std::atomic<std::uint64_t> screenAtLeast50Ms {0};
} // namespace detail

[[nodiscard]] inline std::uint64_t screenSession() noexcept
{
    return detail::screenSession.load(std::memory_order_acquire);
}

/* The drawable callback may arrive out of order or after a guest restart.
 * A zero time means Metal never put that drawable on screen. Count only
 * advancing timestamps and measure a gap at its second presentation. */
inline void noteScreenPresentation(std::uint64_t session, double time) noexcept
{
    if (session == 0 || session != screenSession() || !(time > 0) ||
        !std::isfinite(time))
        return;
    double last = detail::screenLastTime.load(std::memory_order_relaxed);
    do {
        if (time <= last)
            return;
    } while (!detail::screenLastTime.compare_exchange_weak(
        last, time, std::memory_order_relaxed));
    detail::screenShown.fetch_add(1, std::memory_order_relaxed);
    if (last == 0)
        return;
    const auto gap = static_cast<std::uint64_t>(std::round((time - last) * 1e9));
    if (gap >= 20'000'000)
        detail::screenAtLeast20Ms.fetch_add(1, std::memory_order_relaxed);
    if (gap >= 50'000'000)
        detail::screenAtLeast50Ms.fetch_add(1, std::memory_order_relaxed);
    auto longest = detail::screenLongestGapNs.load(std::memory_order_relaxed);
    while (gap > longest && !detail::screenLongestGapNs.compare_exchange_weak(
                                longest, gap, std::memory_order_relaxed)) {
    }
}

/* The host's clock, in mach ticks: what the flush path reads. */
[[nodiscard]] inline std::uint64_t frameClockTicks() noexcept
{
    return mach_absolute_time();
}

/* Nanoseconds in a mach tick, as a ratio. */
[[nodiscard]] inline mach_timebase_info_data_t frameTimebase() noexcept
{
    static const mach_timebase_info_data_t base = [] {
        mach_timebase_info_data_t value {};
        (void)mach_timebase_info(&value);
        if (value.numer == 0 || value.denom == 0)
            value = {1, 1};
        return value;
    }();
    return base;
}

[[nodiscard]] inline std::uint64_t frameTicksToNs(
    std::uint64_t ticks) noexcept
{
    const auto base = frameTimebase();
    return ticks * base.numer / base.denom;
}

[[nodiscard]] inline std::uint64_t frameNsToTicks(std::uint64_t ns) noexcept
{
    const auto base = frameTimebase();
    return ns * base.denom / base.numer;
}

/* A flush at `nowTicks` on frameClockTicks()'s clock. */
inline void noteScanoutFlushAt(std::uint64_t nowTicks) noexcept
{
    detail::frameFlushes.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t before =
        detail::frameLastFlushTicks.load(std::memory_order_relaxed);
    detail::frameLastFlushTicks.store(nowTicks, std::memory_order_relaxed);
    if (before == 0 || nowTicks <= before)
        return;
    const std::uint64_t gap = nowTicks - before;
    std::uint64_t longest =
        detail::frameLongestGapTicks.load(std::memory_order_relaxed);
    while (gap > longest &&
        !detail::frameLongestGapTicks.compare_exchange_weak(
            longest, gap, std::memory_order_relaxed)) {
    }
}

inline void noteScanoutFlush() noexcept
{
    noteScanoutFlushAt(frameClockTicks());
}

/* The figures at `nowTicks`; the longest gap starts again from here. The
 * session record's checkpoint is the one reader. */
[[nodiscard]] inline FrameFigures takeFrameFigures(
    std::uint64_t nowTicks) noexcept
{
    FrameFigures figures;
    figures.flushes = detail::frameFlushes.load(std::memory_order_relaxed);
    std::uint64_t longest =
        detail::frameLongestGapTicks.exchange(0, std::memory_order_relaxed);
    const std::uint64_t last =
        detail::frameLastFlushTicks.load(std::memory_order_relaxed);
    if (last != 0 && nowTicks > last && nowTicks - last > longest)
        longest = nowTicks - last;
    figures.longestGapNs = frameTicksToNs(longest);
    figures.shown = detail::screenShown.load(std::memory_order_relaxed);
    figures.shownGapNs =
        detail::screenLongestGapNs.exchange(0, std::memory_order_relaxed);
    figures.atLeast20Ms = detail::screenAtLeast20Ms.load(std::memory_order_relaxed);
    figures.atLeast50Ms = detail::screenAtLeast50Ms.load(std::memory_order_relaxed);
    return figures;
}

/* A guest begins: its first flush has no gap behind it, and what the gap
 * measured so far is dropped. */
inline void forgetFrameGaps() noexcept
{
    detail::frameLastFlushTicks.store(0, std::memory_order_relaxed);
    detail::frameLongestGapTicks.store(0, std::memory_order_relaxed);
    detail::screenLastTime.store(0, std::memory_order_relaxed);
    detail::screenLongestGapNs.store(0, std::memory_order_relaxed);
    detail::screenSession.fetch_add(1, std::memory_order_release);
}

} // namespace uml::platform
