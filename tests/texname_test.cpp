/* fci_texname v1's unit test: asserts the frozen vectors and prints the names of a set of
 * synthetic patterns (lengths that hit every tail case of the 16-byte stepping, with and without
 * the P8 palette chain) for tests/test_texname_c.py to compare with tools/texname.py, the Python
 * twin the pack tool imports.
 *
 * Built and run natively by tests/test_texname_c.py against the shipping source
 * (src/xbr/fci_texname.cpp), so the test exercises the runtime's own code, not a copy:
 *
 *   g++ -std=c++17 -O2 -Wall -Werror src/xbr/fci_texname.cpp tests/texname_test.cpp -o texname_test
 */
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>

#include "fci_texname.h"

static int nfail, ntotal;

static void check(const char* name, uint64_t got, const char* want)
{
    ntotal++;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)got);
    if (std::strcmp(buf, want) != 0) {
        nfail++;
        std::printf("FAIL %s: want %s, got %s\n", name, want, buf);
    } else {
        std::printf("ok   %s\n", name);
    }
}

/* print one pattern's name; the Python twin computes the same from the same bytes */
static void named(const char* id, const std::vector<uint8_t>& b, const uint32_t* palette)
{
    ntotal++;
    uint64_t h = fci_tex::Texname(b.data(), b.size(), palette);
    std::printf("name %s %016llx\n", id, (unsigned long long)h);
}

int main()
{
    /* the frozen vectors (re/notes/TEXTURES.md); a change to any of them renames every pack */
    std::vector<uint8_t> v1(64), v2(13), v3(1024);
    for (size_t i = 0; i < v1.size(); i++) v1[i] = uint8_t(i);
    for (size_t i = 0; i < v2.size(); i++) v2[i] = uint8_t(0xA0 + i);
    for (size_t i = 0; i < v3.size(); i++) v3[i] = uint8_t((i * 7 + 3) & 0xFF);
    check("vector-64", fci_tex::Texname(v1.data(), v1.size()), "45424f3f820d2602");
    check("vector-13", fci_tex::Texname(v2.data(), v2.size()), "70aaf97e5be51d87");
    check("vector-1024", fci_tex::Texname(v3.data(), v3.size()), "2210755ef8f4328a");

    /* the P8 palette: 256 colours, the i-th a step of 257 over RGB, opaque */
    std::vector<uint32_t> pal(256);
    for (int i = 0; i < 256; i++) pal[i] = 0xFF000000u | uint32_t((i * 257) & 0xFFFFFFu);

    /* lengths across the tail cases: 0, 3, 8, 15, 16, 17, 64, 1608 (tail 8), 65536 (a top level) */
    auto pattern = [](size_t n, uint32_t a, uint32_t b) {
        std::vector<uint8_t> v(n);
        for (size_t i = 0; i < n; i++) v[i] = uint8_t((i * a + b) & 0xFF);
        return v;
    };
    std::vector<uint8_t> p0(0), p3(3), p5(8), p6(15), p4(16), p7(17), p8(1608), p9(65536);
    p3 = pattern(3, 53, 11);
    p5 = pattern(8, 113, 5);
    p6 = pattern(15, 97, 3);
    p4 = pattern(16, 17, 1);
    p7 = pattern(17, 31, 7);
    p8 = pattern(1608, 19, 13);
    p9 = pattern(65536, 131, 17);

    named("empty", p0, nullptr);
    named("tail-3", p3, nullptr);
    named("tail-8", p5, nullptr);
    named("tail-15", p6, nullptr);
    named("block-16", p4, nullptr);
    named("block-17", p7, nullptr);
    named("tail-8-big", p8, nullptr);
    named("top-64k", p9, nullptr);
    named("top-64k-pal", p9, pal.data());
    named("vector-64-pal", v1, pal.data());

    std::printf("%d checks, %d failed\n", ntotal, nfail);
    return nfail ? 1 : 0;
}
