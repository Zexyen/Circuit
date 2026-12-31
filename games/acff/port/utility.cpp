// sceUtility's save dialog, plus the small system calls that only need an answer.
#include "psp.h"
#include "ui.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>

namespace fs = std::filesystem;

namespace circuit {
namespace {

// Offsets into SceUtilitySavedataParam.
constexpr u32 kResult = 0x1C, kMode = 0x30, kGame = 0x3C, kName = 0x4C, kNameList = 0x60, kFile = 0x64, kData = 0x74, kDataMax = 0x78, kDataSize = 0x7C,
              kSfo = 0x80, kIcon0 = 0x584, kFree = 0x5D0, kExisting = 0x5D4, kNeeded = 0x5D8;
constexpr u32 kNoSave = 0x80110307, kBroken = 0x80110306, kCantSave = 0x80110385;

u32 g_status = 0, g_param = 0;

std::string field(u32 offset, std::size_t size) { return mem().read_c_string(g_param + offset, size); }

// The names come from the game's memory and become file names, so keep only what a save name can hold.
std::string clean(std::string s) {
    std::erase_if(s, [](char ch) { return !std::isalnum(u8(ch)) && ch != '_' && ch != '-' && ch != '.'; });
    return s == "." || s == ".." ? std::string() : s;
}

fs::path folder(const std::string &name) { return g_opt.data / "ms0" / "PSP" / "SAVEDATA" / (clean(field(kGame, 13)) + clean(name)); }

std::vector<std::string> names() {
    std::vector<std::string> out;
    if (const u32 list = mem().load32(g_param + kNameList))
        for (u32 i = 0; i < 64; ++i) {
            const std::string name = mem().read_c_string(list + i * 20, 20);
            if (name.empty()) break;
            out.push_back(name);
        }
    if (out.empty()) out.push_back(field(kName, 20));
    return out;
}

bool write_whole(const fs::path &path, const void *data, std::size_t size) {
    // Written beside the old save and swapped in, so a crash or a full disk can't leave half a save.
    const fs::path temporary = path.string() + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(static_cast<const char *>(data), std::streamsize(size));
        if (!out.flush()) return false;
    }
    std::error_code ec;
    fs::rename(temporary, path, ec);
    return !ec;
}

u32 save(const std::string &name) {
    const fs::path dir = folder(name);
    const std::string file = clean(field(kFile, 13));
    const u32 at = mem().load32(g_param + kData), size = std::min(mem().load32(g_param + kDataSize), mem().load32(g_param + kDataMax));
    const u8 *data = mem().raw_pointer(at, size);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || file.empty() || !data || !write_whole(dir / file, data, size)) return kCantSave;
    const char *pictures[] = {"ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3"};
    for (u32 i = 0; i < 4; ++i) {
        const u32 entry = g_param + kIcon0 + i * 16, from = mem().load32(entry), length = mem().load32(entry + 8);
        if (const u8 *p = from && length ? mem().raw_pointer(from, length) : nullptr) write_whole(dir / pictures[i], p, length);
    }
    std::vector<u8> info(0x500);
    mem().copy_out(g_param + kSfo, info);
    write_whole(dir / "INFO.BIN", info.data(), info.size());  // titles and details, as the game gave them
    return 0;
}

u32 load(const std::string &name) {
    std::ifstream in(folder(name) / clean(field(kFile, 13)), std::ios::binary);
    if (!in) return kNoSave;
    std::vector<u8> data((std::istreambuf_iterator<char>(in)), {});
    if (data.empty() || data.size() > mem().load32(g_param + kDataMax)) return kBroken;
    mem().copy_in(mem().load32(g_param + kData), data);
    mem().store32(g_param + kDataSize, u32(data.size()));
    std::ifstream sfo(folder(name) / "INFO.BIN", std::ios::binary);
    std::vector<u8> info((std::istreambuf_iterator<char>(sfo)), {});
    if (info.size() == 0x500) mem().copy_in(g_param + kSfo, info);
    return 0;
}

bool exists(const std::string &name) { std::error_code ec; return fs::exists(folder(name) / clean(field(kFile, 13)), ec); }

ui::Slot describe(const std::string &name) {
    ui::Slot slot;
    slot.used = exists(name);
    if (!slot.used) return slot;
    std::ifstream in(folder(name) / "INFO.BIN", std::ios::binary);
    std::string info((std::istreambuf_iterator<char>(in)), {});
    if (info.size() == 0x500) { slot.title = info.substr(0x80, 0x80).c_str(); slot.detail = info.substr(0x100).c_str(); }
    std::replace(slot.detail.begin(), slot.detail.end(), '\n', ' ');
    std::error_code ec;
    const auto written = std::chrono::clock_cast<std::chrono::system_clock>(fs::last_write_time(folder(name) / clean(field(kFile, 13)), ec));
    const std::time_t time = std::chrono::system_clock::to_time_t(std::chrono::time_point_cast<std::chrono::system_clock::duration>(written));
    char when[32];
    std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", std::localtime(&time));
    slot.detail += std::string("   ") + when;
    slot.icon = folder(name) / "ICON0.PNG";
    return slot;
}

u32 sizes() {
    const auto text = [](u32 at, u32 kb) {
        char s[8];
        std::snprintf(s, sizeof s, "%u %s", kb >= 1024 ? kb / 1024 : kb, kb >= 1024 ? "MB" : "KB");
        mem().copy_in(at, {reinterpret_cast<const u8 *>(s), sizeof s});
    };
    if (const u32 at = mem().load32(g_param + kFree)) {
        mem().store32(at, 32768);
        mem().store32(at + 4, 32768);
        mem().store32(at + 8, 1024 * 1024);
        text(at + 12, 1024 * 1024);
    }
    u32 result = 0;
    if (const u32 at = mem().load32(g_param + kExisting)) {
        const fs::path dir = g_opt.data / "ms0" / "PSP" / "SAVEDATA" / (clean(mem().read_c_string(at, 13)) + clean(mem().read_c_string(at + 16, 20)));
        std::error_code ec;
        u64 bytes = 0;
        for (const auto &f : fs::directory_iterator(dir, ec)) bytes += f.file_size(ec);
        if (ec || !bytes) result = 0x801103C7;
        const u32 kb = u32((bytes + 32767) / 32768 * 32);
        mem().store32(at + 36, kb / 32);
        mem().store32(at + 40, kb);
        text(at + 44, kb);
        mem().store32(at + 52, kb);
        text(at + 56, kb);
    }
    if (const u32 at = mem().load32(g_param + kNeeded)) {
        const u32 kb = (mem().load32(g_param + kDataSize) + 32767) / 32768 * 32 + 64;
        mem().store32(at, kb / 32);
        mem().store32(at + 4, kb);
        text(at + 8, kb);
        mem().store32(at + 16, kb);
        text(at + 20, kb);
    }
    return result;
}

u32 run_dialog() {
    const u32 mode = mem().load32(g_param + kMode);
    const auto list = names();
    std::fprintf(stderr, "[save] mode %u, game \"%s\", name \"%s\", file \"%s\", %zu listed, %u bytes\n", mode, field(kGame, 13).c_str(), field(kName, 20).c_str(),
                 field(kFile, 13).c_str(), list.size(), mem().load32(g_param + kDataSize));
    switch (mode) {
        case 0: case 2: return load(field(kName, 20));
        case 1: case 3: return save(field(kName, 20));
        case 4: case 5: case 6: {
            const auto what = mode == 4 ? ui::Pick::Load : mode == 5 ? ui::Pick::Save : ui::Pick::Delete;
            std::vector<ui::Slot> slots;
            for (const auto &name : list) slots.push_back(describe(name));
            if (what != ui::Pick::Save && std::none_of(slots.begin(), slots.end(), [](const ui::Slot &s) { return s.used; })) return mode == 4 ? kNoSave : 0x80110347;
            const int at = ui::pick_save(what, slots, mem().load32(g_param + 8) == 0);
            if (at < 0) return 1;
            const std::string &name = list[std::size_t(at)];
            mem().zero(g_param + kName, 20);
            mem().copy_in(g_param + kName, {reinterpret_cast<const u8 *>(name.data()), std::min<std::size_t>(name.size(), 19)});
            if (what == ui::Pick::Delete) { std::error_code ec; return fs::remove_all(folder(name), ec) && !ec ? 0 : 0x80110345; }
            return what == ui::Pick::Load ? load(name) : save(name);
        }
        case 8: return sizes();
        default: std::fprintf(stderr, "[save] mode %u isn't supported yet\n", mode); return 1;  // same as the player cancelling
    }
}

}  // namespace

void install_utility() {
    const char *lib = "sceUtility";
    hle(lib, 0x50C4CD57, "sceUtilitySavedataInitStart", [](Ctx &c) { g_param = arg(c, 0); g_status = 1; ret(c, 0); });
    hle(lib, 0xD4B95FFB, "sceUtilitySavedataUpdate", [](Ctx &c) {
        if (g_status == 2) { mem().store32(g_param + kResult, run_dialog()); g_status = 3; }
        ret(c, 0);
    });
    hle(lib, 0x9790B33C, "sceUtilitySavedataShutdownStart", [](Ctx &c) { g_status = 4; ret(c, 0); });
    hle(lib, 0x8874DBE0, "sceUtilitySavedataGetStatus", [](Ctx &c) {
        ret(c, g_status);
        if (g_status == 1) g_status = 2;
        else if (g_status == 4) g_status = 0;
    });
    hle(lib, 0x34B78343, "sceUtilityGetSystemParamString", [](Ctx &c) {
        const char name[] = "Raven";
        if (arg(c, 0) != 1 || arg(c, 2) < sizeof name) return ret(c, 0x80110103);
        mem().copy_in(arg(c, 1), {reinterpret_cast<const u8 *>(name), sizeof name});
        ret(c, 0);
    });

    const auto nothing = [](Ctx &c) { ret(c, 0); };
    hle("sceUmdUser", 0x46EBB729, "sceUmdCheckMedium", [](Ctx &c) { ret(c, 1); });
    hle("sceUmdUser", 0xC6183D47, "sceUmdActivate", nothing);
    hle("sceUmdUser", 0x8EF08FCE, "sceUmdWaitDriveStat", nothing);
    hle("sceUmdUser", 0x4A9E5E29, "sceUmdWaitDriveStatCB", nothing);
    hle("sceUmdUser", 0xAEE7404D, "sceUmdRegisterUMDCallBack", nothing);
    hle("sceUmdUser", 0xBD2BDE07, "sceUmdUnRegisterUMDCallBack", nothing);
    hle("scePower", 0x04B7766E, "scePowerRegisterCallback", nothing);
    hle("scePower", 0xDFA8BAF8, "scePowerUnregisterCallback", nothing);
    hle("sceOpenPSID", 0xC69BEBCE, "sceOpenPSIDGetOpenPSID", [](Ctx &c) { mem().zero(arg(c, 0), 16); mem().store8(arg(c, 0), 1); ret(c, 0); });
    hle("sceRtc", 0xE7C27D1B, "sceRtcGetCurrentClockLocalTime", [](Ctx &c) {
        const std::time_t now = std::time(nullptr);
        const std::tm t = *std::localtime(&now);
        const u16 fields[] = {u16(t.tm_year + 1900), u16(t.tm_mon + 1), u16(t.tm_mday), u16(t.tm_hour), u16(t.tm_min), u16(t.tm_sec)};
        for (u32 i = 0; i < 6; ++i) mem().store16(arg(c, 0) + i * 2, fields[i]);
        mem().store32(arg(c, 0) + 12, 0);
        ret(c, 0);
    });
    for (const u32 nid : {0xAE5DE6AFu, 0xC2464FA0u, 0x586DB82Cu, 0xC572A9C8u}) hle("sceUsb", nid, "sceUsb", nothing);

    // Ad hoc play has nothing to talk to. Failing here makes the game say so, as it does with the WLAN switch off.
    const auto off = [](Ctx &c) { ret(c, 0x80410B03); };
    for (const u32 nid : {0x39AF39A6u, 0x281928A9u, 0x0BF0A3AEu}) hle("sceNet", nid, "sceNet", nid == 0x0BF0A3AEu ? Hle([](Ctx &c) { mem().zero(arg(c, 0), 6); ret(c, 0); }) : Hle(nothing));
    for (const u32 nid : {0xE1D621D7u, 0xA62C6F57u, 0x6F92741Bu, 0xABED3790u, 0xDFE53E03u, 0x7F27BB5Eu, 0x877F6D66u, 0xFC6FC07Bu, 0xE08BDAC1u, 0x9DF81198u, 0x4DA4C788u, 0x8BEA2B3Eu, 0x9AC2EEACu, 0x157E6225u})
        hle("sceNetAdhoc", nid, "sceNetAdhoc", nid == 0xE1D621D7u || nid == 0xA62C6F57u ? Hle(nothing) : Hle(off));
    for (const u32 nid : {0xE26F226Eu, 0x9D689E13u, 0x0AD043EDu, 0x34401D65u, 0x20B317A0u, 0x6402490Bu, 0x75ECD386u, 0xE162CB14u, 0xDED9D28Eu})
        hle("sceNetAdhocctl", nid, "sceNetAdhocctl", nid == 0xE26F226Eu || nid == 0x9D689E13u || nid == 0x20B317A0u || nid == 0x6402490Bu ? Hle(nothing) : Hle(off));

    hle("sceCtrl", 0x6A2774F3, "sceCtrlSetSamplingCycle", nothing);
    hle("sceCtrl", 0x1F4011E6, "sceCtrlSetSamplingMode", nothing);
    hle("sceCtrl", 0x3A622550, "sceCtrlPeekBufferPositive", [](Ctx &c) {
        const Pad pad = host_pad();
        for (u32 i = 0; i < std::min(arg(c, 1), 64u); ++i) {
            const u32 at = arg(c, 0) + i * 16;
            mem().zero(at, 16);
            mem().store32(at, u32(now_us()));
            mem().store32(at + 4, pad.buttons);
            mem().store8(at + 8, pad.x);
            mem().store8(at + 9, pad.y);
        }
        ret(c, arg(c, 1));
    });
}

}  // namespace circuit
