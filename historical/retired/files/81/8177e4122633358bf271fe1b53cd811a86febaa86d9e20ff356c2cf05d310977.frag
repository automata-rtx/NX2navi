#version 450
#extension GL_EXT_nonuniform_qualifier : require
layout(location=0) in vec2 uv;
layout(location=0) out vec4 rgba;
layout(set=2, binding=2) uniform texture2D images[32768];
layout(set=2, binding=16) uniform sampler samplers[4096];
void main() {
    uint index = uint(uv.x * 100.0);
    rgba = texture(sampler2D(images[nonuniformEXT(index)], samplers[nonuniformEXT(index)]), uv);
}
