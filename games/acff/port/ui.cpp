#include "ui.h"

#include "embedded.h"
#include "gpu.h"
#include "settings.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace circuit::ui {
namespace {

struct Color { u8 r, g, b, a = 255; };
constexpr Color kPaper{229, 229, 229}, kGrid{205, 209, 207}, kStrip{101, 126, 116}, kRed{204, 4, 12}, kInk{18, 20, 22}, kFaint{120, 128, 126}, kWhite{255, 255, 255},
    kButton{108, 140, 226}, kSelected{164, 228, 255}, kDark{6, 12, 14}, kTeal{72, 196, 196}, kGood{16, 130, 70};

struct Rect {
    float x, y, w, h;
    bool has(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

// ---------------------------------------------------------------- canvas, in units of a 1280x720 screen

std::vector<u32> g_pixels;
int g_w = 1280, g_h = 720;
float g_s = 1;

void put(int x, int y, Color c, float cover = 1) {
    if (x < 0 || y < 0 || x >= g_w || y >= g_h) return;
    u32 &p = g_pixels[std::size_t(y) * std::size_t(g_w) + std::size_t(x)];
    const float a = float(c.a) / 255.f * cover;
    const auto mix = [&](int shift, u8 v) { const float old = float(p >> shift & 255); return u32(old + (float(v) - old) * a + 0.5f) << shift; };
    p = mix(0, c.r) | mix(8, c.g) | mix(16, c.b) | 0xFF000000u;
}

void fill(Rect r, Color left, Color right) {
    const int x0 = int(r.x * g_s), x1 = int((r.x + r.w) * g_s), y0 = int(r.y * g_s), y1 = int((r.y + r.h) * g_s);
    for (int x = std::max(0, x0); x < std::min(g_w, x1); ++x) {
        const float t = float(x - x0) / float(std::max(1, x1 - x0));
        const auto lerp = [&](u8 a, u8 b) { return u8(float(a) + (float(b) - float(a)) * t); };
        const Color c{lerp(left.r, right.r), lerp(left.g, right.g), lerp(left.b, right.b), lerp(left.a, right.a)};
        for (int y = std::max(0, y0); y < std::min(g_h, y1); ++y) put(x, y, c);
    }
}
void fill(Rect r, Color c) { fill(r, c, c); }
void frame(Rect r, Color c, float t = 2) {
    fill({r.x, r.y, r.w, t}, c);
    fill({r.x, r.y + r.h - t, r.w, t}, c);
    fill({r.x, r.y, t, r.h}, c);
    fill({r.x + r.w - t, r.y, t, r.h}, c);
}

// A red tab with a slanted right edge, like the headings in the game.
void tab(float x, float y, float w, float h, Color c) {
    for (float row = 0; row < h * g_s; ++row) fill({x, y + row / g_s, w - row / g_s * 0.8f, 1.f / g_s}, c);
}

struct Font { stbtt_fontinfo info; std::vector<u8> owned; bool ok = false; };
Font g_fonts[3];  // wide, text, Japanese

void load_fonts() {
    if (g_fonts[0].ok) return;
    g_fonts[0].ok = stbtt_InitFont(&g_fonts[0].info, kFontWide, 0) != 0;
    g_fonts[1].ok = stbtt_InitFont(&g_fonts[1].info, kFontText, 0) != 0;
    // Team names can be Japanese and the bundled fonts aren't, so borrow one from the system if it has it.
    for (const char *path : {"/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
                             "C:/Windows/Fonts/YuGothM.ttc", "C:/Windows/Fonts/msgothic.ttc"}) {
        std::ifstream in(path, std::ios::binary);
        if (!in) continue;
        g_fonts[2].owned.assign(std::istreambuf_iterator<char>(in), {});
        g_fonts[2].ok = stbtt_InitFont(&g_fonts[2].info, g_fonts[2].owned.data(), std::max(0, stbtt_GetFontOffsetForIndex(g_fonts[2].owned.data(), 0))) != 0;
        if (g_fonts[2].ok) break;
    }
}

struct Glyph { std::vector<u8> cover; int w = 0, h = 0, x = 0, y = 0; float advance = 0; };
const Glyph &glyph(int font, float size, u32 cp) {
    static std::map<std::tuple<int, int, u32>, Glyph> cache;
    const auto [it, fresh] = cache.try_emplace({font, int(size * 4), cp});
    if (fresh) {
        if (!stbtt_FindGlyphIndex(&g_fonts[font].info, int(cp)) && g_fonts[2].ok) font = 2;
        const auto *info = &g_fonts[font].info;
        const float scale = stbtt_ScaleForPixelHeight(info, size);
        int advance = 0, bearing = 0;
        stbtt_GetCodepointHMetrics(info, int(cp), &advance, &bearing);
        Glyph &g = it->second;
        g.advance = float(advance) * scale;
        if (u8 *bits = stbtt_GetCodepointBitmap(info, scale, scale, int(cp), &g.w, &g.h, &g.x, &g.y)) {
            g.cover.assign(bits, bits + g.w * g.h);
            stbtt_FreeBitmap(bits, nullptr);
        }
    }
    return it->second;
}

enum Align { Left, Center, Right };
float text(float x, float y, float size, const std::string &s, Color c, int font = 1, Align align = Left, float limit = 0, bool draw = true) {
    std::vector<u32> cps;
    const char *p = s.c_str();
    for (std::size_t n = s.size(); n;) { const u32 cp = SDL_StepUTF8(&p, &n); if (!cp) break; if (cp >= 32) cps.push_back(cp); }
    const float px = size * g_s;
    float width = 0;
    for (const u32 cp : cps) width += glyph(font, px, cp).advance;
    if (!draw) return width / g_s;
    float at = x * g_s - (align == Center ? width / 2 : align == Right ? width : 0);
    const float start = at;
    int ascent = 0;
    stbtt_GetFontVMetrics(&g_fonts[font].info, &ascent, nullptr, nullptr);
    const float base = y * g_s + float(ascent) * stbtt_ScaleForPixelHeight(&g_fonts[font].info, px);
    for (const u32 cp : cps) {
        const Glyph &g = glyph(font, px, cp);
        if (limit && at + g.advance - start > limit * g_s) break;
        for (int j = 0; j < g.h; ++j)
            for (int i = 0; i < g.w; ++i)
                if (const u8 v = g.cover[std::size_t(j * g.w + i)]) put(int(at) + g.x + i, int(base) + g.y + j, c, float(v) / 255.f);
        at += g.advance;
    }
    return width / g_s;
}

struct Image { int w = 0, h = 0; std::vector<u32> pixels; };
Image load_image(SDL_IOStream *io) {
    Image out;
    SDL_Surface *raw = io ? SDL_LoadPNG_IO(io, true) : nullptr;
    if (SDL_Surface *s = raw ? SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGBA32) : nullptr) {
        out.w = s->w;
        out.h = s->h;
        for (int y = 0; y < s->h; ++y) {
            const auto *row = reinterpret_cast<const u32 *>(static_cast<const u8 *>(s->pixels) + y * s->pitch);
            out.pixels.insert(out.pixels.end(), row, row + s->w);
        }
        SDL_DestroySurface(s);
    }
    SDL_DestroySurface(raw);
    return out;
}
void image(Rect r, const Image &img) {
    if (img.pixels.empty()) return;
    const int x0 = int(r.x * g_s), y0 = int(r.y * g_s), w = int(r.w * g_s), h = int(r.h * g_s);
    // Averages everything behind each pixel, otherwise the logo gets jagged edges when it's shrunk.
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int left = x * img.w / w, right = std::max(left + 1, (x + 1) * img.w / w);
            const int top = y * img.h / h, bottom = std::max(top + 1, (y + 1) * img.h / h);
            u32 r = 0, g = 0, b = 0, a = 0;
            for (int j = top; j < bottom; ++j)
                for (int i = left; i < right; ++i) {
                    const u32 p = img.pixels[std::size_t(j) * std::size_t(img.w) + std::size_t(i)], alpha = p >> 24;
                    r += (p & 255) * alpha;
                    g += (p >> 8 & 255) * alpha;
                    b += (p >> 16 & 255) * alpha;
                    a += alpha;
                }
            if (a) put(x0 + x, y0 + y, {u8(r / a), u8(g / a), u8(b / a), u8(a / u32((right - left) * (bottom - top)))});
        }
}

// ---------------------------------------------------------------- input

struct Input {
    bool up = false, down = false, left = false, right = false, cross = false, circle = false, l = false, r = false, enter = false, escape = false, settings = false, erase = false;
    bool clicked = false, moved = false, right_click = false;
    float x = -1, y = -1;
    SDL_Scancode key = SDL_SCANCODE_UNKNOWN;
};
u32 g_held = 0, g_repeat_at = 0, g_frames = 0;
bool g_quit = false;

Input read_input() {
    Input in;
    static float mouse_x = -1, mouse_y = -1;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        host_event(e);
        if (e.type == SDL_EVENT_QUIT) g_quit = true;
        if (e.type == SDL_EVENT_KEY_DOWN) {
            if (!e.key.repeat) in.key = e.key.scancode;
            switch (e.key.scancode) {
                case SDL_SCANCODE_UP: in.up = true; break;
                case SDL_SCANCODE_DOWN: in.down = true; break;
                case SDL_SCANCODE_LEFT: in.left = true; break;
                case SDL_SCANCODE_RIGHT: in.right = true; break;
                case SDL_SCANCODE_TAB: in.r = true; break;
                case SDL_SCANCODE_RETURN: in.enter = !e.key.repeat && !(e.key.mod & SDL_KMOD_ALT); break;
                case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE: in.escape = !e.key.repeat; break;
                case SDL_SCANCODE_DELETE: in.erase = true; break;
                case SDL_SCANCODE_F9: in.settings = !e.key.repeat; break;
                default: break;
            }
        }
        if (e.type == SDL_EVENT_MOUSE_MOTION) { mouse_x = e.motion.x; mouse_y = e.motion.y; in.moved = true; }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) { mouse_x = e.button.x; mouse_y = e.button.y; in.clicked = true; }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_RIGHT) in.right_click = true;
        if (e.type == SDL_EVENT_MOUSE_WHEEL && e.wheel.integer_y) (e.wheel.integer_y > 0 ? in.up : in.down) = true;
    }
    host_window_to_ui(mouse_x, mouse_y, in.x, in.y);
    // Pads, and the --keys script, are polled: a press counts once, then repeats if it's held.
    const u32 now = host_pad_buttons(vblank_count() + g_frames);
    u32 fresh = now & ~g_held;
    if (now != g_held) g_repeat_at = g_frames + 24;
    else if (now & 0xF0 && g_frames >= g_repeat_at) { fresh = now & 0xF0; g_repeat_at = g_frames + 5; }
    g_held = now;
    in.up |= (fresh & 0x10) != 0;
    in.right |= (fresh & 0x20) != 0;
    in.down |= (fresh & 0x40) != 0;
    in.left |= (fresh & 0x80) != 0;
    in.l |= (fresh & 0x100) != 0;
    in.r |= (fresh & 0x200) != 0;
    in.circle = (fresh & 0x2000) != 0;
    in.cross = (fresh & 0x4000) != 0;
    return in;
}

// ---------------------------------------------------------------- the parts every screen shares

void begin(const char *title, const std::string &help) {
    load_fonts();
    host_ui_size(g_w, g_h);
    g_s = float(g_h) / 720.f;
    g_pixels.assign(std::size_t(g_w) * std::size_t(g_h), 0xFF000000u | u32(kPaper.b) << 16 | u32(kPaper.g) << 8 | kPaper.r);
    for (float x = 0; x < 1280; x += 16) fill({x, 0, 1, 720}, {kGrid.r, kGrid.g, kGrid.b, u8(std::max(0.f, 200 - x * 0.35f))});
    for (float y = 0; y < 720; y += 16) fill({0, y, 760, 1}, kGrid, {kGrid.r, kGrid.g, kGrid.b, 0});
    // The dark side with data running through it.
    fill({1010, 0, 270, 720}, kDark);
    for (int i = 0; i < 70; ++i) {
        const float seed = float(i * 7919 % 997) / 997.f, speed = 40 + 160 * float(i * 104729 % 613) / 613.f;
        const float y = std::fmod(seed * 2000 + float(SDL_GetTicks()) / 1000.f * speed, 900.f) - 120, length = 30 + 120 * seed;
        fill({1014 + float(i * 37 % 262), y, 2, length}, {kTeal.r, kTeal.g, kTeal.b, u8(30 + 110 * seed)});
    }
    fill({0, 0, 1280, 60}, kStrip);
    text(30, 6, 46, title, {214, 222, 218}, 0);
    fill({0, 60, 1280, 5}, kRed);
    fill({0, 676, 1280, 44}, kStrip);
    text(30, 684, 26, help, kWhite);
}

void end() {
    gpu::present(0, g_pixels.data(), u32(g_w), u32(g_h));
    ++g_frames;
    host_ui_shot(vblank_count() + g_frames);
    if (g_opt.max_vblanks && vblank_count() + g_frames >= g_opt.max_vblanks) { g_quit = true; stop("reached --vblanks"); }
    if (!g_opt.turbo) SDL_Delay(12);
}

// Returns true when it's clicked. Moving the mouse over it selects it.
bool button(Rect r, const std::string &label, bool &selected, const Input &in, bool enabled = true) {
    const bool over = r.has(in.x, in.y);
    if (over && in.moved) selected = true;
    if (selected) fill({r.x - 70, r.y, 70, r.h}, {kButton.r, kButton.g, kButton.b, 0}, kButton);
    fill(r, selected ? kSelected : enabled ? kButton : Color{170, 176, 184});
    frame(r, kInk);
    text(r.x + 14, r.y + (r.h - 30) / 2, 30, label, enabled ? kInk : kFaint, 0);
    return over && in.clicked;
}

void heading(float x, float y, float w, const char *label) {
    tab(x, y, w, 28, kRed);
    text(x + 12, y + 3, 22, label, kWhite, 0);
}

int step(int at, int by, int count) { return (at + by + count) % count; }

// ---------------------------------------------------------------- disc

struct Disc { std::string path, status; bool ok = false; };
Disc check(const std::string &path) {
    Disc d{path, "No disc image chosen yet", false};
    if (!path.empty()) d.ok = check_disc(path, d.status);
    return d;
}

// The disc from last time, or one that's in the folder Circuit was started from, next to it or with the saves.
Disc find_disc() {
    if (!g_opt.disc.empty()) return check(g_opt.disc.string());
    const Disc last = check(setting("disc"));
    if (last.ok) return last;
    std::error_code ec;
    const char *program = SDL_GetBasePath();
    for (const fs::path &folder : {fs::current_path(ec), fs::path(program ? program : ""), g_opt.data})
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code unreadable;
            if (SDL_strcasecmp(it->path().extension().string().c_str(), ".iso") || !it->is_regular_file(unreadable)) continue;
            const Disc found = check(fs::absolute(it->path(), unreadable).string());
            if (!found.ok) continue;
            set_setting("disc", found.path);
            return found;
        }
    return last;
}

// The file dialog answers from another thread.
std::mutex g_picked_lock;
std::string g_picked, g_browse_error;
std::atomic<bool> g_browsing = false;
void SDLCALL on_picked(void *, const char *const *files, int) {
    const std::lock_guard lock(g_picked_lock);
    if (!files) g_browse_error = SDL_GetError();
    else if (files[0]) g_picked = files[0];
    g_browsing = false;
}

void browse() {
    if (g_opt.headless || g_browsing.exchange(true)) return;
    static const SDL_DialogFileFilter filters[] = {{"PSP disc images", "iso"}, {"All files", "*"}};
    host_browse(on_picked, filters, 2);
}

}  // namespace

void run_settings() {
    g_held = ~0u;  // whatever opened this isn't also its first press
    int at_tab = 0, at = 0, binding = -1;
    const auto &tabs = setting_tabs();
    const Rect back{1130, 676, 150, 44};
    const auto change = [](const SettingRow &row, const std::string &value) { set_setting(row.key, value); host_apply_settings(); };
    while (!g_quit) {
        const Input in = read_input();
        const auto &rows = *tabs[std::size_t(at_tab)].rows;
        const int count = int(rows.size());
        int turn = 0;
        if (binding >= 0) {
            if (in.key == SDL_SCANCODE_ESCAPE || in.right_click) binding = -1;
            else if (in.key == SDL_SCANCODE_DELETE) { change(rows[std::size_t(binding)], rows[std::size_t(binding)].fallback); binding = -1; }
            else if (in.key != SDL_SCANCODE_UNKNOWN && in.key != SDL_SCANCODE_F9) { change(rows[std::size_t(binding)], SDL_GetScancodeName(in.key)); binding = -1; }
        } else {
            if (in.escape || in.right_click || in.circle || in.settings || (in.clicked && back.has(in.x, in.y))) return;
            if (in.up) at = step(at, -1, count);
            if (in.down) at = step(at, 1, count);
            if (in.l || in.r) { at_tab = step(at_tab, in.r ? 1 : -1, int(tabs.size())); at = 0; continue; }
            turn = int(in.right) - int(in.left);
            if ((in.enter || in.cross) && rows[std::size_t(at)].kind == SettingKind::Key) binding = at;
            else if (in.enter || in.cross) turn = 1;
            if (in.erase) change(rows[std::size_t(at)], rows[std::size_t(at)].fallback);
        }

        begin("SYSTEM", binding >= 0 ? "Press the new key. ESC or right click leaves it as it was." : rows[std::size_t(at)].help);
        if (binding < 0) text(1250, 684, 26, "ESC: back", kWhite, 1, Right);
        float x = 60;
        for (int i = 0; i < int(tabs.size()); ++i) {
            const float w = text(0, 0, 26, tabs[std::size_t(i)].title, kInk, 0, Left, 0, false) + 50;
            const Rect r{x, 84, w, 40};
            if (i == at_tab) tab(r.x, r.y, r.w, r.h, kRed); else frame(r, kFaint);
            text(r.x + 16, r.y + 6, 26, tabs[std::size_t(i)].title, i == at_tab ? kWhite : kFaint, 0);
            if (r.has(in.x, in.y) && in.clicked && binding < 0) { at_tab = i; at = 0; }
            x += w + 10;
        }
        if (&rows != tabs[std::size_t(at_tab)].rows) { end(); continue; }
        fill({60, 126, 900, 3}, kRed);
        const float row_h = std::min(48.f, 530.f / float(count));
        for (int i = 0; i < count; ++i) {
            const SettingRow &row = rows[std::size_t(i)];
            const Rect r{60, 138 + float(i) * row_h, 900, row_h - 4};
            const bool over = r.has(in.x, in.y);
            if (over && in.moved && binding < 0) at = i;
            const bool selected = i == at;
            if (selected) fill(r, kButton, kSelected);
            const float ty = r.y + (r.h - 28) / 2, middle = 800;
            text(r.x + 14, ty, 28, row.label, kInk);
            const std::string &value = setting(row.key);
            std::string shown = value;
            int index = 0;
            if (row.kind == SettingKind::Choice)
                for (int k = 0; k < int(row.values.size()); ++k) if (value == row.values[std::size_t(k)]) { index = k; shown = row.labels[std::size_t(k)]; }
            if (i == binding) shown = "...";
            if (row.kind == SettingKind::Slider) {
                const float part = float(std::atoi(value.c_str()) - row.min) / float(std::max(1, row.max - row.min));
                fill({660, r.y + r.h / 2 - 9, 200, 18}, {150, 158, 156});
                fill({660, r.y + r.h / 2 - 9, 200 * std::clamp(part, 0.f, 1.f), 18}, {208, 232, 224});
                frame({660, r.y + r.h / 2 - 9, 200, 18}, kInk, 1);
                text(910, ty, 26, value, kInk, 0, Center);
            } else {
                text(middle, ty, 26, shown, kInk, row.kind == SettingKind::Key ? 0 : 1, Center);
                if (row.kind == SettingKind::Choice) { text(650, ty, 26, "<", kInk, 0, Center); text(950, ty, 26, ">", kInk, 0, Right); }
            }
            int by = selected ? turn : 0;
            if (over && in.clicked && binding < 0) {
                if (row.kind == SettingKind::Key) binding = i;
                else by = in.x < middle - 40 ? -1 : 1;
            }
            if (!by) continue;
            if (row.kind == SettingKind::Choice) change(row, row.values[std::size_t(step(index, by, int(row.values.size())))]);
            if (row.kind == SettingKind::Slider) change(row, std::to_string(std::clamp(std::atoi(value.c_str()) + by * row.step, row.min, row.max)));
        }
        end();
    }
}

int pick_save(Pick what, const std::vector<Slot> &slots, bool circle_confirms) {
    const bool saving = what == Pick::Save;
    g_held = ~0u;
    std::vector<Image> icons;
    for (const Slot &s : slots) icons.push_back(s.used ? load_image(SDL_IOFromFile(s.icon.string().c_str(), "rb")) : Image{});
    int at = 0, confirm = -1;  // confirm: which button of the question is selected
    const int count = int(slots.size());
    if (!saving) for (int i = 0; i < count; ++i) if (slots[std::size_t(i)].used) { at = i; break; }
    while (!g_quit) {
        const Input in = read_input();
        const bool ok = in.enter || (circle_confirms ? in.circle : in.cross), back = in.escape || in.right_click || (circle_confirms ? in.cross : in.circle);
        bool chosen = ok;
        const bool asking = confirm >= 0;
        if (asking) {
            if (back) { confirm = -1; continue; }
            if (in.left || in.right) confirm ^= 1;
        } else {
            if (back || !count) return -1;
            if (in.up) at = step(at, -1, count);
            if (in.down) at = step(at, 1, count);
        }
        begin(saving ? "SAVE" : what == Pick::Load ? "LOAD" : "DELETE", circle_confirms ? "Circle or ENTER: choose     Cross or ESC: back" : "Cross or ENTER: choose     Circle or ESC: back");
        const float row_h = std::min(74.f, 590.f / float(std::max(1, count)));
        for (int i = 0; i < count; ++i) {
            const Slot &s = slots[std::size_t(i)];
            const Rect r{60, 78 + float(i) * row_h, 900, row_h - 6};
            if (!asking && r.has(in.x, in.y)) {
                if (in.moved) at = i;
                if (in.clicked) { at = i; chosen = true; }
            }
            fill(r, i == at ? kSelected : Color{210, 214, 216});
            frame(r, kInk);
            text(r.x + 14, r.y + r.h / 2 - 20, 40, std::to_string(i + 1), kInk, 0);
            if (!s.used) { text(r.x + 210, r.y + r.h / 2 - 15, 28, "EMPTY", kFaint, 0); continue; }
            image({r.x + 66, r.y + 4, (r.h - 8) * 1.8f, r.h - 8}, icons[std::size_t(i)]);
            text(r.x + 210, r.y + 4, 28, s.title, kInk, 1, Left, 670);
            text(r.x + 210, r.y + 34, 24, s.detail, kFaint, 1, Left, 670);
        }
        if (asking) {
            fill({0, 65, 1280, 611}, {0, 0, 0, 130});
            fill({360, 270, 560, 190}, kPaper);
            heading(360, 254, 220, "CONFIRM");
            fill({360, 456, 560, 5}, kRed);
            text(390, 302, 30, saving ? "Overwrite this save?" : "Delete this save? It can't be undone.", kInk);
            const char *labels[] = {"OK", "CANCEL"};
            for (int i = 0; i < 2; ++i) {
                const Rect r{400 + float(i) * 250, 380, 220, 46};
                if (r.has(in.x, in.y)) { if (in.moved) confirm = i; if (in.clicked) { confirm = i; chosen = true; } }
                fill(r, confirm == i ? kSelected : kPaper);
                text(r.x + 110, r.y + 6, 32, labels[i], kInk, 0, Center);
            }
        }
        end();
        if (!chosen) continue;
        if (asking) { if (confirm == 0) return at; confirm = -1; continue; }
        const Slot &s = slots[std::size_t(at)];
        if (!s.used && !saving) continue;
        if (!s.used || what == Pick::Load) return at;
        confirm = 1;
    }
    return -1;
}

bool run_launcher() {
    g_held = ~0u;
    host_title("Circuit \u00b7 Affogato Launcher");
    Disc disc = find_disc();
    const Image logo = load_image(SDL_IOFromConstMem(kLogo, sizeof kLogo));
    enum { Sortie, Assembly, System, DataFolder, Exit, Count };
    int at = disc.ok ? Sortie : Assembly;
    const char *labels[] = {"SORTIE", "ASSEMBLY", "SYSTEM", "DATA FOLDER", "EXIT"};
    const std::string data = fs::absolute(g_opt.data).generic_string();
    const std::string help[] = {"Play the game.", "Choose your own disc image of the game.", "Display, sound, keys and mouse. F9 opens this while playing too.", "Your saves and settings: " + data, "Close Circuit."};
    std::string note;  // takes the place of the help for a few seconds
    u64 note_until = 0;
    const auto say = [&](const std::string &what) { note = what; note_until = SDL_GetTicks() + 6000; };
    while (!g_quit) {
        Input in = read_input();
        {
            const std::lock_guard lock(g_picked_lock);
            if (!g_picked.empty()) {
                // A wrong pick doesn't replace a disc that already works.
                const Disc picked = check(std::exchange(g_picked, {}));
                if (picked.ok) { disc = picked; set_setting("disc", disc.path); at = Sortie; note_until = 0; }
                else say(picked.status + ": " + fs::path(picked.path).filename().string());
            }
            if (!g_browse_error.empty()) {
                std::fprintf(stderr, "file dialog: %s\n", std::exchange(g_browse_error, {}).c_str());
                say("The file dialog didn't open. Put the disc image in the data folder and start Circuit again.");
            }
        }
        if (in.up) at = step(at, -1, Count);
        if (in.down) at = step(at, 1, Count);
        if (in.settings) { run_settings(); g_held = ~0u; continue; }
        bool go = in.enter || in.cross;
        begin("LAUNCHER", SDL_GetTicks() < note_until ? note : g_browsing ? "Choose the disc image in the file dialog." : at == Sortie && !disc.ok ? "Choose a disc image first." : help[at]);
        for (int i = 0; i < Count; ++i) {
            bool selected = i == at;
            if (button({90, 130 + float(i) * 66, 320, 50}, labels[i], selected, in, i != Sortie || disc.ok)) { at = i; go = true; }
            if (selected && in.moved) at = i;
        }
        image({480, 130, 500, 113.4f}, logo);
        text(492, 262, 26, "Armored Core: Formula Front International", kInk);
        heading(480, 440, 240, "DISC IMAGE");
        fill({480, 468, 500, 3}, kRed);
        text(492, 482, 28, disc.status, disc.ok ? kGood : kRed);
        text(492, 518, 22, disc.path.empty() ? "Nothing is downloaded, the game comes from your disc." : fs::path(disc.path).filename().string(), kFaint, 1, Left, 480);
        text(492, 560, 22, "Version " CIRCUIT_VERSION, kFaint);
        end();
        if (!go) continue;
        if (at == Sortie && disc.ok) { g_opt.disc = disc.path; host_title("Circuit"); return true; }
        if (at == Assembly) browse();
        if (at == System) { run_settings(); g_held = ~0u; }
        if (at == DataFolder && !SDL_OpenURL(((data[0] == '/' ? "file://" : "file:///") + data).c_str())) say("Couldn't open the folder: " + std::string(SDL_GetError()));
        if (at == Exit) return false;
    }
    return false;
}

}  // namespace circuit::ui
