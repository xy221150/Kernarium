// SPDX-License-Identifier: GPL-2.0-or-later

#include "jit_executor_internal.hpp"
#include "v2/v2_links.hpp"

#include "v2/v2_runtime.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/aarch32/guest_validation.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <span>

namespace uml::cpu::arm64 {

[[nodiscard]] JitCacheValidationResult JitExecutor::Implementation::validate_stale_block(
    const CompiledBlock& block, std::uint64_t changes, StaticGuestMemory& memory,
    V2FetchWindow* window) {
  /* The saved units are the block's guest words, or for T32 its halfwords,
   * read where the key says they lie (aarch32/guest_key.hpp). */
    const auto isa = aarch32::key_isa(block.key);
    const std::size_t unit_limit =
        isa == aarch32::GuestIsa::t32 ? 2 * maximum_block_instructions : maximum_block_instructions;
    if (block.instruction_count == 0 || block.instruction_count > maximum_block_instructions ||
        block.saved_units == 0 || block.saved_units > unit_limit ||
        block.saved_guest_words == nullptr)
        return JitCacheValidationResult::mismatch;

  /*
   * This runs on every stale hit in production builds, so it fetches
   * page-bounded runs and compares each run once, with the page-splitting
   * loop fetch_guest_units() (aarch32/guest_fetch.hpp) uses for a window.
   *
   * Validation reports mismatch at the first differing word, and fault only
   * for an unreadable word it reaches before any mismatch. A failed bulk fetch
   * cannot tell which of those applies, so a failed run falls back to the
   * word-at-a-time path over that run rather than reporting either outcome
   * for the whole span.
   */
    constexpr std::uint64_t guest_page_size = DARWIN_UML_GUEST_PAGE_SIZE;
    GuestWordBuffer local;
    const auto scratch = std::as_writable_bytes(std::span{window ? window->words : local});
    std::size_t prefix_bytes = 0;
    const auto result = aarch32::validate_guest_units(
        block.key, block.saved_units, reinterpret_cast<const std::byte*>(block.saved_guest_words),
        scratch, guest_page_size,
        [&](std::uint64_t address, std::span<std::byte> bytes) {
            if (!memory.fetch(address, bytes))
                return false;
            /* Per-word fallback reads into its own temporary. Only contiguous
             * successful runs in the caller's buffer can seed a new scan. */
            if (bytes.data() == scratch.data() + prefix_bytes)
                prefix_bytes += bytes.size();
            return true;
        },
        true);
    if (result == aarch32::GuestValidation::fault)
        return JitCacheValidationResult::fault;
    const bool mismatch = result == aarch32::GuestValidation::mismatch;
    if (mismatch && window == nullptr)
        return JitCacheValidationResult::mismatch;

  /*
   * The exact-byte proof is useful only for the sequence whose transition
   * caused this lookup. A concurrent code publication after the first
   * sequence snapshot must leave the old link inactive and retry through
   * the normal miss path.
   */
    const auto current = darwin_uml_static_vm_execution_context_sequences(execution_context_);
    if (current.execution_interrupt != 0 || current.mapping_changes != mapping_changes_ ||
        current.code_changes != changes)
        return mismatch ? JitCacheValidationResult::mismatch
                        : JitCacheValidationResult::sequence_race;
    if (window != nullptr)
        window->available = prefix_bytes / sizeof(std::uint32_t);
    return mismatch ? JitCacheValidationResult::mismatch : JitCacheValidationResult::hit;
}

[[nodiscard]] bool JitExecutor::Implementation::holds_saved_words(
    const CompiledBlock& block, std::span<const std::byte> fetched) noexcept {
    return block.saved_guest_words != nullptr &&
        std::memcmp(block.saved_guest_words, fetched.data(), fetched.size()) == 0;
}

[[nodiscard]] CompiledBlock* JitExecutor::Implementation::find(unsigned long generation,
    std::uint64_t changes, std::uint64_t key, StaticGuestMemory& memory, V2FetchWindow* window) {
    const auto set_index = cache_index(generation, key, geometry_.cache_sets);
    auto& set = (*block_cache_)[set_index];
    CompiledBlock* stale{};
    for (auto& block : set.ways) {
    /* Most other ways belong to the same address space and code
     * sequence. Reject them on their translation key alone. */
        if (block.key != key || block.generation != generation || block.function == nullptr)
            continue;
        if (block.code_changes == changes) {
            block.stamp = ++stamp_;
            activate_link(block);
            return &block;
        }
        if (stale == nullptr || block.stamp > stale->stamp)
            stale = &block;
    }
#if UML_JIT_RUNTIME_DIAGNOSTICS
    if (!reuse_validated_stale_blocks_ || stale == nullptr)
#else
    if (stale == nullptr)
#endif
        return nullptr;

#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.validation_attempts;
#endif
    switch (validate_stale_block(*stale, changes, memory, window)) {
    case JitCacheValidationResult::hit:
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.validation_hits;
#endif
        stale->code_changes = changes;
        stale->stamp = ++stamp_;
        activate_link(*stale);
        return stale;
    case JitCacheValidationResult::mismatch:
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.validation_mismatches;
    /* A block with no saved words mismatches whatever it holds, so only a
     * block that was compared and found changed is a ranged miss. */
        cache_validation_diagnostics_.link_ranged_misses += stale->saved_guest_words != nullptr &&
            stale->link != nullptr && stale->link->allowed_selectors != 0 &&
            stale->link->activation_epoch == link_epoch_;
#endif
        discard_cached_block(*stale);
        break;
    case JitCacheValidationResult::fault:
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.validation_faults;
#endif
        discard_cached_block(*stale);
        break;
    case JitCacheValidationResult::sequence_race:
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.validation_sequence_races;
#endif
        break;
    }
    return nullptr;
}

void JitExecutor::Implementation::discard_cached_block(CompiledBlock& block) noexcept {
  /* The links retain code and their own metadata, never a pointer to the
   * validation copy. T32 saves halfwords packed two to a word. */
    if (block.saved_guest_words != nullptr) {
        const auto words = aarch32::key_isa(block.key) == aarch32::GuestIsa::t32
            ? (block.saved_units + 1U) / 2U
            : block.saved_units;
        const auto offset = static_cast<std::size_t>(block.saved_guest_words - saved_words_.get());
        if (words != 0 && words <= free_saved_words_.size() &&
            offset < std::numeric_limits<std::uint32_t>::max()) {
            auto& head = free_saved_words_[words - 1U];
            saved_words_[offset] = head;
            head = static_cast<std::uint32_t>(offset + 1U);
        }
    }
    block = {};
}

[[nodiscard]] CompiledBlock* JitExecutor::Implementation::replacement(
    unsigned long generation, std::uint64_t changes, std::uint64_t key) {
    const auto set_index = cache_index(generation, key, geometry_.cache_sets);
    auto& set = (*block_cache_)[set_index];
    std::size_t selected_way = 0;
    for (std::size_t way = 0; way < set.ways.size(); ++way) {
    /* Populate a partly full set in search order. */
        if (set.ways[way].function == nullptr) {
            selected_way = way;
            break;
        }
        if (set.ways[way].stamp < set.ways[selected_way].stamp)
            selected_way = way;
    }
    auto* selected = &set.ways[selected_way];
    /* A retired unit can never be entered again. On a full set, keep
     * the live LRU if a newer unit was retired by a code publication.
     * Staleness alone does not imply retirement. */
    if (selected->function != nullptr) {
        for (auto& block : set.ways) {
            if (block.v2 && block.generation == generation && block.code_changes != changes &&
                v2_unit_dead(block)) {
                selected = &block;
                break;
            }
        }
    }
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.cache_replacements += selected->function != nullptr;
#endif
    discard_cached_block(*selected);
    selected->generation = generation;
    selected->code_changes = changes;
    selected->key = key;
    selected->stamp = ++stamp_;
    return selected;
}

CompiledBlock& JitExecutor::Implementation::store_native(unsigned long generation,
    std::uint64_t changes, std::uint64_t key, JitFunction function, std::uintptr_t internal_entry,
    JitBlockLink* target_link, std::span<const JitRelocation> relocations,
    std::size_t direct_link_refusals, std::span<const std::uint32_t> guest_words,
    std::size_t instruction_count, std::size_t units, std::uint64_t memory_write_mask,
    std::uint64_t direct_memory_write_mask, bool accesses_fp_state, bool link_target_safe,
    bool native_fp, bool guest_illegal) {
#if !UML_JIT_RUNTIME_DIAGNOSTICS
    (void)direct_link_refusals;
#endif
    auto& block = *replacement(generation, changes, key);
    std::uint32_t* saved = nullptr;
  /* Use an exact fit first. The untouched tail can then serve a later
   * block of any length without splitting a discarded span. */
    if (!guest_words.empty() && guest_words.size() <= free_saved_words_.size()) {
        auto& head = free_saved_words_[guest_words.size() - 1U];
        if (head != 0) {
            saved = saved_words_.get() + (head - 1U);
            head = *saved;
        }
    }
    if (saved == nullptr && guest_words.size() <= saved_words_capacity_ - saved_words_used_) {
        saved = saved_words_.get() + saved_words_used_;
        saved_words_used_ += guest_words.size();
    }
    if (saved != nullptr) {
        std::copy(guest_words.begin(), guest_words.end(), saved);
        block.saved_guest_words = saved;
    }
#if UML_JIT_RUNTIME_DIAGNOSTICS || UML_JIT_MEASUREMENT
    else {
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.saved_word_shortfalls;
#endif
#if UML_JIT_MEASUREMENT
        ++measurement_.saved_word_shortfalls;
#endif
    }
#endif
    block.function = function;
    block.internal_entry = internal_entry;
    block.link = target_link;
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.target_link_refusals += block.link == nullptr;
    cache_validation_diagnostics_.direct_link_refusals += direct_link_refusals;
    if (links_.size() > cache_validation_diagnostics_.direct_link_table_high_water)
        cache_validation_diagnostics_.direct_link_table_high_water = links_.size();
#endif
    block.instruction_count = instruction_count;
    block.saved_units = static_cast<std::uint8_t>(units);
    block.memory_write_mask = memory_write_mask;
    block.direct_memory_write_mask = direct_memory_write_mask;
    block.accesses_fp_state = accesses_fp_state;
    block.link_target_safe = link_target_safe;
    block.native_fp = native_fp;
    block.guest_illegal = guest_illegal;
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.translations;
#endif
    for (const auto& relocation : relocations)
        if (relocation.kind == JitRelocationKind::direct_link)
            refresh_cached_link_target(relocation.key);
    activate_link(block);
    return block;
}

void JitExecutor::Implementation::clear_cache() noexcept {
#if UML_JIT_MEASUREMENT
    ++measurement_.cache_clears;
    measurement_.link_records_at_clear += links_.size();
#endif
    v2_vectors_warm_ = 0;
    for (auto& set : *block_cache_)
        set = {};
    const auto generation = link_generation_;
    const auto changes = link_code_changes_;
    const auto initialized = link_sequence_initialized_;
    for (auto& context : link_contexts_) {
        link_context_ = &context;
        deactivate_indirect_links();
        discard_links();
    }
    link_contexts_ = {};
    link_context_ = nullptr;
    links_.clear();
    indirect_links_.clear();
    if (indirect_targets_ != nullptr)
        std::fill_n(indirect_targets_.get(), jit_indirect_target_count, JitIndirectTarget{});
    pending_indirect_ = {};
    tracked_store_arena_.reset();
  /* The cold stubs of the cleared units go with them, and the links between
   * them (the arena's code is discarded next, so no patched word is
   * written). */
    if (v2_context_ != nullptr) {
        v2_context_->sites.clear();
        v2_context_->links->reset();
#if UML_JIT_MEASUREMENT
        v2_measure_clear();
#endif
    }
#if UML_JIT_RUNTIME_DIAGNOSTICS
    v2_unit_kinds_.clear();
#endif
    saved_words_used_ = 0;
    free_saved_words_ = {};
    link_generation_ = 0;
    link_code_changes_ = 0;
    ::uml::platform::noteJitUnlinkedHits(unlinked_hits_ % a32_unlinked_hit_batch);
    unlinked_hits_ = 0;
    link_sequence_initialized_ = false;
    if (initialized)
        prepare_links(generation, changes);
}

} // namespace uml::cpu::arm64
