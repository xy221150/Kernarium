// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_fixups.hpp"

namespace uml::cpu::arm64::jit::v2 {

namespace {

/* Each displacement is a signed byte count. Bias it by half the
 * addressable span and test the range and alignment together. Branches
 * require the low two bits to be zero. ADR encodes them in bits 30:29. */
struct Encoding final {
    std::uint32_t bias;
    std::uint32_t displacement_mask;
    std::uint32_t instruction_mask;
    unsigned shift;
};

[[nodiscard]] constexpr Encoding encoding(
    unsigned bits, unsigned shift, bool address = false) noexcept {
    const auto bias = 1U << (bits - 1U);
    const auto mask = (1U << bits) - (address ? 1U : 4U);
    return {bias, mask, ((mask >> 2U) << shift) | (address ? 3U << 29U : 0U), shift};
}

/* Indexed by FixupKind. The widths include the two low byte bits. */
static_assert(static_cast<unsigned>(FixupKind::branch26) == 0 &&
    static_cast<unsigned>(FixupKind::condition19) == 1 &&
    static_cast<unsigned>(FixupKind::test14) == 2 &&
    static_cast<unsigned>(FixupKind::address21) == 3);
constexpr std::array encodings{
    encoding(28, 0), // B, BL
    encoding(21, 5), // B.cond, CBZ, CBNZ
    encoding(16, 5), // TBZ, TBNZ
    encoding(21, 5, true), // ADR
};

[[nodiscard]] constexpr std::uint32_t patched(
    FixupKind kind, std::uint32_t word, std::int64_t displacement) noexcept {
    const auto& field = encodings[static_cast<std::size_t>(kind)];
    const auto bits = static_cast<std::uint32_t>(displacement) & field.displacement_mask;
    return (word & ~field.instruction_mask) | ((bits >> 2U) << field.shift) | ((bits & 3U) << 29U);
}

} // namespace

bool fixup_reaches(FixupKind kind, std::int64_t displacement) noexcept {
    const auto index = static_cast<std::size_t>(kind);
    if (index >= encodings.size())
        return false;
    const auto& field = encodings[index];
    const auto biased = static_cast<std::uint64_t>(displacement) + field.bias;
    return (biased & ~std::uint64_t{field.displacement_mask}) == 0;
}

bool FixupTable::add(Fixup fixup) noexcept {
    if (count_ == fixups_.size())
        return false;
    fixups_[count_++] = fixup;
    return true;
}

bool FixupTable::resolve(
    std::span<std::uint32_t> words, std::uint64_t code, std::uint64_t thunk) const noexcept {
    const auto thunk_offset = thunk - code;
    const auto distance = [&](const Fixup& fixup) {
        const auto target =
            fixup.external ? thunk_offset + fixup.target : std::uint64_t{fixup.target} * 4U;
        return static_cast<std::int64_t>(target - std::uint64_t{fixup.word} * 4U);
    };
    for (const auto& fixup : fixups()) {
        if (fixup.word >= words.size() || (!fixup.external && fixup.target >= words.size()) ||
            !fixup_reaches(fixup.kind, distance(fixup)))
            return false;
    }
    for (const auto& fixup : fixups()) {
        auto& word = words[fixup.word];
        word = patched(fixup.kind, word, distance(fixup));
    }
    return true;
}

} // namespace uml::cpu::arm64::jit::v2
