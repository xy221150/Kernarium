// SPDX-License-Identifier: Apache-2.0
// One draw, far to near. The last quad is a colour reference for readback.
#ifdef VULKAN
layout(push_constant) uniform State { float seconds; };
#define VERTEX gl_VertexIndex
#define INSTANCE gl_InstanceIndex
layout(location=0) out vec2 uv;
layout(location=1) out float light;
#else
uniform float seconds;
#define VERTEX gl_VertexID
#define INSTANCE gl_InstanceID
out vec2 uv;
out float light;
#endif
void main() {
    const vec2 quad[6] = vec2[6](vec2(0,0), vec2(0,1), vec2(1,0),
                                 vec2(1,0), vec2(0,1), vec2(1,1));
    vec2 corner = quad[VERTEX];
    int i = INSTANCE;
    uv = corner;
    light = 1.0;
    vec2 position;
    if (i == 0) {
        position = corner * 2.0 - 1.0;
        uv = corner * vec2(6,12) + vec2(0, seconds * 0.6);
        light = 0.22;
    } else if (i == 97) {
        position = (corner - 0.5) * vec2(1.6,0.16);
        uv = vec2(corner.x,0.03);
    } else {
        float travel = seconds * 4.0;
        float lane = (i % 2 == 0) ? 1.0 : -1.0;
        float z = 1.05 + float((96 - i) / 2) - fract(travel);
        float index = floor(travel) + float((96 - i) / 2);
        float sway = sin(seconds * 2.0 + z * 0.12);
        position = vec2(2.5 * lane + sway + (corner.x - 0.5) * 2.1,
                        (corner.y - 0.45) * (2.2 + sin(index))) / z;
        uv = vec2(corner.x,0.1 + corner.y * 0.9);
        light = 1.0 / (1.0 + z * 0.07);
    }
#ifdef VULKAN
    position.y = -position.y;
#endif
    gl_Position = vec4(position,0,1);
}
