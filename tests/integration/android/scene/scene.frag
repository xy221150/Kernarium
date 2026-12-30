// SPDX-License-Identifier: Apache-2.0
precision highp float;
#ifdef VULKAN
layout(set=0, binding=0) uniform sampler2D tiles;
layout(location=0) in vec2 uv;
layout(location=1) in float light;
#else
uniform sampler2D tiles;
in vec2 uv;
in float light;
#endif
layout(location=0) out vec4 colour;

void main() {
    colour = vec4(texture(tiles, uv).rgb * light, 1.0);
}
