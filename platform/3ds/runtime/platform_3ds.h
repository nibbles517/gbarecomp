// Nintendo 3DS process entry: brings up libctru services, builds the runtime
// command line from files on the SD card, and runs the game.
#pragma once

namespace gbarecomp {
int n3ds_main(int (*game_main)(int, char**), int argc, char** argv);
}
