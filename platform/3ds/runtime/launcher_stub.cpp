// The desktop launcher is an SDL2/ImGui front end. On 3DS the entry point
// assembles the command line itself (platform_3ds.cpp), so preboot is a no-op.
#include "game_launcher_boot.h"

int game_launcher_preboot(std::vector<std::string>&, const gbarecomp::RunOptions&) {
    return 0;
}
