// The DDS parser's test: parses each file in the directory given by argv[1] with
// fci_texmods::ParseDds (a .png with LoadPng) and prints the result for tests/test_texmods_c.py to check.
// The files are written by tools/dds.py (the same code the pack tool uses).
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include "fci_texmods.h"

namespace kernel {
uint8_t* g_base = nullptr;  // the guest memory (unused by the parse)
}
namespace mem {
uint32_t VirtualFromPhysical(uint32_t) { return 0; }
}

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (auto& e : std::filesystem::directory_iterator(argv[1], ec))
        if (e.is_regular_file(ec))
            files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        fci_texmods::Loaded l;
        bool png = f.extension() == ".png";
        if (png ? fci_texmods::LoadPng(f, l) : fci_texmods::ParseDds(b, l)) {
            std::printf("ok %s %u %u %u %d", f.filename().string().c_str(), l.width, l.height, l.levels, l.format);
            for (auto& d : l.data)
                std::printf(" %zu", d.size());
            if (png && !l.data.empty() && l.data[0].size() >= 4)  // the first texel, BGRA
                std::printf(" px %u %u %u %u", l.data[0][0], l.data[0][1], l.data[0][2], l.data[0][3]);
            std::printf("\n");
        } else {
            std::printf("reject %s\n", f.filename().string().c_str());
        }
    }
    return 0;
}
