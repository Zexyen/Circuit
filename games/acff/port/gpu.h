// The host GPU: takes triangles that are already in clip space and draws them into the PSP's framebuffers.
#pragma once

#include "psp.h"

struct SDL_Window;

namespace circuit::gpu {

struct Vertex {
    float x, y, z, w;
    float u, v, q;
    u32 color, specular;
    float fog;
    float bounds[4] = {-1e9f, -1e9f, 1e9f, 1e9f};  // the texture is read no further than this: left, top, right, bottom
};

struct State {
    u32 target = 0;  // framebuffer and depth buffer, as offsets in VRAM
    u32 depth = 0;
    u16 stride = 512;
    u8 format = 3;
    bool depth_test = false, depth_write = false, blend = false, stencil_test = false, clear = false, cull = false, cull_ccw = false;
    u8 depth_func = 1;
    u8 blend_src = 0, blend_dst = 0, blend_op = 0;
    u32 blend_fix_a = 0, blend_fix_b = 0;
    u8 stencil_func = 1, stencil_ref = 0, stencil_mask = 0xFF, stencil_fail = 0, stencil_zfail = 0, stencil_pass = 0;
    u8 color_mask = 0xF;
    s32 scissor[4] = {0, 0, 480, 272};
    // texture: 0 for none, otherwise what upload() or target_texture() gave
    u32 texture = 0;
    bool linear = false, clamp_u = false, clamp_v = false;
    // fragment stage
    bool texture_alpha = false, double_color = false, alpha_test = false, color_test = false, fog = false;
    u8 texture_func = 0, alpha_func = 0, alpha_ref = 0, alpha_mask = 0xFF, color_func = 0;
    u32 color_ref = 0, color_mask_test = 0, env_color = 0, fog_color = 0;
};

bool open(SDL_Window *window, std::string &error);
void close();
// `aspect` is the shape of the picture. The PSP's screen sits in the middle of it, with a margin on two sides.
void set_size(int scale, float aspect);
struct Margin { float x, y; };
Margin margin();  // on each side, in PSP pixels
constexpr float kSize = 512;  // PSP pixels a target covers in both directions, without the margin
u32 upload(const u32 *rgba, u32 width, u32 height);
void release(u32 texture);
// Turns the game's texture coordinates into the host's, u * scale_u + offset_u.
struct Mapping { float scale_u = 1, scale_v = 1, offset_u = 0, offset_v = 0; };
// The framebuffer at `address` as a texture, or 0 if nothing was drawn there.
u32 target_texture(u32 address, u32 drawing_to, Mapping &map, u32 width, u32 height);
bool has_target(u32 address);
void draw(const State &state, const std::vector<Vertex> &triangles);
// Copies the top left of one target to another, making it if needed.
void copy_target(u32 from, u32 to, u32 width, u32 height);
// 16-bit depth values from the last time this was asked, so the GPU never has to be waited for.
const std::vector<u16> &read_depth(u32 address, u32 x, u32 y, u32 width, u32 height);
// Shows the framebuffer at `address`, or `pixels` when the game wrote the picture itself.
void present(u32 address, const u32 *pixels, u32 width, u32 height);
bool screenshot(const std::filesystem::path &path);

}  // namespace circuit::gpu
