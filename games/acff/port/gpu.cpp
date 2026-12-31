// SDL's GPU API underneath, on Vulkan. Draws are collected for the whole frame and submitted together.
#include "gpu.h"

#include "ge_frag_spv.h"
#include "probe_frag_spv.h"
#include "probe_vert_spv.h"
#include "ge_vert_spv.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

namespace circuit::gpu {
namespace {

constexpr u32 kTargetTexture = 0x80000000;  // marks a texture ID that is really a target's address

struct Uniforms {
    s32 flags[4], alpha_test[4], color_ref[4], color_mask[4];
    float env[4], fog[4], source_scale[4];
};
struct Op {
    enum { Draw, Snapshot, Copy, Probe } kind;
    State state;
    u32 first, count;  // Snapshot and Copy: width and height, Probe: where to look
    u32 to;            // Snapshot: texture ID, Copy: target
};
struct Target { SDL_GPUTexture *texture; };

SDL_GPUDevice *g_device = nullptr;
SDL_Window *g_window = nullptr;
SDL_GPUShader *g_vertex_shader = nullptr, *g_fragment_shader = nullptr;
SDL_GPUSampler *g_samplers[8] = {};
SDL_GPUBuffer *g_vertices = nullptr;
SDL_GPUTransferBuffer *g_vertices_upload = nullptr;
u32 g_vertices_size = 0;
SDL_GPUTexture *g_white = nullptr, *g_picture = nullptr, *g_shown = nullptr;
SDL_GPUTextureFormat g_depth_format;
SDL_GPUCommandBuffer *g_uploads = nullptr;  // textures decoded since the last flush
SDL_GPUCopyPass *g_upload_pass = nullptr;
std::map<u32, SDL_GPUTexture *> g_textures;
std::map<u32, Target> g_targets, g_depths;
std::map<std::vector<u32>, SDL_GPUGraphicsPipeline *> g_pipelines;
std::vector<Op> g_ops;
std::vector<Vertex> g_frame_vertices;
std::vector<u32> g_snapshots;
u32 g_next_texture = 1;
int g_scale = 1;
float g_aspect = 480.f / 272.f;
u32 g_margin_x = 0, g_margin_y = 0;  // in host pixels
constexpr u32 kProbe = 64;  // the largest depth read, only 16x16 has been seen
SDL_GPUGraphicsPipeline *g_probe_pipeline = nullptr;
SDL_GPUTexture *g_probe = nullptr;
SDL_GPUTransferBuffer *g_probe_download = nullptr;
SDL_GPUFence *g_probe_fence = nullptr;
std::vector<u16> g_probe_values;
u32 g_probe_w = 0, g_probe_h = 0;
float g_shown_w = 480, g_shown_h = 272;
u32 g_picture_w = 0, g_picture_h = 0;

SDL_GPUTexture *make_texture(SDL_GPUTextureFormat format, u32 w, u32 h, SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = usage;
    info.width = w;
    info.height = h;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    SDL_GPUTexture *t = SDL_CreateGPUTexture(g_device, &info);
    if (!t) SDL_Log("[gpu] texture %ux%u: %s", w, h, SDL_GetError());
    return t;
}

// How many host pixels this many PSP pixels are with the margin around them.
u32 host_w(u32 w) { return w * u32(g_scale) + 2 * g_margin_x; }
u32 host_h(u32 h) { return h * u32(g_scale) + 2 * g_margin_y; }

SDL_GPUTexture *make_target() {
    SDL_GPUTexture *t = make_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, host_w(u32(kSize)), host_h(u32(kSize)), SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    // Fresh video memory holds anything, and the game may show a buffer before it has filled it.
    if (t) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_device);
        SDL_GPUColorTargetInfo c{};
        c.texture = t;
        c.load_op = SDL_GPU_LOADOP_CLEAR;
        c.store_op = SDL_GPU_STOREOP_STORE;
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &c, 1, nullptr));
        SDL_SubmitGPUCommandBuffer(cmd);
    }
    return t;
}

SDL_GPUShader *make_shader(const u32 *code, std::size_t size, SDL_GPUShaderStage stage) {
    SDL_GPUShaderCreateInfo info{};
    info.code = reinterpret_cast<const u8 *>(code);
    info.code_size = size;
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.stage = stage;
    info.num_samplers = info.num_uniform_buffers = stage == SDL_GPU_SHADERSTAGE_FRAGMENT ? 1 : 0;
    return SDL_CreateGPUShader(g_device, &info);
}

SDL_GPUCompareOp compare(u32 func) {
    constexpr SDL_GPUCompareOp ops[8] = {SDL_GPU_COMPAREOP_NEVER, SDL_GPU_COMPAREOP_ALWAYS, SDL_GPU_COMPAREOP_EQUAL, SDL_GPU_COMPAREOP_NOT_EQUAL,
                                         SDL_GPU_COMPAREOP_LESS, SDL_GPU_COMPAREOP_LESS_OR_EQUAL, SDL_GPU_COMPAREOP_GREATER, SDL_GPU_COMPAREOP_GREATER_OR_EQUAL};
    return ops[func & 7];
}

SDL_GPUStencilOp stencil_op(u32 op) {
    constexpr SDL_GPUStencilOp ops[6] = {SDL_GPU_STENCILOP_KEEP, SDL_GPU_STENCILOP_ZERO, SDL_GPU_STENCILOP_REPLACE, SDL_GPU_STENCILOP_INVERT,
                                         SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP, SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP};
    return op < 6 ? ops[op] : SDL_GPU_STENCILOP_KEEP;
}

SDL_GPUBlendFactor factor(u32 f, bool source) {
    switch (f) {
        case 0: return source ? SDL_GPU_BLENDFACTOR_DST_COLOR : SDL_GPU_BLENDFACTOR_SRC_COLOR;
        case 1: return source ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR : SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
        case 2: case 6: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;  // 6 and 7 are doubled, the shader does that
        case 3: case 7: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        case 4: case 8: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
        case 5: case 9: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
        // The shader has already multiplied by the source's fixed color, the target's is the blend constant.
        default: return source ? SDL_GPU_BLENDFACTOR_ONE : SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    }
}

SDL_GPUGraphicsPipeline *pipeline(const State &s) {
    const bool stencil = s.stencil_test || (s.clear && (s.color_mask & 8));
    const std::vector<u32> key{s.color_mask, s.depth_test, s.depth_test ? s.depth_func : 1u, s.depth_write, s.cull, s.cull_ccw,
                               s.blend ? 1u + s.blend_src + s.blend_dst * 16u + s.blend_op * 256u : 0u, stencil, s.clear,
                               stencil && !s.clear ? s.stencil_func | s.stencil_fail << 4 | s.stencil_zfail << 8 | s.stencil_pass << 12 | u32(s.stencil_mask) << 16 : 0u};
    if (const auto it = g_pipelines.find(key); it != g_pipelines.end()) return it->second;

    const SDL_GPUVertexBufferDescription buffer{0, sizeof(Vertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    const SDL_GPUVertexAttribute attributes[] = {
        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(Vertex, x)},
        {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Vertex, u)},
        {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(Vertex, color)},
        {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(Vertex, specular)},
        {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT, offsetof(Vertex, fog)},
        {5, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(Vertex, bounds)},
    };
    SDL_GPUColorTargetDescription color{};
    color.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    auto &b = color.blend_state;
    b.enable_color_write_mask = true;
    b.color_write_mask = SDL_GPUColorComponentFlags(s.color_mask & (s.clear ? 15 : 7));  // alpha is the stencil, see draw()
    b.enable_blend = s.blend;
    constexpr SDL_GPUBlendOp ops[6] = {SDL_GPU_BLENDOP_ADD, SDL_GPU_BLENDOP_SUBTRACT, SDL_GPU_BLENDOP_REVERSE_SUBTRACT, SDL_GPU_BLENDOP_MIN, SDL_GPU_BLENDOP_MAX, SDL_GPU_BLENDOP_SUBTRACT};
    b.color_blend_op = b.alpha_blend_op = ops[std::min<u32>(s.blend_op, 5)];
    b.src_color_blendfactor = factor(s.blend_src, true);
    b.dst_color_blendfactor = factor(s.blend_dst, false);
    b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = g_vertex_shader;
    info.fragment_shader = g_fragment_shader;
    info.vertex_input_state = {&buffer, 1, attributes, 6};
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.cull_mode = s.cull ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.front_face = s.cull_ccw ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = false;  // the PSP clamps depth instead of clipping
    auto &d = info.depth_stencil_state;
    d.enable_depth_test = s.depth_test;
    d.enable_depth_write = s.depth_write;
    d.compare_op = compare(s.depth_func);
    d.enable_stencil_test = stencil;
    d.compare_mask = s.clear ? 0xFF : s.stencil_mask;
    d.write_mask = 0xFF;
    SDL_GPUStencilOpState op{};
    op.compare_op = s.clear ? SDL_GPU_COMPAREOP_ALWAYS : compare(s.stencil_func);
    op.fail_op = s.clear ? SDL_GPU_STENCILOP_REPLACE : stencil_op(s.stencil_fail);
    op.depth_fail_op = s.clear ? SDL_GPU_STENCILOP_REPLACE : stencil_op(s.stencil_zfail);
    op.pass_op = s.clear ? SDL_GPU_STENCILOP_REPLACE : stencil_op(s.stencil_pass);
    d.front_stencil_state = d.back_stencil_state = op;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = 1;
    info.target_info.depth_stencil_format = g_depth_format;
    info.target_info.has_depth_stencil_target = true;
    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(g_device, &info);
    if (!p) SDL_Log("[gpu] pipeline: %s", SDL_GetError());
    return g_pipelines[key] = p;
}

void copy_rgba(SDL_GPUCopyPass *pass, SDL_GPUTexture *to, const u32 *rgba, u32 w, u32 h) {
    const SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, w * h * 4, 0};
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(g_device, &info);
    if (!buffer) return;
    if (void *p = SDL_MapGPUTransferBuffer(g_device, buffer, false)) {
        std::memcpy(p, rgba, std::size_t(w) * h * 4);
        SDL_UnmapGPUTransferBuffer(g_device, buffer);
        const SDL_GPUTextureTransferInfo from{buffer, 0, w, h};
        SDL_GPUTextureRegion region{};
        region.texture = to;
        region.w = w;
        region.h = h;
        region.d = 1;
        SDL_UploadToGPUTexture(pass, &from, &region, true);
    }
    SDL_ReleaseGPUTransferBuffer(g_device, buffer);
}

void submit_uploads() {
    if (!g_uploads) return;
    SDL_EndGPUCopyPass(g_upload_pass);
    SDL_SubmitGPUCommandBuffer(g_uploads);
    g_uploads = nullptr;
}

SDL_GPUCopyPass *upload_pass() {
    if (!g_uploads) {
        g_uploads = SDL_AcquireGPUCommandBuffer(g_device);
        g_upload_pass = SDL_BeginGPUCopyPass(g_uploads);
    }
    return g_upload_pass;
}

SDL_GPUTexture *texture_for(u32 id) {
    if (id & kTargetTexture) return g_targets[id & ~kTargetTexture].texture;
    const auto it = g_textures.find(id);
    return it != g_textures.end() && it->second ? it->second : g_white;
}

Uniforms uniforms(const State &s) {
    Uniforms u{};
    const bool double_alpha = s.blend && (s.blend_src == 6 || s.blend_src == 7 || s.blend_dst == 6 || s.blend_dst == 7);
    u.flags[0] = (s.texture ? 1 : 0) | (s.texture_alpha ? 2 : 0) | (s.double_color ? 4 : 0) | (s.alpha_test ? 8 : 0) | (s.color_test ? 16 : 0) | (s.fog ? 32 : 0) | (double_alpha ? 64 : 0);
    u.flags[1] = s.texture_func;
    u.flags[2] = s.alpha_func;
    u.flags[3] = s.color_func;
    u.alpha_test[0] = s.alpha_ref;
    u.alpha_test[1] = s.alpha_mask;
    const bool fixed = s.blend && s.blend_src >= 10;
    for (int i = 0; i < 3; ++i) {
        u.color_ref[i] = s32((s.color_ref >> (i * 8)) & 255);
        u.color_mask[i] = s32((s.color_mask_test >> (i * 8)) & 255);
        u.env[i] = float((s.env_color >> (i * 8)) & 255) / 255.f;
        u.fog[i] = float((s.fog_color >> (i * 8)) & 255) / 255.f;
        u.source_scale[i] = fixed ? float((s.blend_fix_a >> (i * 8)) & 255) / 255.f : 1.f;
    }
    return u;
}

// Depth can't be downloaded directly with a stencil next to it, so draw it into a small float texture first.
void probe(SDL_GPUCommandBuffer *cmd, const Op &op) {
    SDL_GPUColorTargetInfo color{};
    color.texture = g_probe;
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &color, 1, nullptr);
    SDL_BindGPUGraphicsPipeline(pass, g_probe_pipeline);
    const SDL_GPUTextureSamplerBinding image{g_depths[op.state.depth].texture, g_samplers[6]};
    SDL_BindGPUFragmentSamplers(pass, 0, &image, 1);
    const s32 where[4] = {s32(op.first) * g_scale + s32(g_margin_x), s32(op.count) * g_scale + s32(g_margin_y), g_scale, 0};
    SDL_PushGPUFragmentUniformData(cmd, 0, where, sizeof where);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region{};
    region.texture = g_probe;
    region.w = region.h = kProbe;
    region.d = 1;
    const SDL_GPUTextureTransferInfo to{g_probe_download, 0, kProbe, kProbe};
    SDL_DownloadFromGPUTexture(copy, &region, &to);
    SDL_EndGPUCopyPass(copy);
}

void flush() {
    submit_uploads();
    if (g_ops.empty()) return;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    const u32 bytes = u32(g_frame_vertices.size() * sizeof(Vertex));
    if (bytes > g_vertices_size) {
        SDL_ReleaseGPUBuffer(g_device, g_vertices);
        SDL_ReleaseGPUTransferBuffer(g_device, g_vertices_upload);
        g_vertices_size = std::max(bytes * 2, 1u << 20);
        const SDL_GPUBufferCreateInfo buffer{SDL_GPU_BUFFERUSAGE_VERTEX, g_vertices_size, 0};
        const SDL_GPUTransferBufferCreateInfo upload{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, g_vertices_size, 0};
        g_vertices = SDL_CreateGPUBuffer(g_device, &buffer);
        g_vertices_upload = SDL_CreateGPUTransferBuffer(g_device, &upload);
    }
    std::memcpy(SDL_MapGPUTransferBuffer(g_device, g_vertices_upload, true), g_frame_vertices.data(), bytes);
    SDL_UnmapGPUTransferBuffer(g_device, g_vertices_upload);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    const SDL_GPUTransferBufferLocation from{g_vertices_upload, 0};
    const SDL_GPUBufferRegion to{g_vertices, 0, bytes};
    SDL_UploadToGPUBuffer(copy, &from, &to, true);
    SDL_EndGPUCopyPass(copy);

    SDL_GPURenderPass *pass = nullptr;
    u32 target = ~0u, depth = ~0u;
    bool probed = false;
    for (const Op &op : g_ops) {
        const State &s = op.state;
        if (op.kind != Op::Draw) {
            if (pass) SDL_EndGPURenderPass(std::exchange(pass, nullptr));
            if (op.kind == Op::Probe) { probe(cmd, op); probed = true; continue; }
            copy = SDL_BeginGPUCopyPass(cmd);
            const SDL_GPUTextureLocation a{g_targets[s.target].texture, 0, 0, 0, 0, 0}, b{op.kind == Op::Snapshot ? g_textures[op.to] : g_targets[op.to].texture, 0, 0, 0, 0, 0};
            SDL_CopyGPUTextureToTexture(copy, &a, &b, op.first, op.count, 1, false);
            SDL_EndGPUCopyPass(copy);
            continue;
        }
        if (!pass || s.target != target || s.depth != depth) {
            if (pass) SDL_EndGPURenderPass(pass);
            target = s.target;
            depth = s.depth;
            SDL_GPUColorTargetInfo color{};
            color.texture = g_targets[target].texture;
            color.load_op = SDL_GPU_LOADOP_LOAD;
            color.store_op = SDL_GPU_STOREOP_STORE;
            SDL_GPUDepthStencilTargetInfo ds{};
            ds.texture = g_depths[depth].texture;
            ds.load_op = ds.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            ds.store_op = ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
            pass = SDL_BeginGPURenderPass(cmd, &color, 1, &ds);
            const SDL_GPUBufferBinding binding{g_vertices, 0};
            SDL_BindGPUVertexBuffers(pass, 0, &binding, 1);
        }
        SDL_GPUGraphicsPipeline *p = pipeline(s);
        if (!p) continue;
        SDL_BindGPUGraphicsPipeline(pass, p);
        const s32 left = std::max(0, s.scissor[0] * g_scale + s32(g_margin_x)), top = std::max(0, s.scissor[1] * g_scale + s32(g_margin_y));
        const SDL_Rect scissor{left, top, std::max(0, s.scissor[2] * g_scale + s32(g_margin_x) - left), std::max(0, s.scissor[3] * g_scale + s32(g_margin_y) - top)};
        SDL_SetGPUScissor(pass, &scissor);
        const auto channel = [](u32 c, int i) { return float((c >> (i * 8)) & 255) / 255.f; };
        SDL_SetGPUBlendConstants(pass, {channel(s.blend_fix_b, 0), channel(s.blend_fix_b, 1), channel(s.blend_fix_b, 2), 1});
        // Clearing alpha clears the stencil, and the value is the alpha of the clearing sprite.
        SDL_SetGPUStencilReference(pass, s.clear ? u8(g_frame_vertices[op.first].color >> 24) : s.stencil_ref);
        const SDL_GPUTextureSamplerBinding image{texture_for(s.texture), g_samplers[(s.linear ? 1 : 0) | (s.clamp_u ? 2 : 0) | (s.clamp_v ? 4 : 0)]};
        SDL_BindGPUFragmentSamplers(pass, 0, &image, 1);
        const Uniforms u = uniforms(s);
        SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
        SDL_DrawGPUPrimitives(pass, op.count, 1, op.first, 0);
    }
    if (pass) SDL_EndGPURenderPass(pass);
    if (probed) g_probe_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    else SDL_SubmitGPUCommandBuffer(cmd);
    g_ops.clear();
    g_frame_vertices.clear();
    for (const u32 id : g_snapshots) release(id);
    g_snapshots.clear();
}

bool read_texture(SDL_GPUTexture *texture, u32 w, u32 h, std::vector<u32> &out) {
    if (!texture) return false;
    const SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 4, 0};
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(g_device, &info);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.w = w;
    region.h = h;
    region.d = 1;
    const SDL_GPUTextureTransferInfo to{buffer, 0, w, h};
    SDL_DownloadFromGPUTexture(copy, &region, &to);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    SDL_WaitForGPUFences(g_device, true, &fence, 1);
    SDL_ReleaseGPUFence(g_device, fence);
    out.resize(std::size_t(w) * h);
    if (const void *p = SDL_MapGPUTransferBuffer(g_device, buffer, false)) std::memcpy(out.data(), p, out.size() * 4);
    SDL_UnmapGPUTransferBuffer(g_device, buffer);
    SDL_ReleaseGPUTransferBuffer(g_device, buffer);
    return true;
}

}  // namespace

bool open(SDL_Window *window, std::string &error) {
    g_device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    if (!g_device) { error = std::string("no Vulkan GPU: ") + SDL_GetError(); return false; }
    g_window = window;
    if (window && !SDL_ClaimWindowForGPUDevice(g_device, window)) { error = SDL_GetError(); return false; }
    g_vertex_shader = make_shader(kGeVert, sizeof kGeVert, SDL_GPU_SHADERSTAGE_VERTEX);
    g_fragment_shader = make_shader(kGeFrag, sizeof kGeFrag, SDL_GPU_SHADERSTAGE_FRAGMENT);
    if (!g_vertex_shader || !g_fragment_shader) { error = SDL_GetError(); return false; }
    // AMD has no 24-bit depth and NVIDIA is happy with either.
    g_depth_format = SDL_GPUTextureSupportsFormat(g_device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)
                         ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT : SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    for (int i = 0; i < 8; ++i) {
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = info.mag_filter = i & 1 ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
        info.address_mode_u = i & 2 ? SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE : SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        info.address_mode_v = i & 4 ? SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE : SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        g_samplers[i] = SDL_CreateGPUSampler(g_device, &info);
    }
    g_white = make_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 1, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const u32 white = ~0u;
    copy_rgba(upload_pass(), g_white, &white, 1, 1);
    g_probe = make_texture(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, kProbe, kProbe, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
    const SDL_GPUTransferBufferCreateInfo download{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, kProbe * kProbe * 4, 0};
    g_probe_download = SDL_CreateGPUTransferBuffer(g_device, &download);
    SDL_GPUColorTargetDescription probe_color{};
    probe_color.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    SDL_GPUGraphicsPipelineCreateInfo probe_info{};
    probe_info.vertex_shader = make_shader(kProbeVert, sizeof kProbeVert, SDL_GPU_SHADERSTAGE_VERTEX);
    probe_info.fragment_shader = make_shader(kProbeFrag, sizeof kProbeFrag, SDL_GPU_SHADERSTAGE_FRAGMENT);
    probe_info.target_info.color_target_descriptions = &probe_color;
    probe_info.target_info.num_color_targets = 1;
    g_probe_pipeline = SDL_CreateGPUGraphicsPipeline(g_device, &probe_info);
    if (!g_probe_pipeline) { error = SDL_GetError(); return false; }
    // The game keeps its own time, so waiting for a 60 Hz screen on top would only make it stutter.
    if (window && SDL_WindowSupportsGPUPresentMode(g_device, window, SDL_GPU_PRESENTMODE_MAILBOX))
        SDL_SetGPUSwapchainParameters(g_device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, SDL_GPU_PRESENTMODE_MAILBOX);
    return true;
}

void close() {
    if (!g_device) return;
    submit_uploads();
    SDL_WaitForGPUIdle(g_device);
    if (g_window) SDL_ReleaseWindowFromGPUDevice(g_device, g_window);
    // The driver frees whatever is left with the device, and the process ends right after.
    SDL_DestroyGPUDevice(std::exchange(g_device, nullptr));
}

void set_size(int scale, float aspect) {
    aspect = std::clamp(aspect, 0.3f, 7.f);  // past this a target at 8x is bigger than the 16384 pixels a GPU can do
    if (scale == g_scale && aspect == g_aspect) return;
    const auto extra = [&](float wanted, int psp) { return u32(std::max(0.f, (wanted - float(psp * scale)) / 2 + 0.5f)); };
    const u32 margin_x = extra(float(272 * scale) * aspect, 480), margin_y = extra(float(480 * scale) / aspect, 272);
    g_aspect = aspect;
    if (scale == g_scale && margin_x == g_margin_x && margin_y == g_margin_y) return;
    flush();
    const u32 old_w = host_w(480), old_h = host_h(272);
    g_scale = scale;
    g_margin_x = margin_x;
    g_margin_y = margin_y;
    // Keep the pictures, otherwise the screen goes black for as long as the window is being resized.
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    for (auto &[address, t] : g_targets) {
        SDL_GPUTexture *old = std::exchange(t.texture, make_target());
        SDL_GPUBlitInfo blit{};
        blit.source.texture = old;
        blit.source.w = old_w;
        blit.source.h = old_h;
        blit.destination.texture = t.texture;
        blit.destination.w = host_w(480);
        blit.destination.h = host_h(272);
        blit.load_op = SDL_GPU_LOADOP_LOAD;
        blit.filter = SDL_GPU_FILTER_LINEAR;
        if (old && t.texture) SDL_BlitGPUTexture(cmd, &blit);
        SDL_ReleaseGPUTexture(g_device, old);
    }
    SDL_SubmitGPUCommandBuffer(cmd);
    for (auto &[address, t] : g_depths) SDL_ReleaseGPUTexture(g_device, t.texture);
    g_depths.clear();
    g_shown = nullptr;
}

Margin margin() { return {float(g_margin_x) / float(g_scale), float(g_margin_y) / float(g_scale)}; }

u32 upload(const u32 *rgba, u32 width, u32 height) {
    SDL_GPUTexture *t = make_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, width, height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (t) copy_rgba(upload_pass(), t, rgba, width, height);
    g_textures[g_next_texture] = t;
    return g_next_texture++;
}

void release(u32 texture) {
    const auto it = g_textures.find(texture);
    if (it == g_textures.end()) return;
    SDL_ReleaseGPUTexture(g_device, it->second);
    g_textures.erase(it);
}

bool has_target(u32 address) { return g_targets.contains(address); }

u32 target_texture(u32 address, u32 drawing_to, Mapping &map, u32 width, u32 height) {
    if (!g_targets.contains(address)) return 0;
    const auto mapped = [&](u32 w, u32 h) {
        map = {float(width * u32(g_scale)) / float(w), float(height * u32(g_scale)) / float(h), float(g_margin_x) / float(w), float(g_margin_y) / float(h)};
    };
    mapped(host_w(u32(kSize)), host_h(u32(kSize)));
    if (address != drawing_to) return kTargetTexture | address;
    // Reading what's being drawn to needs a copy.
    const u32 w = host_w(std::min(width, u32(kSize))), h = host_h(std::min(height, u32(kSize))), id = g_next_texture++;
    g_textures[id] = make_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    mapped(w, h);
    Op op{Op::Snapshot, {}, w, h, id};
    op.state.target = address;
    g_ops.push_back(op);
    g_snapshots.push_back(id);
    return id;
}

void draw(const State &state, const std::vector<Vertex> &triangles) {
    if (!g_targets.contains(state.target)) g_targets[state.target] = {make_target()};
    if (!g_depths.contains(state.depth)) g_depths[state.depth] = {make_texture(g_depth_format, host_w(u32(kSize)), host_h(u32(kSize)), SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)};
    g_ops.push_back({Op::Draw, state, u32(g_frame_vertices.size()), u32(triangles.size()), 0});
    g_frame_vertices.insert(g_frame_vertices.end(), triangles.begin(), triangles.end());
}

void copy_target(u32 from, u32 to, u32 width, u32 height) {
    if (!g_targets.contains(to)) g_targets[to] = {make_target()};
    Op op{Op::Copy, {}, host_w(width), host_h(height), to};
    op.state.target = from;
    g_ops.push_back(op);
}

const std::vector<u16> &read_depth(u32 address, u32 x, u32 y, u32 width, u32 height) {
    static const std::vector<u16> none;
    if (!g_depths.contains(address) || width > kProbe || height > kProbe) return none;
    if (g_probe_fence && SDL_QueryGPUFence(g_device, g_probe_fence)) {
        if (const auto *p = static_cast<const float *>(SDL_MapGPUTransferBuffer(g_device, g_probe_download, false))) {
            g_probe_values.resize(std::size_t(g_probe_w) * g_probe_h);
            for (u32 row = 0; row < g_probe_h; ++row)
                for (u32 column = 0; column < g_probe_w; ++column) g_probe_values[row * g_probe_w + column] = u16(std::clamp(p[row * kProbe + column], 0.f, 1.f) * 65535.f);
            SDL_UnmapGPUTransferBuffer(g_device, g_probe_download);
        }
        SDL_ReleaseGPUFence(g_device, std::exchange(g_probe_fence, nullptr));
    }
    if (!g_probe_fence) {
        g_probe_w = width;
        g_probe_h = height;
        Op op{Op::Probe, {}, x, y, 0};
        op.state.depth = address;
        g_ops.push_back(op);
    }
    return g_probe_values;
}

void present(u32 address, const u32 *pixels, u32 width, u32 height) {
    float w = 480, h = 272;
    if (pixels) {
        if (width != g_picture_w || height != g_picture_h) {
            SDL_ReleaseGPUTexture(g_device, g_picture);
            g_picture = make_texture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, g_picture_w = width, g_picture_h = height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        }
        copy_rgba(upload_pass(), g_picture, pixels, width, height);
        g_shown = g_picture;
        w = float(width);
        h = float(height);
    } else if (const auto it = g_targets.find(address); it != g_targets.end()) {
        g_shown = it->second.texture;
        w = float(host_w(480));
        h = float(host_h(272));
    }
    g_shown_w = w;
    g_shown_h = h;
    flush();
    if (!g_window) return;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    SDL_GPUTexture *screen = nullptr;
    u32 sw = 0, sh = 0;
    if (SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_window, &screen, &sw, &sh) && screen) {
        const float fit = std::min(float(sw) / w, float(sh) / h);
        // The margin is whole pixels, so a picture made for this window can still be a hair off its shape.
        const bool fills = !pixels && std::fabs(float(sw) / float(sh) - g_aspect) < 0.01f;
        const u32 dw = fills ? sw : std::min(sw, u32(w * fit + 0.5f)), dh = fills ? sh : std::min(sh, u32(h * fit + 0.5f));
        SDL_GPUBlitInfo blit{};
        blit.source.texture = g_shown ? g_shown : g_white;
        blit.source.w = g_shown ? u32(w) : 1;
        blit.source.h = g_shown ? u32(h) : 1;
        blit.destination.texture = screen;
        blit.destination.x = (sw - dw) / 2;
        blit.destination.y = (sh - dh) / 2;
        blit.destination.w = g_shown ? dw : 0;
        blit.destination.h = g_shown ? dh : 0;
        blit.load_op = SDL_GPU_LOADOP_CLEAR;
        blit.clear_color = {0, 0, 0, 1};
        blit.filter = SDL_GPU_FILTER_LINEAR;
        if (g_shown) SDL_BlitGPUTexture(cmd, &blit);
    }
    SDL_SubmitGPUCommandBuffer(cmd);
}

bool screenshot(const std::filesystem::path &path) {
    const u32 w = u32(g_shown_w), h = u32(g_shown_h);
    std::vector<u32> pixels;
    if (!read_texture(g_shown, w, h, pixels)) return false;
    for (u32 &p : pixels) p |= 0xFF000000u;
    SDL_Surface *s = SDL_CreateSurfaceFrom(int(w), int(h), SDL_PIXELFORMAT_RGBA32, pixels.data(), int(w * 4));
    const bool ok = s && SDL_SavePNG(s, path.string().c_str());
    SDL_DestroySurface(s);
    return ok;
}

}  // namespace circuit::gpu
