#version 450
layout(set = 2, binding = 0) uniform sampler2D depth;
layout(set = 3, binding = 0) uniform Where { ivec4 where; };  // x, y in host pixels, scale
layout(location = 0) out float result;
void main() {
    result = texelFetch(depth, where.xy + ivec2(gl_FragCoord.xy) * where.z, 0).r;
}
