// Direct3D 9 bridge: the 32-bit guest's d3d9 COM calls -> a 64-bit host implementation of the standard d3d9.h
// interfaces (DXVK native today; any host d3d9 with the same ABI, such as a Metal one, later).
//
// Every guest interface pointer is a com32 object wrapping a host interface pointer. Methods are described by
// signature strings (one character per guest stack argument) and forwarded by one generic routine; the few that
// can't be described that way (locks, float arguments, structs whose layout differs between 32 and 64 bits) are
// written out. Locked memory lives outside the guest's 4 GiB window, so locks go through guest staging memory that
// is copied in at Lock and back at Unlock.
//
// Signature characters:
//   u  32-bit value          i  signed 32-bit value (sign-extended)
//   p  pointer to data (the host reads/writes the guest window directly)
//   I  interface in (guest wrapper -> host pointer)
//   O? interface out (guest IFoo** <- wrapped host pointer); ? = class letter, see class_for()
//   W  HWND (opaque: the guest's handle is the host WSI's window id)
//   n  ignored pointer (pSharedHandle, RGNDATA*): passed as NULL
//   P  D3DPRESENT_PARAMETERS* (converted both ways)
#include <windows.h>
#include <d3d9.h>
#include <dlfcn.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "native/wsi/native_host.h"
extern "C" {
#include "com32.h"
}

// ---------------- wrappers ----------------
namespace {

struct LockRec { uint32_t staging; void *host; uint32_t off, size, pitch, rows, rowbytes, slice, slices; bool readonly; uint32_t level; };

struct Wrap {
    ComObj base;
    IUnknown *host;
    char cls;
    // buffers: size and usage (for staging), textures: format
    uint32_t size = 0, usage = 0;
    uint32_t staging = 0;                 // persistent staging for vertex/index buffers
    std::vector<LockRec> locks;
};

std::mutex g_mu;
std::unordered_map<void *, Wrap *> g_wraps;   // host object -> wrapper (object identity across Get* calls)

const ComClass *class_for(char k);

Wrap *unwrap_w(uint32_t g) { return g ? reinterpret_cast<Wrap *>(com_host(g)) : nullptr; }
void *unwrap(uint32_t g) {
    if (!g) return nullptr;
    Wrap *w = unwrap_w(g);
    if (!w) { rt_log("[d3d9] guest passed an object that isn't ours: 0x%x", g); return nullptr; }
    return w->host;
}

uint32_t buffer_info(Wrap *w);

// wrap a host interface (already AddRef'd by the host call that returned it)
uint32_t wrap(void *host, char k) {
    if (!host) return 0;
    std::lock_guard<std::mutex> l(g_mu);
    if (k == 'b' || k == 'r') {   // base texture / resource: pick the interface from the resource type
        auto *r = static_cast<IDirect3DResource9 *>(host);
        switch (r->GetType()) {
        case D3DRTYPE_TEXTURE: k = 'T'; break;
        case D3DRTYPE_CUBETEXTURE: k = 'C'; break;
        case D3DRTYPE_VOLUMETEXTURE: k = 'V'; break;
        case D3DRTYPE_SURFACE: k = 'S'; break;
        case D3DRTYPE_VERTEXBUFFER: k = 'B'; break;
        case D3DRTYPE_INDEXBUFFER: k = 'X'; break;
        case D3DRTYPE_VOLUME: k = 'v'; break;
        default: k = 'T'; break;
        }
    }
    auto it = g_wraps.find(host);
    if (it != g_wraps.end()) {
        // Same object: the host counted a new reference and the wrapper forwards AddRef/Release. A wrapper of another
        // interface type is stale: DXVK's texture subresources (surfaces, volumes) never report 0 on Release, so their
        // wrappers outlive them, and a new object of another type can land at the same address.
        if (it->second->cls == k) return it->second->base.guest;
        g_wraps.erase(it);
    }
    Wrap *w = new Wrap();
    w->host = static_cast<IUnknown *>(host);
    w->cls = k;
    uint32_t g = com_wrap(&w->base, class_for(k));
    g_wraps[host] = w;
    if (k == 'B' || k == 'X') buffer_info(w);
    return g;
}

void forget(Wrap *w) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_wraps.erase(w->host);
    }
    if (w->staging) gfree(w->staging);
    com_unwrap_free(&w->base);
    delete w;
}

// ---- generic forwarder ----
typedef uintptr_t U;
typedef uint32_t (*Fn12)(void *, U, U, U, U, U, U, U, U, U, U, U, U);

void *vfn(IUnknown *o, int idx) { return (*reinterpret_cast<void ***>(o))[idx]; }

struct HostPP { D3DPRESENT_PARAMETERS pp; };
extern "C" void rt_cocoa_screen_size(int *w, int *h);
extern "C" void rt_cocoa_screen_pixels(int *w, int *h);
extern "C" int rt_resolution_override(int *w, int *h);
extern "C" void rt_game_backbuffer_size(int w, int h) __attribute__((weak));

void pp_in(uint32_t g, D3DPRESENT_PARAMETERS *h) {
    h->BackBufferWidth = rd32(g + 0); h->BackBufferHeight = rd32(g + 4); h->BackBufferFormat = (D3DFORMAT)rd32(g + 8);
    h->BackBufferCount = rd32(g + 12); h->MultiSampleType = (D3DMULTISAMPLE_TYPE)rd32(g + 16); h->MultiSampleQuality = rd32(g + 20);
    h->SwapEffect = (D3DSWAPEFFECT)rd32(g + 24); h->hDeviceWindow = (HWND)(uintptr_t)rd32(g + 28); h->Windowed = (BOOL)rd32(g + 32);
    h->EnableAutoDepthStencil = (BOOL)rd32(g + 36); h->AutoDepthStencilFormat = (D3DFORMAT)rd32(g + 40); h->Flags = rd32(g + 44);
    h->FullScreen_RefreshRateInHz = rd32(g + 48); h->PresentationInterval = rd32(g + 52);
    // resolution: RT_RESOLUTION=<w>x<h> if given; else windowed: what the game asks for; fullscreen: the display's
    // own pixel size and shape (no 16:9 letterbox)
    int rw, rh;
    if (rt_resolution_override(&rw, &rh)) { if (h->BackBufferWidth > 2) { h->BackBufferWidth = (uint32_t)rw; h->BackBufferHeight = (uint32_t)rh; } }
    else if (!h->Windowed) {
        int sw = 0, sh = 0; rt_cocoa_screen_pixels(&sw, &sh);
        if (sw > 0 && sh > 0) { h->BackBufferWidth = (uint32_t)sw; h->BackBufferHeight = (uint32_t)sh; }
    }
    rt_log("[d3d9] present %ux%u windowed=%d autodepth=%d", h->BackBufferWidth, h->BackBufferHeight, h->Windowed, h->EnableAutoDepthStencil);
    // games that hard-code 16:9 can follow the real back-buffer shape (a game provides rt_game_backbuffer_size)
    if (rt_game_backbuffer_size && h->BackBufferWidth > 2 && h->BackBufferHeight > 2) rt_game_backbuffer_size((int)h->BackBufferWidth, (int)h->BackBufferHeight);
}
void pp_out(const D3DPRESENT_PARAMETERS *h, uint32_t g) {
    wr32(g + 0, h->BackBufferWidth); wr32(g + 4, h->BackBufferHeight); wr32(g + 8, (uint32_t)h->BackBufferFormat);
    wr32(g + 12, h->BackBufferCount); wr32(g + 16, (uint32_t)h->MultiSampleType); wr32(g + 20, h->MultiSampleQuality);
    wr32(g + 24, (uint32_t)h->SwapEffect); wr32(g + 28, (uint32_t)(uintptr_t)h->hDeviceWindow); wr32(g + 32, (uint32_t)h->Windowed);
    wr32(g + 36, (uint32_t)h->EnableAutoDepthStencil); wr32(g + 40, (uint32_t)h->AutoDepthStencilFormat); wr32(g + 44, h->Flags);
    wr32(g + 48, h->FullScreen_RefreshRateInHz); wr32(g + 52, h->PresentationInterval);
}

int g_trace = -1;

// ---- one-frame capture (RT_CAPTURE_DIR=<dir>): create <dir>/capture to grab the next frame ----
// Every render target is read back just before the game switches away from it, plus the back buffer at Present,
// as <dir>/NNN_<tag>_<w>x<h>_f<D3DFORMAT>.raw (16-byte header: width, height, format, pitch; then the rows).
// The frame's calls are logged with their arguments, shaders by the same FNV hash RT_DUMP_SHADERS uses.
int g_cap = 0, g_cap_seq = 0, g_cap_calls = 0;     // g_cap: 0 idle, 1 capturing the current frame
IDirect3DDevice9 *g_cap_dev = nullptr;
const char *cap_dir() { static const char *d = getenv("RT_CAPTURE_DIR"); return d; }
uint32_t fnv_bytes(const void *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 16777619u;
    return h;
}
void cap_dump(IDirect3DSurface9 *s, const char *tag) {
    if (!s || !g_cap_dev || g_cap_seq >= 64) return;
    D3DSURFACE_DESC d; if (FAILED(s->GetDesc(&d))) return;
    IDirect3DSurface9 *sys = nullptr;
    HRESULT hr = g_cap_dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    if (FAILED(hr) || !sys) { rt_log("[cap] %s: no sysmem surface fmt=%u (0x%x)", tag, d.Format, (uint32_t)hr); return; }
    hr = g_cap_dev->GetRenderTargetData(s, sys);
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(hr) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        char f[1300]; snprintf(f, sizeof f, "%s/%03d_%s_%ux%u_f%u.raw", cap_dir(), g_cap_seq++, tag, d.Width, d.Height, d.Format);
        if (FILE *o = fopen(f, "wb")) {
            uint32_t hdr[4] = {d.Width, d.Height, (uint32_t)d.Format, (uint32_t)lr.Pitch};
            fwrite(hdr, 4, 4, o); fwrite(lr.pBits, 1, (size_t)lr.Pitch * d.Height, o); fclose(o);
            rt_log("[cap] wrote %s (call %d)", f, g_cap_calls);
        }
        sys->UnlockRect();
    } else rt_log("[cap] %s: GetRenderTargetData failed 0x%x fmt=%u", tag, (uint32_t)hr, d.Format);
    sys->Release();
}
uint32_t shader_hash(IUnknown *sh, bool pixel) {   // same hash as dump_shader: the bytecode through the end token
    if (!sh) return 0;
    UINT n = 0;
    if (pixel) ((IDirect3DPixelShader9 *)sh)->GetFunction(nullptr, &n); else ((IDirect3DVertexShader9 *)sh)->GetFunction(nullptr, &n);
    if (!n) return 0;
    std::vector<uint8_t> b(n);
    if (pixel) ((IDirect3DPixelShader9 *)sh)->GetFunction(b.data(), &n); else ((IDirect3DVertexShader9 *)sh)->GetFunction(b.data(), &n);
    return fnv_bytes(b.data(), n);
}
// called with every forwarded device/swapchain method before it runs
void cap_pre(Wrap *w, CPU *c, const ComMethod *m) {
    bool present = !strcmp(m->name, "Present") || !strcmp(m->name, "PresentEx");
    if (w->cls == 'd') g_cap_dev = (IDirect3DDevice9 *)w->host;
    if (!cap_dir()) return;
    if (g_cap == 1) {
        g_cap_calls++;
        if (!strcmp(m->name, "SetRenderTarget") && g_cap_dev) {
            IDirect3DSurface9 *cur = nullptr;
            if (SUCCEEDED(g_cap_dev->GetRenderTarget(M(1), &cur)) && cur) {
                if (!M(2) || unwrap(M(2)) != (void *)cur) { char t[32]; snprintf(t, sizeof t, "rt%u", M(1)); cap_dump(cur, t); }
                cur->Release();
            }
        }
        char extra[160] = "";
        if ((!strcmp(m->name, "SetPixelShader") || !strcmp(m->name, "SetVertexShader")) && M(1))
            snprintf(extra, sizeof extra, " hash=%08x", shader_hash((IUnknown *)unwrap(M(1)), m->name[3] == 'P'));
        else if (!strcmp(m->name, "SetTexture") && M(2)) {
            Wrap *tw = unwrap_w(M(2));
            if (tw && tw->cls == 'T') { D3DSURFACE_DESC d; ((IDirect3DTexture9 *)tw->host)->GetLevelDesc(0, &d); snprintf(extra, sizeof extra, " tex %ux%u fmt=%u usage=0x%x", d.Width, d.Height, d.Format, d.Usage); }
            else if (tw) snprintf(extra, sizeof extra, " cls=%c", tw->cls);
        } else if ((!strcmp(m->name, "SetPixelShaderConstantF") || !strcmp(m->name, "SetVertexShaderConstantF")) && M(2)) {
            const float *f = (const float *)gp(M(2)); int k = 0;
            for (uint32_t i = 0; i < M(3) && i < 6 && k < 150; i++) k += snprintf(extra + k, sizeof extra - k, " [%g %g %g %g]", f[4*i], f[4*i+1], f[4*i+2], f[4*i+3]);
        }
        rt_log("[cap] %s %x %x %x %x %x %x%s", m->name, M(1), M(2), M(3), M(4), M(5), M(6), extra);
        if (present && g_cap_dev) {
            IDirect3DSurface9 *bb = nullptr;
            if (SUCCEEDED(g_cap_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) { cap_dump(bb, "backbuffer"); bb->Release(); }
            g_cap = 0; rt_log("[cap] frame done: %d calls, %d images", g_cap_calls, g_cap_seq);
        }
        return;
    }
    if (present) {
        char f[1300], f2[1300]; snprintf(f, sizeof f, "%s/capture", cap_dir());
        // a frame sequence: <dir>/sequence holding "<frames> <every> <shrink>" captures the back buffer of every
        // <every>-th Present for <frames> captures, shrunk by <shrink> (seq_NNNN.raw, same header), for checking
        // motion and animation speed; each is logged with its time
        static int seq_left, seq_every = 1, seq_shrink = 4, seq_n, seq_count; static double seq_t0;
        snprintf(f2, sizeof f2, "%s/sequence", cap_dir());
        if (!seq_left && access(f2, F_OK) == 0) {
            FILE *q = fopen(f2, "r"); int a = 0, b = 1, c = 4;
            if (q) { if (fscanf(q, "%d %d %d", &a, &b, &c) < 1) a = 0; fclose(q); }
            char f3[1300]; snprintf(f3, sizeof f3, "%s/sequence.done", cap_dir()); rename(f2, f3);
            seq_left = a; seq_every = b > 0 ? b : 1; seq_shrink = c > 0 ? c : 1; seq_n = 0; seq_count = 0;
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); seq_t0 = ts.tv_sec + ts.tv_nsec * 1e-9;
            rt_log("[seq] start: %d frames, every %d, shrink %d", seq_left, seq_every, seq_shrink);
        }
        if (seq_left > 0 && g_cap_dev && (seq_count++ % seq_every) == 0) {
            IDirect3DSurface9 *bb = nullptr;
            if (SUCCEEDED(g_cap_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
                D3DSURFACE_DESC d; bb->GetDesc(&d);
                IDirect3DSurface9 *sys = nullptr;
                if (SUCCEEDED(g_cap_dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys) {
                    D3DLOCKED_RECT lr;
                    if (SUCCEEDED(g_cap_dev->GetRenderTargetData(bb, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                        uint32_t w = d.Width / seq_shrink, h = d.Height / seq_shrink;
                        std::vector<uint32_t> px((size_t)w * h);
                        for (uint32_t y = 0; y < h; y++) {
                            const uint32_t *row = (const uint32_t *)((const uint8_t *)lr.pBits + (size_t)lr.Pitch * y * seq_shrink);
                            for (uint32_t x = 0; x < w; x++) px[(size_t)y * w + x] = row[x * seq_shrink];
                        }
                        sys->UnlockRect();
                        char p[1300]; snprintf(p, sizeof p, "%s/seq_%04d.raw", cap_dir(), seq_n);
                        if (FILE *o = fopen(p, "wb")) { uint32_t hdr[4] = {w, h, (uint32_t)d.Format, w * 4}; fwrite(hdr, 4, 4, o); fwrite(px.data(), 4, px.size(), o); fclose(o); }
                        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                        rt_log("[seq] %04d t=%.4f", seq_n, ts.tv_sec + ts.tv_nsec * 1e-9 - seq_t0);
                        seq_n++; seq_left--;
                    }
                    sys->Release();
                }
                bb->Release();
            }
            if (!seq_left) rt_log("[seq] done: %d frames", seq_n);
        }
        if (access(f, F_OK) == 0) {
            snprintf(f2, sizeof f2, "%s/capture.done", cap_dir()); rename(f, f2);
            g_cap = 1; g_cap_seq = 0; g_cap_calls = 0; rt_log("[cap] capturing the next frame");
        }
    }
}

// RT_DUMP_SHADERS=1: write every shader's bytecode (up to the end token) to <data dir>/shaders/{vs,ps}_<fnv>.bin
void dump_shader(const char *kind, uint32_t g) {
    static int on = -1;
    if (on < 0) on = getenv("RT_DUMP_SHADERS") != NULL;
    if (!on || !g) return;
    const uint32_t *t = (const uint32_t *)gp(g);
    uint32_t n = 1;
    while (n < (1u << 20) && t[n] != 0x0000FFFFu) {
        uint32_t op = t[n] & 0xFFFF;
        if (op == 0xFFFE) n += 1 + (t[n] >> 16);          // comment
        else n += 1 + ((t[n] >> 24) & 0xF);               // SM2+: instruction length in bits 24-27
    }
    n++;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n * 4; i++) h = (h ^ ((const uint8_t *)t)[i]) * 16777619u;
    char d[1200], f[1300];
    snprintf(d, sizeof d, "%s/shaders", rt_data_dir); mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/%s_%08x.bin", d, kind, h);
    if (FILE *o = fopen(f, "wb")) { fwrite(t, 4, n, o); fclose(o); }
}

uint32_t forward(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    U a[12] = {0};
    void *outs[4] = {0}; uint32_t out_guest[4]; char out_cls[4]; int nout = 0;
    D3DPRESENT_PARAMETERS pps[2]; uint32_t pp_guest[2]; int npp = 0;
    int ai = 0, slot = 1;
    if (m->vidx == 91 || m->vidx == 106) dump_shader(m->vidx == 91 ? "vs" : "ps", M(1));
    if (w->cls == 'd' || w->cls == 'W') cap_pre(w, c, m);
    else if (g_cap == 1) rt_log("[cap] %c.%s %x %x %x %x", w->cls, m->name, M(1), M(2), M(3), M(4));
    if (!strcmp(m->name, "CreateDepthStencilSurface")) rt_log("[d3d9] CreateDepthStencilSurface %ux%u fmt=%u", M(1), M(2), M(3));
    if (!strcmp(m->name, "SetRenderTarget") && M(2)) { static int n; if (n++ < 10) { Wrap *rw = unwrap_w(M(2)); if (rw && rw->cls == 'S') { D3DSURFACE_DESC sd; ((IDirect3DSurface9 *)rw->host)->GetDesc(&sd); rt_log("[d3d9] SetRenderTarget(%u, 0x%x) %ux%u fmt=%u usage=0x%x", M(1), M(2), sd.Width, sd.Height, sd.Format, sd.Usage); } else rt_log("[d3d9] SetRenderTarget(%u, 0x%x) cls=%c", M(1), M(2), rw ? rw->cls : '?'); } }
    if (!strcmp(m->name, "SetPixelShaderConstantF") && M(2) && M(3) >= 4) { static int n; if (n++ < 12) { const float *f = (const float *)gp(M(2)); rt_log("[d3d9] PS constF reg %u cnt %u: %.3f %.3f %.3f %.3f", M(1), M(3), f[0], f[1], f[2], f[3]); } }
    if (!strcmp(m->name, "SetTexture") && M(2)) {
        Wrap *tw = unwrap_w(M(2));
        if (tw && tw->cls == 'T') {
            D3DSURFACE_DESC d; ((IDirect3DTexture9 *)tw->host)->GetLevelDesc(0, &d);
            uint32_t f = d.Format;
            if (f == 827611204u || f == 894720068u || f == 861165636u) {   // DXT1 / DXT5 / DXT3: the game's material textures
                static int n; if (n++ < 30) rt_log("[d3d9] SetTexture(%u) DXT %ux%u fmt=%u", M(1), d.Width, d.Height, f);
            }
        }
    }
    if (!strcmp(m->name, "SetRenderState") && (M(1) == 7 || M(1) == 14 || M(1) == 15 || M(1) == 22 || M(1) == 23 || M(1) == 24 || M(1) == 27 || M(1) == 137 || M(1) == 139 || M(1) == 179 || M(1) == 195 || M(1) == 168))
        { static int n; if (n++ < 40) rt_log("[d3d9] SetRenderState(%u, 0x%x)", M(1), M(2)); }
    if (!strcmp(m->name, "SetSamplerState") && M(1) < 2) { static int n; if (n++ < 30) rt_log("[d3d9] SetSamplerState(stage %u, type %u, 0x%x)", M(1), M(2), M(3)); }
    if (!strcmp(m->name, "SetDepthStencilSurface") && M(1)) { static int n; if (n++ < 8) { Wrap *dw = unwrap_w(M(1)); if (dw && dw->cls == 'S') { D3DSURFACE_DESC sd; ((IDirect3DSurface9 *)dw->host)->GetDesc(&sd); rt_log("[d3d9] SetDepthStencilSurface(0x%x) %ux%u fmt=%u", M(1), sd.Width, sd.Height, sd.Format); } else rt_log("[d3d9] SetDepthStencilSurface(0x%x) cls=%c", M(1), dw ? dw->cls : '?'); } }
    for (const char *s = m->sig; *s; s++, slot++) {
        uint32_t v = M(slot);
        switch (*s) {
        case 'u': a[ai++] = v; break;
        case 'i': a[ai++] = (U)(intptr_t)(int32_t)v; break;
        case 'p': a[ai++] = (U)gp(v); break;
        case 'I': a[ai++] = (U)unwrap(v); break;
        case 'W': a[ai++] = (U)v; break;
        case 'n': a[ai++] = 0; break;
        case 'P':
            if (v) { pp_in(v, &pps[npp]); pp_guest[npp] = v; a[ai++] = (U)&pps[npp]; npp++; } else a[ai++] = 0;
            break;
        case 'O':
            s++;
            if (v) { out_guest[nout] = v; out_cls[nout] = *s; a[ai++] = (U)&outs[nout]; nout++; }
            else a[ai++] = 0;
            break;
        default: rt_fatal("d3d9 bridge: bad signature %s", m->sig);
        }
    }
    uint32_t r = reinterpret_cast<Fn12>(vfn(w->host, m->vidx))(w->host, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    for (int k = 0; k < nout; k++) wr32(out_guest[k], wrap(outs[k], out_cls[k]));
    // failures are always worth a line (queries' "not ready" S_FALSE and D3DERR_NOTAVAILABLE probes are not failures)
    if ((int32_t)r < 0 && r != 0x8876086Au && strcmp(m->name, "GetData") && strcmp(m->name, "TestCooperativeLevel")) {
        rt_log("[d3d9] %s failed: 0x%08x (args 0x%x 0x%x 0x%x 0x%x)", m->name, r, M(1), M(2), M(3), M(4));
        if (!strcmp(m->name, "SetRenderTarget") && M(2)) {   // say why: which surface, and is it a render target
            static int n; Wrap *rw = unwrap_w(M(2));
            if (n++ < 12 && rw && rw->cls == 'S') { D3DSURFACE_DESC sd; ((IDirect3DSurface9 *)rw->host)->GetDesc(&sd);
                rt_log("[d3d9]   rt index %u surface %ux%u fmt=%u usage=0x%x pool=%u", M(1), sd.Width, sd.Height, sd.Format, sd.Usage, sd.Pool); }
            else if (n < 12) rt_log("[d3d9]   rt index %u surface cls=%c", M(1), rw ? rw->cls : '?');
        }
        for (int k = 0; k < npp; k++) {
            const D3DPRESENT_PARAMETERS &q = pps[k];
            rt_log("[d3d9]   present params: %ux%u fmt %u x%u ms %u swap %u hwnd %p windowed %d depth %d/%u flags 0x%x refresh %u interval 0x%x",
                   q.BackBufferWidth, q.BackBufferHeight, q.BackBufferFormat, q.BackBufferCount, q.MultiSampleType, q.SwapEffect,
                   (void *)q.hDeviceWindow, q.Windowed, q.EnableAutoDepthStencil, q.AutoDepthStencilFormat, q.Flags,
                   q.FullScreen_RefreshRateInHz, q.PresentationInterval);
        }
    }
    for (int k = 0; k < npp; k++) pp_out(&pps[k], pp_guest[k]);
    if (g_trace < 0) g_trace = getenv("RT_D3D9_TRACE") != NULL;
    if (g_trace) rt_log("[d3d9] %s(%s) -> 0x%x", m->name, m->sig, r);
    return r;
}

// ---- IUnknown ----
uint32_t m_AddRef(CPU *c, ComObj *self, const ComMethod *m) { return reinterpret_cast<Wrap *>(self)->host->AddRef(); }
uint32_t m_Release(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    ULONG r = w->host->Release();
    if (r == 0) forget(w);
    return r;
}
char class_for_iid(REFIID iid) {
    if (iid == __uuidof(IDirect3DTexture9)) return 'T';
    if (iid == __uuidof(IDirect3DCubeTexture9)) return 'C';
    if (iid == __uuidof(IDirect3DVolumeTexture9)) return 'V';
    if (iid == __uuidof(IDirect3DBaseTexture9) || iid == __uuidof(IDirect3DResource9)) return 'b';
    if (iid == __uuidof(IDirect3DSurface9)) return 'S';
    if (iid == __uuidof(IDirect3DDevice9)) return 'd';
    if (iid == __uuidof(IDirect3D9)) return '3';
    if (iid == __uuidof(IDirect3DSwapChain9)) return 'W';
    return 0;
}
uint32_t m_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    if (!M(1) || !M(2)) return E_POINTER;
    IID iid; memcpy(&iid, G2H(M(1)), sizeof iid);
    void *out = nullptr;
    HRESULT hr = w->host->QueryInterface(iid, &out);
    if (FAILED(hr)) { wr32(M(2), 0); return (uint32_t)hr; }
    char k = class_for_iid(iid);
    if (!k) {
        if (iid == __uuidof(IUnknown)) k = w->cls;
        else { static_cast<IUnknown *>(out)->Release(); wr32(M(2), 0); return (uint32_t)E_NOINTERFACE; }
    }
    wr32(M(2), wrap(out, k));
    return 0;
}

// ---- specials ----
// IDirect3D9::GetAdapterIdentifier: the 64-bit struct is 4 bytes longer (tail padding after the 8-byte member)
uint32_t m_GetAdapterIdentifier(CPU *c, ComObj *self, const ComMethod *m) {
    auto *d = reinterpret_cast<IDirect3D9 *>(reinterpret_cast<Wrap *>(self)->host);
    D3DADAPTER_IDENTIFIER9 id = {};
    HRESULT hr = d->GetAdapterIdentifier(M(1), M(2), &id);
    if (SUCCEEDED(hr) && M(3)) memcpy(G2H(M(3)), &id, 1100);
    return (uint32_t)hr;
}
uint32_t m_GetAdapterMonitor(CPU *c, ComObj *self, const ComMethod *m) { return 1; }
// IDirect3DDevice9::GetCreationParameters: HWND inside
uint32_t m_GetCreationParameters(CPU *c, ComObj *self, const ComMethod *m) {
    auto *d = reinterpret_cast<IDirect3DDevice9 *>(reinterpret_cast<Wrap *>(self)->host);
    D3DDEVICE_CREATION_PARAMETERS p = {};
    HRESULT hr = d->GetCreationParameters(&p);
    if (SUCCEEDED(hr) && M(1)) { wr32(M(1), p.AdapterOrdinal); wr32(M(1) + 4, (uint32_t)p.DeviceType); wr32(M(1) + 8, (uint32_t)(uintptr_t)p.hFocusWindow); wr32(M(1) + 12, p.BehaviorFlags); }
    return (uint32_t)hr;
}
uint32_t m_GetPresentParameters(CPU *c, ComObj *self, const ComMethod *m) {
    auto *s = reinterpret_cast<IDirect3DSwapChain9 *>(reinterpret_cast<Wrap *>(self)->host);
    D3DPRESENT_PARAMETERS p = {};
    HRESULT hr = s->GetPresentParameters(&p);
    if (SUCCEEDED(hr) && M(1)) pp_out(&p, M(1));
    return (uint32_t)hr;
}
uint32_t m_Clear(CPU *c, ComObj *self, const ComMethod *m) {
    auto *d = reinterpret_cast<IDirect3DDevice9 *>(reinterpret_cast<Wrap *>(self)->host);
    return (uint32_t)d->Clear(M(1), (const D3DRECT *)gp(M(2)), M(3), M(4), MF(5), M(6));
}
uint32_t m_SetNPatchMode(CPU *c, ComObj *self, const ComMethod *m) {
    return (uint32_t)reinterpret_cast<IDirect3DDevice9 *>(reinterpret_cast<Wrap *>(self)->host)->SetNPatchMode(MF(1));
}
uint32_t m_GetNPatchMode(CPU *c, ComObj *self, const ComMethod *m) {
    FPUSH(c, reinterpret_cast<IDirect3DDevice9 *>(reinterpret_cast<Wrap *>(self)->host)->GetNPatchMode());   // float results come back in st0
    return 0;
}
uint32_t m_GetDC(CPU *c, ComObj *self, const ComMethod *m) { return (uint32_t)D3DERR_INVALIDCALL; }
// a 32-bit game can read more than 2 GiB as a negative number: report at most 2 GiB - 4 MiB, like 32-bit drivers do
uint32_t m_GetAvailableTextureMem(CPU *c, ComObj *self, const ComMethod *m) {
    UINT v = reinterpret_cast<IDirect3DDevice9 *>(reinterpret_cast<Wrap *>(self)->host)->GetAvailableTextureMem();
    return v > 0x7FC00000u ? 0x7FC00000u : v;
}

// ---- locks: guest staging memory ----
uint32_t buffer_info(Wrap *w) {
    if (w->cls == 'B') { D3DVERTEXBUFFER_DESC d = {}; static_cast<IDirect3DVertexBuffer9 *>((void *)w->host)->GetDesc(&d); w->size = d.Size; w->usage = d.Usage; }
    else { D3DINDEXBUFFER_DESC d = {}; static_cast<IDirect3DIndexBuffer9 *>((void *)w->host)->GetDesc(&d); w->size = d.Size; w->usage = d.Usage; }
    return w->size;
}
uint32_t m_BufLock(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    uint32_t off = M(1), size = M(2), pp = M(3), flags = M(4);
    if (g_cap == 1) rt_log("[cap] %c.Lock off=%u size=%u flags=0x%x (buffer %u bytes, usage 0x%x)", w->cls, off, size, flags, w->size ? w->size : buffer_info(w), w->usage);
    if (!w->size) buffer_info(w);
    // A dynamic buffer locked with no flags makes the host wait until the GPU is done with it (a full CPU/GPU sync, every
    // frame in Sonic Lost World). The guest staging copy always mirrors the whole buffer, so lock the host with DISCARD
    // instead (fresh memory, no wait) and copy the entire staging buffer at unlock: the contents end up identical.
    // RT_D3D9_NO_DISCARD_PROMOTE=1 turns this off.
    static int no_promote = -1; if (no_promote < 0) no_promote = getenv("RT_D3D9_NO_DISCARD_PROMOTE") != NULL;
    bool promote = !no_promote && w->staging && (w->usage & D3DUSAGE_DYNAMIC) && !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY));
    void *hp = nullptr;
    uint32_t hoff = promote ? 0 : off, hsize = promote ? 0 : size, hflags = promote ? (flags | D3DLOCK_DISCARD) : flags;
    HRESULT hr = w->cls == 'B' ? static_cast<IDirect3DVertexBuffer9 *>((void *)w->host)->Lock(hoff, hsize, &hp, hflags)
                               : static_cast<IDirect3DIndexBuffer9 *>((void *)w->host)->Lock(hoff, hsize, &hp, hflags);
    if (FAILED(hr)) return (uint32_t)hr;
    if (!w->staging) w->staging = gcalloc(w->size ? w->size : 16, 1);   // zeroed, like a fresh host buffer
    if (off > w->size) off = w->size;
    uint32_t n = size ? size : w->size - off;
    if (off + n > w->size) n = w->size - off;
    if (promote) {   // the record covers the whole buffer; the guest still gets its offset into the staging copy
        w->locks.push_back(LockRec{w->staging, hp, 0, w->size, 0, 0, 0, 0, 0, false, 0});
        wr32(pp, w->staging + off);
        return 0;
    }
    // write-only buffers and discards don't need the current contents
    if (!(flags & D3DLOCK_DISCARD) && !(w->usage & D3DUSAGE_WRITEONLY)) memcpy(G2H(w->staging + off), hp, n);
    w->locks.push_back(LockRec{w->staging + off, hp, off, n, 0, 0, 0, 0, 0, (flags & D3DLOCK_READONLY) != 0, 0});
    wr32(pp, w->staging + off);
    return 0;
}
uint32_t m_BufUnlock(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    for (auto &l : w->locks) if (!l.readonly) memcpy(l.host, G2H(l.staging), l.size);
    w->locks.clear();
    return (uint32_t)(w->cls == 'B' ? static_cast<IDirect3DVertexBuffer9 *>((void *)w->host)->Unlock()
                                    : static_cast<IDirect3DIndexBuffer9 *>((void *)w->host)->Unlock());
}

// bytes per row / rows of a rect in a format
void fmt_rows(D3DFORMAT f, uint32_t w, uint32_t h, uint32_t *rowbytes, uint32_t *rows) {
    uint32_t bpp;
    switch ((uint32_t)f) {
    case D3DFMT_DXT1: case MAKEFOURCC('A', 'T', 'I', '1'): *rowbytes = ((w + 3) / 4) * 8; *rows = (h + 3) / 4; return;
    case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: case MAKEFOURCC('A', 'T', 'I', '2'):
        *rowbytes = ((w + 3) / 4) * 16; *rows = (h + 3) / 4; return;
    case D3DFMT_A8: case D3DFMT_L8: case D3DFMT_P8: case D3DFMT_A4L4: bpp = 1; break;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_A8L8: case D3DFMT_V8U8:
    case D3DFMT_L16: case D3DFMT_R16F: case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: case D3DFMT_A8R3G3B2: case D3DFMT_X4R4G4B4: bpp = 2; break;
    case D3DFMT_A16B16G16R16: case D3DFMT_A16B16G16R16F: case D3DFMT_G32R32F: case D3DFMT_Q16W16V16U16: bpp = 8; break;
    case D3DFMT_A32B32G32R32F: bpp = 16; break;
    case D3DFMT_R8G8B8: bpp = 3; break;
    default: bpp = 4; break;
    }
    *rowbytes = w * bpp; *rows = h;
}
// lock a 2D level (texture level, cube face level, or surface) through staging
uint32_t lock2d(Wrap *w, uint32_t level, uint32_t face, uint32_t lr, uint32_t rectp, uint32_t flags) {
    if (g_cap == 1) { D3DSURFACE_DESC dd = {}; if (w->cls == 'T') static_cast<IDirect3DTexture9 *>((void *)w->host)->GetLevelDesc(level, &dd); else if (w->cls == 'S') static_cast<IDirect3DSurface9 *>((void *)w->host)->GetDesc(&dd);
        rt_log("[cap] %c.LockRect level %u %ux%u fmt=%u usage=0x%x pool=%u flags=0x%x", w->cls, level, dd.Width, dd.Height, dd.Format, dd.Usage, dd.Pool, flags); }
    D3DSURFACE_DESC desc = {};
    D3DLOCKED_RECT hl = {};
    RECT *rect = (RECT *)gp(rectp);   // RECT is four LONGs (32-bit) on both sides
    HRESULT hr;
    switch (w->cls) {
    case 'T': { auto *t = static_cast<IDirect3DTexture9 *>((void *)w->host); t->GetLevelDesc(level, &desc); hr = t->LockRect(level, &hl, rect, flags); break; }
    case 'C': { auto *t = static_cast<IDirect3DCubeTexture9 *>((void *)w->host); t->GetLevelDesc(level, &desc); hr = t->LockRect((D3DCUBEMAP_FACES)face, level, &hl, rect, flags); break; }
    default:  { auto *s = static_cast<IDirect3DSurface9 *>((void *)w->host); s->GetDesc(&desc); hr = s->LockRect(&hl, rect, flags); break; }
    }
    if (FAILED(hr)) return (uint32_t)hr;
    uint32_t rw = desc.Width, rh = desc.Height;
    if (rect) { rw = (uint32_t)(rect->right - rect->left); rh = (uint32_t)(rect->bottom - rect->top); }
    uint32_t rowbytes, rows;
    fmt_rows(desc.Format, rw, rh, &rowbytes, &rows);
    uint32_t pitch = (uint32_t)hl.Pitch;
    uint32_t bytes = rows ? pitch * (rows - 1) + rowbytes : 0;
    uint32_t st = gmalloc(bytes ? bytes : 16);
    if (!(flags & D3DLOCK_DISCARD) && bytes) memcpy(G2H(st), hl.pBits, bytes);
    w->locks.push_back(LockRec{st, hl.pBits, 0, bytes, pitch, rows, rowbytes, 0, 0, (flags & D3DLOCK_READONLY) != 0, level | (face << 16)});
    wr32(lr, pitch); wr32(lr + 4, st);
    return 0;
}
uint32_t unlock2d(Wrap *w, uint32_t level, uint32_t face) {
    uint32_t key = level | (face << 16);
    for (size_t k = 0; k < w->locks.size(); k++) {
        LockRec &l = w->locks[k];
        if (l.level != key) continue;
        if (!l.readonly && l.size) memcpy(l.host, G2H(l.staging), l.size);
        gfree(l.staging);
        w->locks.erase(w->locks.begin() + (long)k);
        break;
    }
    switch (w->cls) {
    case 'T': return (uint32_t)static_cast<IDirect3DTexture9 *>((void *)w->host)->UnlockRect(level);
    case 'C': return (uint32_t)static_cast<IDirect3DCubeTexture9 *>((void *)w->host)->UnlockRect((D3DCUBEMAP_FACES)face, level);
    default:  return (uint32_t)static_cast<IDirect3DSurface9 *>((void *)w->host)->UnlockRect();
    }
}
uint32_t m_TexLockRect(CPU *c, ComObj *self, const ComMethod *m) { return lock2d(reinterpret_cast<Wrap *>(self), M(1), 0, M(2), M(3), M(4)); }
uint32_t m_TexUnlockRect(CPU *c, ComObj *self, const ComMethod *m) { return unlock2d(reinterpret_cast<Wrap *>(self), M(1), 0); }
uint32_t m_CubeLockRect(CPU *c, ComObj *self, const ComMethod *m) { return lock2d(reinterpret_cast<Wrap *>(self), M(2), M(1), M(3), M(4), M(5)); }
uint32_t m_CubeUnlockRect(CPU *c, ComObj *self, const ComMethod *m) { return unlock2d(reinterpret_cast<Wrap *>(self), M(2), M(1)); }
uint32_t m_SurfLockRect(CPU *c, ComObj *self, const ComMethod *m) { return lock2d(reinterpret_cast<Wrap *>(self), 0, 0, M(1), M(2), M(3)); }
uint32_t m_SurfUnlockRect(CPU *c, ComObj *self, const ComMethod *m) { return unlock2d(reinterpret_cast<Wrap *>(self), 0, 0); }
uint32_t m_LockBox(CPU *c, ComObj *self, const ComMethod *m) { rt_log("[d3d9] volume texture locks are not bridged yet"); return (uint32_t)D3DERR_INVALIDCALL; }

// ---------------- method tables ----------------
#define FWD(name, sig, idx) {name, (uint8_t)(1 + sizeof(sig) - 1 - count_O(sig)), forward, 0, sig, idx}
constexpr int count_O(const char *s) { return *s ? (*s == 'O' ? 1 : 0) + count_O(s + 1) : 0; }
#define SPC(name, nargs, fn) {name, (uint8_t)(nargs), fn, 0, "", 0}
// forwarded like FWD, through a wrapper that runs after the host call
#define FWDW(name, sig, idx, fn) {name, (uint8_t)(1 + sizeof(sig) - 1 - count_O(sig)), fn, 0, sig, idx}
// IDirect3D9::CreateDevice / IDirect3D9Ex::CreateDeviceEx: like Windows' D3D9, switch the calling thread's x87 FPU
// to single precision, round to nearest, exceptions masked, unless the game asks for D3DCREATE_FPU_PRESERVE.
// Games are tuned to that: e.g. Sonic Lost World's "animation finished" test (current frame >= end frame) never
// passes when the end frame is computed in double precision, and objects waiting on it (cannons) hang.
static uint32_t create_device_fpu(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t flags = M(4);
    uint32_t hr = forward(c, self, m);
    if ((int32_t)hr >= 0 && !(flags & 0x2u) && !getenv("RT_FPU_PRESERVE")) {
        C.fcw = (uint16_t)((C.fcw & ~0x0F3Fu) | 0x003Fu);
        rt_log("[d3d9] %s: x87 FPU set to single precision (fcw %04x), as Windows D3D9 does", m->name, C.fcw);
    }
    return hr;
}
#define UNK SPC("QueryInterface", 3, m_QueryInterface), SPC("AddRef", 1, m_AddRef), SPC("Release", 1, m_Release)

const ComMethod d3d9_m[] = {
    UNK,
    FWD("RegisterSoftwareDevice", "p", 3), FWD("GetAdapterCount", "", 4), SPC("GetAdapterIdentifier", 4, m_GetAdapterIdentifier),
    FWD("GetAdapterModeCount", "uu", 6), FWD("EnumAdapterModes", "uuup", 7), FWD("GetAdapterDisplayMode", "up", 8),
    FWD("CheckDeviceType", "uuuuu", 9), FWD("CheckDeviceFormat", "uuuuuu", 10), FWD("CheckDeviceMultiSampleType", "uuuuup", 11),
    FWD("CheckDepthStencilMatch", "uuuuu", 12), FWD("CheckDeviceFormatConversion", "uuuu", 13), FWD("GetDeviceCaps", "uup", 14),
    SPC("GetAdapterMonitor", 2, m_GetAdapterMonitor), FWDW("CreateDevice", "uuWuPOd", 16, create_device_fpu),
    // IDirect3D9Ex methods (the game calls Direct3DCreate9Ex; DXVK's object is really an IDirect3D9Ex)
    FWD("GetAdapterLUID", "up", 17), FWD("GetAdapterModeCountEx", "uup", 18),
    FWD("GetAdapterDisplayModeEx", "upp", 19), FWDW("CreateDeviceEx", "uuWuPpOd", 20, create_device_fpu),
};
const ComMethod device_m[] = {
    UNK,
    FWD("TestCooperativeLevel", "", 3), SPC("GetAvailableTextureMem", 1, m_GetAvailableTextureMem), FWD("EvictManagedResources", "", 5),
    FWD("GetDirect3D", "O3", 6), FWD("GetDeviceCaps", "p", 7), FWD("GetDisplayMode", "up", 8),
    SPC("GetCreationParameters", 2, m_GetCreationParameters), FWD("SetCursorProperties", "uuI", 10),
    FWD("SetCursorPosition", "iiu", 11), FWD("ShowCursor", "u", 12), FWD("CreateAdditionalSwapChain", "POW", 13),
    FWD("GetSwapChain", "uOW", 14), FWD("GetNumberOfSwapChains", "", 15), FWD("Reset", "P", 16),
    FWD("Present", "ppWn", 17), FWD("GetBackBuffer", "uuuOS", 18), FWD("GetRasterStatus", "up", 19),
    FWD("SetDialogBoxMode", "u", 20), FWD("SetGammaRamp", "uup", 21), FWD("GetGammaRamp", "up", 22),
    FWD("CreateTexture", "uuuuuuOTn", 23), FWD("CreateVolumeTexture", "uuuuuuuOVn", 24), FWD("CreateCubeTexture", "uuuuuOCn", 25),
    FWD("CreateVertexBuffer", "uuuuOBn", 26), FWD("CreateIndexBuffer", "uuuuOXn", 27), FWD("CreateRenderTarget", "uuuuuuOSn", 28),
    FWD("CreateDepthStencilSurface", "uuuuuuOSn", 29), FWD("UpdateSurface", "IpIp", 30), FWD("UpdateTexture", "II", 31),
    FWD("GetRenderTargetData", "II", 32), FWD("GetFrontBufferData", "uI", 33), FWD("StretchRect", "IpIpu", 34),
    FWD("ColorFill", "Ipu", 35), FWD("CreateOffscreenPlainSurface", "uuuuOSn", 36), FWD("SetRenderTarget", "uI", 37),
    FWD("GetRenderTarget", "uOS", 38), FWD("SetDepthStencilSurface", "I", 39), FWD("GetDepthStencilSurface", "OS", 40),
    FWD("BeginScene", "", 41), FWD("EndScene", "", 42), SPC("Clear", 7, m_Clear), FWD("SetTransform", "up", 44),
    FWD("GetTransform", "up", 45), FWD("MultiplyTransform", "up", 46), FWD("SetViewport", "p", 47), FWD("GetViewport", "p", 48),
    FWD("SetMaterial", "p", 49), FWD("GetMaterial", "p", 50), FWD("SetLight", "up", 51), FWD("GetLight", "up", 52),
    FWD("LightEnable", "uu", 53), FWD("GetLightEnable", "up", 54), FWD("SetClipPlane", "up", 55), FWD("GetClipPlane", "up", 56),
    FWD("SetRenderState", "uu", 57), FWD("GetRenderState", "up", 58), FWD("CreateStateBlock", "uOL", 59),
    FWD("BeginStateBlock", "", 60), FWD("EndStateBlock", "OL", 61), FWD("SetClipStatus", "p", 62), FWD("GetClipStatus", "p", 63),
    FWD("GetTexture", "uOb", 64), FWD("SetTexture", "uI", 65), FWD("GetTextureStageState", "uup", 66),
    FWD("SetTextureStageState", "uuu", 67), FWD("GetSamplerState", "uup", 68), FWD("SetSamplerState", "uuu", 69),
    FWD("ValidateDevice", "p", 70), FWD("SetPaletteEntries", "up", 71), FWD("GetPaletteEntries", "up", 72),
    FWD("SetCurrentTexturePalette", "u", 73), FWD("GetCurrentTexturePalette", "p", 74), FWD("SetScissorRect", "p", 75),
    FWD("GetScissorRect", "p", 76), FWD("SetSoftwareVertexProcessing", "u", 77), FWD("GetSoftwareVertexProcessing", "", 78),
    SPC("SetNPatchMode", 2, m_SetNPatchMode), SPC("GetNPatchMode", 1, m_GetNPatchMode),
    FWD("DrawPrimitive", "uuu", 81), FWD("DrawIndexedPrimitive", "uiuuuu", 82), FWD("DrawPrimitiveUP", "uupu", 83),
    FWD("DrawIndexedPrimitiveUP", "uuuupupu", 84), FWD("ProcessVertices", "uuuIIu", 85), FWD("CreateVertexDeclaration", "pOD", 86),
    FWD("SetVertexDeclaration", "I", 87), FWD("GetVertexDeclaration", "OD", 88), FWD("SetFVF", "u", 89), FWD("GetFVF", "p", 90),
    FWD("CreateVertexShader", "pOK", 91), FWD("SetVertexShader", "I", 92), FWD("GetVertexShader", "OK", 93),
    FWD("SetVertexShaderConstantF", "upu", 94), FWD("GetVertexShaderConstantF", "upu", 95),
    FWD("SetVertexShaderConstantI", "upu", 96), FWD("GetVertexShaderConstantI", "upu", 97),
    FWD("SetVertexShaderConstantB", "upu", 98), FWD("GetVertexShaderConstantB", "upu", 99),
    FWD("SetStreamSource", "uIuu", 100), FWD("GetStreamSource", "uOBpp", 101), FWD("SetStreamSourceFreq", "uu", 102),
    FWD("GetStreamSourceFreq", "up", 103), FWD("SetIndices", "I", 104), FWD("GetIndices", "OX", 105),
    FWD("CreatePixelShader", "pOP", 106), FWD("SetPixelShader", "I", 107), FWD("GetPixelShader", "OP", 108),
    FWD("SetPixelShaderConstantF", "upu", 109), FWD("GetPixelShaderConstantF", "upu", 110),
    FWD("SetPixelShaderConstantI", "upu", 111), FWD("GetPixelShaderConstantI", "upu", 112),
    FWD("SetPixelShaderConstantB", "upu", 113), FWD("GetPixelShaderConstantB", "upu", 114),
    FWD("DrawRectPatch", "upp", 115), FWD("DrawTriPatch", "upp", 116), FWD("DeletePatch", "u", 117), FWD("CreateQuery", "uOQ", 118),
    // IDirect3DDevice9Ex methods (the game's device is really an Ex)
    FWD("SetConvolutionMonoKernel", "uupp", 119), FWD("ComposeRects", "IIIupppu", 120),
    FWD("PresentEx", "ppWpu", 121), FWD("GetGPUThreadPriority", "p", 122), FWD("SetGPUThreadPriority", "i", 123),
    FWD("WaitForVBlank", "u", 124), FWD("CheckResourceResidency", "pu", 125),
    FWD("SetMaximumFrameLatency", "u", 126), FWD("GetMaximumFrameLatency", "p", 127), FWD("CheckDeviceState", "W", 128),
    FWD("CreateRenderTargetEx", "uuuuuuOSn", 129), FWD("CreateOffscreenPlainSurfaceEx", "uuuuOSn", 130),
    FWD("CreateDepthStencilSurfaceEx", "uuuuuuOSn", 131), FWD("ResetEx", "Pp", 132), FWD("GetDisplayModeEx", "upp", 133),
};
#define RESOURCE \
    FWD("GetDevice", "Od", 3), FWD("SetPrivateData", "ppuu", 4), FWD("GetPrivateData", "ppp", 5), FWD("FreePrivateData", "p", 6), \
    FWD("SetPriority", "u", 7), FWD("GetPriority", "", 8), FWD("PreLoad", "", 9), FWD("GetType", "", 10)
#define BASETEX \
    FWD("SetLOD", "u", 11), FWD("GetLOD", "", 12), FWD("GetLevelCount", "", 13), FWD("SetAutoGenFilterType", "u", 14), \
    FWD("GetAutoGenFilterType", "", 15), FWD("GenerateMipSubLevels", "", 16)
const ComMethod texture_m[] = { UNK, RESOURCE, BASETEX,
    FWD("GetLevelDesc", "up", 17), FWD("GetSurfaceLevel", "uOS", 18), SPC("LockRect", 5, m_TexLockRect),
    SPC("UnlockRect", 2, m_TexUnlockRect), FWD("AddDirtyRect", "p", 21) };
const ComMethod cube_m[] = { UNK, RESOURCE, BASETEX,
    FWD("GetLevelDesc", "up", 17), FWD("GetCubeMapSurface", "uuOS", 18), SPC("LockRect", 6, m_CubeLockRect),
    SPC("UnlockRect", 3, m_CubeUnlockRect), FWD("AddDirtyRect", "up", 21) };
const ComMethod volume_tex_m[] = { UNK, RESOURCE, BASETEX,
    FWD("GetLevelDesc", "up", 17), FWD("GetVolumeLevel", "uOv", 18), SPC("LockBox", 5, m_LockBox),
    FWD("UnlockBox", "u", 20), FWD("AddDirtyBox", "p", 21) };
const ComMethod volume_m[] = { UNK, FWD("GetDevice", "Od", 3), FWD("SetPrivateData", "ppuu", 4), FWD("GetPrivateData", "ppp", 5),
    FWD("FreePrivateData", "p", 6), FWD("GetContainer", "pOr", 7), FWD("GetDesc", "p", 8), SPC("LockBox", 4, m_LockBox), FWD("UnlockBox", "", 10) };
const ComMethod surface_m[] = { UNK, RESOURCE,
    FWD("GetContainer", "pOr", 11), FWD("GetDesc", "p", 12), SPC("LockRect", 4, m_SurfLockRect), SPC("UnlockRect", 1, m_SurfUnlockRect),
    SPC("GetDC", 2, m_GetDC), FWD("ReleaseDC", "u", 16) };
const ComMethod vbuffer_m[] = { UNK, RESOURCE, SPC("Lock", 5, m_BufLock), SPC("Unlock", 1, m_BufUnlock), FWD("GetDesc", "p", 13) };
const ComMethod ibuffer_m[] = { UNK, RESOURCE, SPC("Lock", 5, m_BufLock), SPC("Unlock", 1, m_BufUnlock), FWD("GetDesc", "p", 13) };
const ComMethod decl_m[] = { UNK, FWD("GetDevice", "Od", 3), FWD("GetDeclaration", "pp", 4) };
const ComMethod shader_m[] = { UNK, FWD("GetDevice", "Od", 3), FWD("GetFunction", "pp", 4) };
const ComMethod query_m[] = { UNK, FWD("GetDevice", "Od", 3), FWD("GetType", "", 4), FWD("GetDataSize", "", 5),
    FWD("Issue", "u", 6), FWD("GetData", "puu", 7) };
const ComMethod stateblock_m[] = { UNK, FWD("GetDevice", "Od", 3), FWD("Capture", "", 4), FWD("Apply", "", 5) };
const ComMethod swapchain_m[] = { UNK, FWD("Present", "ppWnu", 3), FWD("GetFrontBufferData", "I", 4), FWD("GetBackBuffer", "uuOS", 5),
    FWD("GetRasterStatus", "p", 6), FWD("GetDisplayMode", "p", 7), FWD("GetDevice", "Od", 8), SPC("GetPresentParameters", 2, m_GetPresentParameters) };

#define CLS(var, name, tbl) ComClass var = {name, (int)(sizeof tbl / sizeof tbl[0]), tbl, 0, nullptr}
CLS(c_d3d9, "IDirect3D9", d3d9_m);
CLS(c_device, "IDirect3DDevice9", device_m);
CLS(c_texture, "IDirect3DTexture9", texture_m);
CLS(c_cube, "IDirect3DCubeTexture9", cube_m);
CLS(c_voltex, "IDirect3DVolumeTexture9", volume_tex_m);
CLS(c_volume, "IDirect3DVolume9", volume_m);
CLS(c_surface, "IDirect3DSurface9", surface_m);
CLS(c_vb, "IDirect3DVertexBuffer9", vbuffer_m);
CLS(c_ib, "IDirect3DIndexBuffer9", ibuffer_m);
CLS(c_decl, "IDirect3DVertexDeclaration9", decl_m);
CLS(c_vs, "IDirect3DVertexShader9", shader_m);
CLS(c_ps, "IDirect3DPixelShader9", shader_m);
CLS(c_query, "IDirect3DQuery9", query_m);
CLS(c_sb, "IDirect3DStateBlock9", stateblock_m);
CLS(c_swap, "IDirect3DSwapChain9", swapchain_m);

const ComClass *class_for(char k) {
    switch (k) {
    case '3': return &c_d3d9; case 'd': return &c_device; case 'T': return &c_texture; case 'C': return &c_cube;
    case 'V': return &c_voltex; case 'v': return &c_volume; case 'S': return &c_surface; case 'B': return &c_vb;
    case 'X': return &c_ib; case 'D': return &c_decl; case 'K': return &c_vs; case 'P': return &c_ps; case 'Q': return &c_query;
    case 'L': return &c_sb; case 'W': return &c_swap;
    default: rt_fatal("d3d9 bridge: no class '%c'", k);
    }
}

// ---------------- backend loading and the host WSI ----------------
extern "C" {
int rt_cocoa_refresh_hz(void);
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on);
void *rt_window_layer(uint32_t hwnd);
void rt_window_size(uint32_t hwnd, int *w, int *h);
void rt_cocoa_screen_size(int *w, int *h);
}
#ifdef __APPLE__
void wsi_size(void *hwnd, uint32_t *w, uint32_t *h) { int a = 0, b = 0; rt_window_size((uint32_t)(uintptr_t)hwnd, &a, &b); *w = (uint32_t)a; *h = (uint32_t)b; }
#else
// Linux (sdl32.c): the window's real pixel size (fullscreen on the device's screen), DXVK scales the back buffer to it
extern "C" { void rt_sdl_window_pixels(void *win, uint32_t *w, uint32_t *h); const char *const *rt_sdl_vulkan_extensions(void);
             int rt_sdl_vulkan_surface(void *win, void *instance, uint64_t *surface); }
void wsi_size(void *hwnd, uint32_t *w, uint32_t *h) {
    rt_sdl_window_pixels(rt_window_layer((uint32_t)(uintptr_t)hwnd), w, h);
    if (!*w || !*h) { int a = 0, b = 0; rt_window_size((uint32_t)(uintptr_t)hwnd, &a, &b); *w = (uint32_t)a; *h = (uint32_t)b; }
}
const char *const *wsi_extensions(void) { return rt_sdl_vulkan_extensions(); }
int wsi_surface(void *hwnd, void *instance, void *gipa, uint64_t *surface) { (void)gipa; return rt_sdl_vulkan_surface(rt_window_layer((uint32_t)(uintptr_t)hwnd), instance, surface); }
#endif
void *wsi_layer(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd); }
int wsi_is_window(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd) != nullptr; }
int wsi_fullscreen(void *hwnd, int on) { return rt_cocoa_set_fullscreen((uint32_t)(uintptr_t)hwnd, on); }
void wsi_display(uint32_t *w, uint32_t *h, uint32_t *mhz) { int a, b; rt_cocoa_screen_size(&a, &b); *w = (uint32_t)a; *h = (uint32_t)b; *mhz = (uint32_t)rt_cocoa_refresh_hz() * 1000; }

typedef IDirect3D9 *(WINAPI *PFN_Create9)(UINT);

bool readable(const std::string &p) { return access(p.c_str(), R_OK) == 0; }

// The Vulkan driver: KosmicKrisp built by `make kosmickrisp` (<exe dir>/kosmickrisp in a dev build; in an app
// bundle the ICD json is in Contents/Resources/kosmickrisp and the driver + loader in Contents/Frameworks/kosmickrisp).
// VK_DRIVER_FILES / VK_ICD_FILENAMES set by the user win.
#ifndef __APPLE__
// Linux: the Vulkan driver comes from the system (or the Flatpak's bundled Mesa, chosen by its launcher)
void setup_vulkan() {}
#else
void setup_vulkan() {
    std::string exe = rt_exe_dir;
    const char *vars[] = {"VK_DRIVER_FILES", "VK_ICD_FILENAMES"};
    bool user_icd = getenv(vars[0]) || getenv(vars[1]);
    struct { std::string icd, loader; } layouts[] = {
        { exe + "/kosmickrisp/kosmickrisp_icd.json", exe + "/kosmickrisp/libvulkan.1.dylib" },
        { exe + "/../Resources/kosmickrisp/kosmickrisp_icd.json", exe + "/../Frameworks/kosmickrisp/libvulkan.1.dylib" },
    };
    for (auto &l : layouts) {
        if (!readable(l.icd)) continue;
        if (!user_icd) setenv("VK_DRIVER_FILES", l.icd.c_str(), 1);
        if (readable(l.loader)) setenv("DXVK_VULKAN_LOADER", l.loader.c_str(), 0);
        rt_log("[d3d9] Vulkan driver: %s", user_icd ? getenv(getenv(vars[0]) ? vars[0] : vars[1]) : l.icd.c_str());
        return;
    }
    if (!user_icd) rt_log("[d3d9] no bundled KosmicKrisp (make kosmickrisp); using the system's Vulkan drivers");
}
#endif

}   // namespace
extern "C" IDirect3D9 *d3d9mtl_Direct3DCreate9(UINT) __attribute__((weak));   // d3d9_mtl.cpp, D3D9_BACKEND=metal
namespace {
PFN_Create9 load_backend() {
    static PFN_Create9 create;
    if (create) return create;
    if (d3d9mtl_Direct3DCreate9) { rt_log("[d3d9] backend: Metal (d3d9_mtl)"); return create = d3d9mtl_Direct3DCreate9; }
    setup_vulkan();
    // DXVK's logs and caches go to the app's data folder, never the game's (the working directory)
    std::string logs = std::string(rt_data_dir) + "/dxvk";
    mkdir(logs.c_str(), 0755);
    setenv("DXVK_LOG_PATH", logs.c_str(), 0);
    setenv("DXVK_SHADER_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_STATE_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_FRAME_RATE", "0", 0);   // no built-in limiter: the swap chain's vsync paces the frames
    const char *path = getenv("RT_D3D9_LIBRARY");
    std::vector<std::string> tries;
    if (path) tries.push_back(path);
#ifdef __APPLE__
    tries.push_back(std::string(rt_exe_dir) + "/../Frameworks/libdxvk_d3d9.dylib");
    tries.push_back(std::string(rt_exe_dir) + "/dxvk/libdxvk_d3d9.dylib");
    tries.push_back("libdxvk_d3d9.dylib");
#else
    tries.push_back(std::string(rt_exe_dir) + "/../lib/libdxvk_d3d9.so");
    tries.push_back(std::string(rt_exe_dir) + "/dxvk/libdxvk_d3d9.so");
    tries.push_back("libdxvk_d3d9.so");
#endif
    void *lib = nullptr;
    for (auto &t : tries) if ((lib = dlopen(t.c_str(), RTLD_NOW | RTLD_LOCAL))) { rt_log("[d3d9] backend: %s", t.c_str()); break; }
    if (!lib) { rt_log("[d3d9] no d3d9 backend found (set RT_D3D9_LIBRARY): %s", dlerror()); return nullptr; }
    auto setcb = reinterpret_cast<void (*)(const DxvkHostWsiCallbacks *)>(dlsym(lib, "dxvk_host_wsi_set_callbacks"));
    if (setcb) {
        static DxvkHostWsiCallbacks cb = {};
        cb.version = 1; cb.get_window_size = wsi_size; cb.get_metal_layer = wsi_layer; cb.is_window = wsi_is_window; cb.get_display = wsi_display; cb.set_fullscreen = wsi_fullscreen;
#if !defined(__APPLE__) && !defined(__ANDROID__)   // (Android: the native Vulkan renderer, never DXVK)
        cb.version = 2; cb.get_instance_extensions = wsi_extensions; cb.create_surface = wsi_surface;
#endif
        setcb(&cb);
        setenv("DXVK_WSI_DRIVER", "Host", 0);
    }
    create = reinterpret_cast<PFN_Create9>(dlsym(lib, "Direct3DCreate9"));
    return create;
}

}   // namespace

extern "C" {
extern char rt_exe_dir[1024];

SHIM(d3d9_Direct3DCreate9, 1) {
    PFN_Create9 create = load_backend();
    if (!create) return 0;
    IDirect3D9 *d = create(ARG(0));
    rt_log("[d3d9] Direct3DCreate9(%u) -> %p", ARG(0), (void *)d);
    return wrap(d, '3');
}
SHIM(d3d9_Direct3DCreate9Ex, 2) {   // (UINT SDKVersion, IDirect3D9Ex **ppD3D9Ex) -> HRESULT
    PFN_Create9 create = load_backend();
    if (!create) { if (ARG(1)) wr32(ARG(1), 0); return 0x8876086cu; }   // D3DERR_NOTAVAILABLE
    IDirect3D9 *d = create(ARG(0));
    rt_log("[d3d9] Direct3DCreate9Ex(%u) -> %p", ARG(0), (void *)d);
    if (ARG(1)) wr32(ARG(1), d ? wrap(d, '3') : 0);
    return d ? 0 : 0x8876086cu;   // S_OK / D3DERR_NOTAVAILABLE
}
SHIM(d3d9_D3DPERF_GetStatus, 0) { return 0; }
SHIM(d3d9_D3DPERF_SetOptions, 1) { return 0; }

// ---- D3DX texture/image loading (implemented here: it needs the host D3D9 objects) ----
static uint32_t dds_info(const uint8_t *p, uint32_t size, uint32_t *w, uint32_t *h, uint32_t *mips, uint32_t *fmt) {
    if (size < 128 || !p || p[0] != 'D' || p[1] != 'D' || p[2] != 'S' || p[3] != ' ') return 0x88760b59u;  // D3DXERR_INVALIDDATA
    const uint32_t *hdr = (const uint32_t *)(p + 4);
    *h = hdr[2]; *w = hdr[3]; *mips = hdr[6] ? hdr[6] : 1;
    const uint32_t *pf = (const uint32_t *)(p + 76);
    if (pf[1] & 0x4) { *fmt = pf[2]; }           // DDPF_FOURCC
    else if (pf[1] & 0x40) {                     // DDPF_RGB
        uint32_t bpp = pf[3], am = pf[7];
        *fmt = bpp >= 32 ? (am ? 21u : 22u) : bpp >= 24 ? 20u : bpp >= 16 ? ((am & 0x8000) ? 25u : 23u) : 28u;
    } else return 0x88760b59u;
    return 0;
}

extern "C" uint32_t d3dx_get_image_info(uint32_t data, uint32_t size, uint32_t info) {
    uint32_t w, h, mips, fmt;
    uint32_t r = dds_info((const uint8_t *)G2H(data), size, &w, &h, &mips, &fmt);
    if (r) return r;
    if (info) {
        uint32_t *o = (uint32_t *)G2H(info);
        o[0] = w; o[1] = h; o[2] = 1; o[3] = mips; o[4] = fmt; o[5] = 3; o[6] = 3;  // D3DRTYPE_TEXTURE, DDS
    }
    return 0;
}

extern "C" uint32_t d3dx_create_texture(uint32_t dev_g, uint32_t data, uint32_t size, uint32_t out_g) {
    Wrap *dev = unwrap_w(dev_g);
    if (!dev || dev->cls != 'd') return 0x80004005u;  // E_FAIL (IDirect3DDevice9 is class 'd')
    uint32_t w, h, mips, fmt;
    uint32_t r = dds_info((const uint8_t *)G2H(data), size, &w, &h, &mips, &fmt);
    if (r) return r;
    IDirect3DDevice9 *d = static_cast<IDirect3DDevice9 *>(dev->host);
    IDirect3DTexture9 *tex = nullptr;
    HRESULT hr = d->CreateTexture(w, h, mips, 0, (D3DFORMAT)fmt, D3DPOOL_MANAGED, &tex, nullptr);
    if (FAILED(hr) || !tex) {
        rt_log("[d3dx] CreateTexture %ux%u mips=%u fmt=%u (0x%x) FAILED 0x%08x", w, h, mips, fmt, fmt, (uint32_t)hr);
        return (uint32_t)(hr ? hr : 0x80004005u);
    }
    if (rt_verbose) rt_log("[d3dx] texture %ux%u mips=%u fmt=%u (fourcc '%c%c%c%c')", w, h, mips, fmt,
                           (fmt >> 0) & 0xff, (fmt >> 8) & 0xff, (fmt >> 16) & 0xff, (fmt >> 24) & 0xff);
    const uint8_t *src = (const uint8_t *)G2H(data) + 128;
    for (uint32_t lvl = 0; lvl < mips; lvl++) {
        uint32_t lw = w >> lvl, lh = h >> lvl; if (!lw) lw = 1; if (!lh) lh = 1;
        uint32_t rb, rows; fmt_rows((D3DFORMAT)fmt, lw, lh, &rb, &rows);
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(tex->LockRect(lvl, &lr, nullptr, 0))) {
            for (uint32_t row = 0; row < rows; row++) memcpy((uint8_t *)lr.pBits + row * lr.Pitch, src + row * rb, rb);
            tex->UnlockRect(lvl);
        }
        src += rb * rows;
    }
    if (out_g) wr32(out_g, wrap(tex, 'T')); else tex->Release();
    return 0;
}

// D3DXFillTexture(texture, LPD3DXFILL2D fn, data): run the guest's fill callback once per texel of every level, the
// way d3dx9 does: fn(D3DXVECTOR4 *out, const D3DXVECTOR2 *texcoord, const D3DXVECTOR2 *texelsize, void *data), stdcall,
// texcoord at the texel centre. Sonic Lost World builds its 32x32 light-scattering table this way; a no-op left it zero.
static uint16_t fill_f16(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u, exp = (x >> 23) & 0xFFu, mant = x & 0x7FFFFFu;
    if (exp == 0xFF) return (uint16_t)(sign | 0x7C00u | (mant ? 0x200u : 0));
    int32_t e = (int32_t)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7C00u);
    if (e <= 0) { if (e < -10) return (uint16_t)sign; mant |= 0x800000u; return (uint16_t)(sign | (mant >> (14 - e))); }
    return (uint16_t)(sign | ((uint32_t)e << 10) | (mant >> 13));
}
static uint8_t fill_u8(float f) { if (!(f > 0)) return 0; if (f >= 1) return 255; return (uint8_t)(f * 255.0f + 0.5f); }
extern "C" uint32_t d3dx_fill_texture(CPU *c, uint32_t tex_g, uint32_t fn, uint32_t data) {
    Wrap *tw = unwrap_w(tex_g);
    if (!tw || tw->cls != 'T' || !fn) return (uint32_t)D3DERR_INVALIDCALL;
    IDirect3DTexture9 *t = static_cast<IDirect3DTexture9 *>((void *)tw->host);
    uint32_t scratch = gmalloc(32), out = scratch, tc = scratch + 16, ts = scratch + 24;
    DWORD levels = t->GetLevelCount();
    for (DWORD lvl = 0; lvl < levels; lvl++) {
        D3DSURFACE_DESC d; t->GetLevelDesc(lvl, &d);
        uint32_t bpp = 0;
        switch ((uint32_t)d.Format) {
        case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: bpp = 4; break;
        case D3DFMT_A16B16G16R16F: bpp = 8; break;
        case D3DFMT_A32B32G32R32F: bpp = 16; break;
        case D3DFMT_L8: case D3DFMT_A8: bpp = 1; break;
        case D3DFMT_R32F: bpp = 4; break;
        case D3DFMT_R16F: bpp = 2; break;
        default: rt_log("[d3dx] FillTexture: format %u not handled", d.Format); gfree(scratch); return (uint32_t)D3DERR_INVALIDCALL;
        }
        D3DLOCKED_RECT lr;
        if (FAILED(t->LockRect(lvl, &lr, nullptr, 0))) { gfree(scratch); return (uint32_t)D3DERR_INVALIDCALL; }
        float size[2] = {1.0f / d.Width, 1.0f / d.Height};
        memcpy(G2H(ts), size, 8);
        for (UINT y = 0; y < d.Height; y++) {
            uint8_t *row = (uint8_t *)lr.pBits + (size_t)y * lr.Pitch;
            for (UINT x = 0; x < d.Width; x++) {
                float uv[2] = {(x + 0.5f) * size[0], (y + 0.5f) * size[1]}, v[4] = {0, 0, 0, 0};
                memcpy(G2H(tc), uv, 8); memcpy(G2H(out), v, 16);
                uint32_t args[4] = {out, tc, ts, data};
                guest_call(c, fn, 4, args);
                memcpy(v, G2H(out), 16);   // x,y,z,w = r,g,b,a
                uint8_t *px = row + (size_t)x * bpp;
                switch ((uint32_t)d.Format) {
                case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: px[0] = fill_u8(v[2]); px[1] = fill_u8(v[1]); px[2] = fill_u8(v[0]); px[3] = d.Format == D3DFMT_X8R8G8B8 ? 255 : fill_u8(v[3]); break;
                case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: px[0] = fill_u8(v[0]); px[1] = fill_u8(v[1]); px[2] = fill_u8(v[2]); px[3] = d.Format == D3DFMT_X8B8G8R8 ? 255 : fill_u8(v[3]); break;
                case D3DFMT_A16B16G16R16F: for (int k = 0; k < 4; k++) { uint16_t h = fill_f16(v[k]); memcpy(px + 2 * k, &h, 2); } break;
                case D3DFMT_A32B32G32R32F: memcpy(px, v, 16); break;
                case D3DFMT_L8: px[0] = fill_u8(v[0]); break;
                case D3DFMT_A8: px[0] = fill_u8(v[3]); break;
                case D3DFMT_R32F: memcpy(px, v, 4); break;
                case D3DFMT_R16F: { uint16_t h = fill_f16(v[0]); memcpy(px, &h, 2); break; }
                }
            }
        }
        t->UnlockRect(lvl);
        rt_log("[d3dx] FillTexture level %u: %ux%u fmt=%u via guest 0x%x", lvl, d.Width, d.Height, d.Format, fn);
    }
    gfree(scratch);
    return 0;
}

// cube texture (skybox): a DDS with DDSCAPS2_CUBEMAP; 6 faces, each its own mip chain, in +X,-X,+Y,-Y,+Z,-Z order
extern "C" uint32_t d3dx_create_cube_texture(uint32_t dev_g, uint32_t data, uint32_t size, uint32_t out_g) {
    Wrap *dev = unwrap_w(dev_g);
    if (!dev || dev->cls != 'd') return 0x80004005u;
    uint32_t w, h, mips, fmt;
    if (dds_info((const uint8_t *)G2H(data), size, &w, &h, &mips, &fmt)) return 0x88760b59u;
    IDirect3DDevice9 *d = static_cast<IDirect3DDevice9 *>(dev->host);
    IDirect3DCubeTexture9 *tex = nullptr;
    HRESULT hr = d->CreateCubeTexture(w, mips, 0, (D3DFORMAT)fmt, D3DPOOL_MANAGED, &tex, nullptr);
    if (FAILED(hr) || !tex) { rt_log("[d3dx] CreateCubeTexture %u mips=%u fmt=%u FAILED 0x%08x", w, mips, fmt, (uint32_t)hr); return (uint32_t)(hr ? hr : 0x80004005u); }
    const uint8_t *src = (const uint8_t *)G2H(data) + 128;
    for (int face = 0; face < 6; face++) {
        for (uint32_t lvl = 0; lvl < mips; lvl++) {
            uint32_t lw = w >> lvl, lh = h >> lvl; if (!lw) lw = 1; if (!lh) lh = 1;
            uint32_t rb, rows; fmt_rows((D3DFORMAT)fmt, lw, lh, &rb, &rows);
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(tex->LockRect((D3DCUBEMAP_FACES)face, lvl, &lr, nullptr, 0))) {
                for (uint32_t row = 0; row < rows; row++) memcpy((uint8_t *)lr.pBits + row * lr.Pitch, src + row * rb, rb);
                tex->UnlockRect((D3DCUBEMAP_FACES)face, lvl);
            }
            src += rb * rows;
        }
    }
    if (out_g) wr32(out_g, wrap(tex, 'C')); else tex->Release();
    return 0;
}

// ---- ID3DXSprite (2D textured-quad drawing for the title/menu screens) ----
struct D3DXSprite {
    ComObj base;
    Wrap *dev;
    uint32_t in_begin;
    float m[16];
};
static uint32_t spr_GetDevice(CPU *c, ComObj *self, const ComMethod *m) {
    D3DXSprite *s = (D3DXSprite *)self;
    if (M(1) && s->dev) { com_addref(&s->dev->base); wr32(M(1), s->dev->base.guest); }
    return 0;
}
static uint32_t spr_GetTransform(CPU *c, ComObj *self, const ComMethod *m) {
    D3DXSprite *s = (D3DXSprite *)self;
    if (M(1)) for (int i = 0; i < 16; i++) wrf(M(1) + i * 4, s->m[i]);
    return 0;
}
static uint32_t spr_SetTransform(CPU *c, ComObj *self, const ComMethod *m) {
    D3DXSprite *s = (D3DXSprite *)self;
    if (M(1)) for (int i = 0; i < 16; i++) s->m[i] = rdf(M(1) + i * 4);
    return 0;
}
static uint32_t spr_ok(CPU *c, ComObj *self, const ComMethod *m) { return 0; }
static uint32_t spr_Begin(CPU *c, ComObj *self, const ComMethod *m) { ((D3DXSprite *)self)->in_begin = 1; return 0; }
static uint32_t spr_End(CPU *c, ComObj *self, const ComMethod *m) { ((D3DXSprite *)self)->in_begin = 0; return 0; }
static uint32_t spr_Draw(CPU *c, ComObj *self, const ComMethod *m) {
    D3DXSprite *s = (D3DXSprite *)self;
    if (!s->dev) return 0x80004005u;
    Wrap *tw = unwrap_w(M(1));
    if (!tw || tw->cls != 'T') return 0;
    IDirect3DTexture9 *tex = (IDirect3DTexture9 *)tw->host;
    D3DSURFACE_DESC desc = {}; tex->GetLevelDesc(0, &desc);
    float tw_ = (float)desc.Width, th = (float)desc.Height;
    uint32_t src = M(2), center = M(3), pos = M(4), color = M(5);
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1, w = tw_, h = th;
    if (src) {
        int l = (int)rd32(src), t = (int)rd32(src + 4), r = (int)rd32(src + 8), b = (int)rd32(src + 12);
        w = (float)(r - l); h = (float)(b - t);
        u0 = l / tw_; v0 = t / th; u1 = r / tw_; v1 = b / th;
    }
    float px = 0, py = 0, cx = 0, cy = 0;
    if (pos) { px = rdf(pos); py = rdf(pos + 4); }
    if (center) { cx = rdf(center); cy = rdf(center + 4); }
    float x0 = px - cx, y0 = py - cy;
    struct V { float x, y, z, rhw; uint32_t color; float u, v; } v[6] = {
        {x0, y0, 0, 1, color, u0, v0}, {x0 + w, y0, 0, 1, color, u1, v0}, {x0 + w, y0 + h, 0, 1, color, u1, v1},
        {x0, y0, 0, 1, color, u0, v0}, {x0 + w, y0 + h, 0, 1, color, u1, v1}, {x0, y0 + h, 0, 1, color, u0, v1},
    };
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)s->dev->host;
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->SetTexture(0, tex);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, v, sizeof(V));
    dev->SetTexture(0, nullptr);
    return 0;
}
static void spr_destroy(ComObj *self) { free(self); }
static const ComMethod sprite_m[] = {
    COM_IUNKNOWN,
    {"GetDevice", 2, spr_GetDevice, 0, 0, 0}, {"GetTransform", 2, spr_GetTransform, 0, 0, 0},
    {"SetTransform", 2, spr_SetTransform, 0, 0, 0}, {"SetWorldViewRH", 3, spr_ok, 0, 0, 0}, {"SetWorldViewLH", 3, spr_ok, 0, 0, 0},
    {"Begin", 2, spr_Begin, 0, 0, 0}, {"Draw", 6, spr_Draw, 0, 0, 0}, {"Flush", 1, spr_ok, 0, 0, 0}, {"End", 1, spr_End, 0, 0, 0},
    {"OnLostDevice", 1, spr_ok, 0, 0, 0}, {"OnResetDevice", 1, spr_ok, 0, 0, 0},
};
static ComClass sprite_cls = {"ID3DXSprite", sizeof sprite_m / sizeof sprite_m[0], sprite_m, 0, spr_destroy};

extern "C" uint32_t d3dx_create_sprite(uint32_t dev_g, uint32_t out_g) {
    Wrap *dev = unwrap_w(dev_g);
    if (!dev || dev->cls != 'd' || !out_g) return 0x80004005u;
    D3DXSprite *s = (D3DXSprite *)calloc(1, sizeof *s);
    s->dev = dev;
    s->m[0] = s->m[5] = s->m[10] = s->m[15] = 1.0f;
    wr32(out_g, com_wrap(&s->base, &sprite_cls));
    return 0;
}

// ---- ID3DXFont (minimal: text drawing is a no-op, but the object is non-NULL so the game can use it) ----
struct D3DXFont { ComObj base; Wrap *dev; };
static uint32_t fnt_GetDevice(CPU *c, ComObj *self, const ComMethod *m) {
    D3DXFont *f = (D3DXFont *)self;
    if (M(1) && f->dev) { com_addref(&f->dev->base); wr32(M(1), f->dev->base.guest); }
    return 0;
}
static uint32_t fnt_ok(CPU *c, ComObj *self, const ComMethod *m) { return 0; }
static void fnt_destroy(ComObj *self) { free(self); }
static const ComMethod font_m[] = {
    COM_IUNKNOWN,
    {"GetDevice", 2, fnt_GetDevice, 0, 0, 0}, {"GetDescA", 2, fnt_ok, 0, 0, 0}, {"GetTextMetricsA", 2, fnt_ok, 0, 0, 0},
    {"GetDC", 1, fnt_ok, 0, 0, 0}, {"GetGlyphData", 4, fnt_ok, 0, 0, 0}, {"PreloadCharacters", 3, fnt_ok, 0, 0, 0},
    {"PreloadGlyphs", 3, fnt_ok, 0, 0, 0}, {"PreloadTextA", 3, fnt_ok, 0, 0, 0}, {"PreloadTextW", 3, fnt_ok, 0, 0, 0},
    {"DrawTextA", 7, fnt_ok, 0, 0, 0}, {"DrawTextW", 7, fnt_ok, 0, 0, 0}, {"OnLostDevice", 1, fnt_ok, 0, 0, 0},
    {"OnResetDevice", 1, fnt_ok, 0, 0, 0},
};
static ComClass font_cls = {"ID3DXFont", sizeof font_m / sizeof font_m[0], font_m, 0, fnt_destroy};

extern "C" uint32_t d3dx_create_font(uint32_t dev_g, uint32_t out_g) {
    Wrap *dev = unwrap_w(dev_g);
    if (!dev || dev->cls != 'd' || !out_g) return 0x80004005u;
    D3DXFont *f = (D3DXFont *)calloc(1, sizeof *f);
    f->dev = dev;
    wr32(out_g, com_wrap(&f->base, &font_cls));
    return 0;
}
}
