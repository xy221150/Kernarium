// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <dlfcn.h>
#import <objc/runtime.h>

namespace uml::gpu::testing {

/* Metal may call its own computeCommandEncoder for a barrier inside
 * endEncoding. Count and inject failures only at the API boundary. Keep
 * counting if either address cannot be resolved. */
[[nodiscard]] inline bool internalMetalCall(const void* caller, IMP implementation) noexcept {
    Dl_info origin{}, method{};
    return dladdr(caller, &origin) != 0 &&
        dladdr(reinterpret_cast<const void*>(implementation), &method) != 0 &&
        origin.dli_fbase == method.dli_fbase;
}

} // namespace uml::gpu::testing
