// The PSP's graphics engine: display lists, vertices, lighting and textures. Drawing itself is in gpu.cpp.
#include "gpu.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <numbers>
#include <span>
#include <unordered_map>

namespace circuit {
namespace {

using Mat43 = std::array<float, 12>;
struct Vec3 { float x = 0, y = 0, z = 0; };
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 operator*(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 normalize(Vec3 a) { const float l = std::sqrt(dot(a, a)); return l > 0 ? a * (1 / l) : Vec3{0, 0, 1}; }
Vec3 rotate(const Mat43 &m, Vec3 v) {
    return {v.x * m[0] + v.y * m[3] + v.z * m[6], v.x * m[1] + v.y * m[4] + v.z * m[7], v.x * m[2] + v.y * m[5] + v.z * m[8]};
}
Vec3 transform(const Mat43 &m, Vec3 v) { return rotate(m, v) + Vec3{m[9], m[10], m[11]}; }

struct List {
    u32 id, pc, stall, callback;
    std::vector<u32> calls;
    bool done = false, completed = false;
};
struct GeCallbacks { u32 signal_fn, signal_arg, finish_fn, finish_arg; };

u32 g_cmd[256];
std::array<Mat43, 8> g_bones{};
Mat43 g_world{}, g_view{}, g_texgen{};
std::array<float, 16> g_proj{};
u32 g_bone_at, g_world_at, g_view_at, g_proj_at, g_texgen_at;
u32 g_vaddr, g_iaddr, g_offset;
alignas(16) u8 g_clut[2048];
u64 g_clut_hash = 0;
std::map<u32, List> g_lists;
std::deque<u32> g_queue;
std::vector<GeCallbacks> g_callbacks;
u32 g_next_list = 1;
u32 g_frame_address = 0, g_frame_stride = 512, g_frame_format = 3;
bool g_reported[256];

float f24(u32 data) { return std::bit_cast<float>(data << 8); }
float reg_f(u32 n) { return f24(g_cmd[n]); }
u32 address_of(u32 data) { return ((((g_cmd[0x10] & 0xF0000u) << 8) | data) + g_offset) & 0x0FFFFFFFu; }
bool in_vram(u32 a) { return (a & 0x1F000000u) == 0x04000000u; }
Vec3 color3(u32 c) { return Vec3{float(c & 255), float((c >> 8) & 255), float((c >> 16) & 255)} * (1 / 255.f); }

void warn(u32 command, const char *what) {
    if (std::exchange(g_reported[command], true)) return;
    std::fprintf(stderr, "[ge] %s isn't supported yet (%06x)\n", what, g_cmd[command]);
}

// ---------------------------------------------------------------- pixels

u32 expand565(u32 p) { const u32 r = p & 31, g = (p >> 5) & 63, b = (p >> 11) & 31; return (r << 3 | r >> 2) | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u; }
u32 expand5551(u32 p) { const u32 r = p & 31, g = (p >> 5) & 31, b = (p >> 10) & 31; return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | (p & 0x8000 ? 0xFF000000u : 0); }
u32 expand4444(u32 p) { return (p & 15) * 17 | ((p >> 4) & 15) * 17 << 8 | ((p >> 8) & 15) * 17 << 16 | ((p >> 12) & 15) * 17 << 24; }
u32 expand(u32 p, u32 format) { return format == 0 ? expand565(p) : format == 1 ? expand5551(p) : format == 2 ? expand4444(p) : p; }

u32 load16(const u8 *p) { u16 v; std::memcpy(&v, p, 2); return v; }
u32 load32(const u8 *p) { u32 v; std::memcpy(&v, p, 4); return v; }

u64 hash_bytes(const u8 *p, std::size_t n, u64 h) {
    for (; n >= 8; p += 8, n -= 8) { u64 v; std::memcpy(&v, p, 8); h = (std::rotl(h, 27) ^ v) * 0x9E3779B97F4A7C15ull; }
    for (; n; ++p, --n) h = (h ^ *p) * 0x100000001B3ull;
    return h ^ (h >> 29);
}

// The PSP stores DXT blocks with the index words first and the colors after them.
void decode_dxt(const u8 *src, u32 format, u32 stride, u32 w, u32 h, std::vector<u32> &out) {
    const u32 block = format == 8 ? 8 : 16;
    for (u32 by = 0; by < h; by += 4)
        for (u32 bx = 0; bx < w; bx += 4) {
            const u8 *b = src + ((by / 4) * (stride / 4) + bx / 4) * block;
            const u32 bits = load32(b), c0 = load16(b + 4), c1 = load16(b + 6);
            const auto rgb = [](u32 c) { return std::array<u32, 3>{((c >> 11) & 31) * 255 / 31, ((c >> 5) & 63) * 255 / 63, (c & 31) * 255 / 31}; };
            const auto a = rgb(c0), d = rgb(c1);
            u32 palette[4];
            for (int i = 0; i < 4; ++i) {
                u32 p[3];
                for (std::size_t k = 0; k < 3; ++k)
                    p[k] = i == 0 ? a[k] : i == 1 ? d[k] : (c0 > c1 || format != 8) ? (i == 2 ? (2 * a[k] + d[k]) / 3 : (a[k] + 2 * d[k]) / 3) : (i == 2 ? (a[k] + d[k]) / 2 : 0);
                palette[i] = p[0] | p[1] << 8 | p[2] << 16 | (i == 3 && c0 <= c1 && format == 8 ? 0 : 0xFF000000u);
            }
            u64 alpha_bits = 0;
            u32 alpha[8] = {};
            if (format == 10) {
                alpha_bits = load32(b + 8) | u64(load16(b + 12)) << 32;
                alpha[0] = b[14];
                alpha[1] = b[15];
                for (u32 i = 2; i < 8; ++i)
                    alpha[i] = alpha[0] > alpha[1] ? ((8 - i) * alpha[0] + (i - 1) * alpha[1]) / 7 : i < 6 ? ((6 - i) * alpha[0] + (i - 1) * alpha[1]) / 5 : i == 6 ? 0 : 255;
            }
            for (u32 y = 0; y < 4 && by + y < h; ++y)
                for (u32 x = 0; x < 4 && bx + x < w; ++x) {
                    const u32 n = y * 4 + x;
                    u32 c = palette[(bits >> (n * 2)) & 3];
                    if (format == 9) c = (c & 0xFFFFFFu) | ((load16(b + 8 + y * 2) >> (x * 4)) & 15) * 17 << 24;
                    if (format == 10) c = (c & 0xFFFFFFu) | alpha[(alpha_bits >> (n * 3)) & 7] << 24;
                    out[(by + y) * w + bx + x] = c;
                }
        }
}

u32 clut_color(u32 index) {
    const u32 f = g_cmd[0xC5], format = f & 3;
    index = ((index >> ((f >> 2) & 31)) & ((f >> 8) & 255)) | ((f >> 16) & 31) << 4;
    if (format == 3) return load32(g_clut + (index & 255) * 4);
    return expand(load16(g_clut + (index & 511) * 2), format);
}

// Hashing a texture for every draw that uses it took a quarter of a match's time, so the hash holds until the next
// vblank or copy.
struct SeenTexture { u64 epoch, hash; };
std::unordered_map<u64, SeenTexture> g_seen;
u64 g_epoch = 1;
struct CachedTexture { u32 id; u64 used; };
std::unordered_map<u64, CachedTexture> g_textures;
struct BoundTexture { u32 id = 0; gpu::Mapping map; bool target = false; };

constexpr u32 kTextureBits[16] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};

// Texels nobody can see are often black, and the filter mixes that into the visible ones beside them. That left a dark line
// down the middle of the map, so they get the color of their neighbors instead.
void color_invisible(std::vector<u32> &texels, s32 w, s32 h) {
    const std::vector<u32> from = texels;
    for (s32 y = 0; y < h; ++y)
        for (s32 x = 0; x < w; ++x) {
            if (from[std::size_t(y * w + x)] >> 24) continue;
            u32 r = 0, g = 0, b = 0, a = 0;
            for (s32 ny = std::max(0, y - 1); ny <= std::min(h - 1, y + 1); ++ny)
                for (s32 nx = std::max(0, x - 1); nx <= std::min(w - 1, x + 1); ++nx) {
                    const u32 c = from[std::size_t(ny * w + nx)], weight = c >> 24;
                    r += (c & 255) * weight; g += ((c >> 8) & 255) * weight; b += ((c >> 16) & 255) * weight; a += weight;
                }
            if (a) texels[std::size_t(y * w + x)] = r / a | (g / a) << 8 | (b / a) << 16;
        }
}

BoundTexture bind_texture(u32 target, bool hide_invisible) {
    const u32 w = 1u << (g_cmd[0xB8] & 15), h = 1u << ((g_cmd[0xB8] >> 8) & 15);
    if (w > 512 || h > 512) return {};
    const u32 address = ((g_cmd[0xA0] & 0xFFFFF0u) | (g_cmd[0xA8] << 8 & 0x0F000000u)), format = g_cmd[0xC3] & 15;
    if (format > 10) return {};
    if (in_vram(address)) {
        BoundTexture t;
        t.id = gpu::target_texture(address & 0x1FFFFFu, target, t.map, w, h);
        t.target = t.id != 0;
        if (t.id) return t;
    }
    const bool swizzled = (g_cmd[0xC2] & 1) != 0 && format < 8;
    u32 stride = g_cmd[0xA8] & 0x7FF;
    if (!stride) stride = w;
    const u32 bits = kTextureBits[format], row = stride * bits / 8;
    if (!row) return {};
    // Swizzled data comes in blocks eight lines tall, compressed data in blocks of four.
    const u32 rows = swizzled ? (h + 7) & ~7u : format >= 8 ? (h + 3) & ~3u : h;
    const std::size_t size = std::size_t(row) * rows;
    const u8 *src = mem().raw_pointer(address, size);
    if (!src) return {};
    const bool indexed = format >= 4 && format < 8;
    const u64 shape = u64(format) << 40 | u64(w) << 20 | u64(h) << 4 | u64(swizzled) | u64(stride) << 48;
    SeenTexture &seen = g_seen[(shape * 0x9E3779B97F4A7C15ull) ^ address];
    if (seen.epoch != g_epoch) seen = {g_epoch, hash_bytes(src, size, shape)};
    u64 key = seen.hash;
    if (indexed) key = (key ^ g_clut_hash) * 0x9E3779B97F4A7C15ull + g_cmd[0xC5];
    if (hide_invisible) key = (key ^ 1) * 0x9E3779B97F4A7C15ull;
    if (const auto it = g_textures.find(key); it != g_textures.end()) { it->second.used = vblank_count(); return {it->second.id, {}, false}; }

    std::vector<u8> linear;
    if (swizzled) {
        linear.resize(size);
        const u32 blocks = std::max(1u, row / 16);
        for (u32 y = 0; y < rows; ++y)
            for (u32 b = 0; b < blocks; ++b)
                std::memcpy(&linear[y * row + b * 16], src + (std::size_t(y / 8) * blocks + b) * 128 + (y & 7) * 16, std::min(16u, row));
        src = linear.data();
    }
    std::vector<u32> out(std::size_t(w) * h);
    if (format >= 8) {
        decode_dxt(src, format, std::max(stride, w), w, h, out);
    } else {
        const u32 columns = std::min(w, std::max(stride, 1u));
        for (u32 y = 0; y < h; ++y) {
            const u8 *line = src + std::size_t(y) * row;
            u32 *to = &out[std::size_t(y) * w];
            for (u32 x = 0; x < columns; ++x) switch (format) {
                case 3: to[x] = load32(line + x * 4); break;
                case 4: to[x] = clut_color((line[x / 2] >> ((x & 1) * 4)) & 15); break;
                case 5: to[x] = clut_color(line[x]); break;
                case 6: to[x] = clut_color(load16(line + x * 2)); break;
                case 7: to[x] = clut_color(load32(line + x * 4)); break;
                default: to[x] = expand(load16(line + x * 2), format); break;
            }
        }
    }
    if (hide_invisible) color_invisible(out, s32(w), s32(h));
    const u32 id = gpu::upload(out.data(), w, h);
    g_textures[key] = {id, vblank_count()};
    return {id, {}, false};
}

void load_clut() {
    const u32 address = (g_cmd[0xB0] & 0xFFFFF0u) | (g_cmd[0xB1] << 8 & 0x0F000000u), size = std::min(63u, g_cmd[0xC4] & 63) * 32;
    if (const u8 *src = mem().raw_pointer(address, size)) std::memcpy(g_clut, src, size);
    g_clut_hash = hash_bytes(g_clut, size, size);
}

// ---------------------------------------------------------------- vertices

struct Decoded { Vec3 pos, normal{0, 0, 1}; float u = 0, v = 0; u32 color = 0; bool has_color = false; };

struct Layout {
    u32 type, tc, col, nrm, pos, weight, weights, morphs;
    u32 at_weight = 0, at_tc = 0, at_col = 0, at_nrm = 0, at_pos = 0, size = 0;
    explicit Layout(u32 t)
        : type(t), tc(t & 3), col((t >> 2) & 7), nrm((t >> 5) & 3), pos((t >> 7) & 3), weight((t >> 9) & 3),
          weights(weight ? ((t >> 14) & 7) + 1 : 0), morphs(((t >> 18) & 7) + 1) {
        constexpr u32 bytes[4] = {0, 1, 2, 4};
        u32 biggest = 1, at = 0;
        const auto field = [&](u32 unit, u32 count) {
            if (!unit) return at;
            at = (at + unit - 1) & ~(unit - 1);
            biggest = std::max(biggest, unit);
            const u32 start = at;
            at += unit * count;
            return start;
        };
        at_weight = field(bytes[weight], weights);
        at_tc = field(bytes[tc], 2);
        at_col = field(col == 7 ? 4 : col >= 4 ? 2 : 0, 1);
        at_nrm = field(bytes[nrm], 3);
        at_pos = field(bytes[pos], 3);
        size = (at + biggest - 1) & ~(biggest - 1);
    }
};

float component(const u8 *p, u32 format, u32 i, bool is_signed, bool raw) {
    if (format == 1) return is_signed ? float(std::int8_t(p[i])) * (raw ? 1.f : 1 / 128.f) : float(p[i]) * (raw ? 1.f : 1 / 128.f);
    if (format == 2) return is_signed ? float(s16(load16(p + i * 2))) * (raw ? 1.f : 1 / 32768.f) : float(load16(p + i * 2)) * (raw ? 1.f : 1 / 32768.f);
    return std::bit_cast<float>(load32(p + i * 4));
}

void decode_vertex(const Layout &l, const u8 *base, bool through, Decoded &out) {
    out = Decoded{};
    if (l.nrm) out.normal = {};
    float r = 0, g = 0, b = 0, a = 0;
    for (u32 m = 0; m < l.morphs; ++m) {
        const u8 *p = base + m * l.size;
        const float k = l.morphs == 1 ? 1.f : reg_f(0x2C + m);
        if (l.tc) { out.u += k * component(p + l.at_tc, l.tc, 0, false, through); out.v += k * component(p + l.at_tc, l.tc, 1, false, through); }
        if (l.col >= 4) {
            const u32 c = l.col == 7 ? load32(p + l.at_col) : expand(load16(p + l.at_col), l.col - 4);
            out.has_color = true;
            if (l.morphs == 1) out.color = c;
            else { r += k * float(c & 255); g += k * float((c >> 8) & 255); b += k * float((c >> 16) & 255); a += k * float(c >> 24); }
        }
        if (l.nrm) out.normal = out.normal + Vec3{component(p + l.at_nrm, l.nrm, 0, true, false), component(p + l.at_nrm, l.nrm, 1, true, false), component(p + l.at_nrm, l.nrm, 2, true, false)} * k;
        Vec3 pos{component(p + l.at_pos, l.pos, 0, true, through), component(p + l.at_pos, l.pos, 1, true, through), component(p + l.at_pos, l.pos, 2, true, through)};
        if (through && l.pos == 2) pos.z = float(load16(p + l.at_pos + 4));
        out.pos = out.pos + pos * k;
    }
    if (l.col >= 4 && l.morphs > 1) {
        const auto byte = [](float f) { return u32(std::clamp(f, 0.f, 255.f)); };
        out.color = byte(r) | byte(g) << 8 | byte(b) << 16 | byte(a) << 24;
    }
    if (l.weights && !through) {
        Vec3 pos, normal;
        for (u32 i = 0; i < l.weights; ++i) {
            const float w = component(base + l.at_weight, l.weight, i, false, false);
            if (w == 0) continue;
            const Mat43 &bone = g_bones[i];
            pos = pos + transform(bone, out.pos) * w;
            normal = normal + rotate(bone, out.normal) * w;
        }
        out.pos = pos;
        if (l.nrm) out.normal = normal;
    }
}

u32 pack(Vec3 c, float a) {
    const auto byte = [](float f) { return u32(std::clamp(f, 0.f, 1.f) * 255.f + 0.5f); };
    return byte(c.x) | byte(c.y) << 8 | byte(c.z) << 16 | byte(a) << 24;
}

struct Light { u32 type, kind; Vec3 position, direction, ambient, diffuse, specular; float k0, k1, k2, exponent, cutoff; };
struct Material { Vec3 emissive, ambient, diffuse, specular, scene; float alpha, scene_alpha, shininess; };
Light g_lights[4];
u32 g_light_count = 0;
Material g_material;

// The registers as numbers, once per draw instead of once per vertex.
void prepare_lights() {
    g_material = {color3(g_cmd[0x54]), color3(g_cmd[0x55]), color3(g_cmd[0x56]), color3(g_cmd[0x57]), color3(g_cmd[0x5C]),
                  float(g_cmd[0x58] & 255) / 255.f, float(g_cmd[0x5D] & 255) / 255.f, reg_f(0x5B)};
    g_light_count = 0;
    for (u32 i = 0; i < 4; ++i) {
        if (!(g_cmd[0x18 + i] & 1)) continue;
        Light &l = g_lights[g_light_count++];
        l.type = (g_cmd[0x5F + i] >> 8) & 3;
        l.kind = g_cmd[0x5F + i] & 3;
        l.position = {reg_f(0x63 + i * 3), reg_f(0x64 + i * 3), reg_f(0x65 + i * 3)};
        if (l.type == 0) l.position = normalize(l.position);
        l.direction = normalize({reg_f(0x6F + i * 3), reg_f(0x70 + i * 3), reg_f(0x71 + i * 3)});
        l.k0 = reg_f(0x7B + i * 3);
        l.k1 = reg_f(0x7C + i * 3);
        l.k2 = reg_f(0x7D + i * 3);
        l.exponent = std::max(0.f, reg_f(0x87 + i));
        l.cutoff = reg_f(0x8B + i);
        l.ambient = color3(g_cmd[0x8F + i * 3]);
        l.diffuse = color3(g_cmd[0x90 + i * 3]);
        l.specular = color3(g_cmd[0x91 + i * 3]);
    }
}

void light(const Decoded &v, Vec3 world, Vec3 normal, u32 &color, u32 &specular) {
    const u32 update = v.has_color ? g_cmd[0x53] : 0;
    const Vec3 vertex = color3(v.color);
    const Vec3 ambient = update & 1 ? vertex : g_material.ambient;
    const Vec3 diffuse = update & 2 ? vertex : g_material.diffuse;
    const Vec3 spec_mat = update & 4 ? vertex : g_material.specular;
    const float alpha = update & 1 ? float(v.color >> 24) / 255.f : g_material.alpha;
    Vec3 sum = g_material.emissive + ambient * g_material.scene, shine;
    for (u32 i = 0; i < g_light_count; ++i) {
        const Light &l = g_lights[i];
        Vec3 to = l.position;
        float strength = 1;
        if (l.type != 0) {
            to = to - world;
            const float d = std::sqrt(dot(to, to)), falloff = l.k0 + l.k1 * d + l.k2 * d * d;
            strength = falloff > 0 ? std::min(1.f, 1 / falloff) : 1.f;
            to = normalize(to);
        }
        if (l.type >= 2) {
            const float angle = -dot(to, l.direction);
            strength *= angle >= l.cutoff ? std::pow(std::max(angle, 0.f), l.exponent) : 0.f;
        }
        float n = dot(normal, to);
        if (l.kind == 2) n = n > 0 ? std::pow(n, g_material.shininess) : 0;
        sum = sum + ambient * l.ambient * strength;
        if (n > 0) sum = sum + diffuse * l.diffuse * (n * strength);
        if (l.kind == 1 && n >= 0) {
            const float h = dot(normal, normalize(to + Vec3{0, 0, 1}));
            if (h > 0) shine = shine + spec_mat * l.specular * (std::pow(h, g_material.shininess) * strength);
        }
    }
    if (!(g_cmd[0x5E] & 1)) { sum = sum + shine; shine = {}; }
    color = pack(sum, alpha * g_material.scene_alpha);
    specular = pack(shine, 0);
}

// The area a render target covers, see gpu.cpp. The PSP's top left corner is a margin away from the target's.
gpu::Margin g_margin{};
float g_width = gpu::kSize, g_height = gpu::kSize;

gpu::Vertex finish_vertex(const Decoded &v, bool through, float tex_w, float tex_h) {
    gpu::Vertex out{};
    out.q = 1;
    out.fog = 1;
    if (through) {
        out.x = (v.pos.x + g_margin.x) / g_width * 2 - 1;
        out.y = 1 - (v.pos.y + g_margin.y) / g_height * 2;
        out.z = v.pos.z / 65535.f;
        out.w = 1;
        out.u = v.u / tex_w;
        out.v = v.v / tex_h;
        out.color = v.has_color ? v.color : (g_cmd[0x55] & 0xFFFFFFu) | g_cmd[0x58] << 24;
        return out;
    }
    const Vec3 world = transform(g_world, v.pos), view = transform(g_view, world);
    const Vec3 rotated = rotate(g_world, v.normal), normal = normalize(g_cmd[0x51] & 1 ? rotated * -1.f : rotated);
    const auto &p = g_proj;
    const float cx = view.x * p[0] + view.y * p[4] + view.z * p[8] + p[12], cy = view.x * p[1] + view.y * p[5] + view.z * p[9] + p[13];
    const float cz = view.x * p[2] + view.y * p[6] + view.z * p[10] + p[14], cw = view.x * p[3] + view.y * p[7] + view.z * p[11] + p[15];
    // Viewport and screen offset folded in, so the host's viewport can always cover the whole target.
    const float ox = reg_f(0x45) - float(g_cmd[0x4C] & 0xFFFF) / 16.f + g_margin.x, oy = reg_f(0x46) - float(g_cmd[0x4D] & 0xFFFF) / 16.f + g_margin.y;
    out.x = cx * reg_f(0x42) / g_width * 2 + (ox / g_width * 2 - 1) * cw;
    out.y = -(cy * reg_f(0x43) / g_height * 2) + (1 - oy / g_height * 2) * cw;
    out.z = (cz * reg_f(0x44) + reg_f(0x47) * cw) / 65535.f;
    out.w = cw;
    if (g_cmd[0x17] & 1) light(v, world, normal, out.color, out.specular);
    else out.color = v.has_color ? v.color : (g_cmd[0x55] & 0xFFFFFFu) | g_cmd[0x58] << 24;
    out.fog = (view.z + reg_f(0xCD)) * reg_f(0xCE);

    const u32 mode = g_cmd[0xC0] & 3;
    if (mode == 1) {
        const u32 source = (g_cmd[0xC0] >> 8) & 3;
        const Vec3 from = source == 0 ? v.pos : source == 1 ? Vec3{v.u, v.v, 0} : source == 2 ? normalize(v.normal) : v.normal;
        const Vec3 t = transform(g_texgen, from);
        out.u = t.x; out.v = t.y; out.q = t.z;
    } else if (mode == 2) {
        const auto along = [&](u32 i) {
            const Vec3 dir = normalize({reg_f(0x63 + i * 3), reg_f(0x64 + i * 3), reg_f(0x65 + i * 3)});
            return (1 + dot(dir, normal)) * 0.5f;
        };
        out.u = along(g_cmd[0xC1] & 3);
        out.v = along((g_cmd[0xC1] >> 8) & 3);
    } else {
        out.u = v.u * reg_f(0x48) + reg_f(0x4A);
        out.v = v.v * reg_f(0x49) + reg_f(0x4B);
    }
    return out;
}

gpu::State make_state(bool through, BoundTexture &texture) {
    gpu::State s;
    s.target = g_cmd[0x9C] & 0x1FFFF0u;
    s.stride = u16(g_cmd[0x9D] & 0x7FC);
    s.depth = g_cmd[0x9E] & 0x1FFFF0u;
    s.format = u8(g_cmd[0xD2] & 3);
    s.scissor[0] = s32(g_cmd[0xD4] & 1023);
    s.scissor[1] = s32((g_cmd[0xD4] >> 10) & 1023);
    s.scissor[2] = s32(g_cmd[0xD5] & 1023) + 1;
    s.scissor[3] = s32((g_cmd[0xD5] >> 10) & 1023) + 1;
    s.clear = (g_cmd[0xD3] & 1) != 0;
    if (s.clear) {
        const u32 what = g_cmd[0xD3] >> 8;
        s.color_mask = u8((what & 1 ? 7 : 0) | (what & 2 ? 8 : 0));
        s.depth_test = s.depth_write = (what & 4) != 0;
        s.depth_func = 1;
        return s;
    }
    s.depth_test = (g_cmd[0x23] & 1) != 0;
    s.depth_func = u8(g_cmd[0xDE] & 7);
    s.depth_write = s.depth_test && !(g_cmd[0xE7] & 1);
    s.cull = !through && (g_cmd[0x1D] & 1) != 0;
    s.cull_ccw = (g_cmd[0x9B] & 1) != 0;
    // Masks are per bit on the PSP. Whole channels are what games use, anything partial counts as writable.
    for (u32 i = 0; i < 3; ++i) if (((g_cmd[0xE8] >> (i * 8)) & 255) == 255) s.color_mask &= u8(~(1u << i));
    if ((g_cmd[0xE9] & 255) == 255) s.color_mask &= 7;
    s.blend = (g_cmd[0x21] & 1) != 0;
    s.blend_src = u8(g_cmd[0xDF] & 15);
    s.blend_dst = u8((g_cmd[0xDF] >> 4) & 15);
    s.blend_op = u8((g_cmd[0xDF] >> 8) & 7);
    s.blend_fix_a = g_cmd[0xE0];
    s.blend_fix_b = g_cmd[0xE1];
    s.stencil_test = (g_cmd[0x24] & 1) != 0;
    s.stencil_func = u8(g_cmd[0xDC] & 7);
    s.stencil_ref = u8(g_cmd[0xDC] >> 8);
    s.stencil_mask = u8(g_cmd[0xDC] >> 16);
    s.stencil_fail = u8(g_cmd[0xDD] & 7);
    s.stencil_zfail = u8((g_cmd[0xDD] >> 8) & 7);
    s.stencil_pass = u8((g_cmd[0xDD] >> 16) & 7);
    s.alpha_test = (g_cmd[0x22] & 1) != 0;
    s.alpha_func = u8(g_cmd[0xDB] & 7);
    s.alpha_ref = u8(g_cmd[0xDB] >> 8);
    s.alpha_mask = u8(g_cmd[0xDB] >> 16);
    s.color_test = (g_cmd[0x27] & 1) != 0;
    s.color_func = u8(g_cmd[0xD8] & 3);
    s.color_ref = g_cmd[0xD9];
    s.color_mask_test = g_cmd[0xDA];
    s.fog = !through && (g_cmd[0x1F] & 1) != 0;
    s.fog_color = g_cmd[0xCF];
    if (g_cmd[0x1E] & 1) {
        s.texture_func = u8(g_cmd[0xC9] & 7);
        s.texture_alpha = (g_cmd[0xC9] >> 8 & 1) != 0;
        // Only where the texture's alpha really hides them: decal mode and other ways of blending still show the color.
        const bool flat_on_screen = through || g_proj[11] == 0;
        texture = bind_texture(s.target, flat_on_screen && s.texture_alpha && s.texture_func != 1 && s.blend && s.blend_src == 2);
        s.texture = texture.id;
        s.double_color = (g_cmd[0xC9] >> 16 & 1) != 0;
        s.env_color = g_cmd[0xCA];
        s.linear = (g_cmd[0xC6] >> 8 & 1) != 0;
        s.clamp_u = (g_cmd[0xC7] & 1) != 0;
        s.clamp_v = (g_cmd[0xC7] >> 8 & 1) != 0;
    }
    if (g_cmd[0x28] & 1) warn(0x28, "a logic op");
    return s;
}

std::vector<gpu::Vertex> g_triangles;

void emit_quad(const gpu::Vertex &a, const gpu::Vertex &b) {
    gpu::Vertex tl = a, br = b, tr = b, bl = b;
    tl.color = b.color; tl.specular = b.specular; tl.fog = b.fog; tl.z = b.z;
    // Corners are mixed after the divide, so both ends need the same w.
    if (a.w != b.w && a.w != 0) { const float k = b.w / a.w; tl.x *= k; tl.y *= k; tl.w = b.w; }
    tr.y = tl.y; bl.x = tl.x;
    // A sprite drawn from bottom left to top right (or the reverse) has its texture turned a quarter.
    const bool flipped = (tl.x < br.x) != (tl.y > br.y);
    if (flipped) { tr.u = tl.u; bl.v = tl.v; } else { tr.v = tl.v; bl.u = tl.u; }
    for (const auto &v : {tl, tr, br, tl, br, bl}) g_triangles.push_back(v);
}

void emit_line(gpu::Vertex a, gpu::Vertex b) {
    if (a.w <= 0 || b.w <= 0) return;
    // One PSP pixel wide, across the direction it runs in the most.
    const float dx = std::fabs(a.x / a.w - b.x / b.w), dy = std::fabs(a.y / a.w - b.y / b.w);
    const float px = dx >= dy ? 0 : 1 / g_width, py = dx >= dy ? 1 / g_height : 0;
    const auto shifted = [&](gpu::Vertex v, float s) { v.x += s * px * v.w; v.y += s * py * v.w; return v; };
    const gpu::Vertex q[4] = {shifted(a, -1), shifted(b, -1), shifted(b, 1), shifted(a, 1)};
    for (const int i : {0, 1, 2, 0, 2, 3}) g_triangles.push_back(q[i]);
}

// The whole screen in the buffer being drawn to, and how far past it the picture goes. The glow is made at half size.
struct Screen { float w, h; gpu::Margin margin; };

// Lets what's drawn on the whole screen into the margin as well.
Screen widen(gpu::State &state) {
    s32 *const s = state.scissor;
    const Screen screen{float(s[2]), float(s[3]), {g_margin.x * float(s[2]) / 480, g_margin.y * float(s[3]) / 272}};
    if (s[0] || s[1] || s[2] * 272 != s[3] * 480) return {screen.w, screen.h, {}};
    const s32 x = s32(std::ceil(screen.margin.x)), y = s32(std::ceil(screen.margin.y));
    s[0] -= x; s[1] -= y; s[2] += x; s[3] += y;
    return screen;
}

// Backgrounds, bars and fades end where the PSP's screen does, so stretch those that touch its edge over the margin.
void reach_edges(const Screen &screen, bool textured, bool from_target) {
    if (screen.margin.x == 0 && screen.margin.y == 0) return;
    struct Axis { float gpu::Vertex::*at, gpu::Vertex::*tex; float size, margin, scale, offset, low = 1e9f, high = -1e9f, tex_low = 0, tex_high = 0; };
    for (std::size_t q = 0; q + 6 <= g_triangles.size(); q += 6) {
        const std::span<gpu::Vertex> quad(&g_triangles[q], 6);
        Axis axes[2] = {{&gpu::Vertex::x, &gpu::Vertex::u, screen.w, screen.margin.x, g_width / 2, g_width / 2 - g_margin.x},
                        {&gpu::Vertex::y, &gpu::Vertex::v, screen.h, screen.margin.y, -g_height / 2, g_height / 2 - g_margin.y}};
        bool inside = true;
        for (Axis &a : axes) {
            for (const gpu::Vertex &v : quad) {
                const float at = v.*a.at * a.scale + a.offset;
                if (at < a.low) { a.low = at; a.tex_low = v.*a.tex; }
                if (at > a.high) { a.high = at; a.tex_high = v.*a.tex; }
            }
            inside &= a.low >= -1 && a.high <= a.size + 1;
        }
        const bool logo = textured && !from_target && axes[0].low > 1 && axes[0].high < screen.w - 1 &&
                          std::ranges::all_of(quad, [&](const gpu::Vertex &v) { return v.color == quad[0].color; });
        // Anything hanging over the edge is an object or a movie. Effects made from the screen always go all the way.
        if (!inside && !from_target) continue;
        for (const Axis &a : axes) {
            if (a.margin == 0 || a.high - a.low < 0.01f) continue;
            // Logos can touch the top, but unlike the backgrounds they're one flat color and never reach the sides.
            if (logo && &a == &axes[1]) continue;
            const float low = a.low <= 1 ? std::min(a.low, -a.margin) : a.low, high = a.high >= a.size - 1 ? std::max(a.high, a.size + a.margin) : a.high;
            const float slope = from_target ? (a.tex_high - a.tex_low) / (a.high - a.low) : 0;
            for (gpu::Vertex &v : quad) {
                const float at = v.*a.at * a.scale + a.offset;
                const float to = at - a.low < 0.01f ? low : a.high - at < 0.01f ? high : at;
                v.*a.at = (to - a.offset) / a.scale;
                v.*a.tex += (to - at) * slope;
            }
        }
    }
}

// Letters and pictures sit right next to each other in their textures. Above the PSP's resolution the filter also reads
// between the outermost texels and whatever is beside them, so stop it at the middle of the outermost ones.
void keep_inside(float tex_w, float tex_h) {
    for (std::size_t t = 0; t + 3 <= g_triangles.size(); t += 3) {
        const std::span<gpu::Vertex, 3> corners(&g_triangles[t], 3);
        const auto limit = [&](float gpu::Vertex::*tex, float size, u32 axis) {
            const auto [least, most] = std::minmax({corners[0].*tex * size, corners[1].*tex * size, corners[2].*tex * size});
            // The game's coordinates come out a hair off whole texels.
            float low = std::floor(least + 0.01f) + 0.5f, high = std::ceil(most - 0.01f) - 0.5f;
            if (low > high) low = high = (least + most) / 2;
            for (gpu::Vertex &v : corners) { v.bounds[axis] = low / size; v.bounds[axis + 2] = high / size; }
        };
        limit(&gpu::Vertex::u, tex_w, 0);
        limit(&gpu::Vertex::v, tex_h, 1);
    }
}

void draw_primitive(u32 data) {
    const u32 count = data & 0xFFFF, type = (data >> 16) & 7, vtype = g_cmd[0x12];
    const bool through = (vtype >> 23) & 1;
    const Layout l(vtype);
    const u32 index_format = (vtype >> 11) & 3, index_size = index_format == 3 ? 4 : index_format;
    if (!count || !l.pos) return;

    std::vector<u32> indices(count);
    u32 highest = 0;
    if (index_format) {
        const u8 *src = mem().raw_pointer(g_iaddr, std::size_t(count) * index_size);
        if (!src) return;
        for (u32 i = 0; i < count; ++i) highest = std::max(highest, indices[i] = index_size == 1 ? src[i] : index_size == 2 ? load16(src + i * 2) : load32(src + i * 4));
        g_iaddr += count * index_size;
    } else {
        for (u32 i = 0; i < count; ++i) indices[i] = i;
        highest = count - 1;
    }
    const u32 stride = l.size * l.morphs;
    const u8 *src = highest < 65536 ? mem().raw_pointer(g_vaddr, std::size_t(highest + 1) * stride) : nullptr;
    if (!index_format) g_vaddr += count * stride;
    if (!src) return;

    g_margin = gpu::margin();
    g_width = gpu::kSize + 2 * g_margin.x;
    g_height = gpu::kSize + 2 * g_margin.y;
    BoundTexture texture;
    gpu::State state = make_state(through, texture);
    const Screen screen = widen(state);
    const float tw = float(1u << (g_cmd[0xB8] & 15)), th = float(1u << ((g_cmd[0xB8] >> 8) & 15));
    static std::vector<gpu::Vertex> vertices;
    // Draws often use a few vertices out of a big array, so mark what's done with the draw's number instead of clearing flags.
    static std::vector<u32> done;
    static u32 this_draw = 0;
    ++this_draw;
    if (vertices.size() <= highest) { vertices.resize(highest + 1); done.resize(highest + 1); }
    const auto vertex = [&](u32 i) -> const gpu::Vertex & {
        const u32 n = indices[i];
        if (std::exchange(done[n], this_draw) != this_draw) {
            Decoded d;
            decode_vertex(l, src + std::size_t(n) * stride, through, d);
            vertices[n] = finish_vertex(d, through, tw, th);
            vertices[n].u = vertices[n].u * texture.map.scale_u + vertices[n].q * texture.map.offset_u;
            vertices[n].v = vertices[n].v * texture.map.scale_v + vertices[n].q * texture.map.offset_v;
        }
        return vertices[n];
    };

    if (!through && (g_cmd[0x17] & 1)) prepare_lights();
    g_triangles.clear();
    const bool flat = !(g_cmd[0x50] & 1);
    const auto triangle = [&](u32 a, u32 b, u32 c, u32 provoking) {
        gpu::Vertex t[3] = {vertex(a), vertex(b), vertex(c)};
        if (flat) for (auto &v : t) { v.color = vertex(provoking).color; v.specular = vertex(provoking).specular; }
        g_triangles.insert(g_triangles.end(), t, t + 3);
    };
    switch (type) {
        case 0:
            for (u32 i = 0; i < count; ++i) {
                gpu::Vertex a = vertex(i), b = a;
                if (a.w <= 0) continue;
                b.x += 2 / g_width * a.w;
                b.y -= 2 / g_height * a.w;
                emit_quad(a, b);
            }
            state.cull = false;
            break;
        case 1: for (u32 i = 0; i + 1 < count; i += 2) emit_line(vertex(i), vertex(i + 1)); state.cull = false; break;
        case 2: for (u32 i = 0; i + 1 < count; ++i) emit_line(vertex(i), vertex(i + 1)); state.cull = false; break;
        case 3: for (u32 i = 0; i + 2 < count; i += 3) triangle(i, i + 1, i + 2, i + 2); break;
        case 4: for (u32 i = 0; i + 2 < count; ++i) (i & 1) ? triangle(i + 1, i, i + 2, i + 2) : triangle(i, i + 1, i + 2, i + 2); break;
        case 5: for (u32 i = 1; i + 1 < count; ++i) triangle(0, i, i + 1, i + 1); break;
        case 6:
            for (u32 i = 0; i + 1 < count; i += 2) emit_quad(vertex(i), vertex(i + 1));
            state.cull = false;
            break;
        default: return;
    }
    // The world is drawn in perspective, menus and effects aren't.
    const bool flat_on_screen = through || g_proj[11] == 0;
    if (flat_on_screen && (type == 6 || (type == 4 && count == 4))) reach_edges(screen, texture.id != 0, texture.target);
    // Projected texture coordinates are divided later, so their corners say nothing about what's read.
    if (flat_on_screen && texture.id && !texture.target && (through || (g_cmd[0xC0] & 3) != 1)) keep_inside(tw, th);
    if (!g_triangles.empty()) gpu::draw(state, g_triangles);
}

void block_transfer() {
    const u32 bpp = g_cmd[0xEA] & 1 ? 4 : 2;
    const u32 from = (g_cmd[0xB2] & 0xFFFFF0u) | (g_cmd[0xB3] << 8 & 0x0F000000u), from_stride = g_cmd[0xB3] & 0x7F8;
    const u32 to = (g_cmd[0xB4] & 0xFFFFF0u) | (g_cmd[0xB5] << 8 & 0x0F000000u), to_stride = g_cmd[0xB5] & 0x7F8;
    const u32 sx = g_cmd[0xEB] & 1023, sy = (g_cmd[0xEB] >> 10) & 1023, dx = g_cmd[0xEC] & 1023, dy = (g_cmd[0xEC] >> 10) & 1023;
    const u32 w = (g_cmd[0xEE] & 1023) + 1, h = ((g_cmd[0xEE] >> 10) & 1023) + 1;
    ++g_epoch;  // what was hashed may have just changed
    const u32 bytes = w * h * bpp;
    // The mirror at 0x04600000 is how the CPU reads the depth buffer: the game looks at 16x16 pixels where the sun is to
    // see if anything covers it. The GPU's answer is a few frames old, which nobody can tell.
    if (in_vram(from) && (from & 0x600000u) == 0x600000u && bpp == 2) {
        const std::vector<u16> &depth = gpu::read_depth(from & 0x1FFFFFu, sx, sy, w, h);
        for (u32 y = 0; y < h && depth.size() == std::size_t(w) * h; ++y)
            if (u8 *dst = mem().raw_pointer(to + ((dy + y) * to_stride + dx) * 2, w * 2)) std::memcpy(dst, &depth[y * w], w * 2);
        return;
    }
    if (!(sx | sy | dx | dy)) {
        const bool source = in_vram(from) && gpu::has_target(from & 0x1FFFFFu), target = in_vram(to) && gpu::has_target(to & 0x1FFFFFu);
        if (source && target) return gpu::copy_target(from & 0x1FFFFFu, to & 0x1FFFFFu, w, h);
        // A framebuffer saved to RAM and put back later stays on the GPU, reading it back would stall every frame. The
        // pattern left in RAM shows whether the game used that memory for something else in between.
        if (source && !in_vram(to)) {
            if (u8 *dst = mem().raw_pointer(to, bytes)) { std::memset(dst, 0, bytes); std::memcpy(dst, &to, 4); }
            return gpu::copy_target(from & 0x1FFFFFu, to, w, h);
        }
        if (target && !in_vram(from) && gpu::has_target(from) && mem().load32(from) == from) return gpu::copy_target(from, to & 0x1FFFFFu, w, h);
    } else if (in_vram(from) && gpu::has_target(from & 0x1FFFFFu)) {
        warn(0xEB, "copying part of a framebuffer");
    }
    for (u32 y = 0; y < h; ++y) {
        const u8 *src = mem().raw_pointer(from + ((sy + y) * from_stride + sx) * bpp, std::size_t(w) * bpp);
        u8 *dst = mem().raw_pointer(to + ((dy + y) * to_stride + dx) * bpp, std::size_t(w) * bpp);
        if (src && dst) std::memmove(dst, src, std::size_t(w) * bpp);
    }
}

// ---------------------------------------------------------------- display lists

void set_matrix(float *m, u32 size, u32 &at, u32 data) { if (at < size) m[at] = f24(data); ++at; }

// Runs until the list ends or catches up with the CPU.
void execute(List &list) {
    // A list that never ends would hang the game, the longest real one is far shorter than this.
    for (u32 guard = 0; guard < 8'000'000 && !list.done; ++guard) {
        if (list.stall && list.pc == list.stall) return;
        if (!mem().contains(list.pc, 4)) { std::fprintf(stderr, "[ge] list %u ran off to %08x\n", list.id, list.pc); list.done = true; return; }
        const u32 word = mem().load32(list.pc), op = word >> 24, data = word & 0xFFFFFFu;
        list.pc += 4;
        g_cmd[op] = data;
        switch (op) {
            case 0x01: g_vaddr = address_of(data); break;
            case 0x02: g_iaddr = address_of(data); break;
            case 0x04: draw_primitive(data); break;
            case 0x05: case 0x06: warn(op, "a curved surface"); break;
            case 0x08: list.pc = address_of(data) & ~3u; break;
            case 0x09: break;  // jumps if the bounding box is off screen, drawing it anyway is only slower
            case 0x0A: list.calls.push_back(list.pc); list.pc = address_of(data) & ~3u; break;
            case 0x0B: if (!list.calls.empty()) { list.pc = list.calls.back(); list.calls.pop_back(); } break;
            case 0x0C: if ((mem().load32(list.pc - 8) >> 24) != 0x0E) list.done = true; break;
            case 0x0E: {
                const u32 kind = (data >> 16) & 255, end = mem().load32(list.pc) & 0xFFFFu, target = (data & 0xFFFFu) << 16 | end;
                if (kind == 0x10) list.pc = target;
                else if (kind == 0x11) { list.calls.push_back(list.pc + 4); list.pc = target; }
                else if (kind == 0x12) { if (!list.calls.empty()) { list.pc = list.calls.back(); list.calls.pop_back(); } }
                else if (kind >= 1 && kind <= 3) {
                    const u32 cb = list.callback, at = list.pc;
                    after(0, [cb, data, at] {
                        if (cb < g_callbacks.size() && g_callbacks[cb].signal_fn) call_guest(g_rt->cpu(), g_callbacks[cb].signal_fn, {data & 0xFFFFu, g_callbacks[cb].signal_arg, at});
                    });
                } else warn(op, "a signal");
                break;
            }
            case 0x13: g_offset = data << 8; break;
            case 0x14: g_offset = list.pc - 4; break;
            case 0x2A: g_bone_at = data; break;
            case 0x2B: set_matrix(g_bones[0].data(), 96, g_bone_at, data); break;
            case 0x3A: g_world_at = data; break;
            case 0x3B: set_matrix(g_world.data(), 12, g_world_at, data); break;
            case 0x3C: g_view_at = data; break;
            case 0x3D: set_matrix(g_view.data(), 12, g_view_at, data); break;
            case 0x3E: g_proj_at = data; break;
            case 0x3F: set_matrix(g_proj.data(), 16, g_proj_at, data); break;
            case 0x40: g_texgen_at = data; break;
            case 0x41: set_matrix(g_texgen.data(), 12, g_texgen_at, data); break;
            case 0xC4: load_clut(); break;
            case 0xEA: block_transfer(); break;
            default: break;
        }
    }
}

bool all_done() { return g_queue.empty(); }

// The drawing is done by now. The game hears about it a little later, as it would from the real GE.
void complete(u32 id) {
    List &list = g_lists[id];
    if (list.completed) return;
    list.completed = true;
    after(200, [id] {
        const u32 cb = g_lists[id].callback;
        std::erase(g_queue, id);
        if (cb < g_callbacks.size() && g_callbacks[cb].finish_fn)
            call_guest(g_rt->cpu(), g_callbacks[cb].finish_fn, {g_cmd[0x0F] & 0xFFFFu, g_callbacks[cb].finish_arg, g_lists[id].pc});
        while (g_lists.size() > 256) g_lists.erase(g_lists.begin());
    });
}

// Lists run in order, so one that's waiting for the CPU holds up the ones behind it.
void run_queue() {
    for (const u32 id : g_queue) {
        List &list = g_lists[id];
        if (list.completed) continue;
        execute(list);
        if (!list.done) return;
        complete(id);
    }
}

void enqueue(Ctx &c, bool head) {
    const u32 id = g_next_list++;
    List list{id, arg(c, 0) & 0x0FFFFFFCu, arg(c, 1) & 0x0FFFFFFCu, arg(c, 2), {}};
    g_lists[id] = std::move(list);
    if (head) g_queue.push_front(id); else g_queue.push_back(id);
    run_queue();
    ret(c, id);
}

void wait_lists(Ctx &c, u32 id) {
    const auto it = g_lists.find(id);
    const bool done = id ? it == g_lists.end() || std::find(g_queue.begin(), g_queue.end(), id) == g_queue.end() : all_done();
    if (done) return ret(c, 0);
    block(c, now_us() + 100, [id](Ctx &cc) { wait_lists(cc, id); });
}

// The game leaves out what its camera can't see. This is its function that turns the camera into the sides of that view,
// written again so they include the margin, otherwise the ground is missing there.
void build_view_sides(psprecomp::Runtime &, Ctx &c) {
    const u32 view = arg(c, 0), camera = mem().load32(view);
    c.pc = c.gpr[31];
    if (!camera) return;
    const auto load = [&](u32 at) { return std::bit_cast<float>(mem().load32(camera + at)); };
    const gpu::Margin margin = gpu::margin();
    const float half = std::tan(load(0xC0) * std::numbers::pi_v<float> / 360);
    const float x = std::atan(half * load(0xCC) * (1 + margin.x / 240)), y = std::atan(half * (1 + margin.y / 136));
    const float sides[] = {-std::cos(x), 0, -std::sin(x), 0, std::cos(x), 0, -std::sin(x), 0, 0, -std::cos(y), -std::sin(y), 0, 0, std::cos(y), -std::sin(y), 0, load(0xC4), load(0xC8)};
    for (u32 i = 0; i < std::size(sides); ++i) mem().store32(view + 0x10 + i * 4, std::bit_cast<u32>(sides[i]));
}

}  // namespace

void install_ge() {
    g_rt->register_function(0x088634B8, build_view_sides, "build_view_sides");
    const char *lib = "sceGe_user";
    hle(lib, 0xE47E40E4, "sceGeEdramGetAddr", [](Ctx &c) { ret(c, 0x04000000); });
    hle(lib, 0xAB49E76A, "sceGeListEnQueue", [](Ctx &c) { enqueue(c, false); });
    hle(lib, 0x1C0D95A6, "sceGeListEnQueueHead", [](Ctx &c) { enqueue(c, true); });
    hle(lib, 0xE0D68148, "sceGeListUpdateStallAddr", [](Ctx &c) {
        const auto it = g_lists.find(arg(c, 0));
        if (it == g_lists.end()) return ret(c, 0x80000100);
        it->second.stall = arg(c, 1) & 0x0FFFFFFCu;
        run_queue();
        ret(c, 0);
    });
    hle(lib, 0x03444EB4, "sceGeListSync", [](Ctx &c) {
        const u32 id = arg(c, 0);
        if (arg(c, 1) == 0) return wait_lists(c, id);
        const auto it = g_lists.find(id);
        ret(c, it == g_lists.end() || std::find(g_queue.begin(), g_queue.end(), id) == g_queue.end() ? 0 : it->second.done ? 2 : 3);
    });
    hle(lib, 0xB287BD61, "sceGeDrawSync", [](Ctx &c) {
        if (arg(c, 0) == 0) return wait_lists(c, 0);
        ret(c, all_done() ? 0 : 2);
    });
    hle(lib, 0xB448EC0D, "sceGeBreak", [](Ctx &c) { for (const u32 id : g_queue) g_lists[id].completed = true; g_queue.clear(); ret(c, 0); });
    hle(lib, 0x4C06E472, "sceGeContinue", [](Ctx &c) { ret(c, 0); });
    hle(lib, 0xA4FC06A4, "sceGeSetCallback", [](Ctx &c) {
        const u32 p = arg(c, 0);
        g_callbacks.push_back({mem().load32(p), mem().load32(p + 4), mem().load32(p + 8), mem().load32(p + 12)});
        ret(c, u32(g_callbacks.size() - 1));
    });
    hle(lib, 0x05DB22CE, "sceGeUnsetCallback", [](Ctx &c) { if (arg(c, 0) < g_callbacks.size()) g_callbacks[arg(c, 0)] = {}; ret(c, 0); });

    lib = "sceDisplay";
    hle(lib, 0x0E20F177, "sceDisplaySetMode", [](Ctx &c) { ret(c, 0); });
    hle(lib, 0x289D82FE, "sceDisplaySetFrameBuf", [](Ctx &c) {
        g_frame_address = arg(c, 0);
        if (arg(c, 1)) g_frame_stride = arg(c, 1);
        g_frame_format = arg(c, 2) & 3;
        ret(c, 0);
    });
    hle(lib, 0xDBA6C4C4, "sceDisplayGetFramePerSec", [](Ctx &c) { c.fpr[0] = 59.9400599f; });
    hle(lib, 0x9C6EAAD7, "sceDisplayGetVcount", [](Ctx &c) { ret(c, u32(vblank_count())); });
    hle(lib, 0x210EAB3A, "sceDisplayGetAccumulatedHcount", [](Ctx &c) { ret(c, u32(vblank_count() * 286)); });
    hle(lib, 0x984C27E7, "sceDisplayWaitVblankStart", [](Ctx &c) { ret(c, 0); wait_vblank(c); });
}

void ge_present() {
    ++g_epoch;
    if (g_seen.size() > 4096) g_seen.clear();
    for (auto it = g_textures.begin(); it != g_textures.end();)
        if (it->second.used + 120 < vblank_count()) { gpu::release(it->second.id); it = g_textures.erase(it); } else ++it;
    if (!g_frame_address) return gpu::present(0, nullptr, 0, 0);
    if (in_vram(g_frame_address) && gpu::has_target(g_frame_address & 0x1FFFFFu)) return gpu::present(g_frame_address & 0x1FFFFFu, nullptr, 0, 0);
    // Nothing was drawn there by the GE, so the CPU wrote the picture.
    const u32 bpp = g_frame_format == 3 ? 4 : 2;
    static std::vector<u32> pixels(480 * 272);
    for (u32 y = 0; y < 272; ++y)
        if (const u8 *line = mem().raw_pointer(g_frame_address + y * g_frame_stride * bpp, 480 * bpp))
            for (u32 x = 0; x < 480; ++x) pixels[y * 480 + x] = expand(bpp == 4 ? load32(line + x * 4) : load16(line + x * 2), g_frame_format);
    gpu::present(0, pixels.data(), 480, 272);
}

}  // namespace circuit
