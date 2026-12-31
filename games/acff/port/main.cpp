#include "psp.h"
#include "settings.h"
#include "ui.h"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <SDL3/SDL_messagebox.h>

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

namespace fs = std::filesystem;
using namespace circuit;

namespace {

constexpr const char *kProgram = "PSP_GAME/SYSDIR/BOOT.BIN";
constexpr const char *kUsage = R"(circuit [options]

  --disc <file>       your own .iso of Armored Core: Formula Front International (ULJS-19001)
  --no-launcher       straight into the game
  --data <folder>     where saves and pc_settings.ini go
  --mute              no sound

For development:
  --headless          no window
  --turbo             as fast as it goes
  --vblanks <n>       stop after n vertical blanks
  --keys <script>     press buttons by themselves, for example 300:start,600:cross*10
  --shots <folder> --shot-every <n>
                      save every nth frame
  --trace             print every system call
)";

fs::path default_data() {
#ifdef _WIN32
    if (const char *base = std::getenv("APPDATA")) return fs::path(base) / "circuit";
#else
    if (const char *base = std::getenv("XDG_DATA_HOME")) return fs::path(base) / "circuit";
    if (const char *home = std::getenv("HOME")) return fs::path(home) / ".local/share/circuit";
#endif
    return "circuit-data";
}

bool parse(int argc, char **argv) {
    g_opt.data = default_data();
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "--disc" || a == "--game") g_opt.disc = value();  // NEST says --game
        else if (a == "--no-launcher") g_opt.launcher = false;
        else if (a == "--data") g_opt.data = value();
        else if (a == "--headless") g_opt.headless = true;
        else if (a == "--mute") g_opt.mute = true;
        else if (a == "--turbo") g_opt.turbo = true;
        else if (a == "--trace") g_opt.trace = true;
        else if (a == "--vblanks") g_opt.max_vblanks = std::strtoull(value().c_str(), nullptr, 0);
        else if (a == "--keys") g_opt.keys = value();
        else if (a == "--shots") g_opt.shots = value();
        else if (a == "--shot-every") g_opt.shot_every = u32(std::strtoul(value().c_str(), nullptr, 0));
        else return false;
    }
    return true;
}

std::string sha256(const std::vector<u8> &data) {
    AVSHA *sha = av_sha_alloc();
    av_sha_init(sha, 256);
    av_sha_update(sha, data.data(), data.size());
    u8 digest[32];
    av_sha_final(sha, digest);
    av_free(sha);
    std::string out;
    for (const u8 b : digest) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", b); out += hex; }
    return out;
}

int fail(const std::string &why) {
    std::fprintf(stderr, "circuit: %s\n", why.c_str());
#ifdef _WIN32
    // There's no console on Windows, so it would just close without saying why.
    if (!g_opt.headless) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Circuit", why.c_str(), nullptr);
#endif
    return 1;
}

}  // namespace

bool circuit::check_disc(const std::string &path, std::string &status) {
    if (!open_disc(path, status)) return false;
    const auto program = read_disc_file(kProgram);
    status = program.empty() ? "This isn't a PSP game" : sha256(program) != ACFF_SHA256 ? "Not the supported version, it has to be ULJS-19001" : "Verified: ULJS-19001";
    return status.starts_with("Verified");
}

int main(int argc, char **argv) {
    if (!parse(argc, argv)) { std::fputs(kUsage, stderr); return 2; }
    std::string error;
    std::error_code ec;
    fs::create_directories(g_opt.data / "ms0", ec);
    if (!g_opt.shots.empty()) fs::create_directories(g_opt.shots, ec);
    load_settings(g_opt.data / "pc_settings.ini");

    try {
        psprecomp::Runtime runtime;
        g_rt = &runtime;
        if (!host_open(error)) return fail(error);
        if (g_opt.launcher && !ui::run_launcher()) { host_close(); return 0; }
        if (g_opt.disc.empty()) g_opt.disc = setting("disc");
        if (!check_disc(g_opt.disc.string(), error)) { host_close(); return fail("'" + g_opt.disc.string() + "': " + error); }
        const auto elf = psprecomp::Elf32Image::from_bytes(read_disc_file(kProgram), "BOOT.BIN");
        (void)elf.load_and_relocate(runtime.memory());
        u32 end = 0;
        for (std::size_t i = 0; i < elf.segments().size(); ++i)
            if (elf.segments()[i].type == 1) end = std::max(end, elf.segment_runtime_address(i) + elf.segments()[i].memory_size);
        psprecomp::register_generated_functions(runtime);
        install_kernel();
        install_io();
        install_utility();
        install_sas();
        install_media();
        install_audio();
        install_ge();
        start_module(elf.runtime_entry(), end);
        runtime.run(elf.runtime_entry(), ~0ull);
        const std::string reason = runtime.stop_reason();
        const bool normal = reason == "window closed" || reason == "the game quit" || reason == "reached --vblanks";
        std::fprintf(stderr, "stopped after %llu vblanks: %s (pc %08x, ra %08x)\n", (unsigned long long)vblank_count(), reason.c_str(), runtime.cpu().pc, runtime.cpu().gpr[31]);
        audio_close();
        host_close();
        return normal ? 0 : 1;
    } catch (const std::exception &e) {
        return fail(e.what());
    }
}
