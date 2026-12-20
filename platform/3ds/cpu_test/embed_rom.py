#!/usr/bin/env python3
"""Write a C++ header that embeds a ROM image: embed_rom.py <rom> <out.h>."""
import os, sys
rom, out = sys.argv[1], sys.argv[2]
data = open(rom, 'rb').read()
with open(out, 'w') as f:
    f.write('#pragma once\n#include <cstddef>\n#include <cstdint>\n')
    f.write('alignas(4) static const uint8_t kEmbeddedRom[] = {\n')
    for i in range(0, len(data), 16):
        f.write(','.join(str(b) for b in data[i:i + 16]) + ',\n')
    f.write('};\nstatic const std::size_t kEmbeddedRomSize = sizeof(kEmbeddedRom);\n')
    f.write('static const char kEmbeddedRomName[] = "%s";\n' % os.path.basename(rom))
