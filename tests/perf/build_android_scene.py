#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the test-only arm64 scene with a local Android SDK, NDK and JDK 17."""

from __future__ import annotations

import argparse
import hashlib
import os
import platform
import subprocess
import tempfile
import zipfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "integration/android/scene"


def run(*args: str | Path) -> None:
    subprocess.run(args, check=True, timeout=120)


def shaders(work: Path, tools: Path) -> None:
    with (work / "shaders.hpp").open("w") as header:
        for stage in ("vert", "frag"):
            source = (SOURCE / f"scene.{stage}").read_text()
            glsl = work / f"scene.{stage}"
            glsl.write_text("#version 450\n" + source)
            binary = work / f"{stage}.spv"
            run(tools / "glslc", "--target-env=vulkan1.0", glsl, "-o", binary)
            run(tools / "spirv-val", "--target-env", "vulkan1.0", binary)
            code = binary.read_bytes()
            words = (
                str(int.from_bytes(code[i : i + 4], "little")) + "u" for i in range(0, len(code), 4)
            )
            header.write(f"constexpr unsigned {stage}_vk[] = {{{','.join(words)}}};\n")
            header.write(f'constexpr char {stage}_gl[] = R"gl(#version 300 es\n{source})gl";\n')


def build(out: Path, sdk: Path, ndk: Path, work: Path, large_texture: bool) -> None:
    host = {"Darwin": "darwin-x86_64", "Linux": "linux-x86_64"}[platform.system()]
    tools = sdk / "build-tools/35.0.0"
    jar = sdk / "platforms/android-35/android.jar"
    compiler = ndk / "toolchains/llvm/prebuilt" / host / "bin/aarch64-linux-android31-clang++"
    shaders(work, ndk / "shader-tools" / host)
    library = work / "libscene.so"
    run(
        compiler,
        "-std=c++20",
        *(["-DANDARIUM_SCENE_LARGE_TEXTURE"] if large_texture else []),
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-static-libstdc++",
        "-shared",
        "-fPIC",
        "-Wl,-z,defs",
        "-Wl,-z,max-page-size=16384",
        "-I",
        work,
        SOURCE / "scene.cpp",
        SOURCE / "gles.cpp",
        SOURCE / "vulkan.cpp",
        "-lEGL",
        "-lGLESv3",
        "-lvulkan",
        "-landroid",
        "-llog",
        "-o",
        library,
    )
    run("javac", "--release", "11", "-cp", jar, "-d", work, SOURCE / "SceneActivity.java")
    run(tools / "d8", "--lib", jar, "--min-api", "31", "--output", work, *work.rglob("*.class"))
    unsigned = work / "unsigned.apk"
    run(
        tools / "aapt2",
        "link",
        "--manifest",
        SOURCE / "AndroidManifest.xml",
        "-I",
        jar,
        "--min-sdk-version",
        "31",
        "--target-sdk-version",
        "35",
        "-o",
        unsigned,
    )
    with zipfile.ZipFile(unsigned, "a", compression=zipfile.ZIP_DEFLATED) as apk:
        apk.write(work / "classes.dex", "classes.dex")
        apk.write(library, "lib/arm64-v8a/libscene.so")
    aligned = work / "aligned.apk"
    run(tools / "zipalign", "4", unsigned, aligned)
    # A disposable local test key lets adb replace an earlier build of this
    # probe. No application signing identity or image key is involved.
    key = out / "scene-test.p12"
    if not key.exists():
        run(
            "keytool",
            "-genkeypair",
            "-keystore",
            key,
            "-storepass",
            "android",
            "-alias",
            "scene",
            "-keyalg",
            "RSA",
            "-dname",
            "CN=Local Scene Test",
            "-validity",
            "3650",
        )
    signed = work / ("AndariumSceneLarge.apk" if large_texture else "AndariumScene.apk")
    run(
        tools / "apksigner",
        "sign",
        "--ks",
        key,
        "--ks-pass",
        "pass:android",
        "--out",
        signed,
        aligned,
    )
    run(tools / "apksigner", "verify", signed)
    print(f"{hashlib.sha256(signed.read_bytes()).hexdigest()}  {signed.name}")
    signed.replace(out / signed.name)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--large-texture", action="store_true", help="upload 16 MiB per update")
    parser.add_argument("--sdk", type=Path, default=os.environ.get("ANDROID_HOME"))
    parser.add_argument("--ndk", type=Path, default=os.environ.get("ANDROID_NDK_HOME"))
    args = parser.parse_args()
    if not args.sdk:
        parser.error("supply ANDROID_HOME or --sdk")
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out) as folder:
        build(
            args.out,
            args.sdk,
            args.ndk or args.sdk / "ndk/28.2.13676358",
            Path(folder),
            args.large_texture,
        )


if __name__ == "__main__":
    main()
