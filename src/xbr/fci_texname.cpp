// fci_texname v1 (re/notes/TEXTURES.md): the frozen 64-bit name a texture pack's files are named by.
// It is this function, not the runtime's gpu::Hash: if the hash the renderer uses changes, the names
// the packs were built with must not move with it.
#include "fci_texname.h"

#include <cstring>

namespace fci_tex {
namespace {
constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xE7037ED1A0B428DBull;

uint64_t Mix(uint64_t a, uint64_t b)
{
#if defined(_MSC_VER) && !defined(__clang__)   // FCI: MSVC has no __int128; same product via _umul128
    uint64_t hi, lo = _umul128(a, b, &hi);
    return lo ^ hi;
#else
    unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
    return uint64_t(r) ^ uint64_t(r >> 64);
#endif
}
}   // namespace

uint64_t TexHash(const void* p, size_t n, uint64_t seed)
{
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t s = seed ^ k0;
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t x, y;
        std::memcpy(&x, b + i, 8);
        std::memcpy(&y, b + i + 8, 8);
        s = Mix(x ^ k1, y ^ s);
    }
    if (size_t r = n - i) {
        uint64_t x = 0, y = 0;
        if (r >= 8) {
            std::memcpy(&x, b + i, 8);
            std::memcpy(&y, b + n - 8, 8);
        } else {
            std::memcpy(&x, b + i, r);
        }
        s = Mix(x ^ k1, y ^ s ^ r);
    }
    return Mix(s ^ k0, n ^ k1);
}

uint64_t Texname(const void* p, size_t n, const uint32_t* palette)
{
    uint64_t h = TexHash(p, n, 0);
    return palette ? TexHash(palette, 256 * sizeof(uint32_t), h) : h;
}

}   // namespace fci_tex
