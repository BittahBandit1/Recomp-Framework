// Direct3D 9 on Metal: a host implementation of the standard d3d9.h interfaces on mtl_render.m + sm3msl, used by the
// d3d9 bridge in place of DXVK when built with D3D9_BACKEND=metal (one translation step instead of DXVK -> Vulkan ->
// KosmicKrisp -> Metal). The bridge keeps doing the 32-bit COM plumbing, guest staging for locks and the D3DX helpers.
//
// Every interface method exists (d3d9_mtl_stubs.h, generated); the ones a game uses are implemented here. Memory that
// the GPU reads by address (vertex/index buffers, *UP draw data) lives in the guest window, which mtl_render maps as
// one MTLBuffer; textures are MTLTextures with host staging for locks.
#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <unistd.h>
extern "C" {
#include "rt32.h"
#include "mtl_render.h"
}
#include "d3d9_mtl_stubs.h"

extern "C" void rt_window_size(uint32_t hwnd, int *w, int *h);
extern "C" float rt_render_scale(void);   // display.cfg / RT_RENDER_SCALE
extern "C" void rt_cocoa_screen_size(int *w, int *h);

void d3d9mtl_unimplemented(const char *iface, const char *method) {
    static std::mutex mu; static std::vector<std::string> seen;
    std::lock_guard<std::mutex> lk(mu);
    std::string k = std::string(iface) + "::" + method;
    for (auto &s : seen) if (s == k) return;
    seen.push_back(k);
    rt_log("[d3d9-mtl] unimplemented %s", k.c_str());
}

namespace {
static int trace_frame;      // frame-structure trace armed (see trace_draw)
static int trace_stage;
static void trace_flush();
static void mfx_end_frame();
struct MfxFrame {
    uint32_t frame = 0;
    float jx = 0, jy = 0;                  // this frame's jitter, Metal pixels (y down)
    MtlTex depth = 0;                       // the scene's depth (Metal texture)
    float vp[4][16]; int vpn[4] = {}; int nvp = 0;   // distinct view-projections of the scene draws, with counts
    float prev[16]; bool have_prev = false, reset = true, done = false;
    MtlTex sub_in = 0, sub_out = 0;         // sampled-texture substitution after the upscale
    MtlTex final_tex = 0;                   // the game's final image (copied to the backbuffer by StretchRect)
    bool ran = true;                        // the last upscale ran (else no jitter: it would only shimmer)
    bool scene_draw = false;                // the draw being prepared is a scene draw (mfx_object)
    // object motion: per draw (keyed by its mesh and its order), the vertex constants that place it -- the bone
    // palette c28..c102, the camera c224..c231 and the world matrix c232..c235 -- this frame and last
    struct Snap { float c[87][4]; };
    std::unordered_map<uint64_t, Snap> snaps[2]; int cur = 0;
    std::unordered_map<uint64_t, int> seen;
};
static MfxFrame mfx;

// ---------------- formats ----------------
struct Fmt { D3DFORMAT d3d; uint32_t mtl; uint8_t swizzle, bytes, block, depth, rt; };   // bytes per texel / block
const Fmt FORMATS[] = {
    {D3DFMT_A8R8G8B8, MTLR_PF_BGRA8, MTLR_SWZ_RGBA, 4, 1, 0, 1}, {D3DFMT_X8R8G8B8, MTLR_PF_BGRA8, MTLR_SWZ_RGB1, 4, 1, 0, 1},
    {D3DFMT_A8B8G8R8, MTLR_PF_RGBA8, MTLR_SWZ_RGBA, 4, 1, 0, 1}, {D3DFMT_X8B8G8R8, MTLR_PF_RGBA8, MTLR_SWZ_RGB1, 4, 1, 0, 1},
    {D3DFMT_R5G6B5, MTLR_PF_B5G6R5, MTLR_SWZ_RGBA, 2, 1, 0, 0}, {D3DFMT_A1R5G5B5, MTLR_PF_BGR5A1, MTLR_SWZ_RGBA, 2, 1, 0, 0},
    {D3DFMT_L8, MTLR_PF_R8, MTLR_SWZ_RRR1, 1, 1, 0, 0}, {D3DFMT_A8L8, MTLR_PF_RG8, MTLR_SWZ_RRRG, 2, 1, 0, 0},
    {D3DFMT_A8, MTLR_PF_R8, MTLR_SWZ_000R, 1, 1, 0, 0},
    {D3DFMT_DXT1, MTLR_PF_BC1, MTLR_SWZ_RGBA, 8, 4, 0, 0}, {D3DFMT_DXT2, MTLR_PF_BC2, MTLR_SWZ_RGBA, 16, 4, 0, 0},
    {D3DFMT_DXT3, MTLR_PF_BC2, MTLR_SWZ_RGBA, 16, 4, 0, 0}, {D3DFMT_DXT4, MTLR_PF_BC3, MTLR_SWZ_RGBA, 16, 4, 0, 0},
    {D3DFMT_DXT5, MTLR_PF_BC3, MTLR_SWZ_RGBA, 16, 4, 0, 0},
    {(D3DFORMAT)MAKEFOURCC('A', 'T', 'I', '1'), MTLR_PF_BC4, MTLR_SWZ_RRR1, 8, 4, 0, 0},
    {(D3DFORMAT)MAKEFOURCC('A', 'T', 'I', '2'), MTLR_PF_BC5, MTLR_SWZ_RGBA, 16, 4, 0, 0},
    {D3DFMT_R16F, MTLR_PF_R16F, MTLR_SWZ_RGBA, 2, 1, 0, 1}, {D3DFMT_G16R16F, MTLR_PF_RG16F, MTLR_SWZ_RGBA, 4, 1, 0, 1},
    {D3DFMT_A16B16G16R16F, MTLR_PF_RGBA16F, MTLR_SWZ_RGBA, 8, 1, 0, 1}, {D3DFMT_R32F, MTLR_PF_R32F, MTLR_SWZ_RGBA, 4, 1, 0, 1},
    {D3DFMT_G32R32F, MTLR_PF_RG32F, MTLR_SWZ_RGBA, 8, 1, 0, 1}, {D3DFMT_A32B32G32R32F, MTLR_PF_RGBA32F, MTLR_SWZ_RGBA, 16, 1, 0, 1},
    {D3DFMT_A16B16G16R16, MTLR_PF_RGBA16, MTLR_SWZ_RGBA, 8, 1, 0, 1}, {D3DFMT_G16R16, MTLR_PF_RG16, MTLR_SWZ_RGBA, 4, 1, 0, 1},
    {D3DFMT_A2B10G10R10, MTLR_PF_RGB10A2, MTLR_SWZ_RGBA, 4, 1, 0, 1},
    // depth: Apple GPUs have no 24-bit depth; D24 formats become D32F(+S8). INTZ is sampled as raw depth.
    {D3DFMT_D24S8, MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 4, 1, 1, 1}, {D3DFMT_D24X8, MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 4, 1, 1, 1},
    {D3DFMT_D24FS8, MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 4, 1, 1, 1}, {D3DFMT_D16, MTLR_PF_D32F, MTLR_SWZ_RGBA, 2, 1, 1, 1},
    {D3DFMT_D32F_LOCKABLE, MTLR_PF_D32F, MTLR_SWZ_RGBA, 4, 1, 1, 1},
    {(D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'), MTLR_PF_D32F_S8, MTLR_SWZ_RGBA, 4, 1, 2, 1},
};
const Fmt *fmt_of(D3DFORMAT f) { for (auto &x : FORMATS) if (x.d3d == f) return &x; return nullptr; }

// ---------------- COM base ----------------
template <class Base> struct Unk : Base {
    std::atomic<ULONG> ref{1};
    virtual ~Unk() {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **out) override { if (!out) return E_POINTER; *out = this; this->AddRef(); return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref; if (!r) delete this; return r; }
};

struct MDevice;
IDirect3DDevice9 *dev_iface(MDevice *d);

// ---------------- guest memory: buffers and the per-frame ring ----------------
// Storage the GPU still reads is freed once that command buffer completed.
std::mutex g_free_mu; std::vector<std::pair<uint32_t, uint64_t>> g_free_later;
void free_after_gpu(uint32_t addr, uint64_t seq) { std::lock_guard<std::mutex> lk(g_free_mu); g_free_later.push_back({addr, seq}); }
void reap_frees() {
    std::lock_guard<std::mutex> lk(g_free_mu);
    for (size_t i = 0; i < g_free_later.size();) {
        if (mtlr_fence_done(g_free_later[i].second)) { gfree(g_free_later[i].first); g_free_later[i] = g_free_later.back(); g_free_later.pop_back(); }
        else i++;
    }
}
// ring for *UP draws: 4 chunks; a chunk is reused once the GPU finished the command buffer that last used it
struct Ring {
    static const uint32_t CHUNK = 4u << 20, N = 4;
    uint32_t base = 0, chunk = 0, pos = 0; uint64_t seq[N] = {};
    uint32_t put(const void *p, uint32_t n) {
        if (!base) { base = gmalloc(CHUNK * N); seq[0] = mtlr_seq_now(); }
        n = (n + 15) & ~15u;
        if (n > CHUNK) { rt_log("[d3d9-mtl] UP draw of %u bytes is too big", n); return 0; }
        if (pos + n > CHUNK) {
            chunk = (chunk + 1) % N; pos = 0;
            mtlr_wait_seq(seq[chunk]);
        }
        seq[chunk] = mtlr_seq_now();
        uint32_t a = base + chunk * CHUNK + pos; pos += n;
        memcpy(G2H(a), p, n);
        mtlr_guest_written(a, n);
        return a;
    }
} g_ring;

// ---------------- surfaces ----------------
struct MSurface : Unk<Stub_IDirect3DSurface9> {
    MDevice *dev; IUnknown *container = nullptr;   // a texture (not referenced: it owns us) or nullptr
    MtlTex tex = 0; bool owns = false; int face = 0, level = 0;
    D3DSURFACE_DESC desc = {};     // the size the game sees (render scale: the Metal texture may be smaller)
    float sx = 1, sy = 1;          // Metal texture size / desc size (render scale)
    MtlTex alt = 0; bool on_alt = false;   // depth: a render-scaled twin, used while bound with a scaled color target
    std::vector<uint8_t> sys;      // D3DPOOL_SYSTEMMEM surfaces (GetRenderTargetData targets) and lock staging
    void *readback = nullptr;      // GetRenderTargetData copy still in flight: collected at the next lock
    RECT lock_rect = {}; bool locked = false, lock_ro = false, lock_rect_set = false;
    ~MSurface() { if (readback) mtlr_tex_readback_free(readback); if (owns && tex) mtlr_tex_destroy(tex); if (alt) mtlr_tex_destroy(alt); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override;
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *d) override { if (!d) return D3DERR_INVALIDCALL; *d = desc; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID, void **out) override {
        if (!out) return D3DERR_INVALIDCALL;
        if (!container) { *out = nullptr; return E_NOINTERFACE; }
        container->AddRef(); *out = container; return S_OK;
    }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect() override;
    HRESULT STDMETHODCALLTYPE GetDC(HDC *) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override { return D3DERR_INVALIDCALL; }
    uint32_t pitch() const {
        const Fmt *f = fmt_of(desc.Format); if (!f) return desc.Width * 4;
        return ((desc.Width + f->block - 1) / f->block) * f->bytes;
    }
    uint32_t rows() const { const Fmt *f = fmt_of(desc.Format); return f ? (desc.Height + f->block - 1) / f->block : desc.Height; }
    MtlTarget target(bool srgb) const { MtlTarget t = {tex, (uint8_t)face, (uint8_t)level, (uint8_t)srgb}; return t; }
};

HRESULT MSurface::LockRect(D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) {
    if (!lr) return D3DERR_INVALIDCALL;
    const Fmt *f = fmt_of(desc.Format);
    uint32_t p = pitch(), n = p * rows();
    if (sys.size() < n) sys.resize(n);
    if (readback) { mtlr_tex_readback_finish(readback, sys.data()); readback = nullptr; }   // GetRenderTargetData result
    // the current contents: render targets and textures the game may read back
    if (tex && !(flags & D3DLOCK_DISCARD) && desc.Pool != D3DPOOL_SYSTEMMEM && (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)))
        mtlr_tex_download(tex, face, level, sys.data(), p);
    lock_rect_set = r != nullptr; if (r) lock_rect = *r;
    lock_ro = (flags & D3DLOCK_READONLY) != 0; locked = true;
    uint32_t off = 0;
    if (r) { uint32_t b = f ? f->block : 1, bp = f ? f->bytes : 4; off = (uint32_t)(r->top / b) * p + (uint32_t)(r->left / b) * bp; }
    lr->Pitch = (INT)p; lr->pBits = sys.data() + off;
    return S_OK;
}
HRESULT MSurface::UnlockRect() {
    if (!locked) return D3DERR_INVALIDCALL;
    locked = false;
    if (lock_ro || !tex || desc.Pool == D3DPOOL_SYSTEMMEM) return S_OK;
    if (desc.Usage & D3DUSAGE_DEPTHSTENCIL) return S_OK;   // depth uploads are not supported
    uint32_t p = pitch();
    if (lock_rect_set) {
        const Fmt *f = fmt_of(desc.Format); uint32_t b = f ? f->block : 1, bp = f ? f->bytes : 4;
        int x = lock_rect.left & ~(int)(b - 1), y = lock_rect.top & ~(int)(b - 1);
        int w = lock_rect.right - x, h = lock_rect.bottom - y;
        mtlr_tex_upload_rect(tex, face, level, x, y, w, h, sys.data() + (uint32_t)(y / b) * p + (uint32_t)(x / b) * bp, p);
    } else mtlr_tex_upload(tex, face, level, sys.data(), p, 0);
    return S_OK;
}

MtlTex make_tex(int type, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt) {
    const Fmt *f = fmt_of(fmt);
    if (!f) { rt_log("[d3d9-mtl] texture format %u (0x%x) not supported", fmt, fmt); return 0; }
    if (!levels) { levels = 1; for (UINT m = w > h ? w : h; m > 1; m >>= 1) levels++; }
    MtlTexDesc d = {};
    d.type = (uint8_t)type; d.levels = (uint8_t)levels; d.samples = 1; d.swizzle = f->swizzle; d.format = f->mtl;
    d.usage = MTLR_USE_SAMPLE | ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) || f->depth ? MTLR_USE_TARGET : 0);
    d.width = w; d.height = h; d.depth = 1;
    return mtlr_tex_create(&d);
}
UINT level_count(UINT w, UINT h, UINT levels) { if (levels) return levels; UINT n = 1; for (UINT m = w > h ? w : h; m > 1; m >>= 1) n++; return n; }

// ---------------- textures ----------------
template <class Iface> struct MTexBase : Unk<Iface> {
    MDevice *dev; MtlTex tex = 0; D3DFORMAT format; DWORD usage; D3DPOOL pool; UINT width, height, levels;
    float sx = 1, sy = 1;            // render scale: Metal texture size / width, height (the size the game sees)
    std::vector<MSurface *> surfs;   // per face * levels + level
    ~MTexBase() { for (auto *s : surfs) if (s) { s->tex = 0; s->container = nullptr; s->Release(); } if (tex) mtlr_tex_destroy(tex); }
    MSurface *surf(int face, UINT level) {
        size_t i = (size_t)face * levels + level;
        if (i >= surfs.size()) return nullptr;
        if (!surfs[i]) {
            MSurface *s = new MSurface(); s->dev = dev; s->container = this; s->tex = tex; s->face = face; s->level = (int)level; s->sx = sx; s->sy = sy;
            D3DSURFACE_DESC &d = s->desc; d.Format = format; d.Type = D3DRTYPE_SURFACE; d.Usage = usage; d.Pool = pool;
            d.MultiSampleType = D3DMULTISAMPLE_NONE; d.Width = width >> level ? width >> level : 1; d.Height = height >> level ? height >> level : 1;
            surfs[i] = s;
        }
        return surfs[i];
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    DWORD STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return 0; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return levels; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return S_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
};
struct MTexture : MTexBase<Stub_IDirect3DTexture9> {
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC *d) override { MSurface *s = surf(0, l); if (!s || !d) return D3DERR_INVALIDCALL; *d = s->desc; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT l, IDirect3DSurface9 **out) override {
        MSurface *s = surf(0, l); if (!s || !out) return D3DERR_INVALIDCALL; s->AddRef(); *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(UINT l, D3DLOCKED_RECT *lr, const RECT *r, DWORD f) override { MSurface *s = surf(0, l); return s ? s->LockRect(lr, r, f) : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT l) override { MSurface *s = surf(0, l); return s ? s->UnlockRect() : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT *) override { return S_OK; }
};
struct MCube : MTexBase<Stub_IDirect3DCubeTexture9> {
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_CUBETEXTURE; }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT l, D3DSURFACE_DESC *d) override { MSurface *s = surf(0, l); if (!s || !d) return D3DERR_INVALIDCALL; *d = s->desc; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES f, UINT l, IDirect3DSurface9 **out) override {
        MSurface *s = surf((int)f, l); if (!s || !out) return D3DERR_INVALIDCALL; s->AddRef(); *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES f, UINT l, D3DLOCKED_RECT *lr, const RECT *r, DWORD fl) override { MSurface *s = surf((int)f, l); return s ? s->LockRect(lr, r, fl) : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES f, UINT l) override { MSurface *s = surf((int)f, l); return s ? s->UnlockRect() : D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES, const RECT *) override { return S_OK; }
};
// the texture handle and format of any texture interface we created
MtlTex tex_of(IDirect3DBaseTexture9 *t, D3DFORMAT *fmt = nullptr) {
    if (!t) return 0;
    D3DRESOURCETYPE ty = t->GetType();
    if (ty == D3DRTYPE_TEXTURE) {
        auto *x = static_cast<MTexture *>(static_cast<IDirect3DTexture9 *>(t)); if (fmt) *fmt = x->format;
        if (!x->surfs.empty() && x->surfs[0] && x->surfs[0]->on_alt) return x->surfs[0]->alt;   // render-scaled depth twin
        return x->tex;
    }
    if (ty == D3DRTYPE_CUBETEXTURE) { auto *x = static_cast<MCube *>(static_cast<IDirect3DCubeTexture9 *>(t)); if (fmt) *fmt = x->format; return x->tex; }
    return 0;
}

extern "C" int rt_game_apply_resolution(void) __attribute__((weak));
extern "C" int rt_d3d9_reset_wanted(void); extern "C" void rt_d3d9_reset_done(void);
extern "C" int rt_game_draw_up(uint32_t vs, uint32_t ps, void *verts, unsigned n, unsigned stride) __attribute__((weak));
extern "C" { void *rt_draw_tex0; unsigned rt_draw_tex0_w, rt_draw_tex0_h; const float *rt_draw_vconst; int rt_draw_vp[4]; }   // texture 0 of the draw rt_game_draw_up sees
// ---------------- vertex / index buffers ----------------
template <class Iface, class Desc> struct MBuffer : Unk<Iface> {
    MDevice *dev; uint32_t addr = 0, size = 0; Desc desc = {}; uint64_t last_use = 0; uint32_t lock_off = 0, lock_n = 0;
    ~MBuffer() { if (addr) free_after_gpu(addr, last_use); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    HRESULT STDMETHODCALLTYPE Lock(UINT off, UINT n, void **out, DWORD flags) override {
        if (!out) return D3DERR_INVALIDCALL;
        uint32_t prev_addr = addr;
        if (off > size) off = size;
        if (flags & D3DLOCK_DISCARD) {
            if (last_use && !mtlr_fence_done(last_use)) {   // the GPU may still read it: rename
                free_after_gpu(addr, last_use);
                addr = gcalloc(size ? size : 16, 1); last_use = 0;
            }
        } else if (!(flags & (D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY)) && last_use && !mtlr_fence_done(last_use)) {
            // a plain lock of a buffer the GPU may still read (Sonic Lost World refills small vertex buffers this way
            // every frame): drivers rename instead of stalling. A new copy with the same contents is what the game
            // would see after waiting, without the wait (10-30 ms a lock here); big buffers still wait
            if (size && size <= (4u << 20)) {
                uint32_t na = gmalloc(size);
                memcpy(G2H(na), G2H(addr), size);
                free_after_gpu(addr, last_use);
                addr = na; last_use = 0;
            } else mtlr_wait_seq(last_use);
        }
        *out = G2H(addr + off);
        if (addr != prev_addr) mtlr_guest_written(addr, size);   // renamed: all of it is new
        if (!(flags & D3DLOCK_READONLY)) {   // (renderers that copy guest geometry: it changes now, and again at Unlock)
            lock_off = off; lock_n = n && off + n <= size ? n : size - off;
            mtlr_guest_written(addr + lock_off, lock_n);
        } else lock_n = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Unlock() override { if (lock_n) mtlr_guest_written(addr + lock_off, lock_n); lock_n = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDesc(Desc *d) override { if (!d) return D3DERR_INVALIDCALL; *d = desc; return S_OK; }
};
struct MVB : MBuffer<Stub_IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC> { D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VERTEXBUFFER; } };
struct MIB : MBuffer<Stub_IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC> { D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_INDEXBUFFER; } };

// ---------------- declarations, shaders, queries ----------------
uint8_t decl_format(BYTE t) {
    switch (t) {
    case D3DDECLTYPE_FLOAT1: return MTLR_VF_FLOAT; case D3DDECLTYPE_FLOAT2: return MTLR_VF_FLOAT2;
    case D3DDECLTYPE_FLOAT3: return MTLR_VF_FLOAT3; case D3DDECLTYPE_FLOAT4: return MTLR_VF_FLOAT4;
    case D3DDECLTYPE_D3DCOLOR: return MTLR_VF_UCHAR4N_BGRA; case D3DDECLTYPE_UBYTE4: return MTLR_VF_UCHAR4;
    case D3DDECLTYPE_SHORT2: return MTLR_VF_SHORT2; case D3DDECLTYPE_SHORT4: return MTLR_VF_SHORT4;
    case D3DDECLTYPE_UBYTE4N: return MTLR_VF_UCHAR4N; case D3DDECLTYPE_SHORT2N: return MTLR_VF_SHORT2N;
    case D3DDECLTYPE_SHORT4N: return MTLR_VF_SHORT4N; case D3DDECLTYPE_USHORT2N: return MTLR_VF_USHORT2N;
    case D3DDECLTYPE_USHORT4N: return MTLR_VF_USHORT4N; case D3DDECLTYPE_UDEC3: return MTLR_VF_UINT1010102N;
    case D3DDECLTYPE_DEC3N: return MTLR_VF_INT1010102N; case D3DDECLTYPE_FLOAT16_2: return MTLR_VF_HALF2;
    case D3DDECLTYPE_FLOAT16_4: return MTLR_VF_HALF4;
    default: return MTLR_VF_FLOAT4;
    }
}
struct MDecl : Unk<Stub_IDirect3DVertexDeclaration9> {
    MDevice *dev; std::vector<D3DVERTEXELEMENT9> el; uint32_t layout = 0;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9 *e, UINT *n) override {
        if (!n) return D3DERR_INVALIDCALL;
        UINT total = (UINT)el.size() + 1;
        if (e) { memcpy(e, el.data(), el.size() * sizeof *e); D3DVERTEXELEMENT9 end = D3DDECL_END(); e[el.size()] = end; }
        *n = total; return S_OK;
    }
    void build() {
        MtlVertexElement e[32]; int n = 0;
        for (auto &x : el) if (n < 32) e[n++] = MtlVertexElement{(uint8_t)x.Stream, (uint8_t)x.Offset, decl_format(x.Type), x.Usage, x.UsageIndex};
        layout = mtlr_vertex_layout(e, n);
    }
};
// the float constant registers a shader declares in its constant table (CTAB comment block), bit per register
static void ctab_fregs(const uint32_t *t, uint32_t n, uint64_t out[4]) {
    for (uint32_t i = 1; i < n; ) {
        uint32_t op = t[i] & 0xFFFF;
        if (op == 0xFFFF) break;
        if (op == 0xFFFE) {
            uint32_t len = t[i] >> 16;
            if (len >= 8 && t[i + 1] == 0x42415443u) {   // 'CTAB'
                const uint8_t *b = (const uint8_t *)&t[i + 2]; uint32_t bytes = (len - 1) * 4;
                uint32_t nconst = *(const uint32_t *)(b + 12), info = *(const uint32_t *)(b + 16);
                for (uint32_t k = 0; k < nconst && info + 20 * (k + 1) <= bytes; k++) {
                    const uint8_t *c = b + info + 20 * k;
                    uint16_t set = *(const uint16_t *)(c + 4), idx = *(const uint16_t *)(c + 6), cnt = *(const uint16_t *)(c + 8);
                    if (set != 2) continue;   // D3DXRS_FLOAT4
                    for (uint32_t r = idx; r < (uint32_t)idx + cnt && r < 256; r++) out[r >> 6] |= 1ull << (r & 63);
                }
            }
            i += 1 + len; continue;
        }
        i += 1 + ((t[i] >> 24) & 0xF);
    }
}
template <class Iface> struct MShader : Unk<Iface> {
    MDevice *dev; std::vector<uint32_t> tokens; uint32_t hash = 0;
    uint64_t fregs[4] = {};   // float constant registers the shader declares (its CTAB), bit per register
    struct Def { uint32_t reg; float v[4]; };
    std::vector<Def> defs;    // its own float constants (def): D3D9 shows them to the shader in place of the API's,
                              // relative addressing included (c[a0.x + n] into a def'd table)
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFunction(void *data, UINT *n) override {
        if (!n) return D3DERR_INVALIDCALL;
        UINT bytes = (UINT)tokens.size() * 4;
        if (data) { if (*n < bytes) return D3DERR_INVALIDCALL; memcpy(data, tokens.data(), bytes); }
        *n = bytes; return S_OK;
    }
};
typedef MShader<Stub_IDirect3DVertexShader9> MVS;
typedef MShader<Stub_IDirect3DPixelShader9> MPS;
struct MQuery : Unk<Stub_IDirect3DQuery9> {
    MDevice *dev; D3DQUERYTYPE type; uint64_t fence = 0; bool issued = false;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type; }
    DWORD STDMETHODCALLTYPE GetDataSize() override { return type == D3DQUERYTYPE_EVENT ? sizeof(BOOL) : type == D3DQUERYTYPE_OCCLUSION ? sizeof(DWORD) : 0; }
    HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override {
        if (flags & D3DISSUE_END) { fence = mtlr_seq_now(); issued = true; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetData(void *data, DWORD size, DWORD flags) override {
        if (!issued) { if (data && size >= 4) memset(data, 0, size); return S_OK; }
        if (!mtlr_fence_done(fence)) {
            if (flags & D3DGETDATA_FLUSH) mtlr_fence();   // submit so it can complete
            if (!mtlr_fence_done(fence)) return S_FALSE;
        }
        if (data && size >= 4) {
            if (type == D3DQUERYTYPE_EVENT) *(BOOL *)data = TRUE;
            else if (type == D3DQUERYTYPE_OCCLUSION) *(DWORD *)data = 1000;   // TODO: real occlusion counts
            else memset(data, 0, size);
        }
        return S_OK;
    }
};




uint8_t blend_factor(DWORD b) {
    switch (b) {
    case D3DBLEND_ZERO: return 0; case D3DBLEND_ONE: return 1; case D3DBLEND_SRCCOLOR: return 2; case D3DBLEND_INVSRCCOLOR: return 3;
    case D3DBLEND_SRCALPHA: return 4; case D3DBLEND_INVSRCALPHA: return 5; case D3DBLEND_DESTALPHA: return 8; case D3DBLEND_INVDESTALPHA: return 9;
    case D3DBLEND_DESTCOLOR: return 6; case D3DBLEND_INVDESTCOLOR: return 7; case D3DBLEND_SRCALPHASAT: return 10;
    case D3DBLEND_BLENDFACTOR: return 11; case D3DBLEND_INVBLENDFACTOR: return 12;
    default: return 1;
    }
}
uint8_t blend_op(DWORD o) { return o >= 1 && o <= 5 ? (uint8_t)(o - 1) : 0; }
uint8_t cmp(DWORD c) { return c >= 1 && c <= 8 ? (uint8_t)(c - 1) : 7; }
uint8_t stencil_op(DWORD o) { return o >= 1 && o <= 8 ? (uint8_t)(o - 1) : 0; }
uint8_t address(DWORD a) { switch (a) { case D3DTADDRESS_WRAP: return 2; case D3DTADDRESS_MIRROR: return 3; case D3DTADDRESS_CLAMP: return 0;
                                        case D3DTADDRESS_BORDER: return 5; case D3DTADDRESS_MIRRORONCE: return 1; default: return 2; } }
float as_float(DWORD v) { float f; memcpy(&f, &v, 4); return f; }

struct MSwapChain;

struct MDevice : Unk<Stub_IDirect3DDevice9Ex> {
    IDirect3D9Ex *d3d = nullptr;
    D3DPRESENT_PARAMETERS pp = {}; HWND hwnd = nullptr; DWORD behavior = 0;
    bool in_apply = false;
    MSwapChain *swap = nullptr; MSurface *backbuf = nullptr; MSurface *auto_ds = nullptr;
    DWORD rs[256] = {}; DWORD ss[20][14] = {}; DWORD tss[8][33] = {};
    IDirect3DBaseTexture9 *tex[20] = {};
    MVS *vs = nullptr; MPS *ps = nullptr; MDecl *decl = nullptr; DWORD fvf = 0;
    struct Stream { MVB *vb = nullptr; UINT off = 0, stride = 0, freq = 1; } streams[16];
    MIB *ib = nullptr;
    MSurface *rt[4] = {}; MSurface *ds = nullptr;
    D3DVIEWPORT9 vp = {}; RECT scissor = {};
    BOOL bconst[2][16] = {}; int iconst[2][16][4] = {};
    float vconst[256][4] = {};
    float pconst[224][4] = {};   // pixel float constants (the frame trace reads them)
    uint32_t ffp_vs = 0, ffp_ps = 0, ffp_layout = 0;
    int prepare(int prim_d3d, bool *ffp);
    void ffp_end();

    MDevice();
    ~MDevice();
    void init_states();
    void set_window();
    void apply();
    template <class T> static void set_ref(T *&slot, T *v) { if (v) v->AddRef(); if (slot) slot->Release(); slot = v; }
    UINT rt_w() { return rt[0] ? rt[0]->desc.Width : pp.BackBufferWidth; }
    UINT rt_h() { return rt[0] ? rt[0]->desc.Height : pp.BackBufferHeight; }

    // ---- IDirect3DDevice9 ----
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return rt_d3d9_reset_wanted() ? D3DERR_DEVICENOTRESET : S_OK; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override { return 0x7FF00000u; }
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9 **out) override { if (!out) return D3DERR_INVALIDCALL; d3d->AddRef(); *out = d3d; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9 *c) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT, D3DDISPLAYMODE *m) override {
        if (!m) return D3DERR_INVALIDCALL;
        int w, h; rt_cocoa_screen_size(&w, &h); m->Width = (UINT)w; m->Height = (UINT)h; m->RefreshRate = 60; m->Format = D3DFMT_X8R8G8B8; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *p) override {
        if (!p) return D3DERR_INVALIDCALL;
        p->AdapterOrdinal = 0; p->DeviceType = D3DDEVTYPE_HAL; p->hFocusWindow = hwnd; p->BehaviorFlags = behavior; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT, UINT, IDirect3DSurface9 *) override { return S_OK; }
    void STDMETHODCALLTYPE SetCursorPosition(int, int, DWORD) override {}
    BOOL STDMETHODCALLTYPE ShowCursor(BOOL) override { return FALSE; }
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *p, IDirect3DSwapChain9 **out) override;
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT i, IDirect3DSwapChain9 **out) override;
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS *p) override { return ResetEx(p, nullptr); }
    HRESULT STDMETHODCALLTYPE Present(const RECT *, const RECT *, HWND, const RGNDATA *) override { if (rt_d3d9_reset_wanted() && rt_game_apply_resolution && !in_apply) { in_apply = true; rt_game_apply_resolution(); in_apply = false; rt_d3d9_reset_done(); } reap_frees();
        if (trace_frame) { trace_flush(); rt_log("[frame] ---- end"); trace_frame = 0; }
        mfx_end_frame();
        { static const char *cd = getenv("RT_CAPTURE_DIR"); char f[1100], f2[1110];   // testing: "<mfx 0|1> <jitter sign>"
          if (cd) { snprintf(f, sizeof f, "%s/mfxctl", cd); FILE *c = fopen(f, "r");
            if (c) { int on = 1, dbg = 0, fx = -1, ms = -1; float js = 1, mv = 1; if (fscanf(c, "%d %f %f %d %d %d", &on, &js, &mv, &dbg, &fx, &ms) >= 1) { mtlr_set_mfx(on); mtlr_mfx_jsign(js); mtlr_mfx_mvsign(mv); mtlr_mfx_debug(dbg); if (fx >= 0) mtlr_set_fxaa(fx); if (ms >= 0) mtlr_set_msaa(ms); rt_log("[mfx] ctl: on %d jitter sign %g mv sign %g debug %d fxaa %d msaa %d", on, js, mv, dbg, fx, ms); }
                     fclose(c); snprintf(f2, sizeof f2, "%s.done", f); rename(f, f2); } } }
        { static const char *cd = getenv("RT_CAPTURE_DIR"); char f[1100], f2[1110];
          if (cd) { snprintf(f, sizeof f, "%s/trace", cd); if (access(f, F_OK) == 0) { snprintf(f2, sizeof f2, "%s.done", f); rename(f, f2); trace_frame = 1; trace_stage = 0; rt_log("[frame] ---- begin (backbuffer %u, mfx %d)", backbuf ? backbuf->tex : 0, mtlr_mfx_on()); } } }
        mtlr_present(pp.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? 0 : 1); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **out) override {
        if (!out || !backbuf) return D3DERR_INVALIDCALL; backbuf->AddRef(); *out = backbuf; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT, D3DRASTER_STATUS *s) override { if (!s) return D3DERR_INVALIDCALL; s->InVBlank = FALSE; s->ScanLine = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL) override { return S_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP *r) override { if (r) { uint16_t g[768]; memcpy(g, r->red, 512); memcpy(g + 256, r->green, 512); memcpy(g + 512, r->blue, 512); mtlr_set_gamma(g); } }
    void STDMETHODCALLTYPE GetGammaRamp(UINT, D3DGAMMARAMP *r) override { if (r) for (int i = 0; i < 256; i++) r->red[i] = r->green[i] = r->blue[i] = (WORD)(i * 257); }

    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9 **out, HANDLE *) override {
        if (!out || !w || !h) return D3DERR_INVALIDCALL;
        // 3D render scale (see scaled_size): the Metal texture is smaller, the game still sees the full size
        UINT rw = w, rh = h; scaled_size(fmt, usage, &rw, &rh, true);
        MtlTex t = make_tex(MTLR_TEX_2D, rw, rh, rw != w || rh != h ? 1 : levels, usage, fmt);
        if (!t) return D3DERR_INVALIDCALL;
        MTexture *x = new MTexture(); x->dev = this; x->tex = t; x->format = fmt; x->usage = usage; x->pool = pool; x->width = w; x->height = h;
        x->sx = (float)rw / (float)w; x->sy = (float)rh / (float)h;
        // MSAA (mtlr_set_msaa) may draw the 3D scene's targets multisampled: its HDR color targets and the
        // window-size depth textures that go with them (not the 8-bit or UI targets)
        if (((usage & D3DUSAGE_RENDERTARGET) && fmt == D3DFMT_A16B16G16R16F && w > 640 && h > 360) ||
            ((usage & D3DUSAGE_DEPTHSTENCIL) && w == pp.BackBufferWidth && h == pp.BackBufferHeight)) mtlr_tex_msaa_ok(t);
        x->levels = level_count(w, h, levels); x->surfs.resize(x->levels);
        *out = x; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT e, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9 **out, HANDLE *) override {
        if (!out || !e) return D3DERR_INVALIDCALL;
        MtlTex t = make_tex(MTLR_TEX_CUBE, e, e, levels, usage, fmt);
        if (!t) return D3DERR_INVALIDCALL;
        MCube *x = new MCube(); x->dev = this; x->tex = t; x->format = fmt; x->usage = usage; x->pool = pool; x->width = e; x->height = e;
        x->levels = level_count(e, e, levels); x->surfs.resize(6 * (size_t)x->levels);
        *out = x; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9 **out, HANDLE *) override {
        d3d9mtl_unimplemented("IDirect3DDevice9", "CreateVolumeTexture"); if (out) *out = nullptr; return D3DERR_NOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT n, DWORD usage, DWORD fvf_, D3DPOOL pool, IDirect3DVertexBuffer9 **out, HANDLE *) override {
        if (!out || !n) return D3DERR_INVALIDCALL;
        MVB *b = new MVB(); b->dev = this; b->size = n; b->addr = gcalloc(n, 1);
        b->desc.Format = D3DFMT_VERTEXDATA; b->desc.Type = D3DRTYPE_VERTEXBUFFER; b->desc.Usage = usage; b->desc.Pool = pool; b->desc.Size = n; b->desc.FVF = fvf_;
        *out = b; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT n, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9 **out, HANDLE *) override {
        if (!out || !n) return D3DERR_INVALIDCALL;
        MIB *b = new MIB(); b->dev = this; b->size = n; b->addr = gcalloc(n, 1);
        b->desc.Format = fmt; b->desc.Type = D3DRTYPE_INDEXBUFFER; b->desc.Usage = usage; b->desc.Pool = pool; b->desc.Size = n;
        *out = b; return S_OK;
    }
    // 3D render scale (display.cfg render_scale / RT_RENDER_SCALE): the 3D scene's targets get smaller Metal textures
    // while the game keeps seeing (and setting viewports for) the full size; draws into them get their viewport and
    // scissor scaled (prepare), copies their rects (StretchRect). Scaled: the big HDR targets (the scene and its
    // post chain; the small HDR ones are bloom/luminance and keep their sizes). Depth buffers keep their size and get
    // a scaled twin while bound with a scaled color target (apply_targets): the same depth texture serves the scene
    // and, full size, the HUD. Not the backbuffer or LDR targets
    // (the UI/HUD, drawn straight to the backbuffer, stays sharp).
    void scaled_size(D3DFORMAT fmt, DWORD usage, UINT *w, UINT *h, bool texture) {
        float sc = rt_render_scale();
        if (!(sc > 0.0f && sc != 1.0f)) return;
        bool hdr = (usage & D3DUSAGE_RENDERTARGET) && fmt == D3DFMT_A16B16G16R16F && *w > 640 && *h > 360;
        // window-size 8-bit render target textures: the scene's depth-of-field copy (drawn from the HDR scene, read
        // back by the composite: left full size it upsamples and then downsamples the scene). Not render target
        // surfaces: the game's final image (UI drawn into it) is one, copied to the backbuffer by StretchRect.
        bool ldr = texture && (usage & D3DUSAGE_RENDERTARGET) && (fmt == D3DFMT_A8R8G8B8 || fmt == D3DFMT_X8R8G8B8) &&
                   *w == pp.BackBufferWidth && *h == pp.BackBufferHeight && !getenv("RT_RS_NO_LDR");
        if (!hdr && !ldr) return;
        if (ldr) rt_log("[d3d9-mtl] render scale: window-size 8-bit texture target scaled");
        UINT nw = (UINT)((float)*w * sc + 0.5f), nh = (UINT)((float)*h * sc + 0.5f);
        if (nw >= 1 && nh >= 1) { *w = nw; *h = nh; }
    }
    MSurface *new_surface(UINT w, UINT h, D3DFORMAT fmt, DWORD usage, D3DPOOL pool) {
        MSurface *s = new MSurface(); s->dev = this;
        s->desc.Format = fmt; s->desc.Type = D3DRTYPE_SURFACE; s->desc.Usage = usage; s->desc.Pool = pool; s->desc.Width = w; s->desc.Height = h;
        UINT rw = w, rh = h; if (pool != D3DPOOL_SYSTEMMEM && !(usage & D3DUSAGE_DEPTHSTENCIL)) scaled_size(fmt, usage, &rw, &rh, false);
        s->sx = (float)rw / (float)w; s->sy = (float)rh / (float)h;
        if (pool != D3DPOOL_SYSTEMMEM) { s->tex = make_tex(MTLR_TEX_2D, rw, rh, 1, usage, fmt); s->owns = true; if (!s->tex) { s->Release(); return nullptr; } }
        return s;
    }
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL; MSurface *s = new_surface(w, h, fmt, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT); if (!s) return D3DERR_INVALIDCALL; *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL; MSurface *s = new_surface(w, h, fmt, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT); if (!s) return D3DERR_INVALIDCALL; *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9 **out, HANDLE *) override {
        if (!out) return D3DERR_INVALIDCALL; MSurface *s = new_surface(w, h, fmt, 0, pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH ? D3DPOOL_SYSTEMMEM : pool);
        if (!s) return D3DERR_INVALIDCALL; *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9 *src, const RECT *, IDirect3DSurface9 *dst, const POINT *) override {
        auto *s = static_cast<MSurface *>(src), *d = static_cast<MSurface *>(dst);
        if (!s || !d || !d->tex || s->sys.empty()) return D3DERR_INVALIDCALL;
        mtlr_tex_upload(d->tex, d->face, d->level, s->sys.data(), s->pitch(), 0); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9 *, IDirect3DBaseTexture9 *) override { d3d9mtl_unimplemented("IDirect3DDevice9", "UpdateTexture"); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9 *src, IDirect3DSurface9 *dst) override {
        auto *s = static_cast<MSurface *>(src), *d = static_cast<MSurface *>(dst);
        if (!s || !d || !s->tex) return D3DERR_INVALIDCALL;
        uint32_t p = d->pitch(), n = p * d->rows(); if (d->sys.size() < n) d->sys.resize(n);
        // recorded with the frame's commands; the CPU waits only if the game locks dst before the GPU got there
        if (d->readback) { mtlr_tex_readback_free(d->readback); d->readback = nullptr; }
        d->readback = mtlr_tex_readback_start(s->tex, s->face, s->level, p);
        if (!d->readback) mtlr_tex_download(s->tex, s->face, s->level, d->sys.data(), p);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT, IDirect3DSurface9 *) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const RECT *dr, D3DTEXTUREFILTERTYPE f) override {
        auto *s = static_cast<MSurface *>(src), *d = static_cast<MSurface *>(dst);
        if (!s || !d || !s->tex || !d->tex) return D3DERR_INVALIDCALL;
        if (d == backbuf) mfx.final_tex = s->tex;   // the game draws its frame elsewhere and copies it over
        int a[4] = {0, 0, (int)s->desc.Width, (int)s->desc.Height}, b[4] = {0, 0, (int)d->desc.Width, (int)d->desc.Height};
        if (sr) { a[0] = sr->left; a[1] = sr->top; a[2] = sr->right; a[3] = sr->bottom; }
        if (dr) { b[0] = dr->left; b[1] = dr->top; b[2] = dr->right; b[3] = dr->bottom; }
        for (int k = 0; k < 4; k++) { a[k] = (int)lroundf(a[k] * (k & 1 ? s->sy : s->sx)); b[k] = (int)lroundf(b[k] * (k & 1 ? d->sy : d->sx)); }
        mtlr_copy(s->tex, a, d->tex, b, f == D3DTEXF_LINEAR);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9 *surf, const RECT *, D3DCOLOR c) override {
        auto *s = static_cast<MSurface *>(surf); if (!s || !s->tex) return D3DERR_INVALIDCALL;
        MtlTarget col[4] = {s->target(false)}; MtlTarget none = {};
        mtlr_set_targets(col, none); mtlr_set_viewport(0, 0, (float)s->desc.Width * s->sx, (float)s->desc.Height * s->sy, 0, 1);
        float rgba[4] = {((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f};
        mtlr_clear(MTLR_CLEAR_COLOR, rgba, 1, 0);
        apply_targets_dirty = true; return S_OK;
    }
    bool apply_targets_dirty = true;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9 *s) override {
        if (i >= 4 || (i == 0 && !s)) return D3DERR_INVALIDCALL;
        set_ref(rt[i], static_cast<MSurface *>(s));
        if (i == 0 && s) {   // D3D9 resets the viewport and scissor to the new target
            vp = {0, 0, rt[0]->desc.Width, rt[0]->desc.Height, 0, 1};
            scissor = {0, 0, (LONG)rt[0]->desc.Width, (LONG)rt[0]->desc.Height};
        }
        apply_targets_dirty = true; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9 **out) override {
        if (i >= 4 || !out) return D3DERR_INVALIDCALL; if (!rt[i]) { *out = nullptr; return D3DERR_NOTFOUND; }
        rt[i]->AddRef(); *out = rt[i]; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9 *s) override { set_ref(ds, static_cast<MSurface *>(s)); apply_targets_dirty = true; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9 **out) override {
        if (!out) return D3DERR_INVALIDCALL; if (!ds) { *out = nullptr; return D3DERR_NOTFOUND; } ds->AddRef(); *out = ds; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginScene() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD, const D3DRECT *, DWORD flags, D3DCOLOR c, float z, DWORD st) override {
        apply_targets();
        set_viewport_scaled(0, 0);
        int f = 0;
        if (flags & D3DCLEAR_TARGET) f |= MTLR_CLEAR_COLOR;
        if ((flags & D3DCLEAR_ZBUFFER) && ds) f |= MTLR_CLEAR_DEPTH;
        if ((flags & D3DCLEAR_STENCIL) && ds) f |= MTLR_CLEAR_STENCIL;
        float rgba[4] = {((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f};
        if (f) mtlr_clear(f, rgba, z, (uint8_t)st);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE, D3DMATRIX *m) override { if (m) { memset(m, 0, sizeof *m); m->_11 = m->_22 = m->_33 = m->_44 = 1; } return S_OK; }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9 *v) override { if (!v) return D3DERR_INVALIDCALL; vp = *v; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *v) override { if (!v) return D3DERR_INVALIDCALL; *v = vp; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9 *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9 *m) override { if (m) memset(m, 0, sizeof *m); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD, const D3DLIGHT9 *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD, BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD, const float *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override { if ((unsigned)s < 256) rs[s] = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD *v) override { if (!v || (unsigned)s >= 256) return D3DERR_INVALIDCALL; *v = rs[s]; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9 *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD st, IDirect3DBaseTexture9 **out) override {
        int i = stage_index(st); if (i < 0 || !out) return D3DERR_INVALIDCALL; *out = tex[i]; if (tex[i]) tex[i]->AddRef(); return S_OK;
    }
    void note_tex0() {
        rt_draw_vconst = vconst[0]; rt_draw_vp[0] = (int)vp.X; rt_draw_vp[1] = (int)vp.Y; rt_draw_vp[2] = (int)vp.Width; rt_draw_vp[3] = (int)vp.Height;
        rt_draw_tex0 = tex[0]; rt_draw_tex0_w = rt_draw_tex0_h = 0;
        if (tex[0] && tex[0]->GetType() == D3DRTYPE_TEXTURE) {
            D3DSURFACE_DESC d; if (((IDirect3DTexture9 *)tex[0])->GetLevelDesc(0, &d) == S_OK) { rt_draw_tex0_w = d.Width; rt_draw_tex0_h = d.Height; }
        }
    }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD st, IDirect3DBaseTexture9 *t) override { int i = stage_index(st); if (i < 0) return D3DERR_INVALIDCALL; set_ref(tex[i], t); return S_OK; }
    static int stage_index(DWORD st) { return st < 16 ? (int)st : st >= D3DVERTEXTEXTURESAMPLER0 && st <= D3DVERTEXTEXTURESAMPLER3 ? (int)(16 + st - D3DVERTEXTEXTURESAMPLER0) : -1; }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD *v) override { if (!v || s >= 8 || (unsigned)t >= 33) return D3DERR_INVALIDCALL; *v = tss[s][t]; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v) override { if (s < 8 && (unsigned)t < 33) tss[s][t] = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD st, D3DSAMPLERSTATETYPE t, DWORD *v) override { int i = stage_index(st); if (i < 0 || !v || (unsigned)t >= 14) return D3DERR_INVALIDCALL; *v = ss[i][t]; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD st, D3DSAMPLERSTATETYPE t, DWORD v) override { int i = stage_index(st); if (i >= 0 && (unsigned)t < 14) ss[i][t] = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD *n) override { if (n) *n = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT *r) override { if (!r) return D3DERR_INVALIDCALL; scissor = *r; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT *r) override { if (!r) return D3DERR_INVALIDCALL; *r = scissor; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL) override { return S_OK; }
    BOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float) override { return S_OK; }
    float STDMETHODCALLTYPE GetNPatchMode() override { return 0; }

    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT prims) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT minv, UINT nv, UINT start, UINT prims) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT prims, const void *data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT minv, UINT nv, UINT prims, const void *idx, D3DFORMAT ifmt, const void *data, UINT stride) override;

    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9 *e, IDirect3DVertexDeclaration9 **out) override {
        if (!e || !out) return D3DERR_INVALIDCALL;
        MDecl *d = new MDecl(); d->dev = this;
        for (; e->Stream != 0xFF; e++) d->el.push_back(*e);
        d->build(); *out = d; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9 *d) override { set_ref(decl, static_cast<MDecl *>(d)); if (d) fvf = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = decl; if (decl) decl->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD f) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD *f) override { if (!f) return D3DERR_INVALIDCALL; *f = fvf; return S_OK; }
    template <class S> S *make_shader(const DWORD *fn) {
        S *s = new S(); s->dev = this;
        uint32_t n = sm3_length((const uint32_t *)fn);
        s->tokens.assign((const uint32_t *)fn, (const uint32_t *)fn + n);
        s->hash = mtlr_shader_add(s->tokens.data(), n);
        ctab_fregs(s->tokens.data(), n, s->fregs);
        for (uint32_t i = 1; i < n; ) {   // def c#, x, y, z, w
            uint32_t op = s->tokens[i] & 0xFFFF;
            if (op == 0xFFFF) break;
            if (op == 0xFFFE) { i += 1 + (s->tokens[i] >> 16); continue; }
            uint32_t len = (s->tokens[i] >> 24) & 0xF;
            if (op == 0x51 && len >= 5 && i + 5 < n) {
                uint32_t d = s->tokens[i + 1];
                uint32_t type = ((d >> 28) & 7) | ((d >> 8) & 0x18);
                if (type == 2) { typename S::Def df; df.reg = d & 0x7FF; memcpy(df.v, &s->tokens[i + 2], 16); if (df.reg < 256) s->defs.push_back(df); }   // D3DSPR_CONST
            }
            i += 1 + len;
        }
        if (!mtlr_shader_info(s->hash)) rt_log("[d3d9-mtl] shader %08x did not convert", s->hash);
        return s;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD *fn, IDirect3DVertexShader9 **out) override { if (!fn || !out) return D3DERR_INVALIDCALL; *out = make_shader<MVS>(fn); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *s) override { set_ref(vs, static_cast<MVS *>(s)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = vs; if (vs) vs->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT r, const float *v, UINT n) override { if (!v || r + n > 256) return D3DERR_INVALIDCALL; memcpy(vconst[r], v, n * 16); mtlr_set_consts(SM3_STAGE_VERTEX, (int)r, v, (int)n); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT r, const int *v, UINT n) override { if (!v || r + n > 16) return D3DERR_INVALIDCALL; memcpy(iconst[0][r], v, n * 16); mtlr_set_consts_i(SM3_STAGE_VERTEX, (int)r, v, (int)n); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT r, const BOOL *v, UINT n) override { if (!v || r + n > 16) return D3DERR_INVALIDCALL; for (UINT i = 0; i < n; i++) bconst[0][r + i] = v[i]; push_bools(0); return S_OK; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD *fn, IDirect3DPixelShader9 **out) override { if (!fn || !out) return D3DERR_INVALIDCALL; *out = make_shader<MPS>(fn); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *s) override { set_ref(ps, static_cast<MPS *>(s)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = ps; if (ps) ps->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT r, const float *v, UINT n) override { if (!v || r + n > 224) return D3DERR_INVALIDCALL; memcpy(pconst[r], v, n * 16); mtlr_set_consts(SM3_STAGE_PIXEL, (int)r, v, (int)n); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT r, const int *v, UINT n) override { if (!v || r + n > 16) return D3DERR_INVALIDCALL; memcpy(iconst[1][r], v, n * 16); mtlr_set_consts_i(SM3_STAGE_PIXEL, (int)r, v, (int)n); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT r, const BOOL *v, UINT n) override { if (!v || r + n > 16) return D3DERR_INVALIDCALL; for (UINT i = 0; i < n; i++) bconst[1][r + i] = v[i]; push_bools(1); return S_OK; }
    void push_bools(int stage) { uint32_t bits = 0; for (int i = 0; i < 16; i++) if (bconst[stage][i]) bits |= 1u << i; mtlr_set_consts_b(stage, bits); }

    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT i, IDirect3DVertexBuffer9 *b, UINT off, UINT stride) override {
        if (i >= 16) return D3DERR_INVALIDCALL; set_ref(streams[i].vb, static_cast<MVB *>(b)); streams[i].off = off; streams[i].stride = stride; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT i, IDirect3DVertexBuffer9 **out, UINT *off, UINT *stride) override {
        if (i >= 16 || !out) return D3DERR_INVALIDCALL; *out = streams[i].vb; if (*out) (*out)->AddRef();
        if (off) *off = streams[i].off; if (stride) *stride = streams[i].stride; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT i, UINT f) override { if (i >= 16) return D3DERR_INVALIDCALL; streams[i].freq = f; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT i, UINT *f) override { if (i >= 16 || !f) return D3DERR_INVALIDCALL; *f = streams[i].freq; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9 *b) override { set_ref(ib, static_cast<MIB *>(b)); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9 **out) override { if (!out) return D3DERR_INVALIDCALL; *out = ib; if (ib) ib->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9 **out) override {
        if (t != D3DQUERYTYPE_EVENT && t != D3DQUERYTYPE_OCCLUSION) return D3DERR_NOTAVAILABLE;
        if (!out) return S_OK;   // support probe
        MQuery *q = new MQuery(); q->dev = this; q->type = t; *out = q; return S_OK;
    }

    // ---- IDirect3DDevice9Ex ----
    HRESULT STDMETHODCALLTYPE PresentEx(const RECT *a, const RECT *b, HWND w, const RGNDATA *r, DWORD) override { return Present(a, b, w, r); }
    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT *p) override { if (p) *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE WaitForVBlank(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *n) override { if (n) *n = 3; return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckDeviceState(HWND) override { return rt_d3d9_reset_wanted() ? D3DERR_DEVICELOST : S_OK; }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetEx(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE m, DWORD q, BOOL l, IDirect3DSurface9 **o, HANDLE *s, DWORD) override { return CreateRenderTarget(w, h, f, m, q, l, o, s); }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurfaceEx(UINT w, UINT h, D3DFORMAT f, D3DPOOL p, IDirect3DSurface9 **o, HANDLE *s, DWORD) override { return CreateOffscreenPlainSurface(w, h, f, p, o, s); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurfaceEx(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE m, DWORD q, BOOL d, IDirect3DSurface9 **o, HANDLE *s, DWORD) override { return CreateDepthStencilSurface(w, h, f, m, q, d, o, s); }
    HRESULT STDMETHODCALLTYPE ResetEx(D3DPRESENT_PARAMETERS *p, D3DDISPLAYMODEEX *) override;
    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(UINT, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *r) override {
        if (m) { int w, h; rt_cocoa_screen_size(&w, &h); m->Size = sizeof *m; m->Width = (UINT)w; m->Height = (UINT)h; m->RefreshRate = 60; m->Format = D3DFMT_X8R8G8B8; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE; }
        if (r) *r = D3DDISPLAYROTATION_IDENTITY; return S_OK;
    }

    void apply_targets();
    void trace_draw();
    void mfx_draw();
    void apply_defs();
    std::vector<std::pair<int, int>> def_overlay;   // (stage, register) holding a shader def over the API's value
    void mfx_object(UINT a, UINT b, INT c);
    // render scale of the bound targets (color 0, else depth): Metal size / the size the game sees
    void target_scale(float *x, float *y) {
        MSurface *t = rt[0] ? rt[0] : ds; *x = t ? t->sx : 1; *y = t ? t->sy : 1;
    }
    // the game's viewport, scaled to the bound targets' Metal size, moved by (jx, jy) Metal pixels. The renderer
    // moves every viewport by half a pixel (D3D9 pixel centers); games cancel that with a half-pixel shift of their
    // own, which for a scaled target is half a *game* pixel: move by that much instead, or every full-screen copy
    // into a scaled target lands between texels and blurs.
    void set_viewport_scaled(float jx, float jy) {
        float x, y; target_scale(&x, &y);
        jx += 0.5f * x - 0.5f; jy += 0.5f * y - 0.5f;
        mtlr_set_viewport((float)vp.X * x + jx, (float)vp.Y * y + jy, (float)vp.Width * x, (float)vp.Height * y, vp.MinZ, vp.MaxZ);
    }
    MtlTarget cur_color[4] = {}; MtlTarget cur_depth = {};
};
IDirect3DDevice9 *dev_iface(MDevice *d) { return d; }

HRESULT MSurface::GetDevice(IDirect3DDevice9 **d) { if (!d) return D3DERR_INVALIDCALL; *d = dev_iface(dev); (*d)->AddRef(); return S_OK; }


// ---------------- fixed function (only what D3DX sprites and simple 2D draws need) ----------------
// vs_3_0: o0 = screen (x, y) -> clip via c255 = (2/w, -2/h, -1, 1); o1 = color; o2 = texcoord.  ps_3_0: tex0 * color.
uint32_t reg(int type, int n, uint32_t mask_or_swz, bool dst) {
    uint32_t t = 0x80000000u | (uint32_t)(n & 0x7FF) | ((uint32_t)(type & 7) << 28) | ((uint32_t)(type & 0x18) << 8);
    return t | (dst ? (mask_or_swz << 16) : (mask_or_swz << 16));
}
enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_OUTPUT = 6, R_COLOROUT = 8, R_SAMPLER = 10 };
const uint32_t SWZ = 0xE4, SWZ_XYXY = 0x44, SWZ_ZWZW = 0xEE, SWZ_ZZZZ = 0xAA, SWZ_WWWW = 0xFF;
uint32_t dcl(int usage, int index) { return 0x80000000u | (uint32_t)usage | ((uint32_t)index << 16); }
uint32_t op(int code, int len) { return (uint32_t)code | ((uint32_t)len << 24); }
std::vector<uint32_t> ffp_vs_tokens() {
    return {0xFFFE0300u,
        op(31, 2), dcl(9, 0), reg(R_INPUT, 0, 0xF, true),        // dcl_positiont v0
        op(31, 2), dcl(10, 0), reg(R_INPUT, 1, 0xF, true),       // dcl_color v1
        op(31, 2), dcl(5, 0), reg(R_INPUT, 2, 0xF, true),        // dcl_texcoord v2
        op(31, 2), dcl(0, 0), reg(R_OUTPUT, 0, 0xF, true),       // dcl_position o0
        op(31, 2), dcl(10, 0), reg(R_OUTPUT, 1, 0xF, true),      // dcl_color o1
        op(31, 2), dcl(5, 0), reg(R_OUTPUT, 2, 0xF, true),       // dcl_texcoord o2
        op(4, 4), reg(R_TEMP, 0, 0x3, true), reg(R_INPUT, 0, SWZ, false), reg(R_CONST, 255, SWZ_XYXY, false), reg(R_CONST, 255, SWZ_ZWZW, false),   // mad r0.xy, v0, c255.xy, c255.zw
        op(1, 2), reg(R_TEMP, 0, 0x4, true), reg(R_INPUT, 0, SWZ_ZZZZ, false),     // mov r0.z, v0.z
        op(1, 2), reg(R_TEMP, 0, 0x8, true), reg(R_CONST, 255, SWZ_WWWW, false),   // mov r0.w, c255.w
        op(1, 2), reg(R_OUTPUT, 0, 0xF, true), reg(R_TEMP, 0, SWZ, false),
        op(1, 2), reg(R_OUTPUT, 1, 0xF, true), reg(R_INPUT, 1, SWZ, false),
        op(1, 2), reg(R_OUTPUT, 2, 0xF, true), reg(R_INPUT, 2, SWZ, false),
        0x0000FFFFu};
}
std::vector<uint32_t> ffp_ps_tokens() {
    return {0xFFFF0300u,
        op(31, 2), dcl(10, 0), reg(R_INPUT, 0, 0xF, true),       // dcl_color v0
        op(31, 2), dcl(5, 0), reg(R_INPUT, 1, 0x3, true),        // dcl_texcoord v1.xy
        op(31, 2), 0x80000000u | (2u << 27), reg(R_SAMPLER, 0, 0xF, true),   // dcl_2d s0
        op(66, 3), reg(R_TEMP, 0, 0xF, true), reg(R_INPUT, 1, SWZ, false), reg(R_SAMPLER, 0, SWZ, false),   // texld r0, v1, s0
        op(5, 3), reg(R_COLOROUT, 0, 0xF, true), reg(R_TEMP, 0, SWZ, false), reg(R_INPUT, 0, SWZ, false),   // mul oC0, r0, v0
        0x0000FFFFu};
}


HRESULT MDevice::SetFVF(DWORD f) {
    fvf = f; set_ref(decl, (MDecl *)nullptr);
    MtlVertexElement e[16]; int n = 0; uint8_t off = 0;
    switch (f & D3DFVF_POSITION_MASK) {
    case D3DFVF_XYZ: e[n++] = {0, off, MTLR_VF_FLOAT3, D3DDECLUSAGE_POSITION, 0}; off += 12; break;
    case D3DFVF_XYZRHW: e[n++] = {0, off, MTLR_VF_FLOAT4, D3DDECLUSAGE_POSITIONT, 0}; off += 16; break;
    case D3DFVF_XYZW: e[n++] = {0, off, MTLR_VF_FLOAT4, D3DDECLUSAGE_POSITION, 0}; off += 16; break;
    default: break;
    }
    if (f & D3DFVF_NORMAL) { e[n++] = {0, off, MTLR_VF_FLOAT3, D3DDECLUSAGE_NORMAL, 0}; off += 12; }
    if (f & D3DFVF_PSIZE) { e[n++] = {0, off, MTLR_VF_FLOAT, D3DDECLUSAGE_PSIZE, 0}; off += 4; }
    if (f & D3DFVF_DIFFUSE) { e[n++] = {0, off, MTLR_VF_UCHAR4N_BGRA, D3DDECLUSAGE_COLOR, 0}; off += 4; }
    if (f & D3DFVF_SPECULAR) { e[n++] = {0, off, MTLR_VF_UCHAR4N_BGRA, D3DDECLUSAGE_COLOR, 1}; off += 4; }
    int ntex = (f & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (int i = 0; i < ntex && n < 16; i++) {
        int sz = (f >> (16 + 2 * i)) & 3;   // D3DFVF_TEXTUREFORMAT2 = 0, 1 = 3, 2 = 4, 3 = 1
        static const uint8_t comps[4] = {2, 3, 4, 1}; static const uint8_t vf[5] = {0, MTLR_VF_FLOAT, MTLR_VF_FLOAT2, MTLR_VF_FLOAT3, MTLR_VF_FLOAT4};
        e[n++] = {0, off, vf[comps[sz]], D3DDECLUSAGE_TEXCOORD, (uint8_t)i}; off += 4 * comps[sz];
    }
    ffp_layout = mtlr_vertex_layout(e, n);
    return S_OK;
}

void MDevice::apply_targets() {
    MtlTarget col[4] = {}; MtlTarget dep = {};
    bool srgb = rs[D3DRS_SRGBWRITEENABLE] != 0;
    for (int i = 0; i < 4; i++) if (rt[i] && rt[i]->tex) col[i] = rt[i]->target(srgb && i == 0);
    if (ds && ds->tex) {
        dep = ds->target(false);
        MSurface *c = rt[0];
        bool alt = c && c->tex && (c->sx != 1 || c->sy != 1) && ds->sx == 1 && ds->desc.Width == c->desc.Width && ds->desc.Height == c->desc.Height;
        if (alt && !ds->alt) {
            const MtlTexDesc *cd = mtlr_tex_desc(c->tex);
            if (cd) ds->alt = make_tex(MTLR_TEX_2D, cd->width >> c->level, cd->height >> c->level, 1, ds->desc.Usage | D3DUSAGE_DEPTHSTENCIL, ds->desc.Format);
            if (ds->alt && ds->container) mtlr_tex_msaa_ok(ds->alt);   // the scene depth's twin, as the depth itself
        }
        ds->on_alt = alt && ds->alt;
        if (ds->on_alt) { dep.tex = ds->alt; dep.level = 0; }
    }
    mtlr_set_targets(col, dep);
}

// ---- MetalFX temporal AA / upscaling (mtlr_mfx_*) ----
// The scene's draws (into a window-size HDR target, with depth, by a camera vertex shader: one declaring the
// projection register c224) are jittered by a sub-pixel viewport offset; the camera matrices of those draws (the
// view-projection used by most of them) and their depth are kept. At the first draw into the backbuffer that samples
// a window-size HDR target (the tone-mapping pass), that target goes through the MetalFX temporal scaler (with motion
// vectors from depth and this and the last frame's view-projection) and the draw, and the rest of the frame, sample
// the full-size result instead.
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= b; r += f * (i % b); i /= b; } return r; }
static bool inv4(const float *m, float *out) {   // column-major 4x4 inverse
    double inv[16], a[16]; for (int i = 0; i < 16; i++) a[i] = m[i];
    inv[0] = a[5]*a[10]*a[15]-a[5]*a[11]*a[14]-a[9]*a[6]*a[15]+a[9]*a[7]*a[14]+a[13]*a[6]*a[11]-a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15]+a[4]*a[11]*a[14]+a[8]*a[6]*a[15]-a[8]*a[7]*a[14]-a[12]*a[6]*a[11]+a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15]-a[4]*a[11]*a[13]-a[8]*a[5]*a[15]+a[8]*a[7]*a[13]+a[12]*a[5]*a[11]-a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14]+a[4]*a[10]*a[13]+a[8]*a[5]*a[14]-a[8]*a[6]*a[13]-a[12]*a[5]*a[10]+a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15]+a[1]*a[11]*a[14]+a[9]*a[2]*a[15]-a[9]*a[3]*a[14]-a[13]*a[2]*a[11]+a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15]-a[0]*a[11]*a[14]-a[8]*a[2]*a[15]+a[8]*a[3]*a[14]+a[12]*a[2]*a[11]-a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15]+a[0]*a[11]*a[13]+a[8]*a[1]*a[15]-a[8]*a[3]*a[13]-a[12]*a[1]*a[11]+a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14]-a[0]*a[10]*a[13]-a[8]*a[1]*a[14]+a[8]*a[2]*a[13]+a[12]*a[1]*a[10]-a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15]-a[1]*a[7]*a[14]-a[5]*a[2]*a[15]+a[5]*a[3]*a[14]+a[13]*a[2]*a[7]-a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15]+a[0]*a[7]*a[14]+a[4]*a[2]*a[15]-a[4]*a[3]*a[14]-a[12]*a[2]*a[7]+a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15]-a[0]*a[7]*a[13]-a[4]*a[1]*a[15]+a[4]*a[3]*a[13]+a[12]*a[1]*a[7]-a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14]+a[0]*a[6]*a[13]+a[4]*a[1]*a[14]-a[4]*a[2]*a[13]-a[12]*a[1]*a[6]+a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11]+a[1]*a[7]*a[10]+a[5]*a[2]*a[11]-a[5]*a[3]*a[10]-a[9]*a[2]*a[7]+a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11]-a[0]*a[7]*a[10]-a[4]*a[2]*a[11]+a[4]*a[3]*a[10]+a[8]*a[2]*a[7]-a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11]+a[0]*a[7]*a[9]+a[4]*a[1]*a[11]-a[4]*a[3]*a[9]-a[8]*a[1]*a[7]+a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10]-a[0]*a[6]*a[9]-a[4]*a[1]*a[10]+a[4]*a[2]*a[9]+a[8]*a[1]*a[6]-a[8]*a[2]*a[5];
    double det = a[0]*inv[0]+a[1]*inv[4]+a[2]*inv[8]+a[3]*inv[12];
    if (fabs(det) < 1e-30) return false;
    for (int i = 0; i < 16; i++) out[i] = (float)(inv[i] / det);
    return true;
}
static void mfx_end_frame() {
    if (mfx.done) {
        int best = 0; for (int i = 1; i < mfx.nvp; i++) if (mfx.vpn[i] > mfx.vpn[best]) best = i;
        memcpy(mfx.prev, mfx.vp[best], 64); mfx.have_prev = true; mfx.reset = false;
        mfx.ran = mfx.sub_out != 0;
    } else mfx.reset = true;   // no scene this frame (menus, loading): start over next time
    mfx.nvp = 0; mfx.depth = 0; mfx.done = false; mfx.sub_in = mfx.sub_out = 0;
    mfx.cur ^= 1; mfx.snaps[mfx.cur].clear(); mfx.seen.clear();
    mtlr_mv_reset();
    mfx.frame++;
    int i = (int)(mfx.frame % 32) + 1;
    mfx.jx = mfx.ran ? halton(i, 2) - 0.5f : 0; mfx.jy = mfx.ran ? halton(i, 3) - 0.5f : 0;
}

// RT_CAPTURE_DIR/trace (a file): log the next frame's structure, one line per run of draws into the same targets:
// color and depth targets, draws, draws with a camera vertex shader (declares the camera projection register),
// and which render-target textures those draws sample
struct TraceSeg { MtlTex c = 0, d = 0; int draws = 0, cam = 0; std::vector<MtlTex> sampled; uint32_t ps = 0; char px[200] = ""; };
static TraceSeg trace_seg;
// trace frames also write each window-size color target as it was left (RT_CAPTURE_DIR/stage_NN_*.raw: width,
// height, MTLPixelFormat, pitch, then the rows), to see what each pass does to the image
static void trace_dump(MtlTex t, const char *tag) {
    const MtlTexDesc *d = t ? mtlr_tex_desc(t) : nullptr; static const char *cd = getenv("RT_CAPTURE_DIR");
    if (!d || !cd || d->width < 256 || (d->format != 115 && d->format != 80 && d->format != 30)) return;
    uint32_t bpp = d->format == 115 ? 8 : d->format == 30 ? 2 : 4, pitch = d->width * bpp;
    std::vector<uint8_t> px((size_t)pitch * d->height);
    mtlr_tex_download(t, 0, 0, px.data(), pitch);
    char f[1200]; snprintf(f, sizeof f, "%s/stage_%02d_%s_t%u_%ux%u_pf%u.raw", cd, trace_stage++, tag, t, d->width, d->height, d->format);
    if (FILE *o = fopen(f, "wb")) { uint32_t h[4] = {d->width, d->height, d->format, pitch}; fwrite(h, 4, 4, o); fwrite(px.data(), 1, px.size(), o); fclose(o); }
}
static void trace_flush() {
    TraceSeg &g = trace_seg;
    if (!g.draws) return;
    { char tag[16]; snprintf(tag, sizeof tag, "ps%08x", g.ps); trace_dump(g.c, tag); }
    const MtlTexDesc *cd = g.c ? mtlr_tex_desc(g.c) : nullptr, *dd = g.d ? mtlr_tex_desc(g.d) : nullptr;
    char smp[256] = ""; int k = 0;
    for (MtlTex t : g.sampled) { const MtlTexDesc *x = mtlr_tex_desc(t); k += snprintf(smp + k, sizeof smp - k, " %u(%ux%u)", t, x ? x->width : 0, x ? x->height : 0); if (k > 220) break; }
    rt_log("[frame] C=%u %ux%u pf%u  D=%u %ux%u  draws %d cam %d  samples:%s  ps %08x%s", g.c, cd ? cd->width : 0, cd ? cd->height : 0, cd ? cd->format : 0,
           g.d, dd ? dd->width : 0, dd ? dd->height : 0, g.draws, g.cam, smp, g.ps, g.px);
    g = TraceSeg();
}
void MDevice::trace_draw() {
    MtlTex c = rt[0] ? rt[0]->tex : 0, d = ds ? ds->tex : 0;
    if (c != trace_seg.c || d != trace_seg.d) { trace_flush(); trace_seg.c = c; trace_seg.d = d; }
    if (!trace_seg.draws && ps) {   // the first draw's pixel shader, and its constants that look like texel sizes
        trace_seg.ps = ps->hash; int k = 0;
        for (int r = 0; r < 224 && k < 180; r++) for (int j = 0; j < 4; j++) {
            float v = pconst[r][j];
            if (v > 0 && v < 0.01f) { float inv = 1.0f / v; if (fabsf(inv - roundf(inv)) < 0.02f && roundf(inv) >= 60) { k += snprintf(trace_seg.px + k, sizeof trace_seg.px - k, " c%d.%c=1/%d", r, "xyzw"[j], (int)roundf(inv)); } }
        }
    }
    trace_seg.draws++;
    if (vs && ((vs->fregs[224 >> 6] >> (224 & 63)) & 1)) trace_seg.cam++;
    for (int i = 0; i < 16; i++) {
        if (!tex[i] || tex[i]->GetType() != D3DRTYPE_TEXTURE) continue;
        auto *x = static_cast<MTexture *>(static_cast<IDirect3DTexture9 *>(tex[i]));
        if (x->format == D3DFMT_A8L8) {   // a glyph cache (dynamic A8L8): its contents, once per trace
            static uint32_t dumped_frame; static MtlTex last;
            if (last != x->tex || dumped_frame != (uint32_t)trace_stage) { last = x->tex; dumped_frame = (uint32_t)trace_stage; trace_dump(x->tex, "a8l8"); }
        }
        if (!(x->usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) continue;
        bool have = false; for (MtlTex t : trace_seg.sampled) if (t == x->tex) have = true;
        if (!have) trace_seg.sampled.push_back(x->tex);
    }
}

// a scene draw (mfx_draw) about to be issued: if it moved since last frame (its world matrix or bones changed), have
// the renderer record it for the object motion pass, with last frame's placement
void MDevice::mfx_object(UINT a, UINT b, INT c) {
    if (!mfx.scene_draw) return;
    mfx.scene_draw = false;
    uint64_t k = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { k = (k ^ v) * 1099511628211ull; };
    mix(vs->hash); mix(streams[0].vb ? streams[0].vb->addr : 0); mix(streams[0].off); mix(ib ? ib->addr : 0); mix(a); mix(b); mix((uint32_t)c);
    k += (uint64_t)(mfx.seen[k]++) * 0x9E3779B97F4A7C15ull;   // the same mesh drawn again (another instance)
    bool pal = (vs->fregs[0] >> 28) & 1;
    MfxFrame::Snap &now = mfx.snaps[mfx.cur][k];
    memcpy(now.c[0], vconst[28], 75 * 16); memcpy(now.c[75], vconst[224], 12 * 16);
    auto it = mfx.snaps[mfx.cur ^ 1].find(k);
    if (it == mfx.snaps[mfx.cur ^ 1].end()) return;   // new this frame: no motion known
    const MfxFrame::Snap &was = it->second;
    // moved: its world matrix (c232..235) or, when skinned, its bone palette (c28..102) changed by more than
    // rounding. Most skinned scenery recomputes the same pose every frame with float noise (under 0.001 in
    // TC3 for 85% of them); replaying those in the motion pass cost several ms a frame for no visible motion
    auto differs = [](const float (*x)[4], const float (*y)[4], int n) {
        for (int r = 0; r < n; r++) for (int j = 0; j < 4; j++) if (fabsf(x[r][j] - y[r][j]) > 1e-3f) return true;
        return false;
    };
    bool moved = differs(&now.c[83], &was.c[83], 4) || (pal && differs(&now.c[0], &was.c[0], 75));
    if (!moved) return;   // static: the camera's motion (from depth) is right
    static float prev[256][4];
    memcpy(prev, vconst, sizeof prev);
    if (pal) memcpy(prev[28], was.c[0], 75 * 16);
    memcpy(prev[224], was.c[75], 12 * 16);
    for (auto &d : vs->defs) memcpy(prev[d.reg], d.v, 16);   // the shader's own constants, as in the draw
    mtlr_mv_next(prev[0], vs->tokens.data(), (uint32_t)vs->tokens.size());
}
static bool big_hdr(const D3DSURFACE_DESC &d) { return d.Format == D3DFMT_A16B16G16R16F && d.Width > 640 && d.Height > 360; }
void MDevice::mfx_draw() {
    mfx.scene_draw = false;
    bool scene = rt[0] && big_hdr(rt[0]->desc) && ds && ds->tex && vs && ((vs->fregs[224 >> 6] >> (224 & 63)) & 1);
    if (scene) {
        float vp_[16];   // projection (c224..227) * view (c228..231); registers are columns
        for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
            float a = 0; for (int k = 0; k < 4; k++) a += vconst[224 + k][i] * vconst[228 + j][k];
            vp_[j * 4 + i] = a;
        }
        int k = 0; for (; k < mfx.nvp; k++) if (!memcmp(mfx.vp[k], vp_, 64)) break;
        if (k < mfx.nvp) mfx.vpn[k]++; else if (mfx.nvp < 4) { memcpy(mfx.vp[mfx.nvp], vp_, 64); mfx.vpn[mfx.nvp++] = 1; }
        mfx.depth = ds->on_alt ? ds->alt : ds->tex;
        mfx.scene_draw = rs[D3DRS_ZWRITEENABLE] && rs[D3DRS_ZENABLE];
        set_viewport_scaled(mfx.jx, mfx.jy);
        return;
    }
    set_viewport_scaled(0, 0);
    bool final = rt[0] && (rt[0] == backbuf || (mfx.final_tex && rt[0]->tex == mfx.final_tex));
    if (mfx.done || !final || !mfx.depth || !mfx.nvp) return;
    for (int i = 0; i < 16; i++) {   // the tone-mapping pass: upscale the scene target it samples
        if (!tex[i] || tex[i]->GetType() != D3DRTYPE_TEXTURE) continue;
        auto *x = static_cast<MTexture *>(static_cast<IDirect3DTexture9 *>(tex[i]));
        if (!(x->usage & D3DUSAGE_RENDERTARGET) || x->format != D3DFMT_A16B16G16R16F || x->width <= 640 || x->height <= 360) continue;
        mfx.done = true;
        int best = 0; for (int k = 1; k < mfx.nvp; k++) if (mfx.vpn[k] > mfx.vpn[best]) best = k;
        float inv[16]; if (!inv4(mfx.vp[best], inv)) return;
        bool reset = mfx.reset || !mfx.have_prev;
        MtlTex out = mtlr_mfx_upscale(x->tex, mfx.depth, x->width, x->height, mfx.jx, mfx.jy, inv, reset ? mfx.vp[best] : mfx.prev, reset);
        if (out) { mfx.sub_in = x->tex; mfx.sub_out = out; if (trace_frame) { trace_dump(x->tex, "mfx_in"); trace_dump(out, "mfx_out"); } }
        static int logged; if (!logged++) rt_log("[mfx] upscaling %u (%ux%u) with depth %u: %s", x->tex, x->width, x->height, mfx.depth, out ? "ok" : "failed");
        return;
    }
}

// the bound shaders' own def'd constants, over the API's values for this draw (D3D9 semantics); the registers the
// last draw overlaid get the API's values back first
void MDevice::apply_defs() {
    for (auto &o : def_overlay) {
        if (o.first) mtlr_set_consts(SM3_STAGE_PIXEL, o.second, pconst[o.second], 1); else mtlr_set_consts(SM3_STAGE_VERTEX, o.second, vconst[o.second], 1);
    }
    def_overlay.clear();
    if (vs) for (auto &d : vs->defs) { mtlr_set_consts(SM3_STAGE_VERTEX, (int)d.reg, d.v, 1); def_overlay.push_back({0, (int)d.reg}); }
    if (ps) for (auto &d : ps->defs) if (d.reg < 224) { mtlr_set_consts(SM3_STAGE_PIXEL, (int)d.reg, d.v, 1); def_overlay.push_back({1, (int)d.reg}); }
}

// set everything for a draw; returns the instance count, 0 to skip the draw
int MDevice::prepare(int, bool *ffp) {
    *ffp = false;
    if (trace_frame) trace_draw();
    apply_defs();
    apply_targets();
    float tsx, tsy; target_scale(&tsx, &tsy);
    if (mtlr_mfx_on()) mfx_draw(); else set_viewport_scaled(0, 0);
    if (rs[D3DRS_SCISSORTESTENABLE]) {
        LONG x0 = scissor.left > 0 ? scissor.left : 0, y0 = scissor.top > 0 ? scissor.top : 0;
        LONG x1 = scissor.right < (LONG)rt_w() ? scissor.right : (LONG)rt_w(), y1 = scissor.bottom < (LONG)rt_h() ? scissor.bottom : (LONG)rt_h();
        if (x1 <= x0 || y1 <= y0) return 0;
        int sx0 = (int)floorf(x0 * tsx), sy0 = (int)floorf(y0 * tsy), sx1 = (int)ceilf(x1 * tsx), sy1 = (int)ceilf(y1 * tsy);
        mtlr_set_scissor(sx0, sy0, sx1 - sx0, sy1 - sy0);
    } else mtlr_set_scissor(0, 0, (int)ceilf(rt_w() * tsx), (int)ceilf(rt_h() * tsy));
    // blend
    MtlBlend b[4]; float bf[4];
    D3DCOLOR fc = rs[D3DRS_BLENDFACTOR];
    bf[0] = ((fc >> 16) & 255) / 255.f; bf[1] = ((fc >> 8) & 255) / 255.f; bf[2] = (fc & 255) / 255.f; bf[3] = (fc >> 24) / 255.f;
    for (int i = 0; i < 4; i++) {
        DWORD src = rs[D3DRS_SRCBLEND], dst = rs[D3DRS_DESTBLEND];
        if (src == D3DBLEND_BOTHSRCALPHA) { src = D3DBLEND_SRCALPHA; dst = D3DBLEND_INVSRCALPHA; }
        if (src == D3DBLEND_BOTHINVSRCALPHA) { src = D3DBLEND_INVSRCALPHA; dst = D3DBLEND_SRCALPHA; }
        DWORD sa = src, da = dst, oa = rs[D3DRS_BLENDOP];
        if (rs[D3DRS_SEPARATEALPHABLENDENABLE]) { sa = rs[D3DRS_SRCBLENDALPHA]; da = rs[D3DRS_DESTBLENDALPHA]; oa = rs[D3DRS_BLENDOPALPHA]; }
        DWORD we = i == 0 ? rs[D3DRS_COLORWRITEENABLE] : rs[D3DRS_COLORWRITEENABLE1 + i - 1];
        uint8_t mask = (uint8_t)(((we & 1) ? 8 : 0) | ((we & 2) ? 4 : 0) | ((we & 4) ? 2 : 0) | ((we & 8) ? 1 : 0));
        b[i] = MtlBlend{(uint8_t)(rs[D3DRS_ALPHABLENDENABLE] != 0), blend_factor(src), blend_factor(dst), blend_op(rs[D3DRS_BLENDOP]),
                        blend_factor(sa), blend_factor(da), blend_op(oa), mask};
    }
    mtlr_set_blend(b, bf);
    // depth / stencil
    MtlDepthStencil d = {};
    bool has_ds = ds && ds->tex;
    d.depth_test = has_ds && rs[D3DRS_ZENABLE]; d.depth_write = has_ds && rs[D3DRS_ZENABLE] && rs[D3DRS_ZWRITEENABLE];
    d.depth_func = d.depth_test ? cmp(rs[D3DRS_ZFUNC]) : 7;
    d.stencil = has_ds && rs[D3DRS_STENCILENABLE];
    d.front = {stencil_op(rs[D3DRS_STENCILFAIL]), stencil_op(rs[D3DRS_STENCILZFAIL]), stencil_op(rs[D3DRS_STENCILPASS]), cmp(rs[D3DRS_STENCILFUNC])};
    d.back = rs[D3DRS_TWOSIDEDSTENCILMODE] ? MtlStencilFace{stencil_op(rs[D3DRS_CCW_STENCILFAIL]), stencil_op(rs[D3DRS_CCW_STENCILZFAIL]), stencil_op(rs[D3DRS_CCW_STENCILPASS]), cmp(rs[D3DRS_CCW_STENCILFUNC])} : d.front;
    d.read_mask = (uint8_t)rs[D3DRS_STENCILMASK]; d.write_mask = (uint8_t)rs[D3DRS_STENCILWRITEMASK]; d.ref = (uint8_t)rs[D3DRS_STENCILREF];
    mtlr_set_depth_stencil(&d);
    // raster: D3D9's front faces are clockwise; CULL_CCW (the default) culls the back faces
    MtlRaster r = {};
    r.cull = rs[D3DRS_CULLMODE] == D3DCULL_CW ? 1 : rs[D3DRS_CULLMODE] == D3DCULL_CCW ? 2 : 0;
    r.fill = rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ? 1 : 0; r.ccw_front = 0;
    r.depth_bias = as_float(rs[D3DRS_DEPTHBIAS]) * 16777216.f; r.slope_bias = as_float(rs[D3DRS_SLOPESCALEDEPTHBIAS]);
    mtlr_set_raster(&r);
    mtlr_set_alpha_test(rs[D3DRS_ALPHATESTENABLE] ? cmp(rs[D3DRS_ALPHAFUNC]) : 7, (int)(rs[D3DRS_ALPHAREF] & 255));
    // textures and samplers: pixel stages 0..15, vertex 0..3
    for (int i = 0; i < 20; i++) {
        D3DFORMAT f = D3DFMT_UNKNOWN; MtlTex t = tex_of(tex[i], &f);
        if (t && t == mfx.sub_in) t = mfx.sub_out;   // MetalFX output in place of the scene
        const DWORD *s = ss[i];
        MtlSampler sm = {};
        auto filt = [](DWORD v) -> uint8_t { return v >= D3DTEXF_LINEAR ? 1 : 0; };
        sm.mag = filt(s[D3DSAMP_MAGFILTER]); sm.min = filt(s[D3DSAMP_MINFILTER]);
        sm.mip = s[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? 0 : s[D3DSAMP_MIPFILTER] == D3DTEXF_POINT ? 1 : 2;
        sm.aniso = s[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC ? (uint8_t)(s[D3DSAMP_MAXANISOTROPY] < 1 ? 1 : s[D3DSAMP_MAXANISOTROPY] > 16 ? 16 : s[D3DSAMP_MAXANISOTROPY]) : 1;
        sm.u = address(s[D3DSAMP_ADDRESSU]); sm.v = address(s[D3DSAMP_ADDRESSV]); sm.w = address(s[D3DSAMP_ADDRESSW]);
        DWORD bc = s[D3DSAMP_BORDERCOLOR]; sm.border = (bc >> 24) == 0 ? 0 : (bc & 0xFFFFFF) ? 2 : 1;
        sm.srgb = s[D3DSAMP_SRGBTEXTURE] != 0; sm.lod_bias = as_float(s[D3DSAMP_MIPMAPLODBIAS]); sm.max_level = (float)s[D3DSAMP_MAXMIPLEVEL];
        const Fmt *fi = fmt_of(f);
        sm.dref = fi && fi->depth == 1;   // D24S8/D16 sampled = hardware shadow compare; INTZ = raw depth
        if (i < 16) mtlr_set_texture(SM3_STAGE_PIXEL, i, t, &sm); else mtlr_set_texture(SM3_STAGE_VERTEX, i - 16, t, &sm);
    }
    // shaders
    uint32_t layout = decl ? decl->layout : ffp_layout;
    if (!vs && !ps) {
        if (!ffp_vs) { auto a = ffp_vs_tokens(), p = ffp_ps_tokens(); ffp_vs = mtlr_shader_add(a.data(), (uint32_t)a.size()); ffp_ps = mtlr_shader_add(p.data(), (uint32_t)p.size()); }
        float c[4] = {vp.Width ? 2.f / vp.Width : 0, vp.Height ? -2.f / vp.Height : 0, -1, 1};
        mtlr_set_consts(SM3_STAGE_VERTEX, 255, c, 1);
        mtlr_set_shaders(ffp_vs, ffp_ps, layout);
        *ffp = true;
    } else if (!vs || !ps) {
        static int n; if (n++ < 5) rt_log("[d3d9-mtl] draw with only a %s shader: skipped", vs ? "vertex" : "pixel");
        return 0;
    } else mtlr_set_shaders(vs->hash, ps->hash, layout);
    // vertex streams and instancing
    int inst = 1;
    if (streams[0].freq & D3DSTREAMSOURCE_INDEXEDDATA) inst = (int)(streams[0].freq & 0x3FFFFFFF);
    uint64_t seq = mtlr_seq_now();
    for (int i = 0; i < 16; i++) {
        Stream &st = streams[i];
        if (!st.vb) continue;
        uint32_t rate = (st.freq & D3DSTREAMSOURCE_INSTANCEDATA) ? (st.freq & 0x3FFFFFFF) : 0;
        mtlr_set_stream(i, st.vb->addr + st.off, st.stride, rate);
        st.vb->last_use = seq;
    }
    return inst < 1 ? 1 : inst;
}
void MDevice::ffp_end() { mtlr_set_consts(SM3_STAGE_VERTEX, 255, vconst[255], 1); }

int prim_map(D3DPRIMITIVETYPE t) { switch (t) { case D3DPT_POINTLIST: return 0; case D3DPT_LINELIST: return 1; case D3DPT_LINESTRIP: return 2;
                                                case D3DPT_TRIANGLELIST: return 3; case D3DPT_TRIANGLESTRIP: return 4; default: return 3; } }
UINT vertex_count(D3DPRIMITIVETYPE t, UINT prims) {
    switch (t) { case D3DPT_POINTLIST: return prims; case D3DPT_LINELIST: return prims * 2; case D3DPT_LINESTRIP: return prims + 1;
                 case D3DPT_TRIANGLELIST: return prims * 3; case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return prims + 2; default: return 0; }
}
// triangle fans become indexed triangle lists (indices into the fan's own vertices or index list)
uint32_t fan_indices(UINT prims, const void *src, int src_bytes, uint32_t first) {
    std::vector<uint32_t> idx(prims * 3);
    auto at = [&](UINT k) -> uint32_t { if (!src) return first + k; return src_bytes == 2 ? ((const uint16_t *)src)[k] : ((const uint32_t *)src)[k]; };
    for (UINT k = 0; k < prims; k++) { idx[3 * k] = at(0); idx[3 * k + 1] = at(k + 1); idx[3 * k + 2] = at(k + 2); }
    return g_ring.put(idx.data(), (uint32_t)idx.size() * 4);
}

HRESULT MDevice::DrawPrimitive(D3DPRIMITIVETYPE t, UINT start, UINT prims) {
    bool ffp; int inst = prepare(t, &ffp); if (!inst || !prims) return S_OK;
    if (mfx.scene_draw) mfx_object(start, prims, 0x7fffffff);
    if (t == D3DPT_TRIANGLEFAN) { mtlr_set_indices(fan_indices(prims, nullptr, 0, start), 4); mtlr_draw_indexed(3, 0, prims * 3, 0, (uint32_t)inst); }
    else mtlr_draw(prim_map(t), start, vertex_count(t, prims), (uint32_t)inst);
    if (ffp) ffp_end();
    return S_OK;
}
HRESULT MDevice::DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT base, UINT, UINT, UINT start, UINT prims) {
    if (!ib) return D3DERR_INVALIDCALL;
    bool ffp; int inst = prepare(t, &ffp); if (!inst || !prims) return S_OK;
    if (mfx.scene_draw) mfx_object(start, prims, base);
    int isz = ib->desc.Format == D3DFMT_INDEX32 ? 4 : 2;
    ib->last_use = mtlr_seq_now();
    if (t == D3DPT_TRIANGLEFAN) { mtlr_set_indices(fan_indices(prims, G2H(ib->addr + start * isz), isz, 0), 4); mtlr_draw_indexed(3, 0, prims * 3, base, (uint32_t)inst); }
    else { mtlr_set_indices(ib->addr, isz); mtlr_draw_indexed(prim_map(t), start, vertex_count(t, prims), base, (uint32_t)inst); }
    if (ffp) ffp_end();
    return S_OK;
}
HRESULT MDevice::DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT prims, const void *data, UINT stride) {
    if (!data || !stride) return D3DERR_INVALIDCALL;
    UINT n = vertex_count(t, prims);
    set_ref(streams[0].vb, (MVB *)nullptr); streams[0].off = 0;   // D3D9: a UP draw leaves stream 0 unbound
    bool ffp; int inst = prepare(t, &ffp); if (!inst || !n) return S_OK;
    // a game may adjust a copy of the vertices of particular draws (e.g. keep a 16:9 movie at its shape on other
    // aspect ratios): rt_game_draw_up returns nonzero when it changed them
    std::vector<uint8_t> adj;
    if (rt_game_draw_up && vs && ps) {
        note_tex0();
        adj.assign((const uint8_t *)data, (const uint8_t *)data + (size_t)n * stride);
        if (rt_game_draw_up(vs->hash, ps->hash, adj.data(), n, stride)) data = adj.data();
    }
    uint32_t a = g_ring.put(data, n * stride); if (!a) return S_OK;
    mtlr_set_stream(0, a, stride, 0);
    if (t == D3DPT_TRIANGLEFAN) { mtlr_set_indices(fan_indices(prims, nullptr, 0, 0), 4); mtlr_draw_indexed(3, 0, prims * 3, 0, 1); }
    else mtlr_draw(prim_map(t), 0, n, 1);
    if (ffp) ffp_end();
    return S_OK;
}
HRESULT MDevice::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT minv, UINT nv, UINT prims, const void *idx, D3DFORMAT ifmt, const void *data, UINT stride) {
    if (!data || !idx || !stride) return D3DERR_INVALIDCALL;
    UINT n = vertex_count(t, prims); int isz = ifmt == D3DFMT_INDEX32 ? 4 : 2;
    set_ref(streams[0].vb, (MVB *)nullptr); set_ref(ib, (MIB *)nullptr);   // D3D9 unbinds both
    bool ffp; int inst = prepare(t, &ffp); if (!inst || !n) return S_OK;
    std::vector<uint8_t> adj;   // the game may adjust a copy of the vertices (rt_game_draw_up, see DrawPrimitiveUP)
    if (rt_game_draw_up && vs && ps) {
        note_tex0();
        adj.assign((const uint8_t *)data, (const uint8_t *)data + (size_t)(minv + nv) * stride);
        if (rt_game_draw_up(vs->hash, ps->hash, adj.data() + (size_t)minv * stride, nv, stride)) data = adj.data();
    }
    uint32_t va = g_ring.put(data, (minv + nv) * stride); if (!va) return S_OK;
    mtlr_set_stream(0, va, stride, 0);
    if (t == D3DPT_TRIANGLEFAN) { mtlr_set_indices(fan_indices(prims, idx, isz, 0), 4); mtlr_draw_indexed(3, 0, prims * 3, 0, 1); }
    else { uint32_t ia = g_ring.put(idx, n * isz); if (!ia) return S_OK; mtlr_set_indices(ia, isz); mtlr_draw_indexed(prim_map(t), 0, n, 0, 1); }
    if (ffp) ffp_end();
    return S_OK;
}

struct MSwapChain : Unk<Stub_IDirect3DSwapChain9Ex> {
    MDevice *dev; D3DPRESENT_PARAMETERS pp = {}; MSurface *bb = nullptr; bool primary = false;
    ~MSwapChain() { if (bb) bb->Release(); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **d) override { if (!d) return D3DERR_INVALIDCALL; *d = dev; dev->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Present(const RECT *a, const RECT *b, HWND w, const RGNDATA *r, DWORD) override { return primary ? dev->Present(a, b, w, r) : S_OK; }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9 *) override { return D3DERR_INVALIDCALL; }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **out) override {
        MSurface *s = primary ? dev->backbuf : bb; if (!out || !s) return D3DERR_INVALIDCALL; s->AddRef(); *out = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS *s) override { return dev->GetRasterStatus(0, s); }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE *m) override { return dev->GetDisplayMode(0, m); }
    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS *p) override { if (!p) return D3DERR_INVALIDCALL; *p = primary ? dev->pp : pp; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *n) override { if (n) *n = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPresentStats(D3DPRESENTSTATS *s) override { if (s) memset(s, 0, sizeof *s); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *r) override { return dev->GetDisplayModeEx(0, m, r); }
};

MDevice::MDevice() { init_states(); }
MDevice::~MDevice() {
    for (auto &t : tex) if (t) t->Release();
    for (auto &s : streams) if (s.vb) s.vb->Release();
    for (auto &r : rt) if (r) r->Release();
    if (ds) ds->Release(); if (ib) ib->Release(); if (vs) vs->Release(); if (ps) ps->Release(); if (decl) decl->Release();
    if (backbuf) backbuf->Release(); if (auto_ds) auto_ds->Release(); if (swap) swap->Release();
}
void MDevice::init_states() {
    // D3D9 defaults
    rs[D3DRS_ZENABLE] = D3DZB_TRUE; rs[D3DRS_FILLMODE] = D3DFILL_SOLID; rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRS_ZWRITEENABLE] = TRUE; rs[D3DRS_SRCBLEND] = D3DBLEND_ONE; rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    rs[D3DRS_CULLMODE] = D3DCULL_CCW; rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL; rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_CCW_STENCILFAIL] = rs[D3DRS_CCW_STENCILZFAIL] = rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    rs[D3DRS_COLORWRITEENABLE] = rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 0xF;
    rs[D3DRS_BLENDOP] = rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD; rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE; rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFF;
    for (int i = 0; i < 20; i++) {
        ss[i][D3DSAMP_ADDRESSU] = ss[i][D3DSAMP_ADDRESSV] = ss[i][D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        ss[i][D3DSAMP_MAGFILTER] = ss[i][D3DSAMP_MINFILTER] = D3DTEXF_POINT; ss[i][D3DSAMP_MIPFILTER] = D3DTEXF_NONE; ss[i][D3DSAMP_MAXANISOTROPY] = 1;
    }
    for (auto &s : streams) s.freq = 1;
}
void MDevice::set_window() {
    uint32_t h = (uint32_t)(uintptr_t)(pp.hDeviceWindow ? pp.hDeviceWindow : hwnd);
    int w = (int)pp.BackBufferWidth, ht = (int)pp.BackBufferHeight;
    if (!w || !ht) { rt_window_size(h, &w, &ht); pp.BackBufferWidth = (UINT)w; pp.BackBufferHeight = (UINT)ht; }
    if (pp.BackBufferFormat == D3DFMT_UNKNOWN) pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    if (!pp.BackBufferCount) pp.BackBufferCount = 1;
    mtlr_set_window(h, w, ht);
    if (!backbuf) { backbuf = new MSurface(); backbuf->dev = this; }
    backbuf->tex = mtlr_backbuffer(); backbuf->owns = false;
    D3DSURFACE_DESC &d = backbuf->desc; d.Format = pp.BackBufferFormat; d.Type = D3DRTYPE_SURFACE; d.Usage = D3DUSAGE_RENDERTARGET;
    d.Pool = D3DPOOL_DEFAULT; d.Width = (UINT)w; d.Height = (UINT)ht;
    set_ref(rt[0], backbuf);
    vp = {0, 0, (DWORD)w, (DWORD)ht, 0, 1}; scissor = {0, 0, w, ht};
    if (auto_ds) { auto_ds->Release(); auto_ds = nullptr; }
    if (pp.EnableAutoDepthStencil) auto_ds = new_surface((UINT)w, (UINT)ht, pp.AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT);
    set_ref(ds, auto_ds);
    rt_log("[d3d9-mtl] back buffer %dx%d on window %08x%s", w, ht, h, auto_ds ? " + auto depth" : "");
}
HRESULT MDevice::ResetEx(D3DPRESENT_PARAMETERS *p, D3DDISPLAYMODEEX *) {
    if (!p) return D3DERR_INVALIDCALL;
    mtlr_wait_idle();
    pp = *p; set_window(); *p = pp;
    rt_log("[d3d9-mtl] Reset: %ux%u", pp.BackBufferWidth, pp.BackBufferHeight);
    rt_d3d9_reset_done();
    return S_OK;
}
HRESULT MDevice::CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *p, IDirect3DSwapChain9 **out) {
    if (!p || !out) return D3DERR_INVALIDCALL;
    MSwapChain *s = new MSwapChain(); s->dev = this; s->pp = *p;
    if (!s->pp.BackBufferWidth) s->pp.BackBufferWidth = 1;
    if (!s->pp.BackBufferHeight) s->pp.BackBufferHeight = 1;
    if (s->pp.BackBufferFormat == D3DFMT_UNKNOWN) s->pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    s->bb = new_surface(s->pp.BackBufferWidth, s->pp.BackBufferHeight, s->pp.BackBufferFormat, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT);
    *p = s->pp; *out = s; return S_OK;
}
HRESULT MDevice::GetSwapChain(UINT i, IDirect3DSwapChain9 **out) {
    if (i || !out) return D3DERR_INVALIDCALL;
    if (!swap) { swap = new MSwapChain(); swap->dev = this; swap->primary = true; }
    swap->AddRef(); *out = swap; return S_OK;
}
HRESULT MDevice::GetDeviceCaps(D3DCAPS9 *c) {
    if (!c) return D3DERR_INVALIDCALL;
    memset(c, 0, sizeof *c);
    c->DeviceType = D3DDEVTYPE_HAL; c->AdapterOrdinal = 0;
    c->Caps2 = D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_CANMANAGERESOURCE;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY |
                 D3DDEVCAPS_TEXTURESYSTEMMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP |
                 D3DDEVCAPS_TEXTURENONLOCALVIDMEM | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT |
                 D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_COLORWRITEENABLE |
                           D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP |
                           D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_FOGANDSPECULARALPHA |
                           D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING | D3DPMISCCAPS_FOGVERTEXCLAMPED;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_MIPMAPLODBIAS |
                    D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_COLORPERSPECTIVE | D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS |
                    D3DPRASTERCAPS_DEPTHBIAS | D3DPRASTERCAPS_MULTISAMPLE_TOGGLE | D3DPRASTERCAPS_ANISOTROPY;
    c->ZCmpCaps = c->AlphaCmpCaps = 0xFF;
    c->SrcBlendCaps = c->DestBlendCaps = 0x3FFF;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPCUBEMAP |
                     D3DPTEXTURECAPS_PROJECTED;
    c->TextureFilterCaps = c->CubeTextureFilterCaps = c->VertexTextureFilterCaps = 0x03030700 | D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MAGFANISOTROPIC;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->TextureAddressCaps = c->VolumeTextureAddressCaps = 0x3F;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP;
    c->MaxTextureWidth = c->MaxTextureHeight = 16384; c->MaxVolumeExtent = 2048; c->MaxTextureRepeat = 8192; c->MaxTextureAspectRatio = 16384;
    c->MaxAnisotropy = 16; c->MaxVertexW = 1e10f; c->GuardBandLeft = c->GuardBandTop = -32768; c->GuardBandRight = c->GuardBandBottom = 32768;
    c->StencilCaps = 0x1FF; c->FVFCaps = 8; c->TextureOpCaps = 0x03FFFFFF; c->MaxTextureBlendStages = 8; c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER;
    c->MaxActiveLights = 8; c->MaxUserClipPlanes = 6; c->MaxVertexBlendMatrices = 4; c->MaxVertexBlendMatrixIndex = 0;
    c->MaxPointSize = 256; c->MaxPrimitiveCount = 0x7FFFFFFF; c->MaxVertexIndex = 0x7FFFFFFF; c->MaxStreams = 16; c->MaxStreamStride = 508;
    c->VertexShaderVersion = D3DVS_VERSION(3, 0); c->MaxVertexShaderConst = 256;
    c->PixelShaderVersion = D3DPS_VERSION(3, 0); c->PixelShader1xMaxValue = 65504;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES;
    c->MaxNpatchTessellationLevel = 1; c->MasterAdapterOrdinal = 0; c->AdapterOrdinalInGroup = 0; c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = 0x3FF; c->NumSimultaneousRTs = 4;
    c->VS20Caps.Caps = 1; c->VS20Caps.DynamicFlowControlDepth = 24; c->VS20Caps.NumTemps = 32; c->VS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.Caps = 0x1F; c->PS20Caps.DynamicFlowControlDepth = 24; c->PS20Caps.NumTemps = 32; c->PS20Caps.StaticFlowControlDepth = 4; c->PS20Caps.NumInstructionSlots = 512;
    c->MaxVShaderInstructionsExecuted = c->MaxPShaderInstructionsExecuted = 0xFFFFFFFF;
    c->MaxVertexShader30InstructionSlots = c->MaxPixelShader30InstructionSlots = 32768;
    return S_OK;
}

// ---------------- the adapter ----------------
bool format_ok(D3DFORMAT f, DWORD usage, D3DRESOURCETYPE rtype) {
    const Fmt *x = fmt_of(f);
    if (!x) return false;
    if ((usage & D3DUSAGE_RENDERTARGET) && (!x->rt || x->depth)) return false;
    if ((usage & D3DUSAGE_DEPTHSTENCIL) && !x->depth) return false;
    if (rtype == D3DRTYPE_VOLUMETEXTURE) return false;
    return true;
}
struct MD3D9 : Unk<Stub_IDirect3D9Ex> {
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD, D3DADAPTER_IDENTIFIER9 *id) override {
        if (a || !id) return D3DERR_INVALIDCALL;
        memset(id, 0, sizeof *id);
        strcpy(id->Driver, "d3d9_mtl"); strcpy(id->Description, "Apple GPU (Metal)"); strcpy(id->DeviceName, "\\\\.\\DISPLAY1");
        id->VendorId = 0x106B; id->DeviceId = 0x0001; return S_OK;
    }
    void modes(std::vector<std::pair<UINT, UINT>> &m) {
        int w, h; rt_cocoa_screen_size(&w, &h);
        const UINT L[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}};
        for (auto &x : L) if ((int)x[0] <= w && (int)x[1] <= h) m.push_back({x[0], x[1]});
        if (m.empty() || m.back().first != (UINT)w || m.back().second != (UINT)h) m.push_back({(UINT)w, (UINT)h});
    }
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT f) override { if (a || (f != D3DFMT_X8R8G8B8 && f != D3DFMT_A8R8G8B8)) return 0; std::vector<std::pair<UINT, UINT>> m; modes(m); return (UINT)m.size(); }
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT f, UINT i, D3DDISPLAYMODE *out) override {
        std::vector<std::pair<UINT, UINT>> m; modes(m);
        if (a || !out || i >= m.size()) return D3DERR_INVALIDCALL;
        out->Width = m[i].first; out->Height = m[i].second; out->RefreshRate = 60; out->Format = f; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE *m) override {
        if (a || !m) return D3DERR_INVALIDCALL; int w, h; rt_cocoa_screen_size(&w, &h);
        m->Width = (UINT)w; m->Height = (UINT)h; m->RefreshRate = 60; m->Format = D3DFMT_X8R8G8B8; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT, D3DDEVTYPE, D3DFORMAT, DWORD usage, D3DRESOURCETYPE rtype, D3DFORMAT f) override { return format_ok(f, usage, rtype) ? S_OK : D3DERR_NOTAVAILABLE; }
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE t, DWORD *q) override {
        if (q) *q = 1; return t == D3DMULTISAMPLE_NONE ? S_OK : D3DERR_NOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT, D3DDEVTYPE, D3DCAPS9 *c) override { MDevice d; return d.GetDeviceCaps(c); }
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return (HMONITOR)1; }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT a, D3DDEVTYPE t, HWND w, DWORD f, D3DPRESENT_PARAMETERS *p, IDirect3DDevice9 **out) override {
        return CreateDeviceEx(a, t, w, f, p, nullptr, (IDirect3DDevice9Ex **)out);
    }
    UINT STDMETHODCALLTYPE GetAdapterModeCountEx(UINT a, const D3DDISPLAYMODEFILTER *) override { return GetAdapterModeCount(a, D3DFMT_X8R8G8B8); }
    HRESULT STDMETHODCALLTYPE EnumAdapterModesEx(UINT a, const D3DDISPLAYMODEFILTER *, UINT i, D3DDISPLAYMODEEX *m) override {
        D3DDISPLAYMODE d; HRESULT r = EnumAdapterModes(a, D3DFMT_X8R8G8B8, i, &d); if (FAILED(r) || !m) return r;
        m->Size = sizeof *m; m->Width = d.Width; m->Height = d.Height; m->RefreshRate = 60; m->Format = d.Format; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayModeEx(UINT a, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *r) override {
        D3DDISPLAYMODE d; HRESULT h = GetAdapterDisplayMode(a, &d); if (FAILED(h)) return h;
        if (m) { m->Size = sizeof *m; m->Width = d.Width; m->Height = d.Height; m->RefreshRate = 60; m->Format = d.Format; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE; }
        if (r) *r = D3DDISPLAYROTATION_IDENTITY; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateDeviceEx(UINT, D3DDEVTYPE, HWND w, DWORD f, D3DPRESENT_PARAMETERS *p, D3DDISPLAYMODEEX *, IDirect3DDevice9Ex **out) override {
        if (!p || !out) return D3DERR_INVALIDCALL;
        MDevice *d = new MDevice(); d->d3d = this; AddRef(); d->hwnd = w; d->behavior = f; d->pp = *p;
        d->set_window(); *p = d->pp;
        *out = d; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAdapterLUID(UINT, LUID *l) override { if (l) memset(l, 0, sizeof *l); return S_OK; }
};

}  // namespace

extern "C" IDirect3D9 *d3d9mtl_Direct3DCreate9(UINT) {
    static bool once; if (!once) { once = true; rt_log("[d3d9-mtl] Direct3D 9 on Metal (no DXVK, no Vulkan)"); }
    return new MD3D9();
}
