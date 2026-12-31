// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace uml::platform {

/* JIT cache pressure for a reader that must not wait on an executor. The
 * session record's checkpoint (runtime/session_record.hpp) writes the
 * session's deltas. An AArch32 executor with a full direct-link table stores
 * later blocks without a record. Each warm jump to one goes through the
 * dispatcher. The executor counts these entries and recycles its cache past
 * a threshold (cpu/arm64/jit/README.md). The runtime and the JIT share the
 * same copy of the counters in their image. */
struct JitLinkFigures final {
    /* Warm entries into blocks without a record since the process began. An
     * executor adds them in batches and when its cache is cleared, so the
     * total is at most a batch per executor behind. */
    std::uint64_t unlinkedHits{};
    /* Caches recycled because of them. */
    std::uint64_t recycles{};
    /* Whole A64 caches recycled for capacity in the arena or a v2 table. */
    std::uint64_t a64CapacityRecycles{};
};

namespace detail {
inline std::atomic<std::uint64_t> jitUnlinkedHits{0};
inline std::atomic<std::uint64_t> jitLinkRecycles{0};
inline std::atomic<std::uint64_t> jitA64CapacityRecycles{0};
} // namespace detail

inline void noteJitUnlinkedHits(std::uint64_t count) noexcept {
    detail::jitUnlinkedHits.fetch_add(count, std::memory_order_relaxed);
}

inline void noteJitLinkRecycle() noexcept {
    detail::jitLinkRecycles.fetch_add(1, std::memory_order_relaxed);
}

inline void noteJitA64CapacityRecycle() noexcept {
    detail::jitA64CapacityRecycles.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline JitLinkFigures jitLinkFigures() noexcept {
    return {detail::jitUnlinkedHits.load(std::memory_order_relaxed),
        detail::jitLinkRecycles.load(std::memory_order_relaxed),
        detail::jitA64CapacityRecycles.load(std::memory_order_relaxed)};
}

} // namespace uml::platform
