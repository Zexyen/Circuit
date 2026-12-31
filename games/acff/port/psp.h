// The PSP side of Circuit: what the kernel, GE and media code share.
#pragma once

#include "psprecomp/runtime.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

union SDL_Event;
struct SDL_DialogFileFilter;

namespace circuit {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using Ctx = psprecomp::AllegrexContext;

inline psprecomp::Runtime *g_rt = nullptr;
inline psprecomp::GuestMemory &mem() { return g_rt->memory(); }

// The EABI passes eight arguments in registers: a0-a3, then t0-t3.
inline u32 arg(const Ctx &c, int i) { return c.gpr[4 + i]; }
inline void ret(Ctx &c, u32 v) { c.gpr[2] = v; }
inline void ret64(Ctx &c, u64 v) { c.gpr[2] = u32(v); c.gpr[3] = u32(v >> 32); }

using Hle = std::function<void(Ctx &)>;
void hle(const char *library, u32 nid, const char *name, Hle fn);

struct Options {
    std::filesystem::path disc, data;
    bool headless = false, launcher = true, mute = false, trace = false, turbo = false;
    u64 max_vblanks = 0;
    std::string keys;             // scripted input: "120:start,300:cross*5"
    std::filesystem::path shots;  // where --shot-every writes its frames
    u32 shot_every = 0;
};
inline Options g_opt;

// kernel.cpp
void install_kernel();
u64 now_us();
s32 start_module(u32 entry, u32 heap_start);
s32 current_thread();
bool in_guest_callback();
void after(u64 us, std::function<void()> fn);
u32 call_guest(Ctx &c, u32 address, std::initializer_list<u32> args);
// Puts the current thread to sleep. `done` runs on its context when it wakes; 0 for `us` means no timeout.
void block(Ctx &c, u64 until_us, std::function<void(Ctx &)> done = {});
void wake(s32 thread);
void wait_vblank(Ctx &c);
void stop(const std::string &why);
void notify_callback(s32 uid, u32 argument);
u64 vblank_count();

// io.cpp
void install_io();
struct IsoEntry { u32 sector = 0, size = 0; bool directory = false; };
bool open_disc(const std::filesystem::path &path, std::string &error);
bool find_on_disc(std::string path, IsoEntry &out);
std::vector<u8> read_disc_file(const std::string &path);

// utility.cpp, sas.cpp, media.cpp, audio.cpp, ge.cpp
void install_utility();
void install_sas();
void install_media();
void install_audio();
void install_ge();

// audio.cpp
void audio_push(int channel, const s16 *stereo, u32 frames);
void audio_set_volume(float volume);
void audio_close();

// ge.cpp
void ge_present();

// host.cpp: the window, input and pacing
bool host_open(std::string &error);
void host_close();
void host_vblank(u64 vblank);
struct Pad { u32 buttons = 0; u8 x = 128, y = 128; };
Pad host_pad();
u32 host_pad_buttons(u64 clock);  // without the keyboard
void host_apply_settings();
// For the screens in ui.cpp, which run their own loop.
void host_event(const SDL_Event &event);
void host_ui_size(int &width, int &height);
void host_window_to_ui(float x, float y, float &ui_x, float &ui_y);
void host_ui_shot(u64 clock);
void host_title(const char *title);
void host_browse(void (*done)(void *, const char *const *, int), const SDL_DialogFileFilter *filters, int count);

// main.cpp
bool check_disc(const std::string &path, std::string &status);

}  // namespace circuit
