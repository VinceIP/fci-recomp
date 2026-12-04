#pragma once
// fci_texname v1: the frozen 64-bit name of a guest texture (re/notes/TEXTURES.md). A pack's files
// are named by it, so it must not move if the runtime's gpu::Hash changes.
#include <cstddef>
#include <cstdint>

namespace fci_tex {
// 16-byte steps through a 64 x 64 -> 128-bit multiply-xor mix; the seed chains a second pass
uint64_t TexHash(const void* p, size_t n, uint64_t seed);
// the name: the top level as the guest holds it; P8 chains the 256 palette colours
uint64_t Texname(const void* p, size_t n, const uint32_t* palette = nullptr);
}   // namespace fci_tex
