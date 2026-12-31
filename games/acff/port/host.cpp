// The window, the controls and keeping the game at the PSP's speed.
#include "embedded.h"
#include "gpu.h"
#include "settings.h"
#include "ui.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>

namespace circuit {
namespace {

SDL_Window *g_window = nullptr;
SDL_Gamepad *g_gamepad = nullptr;
u64 g_deadline = 0;

struct Button { const char *name; u32 bit; SDL_GamepadButton pad; };
constexpr Button kButtons[] = {
    {"select", 0x1, SDL_GAMEPAD_BUTTON_BACK},       {"start", 0x8, SDL_GAMEPAD_BUTTON_START},
    {"up", 0x10, SDL_GAMEPAD_BUTTON_DPAD_UP},       {"right", 0x20, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"down", 0x40, SDL_GAMEPAD_BUTTON_DPAD_DOWN},   {"left", 0x80, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    {"l", 0x100, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {"r", 0x200, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"triangle", 0x1000, SDL_GAMEPAD_BUTTON_NORTH}, {"circle", 0x2000, SDL_GAMEPAD_BUTTON_EAST},
    {"cross", 0x4000, SDL_GAMEPAD_BUTTON_SOUTH},    {"square", 0x8000, SDL_GAMEPAD_BUTTON_WEST},
};

// "120:start,300:cross*10" holds start for 4 vblanks from the 120th and cross for 10 from the 300th.
u32 scripted(u64 vblank) {
    u32 held = 0;
    for (std::size_t at = 0; at < g_opt.keys.size();) {
        const std::size_t end = std::min(g_opt.keys.find(',', at), g_opt.keys.size());
        unsigned long long from = 0, length = 4;
        char name[16] = {};
        if (std::sscanf(g_opt.keys.substr(at, end - at).c_str(), "%llu:%15[a-z]*%llu", &from, name, &length) >= 2 && vblank >= from && vblank < from + length)
            for (const Button &b : kButtons) if (std::string_view(b.name) == name) held |= b.bit;
        at = end + 1;
    }
    return held;
}

// "21:9" and the like, anything else takes the shape of the window.
void apply_size() {
    float w = 0, h = 0;
    if (std::sscanf(setting("aspect").c_str(), "%f:%f", &w, &h) != 2 || !(w > 0 && h > 0)) {
        int window_w = 480, window_h = 272;
        if (g_window) SDL_GetWindowSizeInPixels(g_window, &window_w, &window_h);
        w = float(std::max(window_w, 1));
        h = float(std::max(window_h, 1));
    }
    gpu::set_size(std::clamp(std::atoi(setting("resolution").c_str()), 1, 8), w / h);
}

}  // namespace

bool host_open(std::string &error) {
    // SDL's GPU API wants a video driver even with no window.
    if (g_opt.headless) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!SDL_Init(SDL_INIT_VIDEO | (g_opt.headless ? 0 : SDL_INIT_GAMEPAD) | (g_opt.mute ? 0 : SDL_INIT_AUDIO))) { error = SDL_GetError(); return false; }
    if (!g_opt.headless) {
        SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (setting("fullscreen") == "on") flags |= SDL_WINDOW_FULLSCREEN;
        g_window = SDL_CreateWindow("Circuit", 1280, 725, flags);
        if (!g_window) { error = SDL_GetError(); return false; }
        SDL_Surface *icon = SDL_LoadPNG_IO(SDL_IOFromConstMem(kIcon, sizeof kIcon), true);
        SDL_SetWindowIcon(g_window, icon);
        SDL_DestroySurface(icon);
    }
    if (!gpu::open(g_window, error)) return false;
    host_apply_settings();
    return true;
}

void host_close() {
    gpu::close();
    if (g_gamepad) SDL_CloseGamepad(g_gamepad);
    if (g_window) SDL_DestroyWindow(g_window);
    SDL_Quit();
}

u32 host_pad_buttons(u64 clock) {
    u32 held = scripted(clock);
    if (g_gamepad) for (const Button &b : kButtons) if (SDL_GetGamepadButton(g_gamepad, b.pad)) held |= b.bit;
    return held;
}

Pad host_pad() {
    Pad pad;
    pad.buttons = host_pad_buttons(vblank_count());
    if (g_window && SDL_GetKeyboardFocus() == g_window) {
        const bool *keys = SDL_GetKeyboardState(nullptr);
        const auto held = [&](const std::string &name) { const SDL_Scancode key = SDL_GetScancodeFromName(setting("bind.keyboard." + name).c_str()); return key && keys[key]; };
        for (const Button &b : kButtons) if (held(b.name)) pad.buttons |= b.bit;
        if (held("stick_left")) pad.x = 0;
        if (held("stick_right")) pad.x = 255;
        if (held("stick_up")) pad.y = 0;
        if (held("stick_down")) pad.y = 255;
    }
    if (g_gamepad) {
        const auto axis = [](SDL_GamepadAxis a) { const int v = SDL_GetGamepadAxis(g_gamepad, a); return std::abs(v) < 6000 ? 0 : v; };
        if (const int x = axis(SDL_GAMEPAD_AXIS_LEFTX)) pad.x = u8((x + 32768) >> 8);
        if (const int y = axis(SDL_GAMEPAD_AXIS_LEFTY)) pad.y = u8((y + 32768) >> 8);
    }
    return pad;
}

void host_apply_settings() {
    apply_size();
    audio_set_volume(float(std::clamp(std::atoi(setting("master_volume").c_str()), 0, 100)) / 100.f);
    if (g_window) SDL_SetWindowFullscreen(g_window, setting("fullscreen") == "on");
}

void host_event(const SDL_Event &event) {
    if (event.type == SDL_EVENT_QUIT) stop("window closed");
    if (event.type == SDL_EVENT_GAMEPAD_ADDED && !g_gamepad) g_gamepad = SDL_OpenGamepad(event.gdevice.which);
    if (event.type == SDL_EVENT_GAMEPAD_REMOVED && g_gamepad && SDL_GetGamepadID(g_gamepad) == event.gdevice.which) SDL_CloseGamepad(std::exchange(g_gamepad, nullptr));
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && (event.key.key == SDLK_F11 || (event.key.key == SDLK_RETURN && (event.key.mod & SDL_KMOD_ALT)))) {
        set_setting("fullscreen", setting("fullscreen") == "on" ? "off" : "on");
        host_apply_settings();
    }
}

// The UI is drawn at the size it's shown, up to 1080p as it's done on the CPU.
void host_ui_size(int &width, int &height) {
    int w = 1280, h = 720;
    if (g_window) SDL_GetWindowSizeInPixels(g_window, &w, &h);
    height = std::clamp(std::min(h, w * 9 / 16), 360, 1080);
    width = height * 16 / 9;
}

void host_window_to_ui(float x, float y, float &ui_x, float &ui_y) {
    int w = 1280, h = 720;
    if (g_window) SDL_GetWindowSize(g_window, &w, &h);
    const float fit = std::min(float(w) / 1280.f, float(h) / 720.f);
    ui_x = (x - (float(w) - 1280 * fit) / 2) / fit;
    ui_y = (y - (float(h) - 720 * fit) / 2) / fit;
}

void host_ui_shot(u64 clock) {
    if (!g_opt.shot_every || clock % g_opt.shot_every) return;
    char name[32];
    std::snprintf(name, sizeof name, "%06llu.png", (unsigned long long)clock);
    gpu::screenshot(g_opt.shots / name);
}

void host_title(const char *title) {
    if (g_window) SDL_SetWindowTitle(g_window, title);
}

void host_browse(void (*done)(void *, const char *const *, int), const SDL_DialogFileFilter *filters, int count) {
    if (g_window) SDL_ShowOpenFileDialog(done, nullptr, g_window, filters, count, nullptr, false);
}

void host_vblank(u64 vblank) {
    SDL_Event event;
    bool settings = false;
    while (SDL_PollEvent(&event)) {
        host_event(event);
        settings |= event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.scancode == SDL_SCANCODE_F9;
        settings |= event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && g_gamepad && SDL_GetGamepadButton(g_gamepad, SDL_GAMEPAD_BUTTON_LEFT_STICK) && SDL_GetGamepadButton(g_gamepad, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    }
    if (settings) ui::run_settings();
    apply_size();  // the window may have a new shape
    ge_present();
    host_ui_shot(vblank);
    if (g_opt.turbo) return;
    // 59.94 Hz. After a hitch, carry on from here instead of racing to catch up.
    const u64 now = SDL_GetTicksNS();
    g_deadline = std::max(g_deadline + 16'683'350, now > 50'000'000 ? now - 50'000'000 : 0);
    if (g_deadline > now) SDL_DelayPrecise(g_deadline - now);
}

}  // namespace circuit
