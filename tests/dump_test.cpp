// The dump's stability rule, for tests/test_texmods_c.py:
//  A. a texture whose content is unchanged for `due` is dumped once (the file round-trips);
//  B. a texture whose content changes every tick is never dumped, and the map does not grow
//     per name (it is keyed by address, so it stays bounded).
// The due is shortened (milliseconds) so the test does not wait ten seconds.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>
#include "fci_texmods.h"
#include "kernel/kernel.h"

namespace kernel {
uint8_t* g_base = nullptr;  // the guest memory for the test
}
namespace mem {
uint32_t VirtualFromPhysical(uint32_t) { return 0; }
}

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    const std::filesystem::path dir(argv[1]);
    kernel::g_base = new uint8_t[1 << 20];
    const auto due = std::chrono::milliseconds(150);
    fci_texmods::Init(dir, true, false, due);

    // A. one 8x8 DXT1 (four 4x4 blocks, 32 bytes), unchanged: it comes due and is written once
    const uint32_t a = 0x100;
    for (int i = 0; i < 32; i++)
        kernel::g_base[a + i] = (uint8_t)(i * 7 + 3);
    fci_texmods::Upload up;
    up.data = a;
    up.width = 8;
    up.height = 8;
    up.depth = 1;
    up.levels = 1;
    up.format = 0x0C;  // DXT1
    up.cube = false;
    up.top = kernel::g_base + a;
    up.top_size = 32;
    up.palette = nullptr;
    const uint64_t name = fci_tex::Texname(up.top, up.top_size, up.palette);
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long)name);
    fci_texmods::Uploaded(up);
    for (int i = 0; i < 40; i++) {
        fci_texmods::Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const std::filesystem::path file = dir / "dump" / (std::string(hex) + ".dds");
    for (int i = 0; i < 200 && !std::filesystem::exists(file); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    bool exists = std::filesystem::exists(file);
    size_t size = exists ? std::filesystem::file_size(file) : 0;
    int reparsed = 0;
    uint32_t rw = 0, rh = 0, rl = 0;
    if (exists) {
        std::ifstream in(file, std::ios::binary);
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        fci_texmods::Loaded l;
        if (fci_texmods::ParseDds(b, l)) {
            reparsed = 1;
            rw = l.width;
            rh = l.height;
            rl = l.levels;
        }
    }
    const uint32_t written_a = fci_texmods::Dump()->written();
    const size_t tracked_a = fci_texmods::Dump()->tracked();

    // B. one 8x8 DXT1 whose content changes on every upload: never stable, so never dumped, and the
    //    map gains one address (not one entry per name)
    const uint32_t b = 0x200;
    fci_texmods::Upload upb;
    upb.data = b;
    upb.width = 8;
    upb.height = 8;
    upb.depth = 1;
    upb.levels = 1;
    upb.format = 0x0C;
    upb.cube = false;
    upb.top = kernel::g_base + b;
    upb.top_size = 32;
    upb.palette = nullptr;
    for (int i = 0; i < 50; i++) {
        for (int j = 0; j < 32; j++)
            kernel::g_base[b + j] = (uint8_t)(i * 31 + j);  // a new name each time
        upb.top = kernel::g_base + b;
        fci_texmods::Uploaded(upb);
        fci_texmods::Tick();
    }
    const uint32_t written_b = fci_texmods::Dump()->written();
    const size_t tracked_b = fci_texmods::Dump()->tracked();

    // C. an 8x8 DXT1 uploaded once, then its memory reused for other data with no new upload (a freed
    //    texture): when it comes due the bytes are no longer the named texture, so nothing is written
    //    under that name and the address is dropped
    const uint32_t c = 0x300;
    for (int j = 0; j < 32; j++)
        kernel::g_base[c + j] = (uint8_t)(j * 13 + 5);
    fci_texmods::Upload upc = upb;
    upc.data = c;
    upc.top = kernel::g_base + c;
    const uint64_t name_c = fci_tex::Texname(upc.top, upc.top_size, nullptr);
    char hex_c[24];
    std::snprintf(hex_c, sizeof hex_c, "%016llx", (unsigned long long)name_c);
    fci_texmods::Uploaded(upc);
    // the reuse
    for (int j = 0; j < 32; j++)
        kernel::g_base[c + j] = (uint8_t)(255 - j);
    for (int i = 0; i < 40; i++) {
        fci_texmods::Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const bool file_c = std::filesystem::exists(dir / "dump" / (std::string(hex_c) + ".dds"));
    const uint32_t written_c = fci_texmods::Dump()->written();
    const size_t tracked_c = fci_texmods::Dump()->tracked();

    std::printf("name %s\n", hex);
    std::printf("file %d %zu\n", exists ? 1 : 0, size);
    std::printf("reparsed %d %u %u %u\n", reparsed, rw, rh, rl);
    std::printf("written_a %u\n", written_a);
    std::printf("tracked_a %zu\n", tracked_a);
    std::printf("written_b %u\n", written_b);
    std::printf("tracked_b %zu\n", tracked_b);
    std::printf("file_c %d\n", file_c ? 1 : 0);
    std::printf("written_c %u\n", written_c);
    std::printf("tracked_c %zu\n", tracked_c);
    // the worker thread is left to the process exit: a clean join hits a seccomp quirk in some
    // containers (the file above is the observable, and it is written before this point)
    return 0;
}
