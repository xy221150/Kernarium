// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <android/native_window.h>

#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>

namespace scene {

#ifdef ANDARIUM_SCENE_LARGE_TEXTURE
inline constexpr int side = 2048;
#else
inline constexpr int side = 256;
#endif
inline constexpr int instances = 98;
using Pixels = std::array<std::uint32_t, side * side>;

inline void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct Renderer {
    virtual ~Renderer() = default;
    virtual void draw(float seconds, const Pixels* upload) = 0;
};

std::unique_ptr<Renderer> gles(ANativeWindow* window);
std::unique_ptr<Renderer> vulkan(ANativeWindow* window);

} // namespace scene
