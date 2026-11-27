#version 450
layout(set = 0, binding = 1, std140) uniform Source {
    uvec4 packedWords[4096];
} source;
layout(location = 0) flat out vec4 color;

const vec2 corners[6] = vec2[6](
    vec2(0, 0), vec2(1, 0), vec2(0, 1),
    vec2(0, 1), vec2(1, 0), vec2(1, 1)
);

void main() {
    uint word = uint(gl_InstanceIndex);
    uvec2 pixel = uvec2(word & 127u, word >> 7u);
    vec2 sampleCorner = vec2(pixel) + corners[gl_VertexIndex];
    gl_Position = vec4(sampleCorner * vec2(1.0 / 64.0, -1.0 / 64.0) + vec2(-1.0, 1.0), 0.0, 1.0);
    uint rgba = source.packedWords[word >> 2u][word & 3u];
    color = unpackUnorm4x8(rgba);
}

