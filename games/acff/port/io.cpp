// Files: disc0: straight out of the disc image, ms0: in the data folder.
#include "psp.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>

namespace fs = std::filesystem;

namespace circuit {
namespace {

constexpr u32 kSector = 2048;
constexpr u32 kErrNoFile = 0x80010002, kErrBadFile = 0x80010009, kErrReadOnly = 0x80010013, kErrNoAsync = 0x8002032A;

std::ifstream g_disc;
std::vector<u8> read_sectors(u32 sector, u32 bytes) {
    std::vector<u8> out(bytes);
    g_disc.clear();
    g_disc.seekg(std::streamoff(sector) * kSector);
    g_disc.read(reinterpret_cast<char *>(out.data()), std::streamsize(bytes));
    out.resize(std::size_t(std::max<std::streamsize>(0, g_disc.gcount())));
    return out;
}

struct Named { std::string name; IsoEntry entry; };
u32 le32(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }

std::vector<Named> list_directory(const IsoEntry &dir) {
    std::vector<Named> out;
    const auto data = read_sectors(dir.sector, dir.size);
    for (std::size_t at = 0; at + 34 <= data.size();) {
        const u8 length = data[at];
        if (!length) { at = (at / kSector + 1) * kSector; continue; }  // records don't cross sectors
        const u8 name_length = data[at + 32];
        if (length < 34 || at + length > data.size() || 33u + name_length > length) break;
        std::string name(reinterpret_cast<const char *>(&data[at + 33]), name_length);
        if (const auto cut = name.find(';'); cut != std::string::npos) name.resize(cut);
        if (name_length > 1 || u8(name[0]) > 1) out.push_back({name, {le32(&data[at + 2]), le32(&data[at + 10]), (data[at + 25] & 2) != 0}});
        at += length;
    }
    return out;
}

std::string lower(std::string s) {
    for (char &ch : s) ch = char(std::tolower(u8(ch)));
    return s;
}

struct File {
    bool disc = false, raw = false, directory = false, async_close = false;
    IsoEntry entry;
    std::fstream host;
    s64 position = 0;
    std::vector<Named> listing;
    std::size_t next = 0;
    s64 async_result = 0;
    bool async_pending = false;
};
std::map<std::string, IsoEntry> g_found;  // paths already looked up on this disc
std::map<s32, std::unique_ptr<File>> g_files;
s32 g_next_file = 3;

struct Path { std::string device, rest; };
Path split(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto colon = path.find(':');
    if (colon == std::string::npos) return {"disc0", path};
    std::string device = lower(path.substr(0, colon));
    if (device.starts_with("umd")) device = "disc0";
    if (device == "fatms0") device = "ms0";
    return {device, path.substr(colon + 1)};
}

// Never leaves the data folder, whatever the game asks for.
fs::path memory_stick(const std::string &rest) {
    fs::path out = g_opt.data / "ms0";
    for (const auto &part : fs::path(rest).relative_path())
        if (part != ".." && part != ".") out /= part;
    return out;
}

s32 open_file(const std::string &name, u32 flags) {
    const auto [device, rest] = split(name);
    auto file = std::make_unique<File>();
    if (device == "disc0") {
        if (flags & 2) return s32(kErrReadOnly);
        if (rest.empty()) {  // "umd1:" is the disc itself, and counts in sectors
            g_disc.clear();
            g_disc.seekg(0, std::ios::end);
            file->entry.size = u32(g_disc.tellg() / kSector);
            file->raw = true;
        } else if (!find_on_disc(rest, file->entry) || file->entry.directory) return s32(kErrNoFile);
        file->disc = true;
    } else if (device == "ms0") {
        const fs::path path = memory_stick(rest);
        std::error_code ec;
        const bool exists = fs::is_regular_file(path, ec);
        if (!exists && !(flags & 0x200)) return s32(kErrNoFile);
        auto mode = std::ios::binary | std::ios::in;
        if (flags & 2) mode |= std::ios::out;
        if (!exists || (flags & 0x400)) { fs::create_directories(path.parent_path(), ec); mode |= std::ios::out | std::ios::trunc; }
        file->host.open(path, mode);
        if (!file->host) return s32(kErrNoFile);
    } else if (device != "msstor0p1") {  // the memory stick itself, only opened to see that it's there
        return s32(kErrNoFile);
    }
    g_files[g_next_file] = std::move(file);
    return g_next_file++;
}

s64 read_file(File &f, u32 address, u32 size) {
    std::vector<u8> data;
    if (f.raw) {
        data = read_sectors(u32(f.position), size * kSector);
        mem().copy_in(address, data);
        const s64 sectors = s64(data.size() / kSector);
        f.position += sectors;
        return sectors;
    }
    if (f.disc) {
        if (f.position < 0 || f.position >= s64(f.entry.size)) return 0;
        size = u32(std::min<s64>(size, s64(f.entry.size) - f.position));
        const u32 skip = u32(f.position % kSector);
        data = read_sectors(f.entry.sector + u32(f.position / kSector), skip + size);
        data.erase(data.begin(), data.begin() + std::min<std::ptrdiff_t>(skip, std::ptrdiff_t(data.size())));
    } else {
        data.resize(size);
        f.host.clear();
        f.host.seekg(f.position);
        f.host.read(reinterpret_cast<char *>(data.data()), std::streamsize(size));
        data.resize(std::size_t(std::max<std::streamsize>(0, f.host.gcount())));
    }
    if (!data.empty()) mem().copy_in(address, data);
    f.position += s64(data.size());
    return s64(data.size());
}

s64 write_file(File &f, u32 address, u32 size) {
    if (f.disc) return s32(kErrReadOnly);
    std::vector<u8> data(size);
    mem().copy_out(address, data);
    f.host.clear();
    f.host.seekp(f.position);
    f.host.write(reinterpret_cast<const char *>(data.data()), std::streamsize(size));
    f.host.flush();
    if (!f.host) return s32(0x80010005);
    f.position += size;
    return size;
}

s64 seek_file(File &f, s64 offset, u32 whence) {
    s64 end = f.entry.size;
    if (!f.disc) { f.host.clear(); f.host.seekg(0, std::ios::end); end = f.host.tellg(); }
    const s64 to = whence == 0 ? offset : whence == 1 ? f.position + offset : end + offset;
    if (to < 0) return s32(0x80010016);
    return f.position = to;
}

File *file(Ctx &c) {
    const auto it = g_files.find(s32(arg(c, 0)));
    return it == g_files.end() ? nullptr : it->second.get();
}

void write_time(u32 at, std::time_t t) {
    std::tm tm = *std::localtime(&t);
    const u16 fields[] = {u16(tm.tm_year + 1900), u16(tm.tm_mon + 1), u16(tm.tm_mday), u16(tm.tm_hour), u16(tm.tm_min), u16(tm.tm_sec)};
    for (u32 i = 0; i < 6; ++i) mem().store16(at + i * 2, fields[i]);
    mem().store32(at + 12, 0);
}

void write_stat(u32 at, const IsoEntry &e) {
    mem().zero(at, 88);
    mem().store32(at, e.directory ? 0x11FFu : 0x21FFu);
    mem().store32(at + 4, e.directory ? 0x10u : 0x20u);
    mem().store32(at + 8, e.size);
    for (u32 i = 0; i < 3; ++i) write_time(at + 16 + i * 16, 1128470400);
    mem().store32(at + 64, e.sector);
}

bool stat_path(const std::string &name, IsoEntry &out) {
    const auto [device, rest] = split(name);
    if (device == "disc0") return find_on_disc(rest, out);
    if (device != "ms0") return false;
    std::error_code ec;
    const fs::path path = memory_stick(rest);
    if (!fs::exists(path, ec)) return false;
    out.directory = fs::is_directory(path, ec);
    out.size = out.directory ? 0 : u32(fs::file_size(path, ec));
    return true;
}

// The reads themselves are instant, so an async call is done before it returns and only the polling is real.
void finish_async(Ctx &c, File &f, s64 result) {
    f.async_result = result;
    f.async_pending = true;
    ret(c, 0);
}

}  // namespace

bool open_disc(const fs::path &path, std::string &error) {
    g_disc.close();
    g_found.clear();
    g_disc.open(path, std::ios::binary);
    if (!g_disc) { error = "can't open " + path.string(); return false; }
    const auto header = read_sectors(16, kSector);
    if (header.size() != kSector || std::memcmp(&header[1], "CD001", 5) != 0) { error = path.string() + " isn't a disc image"; return false; }
    return true;
}

bool find_on_disc(std::string path, IsoEntry &out) {
    std::replace(path.begin(), path.end(), '\\', '/');
    // sceIoOpen("disc0:/sce_lbn0x1234_size0x5678") reads the disc by sector.
    unsigned sector = 0, size = 0;
    if (std::sscanf(path.c_str() + (path.starts_with("/") ? 1 : 0), "sce_lbn%x_size%x", &sector, &size) == 2) { out = {sector, size, false}; return true; }
    if (const auto it = g_found.find(lower(path)); it != g_found.end()) { out = it->second; return true; }
    const auto header = read_sectors(16, kSector);
    if (header.size() != kSector) return false;
    IsoEntry at{le32(&header[158]), le32(&header[166]), true};
    std::size_t begin = 0;
    while (begin <= path.size()) {
        const std::size_t end = std::min(path.find('/', begin), path.size());
        const std::string part = lower(path.substr(begin, end - begin));
        begin = end + 1;
        if (part.empty() || part == ".") continue;
        if (!at.directory) return false;
        bool found = false;
        for (const auto &e : list_directory(at))
            if (lower(e.name) == part) { at = e.entry; found = true; break; }
        if (!found) return false;
    }
    out = g_found[lower(path)] = at;
    return true;
}

std::vector<u8> read_disc_file(const std::string &path) {
    IsoEntry e;
    if (!find_on_disc(path, e) || e.directory) return {};
    auto data = read_sectors(e.sector, e.size);
    return data.size() == e.size ? data : std::vector<u8>{};
}

void install_io() {
    const char *lib = "IoFileMgrForUser";
    hle(lib, 0x109F50BC, "sceIoOpen", [](Ctx &c) {
        const std::string name = mem().read_c_string(arg(c, 0));
        const s32 fd = open_file(name, arg(c, 1));
        if (g_opt.trace) std::fprintf(stderr, "[io] open %s = %x\n", name.c_str(), u32(fd));
        ret(c, u32(fd));
    });
    hle(lib, 0x89AA9906, "sceIoOpenAsync", [](Ctx &c) {
        const std::string name = mem().read_c_string(arg(c, 0));
        const s32 fd = open_file(name, arg(c, 1));
        if (g_opt.trace) std::fprintf(stderr, "[io] open async %s = %x\n", name.c_str(), u32(fd));
        // A failed async open still hands out a descriptor, and polling it gives the error.
        const s32 slot = fd < 0 ? g_next_file++ : fd;
        if (fd < 0) g_files[slot] = std::make_unique<File>();
        finish_async(c, *g_files[slot], fd);
        ret(c, u32(slot));
    });
    hle(lib, 0x810C4BC3, "sceIoClose", [](Ctx &c) { ret(c, g_files.erase(s32(arg(c, 0))) ? 0 : kErrBadFile); });
    hle(lib, 0xFF5940B6, "sceIoCloseAsync", [](Ctx &c) {
        File *f = file(c);
        if (!f) return ret(c, kErrBadFile);
        f->async_close = true;
        finish_async(c, *f, 0);
    });
    hle(lib, 0x6A638D83, "sceIoRead", [](Ctx &c) { File *f = file(c); ret(c, f ? u32(read_file(*f, arg(c, 1), arg(c, 2))) : kErrBadFile); });
    hle(lib, 0xA0B5A7C2, "sceIoReadAsync", [](Ctx &c) {
        File *f = file(c);
        if (!f) return ret(c, kErrBadFile);
        finish_async(c, *f, read_file(*f, arg(c, 1), arg(c, 2)));
    });
    hle(lib, 0x42EC03AC, "sceIoWrite", [](Ctx &c) {
        if (arg(c, 0) == 1 || arg(c, 0) == 2) {
            std::vector<u8> data(arg(c, 2));
            mem().copy_out(arg(c, 1), data);
            std::fwrite(data.data(), 1, data.size(), stderr);
            return ret(c, arg(c, 2));
        }
        File *f = file(c);
        ret(c, f ? u32(write_file(*f, arg(c, 1), arg(c, 2))) : kErrBadFile);
    });
    hle(lib, 0x0FACAB19, "sceIoWriteAsync", [](Ctx &c) {
        File *f = file(c);
        if (!f) return ret(c, kErrBadFile);
        finish_async(c, *f, write_file(*f, arg(c, 1), arg(c, 2)));
    });
    // The 64-bit offset is aligned to an even register pair: a2 and a3.
    hle(lib, 0x27EB27B8, "sceIoLseek", [](Ctx &c) {
        File *f = file(c);
        ret64(c, u64(f ? seek_file(*f, s64(u64(arg(c, 3)) << 32 | arg(c, 2)), arg(c, 4)) : s64(s32(kErrBadFile))));
    });
    hle(lib, 0x71B19E77, "sceIoLseekAsync", [](Ctx &c) {
        File *f = file(c);
        if (!f) return ret(c, kErrBadFile);
        finish_async(c, *f, seek_file(*f, s64(u64(arg(c, 3)) << 32 | arg(c, 2)), arg(c, 4)));
    });
    hle(lib, 0x3251EA56, "sceIoPollAsync", [](Ctx &c) {
        File *f = file(c);
        if (!f) return ret(c, kErrBadFile);
        if (!f->async_pending) return ret(c, kErrNoAsync);
        const u64 result = u64(f->async_result);
        f->async_pending = false;
        if (arg(c, 1)) { mem().store32(arg(c, 1), u32(result)); mem().store32(arg(c, 1) + 4, u32(result >> 32)); }
        if (f->async_close || f->async_result < 0) g_files.erase(s32(arg(c, 0)));
        ret(c, 0);
    });
    hle(lib, 0xE8BC6571, "sceIoCancel", [](Ctx &c) { ret(c, 0); });
    hle(lib, 0xACE946E8, "sceIoGetstat", [](Ctx &c) {
        IsoEntry e;
        if (!stat_path(mem().read_c_string(arg(c, 0)), e)) return ret(c, kErrNoFile);
        write_stat(arg(c, 1), e);
        ret(c, 0);
    });
    hle(lib, 0xB29DDF9C, "sceIoDopen", [](Ctx &c) {
        const std::string name = mem().read_c_string(arg(c, 0));
        const auto [device, rest] = split(name);
        IsoEntry e;
        if (!stat_path(name, e) || !e.directory) return ret(c, kErrNoFile);
        auto f = std::make_unique<File>();
        f->directory = true;
        if (device == "disc0") {
            f->listing = list_directory(e);
        } else {
            std::error_code ec;
            for (const auto &item : fs::directory_iterator(memory_stick(rest), ec))
                f->listing.push_back({item.path().filename().string(), {0, item.is_directory(ec) ? 0 : u32(item.file_size(ec)), item.is_directory(ec)}});
        }
        g_files[g_next_file] = std::move(f);
        ret(c, u32(g_next_file++));
    });
    hle(lib, 0xE3EB004C, "sceIoDread", [](Ctx &c) {
        File *f = file(c);
        if (!f || !f->directory) return ret(c, kErrBadFile);
        if (f->next >= f->listing.size()) return ret(c, 0);
        const Named &e = f->listing[f->next++];
        write_stat(arg(c, 1), e.entry);
        mem().zero(arg(c, 1) + 88, 264);
        const std::string name = e.name.substr(0, 255);
        mem().copy_in(arg(c, 1) + 88, {reinterpret_cast<const u8 *>(name.data()), name.size()});
        ret(c, 1);
    });
    hle(lib, 0xEB092469, "sceIoDclose", [](Ctx &c) { ret(c, g_files.erase(s32(arg(c, 0))) ? 0 : kErrBadFile); });
    hle(lib, 0x779103A0, "sceIoRename", [](Ctx &c) {
        const auto from = split(mem().read_c_string(arg(c, 0))), to = split(mem().read_c_string(arg(c, 1)));
        if (from.device != "ms0") return ret(c, kErrReadOnly);
        const fs::path source = memory_stick(from.rest);
        // A bare new name stays in the same folder.
        const fs::path target = to.device == "ms0" ? memory_stick(to.rest) : source.parent_path() / fs::path(to.rest).filename();
        std::error_code ec;
        fs::rename(source, target, ec);
        ret(c, ec ? kErrNoFile : 0);
    });
    const auto nothing = [](Ctx &c) { ret(c, 0); };
    hle(lib, 0x55F4717D, "sceIoChdir", nothing);
    hle(lib, 0xB2A628C1, "sceIoAssign", nothing);
    hle(lib, 0x6D08A871, "sceIoUnassign", nothing);
    hle(lib, 0x63632449, "sceIoIoctl", nothing);
    hle(lib, 0x54F5FB11, "sceIoDevctl", [](Ctx &c) {
        const u32 command = arg(c, 1), in = arg(c, 2), in_size = arg(c, 3), out = arg(c, 4), out_size = arg(c, 5);
        ret(c, 0);
        if (command == 0x02415821 && in && in_size >= 4) notify_callback(s32(mem().load32(in)), 1);  // tells the game the stick is in
        else if (command == 0x02025806 && out && out_size >= 4) mem().store32(out, 1);       // a memory stick is in
        else if (command == 0x02425823 && out && out_size >= 4) mem().store32(out, 1);  // and its file system is mounted
        else if (command == 0x02425818 && in && in_size >= 4) {                          // free space: 1 GB in 32 KB clusters
            const u32 to = mem().load32(in);
            const u32 info[] = {32768, 32768, 32768, 512, 64};
            for (u32 i = 0; i < 5; ++i) mem().store32(to + i * 4, info[i]);
        }
    });
}

}  // namespace circuit
