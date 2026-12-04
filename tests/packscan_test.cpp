// The pack scan's test: scans the mods directory given by argv[1] with fci_texmods::Index::Scan and
// prints the pack count and each name to its file, for tests/test_texmods_c.py to check the order
// and the clash rules (the lexicographic order of the pack directories, one file per name).
#include <cstdio>
#include <filesystem>
#include "fci_texmods.h"

namespace kernel {
uint8_t* g_base = nullptr;  // the guest memory (unused by the scan)
}
namespace mem {
uint32_t VirtualFromPhysical(uint32_t) { return 0; }
}

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    fci_texmods::Index idx;
    idx.Scan(argv[1]);
    std::printf("packs %d\n", idx.packs);
    for (auto& [name, path] : idx.files)
        std::printf("file %016llx %s %s\n", static_cast<unsigned long long>(name),
                    path.parent_path().parent_path().filename().string().c_str(),
                    path.filename().string().c_str());  // <mods>/<pack>/textures/<file>
    return 0;
}
