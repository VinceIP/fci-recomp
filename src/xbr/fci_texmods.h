#pragma once
// Texture mods (re/notes/TEXTURES.md): replace a guest texture with a pack file named by its
// frozen fci_texname, and dump the game's textures to <mods-dir>\dump\ once their content has
// been unchanged for 10 seconds. The dump and the replacement share the name.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "fci_texname.h"

namespace fci_texmods {

// a pack file decoded: per level, tightly packed rows (DXT: the BC blocks, 8 or 16 bytes a row of 4x4
// blocks; BGRA8: 4 bytes a texel)
struct Loaded {
    uint32_t width = 0, height = 0, levels = 0;
    int format = -1;   // 0 BGRA8, 1 DXT1, 2 DXT3, 3 DXT5; -1: none
    std::vector<std::vector<uint8_t>> data;
};

// the DDS header parse: DXT1/3/5 and A8R8G8B8/X8R8G8B8, 2D, with the mip chain; false on any other
// format, a cube or a 3D texture, a size that does not fit the file, or a truncated file
bool ParseDds(const std::vector<uint8_t>& file, Loaded& out);
// a PNG's level 0 through WIC as BGRA8, its mips CPU box-filtered; false when the file will not decode
bool LoadPng(const std::filesystem::path& file, Loaded& out);
// one mip: the box filter of the level above (BGRA8)
void BoxFilter(const std::vector<uint8_t>& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out);

// the pack index: <mods-dir>\<pack>\textures\<16 hex>.dds|.png, packs in name order, a later pack wins
struct Index {
    int packs = 0;                                               // the pack folders with a textures\ folder
    std::unordered_map<uint64_t, std::filesystem::path> files;   // name -> file, the winner
    // scan the mods dir; logs the count, each clash once
    void Scan(const std::filesystem::path& mods_dir);
    const std::filesystem::path* Find(uint64_t name) const;
};

// one guest texture's upload, on the render thread: the top level as the guest holds it, its P8 palette
// (nullptr without one), and the present the upload belongs to
struct Upload {
    uint32_t data = 0;   // the guest address
    uint32_t width = 0, height = 0, depth = 1, levels = 1;
    uint32_t format = 0;   // the console format
    bool cube = false;
    bool linear = false;   // a linear texture: rows at pitch, not swizzled
    uint32_t pitch = 0;
    const uint8_t* top = nullptr;
    uint32_t top_size = 0;
    const uint32_t* palette = nullptr;
    uint64_t name = 0;   // the fci_texname, computed by the caller (0: the dumper computes it)
};

// the dump: keeps the names whose content stayed unchanged at their address for 10 seconds and writes
// the default: ten seconds of unchanged content (re/notes/TEXTURES.md)
constexpr auto kDueDefault = std::chrono::seconds(10);

// them once, on a worker thread; DXT as the guest holds it (all mips), the rest as PNG level 0
class Dumper {
  public:
    // due is the time a texture's content must stay unchanged before it is dumped (ten seconds;
    // shorter in the tests)
    Dumper(std::filesystem::path dir, std::chrono::steady_clock::duration due = kDueDefault);
    ~Dumper();
    // one upload, on the render thread (the bytes are copied for the worker when an address comes due)
    void Note(const Upload& up);
    // one present, on the render thread: the addresses whose content has been unchanged this long come due
    void Tick();
    uint32_t written() const;
    // the names excluded so far, for the exit log
    const std::vector<std::string>& skipped() const { return skipped_; }
    // the addresses tracked (bounded by the live guest textures), for the tests
    size_t tracked() const;

  private:
    // the stability of one guest address: the name of what is there and since when; a content change
    // (a new name) resets the clock. Keyed by address, so a texture rewritten every frame does not
    // add an entry per name.
    struct Entry {
        uint64_t name = 0;
        std::chrono::steady_clock::time_point since{};
        uint32_t w = 0, h = 0, depth = 1, levels = 1;
        uint32_t format = 0;
        bool linear = false;
        uint32_t pitch = 0;
        std::vector<uint32_t> palette;   // a copy: the caller's palette is gone by the time the dump is due
    };
    void CheckDue();
    std::filesystem::path dir_;
    std::chrono::steady_clock::duration due_;
    std::unordered_map<uint32_t, Entry> entries_;   // by guest address
    std::set<uint64_t> written_names_;              // the names written: each is written once, at any address
    std::vector<std::string> skipped_;
    std::vector<std::function<bool()>> queue_;   // the write jobs; true when the file is written
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread worker_;
    uint32_t written_ = 0;
};

// the session, set at init from the RECOMP_FCI_XBR_* options
void Init(const std::filesystem::path& mods_dir, bool dump, bool packs,
          std::chrono::steady_clock::duration due = kDueDefault);
// a guest texture that is a font page: the dump excludes it; set at init (the glyph code owns the check)
void SetFontCheck(std::function<bool(const Upload&)> fn);
Index& Packs();
bool PacksOn();
// a texture about to be uploaded: the pack's file for its name, decoded (nullptr without one), the
// name of the top level in out_name
const Loaded* Replace(const Upload& up, uint64_t& out_name);
// a texture uploaded; the dump notes it (up.name is the fci_texname, so it is not hashed again)
void Uploaded(const Upload& up);
// one present; the dump checks which addresses have been unchanged long enough
void Tick();
Dumper* Dump();
// the exit log: the dump's count
void Shutdown();

}   // namespace fci_texmods
