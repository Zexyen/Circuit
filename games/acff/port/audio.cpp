// sceAudio: eight channels of 44.1 kHz PCM, each one an SDL stream that the system mixes.
#include "psp.h"

#include <SDL3/SDL.h>

#include <algorithm>

namespace circuit {
namespace {

constexpr u32 kErrChannel = 0x80260003, kErrBusy = 0x80260002, kErrNoChannel = 0x80260005, kErrNotReserved = 0x80260008;

struct Channel {
    bool reserved = false, mono = false;
    u32 samples = 0;
    u32 left = 0x8000, right = 0x8000;
    u64 busy_until = 0;  // when the buffer that's playing now runs out
    SDL_AudioStream *stream = nullptr;
};
Channel g_channels[8];
SDL_AudioDeviceID g_device = 0;

void push(int index, const s16 *stereo, u32 frames) {
    if (g_opt.mute) return;
    Channel &ch = g_channels[index];
    const SDL_AudioSpec spec{SDL_AUDIO_S16LE, 2, 44100};
    if (!g_device && !(g_device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec))) {
        SDL_Log("[audio] no sound: %s", SDL_GetError());
        g_opt.mute = true;
        return;
    }
    static bool started = false;
    if (!std::exchange(started, true)) host_apply_settings();
    if (!ch.stream) {
        ch.stream = SDL_CreateAudioStream(&spec, nullptr);
        SDL_BindAudioStream(g_device, ch.stream);
    }
    // Each buffer arrives just as the last one ends, so start with a little silence or every late frame clicks.
    static const s16 silence[2 * 1764] = {};
    const int queued = SDL_GetAudioStreamQueued(ch.stream);
    if (queued == 0) SDL_PutAudioStreamData(ch.stream, silence, sizeof silence);
    // The game's clock and the sound card's drift apart. Dropping a buffer now and then beats growing latency.
    if (queued < 44100) SDL_PutAudioStreamData(ch.stream, stereo, int(frames * 4));
}

void submit(int index, u32 left, u32 right, u32 buffer) {
    Channel &ch = g_channels[index];
    ch.left = left;
    ch.right = right;
    ch.busy_until = std::max(now_us(), ch.busy_until) + u64(ch.samples) * 1'000'000 / 44100;
    if (!buffer) return;
    const u8 *src = mem().raw_pointer(buffer, std::size_t(ch.samples) * (ch.mono ? 2 : 4));
    if (!src) return;
    static std::vector<s16> out;
    out.resize(std::size_t(ch.samples) * 2);
    const auto *in = reinterpret_cast<const s16 *>(src);
    for (u32 i = 0; i < ch.samples; ++i) {
        const s16 l = ch.mono ? in[i] : in[i * 2], r = ch.mono ? in[i] : in[i * 2 + 1];
        out[i * 2] = s16(std::clamp<s64>(s64(l) * left >> 15, -32768, 32767));
        out[i * 2 + 1] = s16(std::clamp<s64>(s64(r) * right >> 15, -32768, 32767));
    }
    push(index, out.data(), ch.samples);
}

void output(Ctx &c, u32 left, u32 right, u32 buffer, bool blocking) {
    const u32 index = arg(c, 0);
    if (index >= 8) return ret(c, kErrChannel);
    Channel &ch = g_channels[index];
    if (!ch.reserved) return ret(c, kErrNotReserved);
    if (left > 0xFFFF) left = ch.left;
    if (right > 0xFFFF) right = ch.right;
    if (ch.busy_until > now_us()) {
        if (!blocking) return ret(c, kErrBusy);
        return block(c, ch.busy_until, [=](Ctx &cc) {
            submit(int(index), left, right, buffer);
            ret(cc, g_channels[index].samples);
        });
    }
    submit(int(index), left, right, buffer);
    ret(c, ch.samples);
}

}  // namespace

void audio_set_volume(float volume) { if (g_device) SDL_SetAudioDeviceGain(g_device, volume); }

void audio_close() {
    for (Channel &ch : g_channels) SDL_DestroyAudioStream(std::exchange(ch.stream, nullptr));
    if (g_device) SDL_CloseAudioDevice(std::exchange(g_device, 0u));
}

void install_audio() {
    const char *lib = "sceAudio";
    hle(lib, 0x5EC81C55, "sceAudioChReserve", [](Ctx &c) {
        s32 index = s32(arg(c, 0));
        if (index < 0) for (index = 7; index >= 0 && g_channels[index].reserved; --index) {}
        if (index < 0) return ret(c, kErrNoChannel);
        if (index >= 8 || g_channels[index].reserved) return ret(c, kErrChannel);
        Channel &ch = g_channels[index];
        ch.reserved = true;
        ch.samples = arg(c, 1);
        ch.mono = arg(c, 2) != 0;
        ch.left = ch.right = 0x8000;
        ret(c, u32(index));
    });
    hle(lib, 0x6FC46853, "sceAudioChRelease", [](Ctx &c) {
        if (arg(c, 0) >= 8 || !g_channels[arg(c, 0)].reserved) return ret(c, kErrChannel);
        g_channels[arg(c, 0)].reserved = false;
        ret(c, 0);
    });
    hle(lib, 0xB011922F, "sceAudioGetChannelRestLength", [](Ctx &c) {
        if (arg(c, 0) >= 8) return ret(c, kErrChannel);
        const u64 until = g_channels[arg(c, 0)].busy_until;
        ret(c, until > now_us() ? u32((until - now_us()) * 44100 / 1'000'000) : 0);
    });
    hle(lib, 0xCB2E439E, "sceAudioSetChannelDataLen", [](Ctx &c) {
        if (arg(c, 0) >= 8) return ret(c, kErrChannel);
        g_channels[arg(c, 0)].samples = arg(c, 1);
        ret(c, 0);
    });
    hle(lib, 0x95FD0C2D, "sceAudioChangeChannelConfig", [](Ctx &c) {
        if (arg(c, 0) >= 8) return ret(c, kErrChannel);
        g_channels[arg(c, 0)].mono = arg(c, 1) != 0;
        ret(c, 0);
    });
    hle(lib, 0xB7E1D8E7, "sceAudioChangeChannelVolume", [](Ctx &c) {
        if (arg(c, 0) >= 8) return ret(c, kErrChannel);
        Channel &ch = g_channels[arg(c, 0)];
        if (arg(c, 1) <= 0xFFFF) ch.left = arg(c, 1);
        if (arg(c, 2) <= 0xFFFF) ch.right = arg(c, 2);
        ret(c, 0);
    });
    hle(lib, 0x136CAF51, "sceAudioOutputBlocking", [](Ctx &c) { output(c, arg(c, 1), arg(c, 1), arg(c, 2), true); });
    hle(lib, 0xE2D56B2D, "sceAudioOutputPanned", [](Ctx &c) { output(c, arg(c, 1), arg(c, 2), arg(c, 3), false); });
    hle(lib, 0x13F592BC, "sceAudioOutputPannedBlocking", [](Ctx &c) { output(c, arg(c, 1), arg(c, 2), arg(c, 3), true); });
}

}  // namespace circuit
