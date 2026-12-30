// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace uml::gpu {

/* Only the optional drawable statistics use this. One interval belongs to
 * the window that receives its second frame, even across an idle window.
 * Keep the cumulative counters and the histogram on the same boundary. */
class OnscreenIntervals final {
public:
    struct Window {
        std::uint64_t shown{};
        std::uint64_t missed{};
        std::uint64_t frames{};
        std::array<std::uint64_t, 5> gaps{};
        std::uint64_t atLeast100Ms{};
        double longest{};
    };

    void note(double time) noexcept {
        std::lock_guard lock(mutex_);
        if (!(time > 0.0) || !std::isfinite(time)) {
            ++missed_;
            return;
        }
        ++shown_;
        ++window_.frames;
        /* An out-of-order callback has no measurable gap. Leave the
         * histogram short so the consumer can reject that window. */
        if (time <= last_)
            return;
        if (last_ > 0.0) {
            /* Subtracting two uptime readings can put an exact threshold
             * just below it. Use the nearest nanosecond for every bin. */
            const double gapNs = std::round((time - last_) * 1e9);
            const unsigned bin = gapNs < 10'000'000 ? 0
                : gapNs < 14'000'000                ? 1
                : gapNs < 20'000'000                ? 2
                : gapNs < 50'000'000                ? 3
                                                    : 4;
            ++window_.gaps[bin];
            window_.atLeast100Ms += gapNs >= 100'000'000;
            window_.longest = std::max(window_.longest, gapNs / 1e9);
        }
        last_ = time;
    }

    [[nodiscard]] Window take() noexcept {
        std::lock_guard lock(mutex_);
        auto result = window_;
        result.shown = shown_;
        result.missed = missed_;
        window_ = {};
        return result;
    }

private:
    std::mutex mutex_;
    Window window_;
    std::uint64_t shown_{};
    std::uint64_t missed_{};
    double last_{};
};

} // namespace uml::gpu
