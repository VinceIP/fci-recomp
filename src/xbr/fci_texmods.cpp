// Texture mods (re/notes/TEXTURES.md): the pack index, the file loaders (DDS parsed by hand, PNG
// through WIC) and the dump, behind the fci_texmods interface. The guest path is one point:
// BindGuestTexture computes the name of the top level it is about to upload and asks for the
// replacement (src/xbr/gpu/d3d12.cpp).
#include "fci_texmods.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>

#if defined(_WIN32)
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>   // WIC (pulls windows.foundation.h)
#endif

#include "gpu/texture.h"
#include "kernel/kernel.h"

namespace fci_texmods {
namespace {

char hexbuf[17];
const char* NameHexOf(uint64_t name)
{
    std::snprintf(hexbuf, sizeof hexbuf, "%016llx", (unsigned long long)name);
    return hexbuf;
}

constexpr int kCacheMax = 128;   // decoded pack files kept; the oldest gives way

// the console format's names in the log (texture.cpp's table)
const char* FmtName(uint32_t fmt) { return gpu::Format(fmt).name; }
const char* FmtNameLoaded(int fmt)
{ return fmt == 0 ? "bgra8" : fmt == 1 ? "dxt1" : fmt == 2 ? "dxt3" : fmt == 3 ? "dxt5" : "none"; }

// a whole file's bytes; empty when it will not read
std::vector<uint8_t> ReadAll(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return {};
    in.seekg(0, std::ios::end);
    std::streamsize n = in.tellg();
    if (n <= 0)
        return {};
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> b((size_t)n);
    if (!in.read(reinterpret_cast<char*>(b.data()), n))
        return {};
    return b;
}

// the console format the dump file is named for: DXT1/3/5 only
bool IsDumpDxt(uint32_t fmt) { return fmt == 0x0C || fmt == 0x0E || fmt == 0x0F; }

// the session, set at init
std::filesystem::path g_mods_dir;
bool g_packs_on = true;
std::function<bool(const Upload&)> g_font_check;
Index g_index;
Dumper* g_dumper = nullptr;
std::unordered_map<uint64_t, Loaded> g_cache;   // the decoded pack files
std::vector<uint64_t> g_cache_order;
std::set<uint64_t> g_logged;   // the names logged (a replacement, or a file that will not load)

}   // namespace

// ---- DDS --------------------------------------------------------------------------------------
// The DDS files the packs use: DXT1/3/5 and A8R8G8B8/X8R8G8B8, 2D, with the mip chain. The header is
// the 128-byte DIRECTDRAWSCURFACE, the pixel data the levels back to back.

namespace {
// the on-disk DDS header (after the 4-byte "DDS " magic): dwSize@4, dwFlags@8, dwHeight@12,
// dwWidth@16, dwPitch@20, dwDepth@24, dwMipMapCount@28, dwReserved1[11]@32, ddspf@76 (32 bytes),
// dwCaps@108, dwCaps2@112, dwCaps3@116, dwCaps4@120, dwReserved2@124, then the levels.
constexpr uint32_t kDdsMagic = 0x20534444;   // "DDS "
constexpr uint32_t kDdsSize = 124;
constexpr uint32_t kDdsCaps = 0x1, kDdsHeight = 0x2, kDdsWidth = 0x4, kDdsPitch = 0x8, kDdsMips = 0x20000,
                   kDdsPf = 0x1000;
constexpr uint32_t kPfAlpha = 0x1, kPfFourcc = 0x4,
                   kPfRgb = 0x40;   // DDSPF_ALPHAPIXELS, DDSPF_FOURCC, DDSPF_RGB
constexpr uint32_t kFourccDxt1 = 0x31545844, kFourccDxt3 = 0x33545844,
                   kFourccDxt5 = 0x35545844;   // 'DXT1'...
constexpr uint32_t kCapsTexture = 0x1000, kCapsComplex = 0x8, kCapsMip = 0x400000;
constexpr uint32_t kCaps2Cube = 0x200, kCaps2Volume = 0x200000;

uint32_t Le32(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// one level's bytes: DXT in 4x4 blocks, 32-bit one texel 4 bytes
uint32_t LevelBytes(uint32_t w, uint32_t h, uint32_t l, bool dxt, int bits)
{
    uint32_t lw = std::max(w >> l, 1u), lh = std::max(h >> l, 1u);
    if (dxt)
        return ((lw + 3) / 4) * ((lh + 3) / 4) * uint32_t(bits);   // 4x4 blocks, rounded up per axis
    return lw * lh * 4;
}

// the whole chain's bytes
uint32_t ChainBytes(uint32_t w, uint32_t h, uint32_t mips, bool dxt, int bits)
{
    uint32_t total = 0;
    for (uint32_t l = 0; l < mips; l++)
        total += LevelBytes(w, h, l, dxt, bits);
    return total;
}

// the pixel format's kind: the dxt bits (0 for 32-bit). pf points at ddspf (offset 76 in the file).
bool PixelFormat(const uint8_t* pf, bool& dxt, int& bits)
{
    dxt = false;
    bits = 0;
    if (Le32(pf + 0) != 32)
        return false;   // ddspf.dwSize
    uint32_t flags = Le32(pf + 4);
    if (flags & kPfFourcc) {
        uint32_t fourcc = Le32(pf + 8);
        if (fourcc == kFourccDxt1) {
            dxt = true;
            bits = 8;
            return true;
        }
        if (fourcc == kFourccDxt3 || fourcc == kFourccDxt5) {
            dxt = true;
            bits = 16;
            return true;
        }
        return false;   // a fourcc we do not know
    }
    if ((flags & (kPfRgb | kPfAlpha)) == (kPfRgb | kPfAlpha) && Le32(pf + 12) == 32)
        return true;   // A8R8G8B8 and X8R8G8B8 (the alpha mask is unused) both upload as BGRA8
    return false;
}
}   // namespace

bool ParseDds(const std::vector<uint8_t>& file, Loaded& out)
{
    if (file.size() < 128 || Le32(&file[0]) != kDdsMagic || Le32(&file[4]) != kDdsSize)
        return false;
    uint32_t flags = Le32(&file[8]);
    if ((flags & (kDdsCaps | kDdsHeight | kDdsWidth | kDdsPf))
        != (kDdsCaps | kDdsHeight | kDdsWidth | kDdsPf))
        return false;
    uint32_t h = Le32(&file[12]), w = Le32(&file[16]);
    if (w < 1 || h < 1 || w > 16384 || h > 16384)
        return false;
    // a mipmapped DDS sets COMPLEX (the spec, texconv), so only caps2 tells a cube or volume apart: 2D only (v1)
    if (Le32(&file[112]) & (kCaps2Cube | kCaps2Volume))
        return false;
    bool dxt;
    int bits;
    if (!PixelFormat(&file[76], dxt, bits))
        return false;
    uint32_t mips = 1;
    if (flags & kDdsMips) {   // dwMipMapCount is the total level count, the top level included
        uint32_t mc = Le32(&file[28]);
        if (mc > 25)
            return false;
        mips = mc ? mc : 1;
    }
    uint32_t need = ChainBytes(w, h, mips, dxt, bits);
    if (file.size() < 128 + need)
        return false;   // truncated
    out.width = w;
    out.height = h;
    out.levels = mips;
    out.format = dxt ? (bits == 8 ? 1 : Le32(&file[84]) == kFourccDxt3 ? 2 : 3) : 0;
    out.data.resize(mips);
    const uint8_t* px = &file[128];
    for (uint32_t l = 0; l < mips; l++) {
        uint32_t n = LevelBytes(w, h, l, dxt, bits);
        out.data[l].assign(px, px + n);
        px += n;
    }
    return true;
}

void BoxFilter(const std::vector<uint8_t>& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
{
    uint32_t w2 = std::max(w / 2, 1u), h2 = std::max(h / 2, 1u);
    out.resize(size_t(w2) * h2 * 4);
    for (uint32_t y = 0; y < h2; y++) {
        for (uint32_t x = 0; x < w2; x++) {
            // a 1-wide or 1-tall level has no second column or row: reuse the first
            uint32_t x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1);
            uint32_t y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
            const uint8_t* a = &src[(size_t(y0) * w + x0) * 4];
            const uint8_t* b = &src[(size_t(y0) * w + x1) * 4];
            const uint8_t* c = &src[(size_t(y1) * w + x0) * 4];
            const uint8_t* e = &src[(size_t(y1) * w + x1) * 4];
            uint8_t* o = &out[(size_t(y) * w2 + x) * 4];
            for (int k = 0; k < 4; k++)
                o[k] = uint8_t(((int(a[k]) + int(b[k]) + int(c[k]) + int(e[k])) + 2) / 4);
        }
    }
}

#if defined(_WIN32)
// a PNG through WIC (the system codec): level 0 as BGRA8, the mips box-filtered. WIC is the only
// Windows API in this file; the rest runs on the host compiler's standard C++.
namespace {
// mingw's wincodec.h has no pixel format GUIDs
const WICPixelFormatGUID kWicBgra32
        = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};
// GUID_ContainerFormatPng: CreateEncoder takes the container format, not the encoder's CLSID
const GUID kWicContainerPng = {0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};
}   // namespace

bool LoadPng(const std::filesystem::path& file, Loaded& out)
{
    // the render thread may not have joined COM; balanced on every return by the guard
    struct Co {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Co()
        {
            if (SUCCEEDED(hr))
                CoUninitialize();
        }
    } co;
    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory))))
        return false;
    IWICBitmapDecoder* decoder = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(file.wstring().c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &decoder))) {
        factory->Release();
        return false;
    }
    IWICBitmapFrameDecode* frame = nullptr;
    bool ok = SUCCEEDED(decoder->GetFrame(0, &frame));
    decoder->Release();
    if (!ok) {
        factory->Release();
        return false;
    }
    IWICFormatConverter* converter = nullptr;
    ok = SUCCEEDED(factory->CreateFormatConverter(&converter));
    if (ok)
        ok = SUCCEEDED(converter->Initialize(frame, kWicBgra32, WICBitmapDitherTypeNone, nullptr, 0.0,
                                             WICBitmapPaletteTypeCustom));
    uint32_t w = 0, h = 0;
    if (ok)
        ok = SUCCEEDED(converter->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 16384 && h <= 16384;
    std::vector<uint8_t> px;
    if (ok) {
        px.resize(size_t(w) * h * 4);
        ok = SUCCEEDED(converter->CopyPixels(nullptr, w * 4, px.size(), px.data()));
    }
    if (converter)
        converter->Release();
    frame->Release();
    factory->Release();
    if (!ok)
        return false;
    out.width = w;
    out.height = h;
    out.format = 0;
    out.data.resize(1);
    out.data[0] = std::move(px);
    for (uint32_t lw = w, lh = h; lw > 1 || lh > 1;) {   // mips down to 1x1; out keeps the top size
        std::vector<uint8_t> next;
        BoxFilter(out.data.back(), lw, lh, next);
        lw = std::max(lw / 2, 1u);
        lh = std::max(lh / 2, 1u);
        out.data.push_back(std::move(next));
    }
    out.levels = uint32_t(out.data.size());
    return true;
}
#else
bool LoadPng(const std::filesystem::path&, Loaded&) { return false; }   // WIC is a Windows component
#endif

// ---- the pack index ----------------------------------------------------------------------------

namespace {
// <16 hex>.dds or <16 hex>.png, case-insensitive
bool PackFile(const std::filesystem::path& p, uint64_t& name)
{
    std::string s = p.filename().string();
    if (s.size() != 20)
        return false;
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        int d = hexval(s[i]);
        if (d < 0)
            return false;
        v = v << 4 | uint64_t(d);
    }
    std::string ext = s.substr(17);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    if (ext != "dds" && ext != "png")
        return false;
    name = v;
    return true;
}

bool IsDds(const std::filesystem::path& p)
{
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e == ".dds";
}
}   // namespace

void Index::Scan(const std::filesystem::path& mods_dir)
{
    packs = 0;
    files.clear();
    std::error_code ec;
    if (!std::filesystem::is_directory(mods_dir, ec))
        return;
    std::vector<std::filesystem::path> pack_dirs;
    for (const auto& e : std::filesystem::directory_iterator(mods_dir, ec))
        if (e.is_directory(ec))
            pack_dirs.push_back(e.path());
    std::sort(pack_dirs.begin(), pack_dirs.end());   // name order: a later pack wins a clash
    for (const auto& pack : pack_dirs) {
        std::filesystem::path tex = pack / "textures";
        std::error_code tec;
        if (!std::filesystem::is_directory(tex, tec))
            continue;
        bool any = false;
        for (const auto& e : std::filesystem::directory_iterator(tex, tec)) {
            if (!e.is_regular_file(tec))
                continue;
            uint64_t name;
            if (!PackFile(e.path(), name))
                continue;
            any = true;
            auto it = files.find(name);
            if (it != files.end())   // a later pack wins; the clash is logged once, at the first clash
            {
                std::string msg = pack.filename().string() + " overrides "
                                  + std::filesystem::path(it->second).parent_path().filename().string();
                char line[128];
                std::snprintf(line, sizeof line, "clash %s: %s", NameHexOf(name), msg.c_str());
                std::fprintf(stderr, "[FCI] texmods: %s\n", line);
                std::fflush(stderr);
            }
            files[name] = e.path();
        }
        if (any)
            packs++;
    }
    char line[192];
    std::snprintf(line, sizeof line, "texmods: %zu textures in %d packs (%s)", files.size(), packs,
                  mods_dir.string().c_str());
    std::fprintf(stderr, "[FCI] %s\n", line);
    std::fflush(stderr);
}

const std::filesystem::path* Index::Find(uint64_t name) const
{
    auto it = files.find(name);
    return it == files.end() ? nullptr : &it->second;
}

// ---- the dump -----------------------------------------------------------------------------------

namespace {
// the guest bytes a dump needs: DXT the whole chain as the guest holds it, the rest the decoded
// level 0 (the PNG carries no mips)
struct DumpData {
    std::vector<uint8_t> dxt;    // the guest's levels, back to back
    std::vector<uint8_t> bgra;   // the decoded level 0
};

void Collect(const gpu::TextureDesc& d, const uint32_t* palette, DumpData& dd, bool dxt)
{
    if (dxt) {
        uint32_t total = gpu::TotalSize(d);
        dd.dxt.resize(total);
        std::memcpy(dd.dxt.data(), kernel::HostPtr(d.data), total);
    } else {
        std::vector<uint8_t> px;
        uint32_t pitch;
        gpu::DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), palette, px, pitch);
        dd.bgra = std::move(px);
    }
}

// the DDS the DXT dump is: the guest's blocks, all mips, in the guest's order
std::vector<uint8_t> DxtDds(const DumpData& dd, uint32_t w, uint32_t h, uint32_t mips, uint32_t fmt)
{
    bool dxt1 = fmt == 0x0C;
    std::vector<uint8_t> f(128);
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(&f[off], &v, 4); };
    put32(0, kDdsMagic);
    put32(4, kDdsSize);
    put32(8, kDdsCaps | kDdsHeight | kDdsWidth | kDdsPitch | kDdsPf | (mips > 1 ? kDdsMips : 0));
    put32(12, h);
    put32(16, w);
    put32(20, LevelBytes(w, h, 0, true, fmt == 0x0C ? 8 : 16));   // pitchOrLinearSize
    put32(28, mips);                                              // the total level count
    put32(76, 32);                                                // ddspf.dwSize
    put32(80, kPfFourcc);
    put32(84, dxt1 ? kFourccDxt1 : (fmt == 0x0E ? kFourccDxt3 : kFourccDxt5));
    // the masks are zero for a fourcc format; the rest of the 128-byte header is zero
    put32(108, kCapsTexture | (mips > 1 ? kCapsComplex | kCapsMip : 0));
    put32(112, 0);   // caps2
    f.insert(f.end(), dd.dxt.begin(), dd.dxt.end());
    return f;
}

#if defined(_WIN32)
bool WritePngBgra(const std::filesystem::path& file, const std::vector<uint8_t>& px, uint32_t w, uint32_t h)
{
    // the dump's worker thread is new: COM must be joined there (S_FALSE when it already was)
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* factory = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory)))) {
        IWICBitmap* bmp = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapEncoder* encoder = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        if (SUCCEEDED(factory->CreateBitmapFromMemory(w, h, kWicBgra32, w * 4, UINT(px.size()),
                                                      const_cast<BYTE*>(px.data()), &bmp))
            && SUCCEEDED(factory->CreateStream(&stream))
            && SUCCEEDED(stream->InitializeFromFilename(file.wstring().c_str(), GENERIC_WRITE))
            && SUCCEEDED(factory->CreateEncoder(kWicContainerPng, nullptr, &encoder))
            && SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache))
            && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))
            && SUCCEEDED(frame->WriteSource(bmp, nullptr)) && SUCCEEDED(frame->Commit()))
            ok = SUCCEEDED(encoder->Commit());
        if (frame)
            frame->Release();
        if (encoder)
            encoder->Release();
        if (stream)
            stream->Release();
        if (bmp)
            bmp->Release();
        factory->Release();
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}
#else
bool WritePngBgra(const std::filesystem::path&, const std::vector<uint8_t>&, uint32_t, uint32_t)
{ return false; }
#endif
}   // namespace

Dumper::Dumper(std::filesystem::path dir, std::chrono::steady_clock::duration due)
    : dir_(std::move(dir)), due_(due), worker_([this] {
          std::unique_lock lock(mu_);
          for (;;) {
              cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
              if (stop_ && queue_.empty())
                  break;   // both read with the lock held
              auto q = std::move(queue_);
              queue_.clear();
              lock.unlock();
              for (auto& job : q) {
                  if (job()) {
                      std::lock_guard wlock(mu_);   // the count, with the lock
                      written_++;
                  }
              }
              lock.lock();   // the wait and the stop check need it held again
          }
      })
{
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);   // the dump folder, made once
}

Dumper::~Dumper()
{
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    worker_.join();
}

void Dumper::Tick() { CheckDue(); }

size_t Dumper::tracked() const
{
    std::lock_guard lock(mu_);
    return entries_.size();
}

void Dumper::Note(const Upload& up)
{
    // the exclusions: depth formats, font pages, 1x1, cubes and volumes (v1)
    const gpu::FormatInfo& fi = gpu::Format(up.format);
    uint64_t name = up.name ? up.name : fci_tex::Texname(up.top, up.top_size, up.palette);
    char buf[80];
    auto skip = [&](const char* why) {
        std::snprintf(buf, sizeof buf, "%s (%s)", NameHexOf(name), why);
        if (std::find(skipped_.begin(), skipped_.end(), buf) == skipped_.end())
            skipped_.push_back(buf);
    };
    if (fi.depth) {
        skip("depth");
        return;
    }
    if (g_font_check && g_font_check(up)) {
        skip("font page");
        return;
    }
    if (up.width == 1 && up.height == 1) {
        skip("1x1");
        return;
    }
    if (up.cube || up.depth > 1) {
        skip("cube or volume");
        return;
    }
    // keyed by the guest address: a content change (a new name) resets the clock, it does not add an entry
    Entry& e = entries_[up.data];
    if (e.name != name) {
        e.name = name;
        e.since = std::chrono::steady_clock::now();
        e.w = up.width;
        e.h = up.height;
        e.depth = up.depth;
        e.levels = up.levels;
        e.format = up.format;
        e.linear = up.linear;
        e.pitch = up.pitch;
        e.palette.assign(up.palette ? up.palette : nullptr, up.palette ? up.palette + 256 : nullptr);
        return;   // a new name at the address: the clock starts, nothing is due yet
    }
    CheckDue();
}

void Dumper::CheckDue()
{
    auto now = std::chrono::steady_clock::now();
    for (auto it = entries_.begin(); it != entries_.end();) {
        const uint32_t addr = it->first;
        Entry& e = it->second;
        if (written_names_.count(e.name) || now - e.since < due_) {
            ++it;
            continue;
        }
        gpu::TextureDesc d;
        d.data = addr;
        d.format = e.format;
        d.width = e.w;
        d.height = e.h;
        d.depth = e.depth;
        d.levels = e.levels;
        d.linear = e.linear;
        d.pitch = e.pitch;
        // a freed texture's memory can be reused without a new upload: dump only what is still the named texture
        const uint32_t* pal = e.palette.empty() ? nullptr : e.palette.data();
        if (fci_tex::Texname(kernel::HostPtr(addr), gpu::LevelSize(d, 0), pal) != e.name) {
            it = entries_.erase(it);
            continue;
        }
        ++it;
        written_names_.insert(e.name);   // the name is written once, at any address
        uint64_t name = e.name;
        DumpData dd;
        Collect(d, e.palette.empty() ? nullptr : e.palette.data(), dd, IsDumpDxt(e.format));
        bool dxt = IsDumpDxt(e.format);
        uint32_t w = e.w, h = e.h, mips = e.levels, fmt = e.format;
        std::string file = (dir_ / (std::string(NameHexOf(name)) + (dxt ? ".dds" : ".png"))).string();
        char line[160];
        std::snprintf(line, sizeof line, "dump %s%s %s %ux%ux%u %uKB", NameHexOf(name), dxt ? ".dds" : ".png",
                      FmtName(fmt), w, h, mips, uint32_t((dxt ? dd.dxt.size() : dd.bgra.size()) / 1024));
        std::fprintf(stderr, "[FCI] texmods: %s\n", line);
        std::fflush(stderr);
        std::lock_guard lock(mu_);
        queue_.push_back([file, dd = std::move(dd), w, h, mips, fmt, dxt] {
            bool ok;
            if (dxt) {
                std::ofstream out(file, std::ios::binary);
                std::vector<uint8_t> f = DxtDds(dd, w, h, mips, fmt);
                out.write(reinterpret_cast<const char*>(f.data()), f.size());
                ok = out.good();
            } else {
                ok = WritePngBgra(file, dd.bgra, w, h);
            }
            if (!ok)
                std::fprintf(stderr, "[FCI] texmods: dump write failed: %s\n", file.c_str());
            return ok;
        });
        cv_.notify_one();   // the worker joins at exit, so the files are flushed before the log
    }
}

uint32_t Dumper::written() const
{
    std::lock_guard lock(mu_);
    return written_;
}

void Init(const std::filesystem::path& mods_dir, bool dump, bool packs,
          std::chrono::steady_clock::duration due)
{
    g_mods_dir = mods_dir;
    g_packs_on = packs;
    if (packs)
        g_index.Scan(mods_dir);
    if (dump)
        g_dumper = new Dumper(mods_dir / "dump", due);
}

Index& Packs() { return g_index; }
bool PacksOn() { return g_packs_on; }

void SetFontCheck(std::function<bool(const Upload&)> fn) { g_font_check = std::move(fn); }

const Loaded* Replace(const Upload& up, uint64_t& out_name)
{
    out_name = 0;
    if (!g_packs_on || g_index.files.empty())
        return nullptr;
    uint64_t name = fci_tex::Texname(up.top, up.top_size, up.palette);
    out_name = name;
    const std::filesystem::path* file = g_index.Find(name);
    if (!file)
        return nullptr;
    auto it = g_cache.find(name);
    if (it != g_cache.end())
        return &it->second;   // a texture rebound is not reloaded
    std::vector<uint8_t> bytes = ReadAll(*file);
    Loaded loaded;
    bool ok = !bytes.empty() && (IsDds(*file) ? ParseDds(bytes, loaded) : LoadPng(*file, loaded));
    if (!ok) {
        if (g_logged.insert(name).second) {
            char line[256];
            std::snprintf(line, sizeof line, "no %s (the file will not load), using the guest texture",
                          file->string().c_str());
            std::fprintf(stderr, "[FCI] texmods: %s\n", line);
            std::fflush(stderr);
        }
        return nullptr;
    }
    if (g_cache_order.size() >= size_t(kCacheMax)) {   // the oldest gives way
        g_cache.erase(g_cache_order.front());
        g_cache_order.erase(g_cache_order.begin());
    }
    g_cache_order.push_back(name);
    auto [sit, _] = g_cache.emplace(name, std::move(loaded));
    if (g_logged.insert(name).second) {
        const Loaded& l = sit->second;
        char a[128], b[80];
        std::snprintf(a, sizeof a, "replace %s %s %ux%u %s %uKB", NameHexOf(name),
                      file->parent_path().filename().string().c_str(), l.width, l.height,
                      FmtNameLoaded(l.format), uint32_t(l.data[0].size() / 1024));
        std::snprintf(b, sizeof b, "(guest %ux%u %s)", up.width, up.height, FmtName(up.format));
        std::fprintf(stderr, "[FCI] texmods: %s %s\n", a, b);
        std::fflush(stderr);
    }
    return &sit->second;
}

void Uploaded(const Upload& up)
{
    if (g_dumper)
        g_dumper->Note(up);
}

void Tick()
{
    if (g_dumper)
        g_dumper->Tick();
}

Dumper* Dump() { return g_dumper; }

void Shutdown()
{
    if (g_dumper) {
        char line[96];
        std::snprintf(line, sizeof line, "texdump: %u written", g_dumper->written());
        std::fprintf(stderr, "[FCI] texmods: %s\n", line);
        std::fflush(stderr);
        delete g_dumper;
        g_dumper = nullptr;
    }
}

}   // namespace fci_texmods
