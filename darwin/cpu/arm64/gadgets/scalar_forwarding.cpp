// SPDX-License-Identifier: GPL-2.0-or-later
#include "scalar_forwarding.hpp"
#include "same_base.hpp"

#include "../layout/assembly_offsets.h"
#include <unordered_map>

namespace uml::cpu::arm64::gadgets {
namespace {
class ContractIndex final {
    struct Entry final {
        const ScalarContract* contract;
        const same_base::Row* transfer;
        bool vector;
    };

public:
    ContractIndex() {
        entries_.reserve(scalar_contracts().size() + vector_contracts().size());
        for (const auto& entry : scalar_contracts())
            entries_.emplace(entry.entries[0], Entry{&entry, nullptr, false});
        for (const auto& entry : vector_contracts())
            entries_.emplace(entry.entries[0], Entry{&entry, nullptr, true});
        for (auto* row = same_base::uml_arm64_gadget_same_base_rows;
            row != same_base::uml_arm64_gadget_same_base_rows_end; ++row)
            entries_.at(row->established).transfer = row;
    }

    ForwardingAccess access(std::span<const std::uintptr_t> words) const {
        if (words.empty())
            return {};
        const auto found = entries_.find(words[0]);
        if (found == entries_.end() || words.size() != 1U + found->second.contract->operand_words)
            return {};
        const auto decode = [operand = words.size() > 1 ? words[1] : 0](std::uint16_t field) {
            if (field == scalar_no_register)
                return scalar_no_register;
            if ((field & 0x8000U) != 0)
                return static_cast<std::uint16_t>(field & 0x7fffU);
            if ((field & 0x4000U) != 0)
                return static_cast<std::uint16_t>(
                    UML_GADGET_CPU_V0 + (((operand >> (field & 63U)) & 31U) << 4));
            const auto shift = field & 63U, width = (field >> 6) & 63U;
            return static_cast<std::uint16_t>(
                ((operand >> shift) & ((std::uint64_t{1} << width) - 1)) << ((field >> 12) & 3U));
        };
        const auto& [contract, transfer, vector] = found->second;
        return {{contract, decode(contract->destination),
                    {decode(contract->sources[0]), decode(contract->sources[1]),
                        decode(contract->sources[2])}},
            transfer, vector};
    }

private:
    std::unordered_map<std::uintptr_t, Entry> entries_;
};
} // namespace

extern "C" const ScalarContract uml_arm64_scalar_contract_begin[];
extern "C" const ScalarContract uml_arm64_scalar_contract_end[];

std::span<const ScalarContract> scalar_contracts() noexcept {
    const auto bytes = reinterpret_cast<std::uintptr_t>(uml_arm64_scalar_contract_end) -
        reinterpret_cast<std::uintptr_t>(uml_arm64_scalar_contract_begin);
    return {uml_arm64_scalar_contract_begin, bytes / sizeof(ScalarContract)};
}

/* Never destroyed, under the exit contract in docs/architecture.md: carriers
 * translate with it until their process ends, and a host application can call
 * exit() while they still run. */
ForwardingAccess forwarding_access(std::span<const std::uintptr_t> words) {
    [[clang::no_destroy]] static const ContractIndex index;
    return index.access(words);
}

ScalarAccess scalar_access(std::span<const std::uintptr_t> words) {
    const auto result = forwarding_access(words);
    return result.vector ? ScalarAccess{} : result.access;
}

extern "C" const ScalarContract uml_arm64_vector_contract_begin[];
extern "C" const ScalarContract uml_arm64_vector_contract_end[];
std::span<const ScalarContract> vector_contracts() noexcept {
    const auto bytes = reinterpret_cast<std::uintptr_t>(uml_arm64_vector_contract_end) -
        reinterpret_cast<std::uintptr_t>(uml_arm64_vector_contract_begin);
    return {uml_arm64_vector_contract_begin, bytes / sizeof(ScalarContract)};
}

ScalarAccess vector_access(std::span<const std::uintptr_t> words) {
    const auto result = forwarding_access(words);
    return result.vector ? result.access : ScalarAccess{};
}
} // namespace uml::cpu::arm64::gadgets
