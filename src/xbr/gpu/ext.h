#pragma once
// A game's additions to the D3D12 renderer: hooks at fixed points of the console path, none of which run without one
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "gpu/shaders.h"
#include "gpu/state.h"
#include "gpu/texture.h"

namespace fci_texmods {
struct Loaded;  // a pack file's levels, decoded (src/xbr/fci_texmods.h)
}

namespace gpu {

// a console surface the renderer draws into
struct Target {
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    bool depth = false;
    uint32_t gw = 0, gh = 0, w = 0, h = 0;
    uint32_t view = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;  // last lock seen, guest memory as last matched
    bool drawn = false;           // the GPU wrote it since the last readback
    uint64_t depth_revision = 0;  // changes whenever a depth write is recorded
    std::vector<uint8_t> read;    // what Sync left in guest memory
    Microsoft::WRL::ComPtr<ID3D12Resource> fb;  // copy read by draws that sample the target they render to
    D3D12_RESOURCE_STATES fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    float range = 1;         // colour held divided by it until the extension resolves the target
    uint64_t tag = ~0ull;    // the extension's
};

// what the renderer lends an extension, on the render thread
class Context {
public:
    virtual ID3D12Device* Device() = 0;
    virtual ID3D12GraphicsCommandList* List() = 0;
    virtual void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) = 0;
    virtual void Release(Microsoft::WRL::ComPtr<ID3D12Resource> r) = 0;  // once the GPU is past this frame
    virtual D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) = 0;       // a colour target's RTV
    virtual void Unbind() = 0;                                           // the next draw binds its targets again
    virtual Target* FindDepthTexture(const TextureDesc& d, int stage) = 0;
    virtual ID3D12Resource* Feedback(Target& t) = 0;                     // a copy of t to read while drawing to it
    // src over the bound viewport; taps per axis, colour times mul
    virtual void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps, float mul,
                      DXGI_FORMAT rtv) = 0;
    // a full screen pass: hlsl holds vs and entry, src is t0 to t3, p (n floats, at most 128) is b1, blend >= 0 blends by that factor
    virtual bool Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w, uint32_t h,
                      ID3D12Resource* const src[4], const DXGI_FORMAT fmt[4], const float* p, size_t n, float blend) = 0;
    virtual void Capture(Target& t, const char* tag, float mul, bool host_size = false) = 0;
    virtual bool Capturing() const = 0;
    virtual void CaptureRgba16f(ID3D12Resource& res, D3D12_RESOURCE_STATES& state, const char* tag) = 0;
    virtual float Scale() const = 0;                                  // render scale
    virtual void GuestSize(uint32_t& w, uint32_t& h) const = 0;       // the title's back buffer
    virtual bool DispatchVolume(const char* hlsl, const char* entry, ID3D12Resource& input,
                                ID3D12Resource& output, const float constants[4]) = 0;
    virtual bool DispatchFogShadow(const char* hlsl, ID3D12Resource& scene_depth, DXGI_FORMAT depth_format,
                                   ID3D12Resource& shadow, const float* params, size_t count) = 0;
    virtual uint64_t Presents() const = 0;
};

class Extension {
public:
    virtual ~Extension() = default;
    virtual const ShaderHooks* Shaders() const { return nullptr; }
    // settings at init and each present; true remakes every target
    virtual bool Settings() { return false; }
    // after Init, and after the targets were dropped for a remake
    virtual void Reset(Context&) {}
    virtual void TargetReleased(const Target&) {}
    // a surface looked up as a target: false leaves it unbound, key picks another copy of it
    virtual bool TargetKey(const Surface&, bool /*depth*/, uint64_t& /*key*/) { return true; }
    // a new target: scale per axis from the render scale (FCI: two, for widescreen), fmt of a colour target
    virtual void MakeTarget(const Surface&, bool /*depth*/, uint32_t /*gw*/, uint32_t /*gh*/, float& /*sx*/, float& /*sy*/,
                            DXGI_FORMAT& /*fmt*/) {}
    virtual void BeginDraw(const State&) {}
    // frame replay: false keeps a draw to these targets as the game drew it (a pass sampled through a transform
    // the in-between frames do not blend)
    virtual bool Interpolated(const Target* /*rt*/, const Target* /*ds*/) { return true; }
    virtual void EndDraw() {}
    // targets bound for a draw; true binds them again
    virtual bool Bound(Context&, const State&, Target* /*rt*/, Target* /*ds*/, bool /*pretransformed*/) { return false; }
    // stage samples surface data: key picks the copy, k its texels per render scale texel, box allows the spread taps
    virtual void Sample(uint32_t /*data*/, bool /*depth*/, int /*stage*/, uint64_t& /*key*/, float& /*k*/, bool& /*box*/) {}
    // bound: the target, or a texture with the flags Decoded gave it
    virtual void Sampled(const TextureDesc&, const Target*, uint8_t /*flags*/, TexInfo&) {}
    // a texture level decoded for upload; px may be changed, guest memory keeps the original
    virtual void Decoded(const TextureDesc&, const FormatInfo&, uint32_t /*face*/, uint32_t /*level*/, std::vector<uint8_t>& /*px*/,
                         uint32_t /*pitch*/, uint8_t& /*flags*/) {}
    // a texture's upload, on the render thread, before its levels are decoded: the description d, the
    // guest's top level in top (top_size bytes) and its P8 palette (nullptr without one). name comes
    // back the fci_texname of that top level (0 with no file), a pack file named for it (re/notes/
    // TEXTURES.md) in the return, its levels in the guest's layout; the pointer is valid for the call
    // only. No pack: nullptr, the guest's texture uploads as usual.
    virtual const fci_texmods::Loaded* Replaced(const TextureDesc& /*d*/, const uint8_t* /*top*/,
                                                uint32_t /*top_size*/, const uint32_t* /*palette*/, uint64_t& /*name*/) {
        return nullptr;
    }
    // a draw's constants: the vertex registers as uploaded, DrawConstants::ext (16 floats), vol, volsize; src 1 and dst 0 without blending
    virtual void Constants(float (*/*vsc*/)[4], float* /*ext*/, float* /*vol*/, float* /*volsize*/, const Target* /*rt*/, uint32_t /*src_blend*/, uint32_t /*dst_blend*/) {}
    // the ext slot that holds seconds (a clock); frame replay moves it on between frames as it does positions
    virtual int ClockSlot() const { return -1; }
    // FCI: the volume fog's integrated volume, while it was built this frame and is in PIXEL_SHADER_RESOURCE
    virtual ID3D12Resource* Volume() { return nullptr; }
    // the scene behind this draw, read at t5 (colour, cfmt) and t6 (depth); false binds empty views
    virtual bool Behind(ID3D12Resource*& /*colour*/, DXGI_FORMAT& /*cfmt*/, ID3D12Resource*& /*depth*/) { return false; }
    // FCI: the extension's own textures for this draw, read at t7, t8 and t9 (all mips, wrapping sampler s5); null
    // binds empty views (t9 is a Texture2DArray)
    virtual void Extra(ID3D12Resource*& /*t7*/, ID3D12Resource*& /*t8*/, ID3D12Resource*& /*t9*/) {}
    // a target with range other than 1 is read, copied or presented
    virtual void Resolve(Context&, Target&) {}
    // FCI: the picture about to be presented, resolved; a resource returned (t's size, format fmt, left in the
    // pixel shader resource state) is shown in its place, the target itself stays as the title drew it
    virtual ID3D12Resource* Present(Context&, Target&, DXGI_FORMAT& /*fmt*/) { return nullptr; }
};

inline std::unique_ptr<Extension> g_extension;

// before the backend is made
inline void SetExtension(std::unique_ptr<Extension> e) {
    g_extension = std::move(e);
    g_shader_hooks = g_extension ? g_extension->Shaders() : nullptr;
}

}  // namespace gpu
