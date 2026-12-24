// Nintendo 3DS process entry.
//
// Layout on the SD card (GBARECOMP_3DS_DATA_DIR, default sdmc:/3ds/<target>/):
//   rom.gba        original cartridge (required; verified by SHA-1 as on PC)
//   gba_bios.bin   original BIOS (only for titles that need firmware services)
//   save.sav       cartridge save, created by the runtime
// The game's config is bundled in the app's romfs as romfs:/game.toml.
//
// Diagnostics print to the bottom screen; the game draws on the top screen.
#include "platform_3ds.h"

#include <3ds.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef GBARECOMP_3DS_DATA_DIR
#define GBARECOMP_3DS_DATA_DIR "sdmc:/3ds/gbarecomp/"
#endif

// Recompiled code recurses through dispatch and the runtime keeps large
// frames; desktop builds reserve 16 MiB. 4 MiB fits Old 3DS app memory.
extern "C" {
u32 __stacksize__ = 4 * 1024 * 1024;
// libctru splits free app memory evenly between the heap and linear (GPU/DSP)
// memory by default. Recompiled code leaves an Old 3DS little room; the
// framebuffers, console, GPU command buffer, picture texture and audio
// buffers need about 1.6 MiB of linear memory, so keep 3 MiB there and give
// the rest to the heap (ROM image + runtime).
u32 __ctru_linear_heap_size = 3 * 1024 * 1024;
}

namespace gbarecomp {
namespace {
// libstdc++'s std::filesystem follows POSIX: only a leading '/' is absolute,
// so "sdmc:/x" and "romfs:/x" look relative and absolute() prefixes the cwd.
// After chdir("sdmc:/"), plain "/x" paths address the SD card; the runtime
// only ever sees those.
std::string sd_path(const std::string& path) {
    const std::string prefix = "sdmc:";
    return path.compare(0, prefix.size(), prefix) == 0 ? path.substr(prefix.size()) : path;
}

// Copy romfs:/game.toml to the data folder when missing or different, so
// the runtime loads a plain SD path (and the player can inspect it).
bool stage_config(const std::string& sd_target) {
    FILE* in = std::fopen("romfs:/game.toml", "rb");
    if (!in) return false;
    std::string bundled;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, in)) > 0;) bundled.append(buf, n);
    std::fclose(in);
    std::string current;
    if (FILE* cur = std::fopen(sd_target.c_str(), "rb")) {
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, cur)) > 0;) current.append(buf, n);
        std::fclose(cur);
    }
    if (current == bundled) return true;
    FILE* out = std::fopen(sd_target.c_str(), "wb");
    if (!out) return false;
    const bool ok = std::fwrite(bundled.data(), 1, bundled.size(), out) == bundled.size();
    return std::fclose(out) == 0 && ok;
}

bool exists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

void wait_for_exit(const char* message) {
    std::printf("\n%s\nPress START to exit.\n", message);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}
}  // namespace

int n3ds_main(int (*game_main)(int, char**), int, char** argv) {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, nullptr);
    romfsInit();
    // New 3DS: 804 MHz clock and L2 cache. No effect on an Old 3DS.
    osSetSpeedupEnable(true);

    // Diagnostic replay recording costs memory, CPU and SD writes.
    setenv("GBARECOMP_DIAGNOSTICS", "0", 1);

    chdir("sdmc:/");
    const std::string dir = sd_path(GBARECOMP_3DS_DATA_DIR);
    mkdir(dir.c_str(), 0777);
    s64 app_mem = 0;
    svcGetSystemInfo(&app_mem, 0, 1);  // APPLICATION region size
    std::printf("gbarecomp 3DS\ndata: %s\napp memory: %lld KiB, heap free: %lu KiB\n",
                dir.c_str(), static_cast<long long>(app_mem / 1024),
                static_cast<unsigned long>(osGetMemRegionFree(MEMREGION_APPLICATION) / 1024));

    const std::string rom = dir + "rom.gba";
    if (!exists(rom)) {
        std::printf("\nMissing %s\n", rom.c_str());
        wait_for_exit("Copy your cartridge dump there as rom.gba.");
        romfsExit();
        gfxExit();
        return 1;
    }

    const std::string config = dir + "game.toml";
    if (!stage_config(config)) {
        std::printf("\nCannot write %s\n", config.c_str());
        wait_for_exit("Check that the SD card is not write-protected.");
        romfsExit();
        gfxExit();
        return 1;
    }

    std::vector<std::string> args = {
        sd_path(argv && argv[0] ? argv[0] : "/3ds/gbarecomp.3dsx"),
        "--config", config,
        "--rom", rom,
        "--save-path", dir + "save.sav",
        "--state-dir", dir + "states",
        "--window",
    };
    const std::string bios = dir + "gba_bios.bin";
    if (exists(bios)) {
        args.push_back("--bios");
        args.push_back(bios);
    }
    std::vector<char*> av;
    for (auto& a : args) av.push_back(a.data());
    av.push_back(nullptr);

    const int result = game_main(static_cast<int>(args.size()), av.data());
    if (result != 0) {
        char line[64];
        std::snprintf(line, sizeof line, "The game exited with code %d.", result);
        wait_for_exit(line);
    }
    romfsExit();
    gfxExit();
    return result;
}

}  // namespace gbarecomp
