// sceSasCore, the PSP's 32-voice sound mixer.
// The envelope curves, the ADPCM decoder and the reverb stand-in come from PSPRecomp's Vice City Stories profile (MIT).
#include "psp.h"

#include <algorithm>
#include <array>

namespace circuit {
namespace {

constexpr s64 kMax = 0x40000000;
enum class Phase { Attack, Decay, Sustain, Release, Off };

struct Voice {
    enum { None, Vag, Noise } type = None;
    u32 address = 0, size = 0;
    bool loop = false, on = false, playing = false;
    s32 pitch = 0x1000, noise = 0;
    s32 left = 0, right = 0, send_left = 0, send_right = 0;
    std::array<s32, 4> rates{0, 0, 0, 0}, modes{0, 1, 1, 1};
    s64 sustain = 0, height = 0;
    Phase phase = Phase::Off;
    u32 delay = 0;
    // decoder
    u32 offset = 0, loop_offset = 0, block_at = 28;
    s32 h1 = 0, h2 = 0;
    std::array<s16, 28> block{};
    bool finished = false;
    s16 current = 0, next = 0;
    bool have_current = false, have_next = false;
    u32 fraction = 0, lfsr = 0x13579BDF, noise_phase = 0;
};
struct {
    u32 core = 0, grain = 0, mode = 0;
    std::array<Voice, 32> voices;
    s32 type = -1, delay = 0, feedback = 0;
    u32 left = 0, right = 0;
    bool dry = true, wet = false;
    std::array<std::array<s32, 2>, 16384> history{};
    u32 at = 0;
} g_sas;

Voice *voice(Ctx &c) {
    if (arg(c, 0) != g_sas.core) { ret(c, 0x80420100); return nullptr; }
    if (arg(c, 1) >= 32) { ret(c, 0x80420010); return nullptr; }
    ret(c, 0);
    return &g_sas.voices[arg(c, 1)];
}

void rewind(Voice &v) {
    v.offset = v.loop_offset = v.fraction = 0;
    v.block_at = 28;
    v.h1 = v.h2 = 0;
    v.finished = v.have_current = v.have_next = false;
}

s64 walk(s64 h, s32 mode, s64 rate) {
    switch (mode) {
        case 0: return h + rate;
        case 1: return h - rate;
        case 2: return h + (h <= kMax * 3 / 4 ? rate : rate / 4);
        case 3: { const s64 d = h - kMax; return d + (-d * rate >> 32) + kMax - (rate + 3) / 4; }
        case 4: { const s64 d = h - kMax; return d + (-d * rate >> 32) + kMax + 0x4000; }
        case 5: return rate;
        default: return h;
    }
}

s64 step_envelope(Voice &v) {
    if (v.delay) { --v.delay; return 0; }
    switch (v.phase) {
        case Phase::Attack:
            v.height = walk(v.height, v.modes[0], v.rates[0]);
            if (v.height >= kMax || v.height < 0) { v.height = kMax; v.phase = Phase::Decay; }
            break;
        case Phase::Decay:
            v.height = walk(v.height, v.modes[1], v.rates[1]);
            if (v.height <= v.sustain) { v.height = std::max<s64>(0, v.sustain); v.phase = Phase::Sustain; }
            break;
        case Phase::Sustain:
            v.height = std::min(walk(v.height, v.modes[2], v.rates[2]), kMax);
            if (v.height <= 0) { v.height = 0; v.phase = Phase::Release; }
            break;
        case Phase::Release:
            v.height = walk(v.height, v.modes[3], v.rates[3]);
            if (v.height <= 0) { v.height = 0; v.phase = Phase::Off; v.playing = v.on = false; }
            break;
        case Phase::Off: v.height = 0; v.playing = false; break;
    }
    return v.height = std::clamp<s64>(v.height, 0, kMax);
}

// Sixteen bytes hold 28 samples: a shift and a filter, a loop marker, then four bits each.
bool decode_block(Voice &v) {
    constexpr s32 f0[16] = {0, 60, 115, 98, 122, 0, 0, 52, 55, 60, 0, 0, 0, 2, 125, 0};
    constexpr s32 f1[16] = {0, 0, -52, -55, -60, 0, 0, 0, -2, -125, 0, -91, 0, -216, -6, -151};
    if (v.finished) return false;
    if (v.offset + 16 > v.size) {
        if (!v.loop || v.size < 16) return false;
        v.offset = v.loop_offset;
    }
    const u8 *p = mem().raw_pointer(v.address + v.offset, 16);
    if (!p || p[1] == 7) { v.finished = true; return false; }
    const s32 shift = p[0] & 15, filter = p[0] >> 4;
    for (std::size_t i = 0; i < 28; ++i) {
        const u32 nibble = i & 1 ? p[2 + i / 2] >> 4 : p[2 + i / 2] & 15;
        s32 sample = s32(s16(nibble << 12)) >> shift;
        sample = std::clamp(sample + (v.h1 * f0[filter] + v.h2 * f1[filter] + 32) / 64, -32768, 32767);
        v.block[i] = s16(sample);
        v.h2 = v.h1;
        v.h1 = sample;
    }
    if (p[1] == 6) v.loop_offset = v.offset;
    v.offset += 16;
    v.block_at = 0;
    if (p[1] == 3 && v.loop) v.offset = v.loop_offset;
    else if (p[1] == 3 || p[1] == 1) v.finished = true;
    return true;
}

bool fetch(Voice &v, s16 &out) {
    if (v.block_at >= 28 && !decode_block(v)) return false;
    out = v.block[v.block_at++];
    return true;
}

s32 next_sample(Voice &v) {
    if (v.type == Voice::Noise) {
        for (v.noise_phase += u32(v.noise + 1); v.noise_phase >= 64; v.noise_phase -= 64)
            v.lfsr = v.lfsr >> 1 | ((v.lfsr ^ v.lfsr >> 1 ^ v.lfsr >> 21 ^ v.lfsr >> 31) & 1) << 31;
        return v.lfsr & 1 ? 12288 : -12288;
    }
    if (!v.have_current) v.have_current = fetch(v, v.current);
    if (!v.have_next) v.have_next = fetch(v, v.next);
    if (!v.have_current) { v.playing = v.on = false; v.height = 0; return 0; }
    const s32 next = v.have_next ? v.next : v.current;
    const s32 sample = v.current + (next - v.current) * s32(v.fraction) / 0x1000;
    for (v.fraction += u32(v.pitch); v.fraction >= 0x1000; v.fraction -= 0x1000) {
        if (!v.have_next) { v.playing = v.on = false; v.height = 0; break; }
        v.current = v.next;
        v.have_next = fetch(v, v.next);
    }
    return sample;
}

void mix(u32 out) {
    static std::vector<s32> dry, send;
    const u32 frames = g_sas.grain;
    dry.assign(frames * 2, 0);
    send.assign(frames * 2, 0);
    for (Voice &v : g_sas.voices)
        for (u32 i = 0; i < frames && v.playing; ++i) {
            const s64 envelope = step_envelope(v);
            if (!v.playing || !envelope) continue;
            const s64 sample = next_sample(v) * envelope >> 15;
            dry[i * 2] += s32(sample * v.left >> 27);
            dry[i * 2 + 1] += s32(sample * v.right >> 27);
            send[i * 2] += s32(sample * v.send_left >> 27);
            send[i * 2 + 1] += s32(sample * v.send_right >> 27);
        }
    const auto store = [](u32 at, s64 v) { mem().store16(at, u16(s16(std::clamp<s64>(v, -32768, 32767)))); };
    if (g_sas.mode == 1) {  // raw: the four buses one after the other
        for (u32 i = 0; i < frames; ++i) {
            store(out + i * 2, dry[i * 2]);
            store(out + (frames + i) * 2, dry[i * 2 + 1]);
            store(out + (frames * 2 + i) * 2, send[i * 2]);
            store(out + (frames * 3 + i) * 2, send[i * 2 + 1]);
        }
        return;
    }
    // shortcut: one delay line for every reverb type, replace it if the real presets are ever worked out
    const u32 distance = 64 + u32(std::clamp(g_sas.type, 0, 8)) * 73 + u32(g_sas.delay) * 24;
    for (u32 i = 0; i < frames; ++i) {
        s64 sum[2] = {0, 0};
        if (g_sas.dry) { sum[0] = dry[i * 2]; sum[1] = dry[i * 2 + 1]; }
        if (g_sas.wet) {
            const auto old = g_sas.history[(g_sas.at + 16384 - distance) % 16384];
            for (std::size_t k = 0; k < 2; ++k) {
                const s64 in = send[i * 2 + k], echo = g_sas.type < 0 ? 0 : old[k];
                sum[k] += (in + echo) * (k ? g_sas.right : g_sas.left) >> 12;
                g_sas.history[g_sas.at][k] = s32(std::clamp<s64>(in + echo * g_sas.feedback / 128, -0x7FFFFF, 0x7FFFFF));
            }
            g_sas.at = (g_sas.at + 1) % 16384;
        }
        store(out + i * 4, sum[0]);
        store(out + i * 4 + 2, sum[1]);
    }
}

s32 linear_rate(u32 n) { n &= 0x7F; return n == 0x7F ? 0 : s32(std::max<u64>(1, u64(7 - (n & 3)) << 26 >> (n >> 2))); }
s32 curve_rate(u32 n) { n &= 0x7F; return n == 0x7F ? 0 : s32(std::max<u64>(1, u64(7 - (n & 3)) << 24 >> (n >> 2))); }

}  // namespace

void install_sas() {
    const char *lib = "sceSasCore";
    hle(lib, 0x42778A9F, "__sceSasInit", [](Ctx &c) {
        g_sas = {};
        g_sas.core = arg(c, 0);
        g_sas.grain = std::clamp(arg(c, 1), 0x40u, 0x800u);
        g_sas.mode = arg(c, 3);
        ret(c, 0);
    });
    hle(lib, 0xA3589D81, "__sceSasCore", [](Ctx &c) { mix(arg(c, 1)); ret(c, 0); });
    hle(lib, 0x68A46B95, "__sceSasGetEndFlag", [](Ctx &c) {
        u32 ended = 0;
        for (u32 i = 0; i < 32; ++i) ended |= u32(!g_sas.voices[i].playing) << i;
        ret(c, ended);
    });
    hle(lib, 0x440CA7D8, "__sceSasSetVolume", [](Ctx &c) {
        if (Voice *v = voice(c)) { v->left = s32(arg(c, 2)); v->right = s32(arg(c, 3)); v->send_left = s32(arg(c, 4)); v->send_right = s32(arg(c, 5)); }
    });
    hle(lib, 0xAD84D37F, "__sceSasSetPitch", [](Ctx &c) { if (Voice *v = voice(c)) v->pitch = std::clamp(s32(arg(c, 2)), 0, 0x4000); });
    hle(lib, 0x99944089, "__sceSasSetVoice", [](Ctx &c) {
        if (Voice *v = voice(c)) {
            v->type = Voice::Vag;
            v->address = arg(c, 2);
            v->size = s32(arg(c, 3)) > 0 ? arg(c, 3) & ~15u : 0;
            v->loop = arg(c, 4) != 0;
            rewind(*v);
        }
    });
    hle(lib, 0xB7660A23, "__sceSasSetNoise", [](Ctx &c) { if (Voice *v = voice(c)) { v->type = Voice::Noise; v->noise = s32(arg(c, 2) & 63); } });
    hle(lib, 0x019B25EB, "__sceSasSetADSR", [](Ctx &c) {
        if (Voice *v = voice(c)) for (u32 i = 0; i < 4; ++i) if (arg(c, 2) >> i & 1) v->rates[i] = s32(arg(c, 3 + int(i)));
    });
    hle(lib, 0x9EC3676A, "__sceSasSetADSRmode", [](Ctx &c) {
        if (Voice *v = voice(c)) for (u32 i = 0; i < 4; ++i) if (arg(c, 2) >> i & 1) v->modes[i] = s32(arg(c, 3 + int(i)));
    });
    hle(lib, 0x5F9529F6, "__sceSasSetSL", [](Ctx &c) { if (Voice *v = voice(c)) v->sustain = s32(arg(c, 2)); });
    hle(lib, 0xCBCD4F79, "__sceSasSetSimpleADSR", [](Ctx &c) {
        Voice *v = voice(c);
        if (!v) return;
        const u32 a = arg(c, 2), b = arg(c, 3), decay = a >> 4 & 15, release = b & 31;
        v->rates[0] = linear_rate(a >> 8);
        v->modes[0] = a & 0x8000 ? 2 : 0;
        v->rates[1] = decay ? s32(0x80000000u >> decay) : 0x7FFFFFFF;
        v->modes[1] = 3;
        v->modes[2] = s32(b >> 14 & 3);
        v->rates[2] = v->modes[2] == 3 ? curve_rate(b >> 6) : linear_rate(b >> 6);
        v->modes[3] = b & 0x20 ? 3 : 1;
        v->rates[3] = release == 31 ? 0 : v->modes[3] == 3 ? (release ? s32(0x80000000u >> release) : 0x7FFFFFFF) : release == 30 ? 0x40000000 : release == 29 ? 1 : s32(0x10000000u >> release);
        v->sustain = s64((a & 15) + 1) << 26;
    });
    hle(lib, 0x74AE582A, "__sceSasGetEnvelopeHeight", [](Ctx &c) { if (const Voice *v = voice(c)) ret(c, u32(v->height)); });
    hle(lib, 0x76F01ACA, "__sceSasSetKeyOn", [](Ctx &c) {
        Voice *v = voice(c);
        if (!v) return;
        if (v->on) return ret(c, 0x80420016);
        rewind(*v);
        v->on = true;
        v->playing = v->type != Voice::None;
        v->height = 0;
        v->phase = Phase::Attack;
        v->delay = 32;
    });
    hle(lib, 0xA0CF2FA4, "__sceSasSetKeyOff", [](Ctx &c) {
        Voice *v = voice(c);
        if (!v) return;
        if (!v->on) return ret(c, 0x80420016);
        v->on = false;
        v->phase = Phase::Release;
    });
    hle(lib, 0x33D4AB37, "__sceSasRevType", [](Ctx &c) { g_sas.type = s32(arg(c, 1)); g_sas.history = {}; ret(c, 0); });
    hle(lib, 0x267A6DD2, "__sceSasRevParam", [](Ctx &c) { g_sas.delay = s32(arg(c, 1) & 127); g_sas.feedback = s32(arg(c, 2) & 127); ret(c, 0); });
    hle(lib, 0xD5A229C9, "__sceSasRevEVOL", [](Ctx &c) { g_sas.left = std::min(arg(c, 1), 0x1000u); g_sas.right = std::min(arg(c, 2), 0x1000u); ret(c, 0); });
    hle(lib, 0xF983B186, "__sceSasRevVON", [](Ctx &c) { g_sas.dry = arg(c, 1) != 0; g_sas.wet = arg(c, 2) != 0; ret(c, 0); });
}

}  // namespace circuit
