// ATRAC3+ music and PSMF movies, decoded by FFmpeg.
#include "psp.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

namespace circuit {
namespace {

u32 le32(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
u32 le16(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8; }
u32 be32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3]); }

struct Decoder {
    AVCodecContext *codec = nullptr;
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    Decoder() = default;
    Decoder(const Decoder &) = delete;
    ~Decoder() { avcodec_free_context(&codec); av_frame_free(&frame); av_packet_free(&packet); }
    bool open(AVCodecID id, int channels = 0, int rate = 0, int block = 0, const std::vector<u8> &extra = {}) {
        const AVCodec *type = avcodec_find_decoder(id);
        if (!type || !(codec = avcodec_alloc_context3(type))) return false;
        codec->thread_count = 1;
        if (channels) {
            av_channel_layout_default(&codec->ch_layout, channels);
            codec->sample_rate = rate;
            codec->block_align = block;
        } else {
            codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
        }
        if (!extra.empty()) {
            codec->extradata = static_cast<u8 *>(av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            std::memcpy(codec->extradata, extra.data(), extra.size());
            codec->extradata_size = int(extra.size());
        }
        return avcodec_open2(codec, type, nullptr) >= 0;
    }
    bool decode(const u8 *data, std::size_t size) {
        if (av_new_packet(packet, int(size)) < 0) return false;
        std::memcpy(packet->data, data, size);
        avcodec_send_packet(codec, packet);
        av_packet_unref(packet);
        return avcodec_receive_frame(codec, frame) >= 0;
    }
    void stereo(std::vector<s16> &out) const {
        const int channels = frame->ch_layout.nb_channels;
        out.resize(std::size_t(frame->nb_samples) * 2);
        for (int i = 0; i < frame->nb_samples; ++i)
            for (int k = 0; k < 2; ++k) {
                const float v = reinterpret_cast<const float *>(frame->extended_data[std::min(k, channels - 1)])[i];
                out[std::size_t(i * 2 + k)] = s16(std::clamp(v * 32768.f, -32768.f, 32767.f));
            }
    }
};

// ---------------------------------------------------------------- sceAtrac3plus

struct Atrac {
    std::unique_ptr<Decoder> decoder;
    std::vector<u8> file;     // everything the game has handed over so far, at its offset in the .at3
    u32 buffer = 0, buffer_size = 0;
    u32 loaded = 0, total = 0, data_start = 0, position = 0;
    u32 block = 0, channels = 2, frame_samples = 2048;
    u32 end_sample = 0, skip = 0, sample = 0;
    s32 loops = 0;
    s32 loop_start = -1, loop_end = -1;
};
std::map<u32, Atrac> g_atracs;
u32 g_next_atrac = 0;

bool parse_riff(Atrac &a) {
    const auto &f = a.file;
    if (a.loaded < 44 || std::memcmp(f.data(), "RIFF", 4) != 0) return false;
    std::vector<u8> extra;
    u32 rate = 44100, tag = 0;
    a.total = le32(&f[4]) + 8;
    for (u32 at = 12; at + 8 <= a.loaded;) {
        const u8 *p = &f[at];
        const u32 size = le32(p + 4);
        const bool whole = at + 8 + size <= a.loaded;
        if (!std::memcmp(p, "fmt ", 4) && whole && size >= 16) {
            tag = le16(p + 8);
            a.channels = le16(p + 10);
            rate = le32(p + 12);
            a.block = le16(p + 20);
            if (size > 18) extra.assign(p + 26, p + 8 + size);
        } else if (!std::memcmp(p, "fact", 4) && whole && size >= 4) {
            a.end_sample = le32(p + 8);
            a.skip = size >= 12 ? le32(p + 16) : size >= 8 ? le32(p + 12) : 0;
        } else if (!std::memcmp(p, "smpl", 4) && whole && size >= 52 && le32(p + 36)) {
            a.loop_start = s32(le32(p + 52));
            a.loop_end = s32(le32(p + 56));
        } else if (!std::memcmp(p, "data", 4)) {
            a.data_start = at + 8;
            a.total = std::max(a.total, a.data_start + size);
            break;
        }
        at += 8 + size + (size & 1);
    }
    if (!a.data_start || !a.block || (tag != 0x270 && tag != 0xFFFE)) return false;
    const bool plus = tag == 0xFFFE;
    a.frame_samples = plus ? 2048 : 1024;
    a.position = a.data_start;
    a.decoder = std::make_unique<Decoder>();
    return a.decoder->open(plus ? AV_CODEC_ID_ATRAC3P : AV_CODEC_ID_ATRAC3, int(a.channels), int(rate), int(a.block), extra);
}

void add_data(Atrac &a, u32 from, u32 size) {
    if (a.file.size() < a.loaded + size) a.file.resize(a.loaded + size);
    if (size) mem().copy_out(from, {a.file.data() + a.loaded, size});
    a.loaded += size;
}

void set_data(Ctx &c, u32 read, u32 size) {
    const auto it = g_atracs.find(arg(c, 0));
    if (it == g_atracs.end()) return ret(c, 0x80630005);
    Atrac &a = it->second;
    a = {};
    a.buffer = arg(c, 1);
    a.buffer_size = size;
    add_data(a, a.buffer, std::min(read, size));
    ret(c, parse_riff(a) ? 0 : 0x80630006);
}

s32 remaining_frames(const Atrac &a) { return a.loaded >= a.total ? -1 : s32((a.loaded - std::min(a.loaded, a.position)) / a.block); }

Atrac *atrac(Ctx &c) {
    const auto it = g_atracs.find(arg(c, 0));
    if (it != g_atracs.end() && it->second.decoder) return &it->second;
    ret(c, it == g_atracs.end() ? 0x80630005 : 0x80630010);
    return nullptr;
}

void decode_atrac(Ctx &c) {
    Atrac *a = atrac(c);
    if (!a) return;
    const u32 out = arg(c, 1), samples_at = arg(c, 2), end_at = arg(c, 3), remain_at = arg(c, 4);
    const auto finish = [&](u32 samples, bool end, u32 result) {
        if (samples_at) mem().store32(samples_at, samples);
        if (end_at) mem().store32(end_at, end);
        if (remain_at) mem().store32(remain_at, u32(remaining_frames(*a)));
        ret(c, result);
    };
    const u32 length = a->end_sample ? a->end_sample : ~0u;
    if (a->sample >= length || a->position + a->block > a->total) return finish(0, true, 0x80630024);
    if (a->position + a->block > a->loaded) return finish(0, false, 0x80630023);
    std::vector<s16> pcm;
    if (a->decoder->decode(&a->file[a->position], a->block)) a->decoder->stereo(pcm);
    else pcm.assign(std::size_t(a->frame_samples) * 2, 0);  // the first frame only primes the decoder
    a->position += a->block;
    u32 frames = u32(pcm.size() / 2), from = 0;
    if (a->skip) { from = std::min(a->skip, frames); a->skip -= from; frames -= from; }
    frames = std::min(frames, length - a->sample);
    if (frames && out) mem().copy_in(out, {reinterpret_cast<const u8 *>(pcm.data() + std::size_t(from) * 2), std::size_t(frames) * 4});
    a->sample += frames;
    bool end = a->sample >= length || a->position + a->block > a->total;
    if (end && a->loops != 0) {
        // shortcut: loops the whole track, use the loop points if a track with an intro shows up
        if (a->loops > 0) --a->loops;
        a->position = a->data_start;
        a->sample = 0;
        end = false;
    }
    finish(frames, end, 0);
}

void install_atrac() {
    const char *lib = "sceAtrac3plus";
    hle(lib, 0x780F88D1, "sceAtracGetAtracID", [](Ctx &c) { g_atracs[g_next_atrac] = {}; ret(c, g_next_atrac++); });
    hle(lib, 0x61EB33F5, "sceAtracReleaseAtracID", [](Ctx &c) { ret(c, g_atracs.erase(arg(c, 0)) ? 0 : 0x80630005); });
    hle(lib, 0x0E2A73AB, "sceAtracSetData", [](Ctx &c) { set_data(c, arg(c, 2), arg(c, 2)); });
    hle(lib, 0x3F6E26B5, "sceAtracSetHalfwayBuffer", [](Ctx &c) { set_data(c, arg(c, 2), arg(c, 3)); });
    hle(lib, 0x6A8C3CD5, "sceAtracDecodeData", decode_atrac);
    hle(lib, 0x9AE849A7, "sceAtracGetRemainFrame", [](Ctx &c) { if (const Atrac *a = atrac(c)) { mem().store32(arg(c, 1), u32(remaining_frames(*a))); ret(c, 0); } });
    hle(lib, 0x5D268707, "sceAtracGetStreamDataInfo", [](Ctx &c) {
        const Atrac *a = atrac(c);
        if (!a) return;
        // What's added gets copied straight away, so the game can always write to the start of its buffer.
        const u32 waiting = a->loaded - std::min(a->loaded, a->position), space = a->buffer_size - std::min(a->buffer_size, waiting);
        if (arg(c, 1)) mem().store32(arg(c, 1), a->buffer);
        if (arg(c, 2)) mem().store32(arg(c, 2), std::min(space, a->total - std::min(a->total, a->loaded)));
        if (arg(c, 3)) mem().store32(arg(c, 3), a->loaded >= a->total ? 0 : a->loaded);
        ret(c, 0);
    });
    hle(lib, 0x7DB31251, "sceAtracAddStreamData", [](Ctx &c) {
        Atrac *a = atrac(c);
        if (!a) return;
        if (a->loaded >= a->total) return ret(c, 0x80630009);
        if (arg(c, 1) > a->buffer_size) return ret(c, 0x80630018);
        add_data(*a, a->buffer, arg(c, 1));
        ret(c, 0);
    });
    hle(lib, 0xFAA4F89B, "sceAtracGetLoopStatus", [](Ctx &c) {
        const Atrac *a = atrac(c);
        if (!a) return;
        if (arg(c, 1)) mem().store32(arg(c, 1), u32(a->loops));
        if (arg(c, 2)) mem().store32(arg(c, 2), a->loop_start >= 0);
        ret(c, 0);
    });
    hle(lib, 0x868120B5, "sceAtracSetLoopNum", [](Ctx &c) { if (Atrac *a = atrac(c)) { a->loops = s32(arg(c, 1)); ret(c, 0); } });
    hle(lib, 0xE88F759B, "sceAtracGetInternalErrorInfo", [](Ctx &c) { if (arg(c, 1)) mem().store32(arg(c, 1), 0); ret(c, 0); });
}

// ---------------------------------------------------------------- sceMpeg

constexpr u32 kPacket = 2048, kNoData = 0x80618001;
struct Unit { std::vector<u8> data; s64 pts; };
struct Movie {
    std::unique_ptr<Decoder> video, audio;
    AVCodecParserContext *parser = nullptr;
    std::deque<Unit> pictures, sounds;
    std::vector<u8> sound;  // bytes of audio frames that haven't been cut up yet
    s64 sound_pts = 0;
    Unit picture, noise;    // what the last GetAu calls handed out
    u32 ring = 0;
    u32 packets_left = 0;   // in the movie, from its header
    ~Movie() { av_parser_close(parser); }
};
std::map<u32, std::unique_ptr<Movie>> g_movies;
u32 g_stream_packets = 0;

u32 ring_field(u32 ring, u32 index) { return mem().load32(ring + index * 4); }
void set_ring(u32 ring, u32 index, u32 value) { mem().store32(ring + index * 4, value); }

Movie *movie(Ctx &c) {
    const auto it = g_movies.find(mem().load32(arg(c, 0)));
    if (it != g_movies.end()) return it->second.get();
    ret(c, 0x806101FE);
    return nullptr;
}

void add_video(Movie &m, const u8 *data, std::size_t size, s64 pts) {
    std::vector<u8> padded(size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (size) std::memcpy(padded.data(), data, size);
    const u8 *p = padded.data();
    int left = int(size);
    do {
        u8 *out = nullptr;
        int out_size = 0;
        const int used = av_parser_parse2(m.parser, m.video->codec, &out, &out_size, p, left, pts, pts, 0);
        if (used < 0) return;
        pts = AV_NOPTS_VALUE;
        p += used;
        left -= used;
        if (out_size) m.pictures.push_back({{out, out + out_size}, m.parser->pts});
        if (!size) break;
    } while (left > 0);
}

void add_audio(Movie &m, const u8 *data, std::size_t size, s64 pts) {
    if (pts != AV_NOPTS_VALUE && m.sound.empty()) m.sound_pts = pts;
    m.sound.insert(m.sound.end(), data, data + size);
    // Each frame has an eight byte header: 0FD0, then its length in units of eight bytes.
    while (m.sound.size() >= 8) {
        if (m.sound[0] != 0x0F || m.sound[1] != 0xD0) { m.sound.erase(m.sound.begin()); continue; }
        const std::size_t length = std::size_t((m.sound[2] & 3) << 8 | m.sound[3]) * 8 + 16;
        if (m.sound.size() < length) break;
        m.sounds.push_back({{m.sound.begin() + 8, m.sound.begin() + std::ptrdiff_t(length)}, m.sound_pts});
        m.sound_pts += 4180;  // 2048 samples in the 90 kHz clock
        m.sound.erase(m.sound.begin(), m.sound.begin() + std::ptrdiff_t(length));
    }
}

// One 2048 byte pack of the MPEG program stream.
void demux(Movie &m, const u8 *p) {
    u32 at = 0;
    while (at + 6 <= kPacket) {
        const u32 code = be32(p + at);
        if (code == 0x1BA) { at += 14 + (p[at + 13] & 7); continue; }
        if (code >> 8 != 1) return;
        const u32 length = u32(p[at + 4]) << 8 | p[at + 5], end = std::min(kPacket, at + 6 + length);
        const bool video = (code & 0xF0) == 0xE0, audio = code == 0x1BD;
        if ((video || audio) && at + 9 <= end) {
            s64 pts = AV_NOPTS_VALUE;
            const u8 *t = p + at + 9;
            if (p[at + 7] & 0x80) pts = s64(t[0] >> 1 & 7) << 30 | s64(t[1]) << 22 | s64(t[2] >> 1) << 15 | s64(t[3]) << 7 | t[4] >> 1;
            u32 body = at + 9 + p[at + 8];
            if (audio) body += 4;  // the stream's number and three bytes that say where its frames start
            if (body < end) video ? add_video(m, p + body, end - body, pts) : add_audio(m, p + body, end - body, pts);
        }
        at = end;
    }
}

bool fill(Movie &m, std::deque<Unit> &wanted) {
    while (wanted.empty() && m.ring) {
        const u32 packets = ring_field(m.ring, 0), available = ring_field(m.ring, 3);
        if (!available || !packets) return false;
        const u32 at = ring_field(m.ring, 1) % packets;
        if (const u8 *p = mem().raw_pointer(ring_field(m.ring, 5) + at * kPacket, kPacket)) demux(m, p);
        set_ring(m.ring, 1, at + 1);
        set_ring(m.ring, 3, available - 1);
        if (m.packets_left && !--m.packets_left) add_video(m, nullptr, 0, AV_NOPTS_VALUE);  // the last picture has nothing after it to end it
    }
    return !wanted.empty();
}

void write_au(u32 au, const Unit &unit) {
    // 64-bit times with the high word first, unlike everything else on the PSP.
    const s64 pts = unit.pts == AV_NOPTS_VALUE ? 0 : unit.pts;
    for (const u32 at : {0u, 8u}) { mem().store32(au + at, u32(u64(pts) >> 32)); mem().store32(au + at + 4, u32(pts)); }
    mem().store32(au + 20, u32(unit.data.size()));
}

void get_au(Ctx &c, std::deque<Unit> Movie::*queue, Unit Movie::*current) {
    Movie *m = movie(c);
    if (!m) return;
    auto &q = m->*queue;
    if (!fill(*m, q)) return ret(c, kNoData);
    m->*current = std::move(q.front());
    q.pop_front();
    write_au(arg(c, 2), m->*current);
    if (arg(c, 3)) mem().store32(arg(c, 3), 1);
    ret(c, 0);
}

void write_picture(const AVFrame &f, u32 to, u32 stride) {
    const u32 w = u32(std::min(f.width, 480)), h = u32(std::min(f.height, 272));
    const auto byte = [](s32 v) { return u32(std::clamp(v, 0, 255)); };
    for (u32 y = 0; y < h; ++y) {
        u8 *out = mem().raw_pointer(to + y * stride * 4, w * 4);
        if (!out) return;
        const u8 *l = f.data[0] + std::ptrdiff_t(y) * f.linesize[0], *u = f.data[1] + std::ptrdiff_t(y / 2) * f.linesize[1], *v = f.data[2] + std::ptrdiff_t(y / 2) * f.linesize[2];
        for (u32 x = 0; x < w; ++x) {
            const s32 e = 298 * (l[x] - 16) + 128, d = u[x / 2] - 128, r = v[x / 2] - 128;
            const u32 p = byte((e + 409 * r) >> 8) | byte((e - 100 * d - 208 * r) >> 8) << 8 | byte((e + 516 * d) >> 8) << 16 | 0xFF000000u;
            std::memcpy(out + x * 4, &p, 4);
        }
    }
}

void install_mpeg() {
    const char *lib = "sceMpeg";
    const auto nothing = [](Ctx &c) { ret(c, 0); };
    hle(lib, 0x682A619B, "sceMpegInit", nothing);
    hle(lib, 0x874624D6, "sceMpegFinish", nothing);
    hle(lib, 0xC132E22F, "sceMpegQueryMemSize", [](Ctx &c) { ret(c, 0x10000); });
    hle(lib, 0xD7A29F46, "sceMpegRingbufferQueryMemSize", [](Ctx &c) { ret(c, arg(c, 0) * (104 + kPacket)); });
    hle(lib, 0x37295ED8, "sceMpegRingbufferConstruct", [](Ctx &c) {
        const u32 ring = arg(c, 0), packets = arg(c, 1), data = arg(c, 2);
        const u32 fields[] = {packets, 0, 0, 0, kPacket, data, arg(c, 4), arg(c, 5), data + packets * kPacket, 0, 0, c.gpr[28]};
        for (u32 i = 0; i < 12; ++i) set_ring(ring, i, fields[i]);
        ret(c, 0);
    });
    hle(lib, 0x13407F13, "sceMpegRingbufferDestruct", nothing);
    hle(lib, 0xB5F6DC87, "sceMpegRingbufferAvailableSize", [](Ctx &c) { ret(c, ring_field(arg(c, 0), 0) - ring_field(arg(c, 0), 3)); });
    hle(lib, 0xB240A59E, "sceMpegRingbufferPut", [](Ctx &c) {
        const u32 ring = arg(c, 0), packets = ring_field(ring, 0);
        u32 want = std::min({arg(c, 1), arg(c, 2), packets - ring_field(ring, 3)}), added = 0;
        while (want) {
            const u32 at = ring_field(ring, 2) % packets, run = std::min(want, packets - at);
            const s32 got = s32(call_guest(c, ring_field(ring, 6), {ring_field(ring, 5) + at * kPacket, run, ring_field(ring, 7)}));
            if (got <= 0) break;
            set_ring(ring, 2, (at + u32(got)) % packets);
            set_ring(ring, 3, ring_field(ring, 3) + u32(got));
            added += u32(got);
            want -= std::min(want, u32(got));
            if (u32(got) < run) break;
        }
        ret(c, added);
    });
    hle(lib, 0xD8C5F121, "sceMpegCreate", [](Ctx &c) {
        const u32 handle = arg(c, 1) + 0x30;
        auto m = std::make_unique<Movie>();
        m->video = std::make_unique<Decoder>();
        m->audio = std::make_unique<Decoder>();
        m->parser = av_parser_init(AV_CODEC_ID_H264);
        if (!m->parser || !m->video->open(AV_CODEC_ID_H264)) return ret(c, 0x80610022);
        m->ring = arg(c, 3);
        m->packets_left = g_stream_packets;
        g_movies[handle] = std::move(m);
        mem().store32(arg(c, 0), handle);
        if (arg(c, 3)) set_ring(arg(c, 3), 10, handle);
        ret(c, 0);
    });
    hle(lib, 0x606A4649, "sceMpegDelete", [](Ctx &c) { g_movies.erase(mem().load32(arg(c, 0))); ret(c, 0); });
    hle(lib, 0x21FF80E4, "sceMpegQueryStreamOffset", [](Ctx &c) {
        const u8 *p = mem().raw_pointer(arg(c, 1), 16);
        if (!p || std::memcmp(p, "PSMF", 4) != 0) { mem().store32(arg(c, 2), 0); return ret(c, 0x806101FE); }
        mem().store32(arg(c, 2), be32(p + 8));
        g_stream_packets = be32(p + 12) / kPacket;
        if (Movie *m = movie(c)) m->packets_left = g_stream_packets;
        ret(c, 0);
    });
    hle(lib, 0x611E9E11, "sceMpegQueryStreamSize", [](Ctx &c) {
        const u8 *p = mem().raw_pointer(arg(c, 0), 16);
        if (!p || std::memcmp(p, "PSMF", 4) != 0) return ret(c, 0x806101FE);
        mem().store32(arg(c, 1), be32(p + 12));
        g_stream_packets = be32(p + 12) / kPacket;
        ret(c, 0);
    });
    hle(lib, 0x42560F23, "sceMpegRegistStream", [](Ctx &c) { ret(c, 0x1000 + arg(c, 1)); });
    hle(lib, 0x591A4AA2, "sceMpegUnRegistStream", nothing);
    hle(lib, 0xA780CF7E, "sceMpegMallocAvcEsBuf", [](Ctx &c) { ret(c, 1); });
    hle(lib, 0xCEB870B1, "sceMpegFreeAvcEsBuf", nothing);
    hle(lib, 0xF8DCB679, "sceMpegQueryAtracEsSize", [](Ctx &c) { mem().store32(arg(c, 1), 2112); mem().store32(arg(c, 2), 8192); ret(c, 0); });
    hle(lib, 0x167AFD9E, "sceMpegInitAu", [](Ctx &c) { mem().zero(arg(c, 2), 24); mem().store32(arg(c, 2) + 16, arg(c, 1)); ret(c, 0); });
    hle(lib, 0xFE246728, "sceMpegGetAvcAu", [](Ctx &c) { get_au(c, &Movie::pictures, &Movie::picture); });
    hle(lib, 0xE1CE83A7, "sceMpegGetAtracAu", [](Ctx &c) { get_au(c, &Movie::sounds, &Movie::noise); });
    hle(lib, 0x0E3C2E9D, "sceMpegAvcDecode", [](Ctx &c) {
        Movie *m = movie(c);
        if (!m) return;
        const bool shown = !m->picture.data.empty() && m->video->decode(m->picture.data.data(), m->picture.data.size());
        if (shown) write_picture(*m->video->frame, mem().load32(arg(c, 3)), arg(c, 2));
        if (arg(c, 4)) mem().store32(arg(c, 4), shown);
        ret(c, 0);
    });
    hle(lib, 0x740FCCD1, "sceMpegAvcDecodeStop", [](Ctx &c) { if (arg(c, 3)) mem().store32(arg(c, 3), 0); ret(c, 0); });
    hle(lib, 0x800C44DF, "sceMpegAtracDecode", [](Ctx &c) {
        Movie *m = movie(c);
        if (!m) return;
        std::vector<s16> pcm(4096);
        const auto &data = m->noise.data;
        if (!data.empty()) {
            if (!m->audio->codec) m->audio->open(AV_CODEC_ID_ATRAC3P, 2, 44100, int(data.size()));
            if (m->audio->codec && m->audio->decode(data.data(), data.size())) m->audio->stereo(pcm);
            pcm.resize(4096);
        }
        mem().copy_in(arg(c, 2), {reinterpret_cast<const u8 *>(pcm.data()), 8192});
        ret(c, 0);
    });
}

}  // namespace

void install_media() {
    av_log_set_level(AV_LOG_QUIET);
    install_atrac();
    install_mpeg();
}

}  // namespace circuit
