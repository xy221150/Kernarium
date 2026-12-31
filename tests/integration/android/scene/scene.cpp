// SPDX-License-Identifier: Apache-2.0
#include "scene.hpp"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace scene {
namespace {

std::atomic<bool> cancelled{};
constexpr char tag[] = "AndariumScene";

void paint(Pixels& pixels, unsigned generation) {
    constexpr std::uint32_t colours[] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xff00ffff};
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            unsigned colour = ((x / (side / 8)) ^ (y / (side / 8))) + generation;
            if (y < side * 20 / 256) {
                // Four palette samples and four base-four digits distinguish
                // every upload, including an image stale by four seconds.
                const unsigned tile = x / (side / 8);
                colour = tile < 4 ? tile + generation : generation >> (2 * (tile - 4));
            }
            pixels[y * side + x] = colours[colour % 4];
        }
    }
}

void measure(Renderer& renderer, const char* token) {
    using namespace std::chrono;
    // The large texture alone exceeds the render thread's stack.
    auto tiles = std::make_unique_for_overwrite<Pixels>();
    std::vector<int> samples;
    samples.reserve(16384);
    int previous = -1;
    const auto warmup = steady_clock::now();
    auto last = warmup;
    auto start = warmup;
    microseconds recorded{};
    bool timed = false;
    while (!cancelled.load() && last - warmup < seconds(60)) {
        if (!timed && last - warmup >= seconds(3)) {
            __android_log_print(ANDROID_LOG_INFO, tag, "%s start", token);
            start = last = steady_clock::now();
            previous = -1;
            timed = true;
        }
        const auto elapsed = last - (timed ? start : warmup);
        const int generation = duration_cast<seconds>(elapsed).count();
        const bool upload = generation != previous;
        if (upload)
            paint(*tiles, generation);
        renderer.draw(duration<float>(elapsed).count(), upload ? tiles.get() : nullptr);
        previous = generation;
        const auto now = steady_clock::now();
        if (timed) {
            const auto end = duration_cast<microseconds>(now - start);
            const auto us = (end - recorded).count();
            recorded = end;
            require(
                us > 0 && us <= 60000000 && samples.size() < samples.capacity(), "timing range");
            // A negative duration marks the frame that replaced the texture.
            samples.push_back(static_cast<int>(upload ? -us : us));
            if (now - start >= seconds(35)) {
                // Keep formatting and log writes out of the timed interval.
                for (std::size_t i = 0; i < samples.size();) {
                    const auto first = i;
                    std::string row;
                    for (; i < samples.size() && i < first + 96; ++i)
                        row += " " + std::to_string(samples[i]);
                    __android_log_print(
                        ANDROID_LOG_INFO, tag, "%s samples %zu%s", token, first, row.c_str());
                }
                __android_log_print(
                    ANDROID_LOG_INFO, tag, "%s done %zu %d", token, samples.size(), previous);
                return;
            }
        }
        last = now;
    }
    throw std::runtime_error("interrupted");
}

} // namespace
} // namespace scene

extern "C" JNIEXPORT void JNICALL Java_org_example_andarium_scene_SceneActivity_render(
    JNIEnv* env, jclass, jobject surface, jboolean use_vk, jstring id, jint windows) {
    const char* token = env->GetStringUTFChars(id, nullptr);
    if (!token)
        return;
    auto* window = ANativeWindow_fromSurface(env, surface);
    try {
        scene::require(window != nullptr, "surface");
        auto renderer = use_vk ? scene::vulkan(window) : scene::gles(window);
        // Independent time series on one live renderer keep storage bounded.
        for (int i = 0; i < windows; ++i) {
            std::string label(token);
            if (windows > 1)
                label += "-" + std::to_string(i);
            scene::measure(*renderer, label.c_str());
        }
    } catch (const std::exception& e) {
        __android_log_print(ANDROID_LOG_ERROR, scene::tag, "%s error %s", token, e.what());
    }
    if (window)
        ANativeWindow_release(window);
    env->ReleaseStringUTFChars(id, token);
}

extern "C" JNIEXPORT void JNICALL Java_org_example_andarium_scene_SceneActivity_cancel(
    JNIEnv*, jclass) {
    scene::cancelled.store(true);
}
