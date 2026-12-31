#version 450
layout(set = 2, binding = 0) uniform sampler2D image;
layout(set = 3, binding = 0) uniform State {
    ivec4 flags;       // bits below, texture function, alpha test function, color test function
    ivec4 alpha_test;  // reference, mask
    ivec4 color_ref;
    ivec4 color_mask;
    vec4 env;
    vec4 fog_color;
    vec4 source_scale;
};
layout(location = 0) in vec3 v_uvq;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec3 v_specular;
layout(location = 3) in float v_fog;
layout(location = 4) flat in vec4 v_bounds;
layout(location = 0) out vec4 result;

const int TEXTURE = 1, TEXTURE_ALPHA = 2, DOUBLE = 4, ALPHA_TEST = 8, COLOR_TEST = 16, FOG = 32, DOUBLE_ALPHA = 64;

bool passes(int func, int value, int ref) {
    switch (func) {
        case 0: return false;
        case 1: return true;
        case 2: return value == ref;
        case 3: return value != ref;
        case 4: return value < ref;
        case 5: return value <= ref;
        case 6: return value > ref;
        default: return value >= ref;
    }
}

void main() {
    int f = flags.x;
    vec4 c = v_color;
    if ((f & TEXTURE) != 0) {
        vec4 t = texture(image, clamp(v_uvq.xy / v_uvq.z, v_bounds.xy, v_bounds.zw));
        bool use_alpha = (f & TEXTURE_ALPHA) != 0;
        switch (flags.y) {
            case 0: c.rgb *= t.rgb; break;
            case 1: c.rgb = use_alpha ? mix(c.rgb, t.rgb, t.a) : t.rgb; break;
            case 2: c.rgb = mix(c.rgb, env.rgb, t.rgb); break;
            case 3: c.rgb = t.rgb; break;
            default: c.rgb += t.rgb; break;
        }
        // Decal keeps the vertex alpha, replace takes the texture's, everything else multiplies.
        if (use_alpha && flags.y != 1) c.a = flags.y == 3 ? t.a : c.a * t.a;
        if ((f & DOUBLE) != 0) c.rgb *= 2.0;
    }
    c = clamp(c, 0.0, 1.0);
    if ((f & ALPHA_TEST) != 0 && !passes(flags.z, int(c.a * 255.0 + 0.5) & alpha_test.y, alpha_test.x & alpha_test.y)) discard;
    c.rgb = min(c.rgb + v_specular, 1.0);
    if ((f & COLOR_TEST) != 0) {
        ivec3 value = ivec3(c.rgb * 255.0 + 0.5) & color_mask.rgb;
        bool same = value == (color_ref.rgb & color_mask.rgb);
        if (flags.w == 0 || (flags.w == 2 && !same) || (flags.w == 3 && same)) discard;
    }
    if ((f & FOG) != 0) c.rgb = mix(fog_color.rgb, c.rgb, clamp(v_fog, 0.0, 1.0));
    if ((f & DOUBLE_ALPHA) != 0) c.a = min(c.a * 2.0, 1.0);
    c.rgb *= source_scale.rgb;
    result = c;
}
