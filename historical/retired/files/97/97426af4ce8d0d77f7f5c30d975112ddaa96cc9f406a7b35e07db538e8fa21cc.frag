#version 450
layout(location=0) in vec3 uv;
layout(location=0) out vec4 rgba;
layout(set=2, binding=2) uniform texture2D images[32768];
layout(set=2, binding=6) uniform textureCube cubes[32768];
layout(set=2, binding=16) uniform sampler samplers[4096];
void main() {
    rgba = texture(sampler2D(images[63], samplers[7]), uv.xy) +
        texture(samplerCube(cubes[63], samplers[8]), uv);
}
