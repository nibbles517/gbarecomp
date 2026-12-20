// 3DS port of tools/test_rom_runner: runs a recompiled jsmolka gba-tests ROM
// (embedded at build time) on real hardware and reports the result on screen.
// r12 == 0 means every test passed; otherwise r12 is the failing test number.
#include <3ds.h>

#include <cstdint>
#include <cstdio>

#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "sha1.h"

#include "embedded_rom.h"  // kEmbeddedRom / kEmbeddedRomSize / kEmbeddedRomName

// Recompiled guest code still recurses through dispatch; the libctru default
// main-thread stack (32 KiB) is far too small for it.
extern "C" { u32 __stacksize__ = 1024 * 1024; }

namespace {
int run_rom(u64* elapsed_ticks, int* steps_out) {
    static gba::GbaBus bus;
    static gba::GbaPpu ppu;
    bus.set_rom(kEmbeddedRom, kEmbeddedRomSize);
    bus.io().set_ppu(&ppu);
    bus.io().set_bus(&bus);
    gbarecomp::set_active_bus(&bus);
    gbarecomp::set_active_ppu(&ppu);
    runtime_init(&bus);
    const auto sha = gba::sha1(kEmbeddedRom, kEmbeddedRomSize).hex();
    if (!runtime_bind_native_ram_image(kEmbeddedRom, static_cast<uint32_t>(kEmbeddedRomSize),
                                       sha.c_str())) {
        std::printf("cannot bind RAM guards\n");
        return -1;
    }
    for (int i = 0; i < 16; ++i) g_cpu.R[i] = 0;
    g_cpu.R[15] = 0x080000C0u;
    g_cpu.R[13] = 0x03007F00u;
    g_cpu.banked_sp[ARM_BANK_USER] = 0x03007F00u;
    g_cpu.banked_sp[ARM_BANK_IRQ] = 0x03007FA0u;
    g_cpu.banked_sp[ARM_BANK_SUPERVISOR] = 0x03007FE0u;
    g_cpu.cpsr = CPSR_I_BIT | CPSR_F_BIT | 0x1Fu;

    const u64 start = svcGetSystemTick();
    uint32_t prev_pc = ~0u;
    int stuck = 0, steps = 0;
    for (int i = 0; i < 5'000'000; ++i) {
        runtime_dispatch(g_cpu.R[15]);
        ++steps;
        if (g_cpu.R[15] == prev_pc) {
            if (++stuck >= 256) break;
        } else {
            stuck = 0;
            prev_pc = g_cpu.R[15];
        }
    }
    *elapsed_ticks = svcGetSystemTick() - start;
    *steps_out = steps;
    return static_cast<int>(g_cpu.R[12]);
}
}  // namespace

int main() {
    gfxInitDefault();
    consoleInit(GFX_TOP, nullptr);
    std::printf("gbarecomp 3DS CPU test\nROM: %s (%u bytes)\n\n", kEmbeddedRomName,
                static_cast<unsigned>(kEmbeddedRomSize));
    gfxFlushBuffers();
    gfxSwapBuffers();

    u64 ticks = 0;
    int steps = 0;
    const int r12 = run_rom(&ticks, &steps);
    std::printf("steps:   %d\nfinal PC: 0x%08lX\nr12:     %d\ntime:    %.2f ms\n\n",
                steps, static_cast<unsigned long>(g_cpu.R[15]), r12,
                ticks / static_cast<double>(SYSCLOCK_ARM11) * 1000.0);
    if (r12 == 0) std::printf("\x1b[32mRESULT: PASS (all tests)\x1b[0m\n");
    else std::printf("\x1b[31mRESULT: FAIL at test #%d\x1b[0m\n", r12);
    std::printf("\nPress START to exit.\n");

    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    gfxExit();
    return 0;
}
