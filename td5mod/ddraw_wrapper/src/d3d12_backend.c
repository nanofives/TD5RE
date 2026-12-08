/**
 * d3d12_backend.c -- D3D12 backend engine (Phase 1 skeleton of the D3D12 port).
 *
 * Provides the Backend_* API (see wrapper.h) on top of Direct3D 12. This file is
 * compiled ONLY into libddraw_wrapper_d3d12.a (build.bat d3d12); the d3d11 build
 * uses d3d11_backend_*.c instead. Shared COM files + the game call the same
 * Backend_* surface and are backend-agnostic.
 *
 * PHASE 1 SCOPE: real device + direct queue + flip-discard swapchain + fence +
 * RTV heap + per-frame command list, plus clear/present so the window shows a
 * live cleared frame. Everything else (geometry, textures, state, passes) is
 * stubbed here so the library links; those fill in over Phases 2-4.
 *
 * The D3D12 objects live in a PRIVATE g_d3d12 struct; the shared public g_backend
 * (still a D3D11Backend layout, its ID3D11 fields unused here) carries the
 * backend-agnostic fields (width/height/hwnd/vsync/device_generation/...) and
 * g_backend.swap_chain (an IDXGISwapChain* base pointer, DXGI being shared).
 */

#define COBJMACROS
/* mingw-w64: make the struct-returning D3D12 methods (e.g.
 * GetCPUDescriptorHandleForHeapStart) take an explicit out-param in C, avoiding
 * the aggregate-return ABI mismatch. Must precede <d3d12.h>. */
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#include "wrapper.h"          /* g_backend, Backend typedefs, Win32 */
#include <d3d12.h>
#include <dxgi1_6.h>
#include "d3d12_backend_priv.h"   /* DXR module seam (d3d12_dxr.c) */

#define D3D12_FRAME_COUNT 2

typedef struct {
    ID3D12Device              *device;
    ID3D12Device5             *device5;      /* DXR (NULL when unavailable)      */
    ID3D12GraphicsCommandList4*list4;        /* DXR interface of `list`          */
    ID3D12CommandQueue        *queue;
    IDXGISwapChain3           *swapchain;
    ID3D12CommandAllocator    *allocators[D3D12_FRAME_COUNT];
    ID3D12GraphicsCommandList *list;
    ID3D12DescriptorHeap      *rtv_heap;
    UINT                       rtv_size;
    ID3D12Resource            *backbuffers[D3D12_FRAME_COUNT];
    ID3D12Fence               *fence;
    HANDLE                     fence_event;
    UINT64                     fence_values[D3D12_FRAME_COUNT];
    UINT                       frame_index;   /* current swapchain backbuffer   */
    int                        frame_open;    /* command list recording a frame */
    ID3D12Debug               *debug;
    ID3D12InfoQueue           *info_queue;
    ID3D12Resource            *readback;      /* CPU-readable copy of the BB     */
    UINT64                     readback_size; /* current readback capacity       */
} D3D12State;

static D3D12State g_d3d12;

/* ======================================================================== *
 *  RENDER CORE (Phase 2) -- root signature, PSO cache, upload ring, and
 *  descriptor heaps that back the shared Backend_* draw API on D3D12.
 *
 *  Integration seam: the shared COM layer (device3.c) folds the game's D3D6
 *  render state into g_backend.state (RenderStateCache) exactly as it does for
 *  D3D11; the d3d12 draw path reads that cache to select a cached PSO + sampler
 *  + the viewport/fog root CBVs. One root signature is shared by every draw:
 *    b0 (VERTEX)  = ViewportCB      b0 (PIXEL) = FogCB
 *    t0 table     = bound texture   s0 table   = selected sampler
 *    b1 (PIXEL)   = SDF/FX CB (roundrect/gauge/arrow/cursor/msdf/fx uploads)
 * ======================================================================== */

#include "shaders/vs_pretransformed_bytes_50.h"
#include "shaders/vs_pretransformed_bytes_60.h"
#include "shaders/vs_fullscreen_bytes_50.h"
#include "shaders/vs_fullscreen_bytes_60.h"
#include "shaders/ps_modulate_bytes_50.h"
#include "shaders/ps_modulate_bytes_60.h"
#include "shaders/ps_modulate_alpha_bytes_50.h"
#include "shaders/ps_modulate_alpha_bytes_60.h"
#include "shaders/ps_decal_bytes_50.h"
#include "shaders/ps_decal_bytes_60.h"
#include "shaders/ps_luminance_alpha_bytes_50.h"
#include "shaders/ps_luminance_alpha_bytes_60.h"
#include "shaders/ps_modulate_g_bytes_50.h"
#include "shaders/ps_modulate_g_bytes_60.h"
#include "shaders/ps_modulate_alpha_g_bytes_50.h"
#include "shaders/ps_modulate_alpha_g_bytes_60.h"
#include "shaders/ps_modulate_shadowed_bytes_50.h"        /* [RT2-P3] receive sun shadow */
#include "shaders/ps_modulate_shadowed_bytes_60.h"
#include "shaders/ps_modulate_alpha_shadowed_bytes_50.h"
#include "shaders/ps_modulate_alpha_shadowed_bytes_60.h"
#include "shaders/ps_composite_bytes_50.h"     /* present-time fullscreen blit */
#include "shaders/ps_composite_bytes_60.h"
#include "shaders/ps_shadow_bytes_50.h"        /* screen-space sun-shadow pass  */
#include "shaders/ps_shadow_bytes_60.h"
#include "shaders/ps_light_bytes_50.h"         /* deferred dynamic-light pass   */
#include "shaders/ps_light_bytes_60.h"
#include "shaders/ps_ssr_bytes_50.h"           /* screen-space reflections pass */
#include "shaders/ps_ssr_bytes_60.h"

#ifndef TD5_VERTEX_STRIDE
#define TD5_VERTEX_STRIDE 32   /* XYZRHW: float4 pos + BGRA diffuse + BGRA specular + float2 uv */
#endif

/* --- opaque handle bodies (d3d12-private; the d3d11 bodies in
 * d3d11_backend_priv.h carry ID3D11 members and are not usable here) --- */
struct BackendConstBuffer {
    ID3D12Resource *res;    /* UPLOAD-heap, persistent-mapped, 256-aligned */
    void           *mapped;
    UINT            size;   /* 256-aligned byte size                       */
    D3D12_GPU_VIRTUAL_ADDRESS gpu_va; /* last Update's per-frame ring slice (b1 anti-alias) */
};
struct BackendPixelShader {
    const void *bc;
    SIZE_T      len;
    int         id;    /* >= PS_COUNT: index into s_custom_ps for PSO cache keys */
};
struct BackendTexture {
    ID3D12Resource       *res;      /* DEFAULT-heap texture (NULL until created) */
    ID3D12Resource       *upload;   /* persistent UPLOAD staging (dynamic path)  */
    UINT                  srv_slot; /* permanent slot in s_srv_stage             */
    UINT                  rtv_slot; /* slot in s_tex_rtv_heap (has_rtv only)     */
    DXGI_FORMAT           fmt;
    UINT                  w, h;
    D3D12_RESOURCE_STATES rstate;
    int                   has_rtv;
    int                   valid;
    LONG                  ref;
    UINT                  gen;
    /* [SF FENCE MIPS 2026-08-10] coverage-preserving mipmaps for track cutout
     * pages. want_mips is set (via Backend_TextureRequestMips) by the platform
     * layer only for alpha-keyed race pages (transparency type 1/2); the upload
     * path then builds + uploads a full mip chain. mip_levels tracks the current
     * MipLevels of res (0/1 = single). mip_alpha_ref is the alpha_ref the page
     * draws with, used as the coverage-preservation target. */
    int                   want_mips;
    UINT                  mip_levels;
    int                   mip_alpha_ref;
};

/* --- render-core globals --- */
static ID3D12RootSignature  *s_root_sig;

static ID3D12DescriptorHeap *s_sampler_heap;     /* shader-visible, 4 samplers  */
static UINT                  s_sampler_size;

static ID3D12DescriptorHeap *s_srv_stage;        /* CPU heap: 1 SRV per texture */
static UINT                  s_srv_stage_size;
static UINT                  s_srv_stage_cap;
static UINT                  s_srv_stage_next;

static ID3D12DescriptorHeap *s_srv_ring;         /* shader-visible SRV ring     */
static UINT                  s_srv_ring_cap;
static UINT                  s_srv_ring_next;

static ID3D12DescriptorHeap *s_dsv_heap;         /* 2 DSVs: [0] writable, [1] read-only */
static UINT                  s_dsv_size;          /* DSV descriptor increment size */
static ID3D12Resource       *s_depth_tex;        /* R32_TYPELESS: DSV (D32) + SRV (R32) */
static UINT                  s_depth_srv_slot;    /* staging-heap slot of the R32_FLOAT depth SRV */
static D3D12_RESOURCE_STATES s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;

static ID3D12DescriptorHeap *s_tex_rtv_heap;     /* RTVs for render-target texs */
static UINT                  s_tex_rtv_size;
static UINT                  s_tex_rtv_cap;
static UINT                  s_tex_rtv_next;

/* Per-frame-in-flight persistent-mapped UPLOAD ring (VB/IB/CB bump allocator). */
#define D3D12_UPLOAD_RING_BYTES (32u * 1024u * 1024u)
static ID3D12Resource       *s_upload[D3D12_FRAME_COUNT];
static unsigned char        *s_upload_cpu[D3D12_FRAME_COUNT];
static UINT64                 s_upload_gpu[D3D12_FRAME_COUNT];   /* GPU VA base */
static UINT                   s_upload_off[D3D12_FRAME_COUNT];   /* bump cursor */

/* PSO cache: keyed on {vs, ps, blend, ds, raster, topology-type}. */
typedef struct { UINT64 key; ID3D12PipelineState *pso; } PSOEntry;
#define D3D12_PSO_CACHE_MAX 256
static PSOEntry s_pso_cache[D3D12_PSO_CACHE_MAX];
/* [round X item 4] a retired key: real keys use bits 0..22 only, so this never
 * matches a lookup. */
#define D3D12_PSO_KEY_DEAD (~(UINT64)0)
static int      s_pso_count;

/* Builtin pixel shaders indexed by PS_* (SM5.0 bytecode blobs). */
static BackendPixelShader s_builtin_ps[PS_COUNT];

/* Custom pixel shaders (SDF/vector UI, from Backend_CreatePixelShader), keyed by
 * id = PS_COUNT + index so d3d12_get_pso can cache their PSOs. */
#define D3D12_CUSTOM_PS_MAX 48
static BackendPixelShader *s_custom_ps[D3D12_CUSTOM_PS_MAX];
static int                 s_custom_ps_count;

/* [PSO CRASH CRUMB 2026-09-29] PSOs are built lazily from SM5.0 DXBC, which the
 * runtime converts to DXIL in dxilconv.dll on a shader-cache MISS (first run of
 * a new exe path/build). A dxilconv.dll null-deref (+0xB20DA, main thread,
 * selftest step race-r4-td6-circuit, first run per new build) left no clue
 * which PSO it was building. This records it; Backend_DumpCrashDiag prints it
 * (empty = no PSO creation was in flight). Written only at PSO creation. */
static char s_pso_crumb[160];

/* [H4 CRASH 2026-10-02] How many PSOs were built with the frame's command list
 * already open. Printed by Backend_DumpCrashDiag. s_cur_frame lives further
 * down (next to the draw rings), hence the accessor. */
static unsigned s_pso_midframe;
static unsigned s_cur_frame_draws(void);

/* [H4 CRASH 2026-10-02] ALWAYS-ON forensic sink -> log/gpu_d3d_debug.log,
 * flushed per line so it survives a force-kill.
 *
 * NOT WRAPPER_LOG: that is gated behind [Logging] Wrapper, which defaults to 0
 * ("very verbose: logs every ddraw_wrapper API call"), so anything written
 * through it is invisible in the configuration people actually play in -- which
 * is the only configuration this crash has ever happened in. Same lesson the
 * device-removal post-mortem learned on 2026-09-07 (see Backend_NoteDeviceRemoved:
 * three removals were investigated with one bare hr= line because the forensics
 * were opt-in). Reserved for RARE events: heap corruption, a refused PSO, and
 * the first few mid-frame PSO builds. */
static void d3d12_forensic(const char *fmt, ...);

/* Shared with d3d12_dxr.c (its blit/composite/denoise PSOs + RT state object). */
static unsigned s_dxr_pso_creates;   /* [round F FC item 5] DXR composite / compute PSO creations */
void d3d12_pso_crumb_set(const char *site, const void *bc, SIZE_T len)
{
    s_dxr_pso_creates++;
    UINT32 h = 2166136261u;
    SIZE_T i;
    const unsigned char *b = (const unsigned char *)bc;
    for (i = 0; b && i < len; i++) { h ^= b[i]; h *= 16777619u; }
    snprintf(s_pso_crumb, sizeof(s_pso_crumb), "%s len=%u fnv=%08X ptr=%p",
             site, (unsigned)len, (unsigned)h, bc);
}
void d3d12_pso_crumb_clear(void) { s_pso_crumb[0] = '\0'; }

static HRESULT d3d12_create_pso(const char *site, int ps_id, int blend, int ds, int gbuf,
                                const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pd,
                                ID3D12PipelineState **out)
{
    HRESULT hr;
    UINT32 h = 2166136261u;
    SIZE_T i;
    const unsigned char *b = (const unsigned char *)pd->PS.pShaderBytecode;
    for (i = 0; b && i < pd->PS.BytecodeLength; i++) { h ^= b[i]; h *= 16777619u; }
    snprintf(s_pso_crumb, sizeof(s_pso_crumb),
             "%s ps=%d blend=%d ds=%d gbuf=%d vs_len=%u ps_len=%u ps_fnv=%08X ps_ptr=%p npso=%d ncustom=%d",
             site, ps_id, blend, ds, gbuf, (unsigned)pd->VS.BytecodeLength,
             (unsigned)pd->PS.BytecodeLength, (unsigned)h, pd->PS.pShaderBytecode,
             s_pso_count, s_custom_ps_count);

    /* [H4 CRASH 2026-10-02] Validate the desc BEFORE handing it to the runtime.
     * The 2026-10-01 crash faulted inside CreateGraphicsPipelineState, and the
     * first thing to rule out next time is "we passed something malformed".
     * A bytecode pointer that is NULL while the length is non-zero, or a length
     * that is non-zero while the pointer is NULL, is exactly the shape a
     * use-after-free of a BackendPixelShader would take (d3d12_resolve_ps
     * reading a released s_custom_ps[] entry). Refusing the call turns that into
     * a skipped draw plus a named log line instead of a process-killing fault. */
    if (!g_d3d12.device) { d3d12_forensic("D3D12 PSO '%s' REFUSED: no device", site); return E_FAIL; }
    if (!pd->pRootSignature) { d3d12_forensic("D3D12 PSO '%s' REFUSED: null root signature (%s)", site, s_pso_crumb); s_pso_crumb[0] = '\0'; return E_INVALIDARG; }
    if ((pd->VS.pShaderBytecode == NULL) != (pd->VS.BytecodeLength == 0) ||
        (pd->PS.pShaderBytecode == NULL) != (pd->PS.BytecodeLength == 0)) {
        d3d12_forensic("D3D12 PSO '%s' REFUSED: torn shader bytecode vs=%p/%u ps=%p/%u (%s)",
                       site, pd->VS.pShaderBytecode, (unsigned)pd->VS.BytecodeLength,
                       pd->PS.pShaderBytecode, (unsigned)pd->PS.BytecodeLength, s_pso_crumb);
        s_pso_crumb[0] = '\0';
        return E_INVALIDARG;
    }

    /* [H4 CRASH 2026-10-02] Creating a PSO while the frame's command list is
     * OPEN is what the crash log caught us doing (draw 506 of ~850). It is legal
     * but it is also a multi-millisecond stall in the middle of recording, and
     * it is the single operation we want timestamped in the next post-mortem.
     * Counted + logged, not blocked: the alternative (skip the draw) would drop
     * the first frame of every new effect. */
    if (g_d3d12.frame_open) {
        s_pso_midframe++;
        /* Rate-limited: a pathological cache-miss loop must not fill the disk. */
        if (s_pso_midframe <= 16)
            d3d12_forensic("D3D12 PSO '%s' built MID-FRAME at present#%u draw=%u (%s)",
                           site, (unsigned)g_backend.present_count, s_cur_frame_draws(), s_pso_crumb);
    }

    d3d12_api_mark("CreateGraphicsPipelineState");
    { LARGE_INTEGER t0, t1, fq; double ms;   /* [round UA] PSO compile cost */
      QueryPerformanceCounter(&t0);
      hr = ID3D12Device_CreateGraphicsPipelineState(g_d3d12.device, pd, &IID_ID3D12PipelineState, (void **)out);
      QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
      ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
      Backend_NotePsoCompile(ms, g_d3d12.frame_open); }
    d3d12_api_done();
    s_pso_crumb[0] = '\0';
    return hr;
}

/* Persistent viewport + fog constant buffers (b0 VS / b0 PS). */
static BackendConstBuffer *s_viewport_cb;
static BackendConstBuffer *s_fog_cb;

/* Present-time fullscreen blit PSO (vs_fullscreen + ps_composite, no input
 * layout -- SV_VertexID triangle). Composites a surface texture to the swapchain. */
static ID3D12PipelineState *s_fsquad_pso;

/* Offscreen screen-space passes (shadow/light/SSR): their own root signature
 * (root CBV b0 + SRV table t0-t2 + static point-clamp sampler s0) and a tiny
 * PSO cache keyed by {PS bytecode, blend}. All are vs_fullscreen SV_VertexID
 * triangles rendering color-only (no DS) onto the swapchain with a pass blend. */
static ID3D12RootSignature *s_pass_root_sig;
typedef struct { const void *ps; int blend; ID3D12PipelineState *pso; } PassPSO;
static PassPSO s_pass_pso[8];
static int     s_pass_pso_count;
static BackendTexture *s_scene_copy;   /* SSR: CopyResource of the scene color (t2) */
/* [PAUSE RENDER CACHE 2026-09-29] Freeze-frame held ACROSS frames while the sim
 * is paused (see Backend_SceneSnapshot* below). Declared here, beside the SSR
 * copy it is modelled on, because d3d12_render_core_shutdown() releases it. */
static BackendTexture *s_pause_snap;
static int             s_pause_snap_valid;

/* Current draw state (selected into the next PSO / bindings). */
static int              s_cur_ps    = PS_MODULATE;
static int              s_cur_vs    = 0;              /* 0 = pretransformed      */
static BackendTexture  *s_cur_tex;
static BackendConstBuffer *s_cur_cb1;                 /* b1 SDF/FX (per-draw)    */
static D3D12_VIEWPORT   s_cur_vp;
static D3D12_RECT       s_cur_scissor;

/* Dedicated one-shot copy list (texture uploads outside the frame list). */
static ID3D12CommandAllocator    *s_copy_alloc;
static ID3D12GraphicsCommandList *s_copy_list;

/* 1x1 white texture: default SRV (stage slot 0) for untextured draws
 * (PS_MODULATE * white == vertex colour). */
static BackendTexture  *s_white_tex;
static BackendTexture  *s_black_tex;   /* 1x1 zero: gbuffer/scene-copy placeholder for passes */

/* [RT lighting P2a] G-buffer MRT: R8G8B8A8 normal (24b) + material id (8b),
 * written to SV_Target1 by the ps_*_g variants for z-writing opaque draws while
 * enabled. Produced here; the LOW deferred passes keep the placeholder (LOW
 * pixel-identical) -- consumption is gated behind HIGH in Phase 2b. */
static BackendTexture  *s_gbuffer_tex;
static unsigned s_ssr_frames, s_ssr_gbuf_frames;   /* [round F FB] Backend_SSRStats */
static int              s_gbuffer_enabled;   /* game requested it (per frame)     */
static int              s_gbuf_bound;        /* RT1 currently bound (reset/frame)  */
static ID3D12Resource  *s_sunvis_srv_res;    /* [RT2-P3] mask whose SRV is in ring slot 0 */
/* [round Y YI item 2] Soft particles: while set, the scene depth is bound READ-ONLY
 * (DSV slot 1, resource in DEPTH_READ|PIXEL_SHADER_RESOURCE) and draws bind its SRV
 * at t1 (root param 5) from ring slot s_soft_depth_ring. Cleared by
 * Backend_UnbindSceneDepthReadonly and defensively by every path that rebinds the
 * writable DSV (frame begin, fullscreen pass, RT pass end). */
static int              s_soft_depth_bound;
static UINT             s_soft_depth_ring;

/* [RT lighting P2b] HIGH mode: the deferred shadow/light passes run the RT
 * dispatch + composite instead of the screen-space march. Set per frame by the
 * game via Backend_RTSetMode(td5_rt_active()). */
static int              s_rt_mode;

/* forward decls (definitions below the device lifecycle) */
static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap *h, UINT idx, UINT size);
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap *h, UINT idx, UINT size);
static void d3d12_flush_uploads(void);
static void d3d12_diag(const char *fmt, ...);
static void d3d12_apply_render_scale(int *w, int *h);  /* [LOW-END PERF] render-scale */
static int  s_createdev_full_w = 0, s_createdev_full_h = 0; /* [LOW-END PERF] full window client at last CreateDevice */
static void d3d12_fullscreen_blit(BackendTexture *src);
static int  d3d12_gbuf_debug(void);

/* ---- plumbing that lived in the filtered-out d3d11 backend files -------- *
 * g_wrapper_rec (deferred pane-record thread-local; the d3d12 backend does not
 * use deferred contexts, so it stays NULL) + the WrapperClipper COM stub +
 * Backend_CaptureDebug (d3d11 photo-capture, n/a here). Backend-agnostic;
 * duplicated for the d3d12 lib -- becomes canonical when d3d11 is deleted in
 * Phase 6. */
__thread WrapperRecCtx *g_wrapper_rec = NULL;

void Backend_CaptureDebug(unsigned *out) { (void)out; }

typedef struct WrapperClipperVtbl WrapperClipperVtbl;
struct WrapperClipperVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(WrapperClipper *self, REFIID riid, void **ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(WrapperClipper *self);
    ULONG   (STDMETHODCALLTYPE *Release)(WrapperClipper *self);
    HRESULT (STDMETHODCALLTYPE *GetClipList)(WrapperClipper *self, RECT *rect, void *rgndata, DWORD *size);
    HRESULT (STDMETHODCALLTYPE *GetHWnd)(WrapperClipper *self, HWND *hwnd);
    HRESULT (STDMETHODCALLTYPE *Initialize)(WrapperClipper *self, void *ddraw, DWORD flags);
    HRESULT (STDMETHODCALLTYPE *IsClipListChanged)(WrapperClipper *self, BOOL *changed);
    HRESULT (STDMETHODCALLTYPE *SetClipList)(WrapperClipper *self, void *rgndata, DWORD flags);
    HRESULT (STDMETHODCALLTYPE *SetHWnd)(WrapperClipper *self, DWORD flags, HWND hwnd);
};
static HRESULT STDMETHODCALLTYPE Clipper_QueryInterface(WrapperClipper *self, REFIID riid, void **ppv)
{ (void)riid; if (!ppv) return E_POINTER; *ppv = self; InterlockedIncrement(&self->ref_count); return S_OK; }
static ULONG STDMETHODCALLTYPE Clipper_AddRef(WrapperClipper *self)
{ return (ULONG)InterlockedIncrement(&self->ref_count); }
static ULONG STDMETHODCALLTYPE Clipper_Release(WrapperClipper *self)
{ LONG ref = InterlockedDecrement(&self->ref_count); if (ref <= 0) { HeapFree(GetProcessHeap(), 0, self); return 0; } return (ULONG)ref; }
static HRESULT STDMETHODCALLTYPE Clipper_GetClipList(WrapperClipper *self, RECT *rect, void *rgndata, DWORD *size)
{ (void)self;(void)rect;(void)rgndata;(void)size; WRAPPER_STUB("Clipper::GetClipList"); }
static HRESULT STDMETHODCALLTYPE Clipper_GetHWnd(WrapperClipper *self, HWND *hwnd)
{ if (!hwnd) return E_POINTER; *hwnd = self->hwnd; return DD_OK; }
static HRESULT STDMETHODCALLTYPE Clipper_Initialize(WrapperClipper *self, void *ddraw, DWORD flags)
{ (void)self;(void)ddraw;(void)flags; WRAPPER_STUB("Clipper::Initialize"); }
static HRESULT STDMETHODCALLTYPE Clipper_IsClipListChanged(WrapperClipper *self, BOOL *changed)
{ (void)self; if (changed) *changed = FALSE; return DD_OK; }
static HRESULT STDMETHODCALLTYPE Clipper_SetClipList(WrapperClipper *self, void *rgndata, DWORD flags)
{ (void)self;(void)rgndata;(void)flags; WRAPPER_STUB("Clipper::SetClipList"); }
static HRESULT STDMETHODCALLTYPE Clipper_SetHWnd(WrapperClipper *self, DWORD flags, HWND hwnd)
{ (void)flags; self->hwnd = hwnd; return DD_OK; }
static WrapperClipperVtbl s_clipper_vtbl = {
    Clipper_QueryInterface, Clipper_AddRef, Clipper_Release, Clipper_GetClipList,
    Clipper_GetHWnd, Clipper_Initialize, Clipper_IsClipListChanged, Clipper_SetClipList, Clipper_SetHWnd,
};
WrapperClipper* WrapperClipper_Create(void)
{
    WrapperClipper *clip = (WrapperClipper*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WrapperClipper));
    if (!clip) return NULL;
    clip->vtbl = (void*)&s_clipper_vtbl;
    clip->ref_count = 1;
    clip->hwnd = NULL;
    return clip;
}

/* ---- helpers ----------------------------------------------------------- */

static D3D12_CPU_DESCRIPTOR_HANDLE d3d12_rtv_handle(UINT i)
{
    /* mingw's C binding returns the handle struct by value (WIDL aggregate-return
     * wrapper), not via an out-param. */
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    /* Call the vtable directly: mingw's COBJMACRO for this aggregate-return
     * method needs WIDL_C_INLINE_WRAPPERS (which would rewrite every COM macro).
     * The raw vtable entry takes the out-param pointer. */
    g_d3d12.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g_d3d12.rtv_heap, &h);
    h.ptr += (SIZE_T)i * g_d3d12.rtv_size;
    return h;
}

/* CPU-agnostic forensics/env used by this file (the D3D11 versions live in the
 * filtered-out d3d11_backend files, so the d3d12 lib needs its own). */
int d3d12_shader_dxil(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("TD5RE_SHADER_DXIL");
        cached = (e && e[0] == '0') ? 0 : 1;
        WRAPPER_LOG("D3D12 shader set: %s (TD5RE_SHADER_DXIL)", cached ? "SM6.0 DXIL" : "SM5.0 DXBC");
    }
    return cached;
}
int Backend_ShaderDXIL(void) { return d3d12_shader_dxil(); }

int Backend_D3DDebugEnabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("TD5RE_D3D_DEBUG");
        cached = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return cached;
}

/* ---- frame forensics (crash/TDR post-mortem, ported from d3d11 backend) ----
 * A 256-deep draw ring + a 16-present history, dumped on a device-hung debug
 * event and appended to the SEH crash file. Pure CPU bookkeeping (no GPU state)
 * -> golden-safe. The per-vertex extent/NaN scan (NoteVerts) is the only costly
 * part, so on D3D12 it is gated on the debug flag; the cheap draw-ring +
 * per-present counters are always on. */
#define TD5_DRAW_RING 256
typedef struct {
    unsigned       vcount, icount;
    unsigned short prim;
    unsigned char  indexed;
    unsigned       gen;
    const void    *srv;
} TD5DrawRec;
static TD5DrawRec s_draw_ring[TD5_DRAW_RING];
static unsigned s_draw_head, s_draw_total, s_draw_max_icount, s_draw_max_vcount;

#define TD5_FRAME_HIST 16
typedef struct {
    unsigned draws, verts, present;
    float min_x, max_x, min_y, max_y;
    unsigned nan_verts;
} TD5FrameStat;
static TD5FrameStat s_frame_hist[TD5_FRAME_HIST];
static unsigned s_frame_hist_head;
static TD5FrameStat s_cur_frame = { 0, 0, 0, 1e30f, -1e30f, 1e30f, -1e30f, 0 };
static unsigned s_cur_frame_draws(void) { return s_cur_frame.draws; }

/* ---- D3D12 CALL WATCH ---------------------------------------------------
 *
 * [H4 CRASH 2026-10-02] A 10-minute RT HIGH play session died with
 * 0xC0000005 reading address 0 at D3D12Core.dll+0x1EF94 (main thread,
 * device_removed=0, present #103344, mid-frame at draw 506 of ~850).
 *
 * WHAT WAS PROVEN from that crash.log + a disassembly of D3D12Core:
 *   - pso_in_flight was NON-EMPTY, and d3d12_create_pso sets that crumb on the
 *     line before ID3D12Device_CreateGraphicsPipelineState and clears it on the
 *     line after -- so the faulting call WAS CreateGraphicsPipelineState, for
 *     "draw ps=16 blend=1 ds=2 gbuf=0" (ps_id 16 = PS_COUNT+8 = the 9th custom
 *     pixel shader, which the engine log shows was registered one line earlier:
 *     the procedural FX 'rain' shader, created on the first rain frame).
 *   - the faulting function (RVA 0x1EF3C..0x1F001) is a hash-map lookup:
 *     AcquireSRWLockShared -> FNV-1a/hash_combine over a 20-byte key ->
 *     bucket walk.  RBX and RBP were device+0x9E8 / device+0x860, i.e. the map
 *     and its lock live INSIDE the ID3D12Device object.
 *   - the faulting instruction is `cmp (%rcx),%r9` with RCX = node->key, i.e. a
 *     node already linked into the bucket chain had a NULL key pointer.
 *     Our own key was dereferenced successfully one instruction earlier, so the
 *     arguments we passed were NOT the direct cause, and the read was correctly
 *     serialised under D3D12Core's own shared lock.
 *   => the runtime's internal cache was already corrupt when we called in.
 *      The port's malloc/free and the wrapper's HeapAlloc(GetProcessHeap())
 *      share the process heap with D3D12Core's own allocations, so a heap
 *      overrun anywhere in TD5RE can damage one of these nodes.  WHICH writer
 *      corrupts it is NOT proven -- these breadcrumbs exist to name it next time.
 *
 * This ring records the last few NON-per-draw D3D12 calls the wrapper makes
 * (object create/release -- the per-draw traffic is already covered by DRAW
 * WATCH), plus the one currently in flight.  Cost is a strncpy on calls that
 * already cost microseconds, so it is in RELEASE builds too: the crash we are
 * chasing only shows up in long real play sessions, never under a harness. */
/* 64, not 24: texture create/release is bursty during scenery streaming, so a
 * short ring fills with one fraction of one frame's texture traffic and loses
 * the rare shader/PSO events that are the point. 64 * 56 B is ~3.5 KB static. */
#define TD5_APIMARK_RING 64
typedef struct { char tag[40]; unsigned present, draws, gen; } TD5ApiMark;
static TD5ApiMark s_apimark_ring[TD5_APIMARK_RING];
static unsigned   s_apimark_head, s_apimark_total;
/* Non-empty while a tracked call has not returned -- names the call directly in
 * crash.log instead of leaving the next investigator to disassemble D3D12Core. */
static char       s_api_inflight[40];

/* Ring-only breadcrumb: "this happened", no in-flight claim. Use at object
 * create/release sites, which have many return paths -- pairing an exit call
 * onto each of them would rot the first time someone adds an early return. */
void d3d12_api_note(const char *tag)
{
    TD5ApiMark *m = &s_apimark_ring[s_apimark_head % TD5_APIMARK_RING];
    if (tag) { strncpy(m->tag, tag, sizeof(m->tag) - 1); m->tag[sizeof(m->tag) - 1] = 0; }
    else m->tag[0] = 0;
    m->present = (unsigned)g_backend.present_count;
    m->draws   = s_cur_frame.draws;
    m->gen     = g_backend.device_generation;
    s_apimark_head++; s_apimark_total++;
}

/* Ring + in-flight tag. ONLY for a call bracketed by d3d12_api_done() on every
 * path, so a non-empty s_api_inflight in crash.log genuinely means "we were
 * inside this call when the process died". */
void d3d12_api_mark(const char *tag)
{
    d3d12_api_note(tag);
    if (tag) { strncpy(s_api_inflight, tag, sizeof(s_api_inflight) - 1); s_api_inflight[sizeof(s_api_inflight) - 1] = 0; }
    else s_api_inflight[0] = '\0';
}
void d3d12_api_done(void) { s_api_inflight[0] = '\0'; }

/* ---- PROCESS-HEAP INTEGRITY PROBE ---------------------------------------
 *
 * [H4 CRASH 2026-10-02] Opt-in bisection tool for the corruption above.
 * TD5RE_HEAPCHECK=N runs HeapValidate(GetProcessHeap()) every N presents and
 * logs LOUDLY the first time it fails, naming the present# -- which turns "it
 * died after 10 minutes somewhere" into a bounded window to bisect.
 *
 * DEFAULT OFF (0): HeapValidate walks every block in the heap, so at TD5RE's
 * allocation count it costs tens of milliseconds and would wreck frame pacing.
 * N=600 (~4 s at 165 FPS) is a usable setting for a diagnostic run.
 * A pass proves nothing (corruption can sit in a free block's user data); a
 * FAILURE is conclusive and is what we are fishing for. */
static int      s_heapchk_every = -1;   /* -1 = unread, 0 = off */
static unsigned s_heapchk_runs;
static unsigned s_heapchk_fail_present;  /* 0 = never failed */
static int      s_heapchk_failed;

static void d3d12_heapcheck_tick(void)
{
    if (s_heapchk_every < 0) {
        const char *e = getenv("TD5RE_HEAPCHECK");
        s_heapchk_every = (e && e[0]) ? atoi(e) : 0;
        if (s_heapchk_every < 0) s_heapchk_every = 0;
        if (s_heapchk_every) d3d12_forensic("D3D12 heapcheck ON: HeapValidate every %d presents", s_heapchk_every);
    }
    if (!s_heapchk_every || s_heapchk_failed) return;
    if ((unsigned)g_backend.present_count % (unsigned)s_heapchk_every) return;
    s_heapchk_runs++;
    if (!HeapValidate(GetProcessHeap(), 0, NULL)) {
        s_heapchk_failed = 1;
        s_heapchk_fail_present = (unsigned)g_backend.present_count;
        d3d12_forensic("D3D12 *** PROCESS HEAP CORRUPT *** first seen at present#%u "
                       "(after %u clean checks, every %d presents) -- see the D3D12 CALL WATCH "
                       "in crash.log for the surrounding object traffic",
                       s_heapchk_fail_present, s_heapchk_runs - 1, s_heapchk_every);
    } else if (s_heapchk_runs == 1 || (s_heapchk_runs % 64) == 0) {
        /* Liveness heartbeat. A probe that only ever logs on failure is
         * indistinguishable from a probe that never ran -- which is exactly how
         * the first cut of these diagnostics went out through WRAPPER_LOG and
         * printed nothing. The first check and every 64th prove it is alive
         * without filling the log. */
        d3d12_forensic("D3D12 heapcheck: clean (check #%u at present#%u)",
                       s_heapchk_runs, (unsigned)g_backend.present_count);
    }
}

#define TD5_PRESENT_SENTINEL 0xFFFFu

void Backend_NoteVerts(const void *verts, unsigned vert_count, unsigned stride)
{
    const unsigned char *p = (const unsigned char *)verts;
    unsigned i;
    /* Costly (scans every vertex) -> only when hunting a TDR. */
    if (!Backend_D3DDebugEnabled() || !p || stride < 8) return;
    for (i = 0; i < vert_count; i++, p += stride) {
        float x = ((const float *)(const void *)p)[0];
        float y = ((const float *)(const void *)p)[1];
        if (x != x || y != y) { s_cur_frame.nan_verts++; continue; }
        if (x < s_cur_frame.min_x) s_cur_frame.min_x = x;
        if (x > s_cur_frame.max_x) s_cur_frame.max_x = x;
        if (y < s_cur_frame.min_y) s_cur_frame.min_y = y;
        if (y > s_cur_frame.max_y) s_cur_frame.max_y = y;
    }
}

void Backend_NoteDraw(unsigned prim, unsigned vcount, unsigned icount, int indexed)
{
    TD5DrawRec *r = &s_draw_ring[s_draw_head % TD5_DRAW_RING];
    s_cur_frame.draws++;
    s_cur_frame.verts += vcount;
    r->vcount = vcount; r->icount = icount;
    r->prim = (unsigned short)prim; r->indexed = (unsigned char)indexed;
    r->gen = g_backend.device_generation;
    r->srv = (const void *)s_cur_tex;
    s_draw_head++; s_draw_total++;
    if (icount > s_draw_max_icount) s_draw_max_icount = icount;
    if (vcount > s_draw_max_vcount) s_draw_max_vcount = vcount;
}

/* RT work crumbs (RTMARK:*) for the TDR post-mortem: a small ring of the last
 * RT operations in flight, dumped alongside the draw watch in crash.log. */
#define TD5_RTMARK_RING 32
typedef struct { char tag[24]; unsigned present, gen; } TD5RTMark;
static TD5RTMark s_rtmark_ring[TD5_RTMARK_RING];
static unsigned  s_rtmark_head, s_rtmark_total;

/* ---- GPU TIMESTAMPS on the RT marks (TD5RE_RT_TIMESTAMPS=1, dev only) -------
 *
 * WHY. The RT marks above record only present_count + device_generation, so they
 * give ORDER but no cost, and the in-place restart wedge is a COST problem: one
 * Present blocks ~4.9 s and trips the 2 s watchdog. Attributing that to a
 * specific GPU operation (tlas_build vs blas_build vs the first real dispatch_*)
 * is what the marks could not answer.
 *
 * ⚠️ WHY THERE IS NO EXTRA FENCE WAIT HERE. This fault is a Heisenbug: every
 * observer that synchronises the GPU HIDES it (arming framedump capture took the
 * failure rate from 8/8 to 1/8; TD5RE_RT_DIAG=1 hid it too). So this must not add
 * a wait of its own. It doesn't: timestamps are resolved into a per-frame-slot
 * readback buffer at frame end, and read back only when that slot comes round
 * again, by which point d3d12_frame_present's EXISTING
 * d3d12_wait_value(fence_values[frame_index]) has already guaranteed the work
 * finished. Zero added synchronisation -- the numbers are trustworthy because
 * measuring does not change the thing measured. Do not "simplify" this by
 * waiting on the fence right after Resolve.
 *
 * Deltas are reported against the FIRST mark of the frame, plus a per-mark step,
 * so a single dominant operation stands out immediately. */
#define TD5_RTTS_SLOTS 64   /* [round UA] 32 -> 64: per-pass stamps x 2 panes */
static ID3D12QueryHeap *s_rtts_heap;
static ID3D12Resource  *s_rtts_rb[D3D12_FRAME_COUNT];
static char             s_rtts_tag[D3D12_FRAME_COUNT][TD5_RTTS_SLOTS][24];
static UINT             s_rtts_count[D3D12_FRAME_COUNT];   /* marks recorded this frame */
static UINT             s_rtts_pending[D3D12_FRAME_COUNT]; /* marks awaiting readback   */
static UINT64           s_rtts_freq;
static int              s_rtts_on = -1;
static double           s_rtts_slow_ms;   /* wall-clock cost of the last slow present */
static LARGE_INTEGER    s_rtts_t0;        /* wall clock at submit, for that measure   */
static UINT64           s_rtts_last_end;  /* previous frame's final GPU tick          */
static int              s_rtts_have_last;
static double           s_rtts_gap_ms;    /* GPU idle gap before this frame (-1 = n/a) */

/* Defined with the fence helpers further down; the forced drain below needs it. */
static void d3d12_wait_value(UINT64 v);

/* [round F FC item 4] The lighting benchmark (td5_rt_bench.c) turns the per-pass summary (mode 2) on for its
 * measuring window when the env did not, and back off after; s_rtts_env keeps the env's own mode. */
static int s_rtts_env = -1;
static int    s_bench_on;
static float *s_bench_rt, *s_bench_tot;
static int    s_bench_n;
#define BENCH_MAX 4096
static int rtts_enabled(void)
{
    if (s_rtts_on < 0) {
        const char *e = getenv("TD5RE_RT_TIMESTAMPS");
        /* 1 = slow-frame mark log (original); 2 = [round UA] per-pass summary:
         * explicit Backend_RTStamp() boundaries, aggregated per tag for
         * Backend_GpuStatsDump (TD5RE_FRAMESTATS writes it). */
        s_rtts_on = (e && e[0] == '1') ? 1 : (e && e[0] == '2') ? 2 : 0;
        s_rtts_env = s_rtts_on;
    }
    return s_rtts_on;
}

/* ⚠️ THIS LOGGER IS PART OF THE MEASUREMENT. The first version did
 * fopen+fflush+fclose per LINE and logged every frame over 1 ms -- 31891 lines in
 * one run -- and that alone was enough to make the wedge vanish (HEALTHY, 0.0 s
 * stall). It became the third observer to hide the fault, after framedump capture
 * and TD5RE_RT_DIAG. So: keep ONE handle open, never flush per line, and only
 * write frames that are actually pathological (TD5RE_RT_TS_MS, default 50 ms).
 * A quiet run should produce a handful of lines, not tens of thousands. */
static FILE *s_rtts_f;

static void rtts_log(const char *fmt, ...)
{
    va_list ap;
    if (!s_rtts_f) {
        s_rtts_f = fopen("log/rt_timestamps.log", "a");
        if (!s_rtts_f) return;
    }
    va_start(ap, fmt); vfprintf(s_rtts_f, fmt, ap); va_end(ap);
    fputc('\n', s_rtts_f);
}

/* Only frames at least this slow get written (ms). */
static double rtts_threshold_ms(void)
{
    static double s_ms = -1.0;
    if (s_ms < 0.0) {
        const char *e = getenv("TD5RE_RT_TS_MS");
        s_ms = (e && e[0]) ? atof(e) : 50.0;
        if (s_ms < 0.0) s_ms = 0.0;
    }
    return s_ms;
}

static int rtts_ensure(void)
{
    D3D12_QUERY_HEAP_DESC qd;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC bd;
    UINT i;

    if (s_rtts_heap) return 1;
    if (!g_d3d12.device || !g_d3d12.queue) return 0;

    ZeroMemory(&qd, sizeof(qd));
    qd.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = TD5_RTTS_SLOTS * D3D12_FRAME_COUNT;
    if (FAILED(ID3D12Device_CreateQueryHeap(g_d3d12.device, &qd, &IID_ID3D12QueryHeap,
                                            (void **)&s_rtts_heap))) {
        rtts_log("timestamp query heap FAILED -- disabling");
        s_rtts_on = 0;
        return 0;
    }
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_READBACK;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = TD5_RTTS_SLOTS * sizeof(UINT64); bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (i = 0; i < D3D12_FRAME_COUNT; i++) {
        if (FAILED(ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&s_rtts_rb[i]))) {
            rtts_log("timestamp readback[%u] FAILED -- disabling", i);
            s_rtts_on = 0;
            return 0;
        }
    }
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(g_d3d12.queue, &s_rtts_freq)) || !s_rtts_freq) {
        rtts_log("GetTimestampFrequency FAILED -- disabling");
        s_rtts_on = 0;
        return 0;
    }
    rtts_log("--- rt timestamps armed (freq=%llu Hz, %d slots/frame) ---",
             (unsigned long long)s_rtts_freq, TD5_RTTS_SLOTS);
    return 1;
}

/* Record one timestamp into this frame's slot run. Shared by the RT marks and by
 * the whole-frame brackets below, so a frame's total GPU span and its RT portion
 * are measured on the same clock and are directly comparable. */
static void rtts_stamp(const char *tag)
{
    UINT fi, n;
    if (!rtts_enabled() || !g_d3d12.frame_open || !g_d3d12.list) return;
    if (!rtts_ensure()) return;
    fi = g_d3d12.frame_index;
    n  = s_rtts_count[fi];
    if (n >= TD5_RTTS_SLOTS) return;
    strncpy(s_rtts_tag[fi][n], tag ? tag : "", sizeof(s_rtts_tag[fi][n]) - 1);
    s_rtts_tag[fi][n][sizeof(s_rtts_tag[fi][n]) - 1] = 0;
    ID3D12GraphicsCommandList_EndQuery(g_d3d12.list, s_rtts_heap,
        D3D12_QUERY_TYPE_TIMESTAMP, fi * TD5_RTTS_SLOTS + n);
    s_rtts_count[fi] = n + 1;
}

/* Called at frame open: this slot's marks start fresh, and the FIRST stamp
 * brackets the whole frame.
 *
 * WHY THE BRACKETS EXIST. The RT marks alone showed 0.13 ms of ray-tracing work
 * on a frame that cost 4859 ms of CPU wall time -- but they only bracket the RT
 * ops, so they could not say whether the rest of the frame's GPU work (the track
 * and actor draws, texture uploads, the blit) was the expensive part. These two
 * stamps close that gap: "*frame_begin" is the first command recorded and
 * "*frame_end" the last, so their span is ALL GPU work in the frame. If that span
 * is also small, no submitted GPU work is slow and the stall is CPU/driver side. */
static void rtts_frame_begin(UINT fi)
{
    if (!rtts_enabled()) return;
    s_rtts_count[fi] = 0;
    rtts_stamp("*frame_begin");
}

/* Called just before the command list is closed: close the bracket, then stage
 * this frame's stamps. The Resolve must follow the last EndQuery. */
static void rtts_frame_end(UINT fi)
{
    if (!rtts_enabled() || !s_rtts_heap || !g_d3d12.list) return;
    rtts_stamp("*frame_end");
    if (!s_rtts_count[fi]) { s_rtts_pending[fi] = 0; return; }
    ID3D12GraphicsCommandList_ResolveQueryData(g_d3d12.list, s_rtts_heap,
        D3D12_QUERY_TYPE_TIMESTAMP, fi * TD5_RTTS_SLOTS, s_rtts_count[fi],
        s_rtts_rb[fi], 0);
    s_rtts_pending[fi] = s_rtts_count[fi];
}

/* Force-report a slot's stamps regardless of the ms threshold. Used only after a
 * present has ALREADY blocked pathologically long: the damage is done by then, so
 * the wait this implies cannot mask the fault it is measuring. Without this the
 * wedge frame is never seen at all -- its slot never comes round again, because
 * the process dies during device-lost recovery first (observed: a whole run
 * produced only the "armed" header). */
static void rtts_drain_forced(UINT fi);

/* ---- [round UA 2026-11-08] GPU per-pass SUMMARY (TD5RE_RT_TIMESTAMPS=2) -----
 * Each stamp's STEP (ticks since the previous stamp of the same frame) is the
 * GPU time of the work recorded between the two stamps, so stamps are placed
 * at pass BOUNDARIES: "pre.<x>" closes whatever ran before pass x (raster,
 * HUD...), "rt.<x>.<stage>" closes a stage of RT pass x. Steps are summed per
 * tag per frame and kept per frame, so Backend_GpuStatsDump can report
 * percentiles (spikes), not just means. "*total" = first..last stamp span =
 * all GPU work of the frame; "*rt" = sum of every "rt.*" step. VRAM usage vs
 * the OS budget (IDXGIAdapter3::QueryVideoMemoryInfo, LOCAL segment) is
 * sampled every 30 presents while summary mode is on. */
#define GSTAT_TAGS   48
#define GSTAT_FRAMES 30000
typedef struct { char tag[24]; float *ms; int n; } GStat;
static GStat  s_gstat[GSTAT_TAGS];
static int    s_gstat_count;
static UINT64 s_vram_peak, s_vram_budget_min = ~0ull, s_vram_budget_last, s_vram_usage_last;
static int    s_vram_samples;

static GStat *gstat_get(const char *tag)
{
    int i;
    for (i = 0; i < s_gstat_count; i++) if (!strcmp(s_gstat[i].tag, tag)) return &s_gstat[i];
    if (s_gstat_count >= GSTAT_TAGS) return NULL;
    {
        GStat *g = &s_gstat[s_gstat_count];
        g->ms = (float *)calloc(GSTAT_FRAMES, sizeof(float));
        if (!g->ms) return NULL;
        strncpy(g->tag, tag, sizeof(g->tag) - 1); g->tag[sizeof(g->tag) - 1] = 0;
        g->n = 0;
        s_gstat_count++;
        return g;
    }
}

static void gstat_vram_sample(void)
{
    static IDXGIAdapter3 *s_ad3; static int s_tried;
    DXGI_QUERY_VIDEO_MEMORY_INFO vi;
    if (!s_tried) {
        IDXGIFactory4 *fac = NULL; LUID luid;
        s_tried = 1;
        if (g_d3d12.device && SUCCEEDED(CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&fac))) {
            IDXGIAdapter1 *a1 = NULL;
            g_d3d12.device->lpVtbl->GetAdapterLuid(g_d3d12.device, &luid);
            if (SUCCEEDED(IDXGIFactory4_EnumAdapterByLuid(fac, luid, &IID_IDXGIAdapter1, (void **)&a1)) && a1) {
                IDXGIAdapter1_QueryInterface(a1, &IID_IDXGIAdapter3, (void **)&s_ad3);
                IDXGIAdapter1_Release(a1);
            }
            IDXGIFactory4_Release(fac);
        }
    }
    if (!s_ad3) return;
    ZeroMemory(&vi, sizeof(vi));
    if (FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(s_ad3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi))) return;
    s_vram_usage_last = vi.CurrentUsage; s_vram_budget_last = vi.Budget;
    if (vi.CurrentUsage > s_vram_peak) s_vram_peak = vi.CurrentUsage;
    if (vi.Budget && vi.Budget < s_vram_budget_min) s_vram_budget_min = vi.Budget;
    s_vram_samples++;
}

/* [round F FC item 4] Lighting benchmark window. on = 1: per-pass GPU stamps on (mode 2, the existing
 * TD5RE_RT_TIMESTAMPS=2 path: same query heap, same readback, no new state), sample list cleared; on = 0:
 * stamps back to the env's mode. Samples are per rendered frame, read when the frame's slot comes round
 * (two frames late), so a caller discards the frames straight after a settings change by reopening. */
void Backend_RTBenchWindow(int on)
{
    UINT i;
    (void)rtts_enabled();               /* latch the env mode first */
    if (on) {
        if (!s_bench_rt) {
            s_bench_rt  = (float *)calloc(BENCH_MAX, sizeof(float));
            s_bench_tot = (float *)calloc(BENCH_MAX, sizeof(float));
        }
        s_bench_n = 0;
        if (s_rtts_on != 2) {
            for (i = 0; i < D3D12_FRAME_COUNT; i++) s_rtts_pending[i] = 0;   /* no stale slot from an older mode */
            s_rtts_on = 2;
        }
        s_bench_on = (s_bench_rt && s_bench_tot) ? 1 : 0;
    } else {
        s_bench_on = 0;
        if (s_rtts_on != s_rtts_env) {
            for (i = 0; i < D3D12_FRAME_COUNT; i++) s_rtts_pending[i] = 0;
            s_rtts_on = s_rtts_env < 0 ? 0 : s_rtts_env;
        }
    }
}

/* [round G GD item 1] Whole-frame GPU time for the free-roam RT radius controller (td5_rt.c). Mode 3 = only the
 * two frame brackets (*frame_begin / *frame_end) per frame, no RT marks, no log: two timestamp queries and one
 * resolve a frame. Every mode pushes each read-back frame's span into a small ring the caller drains. on = 1 turns
 * mode 3 on when no other mode is (idempotent: the lighting benchmark's window restores the env's mode when it
 * closes, so the caller re-asserts it); on = 0 drops mode 3 back to the env's mode. */
#define GFRAME_RING 256
static float    s_gframe[GFRAME_RING];
static unsigned s_gframe_head, s_gframe_tail;
static void gframe_push(float ms)
{
    if (ms < 0.0f) return;
    s_gframe[s_gframe_head++ % GFRAME_RING] = ms;
    if (s_gframe_head - s_gframe_tail > GFRAME_RING) s_gframe_tail = s_gframe_head - GFRAME_RING;
}
void Backend_GpuFrameTiming(int on)
{
    UINT i;
    (void)rtts_enabled();               /* latch the env mode first */
    if (on && s_rtts_on == 0) {
        for (i = 0; i < D3D12_FRAME_COUNT; i++) s_rtts_pending[i] = 0;
        s_rtts_on = 3;
    } else if (!on && s_rtts_on == 3) {
        for (i = 0; i < D3D12_FRAME_COUNT; i++) s_rtts_pending[i] = 0;
        s_rtts_on = s_rtts_env < 0 ? 0 : s_rtts_env;
    }
}
int Backend_GpuFrameMsTake(float *out, int max)
{
    int n = 0;
    while (s_gframe_tail != s_gframe_head && n < max) out[n++] = s_gframe[s_gframe_tail++ % GFRAME_RING];
    s_gframe_tail = s_gframe_head;
    return n;
}

static int bench_cmpf(const void *a, const void *b)
{ float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

/* Percentiles of the window so far. Returns the sample count (0 = none: outputs untouched). */
int Backend_RTBenchStats(float *rt_p50, float *rt_p95, float *total_p95)
{
    float *t;
    int n = s_bench_n;
    if (n <= 0 || !s_bench_rt) return 0;
    t = (float *)malloc((size_t)n * sizeof(float));
    if (!t) return 0;
    memcpy(t, s_bench_rt, (size_t)n * sizeof(float));
    qsort(t, (size_t)n, sizeof(float), bench_cmpf);
    if (rt_p50) *rt_p50 = t[(int)(0.50 * (n - 1) + 0.5)];
    if (rt_p95) *rt_p95 = t[(int)(0.95 * (n - 1) + 0.5)];
    memcpy(t, s_bench_tot, (size_t)n * sizeof(float));
    qsort(t, (size_t)n, sizeof(float), bench_cmpf);
    if (total_p95) *total_p95 = t[(int)(0.95 * (n - 1) + 0.5)];
    free(t);
    return n;
}

/* [round F FC] Local-segment VRAM usage / OS budget, on demand (any timestamp mode). 1 = valid. The RT
 * free-roam feed polls it every ~2 s to bound its own growth (fallback to LOW near the budget). */
int Backend_VramInfo(unsigned long long *usage, unsigned long long *budget)
{
    int before = s_vram_samples;
    gstat_vram_sample();
    if (s_vram_samples == before) return 0;
    if (usage)  *usage  = (unsigned long long)s_vram_usage_last;
    if (budget) *budget = (unsigned long long)s_vram_budget_last;
    return 1;
}

static void gstat_frame(UINT fi, const UINT64 *ts, UINT n)
{
    /* Per-frame sums (one frame's tags are few; linear search is fine). */
    struct { const char *tag; double ms; } acc[TD5_RTTS_SLOTS + 2];
    int na = 0, j; UINT i;
    double rt = 0.0, inv = 1000.0 / (double)s_rtts_freq;
    static unsigned s_frames;
    if (n < 2) return;
    for (i = 1; i < n; i++) {
        const char *tag = s_rtts_tag[fi][i];
        double step = (double)(ts[i] - ts[i - 1]) * inv;
        if (!strncmp(tag, "rt.", 3)) rt += step;
        for (j = 0; j < na; j++) if (!strcmp(acc[j].tag, tag)) { acc[j].ms += step; break; }
        if (j == na) { acc[na].tag = tag; acc[na].ms = step; na++; }
    }
    acc[na].tag = "*total"; acc[na].ms = (double)(ts[n - 1] - ts[0]) * inv; na++;
    acc[na].tag = "*rt";    acc[na].ms = rt; na++;
    if (s_bench_on && s_bench_rt && s_bench_n < BENCH_MAX) {   /* [round F FC item 4] */
        s_bench_rt[s_bench_n]  = (float)rt;
        s_bench_tot[s_bench_n] = (float)((double)(ts[n - 1] - ts[0]) * inv);
        s_bench_n++;
    }
    for (j = 0; j < na; j++) {
        GStat *g = gstat_get(acc[j].tag);
        if (g && g->n < GSTAT_FRAMES) g->ms[g->n++] = (float)acc[j].ms;
    }
    if ((s_frames++ % 30u) == 0u) gstat_vram_sample();
}

static int gstat_cmp(const void *a, const void *b)
{ float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

/* [round UA] PSO / state-object compile accounting (always on, ~free). */
static unsigned s_psoc_n, s_psoc_mid;
static double   s_psoc_ms, s_psoc_max, s_psoc_mid_ms;
void Backend_NotePsoCompile(double ms, int midframe)
{
    s_psoc_n++; s_psoc_ms += ms;
    if (ms > s_psoc_max) s_psoc_max = ms;
    if (midframe) { s_psoc_mid++; s_psoc_mid_ms += ms; }
}

void Backend_GpuStatsDump(const char *path)
{
    FILE *f; int i;
    if (!path) return;
    gstat_vram_sample();
    f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "pso_compiles n=%u total=%.1f ms max=%.1f ms; mid-frame n=%u total=%.1f ms\n",
            s_psoc_n, s_psoc_ms, s_psoc_max, s_psoc_mid, s_psoc_mid_ms);
    if (s_vram_samples)
        fprintf(f, "vram_local usage_now=%llu MB peak=%llu MB budget_now=%llu MB budget_min=%llu MB samples=%d\n",
                (unsigned long long)(s_vram_usage_last >> 20), (unsigned long long)(s_vram_peak >> 20),
                (unsigned long long)(s_vram_budget_last >> 20),
                (unsigned long long)((s_vram_budget_min == ~0ull ? 0 : s_vram_budget_min) >> 20), s_vram_samples);
    if (!s_gstat_count) {
        fprintf(f, "gpu: no per-pass stamps (run with TD5RE_RT_TIMESTAMPS=2)\n");
    } else {
        unsigned frames = 0;
        for (i = 0; i < s_gstat_count; i++) if (!strcmp(s_gstat[i].tag, "*total")) frames = (unsigned)s_gstat[i].n;
        fprintf(f, "gpu_ms per tag (step since previous stamp, summed per frame; frames_with_tag/%u):\n", frames);
        fprintf(f, "  %-22s %6s %7s %7s %7s %7s %7s\n", "tag", "frames", "mean", "p50", "p95", "p99", "max");
        for (i = 0; i < s_gstat_count; i++) {
            GStat *g = &s_gstat[i];
            float *srt; double sum = 0.0; int k;
            if (g->n <= 0) continue;
            srt = (float *)malloc(sizeof(float) * (size_t)g->n);
            if (!srt) continue;
            memcpy(srt, g->ms, sizeof(float) * (size_t)g->n);
            qsort(srt, (size_t)g->n, sizeof(float), gstat_cmp);
            for (k = 0; k < g->n; k++) sum += srt[k];
            fprintf(f, "  %-22s %6d %7.3f %7.3f %7.3f %7.3f %7.3f\n", g->tag, g->n, sum / g->n,
                    srt[(int)(0.50 * (g->n - 1) + 0.5)], srt[(int)(0.95 * (g->n - 1) + 0.5)],
                    srt[(int)(0.99 * (g->n - 1) + 0.5)], srt[g->n - 1]);
            free(srt);
        }
    }
    fclose(f);
}

/* Called AFTER the present path's existing wait on this slot's fence, so the
 * data is complete without us adding any synchronisation. */
static void rtts_drain_ex(UINT fi, int force, double present_ms)
{
    UINT64 *ts = NULL;
    D3D12_RANGE rd;
    UINT n = s_rtts_pending[fi], i;
    double total_ms;

    if (!rtts_enabled() || !n || !s_rtts_rb[fi]) return;
    s_rtts_pending[fi] = 0;
    rd.Begin = 0; rd.End = n * sizeof(UINT64);
    if (FAILED(ID3D12Resource_Map(s_rtts_rb[fi], 0, &rd, (void **)&ts)) || !ts) return;

    total_ms = 1000.0 * (double)(ts[n - 1] - ts[0]) / (double)s_rtts_freq;

    /* GAP SINCE THE PREVIOUS FRAME'S LAST STAMP. This is the discriminator the
     * per-frame span cannot give: timestamps are absolute GPU ticks, so if this
     * frame's work is trivial AND the gap before it is also small, the GPU was
     * neither working nor waiting on a backlog -- the lost time is CPU/driver
     * side. A large gap instead means the GPU sat idle (or on untimestamped work)
     * between the two submissions. */
    if (s_rtts_have_last && ts[0] > s_rtts_last_end)
        s_rtts_gap_ms = 1000.0 * (double)(ts[0] - s_rtts_last_end) / (double)s_rtts_freq;
    else
        s_rtts_gap_ms = -1.0;
    s_rtts_last_end = ts[n - 1];
    s_rtts_have_last = 1;

    gframe_push((float)total_ms);   /* [round G GD] every mode: the whole-frame GPU span */
    if (s_rtts_on == 3) total_ms = -1.0;   /* [round G GD] frame-span mode: no log */
    if (s_rtts_on == 2) { gstat_frame(fi, ts, n); total_ms = -1.0; }   /* summary mode: no per-frame log */

    if (total_ms >= 0.0 && (force || total_ms >= rtts_threshold_ms())) {
        if (force)
            rtts_log("*** SLOW PRESENT %.0f ms (cpu wall) -- GPU marks for that frame follow ***",
                     present_ms);
        if (s_rtts_gap_ms >= 0.0)
            rtts_log("frame present=%u gen=%u marks=%u span=%.2f ms  gpu_idle_gap_before=%.2f ms",
                     (unsigned)g_backend.present_count, (unsigned)g_backend.device_generation,
                     n, total_ms, s_rtts_gap_ms);
        else
            rtts_log("frame present=%u gen=%u marks=%u span=%.2f ms  gpu_idle_gap_before=n/a",
                     (unsigned)g_backend.present_count, (unsigned)g_backend.device_generation,
                     n, total_ms);
        for (i = 0; i < n; i++) {
            double from0 = 1000.0 * (double)(ts[i] - ts[0]) / (double)s_rtts_freq;
            double step  = i ? 1000.0 * (double)(ts[i] - ts[i - 1]) / (double)s_rtts_freq : 0.0;
            rtts_log("    %-18s t=%8.2f ms  step=%8.2f ms", s_rtts_tag[fi][i], from0, step);
        }
        if (s_rtts_f) fflush(s_rtts_f);   /* once per logged frame, not per line */
    }
    { D3D12_RANGE wr; wr.Begin = 0; wr.End = 0; ID3D12Resource_Unmap(s_rtts_rb[fi], 0, &wr); }
}

static void rtts_drain(UINT fi) { rtts_drain_ex(fi, 0, 0.0); }

static void rtts_drain_forced(UINT fi)
{
    /* No-op unless this slot still has stamps staged. */
    if (!rtts_enabled() || !s_rtts_pending[fi]) return;
    d3d12_wait_value(g_d3d12.fence_values[fi]);
    rtts_drain_ex(fi, 1, s_rtts_slow_ms);
}

void Backend_NoteRTMark(const char *tag)
{
    TD5RTMark *m = &s_rtmark_ring[s_rtmark_head % TD5_RTMARK_RING];
    if (tag) { strncpy(m->tag, tag, sizeof(m->tag) - 1); m->tag[sizeof(m->tag) - 1] = 0; }
    else m->tag[0] = 0;
    m->present = (unsigned)g_backend.present_count;
    m->gen     = g_backend.device_generation;
    s_rtmark_head++; s_rtmark_total++;

    if (s_rtts_on == 1) rtts_stamp(m->tag);   /* mode 2 uses explicit Backend_RTStamp; mode 3 only the brackets */
}

void Backend_RTStamp(const char *tag)
{
    if (rtts_enabled() == 2) rtts_stamp(tag);
}

void Backend_NotePresent(void)
{
    TD5DrawRec *r = &s_draw_ring[s_draw_head % TD5_DRAW_RING];
    r->vcount  = (unsigned)g_backend.present_count;
    r->icount  = 0;
    r->prim    = TD5_PRESENT_SENTINEL;
    r->indexed = 0;
    r->gen     = g_backend.device_generation;
    r->srv     = (const void *)s_cur_tex;
    s_draw_head++; s_draw_total++;

    s_cur_frame.present = (unsigned)g_backend.present_count;
    s_frame_hist[s_frame_hist_head++ % TD5_FRAME_HIST] = s_cur_frame;
    s_cur_frame.draws = 0; s_cur_frame.verts = 0; s_cur_frame.present = 0;
    s_cur_frame.min_x = 1e30f; s_cur_frame.max_x = -1e30f;
    s_cur_frame.min_y = 1e30f; s_cur_frame.max_y = -1e30f;
    s_cur_frame.nan_verts = 0;

    d3d12_heapcheck_tick();   /* no-op unless TD5RE_HEAPCHECK=N */
}

/* Shared ring writer. `f` is an already-open stream; `tag` labels the dump. */
static void d3d12_write_draw_ring(FILE *f, const char *tag)
{
    unsigned n, i, cur = g_backend.device_generation;
    if (!f) return;
    fprintf(f, "==== DRAW WATCH (%s): total_draws=%u max_icount=%u max_vcount=%u cur_gen=%u (last %d) ====\n",
            tag ? tag : "?", s_draw_total, s_draw_max_icount, s_draw_max_vcount, cur, TD5_DRAW_RING);
    {
        unsigned hn = s_frame_hist_head < TD5_FRAME_HIST ? s_frame_hist_head : TD5_FRAME_HIST;
        unsigned hi;
        fprintf(f, "==== FRAME HISTORY (oldest->newest; in-flight frame last) ====\n");
        for (hi = 0; hi < hn; hi++) {
            const TD5FrameStat *s = &s_frame_hist[(s_frame_hist_head - hn + hi) % TD5_FRAME_HIST];
            fprintf(f, "  present#%u draws=%u verts=%u x[%.0f..%.0f] y[%.0f..%.0f] nan=%u\n",
                    s->present, s->draws, s->verts, s->min_x, s->max_x, s->min_y, s->max_y, s->nan_verts);
        }
        fprintf(f, "  (in-flight) draws=%u verts=%u x[%.0f..%.0f] y[%.0f..%.0f] nan=%u\n",
                s_cur_frame.draws, s_cur_frame.verts, s_cur_frame.min_x, s_cur_frame.max_x,
                s_cur_frame.min_y, s_cur_frame.max_y, s_cur_frame.nan_verts);
    }
    n = s_draw_total < TD5_DRAW_RING ? s_draw_total : TD5_DRAW_RING;
    for (i = 0; i < n; i++) {
        unsigned idx = (s_draw_head - n + i) % TD5_DRAW_RING;
        TD5DrawRec *r = &s_draw_ring[idx];
        const char *stale = (r->gen < cur) ? "  <-- STALE (pre-reset resource)" : "";
        if (r->prim == TD5_PRESENT_SENTINEL)
            fprintf(f, "  [%u] PRESENT #%u gen=%u srv=%p%s\n", i, r->vcount, r->gen, r->srv, stale);
        else
            fprintf(f, "  [%u] %s prim=%u v=%u i=%u gen=%u srv=%p%s\n",
                    i, r->indexed ? "IDX" : "VTX", r->prim, r->vcount, r->icount, r->gen, r->srv, stale);
    }
    if (s_rtmark_total) {
        unsigned rn = s_rtmark_total < TD5_RTMARK_RING ? s_rtmark_total : TD5_RTMARK_RING;
        fprintf(f, "==== RTMARK WATCH (last %u RT ops in flight) ====\n", rn);
        for (i = 0; i < rn; i++) {
            const TD5RTMark *m = &s_rtmark_ring[(s_rtmark_head - rn + i) % TD5_RTMARK_RING];
            fprintf(f, "  [%u] RTMARK:%s present#%u gen=%u\n", i, m->tag, m->present, m->gen);
        }
    }
    /* [H4 CRASH 2026-10-02] The D3D12 object-lifetime traffic around the fault.
     * Read it together with d3d12_call_in_flight above: that names the call we
     * were inside, this names what ran just before it. */
    if (s_apimark_total) {
        unsigned an = s_apimark_total < TD5_APIMARK_RING ? s_apimark_total : TD5_APIMARK_RING;
        fprintf(f, "==== D3D12 CALL WATCH (last %u non-draw calls; total=%u) ====\n", an, s_apimark_total);
        for (i = 0; i < an; i++) {
            const TD5ApiMark *m = &s_apimark_ring[(s_apimark_head - an + i) % TD5_APIMARK_RING];
            fprintf(f, "  [%u] %s present#%u draw=%u gen=%u\n", i, m->tag, m->present, m->draws, m->gen);
        }
    }
}

/* [round F FC] DRED post-mortem (needs TD5RE_D3D_DEBUG=1 at device creation, which forces DRED auto-breadcrumbs
 * + page-fault tracking on; works without the debug layer). log/d3d12_dred.log: per command list the last
 * completed breadcrumb and the ops around it, then the page-fault VA and the allocations (live + recently freed)
 * DRED says contain it. Resources the RT layer owns are named (SetName) so the names are readable. */
static const char *dred_op_name(int op)
{
    switch (op) {
    case 0: return "SetMarker"; case 1: return "BeginEvent"; case 2: return "EndEvent";
    case 3: return "DrawInstanced"; case 4: return "DrawIndexedInstanced"; case 5: return "ExecuteIndirect";
    case 6: return "Dispatch"; case 7: return "CopyBufferRegion"; case 8: return "CopyTextureRegion";
    case 9: return "CopyResource"; case 10: return "CopyTiles"; case 11: return "ResolveSubresource";
    case 12: return "ClearRenderTargetView"; case 13: return "ClearUnorderedAccessView"; case 14: return "ClearDepthStencilView";
    case 15: return "ResourceBarrier"; case 16: return "ExecuteBundle"; case 17: return "Present";
    case 18: return "ResolveQueryData"; case 19: return "BeginSubmission"; case 20: return "EndSubmission";
    case 31: return "BuildRaytracingAccelerationStructure"; case 32: return "EmitRaytracingASPostbuildInfo";
    case 33: return "CopyRaytracingAccelerationStructure"; case 34: return "DispatchRays";
    case 35: return "InitializeMetaCommand"; case 36: return "ExecuteMetaCommand";
    default: return "?";
    }
}

static void d3d12_dred_dump(void)
{
    ID3D12DeviceRemovedExtendedData1 *d = NULL;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bo;
    D3D12_DRED_PAGE_FAULT_OUTPUT1 po;
    FILE *f;
    if (!g_d3d12.device) return;
    f = fopen("log/d3d12_dred.log", "a");
    if (!f) return;
    if (FAILED(ID3D12Device_QueryInterface(g_d3d12.device, &IID_ID3D12DeviceRemovedExtendedData1, (void **)&d)) || !d) {
        fprintf(f, "DRED: interface not available (was TD5RE_D3D_DEBUG=1 set at device creation?)\n");
        fclose(f); return;
    }
    ZeroMemory(&bo, sizeof bo);
    if (SUCCEEDED(ID3D12DeviceRemovedExtendedData1_GetAutoBreadcrumbsOutput1(d, &bo))) {
        const D3D12_AUTO_BREADCRUMB_NODE1 *n;
        int ln = 0;
        fprintf(f, "==== DRED auto-breadcrumbs ====\n");
        for (n = bo.pHeadAutoBreadcrumbNode; n && ln < 64; n = n->pNext, ln++) {
            UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0, k, lo, hi;
            fprintf(f, "list %d '%s' queue '%s': %u ops, %u completed%s\n", ln,
                    n->pCommandListDebugNameA ? n->pCommandListDebugNameA : "", n->pCommandQueueDebugNameA ?
                    n->pCommandQueueDebugNameA : "", n->BreadcrumbCount, last,
                    last < n->BreadcrumbCount ? "  <== INCOMPLETE" : "");
            if (last >= n->BreadcrumbCount || !n->pCommandHistory) continue;
            lo = last > 6 ? last - 6 : 0; hi = last + 6 < n->BreadcrumbCount ? last + 6 : n->BreadcrumbCount - 1;
            for (k = lo; k <= hi; k++)
                fprintf(f, "   %s op %u: %s (%d)\n", k == last ? ">>" : "  ", k,
                        dred_op_name((int)n->pCommandHistory[k]), (int)n->pCommandHistory[k]);
        }
    } else fprintf(f, "DRED: no breadcrumbs\n");
    ZeroMemory(&po, sizeof po);
    if (SUCCEEDED(ID3D12DeviceRemovedExtendedData1_GetPageFaultAllocationOutput1(d, &po))) {
        const D3D12_DRED_ALLOCATION_NODE1 *a;
        int k = 0;
        fprintf(f, "==== DRED page fault: VA 0x%016llX ====\n", (unsigned long long)po.PageFaultVA);
        for (a = po.pHeadExistingAllocationNode; a && k < 32; a = a->pNext, k++)
            fprintf(f, "  live:  type 0x%x '%s'\n", (unsigned)a->AllocationType, a->ObjectNameA ? a->ObjectNameA : "");
        for (a = po.pHeadRecentFreedAllocationNode, k = 0; a && k < 32; a = a->pNext, k++)
            fprintf(f, "  freed: type 0x%x '%s'\n", (unsigned)a->AllocationType, a->ObjectNameA ? a->ObjectNameA : "");
    } else fprintf(f, "DRED: no page-fault data\n");
    ID3D12DeviceRemovedExtendedData1_Release(d);
    fflush(f); fclose(f);
}

int Backend_NoteDeviceRemoved(HRESULT hr, const char *where)
{
    if (FAILED(hr)) {
        /* [TDR FIX 2026-09-07] The post-mortem is now ALWAYS written, not gated on
         * TD5RE_D3D_DEBUG. Three unrecoverable device removals were investigated
         * with nothing but this one bare hr= line, because the forensics were
         * opt-in and a user hitting the crash in normal play never has the knob
         * set. A device removal is terminal and happens once per process, so the
         * cost of dumping here is irrelevant. (DRED breadcrumbs / page-fault data
         * still need TD5RE_D3D_DEBUG at device-creation time -- see the DRED
         * enablement in d3d12_create_device -- but the removal REASON and our own
         * draw/frame/RTMARK rings cost nothing and are what actually localise it.) */
        HRESULT rr = (g_d3d12.device ? ID3D12Device_GetDeviceRemovedReason(g_d3d12.device) : hr);
        FILE *f;
        if (!g_backend.device_removed) d3d12_dred_dump();   /* [round F FC] once, at the first removal */
        g_backend.device_removed = 1;
        WRAPPER_LOG("D3D12 DEVICE REMOVED at %s: hr=0x%08lX removed_reason=0x%08lX",
                    where ? where : "?", hr, rr);
        f = fopen("log/gpu_d3d_debug.log", "a");
        if (f) {
            fprintf(f, "==== D3D12 DEVICE REMOVED at %s hr=0x%08lX removed_reason=0x%08lX ====\n",
                    where ? where : "?", hr, rr);
            if (!Backend_D3DDebugEnabled())
                fprintf(f, "(TD5RE_D3D_DEBUG was NOT set: no DRED breadcrumbs / page-fault data,\n"
                           " and the per-vertex NaN/extent scan in Backend_NoteVerts was inactive,\n"
                           " so the frame-history min/max columns below are unpopulated.)\n");
            d3d12_write_draw_ring(f, "device-removed");
            fflush(f); fclose(f);
        }
    }
    return g_backend.device_removed;
}

static void d3d12_resource_barrier(ID3D12Resource *res,
                                   D3D12_RESOURCE_STATES from,
                                   D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b;
    ZeroMemory(&b, sizeof(b));
    b.Type  = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource   = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter  = to;
    ID3D12GraphicsCommandList_ResourceBarrier(g_d3d12.list, 1, &b);
}

/* Single monotonic fence counter shared by present + copy/upload waits.
 * (The earlier per-slot ++fence_values[frame_index] scheme corrupted the values
 * when d3d12_wait_idle -- called by flush_uploads mid-frame -- and present both
 * bumped the same slot, hanging the 2nd present's wait_frame.) */
static UINT64 s_fence_val;

static void d3d12_wait_value(UINT64 v)
{
    if (ID3D12Fence_GetCompletedValue(g_d3d12.fence) < v) {
        ID3D12Fence_SetEventOnCompletion(g_d3d12.fence, v, g_d3d12.fence_event);
        WaitForSingleObject(g_d3d12.fence_event, INFINITE);
    }
}

/* Queue a signal of the next monotonic value and return it. */
/* [round F FC] FRAME SERIALS. s_fence_val + 1 is NOT "the end of the frame being recorded": a texture-upload
 * flush (d3d12_flush_uploads) executes the copy list and signals ++s_fence_val in the MIDDLE of a frame, before the
 * frame's own list is submitted. So a range freed "behind s_fence_val + 1" can be seen as done while the frame that
 * still reads it has not even been submitted (the 2026-12-03 GPU hang: a pooled staging range reused while its copy
 * was pending, the BLAS built from the overwritten bytes). A frame serial names the frame being recorded; its fence
 * is known only once that frame is presented (d3d12_frame_present records it). */
static UINT64 s_frame_serial;          /* presents so far = serial of the frame being recorded */
static UINT64 s_serial_fence[16];      /* fence signalled at the present of serial % 16 */

static UINT64 d3d12_signal(void)
{
    UINT64 v = ++s_fence_val;
    ID3D12CommandQueue_Signal(g_d3d12.queue, g_d3d12.fence, v);
    return v;
}

static void d3d12_wait_idle(void)
{
    if (!g_d3d12.queue || !g_d3d12.fence) return;
    d3d12_wait_value(d3d12_signal());
}

/* ---- deferred deletion queue ------------------------------------------------
 * D3D11 releases resources immediately; on D3D12 a resource may still be
 * referenced by a command list that is queued but not yet complete on the GPU,
 * so freeing it now is a GPU use-after-free (corruption / device-removed).
 * Instead, any RUNTIME release routes here with the fence value the current
 * in-flight frame will signal at its next present (s_fence_val + 1, since
 * d3d12_signal pre-increments); the resource is Release()d only once the GPU
 * has passed that value. Drained every frame. This is also the foundation for
 * the Phase 5 recreation-leak fix (everything lands on one list). */
typedef struct { IUnknown *res; UINT64 fence; UINT64 serial; int by_serial; } D3D12Retired;
static D3D12Retired *s_retire;
static int s_retire_count, s_retire_cap;

/* Retire a resource to be freed once the GPU passes the given fence value. */
static void d3d12_retire_at(void *res, UINT64 fence)
{
    if (!res) return;
    /* No device/queue yet (early teardown) -> release immediately. */
    if (!g_d3d12.fence) { IUnknown_Release((IUnknown *)res); return; }
    if (s_retire_count == s_retire_cap) {
        int nc = s_retire_cap ? s_retire_cap * 2 : 64;
        D3D12Retired *n = (D3D12Retired *)realloc(s_retire, (size_t)nc * sizeof(*n));
        if (!n) { IUnknown_Release((IUnknown *)res); return; }  /* OOM: free now (leak-safe) */
        s_retire = n; s_retire_cap = nc;
    }
    s_retire[s_retire_count].res   = (IUnknown *)res;
    s_retire[s_retire_count].fence = fence;
    s_retire[s_retire_count].serial = 0;
    s_retire[s_retire_count].by_serial = 0;
    s_retire_count++;
}

/* [round F FC] TD5RE_RETIRE_FRAME_FENCE (default 1): d3d12_retire waits for the fence the CURRENT frame's present
 * signals, not for s_fence_val + 1. A texture-upload flush (d3d12_flush_uploads) signals ++s_fence_val in the middle
 * of a frame, before the frame's own list is submitted, so "s_fence_val + 1" could be passed by the copy batch alone
 * and the resource Release()d at the next drain while the frame that still reads it was executing: a resource drawn
 * (or copied / built from) earlier in the frame and retired later in the same frame. 0 = old rule. */
static int d3d12_retire_frame_fence(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("TD5RE_RETIRE_FRAME_FENCE"); v = (e && e[0] == '0') ? 0 : 1; }
    return v;
}

/* Default: retire behind the frame being recorded (its present's fence; see above), or with the knob at 0 behind
 * the value the current in-flight frame will signal at its next present (s_fence_val + 1). */
static void d3d12_retire(void *res)
{
    d3d12_retire_at(res, s_fence_val + 1);
    if (res && g_d3d12.fence && s_retire_count > 0 && s_retire[s_retire_count - 1].res == (IUnknown *)res &&
        d3d12_retire_frame_fence()) {
        s_retire[s_retire_count - 1].serial = s_frame_serial;
        s_retire[s_retire_count - 1].by_serial = 1;
    }
}

/* Free everything the GPU has finished with. Call once per frame. */
static void d3d12_drain_retired(void)
{
    UINT64 done;
    int i = 0;
    if (!g_d3d12.fence || s_retire_count == 0) return;
    done = ID3D12Fence_GetCompletedValue(g_d3d12.fence);
    while (i < s_retire_count) {
        UINT64 f = s_retire[i].fence;
        if (s_retire[i].by_serial) {   /* [round F FC] the retiring frame's own present fence (0 = not presented) */
            if (s_retire[i].serial >= s_frame_serial) f = ~(UINT64)0;
            else if (s_frame_serial - s_retire[i].serial > 16u) f = 0;
            else f = s_serial_fence[s_retire[i].serial % 16u];
        }
        if (f <= done) {
            IUnknown_Release(s_retire[i].res);
            s_retire[i] = s_retire[--s_retire_count];   /* swap-remove */
        } else {
            i++;
        }
    }
}

/* Force-drain at shutdown/device-loss: the caller has already waited idle, so
 * every fence is satisfied -- release the lot unconditionally. */
static void d3d12_flush_retired(void)
{
    int i;
    for (i = 0; i < s_retire_count; i++) IUnknown_Release(s_retire[i].res);
    s_retire_count = 0;
    free(s_retire); s_retire = NULL; s_retire_cap = 0;
}

/* Per-command-list binding cache (D3D11 ApplyStateCache equivalent): the
 * descriptor heaps / root signature / frame-CBVs are invariant across a frame's
 * draws, and PSO/topology usually repeat -- setting them every draw was pure
 * per-draw CPU overhead. Bind the invariants once and skip redundant switches.
 * Reset by d3d12_frame_begin (fresh command list). */
static int                    s_frame_static_bound;   /* heaps+rootsig+b0/b1 CBVs set this frame */
static ID3D12PipelineState   *s_last_pso;
static D3D_PRIMITIVE_TOPOLOGY  s_last_topo = (D3D_PRIMITIVE_TOPOLOGY)-1;

/* Open the command list for the current backbuffer and bind it as the RT. */
static void d3d12_frame_begin(void)
{
    UINT idx;
    if (g_d3d12.frame_open || !g_d3d12.device) return;
    idx = g_d3d12.frame_index;

    ID3D12CommandAllocator_Reset(g_d3d12.allocators[idx]);
    ID3D12GraphicsCommandList_Reset(g_d3d12.list, g_d3d12.allocators[idx], NULL);
    s_upload_off[idx] = 0;   /* recycle this slot's upload ring (GPU done via fence) */
    s_rtts_count[idx] = 0;   /* this frame's timestamp slots start empty */

    d3d12_resource_barrier(g_d3d12.backbuffers[idx],
        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    /* [round Y YI] a soft-particle bind never survives a frame: the clear below
     * needs the depth writable. */
    s_soft_depth_bound = 0;
    if (s_depth_tex && s_depth_state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }

    {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = d3d12_rtv_handle(idx);
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu_handle(s_dsv_heap, 0, s_dsv_size);
        static const float s_black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ID3D12GraphicsCommandList_OMSetRenderTargets(g_d3d12.list, 1, &rtv, FALSE, s_dsv_heap ? &dsv : NULL);
        /* Flip-discard leaves the backbuffer undefined each frame; clear it so
         * the port's Rec/Plat draws land on a clean slate (the game does not
         * always issue Backend_ClearBackbuffer per frame). */
        ID3D12GraphicsCommandList_ClearRenderTargetView(g_d3d12.list, rtv, s_black, 0, NULL);
        if (s_dsv_heap)
            ID3D12GraphicsCommandList_ClearDepthStencilView(g_d3d12.list, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
    }
    /* Default full-RT viewport + scissor (overridden per pane by SetViewport). */
    s_cur_vp.TopLeftX = 0.0f; s_cur_vp.TopLeftY = 0.0f;
    s_cur_vp.Width = (float)g_backend.width; s_cur_vp.Height = (float)g_backend.height;
    s_cur_vp.MinDepth = 0.0f; s_cur_vp.MaxDepth = 1.0f;
    s_cur_scissor.left = 0; s_cur_scissor.top = 0;
    s_cur_scissor.right = g_backend.width; s_cur_scissor.bottom = g_backend.height;
    /* Fresh command list -> invalidate the per-draw binding cache. */
    s_frame_static_bound = 0;
    s_last_pso  = NULL;
    s_last_topo = (D3D_PRIMITIVE_TOPOLOGY)-1;
    s_gbuf_bound = 0;   /* single-RT bound above; MRT rebinds on the first world draw */
    /* A gpu_va from the PREVIOUS frame points into that frame's ring slot ->
     * drop it; the draw path re-allocs from the persistent copy on first use. */
    if (s_viewport_cb) s_viewport_cb->gpu_va = 0;
    g_d3d12.frame_open = 1;
    /* Whole-frame bracket. Must come AFTER frame_open goes 1, because rtts_stamp
     * refuses to record on a closed frame -- placing it earlier silently dropped
     * "*frame_begin" and left the span starting at the first RT mark, missing all
     * the draw work it exists to measure. */
    rtts_frame_begin(g_d3d12.frame_index);
}

/* ---- framedump capture (must happen BEFORE the flip; flip-discard recycles
 *      the presented buffer, so a post-Present readback is undefined) -------- */
static int            s_cap_on = -1;
static unsigned char *s_cap_buf;
static UINT           s_cap_w, s_cap_h;
static D3D12_PLACED_SUBRESOURCE_FOOTPRINT *s_cap_pending_fp;
static unsigned       s_dbg_draws, s_dbg_clears;   /* bring-up instrumentation */

static int d3d12_capture_active(void)
{
    if (s_cap_on < 0) {
        const char *e = getenv("TD5RE_FRAMEDUMP");
        const char *r = getenv("TD5RE_D3D12_CAPTURE");
        s_cap_on = ((e && e[0]) || (r && r[0])) ? 1 : 0;
    }
    return s_cap_on;
}

/* Record backbuffer[idx] (in RENDER_TARGET) -> readback + leave it in PRESENT,
 * on the still-open frame list. Fills fp; returns 1 if recorded. */
static int d3d12_record_capture(UINT idx, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp)
{
    ID3D12Resource *bb = g_d3d12.backbuffers[idx];
    D3D12_RESOURCE_DESC rd;
    UINT num_rows = 0; UINT64 row_bytes = 0, total = 0;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    D3D12_RESOURCE_BARRIER b;

    bb->lpVtbl->GetDesc(bb, &rd);
    ID3D12Device_GetCopyableFootprints(g_d3d12.device, &rd, 0, 1, 0, fp, &num_rows, &row_bytes, &total);
    if (!g_d3d12.readback || g_d3d12.readback_size < total) {
        D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
        if (g_d3d12.readback) { ID3D12Resource_Release(g_d3d12.readback); g_d3d12.readback = NULL; }
        ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_READBACK;
        ZeroMemory(&bd, sizeof(bd));
        bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=total; bd.Height=1; bd.DepthOrArraySize=1;
        bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&g_d3d12.readback)))
            return 0;
        g_d3d12.readback_size = total;
    }
    ZeroMemory(&b, sizeof(b)); b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource=bb; b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore=D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(g_d3d12.list, 1, &b);
    ZeroMemory(&dst, sizeof(dst)); dst.pResource=g_d3d12.readback; dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint=*fp;
    ZeroMemory(&src, sizeof(src)); src.pResource=bb; src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex=0;
    ID3D12GraphicsCommandList_CopyTextureRegion(g_d3d12.list, &dst, 0, 0, 0, &src, NULL);
    b.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter=D3D12_RESOURCE_STATE_PRESENT;
    ID3D12GraphicsCommandList_ResourceBarrier(g_d3d12.list, 1, &b);
    return 1;
}

/* Map the readback (copy already GPU-complete) + convert BGRA->RGBA into s_cap_buf. */
static void d3d12_store_capture(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp)
{
    unsigned char *mapped = NULL;
    UINT w = fp->Footprint.Width, h = fp->Footprint.Height, y, x;
    /* Read range = the actual placed-footprint size (RowPitch*(h-1) + last-row
     * unpadded bytes), which is what the readback buffer was sized to via
     * GetCopyableFootprints. RowPitch*h overruns it by the row-pad of the last
     * row whenever w*4 isn't 256-aligned (e.g. 1534-wide windows) -> Map returns
     * E_INVALIDARG and the framedump silently produces nothing. */
    D3D12_RANGE rr; rr.Begin = 0;
    rr.End = (SIZE_T)fp->Footprint.RowPitch * (h - 1) + (SIZE_T)w * 4;
    if (FAILED(ID3D12Resource_Map(g_d3d12.readback, 0, &rr, (void **)&mapped)) || !mapped) return;
    if (s_cap_w != w || s_cap_h != h) { free(s_cap_buf); s_cap_buf = (unsigned char *)malloc((size_t)w*h*4); s_cap_w=w; s_cap_h=h; }
    if (s_cap_buf) {
        for (y = 0; y < h; y++) {
            const unsigned char *s = mapped + (size_t)y * fp->Footprint.RowPitch;
            unsigned char *d = s_cap_buf + (size_t)y * w * 4;
            /* [FRAMEDUMP OPAQUE 2026-08-11] Force alpha=255. The backbuffer alpha
             * channel is a byproduct of blended draws (fences/foliage) and is NOT
             * used on screen (swapchain presents opaque), but a saved RGBA PNG shows
             * it as see-through in image viewers. Screenshots should be fully opaque. */
            for (x = 0; x < w; x++) { d[x*4+0]=s[x*4+2]; d[x*4+1]=s[x*4+1]; d[x*4+2]=s[x*4+0]; d[x*4+3]=0xFF; }
        }
    }
    { D3D12_RANGE wr; wr.Begin=0; wr.End=0; ID3D12Resource_Unmap(g_d3d12.readback, 0, &wr); }
}

/* Close + execute the current frame and Present. */
static void d3d12_frame_present(int sync)
{
    UINT idx = g_d3d12.frame_index;
    HRESULT hr;
    static int s_pdiag = 0;
    int diag = (s_pdiag < 4);
    if (!g_d3d12.device || !g_d3d12.swapchain) return;
    if (diag) { d3d12_diag("present[%d] enter idx=%u open=%d", s_pdiag, idx, g_d3d12.frame_open); }

    if (!g_d3d12.frame_open) d3d12_frame_begin();  /* ensure something to present */

    /* RT smoke (Phase 0): overwrite the frame with the DispatchRays gradient.
     * Gated by TD5RE_RT_SMOKE; proves the DXR pipeline end to end via framedump. */
    if (g_d3d12.device5 && d3d12_dxr_smoke_enabled())
        d3d12_dxr_smoke_blit();

    /* G-buffer debug (Phase 2a, TD5RE_RT_GBUF_DEBUG): blit the normal+matid
     * target over the frame to verify production. Transition RT->SRV, blit, and
     * leave it in SRV (next frame's SetGBufferEnabled transitions back to RT). */
    if (s_gbuffer_tex && d3d12_gbuf_debug()) {
        if (s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        d3d12_fullscreen_blit(s_gbuffer_tex);
    }

    /* Framedump capture (dev): copy this frame BEFORE the flip, else read it back
     * after present + wait. Otherwise plain RT->PRESENT. */
    {
        static D3D12_PLACED_SUBRESOURCE_FOOTPRINT s_fp;
        int cap = d3d12_capture_active() ? d3d12_record_capture(idx, &s_fp) : 0;
        if (!cap)
            d3d12_resource_barrier(g_d3d12.backbuffers[idx],
                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        s_cap_pending_fp = cap ? &s_fp : NULL;
    }

    rtts_frame_end(idx);   /* stage this frame's RT timestamps into readback[idx] */
    if (rtts_enabled()) QueryPerformanceCounter(&s_rtts_t0);
    ID3D12GraphicsCommandList_Close(g_d3d12.list);
    {
        ID3D12CommandList *lists[1];
        lists[0] = (ID3D12CommandList *)g_d3d12.list;
        ID3D12CommandQueue_ExecuteCommandLists(g_d3d12.queue, 1, lists);
    }
    g_d3d12.frame_open = 0;

    Backend_NotePresent();
    if (diag) d3d12_diag("present[%d] pre-Present", s_pdiag);
    hr = IDXGISwapChain3_Present(g_d3d12.swapchain, sync ? 1 : 0, 0);
    g_backend.present_count++;
    if (FAILED(hr)) { Backend_NoteDeviceRemoved(hr, "d3d12_frame_present/Present"); return; }
    if (diag) d3d12_diag("present[%d] post-Present hr=0x%08lX", s_pdiag, hr);

    /* Record the fence value that marks end-of-work for the slot we just
     * submitted, advance to the next backbuffer, and wait for THAT slot's prior
     * frame to finish before we reuse its allocator/upload ring (2 in flight). */
    g_d3d12.fence_values[idx] = d3d12_signal();
    s_serial_fence[s_frame_serial % 16u] = g_d3d12.fence_values[idx];   /* [round F FC] this frame's own fence */
    s_frame_serial++;
    g_d3d12.frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(g_d3d12.swapchain);
    d3d12_wait_value(g_d3d12.fence_values[g_d3d12.frame_index]);

    /* Slow-frame catch. The wedge frame is never seen by the deferred read: the
     * process dies in device-lost recovery before this slot comes round again (a
     * whole wedged run produced only the "armed" header). So if this frame just
     * cost pathologically long, read ITS stamps now.
     *
     * The window deliberately spans Close+Execute+Present AND the fence wait
     * above. A first attempt stopped the clock right after Present and caught
     * nothing, because Present only QUEUES -- the backlog actually manifests in
     * the wait. The game's own profiler bundles both into its "present" phase,
     * which is why it reported present=4861 ms.
     *
     * The stall has already happened by the time we get here, so the read cannot
     * mask the fault it is measuring. */
    if (rtts_enabled()) {
        LARGE_INTEGER t1, f;
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        if (f.QuadPart) {
            s_rtts_slow_ms = 1000.0 * (double)(t1.QuadPart - s_rtts_t0.QuadPart) / (double)f.QuadPart;
            if (s_rtts_slow_ms >= 500.0) rtts_drain_forced(idx);
        }
    }
    /* This slot's PREVIOUS submission is now GPU-complete thanks to the wait
     * above, so its timestamps can be read with no synchronisation of our own
     * (see the Heisenbug note on the timestamp block). */
    rtts_drain(g_d3d12.frame_index);

    /* Capture copy is now GPU-complete (waited on idx's fence above). */
    if (s_cap_pending_fp) { d3d12_wait_value(g_d3d12.fence_values[idx]); d3d12_store_capture(s_cap_pending_fp); s_cap_pending_fp = NULL; }
    /* Free resources whose referencing frame the GPU has now passed. */
    d3d12_drain_retired();
    if (diag) { d3d12_diag("present[%d] done, next idx=%u", s_pdiag, g_d3d12.frame_index); s_pdiag++; }
}

/* ---- descriptor-handle helpers (aggregate-return -> raw vtable) --------- */

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap *h, UINT idx, UINT size)
{
    D3D12_CPU_DESCRIPTOR_HANDLE c;
    h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &c);
    c.ptr += (SIZE_T)idx * size;
    return c;
}
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap *h, UINT idx, UINT size)
{
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    h->lpVtbl->GetGPUDescriptorHandleForHeapStart(h, &g);
    g.ptr += (UINT64)idx * size;
    return g;
}

/* ---- render-state -> D3D12 pipeline descriptors (verbatim from the D3D11
 *      state-object descs in d3d11_backend_device.c so raster output matches) */

static const D3D12_INPUT_ELEMENT_DESC s_input_layout[4] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "COLOR",    0, DXGI_FORMAT_B8G8R8A8_UNORM,      0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "COLOR",    1, DXGI_FORMAT_B8G8R8A8_UNORM,      0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,        0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
};

static void d3d12_fill_blend(int idx, D3D12_BLEND_DESC *bd)
{
    D3D12_RENDER_TARGET_BLEND_DESC *rt = &bd->RenderTarget[0];
    ZeroMemory(bd, sizeof(*bd));
    rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    rt->BlendOp       = D3D12_BLEND_OP_ADD;
    rt->BlendOpAlpha  = D3D12_BLEND_OP_ADD;
    rt->SrcBlendAlpha = D3D12_BLEND_ONE;
    rt->DestBlendAlpha= D3D12_BLEND_INV_SRC_ALPHA;
    switch (idx) {
    case BLEND_OPAQUE:
        rt->BlendEnable = FALSE; return;
    case BLEND_SRCALPHA_INVSRC:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_SRC_ALPHA; rt->DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
        rt->SrcBlendAlpha=D3D12_BLEND_ONE; rt->DestBlendAlpha=D3D12_BLEND_INV_SRC_ALPHA; return;
    case BLEND_SRCALPHA_ONE:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_SRC_ALPHA; rt->DestBlend=D3D12_BLEND_ONE;
        rt->SrcBlendAlpha=D3D12_BLEND_ONE; rt->DestBlendAlpha=D3D12_BLEND_ONE; return;
    case BLEND_ONE_ONE:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_ONE; rt->DestBlend=D3D12_BLEND_ONE;
        rt->SrcBlendAlpha=D3D12_BLEND_ONE; rt->DestBlendAlpha=D3D12_BLEND_ONE; return;
    case BLEND_SRCALPHA_SRCALPHA:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_SRC_ALPHA; rt->DestBlend=D3D12_BLEND_SRC_ALPHA;
        rt->SrcBlendAlpha=D3D12_BLEND_ONE; rt->DestBlendAlpha=D3D12_BLEND_SRC_ALPHA; return;
    case BLEND_INVSRC_INVSRC:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_INV_SRC_ALPHA; rt->DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
        rt->SrcBlendAlpha=D3D12_BLEND_ONE; rt->DestBlendAlpha=D3D12_BLEND_INV_SRC_ALPHA; return;
    case BLEND_MULT:
        rt->BlendEnable=TRUE; rt->SrcBlend=D3D12_BLEND_ZERO; rt->DestBlend=D3D12_BLEND_SRC_COLOR;
        rt->SrcBlendAlpha=D3D12_BLEND_ZERO; rt->DestBlendAlpha=D3D12_BLEND_ONE; return;
    default:
        rt->BlendEnable=FALSE; return;
    }
}

static void d3d12_fill_ds(int idx, D3D12_DEPTH_STENCIL_DESC *dd)
{
    ZeroMemory(dd, sizeof(*dd));
    dd->DepthFunc    = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    dd->StencilEnable= FALSE;
    switch (idx) {
    case DS_Z_ON_WRITE_ON:         dd->DepthEnable=TRUE;  dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;  break;
    case DS_Z_ON_WRITE_OFF:        dd->DepthEnable=TRUE;  dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO; break;
    case DS_Z_OFF_WRITE_OFF:       dd->DepthEnable=FALSE; dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO; break;
    case DS_Z_OFF_WRITE_ON:        dd->DepthEnable=FALSE; dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;  break;
    case DS_Z_ON_WRITE_ON_ALWAYS:  dd->DepthEnable=TRUE;  dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;  dd->DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS; break;
    case DS_Z_ON_WRITE_OFF_ALWAYS: dd->DepthEnable=TRUE;  dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO; dd->DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS; break;
    default:                       dd->DepthEnable=TRUE;  dd->DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;  break;
    }
}

static void d3d12_fill_raster(int idx, D3D12_RASTERIZER_DESC *rd)
{
    ZeroMemory(rd, sizeof(*rd));
    rd->FillMode = D3D12_FILL_MODE_SOLID;
    rd->CullMode = D3D12_CULL_MODE_NONE;
    rd->DepthClipEnable = FALSE;   /* legacy XYZRHW never clipped on Z */
    if (idx == 1) { rd->DepthBias = -500; rd->SlopeScaledDepthBias = -1.5f; }  /* shadow decal */
}

/* ---- PSO cache --------------------------------------------------------- */

static void d3d12_resolve_ps(int ps_id, const void **bc, SIZE_T *len)
{
    if (ps_id >= 0 && ps_id < PS_COUNT) { *bc = s_builtin_ps[ps_id].bc; *len = s_builtin_ps[ps_id].len; return; }
    {
        int ci = ps_id - PS_COUNT;
        if (ci >= 0 && ci < s_custom_ps_count && s_custom_ps[ci]) {
            *bc = s_custom_ps[ci]->bc; *len = s_custom_ps[ci]->len; return;
        }
    }
    *bc = s_builtin_ps[PS_MODULATE].bc; *len = s_builtin_ps[PS_MODULATE].len;
}

/* topo_type: 0=triangle, 1=line. gbuf: 1 -> MRT (RT1 = R8G8B8A8 gbuffer). */
static ID3D12PipelineState *d3d12_get_pso(int vs_idx, int ps_id, int blend, int ds, int raster, int topo_type, int gbuf)
{
    UINT64 key;
    int i;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    ID3D12PipelineState *pso = NULL;
    const void *vbc, *pbc; SIZE_T vlen, plen;
    HRESULT hr;

    key = ((UINT64)(vs_idx & 0xF)) | ((UINT64)(ps_id & 0x3F) << 4) | ((UINT64)(blend & 0xF) << 10)
        | ((UINT64)(ds & 0xF) << 14) | ((UINT64)(raster & 0x3) << 18) | ((UINT64)(topo_type & 0x3) << 20)
        | ((UINT64)(gbuf & 0x1) << 22);
    for (i = 0; i < s_pso_count; i++) if (s_pso_cache[i].key == key) return s_pso_cache[i].pso;
    if (s_pso_count >= D3D12_PSO_CACHE_MAX) { WRAPPER_LOG("D3D12 PSO cache full"); return NULL; }

    vbc = (vs_idx == 1) ? SH_BC(vs_fullscreen) : SH_BC(vs_pretransformed);
    vlen= (vs_idx == 1) ? SH_LEN(vs_fullscreen) : SH_LEN(vs_pretransformed);
    d3d12_resolve_ps(ps_id, &pbc, &plen);

    ZeroMemory(&pd, sizeof(pd));
    pd.pRootSignature = s_root_sig;
    pd.VS.pShaderBytecode = vbc; pd.VS.BytecodeLength = vlen;
    pd.PS.pShaderBytecode = pbc; pd.PS.BytecodeLength = plen;
    d3d12_fill_blend(blend, &pd.BlendState);
    d3d12_fill_ds(ds, &pd.DepthStencilState);
    d3d12_fill_raster(raster, &pd.RasterizerState);
    pd.SampleMask = 0xFFFFFFFFu;
    pd.InputLayout.pInputElementDescs = s_input_layout;
    pd.InputLayout.NumElements = 4;
    pd.PrimitiveTopologyType = topo_type == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                              : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = gbuf ? 2 : 1;
    pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (gbuf) pd.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;   /* gbuffer normal+matid */
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;

    hr = d3d12_create_pso("draw", ps_id, blend, ds, gbuf, &pd, &pso);
    if (FAILED(hr) || !pso) { WRAPPER_LOG("D3D12 CreateGraphicsPipelineState (ps=%d blend=%d ds=%d gbuf=%d) 0x%08lX", ps_id, blend, ds, gbuf, hr); return NULL; }
    s_pso_cache[s_pso_count].key = key;
    s_pso_cache[s_pso_count].pso = pso;
    s_pso_count++;
    return pso;
}

/* [round F FC item 5] PSO PREWARM. The draw PSOs are built on first use, often with the frame's command list open
 * (the MID-FRAME forensic). Warm, that is ~0.3 ms each; on a cold shader cache (first launch after a driver
 * update) each also pays the DXBC->DXIL conversion and the driver compile, on the first race frames.
 * Backend_PsoPrewarm builds a list of keys (the race's known set, d3d12_pso_prewarm_keys below, captured with
 * TD5RE_PSO_KEYS_DUMP) on the loading screen instead: the same descs d3d12_get_pso builds, so nothing new is
 * created, only earlier. Custom (UI) pixel shader ids are numbered in creation order; one is built only when that
 * slot holds a shader at prewarm time. */
#include "d3d12_pso_prewarm_keys.h"   /* static const UINT64 k_pso_prewarm_keys[] */

int Backend_PsoPrewarm(void)
{
    int i, n = 0;
    const char *e = getenv("TD5RE_PSO_PREWARM");
    if (e && e[0] == '0') return 0;
    if (!g_d3d12.device || !s_root_sig) return 0;
    for (i = 0; i < (int)(sizeof k_pso_prewarm_keys / sizeof k_pso_prewarm_keys[0]); i++) {
        UINT64 k = k_pso_prewarm_keys[i];
        int vs = (int)(k & 0xF), ps = (int)((k >> 4) & 0x3F), blend = (int)((k >> 10) & 0xF);
        int ds = (int)((k >> 14) & 0xF), raster = (int)((k >> 18) & 0x3), topo = (int)((k >> 20) & 0x3);
        int gbuf = (int)((k >> 22) & 0x1), j, have = 0;
        /* a custom (UI) shader id names the Nth custom shader created this run: prewarm it only when that slot
         * holds a shader now, so the PSO is built with the same bytecode its draws will use */
        if (ps >= PS_COUNT && !(ps - PS_COUNT < s_custom_ps_count && s_custom_ps[ps - PS_COUNT])) continue;
        for (j = 0; j < s_pso_count; j++) if (s_pso_cache[j].key == k) { have = 1; break; }
        if (have) continue;
        if (d3d12_get_pso(vs, ps, blend, ds, raster, topo, gbuf)) n++;
    }
    return n;
}

/* Mid-frame PSO builds so far (the fc5 row reads it across a race). */
unsigned Backend_PsoMidframeCount(void) { return s_pso_midframe; }
/* Every pipeline built so far: draw PSOs (the cache) + DXR composite / compute PSOs. */
unsigned Backend_PsoCreateCount(void) { return (unsigned)s_pso_count + s_dxr_pso_creates; }
/* The race-load mark (end of the loading screen): what was built after it was built during the race. */
static unsigned s_psomark_c, s_psomark_m;
void Backend_PsoMark(void) { s_psomark_c = Backend_PsoCreateCount(); s_psomark_m = s_pso_midframe; }
void Backend_PsoSinceMark(unsigned *creates, unsigned *midframe)
{
    if (creates)  *creates  = Backend_PsoCreateCount() - s_psomark_c;
    if (midframe) *midframe = s_pso_midframe - s_psomark_m;
}

/* DEV: TD5RE_PSO_KEYS_DUMP=<file> appends every draw-PSO key built this run (sorted by the caller). */
static void d3d12_pso_keys_dump(void)
{
    const char *p = getenv("TD5RE_PSO_KEYS_DUMP");
    FILE *f;
    int i;
    if (!p || !p[0]) return;
    f = fopen(p, "a");
    if (!f) return;
    for (i = 0; i < s_pso_count; i++)
        if (s_pso_cache[i].key != D3D12_PSO_KEY_DEAD)
            fprintf(f, "0x%06llXull\n", (unsigned long long)s_pso_cache[i].key);
    fclose(f);
}

/* ---- upload ring + const buffers --------------------------------------- */

/* --- render-state -> index selection (replicated from Backend_ApplyStateCache
 *     / Backend_SelectPixelShader; foliage-AA + G-buffer promotion deferred to
 *     Phase 4 -- the frontend uses neither). --- */

static int d3d12_sel_blend(const RenderStateCache *s)
{
    if (!s->blend_enable) return BLEND_OPAQUE;
    if (s->src_blend==D3D6BLEND_SRCALPHA    && s->dest_blend==D3D6BLEND_INVSRCALPHA) return BLEND_SRCALPHA_INVSRC;
    if (s->src_blend==D3D6BLEND_SRCALPHA    && s->dest_blend==D3D6BLEND_ONE)         return BLEND_SRCALPHA_ONE;
    if (s->src_blend==D3D6BLEND_ONE         && s->dest_blend==D3D6BLEND_ONE)         return BLEND_ONE_ONE;
    if (s->src_blend==D3D6BLEND_SRCALPHA    && s->dest_blend==D3D6BLEND_SRCALPHA)    return BLEND_SRCALPHA_SRCALPHA;
    if (s->src_blend==D3D6BLEND_INVSRCALPHA && s->dest_blend==D3D6BLEND_INVSRCALPHA) return BLEND_INVSRC_INVSRC;
    return BLEND_SRCALPHA_INVSRC;
}
static int d3d12_sel_ds(const RenderStateCache *s)
{
    if (!s->z_enable && !s->z_write) return DS_Z_OFF_WRITE_OFF;
    if (!s->z_enable &&  s->z_write) return DS_Z_OFF_WRITE_ON;
    if (s->z_func == 1) return s->z_write ? DS_Z_ON_WRITE_ON_ALWAYS : DS_Z_ON_WRITE_OFF_ALWAYS;
    if (s->z_enable && s->z_write) return DS_Z_ON_WRITE_ON;
    return DS_Z_ON_WRITE_OFF;
}
static int d3d12_sel_samp(const RenderStateCache *s)
{
    int linear = (s->mag_filter >= 2 || s->min_filter >= 2);
    int clamp  = (s->tex_address_u == 3 || s->tex_address_v == 3);
    if (linear && clamp) return SAMP_LINEAR_CLAMP;
    if (linear)          return SAMP_LINEAR_WRAP;
    if (clamp)           return SAMP_POINT_CLAMP;
    return SAMP_POINT_WRAP;
}
static int d3d12_sel_ps(const RenderStateCache *s)
{
    switch (s->texblend_mode) {
    case D3DTBLEND_DECAL:         return PS_DECAL;
    case D3DTBLEND_MODULATEALPHA: return PS_MODULATE_ALPHA;
    default:                      return PS_MODULATE;
    }
}
static D3D_PRIMITIVE_TOPOLOGY d3d12_map_topo(DWORD prim, int *topo_type)
{
    switch (prim) {
    case D3DPT_POINTLIST:     *topo_type = 2; return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case D3DPT_LINELIST:      *topo_type = 1; return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case D3DPT_LINESTRIP:     *topo_type = 1; return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case D3DPT_TRIANGLESTRIP: *topo_type = 0; return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    default:                  *topo_type = 0; return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

static D3D12_GPU_VIRTUAL_ADDRESS d3d12_ring_cb(const void *data, UINT size);

/* Bind the full pipeline for one draw from the current state + stream cursor,
 * then issue Draw/DrawIndexed. Everything is (re)bound each draw -- D3D12 keeps
 * no cross-call state and the cost is trivial at frontend/HUD draw counts. */
static void d3d12_bind_and_draw(D3D_PRIMITIVE_TOPOLOGY topo, int topo_type,
                                int blend, int ds, int raster, int ps, int samp,
                                UINT stride, int indexed, UINT base_vertex, UINT start_index, UINT count)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    ID3D12PipelineState *pso;
    ID3D12DescriptorHeap *heaps[2];
    BackendTexture *tex = s_cur_tex ? s_cur_tex : s_white_tex;
    UINT slot, fi = g_d3d12.frame_index;
    D3D12_VERTEX_BUFFER_VIEW vbv;
    int recv_shadow = 0;   /* [RT2-P3] this draw samples the sun-visibility mask */

    if (!g_d3d12.frame_open) d3d12_frame_begin();
    if (!tex) return;
    s_dbg_draws++;
    d3d12_flush_uploads();   /* make any pending texture uploads GPU-resident first */
    /* Fold the CURRENT render state into a FRESH per-draw FogCB ring slice, so
     * every draw's alpha-test/fog params are distinct (see Backend_UpdateFogCB).
     * The Plat draw path doesn't call this itself; doing it here covers all four
     * bind_and_draw callers uniformly. */
    Backend_UpdateFogCB();

    /* [RT lighting P2a] G-buffer MRT: z-writing opaque draws (which carry a
     * packed world normal + material id in COLOR1) write SV_Target1 into the
     * gbuffer via the _g PS variants. Same predicate as the D3D11 backend
     * (z_write ON, blend OFF). foliage-AA is dormant on D3D12 so the _g SV_Target0
     * output is byte-identical to the non-_g PS -> visible frame unchanged. */
    {
        int gbuf_want = s_gbuffer_enabled && s_gbuffer_tex && !s_soft_depth_bound &&
            (ds == DS_Z_ON_WRITE_ON || ds == DS_Z_OFF_WRITE_ON || ds == DS_Z_ON_WRITE_ON_ALWAYS) &&
            blend == BLEND_OPAQUE;

        /* [RT2-P3] Alpha-blend world translucents (SRCALPHA_INVSRC, depth-tested)
         * RECEIVE the sun shadow at DRAW time: they draw after the opaque shadow
         * composite so they'd otherwise miss it. The shadowed PS multiplies the
         * same sunvis mask the composite applies to the opaque scene. HIGH only,
         * and only when the shadow pass produced a mask this frame. Additive light
         * sources (SRCALPHA_ONE) and z-off HUD are excluded. Opaque cutout foliage
         * that renders as 3D mesh geometry already receives via the composite
         * (P2 put the world in the TLAS); flat opaque cutout billboards drawn in
         * the parallel rcmd-replay path are a documented follow-up (as-built). */
        static int s_recv_on = -1;   /* TD5RE_RT_TRANSLUCENT_SHADOW A/B (default on) */
        if (s_recv_on < 0) { const char *e = getenv("TD5RE_RT_TRANSLUCENT_SHADOW"); s_recv_on = (e && e[0]) ? atoi(e) : 1; }
        if (s_recv_on && s_rt_mode && !gbuf_want && d3d12_dxr_sunvis_ready() &&
            (ds == DS_Z_ON_WRITE_OFF || ds == DS_Z_ON_WRITE_ON) &&
            (ps == PS_MODULATE || ps == PS_MODULATE_ALPHA) &&
            blend == BLEND_SRCALPHA_INVSRC) {
            ID3D12Resource *sv = d3d12_dxr_sunvis_resource();
            if (sv) {
                if (sv != s_sunvis_srv_res) {   /* (re)create SRV in reserved ring slot 0 */
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv; ZeroMemory(&srv, sizeof(srv));
                    srv.Format = DXGI_FORMAT_R32_FLOAT;
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    srv.Texture2D.MipLevels = 1;
                    ID3D12Device_CreateShaderResourceView(g_d3d12.device, sv, &srv,
                        cpu_handle(s_srv_ring, 0, s_srv_stage_size));
                    s_sunvis_srv_res = sv;
                }
                recv_shadow = 1;
                ps = (ps == PS_MODULATE) ? PS_MODULATE_SHADOWED : PS_MODULATE_ALPHA_SHADOWED;
            }
        }

        if (gbuf_want != s_gbuf_bound) {
            D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2];
            D3D12_CPU_DESCRIPTOR_HANDLE dsvh = cpu_handle(s_dsv_heap, s_soft_depth_bound ? 1 : 0, s_dsv_size);
            rtvs[0] = d3d12_rtv_handle(fi);
            rtvs[1] = gbuf_want ? cpu_handle(s_tex_rtv_heap, s_gbuffer_tex->rtv_slot, s_tex_rtv_size) : rtvs[0];
            ID3D12GraphicsCommandList_OMSetRenderTargets(cl, gbuf_want ? 2 : 1, rtvs, FALSE, s_dsv_heap ? &dsvh : NULL);
            s_gbuf_bound = gbuf_want;
        }
        if (gbuf_want) {
            if (ps == PS_MODULATE)            ps = PS_MODULATE_G;
            else if (ps == PS_MODULATE_ALPHA) ps = PS_MODULATE_ALPHA_G;
        }
        pso = d3d12_get_pso(s_cur_vs, ps, blend, ds, raster, topo_type, gbuf_want);
    }
    if (!pso) return;

    /* Invariant across the frame's draws -> bind once (heaps + root sig). The
     * FogCB (b0 pixel) is bound PER DRAW below from its per-draw ring slice --
     * binding it once would alias every draw to the frame's last-written
     * fog/alpha-test params. */
    if (!s_frame_static_bound) {
        heaps[0] = s_srv_ring; heaps[1] = s_sampler_heap;
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 2, heaps);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, s_root_sig);
        s_frame_static_bound = 1;
    }
    {   /* per-draw ViewportCB (b0 vertex): NOT constant per frame -- split-screen
         * updates it per pane (960px) between full-screen passes (1920px), and a
         * bind-once persistent buffer makes every draw read the frame's LAST
         * write at execute time (same flip-model aliasing the FogCB/b1 SDF CBs
         * hit; same cure). A 0 gpu_va means the update landed before the frame
         * opened -> ring-alloc a slice from the persistent copy now. */
        D3D12_GPU_VIRTUAL_ADDRESS vpva = s_viewport_cb->gpu_va;
        if (!vpva) {
            vpva = d3d12_ring_cb(s_viewport_cb->mapped, sizeof(ViewportCB));
            if (vpva) s_viewport_cb->gpu_va = vpva;
            else      vpva = ID3D12Resource_GetGPUVirtualAddress(s_viewport_cb->res);
        }
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, vpva);
    }
    {   /* per-draw FogCB (b0 pixel): prefer the ring slice, fall back to ->res */
        D3D12_GPU_VIRTUAL_ADDRESS fogva = s_fog_cb->gpu_va ? s_fog_cb->gpu_va
            : ID3D12Resource_GetGPUVirtualAddress(s_fog_cb->res);
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 1, fogva);
    }
    if (pso != s_last_pso) { ID3D12GraphicsCommandList_SetPipelineState(cl, pso); s_last_pso = pso; }
    if (s_cur_cb1) {
        /* Prefer the per-update ring slice (distinct b1 params per shape); fall
         * back to the persistent buffer for CBs never routed through the ring. */
        D3D12_GPU_VIRTUAL_ADDRESS cb1va = s_cur_cb1->gpu_va ? s_cur_cb1->gpu_va
            : (s_cur_cb1->res ? ID3D12Resource_GetGPUVirtualAddress(s_cur_cb1->res) : 0);
        if (cb1va)
            ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 4, cb1va);
    }

    /* SRV table: copy the bound texture's staging SRV into a fresh ring slot. */
    slot = s_srv_ring_next++;
    if (s_srv_ring_next >= s_srv_ring_cap) s_srv_ring_next = 1;   /* [RT2-P3] skip reserved slot 0 */
    ID3D12Device_CopyDescriptorsSimple(g_d3d12.device, 1,
        cpu_handle(s_srv_ring, slot, s_srv_stage_size),
        cpu_handle(s_srv_stage, tex->srv_slot, s_srv_stage_size),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_handle(s_srv_ring, slot, s_srv_stage_size));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 3, gpu_handle(s_sampler_heap, samp, s_sampler_size));
    if (recv_shadow)   /* [RT2-P3] t1 = sunvis mask in reserved ring slot 0 */
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 5, gpu_handle(s_srv_ring, 0, s_srv_stage_size));
    else if (s_soft_depth_bound)   /* [round Y YI] t1 = scene depth (soft particles) */
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 5, gpu_handle(s_srv_ring, s_soft_depth_ring, s_srv_stage_size));

    if (topo != s_last_topo) { ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, topo); s_last_topo = topo; }
    vbv.BufferLocation = s_upload_gpu[fi]; vbv.SizeInBytes = D3D12_UPLOAD_RING_BYTES; vbv.StrideInBytes = stride;
    ID3D12GraphicsCommandList_IASetVertexBuffers(cl, 0, 1, &vbv);
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &s_cur_vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &s_cur_scissor);

    if (indexed) {
        D3D12_INDEX_BUFFER_VIEW ibv;
        ibv.BufferLocation = s_upload_gpu[fi]; ibv.SizeInBytes = D3D12_UPLOAD_RING_BYTES; ibv.Format = DXGI_FORMAT_R16_UINT;
        ID3D12GraphicsCommandList_IASetIndexBuffer(cl, &ibv);
        ID3D12GraphicsCommandList_DrawIndexedInstanced(cl, count, 1, start_index, (INT)base_vertex, 0);
    } else {
        ID3D12GraphicsCommandList_DrawInstanced(cl, count, 1, base_vertex, 0);
    }
    /* Crash-ring bookkeeping (all draw paths funnel here). */
    Backend_NoteDraw((unsigned)topo_type, count, indexed ? count : 0, indexed);
}

/* Composite a source texture over the whole current RT (present-time blit).
 * `src` must be in PIXEL_SHADER_RESOURCE state (surfaces are, post-upload). */
static void d3d12_fullscreen_blit(BackendTexture *src)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    ID3D12DescriptorHeap *heaps[2];
    D3D12_VIEWPORT vp;
    D3D12_RECT sc;
    UINT slot;

    if (!src || !src->res || !s_fsquad_pso) return;
    d3d12_flush_uploads();   /* the surface texture was just FlushDirty'd -> make it resident */

    /* The source may be a render-target surface left in RENDER_TARGET state;
     * it must be PIXEL_SHADER_RESOURCE to sample. Transition on the frame list. */
    if (src->rstate != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        D3D12_RESOURCE_BARRIER tb;
        ZeroMemory(&tb, sizeof(tb));
        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tb.Transition.pResource = src->res;
        tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        tb.Transition.StateBefore = src->rstate;
        tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &tb);
        src->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    heaps[0] = s_srv_ring; heaps[1] = s_sampler_heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 2, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, s_root_sig);
    ID3D12GraphicsCommandList_SetPipelineState(cl, s_fsquad_pso);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(s_viewport_cb->res));
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(s_fog_cb->res));

    slot = s_srv_ring_next++;
    if (s_srv_ring_next >= s_srv_ring_cap) s_srv_ring_next = 1;   /* [RT2-P3] skip reserved slot 0 */
    ID3D12Device_CopyDescriptorsSimple(g_d3d12.device, 1,
        cpu_handle(s_srv_ring, slot, s_srv_stage_size),
        cpu_handle(s_srv_stage, src->srv_slot, s_srv_stage_size),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_handle(s_srv_ring, slot, s_srv_stage_size));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 3, gpu_handle(s_sampler_heap, SAMP_POINT_CLAMP, s_sampler_size));

    vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f; vp.Width = (float)g_backend.width; vp.Height = (float)g_backend.height;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    sc.left = 0; sc.top = 0; sc.right = g_backend.width; sc.bottom = g_backend.height;
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);
    /* This path set PSO + topology directly -> invalidate the bind cache so any
     * later bind_and_draw on this list rebinds them (heaps/rootsig/CBVs were
     * re-set identically above, so s_frame_static_bound stays valid). */
    s_last_pso  = s_fsquad_pso;
    s_last_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

/* ---- offscreen screen-space passes (shadow/light/SSR) ------------------- */

static int d3d12_create_pass_root_sig(void)
{
    D3D12_DESCRIPTOR_RANGE srv_range;
    D3D12_ROOT_PARAMETER params[2];
    D3D12_STATIC_SAMPLER_DESC samp;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    ID3D10Blob *sig = NULL, *err = NULL;
    HRESULT hr;

    ZeroMemory(&srv_range, sizeof(srv_range));
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 3; srv_range.BaseShaderRegister = 0;   /* t0-t2 */
    srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    ZeroMemory(params, sizeof(params));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;              /* b0 pass CB */
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; /* t0-t2 */
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    ZeroMemory(&samp, sizeof(samp));
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0; samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    ZeroMemory(&rsd, sizeof(rsd));
    rsd.NumParameters = 2; rsd.pParameters = params;
    rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &samp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;

    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        d3d12_diag("pass rootsig serialize 0x%08lX: %s", hr,
                   err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no blob)");
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    hr = ID3D12Device_CreateRootSignature(g_d3d12.device, 0,
            ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
            &IID_ID3D12RootSignature, (void **)&s_pass_root_sig);
    ID3D10Blob_Release(sig);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) { d3d12_diag("pass rootsig create 0x%08lX", hr); return 0; }
    d3d12_diag("pass root sig OK");
    return 1;
}

static ID3D12PipelineState *d3d12_get_pass_pso(const void *ps, SIZE_T ps_len, int blend)
{
    int i;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    ID3D12PipelineState *pso = NULL;
    for (i = 0; i < s_pass_pso_count; i++)
        if (s_pass_pso[i].ps == ps && s_pass_pso[i].blend == blend) return s_pass_pso[i].pso;
    if (s_pass_pso_count >= (int)(sizeof(s_pass_pso)/sizeof(s_pass_pso[0]))) return NULL;
    ZeroMemory(&pd, sizeof(pd));
    pd.pRootSignature = s_pass_root_sig;
    pd.VS.pShaderBytecode = SH_BC(vs_fullscreen); pd.VS.BytecodeLength = SH_LEN(vs_fullscreen);
    pd.PS.pShaderBytecode = ps; pd.PS.BytecodeLength = ps_len;
    d3d12_fill_blend(blend, &pd.BlendState);
    d3d12_fill_ds(DS_Z_OFF_WRITE_OFF, &pd.DepthStencilState);
    d3d12_fill_raster(0, &pd.RasterizerState);
    pd.SampleMask = 0xFFFFFFFFu;
    pd.InputLayout.NumElements = 0;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN;   /* color-only, no depth bound */
    pd.SampleDesc.Count = 1;
    if (FAILED(d3d12_create_pso("pass", -1, blend, -1, 0, &pd, &pso))) {
        d3d12_diag("pass PSO create FAILED (blend=%d)", blend);
        return NULL;
    }
    s_pass_pso[s_pass_pso_count].ps = ps;
    s_pass_pso[s_pass_pso_count].blend = blend;
    s_pass_pso[s_pass_pso_count].pso = pso;
    s_pass_pso_count++;
    return pso;
}

/* Bump-allocate a 256-aligned constant-buffer slice from the current frame's
 * upload ring and copy `data` into it. Safe: the ring slot is recycled only
 * after its frame's fence completes. Returns the GPU VA (0 on overflow). */
static D3D12_GPU_VIRTUAL_ADDRESS d3d12_ring_cb(const void *data, UINT size)
{
    UINT fi = g_d3d12.frame_index, cur;
    UINT asz = (size + 255u) & ~255u;
    if (!s_upload_cpu[fi]) return 0;
    cur = (s_upload_off[fi] + 255u) & ~255u;
    if ((UINT64)cur + asz > D3D12_UPLOAD_RING_BYTES) { WRAPPER_LOG("D3D12 CB ring overflow"); return 0; }
    memcpy(s_upload_cpu[fi] + cur, data, size);
    s_upload_off[fi] = cur + asz;
    return s_upload_gpu[fi] + cur;
}

/* Run one full-screen deferred pass: sample scene depth (t0) + gbuffer (t1) +
 * scene-copy (t2) [placeholders where a resource doesn't exist yet], blend the
 * PS output onto the current swapchain RT. srv_slots[] are STAGING-heap slots;
 * missing ones are padded with the depth slot (shaders .Load, ignore). */
static void d3d12_fullscreen_pass(const void *ps, SIZE_T ps_len, int blend,
                                  const void *cbdata, UINT cbsize,
                                  const UINT *srv_slots, int nsrv)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    ID3D12PipelineState *pso;
    ID3D12DescriptorHeap *heaps[2];
    D3D12_GPU_VIRTUAL_ADDRESS cbva;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    UINT ring0, i, fi;
    if (!g_d3d12.device || !s_pass_root_sig || !s_depth_tex || g_backend.device_removed) return;
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    d3d12_flush_uploads();
    pso = d3d12_get_pass_pso(ps, ps_len, blend);
    if (!pso) return;
    cbva = d3d12_ring_cb(cbdata, cbsize);
    if (!cbva) return;
    fi = g_d3d12.frame_index;

    /* Depth -> PIXEL_SHADER_RESOURCE so the pass can sample it. */
    if (s_depth_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s_depth_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    /* Color-only RT (no DSV -- depth is a shader input this pass). */
    rtv = d3d12_rtv_handle(fi);
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);

    heaps[0] = s_srv_ring; heaps[1] = s_sampler_heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 2, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, s_pass_root_sig);
    ID3D12GraphicsCommandList_SetPipelineState(cl, pso);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, cbva);

    /* Copy the 3 SRVs into contiguous ring slots (pad missing with depth). */
    ring0 = s_srv_ring_next;
    if (ring0 + 3 >= s_srv_ring_cap) ring0 = 1;   /* [RT2-P3] skip reserved slot 0 */
    for (i = 0; i < 3; i++) {
        /* Pad missing SRVs with the ZERO texture (matches d3d11's cleared
         * gbuffer/absent scene-copy), NOT depth -- depth as "normal/matid"
         * garbage makes the shadow shader over-darken. */
        UINT src = (i < (UINT)nsrv) ? srv_slots[i] : (s_black_tex ? s_black_tex->srv_slot : s_depth_srv_slot);
        ID3D12Device_CopyDescriptorsSimple(g_d3d12.device, 1,
            cpu_handle(s_srv_ring, ring0 + i, s_srv_stage_size),
            cpu_handle(s_srv_stage, src, s_srv_stage_size),
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    s_srv_ring_next = ring0 + 3;
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 1, gpu_handle(s_srv_ring, ring0, s_srv_stage_size));

    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &s_cur_vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &s_cur_scissor);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);

    /* Restore: depth back to writable, RT with DSV for subsequent world/VFX. */
    if (s_depth_state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu_handle(s_dsv_heap, 0, s_dsv_size);
        ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    }
    /* We changed root sig + PSO + RT -> invalidate the main draw path's cache. */
    s_frame_static_bound = 0;
    s_last_pso  = NULL;
    s_last_topo = (D3D_PRIMITIVE_TOPOLOGY)-1;
    s_gbuf_bound = 0;   /* restored single-RT above; a later world draw rebinds MRT */
    s_soft_depth_bound = 0;   /* [round Y YI] writable DSV rebound above */
}

static BackendConstBuffer *d3d12_cb_create(UINT size)
{
    BackendConstBuffer *cb;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC bd;
    HRESULT hr;
    UINT asz = (size + 255u) & ~255u;

    cb = (BackendConstBuffer *)calloc(1, sizeof(*cb));
    if (!cb) return NULL;
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=asz; bd.Height=1; bd.DepthOrArraySize=1;
    bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&cb->res);
    if (FAILED(hr)) { free(cb); return NULL; }
    { D3D12_RANGE r; r.Begin=0; r.End=0; ID3D12Resource_Map(cb->res, 0, &r, &cb->mapped); }
    cb->size = asz;
    return cb;
}

/* ---- textures ---------------------------------------------------------- */

/* Batched texture uploader: record every texture copy on ONE persistent copy
 * list and keep its staging buffers alive; flush (execute + single wait + free
 * staging) is deferred to just-before-use (draw/blit) or a size threshold,
 * instead of a full GPU stall per texture -- otherwise frontend asset load,
 * which uploads hundreds of textures, crawls at <1 fps. */
static int              s_copy_open;
static ID3D12Resource **s_up_staging;
static int              s_up_count, s_up_cap;
static UINT64           s_up_bytes;
static UINT64           s_copy_fence;   /* fence value of the last submitted copy batch */

static void d3d12_copy_ensure(void)
{
    if (!s_copy_open) {
        /* Reusing the copy allocator requires its prior batch to be GPU-done.
         * We no longer wait_idle per flush (see below), so gate the reset on the
         * prior copy's fence -- almost always already passed (render work ran in
         * between), so this is a no-op stall in steady state. */
        if (s_copy_fence) d3d12_wait_value(s_copy_fence);
        ID3D12CommandAllocator_Reset(s_copy_alloc);
        ID3D12GraphicsCommandList_Reset(s_copy_list, s_copy_alloc, NULL);
        s_copy_open = 1;
    }
}
static void d3d12_flush_uploads(void)
{
    int i;
    ID3D12CommandList *lists[1];
    if (!s_copy_open) return;
    ID3D12GraphicsCommandList_Close(s_copy_list);
    lists[0] = (ID3D12CommandList *)s_copy_list;
    ID3D12CommandQueue_ExecuteCommandLists(g_d3d12.queue, 1, lists);
    /* The copy runs on the same DIRECT queue and is submitted BEFORE the render
     * list that reads the texture, so the copy is complete before any draw
     * sampling it -- no CPU wait_idle is needed for correctness (that full stall
     * per upload was the ~2x frame-time cost vs d3d11). The staging buffers only
     * need to outlive the copy: retire them behind the copy's fence and drain
     * them when the GPU passes it. */
    s_copy_fence = d3d12_signal();
    for (i = 0; i < s_up_count; i++)
        if (s_up_staging[i]) d3d12_retire_at(s_up_staging[i], s_copy_fence);
    s_up_count = 0; s_up_bytes = 0; s_copy_open = 0;
}

/* Submit any pending texture-upload copy batch AND block until the GPU has
 * finished it, so the just-uploaded texture is guaranteed resident before the
 * next draw samples it. The normal path defers the copy to the next draw's
 * flush and relies on same-queue ordering -- but empirically a texture uploaded
 * and sampled in the SAME present frame still reads black on that first frame
 * (the pre-race splash R10; the frontend background flash R11). Callers use this
 * ONLY for one-shot / on-entry uploads (loading screen, frontend backgrounds)
 * where the sub-millisecond stall is invisible; the per-frame texture path must
 * NOT use it (that stall was the ~2x frame-time cost vs d3d11). */
void Backend_FlushUploadsSync(void)
{
    if (!g_d3d12.device) return;
    d3d12_flush_uploads();
    if (s_copy_fence) d3d12_wait_value(s_copy_fence);
}
static void d3d12_up_track(ID3D12Resource *st, UINT64 bytes)
{
    if (s_up_count >= s_up_cap) {
        int nc = s_up_cap ? s_up_cap * 2 : 128;
        ID3D12Resource **n = (ID3D12Resource **)realloc(s_up_staging, (size_t)nc * sizeof(*n));
        if (!n) { ID3D12Resource_Release(st); return; }  /* drop (leak-safe) on OOM */
        s_up_staging = n; s_up_cap = nc;
    }
    s_up_staging[s_up_count++] = st; s_up_bytes += bytes;
}

/* Create a DEFAULT-heap 2D texture + its SRV in the staging heap (permanent
 * per-texture slot). rt=1 also allocates an RTV slot. Starts life in
 * PIXEL_SHADER_RESOURCE (or RENDER_TARGET) so the first bind needs no barrier. */
static BackendTexture *d3d12_tex_create(UINT w, UINT h, DXGI_FORMAT fmt, int rt)
{
    BackendTexture *bt;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC   td;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    D3D12_RESOURCE_STATES init_state;
    HRESULT hr;

    if (!g_d3d12.device || w == 0 || h == 0) return NULL;
    d3d12_api_note("tex_create");   /* [H4 CRASH] object-lifetime breadcrumb */
    bt = (BackendTexture *)calloc(1, sizeof(*bt));
    if (!bt) return NULL;

    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&td, sizeof(td));
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Flags = rt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    init_state = rt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    {
        /* RT textures (e.g. the G-buffer) get a matching optimized clear value so
         * ClearRenderTargetView to {0,0,0,0} isn't flagged as a slow path (id=820). */
        D3D12_CLEAR_VALUE cv; ZeroMemory(&cv, sizeof(cv)); cv.Format = fmt;
        hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                init_state, rt ? &cv : NULL, &IID_ID3D12Resource, (void **)&bt->res);
    }
    if (FAILED(hr)) { free(bt); return NULL; }

    bt->fmt = fmt; bt->w = w; bt->h = h; bt->rstate = init_state;
    bt->has_rtv = rt; bt->valid = 1; bt->ref = 1; bt->gen = g_backend.device_generation;

    if (s_srv_stage_next >= s_srv_stage_cap) { WRAPPER_LOG("D3D12 SRV stage heap full"); s_srv_stage_next = 1; }
    bt->srv_slot = s_srv_stage_next++;
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = fmt; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(g_d3d12.device, bt->res, &srvd,
        cpu_handle(s_srv_stage, bt->srv_slot, s_srv_stage_size));

    if (rt) {
        if (s_tex_rtv_next >= s_tex_rtv_cap) { WRAPPER_LOG("D3D12 tex RTV heap full"); s_tex_rtv_next = 0; }
        bt->rtv_slot = s_tex_rtv_next++;
        ID3D12Device_CreateRenderTargetView(g_d3d12.device, bt->res, NULL,
            cpu_handle(s_tex_rtv_heap, bt->rtv_slot, s_tex_rtv_size));
    }
    return bt;
}

/* Record the copy of a filled staging buffer (footprint `fp`, `total` bytes)
 * into subresource 0 of `bt` at texel (dx,dy), with the state transitions and
 * staging lifetime of the whole-texture path. Shared by d3d12_tex_upload (whole
 * texture at 0,0) and Backend_TextureUploadRect (one dirty rectangle). Takes
 * ownership of `staging`. */
static void d3d12_tex_record_copy(BackendTexture *bt, ID3D12Resource *staging,
                                  const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pfp,
                                  UINT64 total, UINT dx, UINT dy)
{
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = *pfp;
    ID3D12GraphicsCommandList *cl;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    D3D12_RESOURCE_BARRIER b;
    D3D12_RESOURCE_STATES before, after;
    const D3D12_RESOURCE_STATES readable =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    int on_frame;

    /* [TDR FIX 2026-09-07] Record the transitions on the SAME list that will
     * execute them, and never misreport StateBefore.
     *
     * This always used s_copy_list while taking StateBefore from bt->rstate --
     * but bt->rstate is also mutated by barriers recorded on the FRAME list
     * (Backend_RTRegisterBoundPage transitions a page to PIXEL|NON_PIXEL for
     * the DXR bindless table), and the two lists are submitted independently
     * (d3d12_flush_uploads vs d3d12_frame_end). The copy list could therefore
     * declare a StateBefore the resource was not actually in yet, which is
     * undefined behavior and a device removal.
     *
     * With a frame open the frame list is also the CORRECT place for ordering:
     * one DIRECT queue, so the copy provably completes before that frame's
     * draws / DispatchRays sample the texture. The copy list still serves the
     * no-frame-open case (frontend asset load: hundreds of uploads, no stall). */
    on_frame = (g_d3d12.frame_open && g_d3d12.list) ? 1 : 0;
    before = bt->rstate;
    after  = before;
    /* Restore the state we found rather than forcing PIXEL_SHADER_RESOURCE, so a
     * bindless-registered page keeps its NON_PIXEL bit -- a DXR hit-shader read
     * is a compute read, and PIXEL-only is illegal for it. The font atlas
     * (ATLAS_PAGE 984 < DXR_BINDLESS_MAX) is exactly such a page and gets a
     * dirty-rectangle upload whenever new glyphs are rasterised. Anything
     * that was not shader-readable settles on PSR, as before. */
    if (!(after & readable)) after = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    if (on_frame) {
        cl = g_d3d12.list;
    } else {
        d3d12_copy_ensure();
        cl = s_copy_list;
    }
    ZeroMemory(&dst, sizeof(dst)); dst.pResource=bt->res; dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex=0;
    ZeroMemory(&src, sizeof(src)); src.pResource=staging; src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint=fp;
    ZeroMemory(&b, sizeof(b)); b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource=bt->res; b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore=before; b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    ID3D12GraphicsCommandList_CopyTextureRegion(cl, &dst, dx, dy, 0, &src, NULL);
    b.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter=after;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    bt->rstate = after;

    /* Staging lifetime follows the list it was recorded on: the frame list
     * signals the frame fence (plain retire), the copy list retires its whole
     * batch behind s_copy_fence in d3d12_flush_uploads. Tracking a frame-list
     * upload in s_up_staging would strand it -- d3d12_flush_uploads returns
     * early when !s_copy_open and would never drain it. */
    if (on_frame) {
        d3d12_retire(staging);          /* freed once this frame's GPU work completes */
    } else {
        d3d12_up_track(staging, total); /* keep alive until the copy batch flushes */
        /* Bound the batch so staging memory doesn't grow without limit during load. */
        if (s_up_count >= 128 || s_up_bytes > (96ull << 20)) d3d12_flush_uploads();
    }
}

/* Upload tightly/`src_pitch`-packed pixels into a DEFAULT texture via a staging
 * UPLOAD buffer + CopyTextureRegion on the one-shot copy list. */
static void d3d12_tex_upload(BackendTexture *bt, const void *px, UINT bytes_per_px, UINT src_pitch)
{
    D3D12_RESOURCE_DESC td;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT num_rows = 0; UINT64 row_bytes = 0, total = 0;
    ID3D12Resource *staging = NULL;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC bd;
    unsigned char *map = NULL;
    UINT y;
    HRESULT hr;

    if (!bt || !bt->res || !px) return;
    bt->res->lpVtbl->GetDesc(bt->res, &td);
    ID3D12Device_GetCopyableFootprints(g_d3d12.device, &td, 0, 1, 0, &fp, &num_rows, &row_bytes, &total);

    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=total; bd.Height=1; bd.DepthOrArraySize=1;
    bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&staging);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12 tex staging alloc 0x%08lX", hr); return; }

    { D3D12_RANGE r; r.Begin=0; r.End=0; ID3D12Resource_Map(staging, 0, &r, (void **)&map); }
    if (map) {
        UINT copy = (UINT)(row_bytes < src_pitch ? row_bytes : src_pitch);
        for (y = 0; y < bt->h; y++)
            memcpy(map + (size_t)y * fp.Footprint.RowPitch,
                   (const unsigned char *)px + (size_t)y * src_pitch, copy);
        ID3D12Resource_Unmap(staging, 0, NULL);
    }
    (void)bytes_per_px;

    d3d12_tex_record_copy(bt, staging, &fp, total, 0, 0);
}

/* ---- [SF FENCE MIPS 2026-08-10] coverage-preserving mipmaps for track cutout
 * pages -------------------------------------------------------------------
 * Track alpha-keyed pages (transparency type 1/2 — fences, foliage, signs) are
 * 64x64 and tile across large walls. With a single mip level the fine chain-link
 * mesh minifies into a moire "checkerboard" and its 1-bit alpha edge aliases into
 * a jagged cutout (the SF Pier-39 fence). A box-filtered mip chain with
 * COVERAGE-PRESERVED alpha fixes both: RGB stops moireing, and the fraction of
 * texels passing the alpha test stays constant with distance so the fence neither
 * dissolves nor thickens. Opaque/HUD/car pages are never routed here (gated at the
 * platform call site by page index + transparency type). All contained to the
 * backend, keyed off bt->want_mips. */

#define D3D12_MAX_MIPS 16

/* Full mip-chain length for a w x h texture. */
static UINT d3d12_mip_count(UINT w, UINT h)
{
    UINT n = 1, m = (w > h) ? w : h;
    while (m > 1) { m >>= 1; n++; }
    return n;
}

/* fraction (0..1) of texels whose alpha >= ref, over a BGRA8 buffer of n texels. */
static double d3d12_mip_coverage(const uint8_t *bgra, size_t n, int ref)
{
    size_t pass = 0, i;
    for (i = 0; i < n; i++) if (bgra[i * 4 + 3] >= ref) pass++;
    return n ? (double)pass / (double)n : 0.0;
}

/* Box-downsample a BGRA8 level (sw x sh) into dst (dw x dh, halved, min 1).
 * Alpha is a plain 2x2 average (preserves coverage); RGB is ALPHA-WEIGHTED
 * (sum(rgb*a)/sum(a)) so transparent color-keyed texels — which carry BLACK RGB
 * on type-2 pages (no alpha-bleed) — don't drag the wire color toward black at
 * coarse mips. Falls back to a plain RGB average when the 2x2 quad is fully
 * transparent. Odd dims clamp the far tap. */
static void d3d12_mip_box_down(const uint8_t *src, UINT sw, UINT sh,
                               uint8_t *dst, UINT dw, UINT dh)
{
    UINT x, y, c;
    for (y = 0; y < dh; y++) {
        UINT y0 = y * 2, y1 = (y * 2 + 1 < sh) ? y * 2 + 1 : y0;
        for (x = 0; x < dw; x++) {
            UINT x0 = x * 2, x1 = (x * 2 + 1 < sw) ? x * 2 + 1 : x0;
            const uint8_t *t[4];
            uint8_t *o = dst + ((size_t)y * dw + x) * 4;
            UINT k, asum, wsum;
            t[0] = src + ((size_t)y0 * sw + x0) * 4;
            t[1] = src + ((size_t)y0 * sw + x1) * 4;
            t[2] = src + ((size_t)y1 * sw + x0) * 4;
            t[3] = src + ((size_t)y1 * sw + x1) * 4;
            asum = (UINT)t[0][3] + t[1][3] + t[2][3] + t[3][3];
            o[3] = (uint8_t)((asum + 2) >> 2);                 /* plain alpha avg */
            wsum = asum ? asum : 4u;                           /* weight by alpha */
            for (c = 0; c < 3; c++) {
                UINT acc = 0;
                if (asum) for (k = 0; k < 4; k++) acc += (UINT)t[k][c] * t[k][3];
                else      for (k = 0; k < 4; k++) acc += (UINT)t[k][c];
                o[c] = (uint8_t)((acc + wsum / 2) / wsum);
            }
        }
    }
}

/* Rescale a mip's alpha in-place so fraction(alpha>=ref) is >= `target`, by
 * BOOSTING alpha (Castano alpha-coverage preservation). Binary-searches a
 * uniform alpha scale in [1, cap].
 *
 * [KESWICK REGRESSION FIX 2026-08-10] The scale is clamped to >= 1.0 — coverage
 * preservation may only ADD coverage to compensate for a coarser mip losing it,
 * never REMOVE it. The original allowed scale < 1 (search from lo=0), which for
 * type-1 pages (draw alpha_ref=1) was actively harmful: box-filtering naturally
 * GROWS coverage at ref=1 (blur spreads a thin wire's alpha over more texels), so
 * the search tried to shrink it back down to the level-0 target — and on the
 * discrete 0/255 alpha that coverage-vs-scale curve is a step function, so the
 * search overshot the step and landed on a scale that zeroed the fence. Result:
 * Keswick's thin fences dissolved at distance / popped in up close. Boost-only
 * makes type-1 a no-op (scale stays 1, plain box keeps the fence visible) while
 * type-2 (ref=0x80, coverage shrinks with distance) still boosts up to `cap` to
 * hold the SF chain-link solid. */
static void d3d12_mip_preserve_coverage(uint8_t *bgra, size_t n, int ref, double target)
{
    double lo = 1.0, hi = 32.0, scale = 1.0;   /* boost-only: scale >= 1 */
    int it;
    size_t i;
    if (target <= 0.0 || n == 0) return;
    for (it = 0; it < 16; it++) {
        double mid = 0.5 * (lo + hi), cov;
        size_t pass = 0;
        for (i = 0; i < n; i++) {
            int a = (int)(bgra[i * 4 + 3] * mid + 0.5);
            if (a >= ref) pass++;
        }
        cov = (double)pass / (double)n;
        if (cov < target) lo = mid; else hi = mid;
        scale = mid;
    }
    if (scale < 1.0) scale = 1.0;                 /* never reduce coverage */
    if (scale < 1.001) return;                    /* no-op (already >= target, e.g. type-1) */
    for (i = 0; i < n; i++) {
        int a = (int)(bgra[i * 4 + 3] * scale + 0.5);
        bgra[i * 4 + 3] = (uint8_t)(a > 255 ? 255 : a);
    }
}

/* Recreate bt->res as a MipLevels=n texture (same fmt/size), rebuilding the SRV
 * in the SAME srv_slot so the surface's cached bt pointer/SRV descriptor stay
 * valid. Returns 1 on success. */
static int d3d12_tex_make_mipped(BackendTexture *bt, UINT n)
{
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC td;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd; HRESULT hr; ID3D12Resource *nr = NULL;
    if (!bt || n < 1 || !g_d3d12.device) return 0;
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&td, sizeof(td));
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = bt->w; td.Height = bt->h; td.DepthOrArraySize = 1; td.MipLevels = (UINT16)n;
    td.Format = bt->fmt; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void **)&nr);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12 mip tex create 0x%08lX", hr); return 0; }
    if (bt->res) {
        /* [TDR FIX 2026-09-07] Was an IMMEDIATE Release here, which breaks the
         * deferred-deletion contract at the top of this file: a queued command list
         * may still reference the old resource. Route it through the retire queue,
         * and drop it from the DXR bindless table first -- otherwise the reflection
         * slot describes freed memory, and since the replacement is created just
         * above (very likely at the recycled address) the raw-pointer dedup in
         * d3d12_dxr_register_texture would match the dead entry and never rebuild
         * the SRV for the new MipLevels. */
        d3d12_dxr_unregister_texture(bt->res);
        d3d12_retire(bt->res);
    }
    bt->res = nr;
    bt->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    bt->mip_levels = n;
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = bt->fmt; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = n;
    ID3D12Device_CreateShaderResourceView(g_d3d12.device, bt->res, &srvd,
        cpu_handle(s_srv_stage, bt->srv_slot, s_srv_stage_size));
    return 1;
}

/* Upload a full BGRA8 mip chain (levels[0..n-1], level0 = bt->w x bt->h) across
 * all n subresources of bt->res, via one UPLOAD staging buffer + n copies. Same
 * copy-list/barrier pattern as d3d12_tex_upload, one barrier over ALL subs. */
static void d3d12_tex_upload_chain(BackendTexture *bt, uint8_t **levels, UINT n)
{
    D3D12_RESOURCE_DESC td;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[D3D12_MAX_MIPS];
    UINT rows[D3D12_MAX_MIPS]; UINT64 rowbytes[D3D12_MAX_MIPS], total = 0;
    ID3D12Resource *staging = NULL; D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
    unsigned char *map = NULL; HRESULT hr; UINT i;
    if (!bt || !bt->res || n == 0 || n > D3D12_MAX_MIPS) return;
    bt->res->lpVtbl->GetDesc(bt->res, &td);
    ID3D12Device_GetCopyableFootprints(g_d3d12.device, &td, 0, n, 0, fp, rows, rowbytes, &total);
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=total; bd.Height=1; bd.DepthOrArraySize=1;
    bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&staging);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12 mip staging alloc 0x%08lX", hr); return; }
    { D3D12_RANGE r; r.Begin=0; r.End=0; ID3D12Resource_Map(staging, 0, &r, (void **)&map); }
    if (map) {
        for (i = 0; i < n; i++) {
            UINT lw = bt->w >> i, lh = bt->h >> i, y, src_pitch;
            if (lw == 0) lw = 1; if (lh == 0) lh = 1;
            src_pitch = lw * 4u;
            for (y = 0; y < lh; y++)
                memcpy(map + fp[i].Offset + (size_t)y * fp[i].Footprint.RowPitch,
                       levels[i] + (size_t)y * src_pitch,
                       (size_t)((rowbytes[i] < src_pitch) ? rowbytes[i] : src_pitch));
        }
        ID3D12Resource_Unmap(staging, 0, NULL);
    }
    {
        ID3D12GraphicsCommandList *cl; D3D12_TEXTURE_COPY_LOCATION dst, src; D3D12_RESOURCE_BARRIER b;
        d3d12_copy_ensure(); cl = s_copy_list;
        ZeroMemory(&b, sizeof(b)); b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource=bt->res; b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore=bt->rstate; b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
        for (i = 0; i < n; i++) {
            ZeroMemory(&dst, sizeof(dst)); dst.pResource=bt->res; dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex=i;
            ZeroMemory(&src, sizeof(src)); src.pResource=staging; src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint=fp[i];
            ID3D12GraphicsCommandList_CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);
        }
        b.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
        bt->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        d3d12_up_track(staging, total);
    }
    if (s_up_count >= 128 || s_up_bytes > (96ull << 20)) d3d12_flush_uploads();
}

/* Build + upload a coverage-preserving mip chain for a track cutout page from a
 * tightly-packed BGRA8 level-0 image (bt->w x bt->h). Recreates bt->res as mipped
 * on first use. Falls back to a plain single-level upload on any failure. */
static void d3d12_tex_upload_mipped(BackendTexture *bt, const uint8_t *bgra0)
{
    UINT n, i; uint8_t *levels[D3D12_MAX_MIPS]; double target; size_t l0n; int ref;
    if (!bt || !bgra0) return;
    if (bt->w < 2 || bt->h < 2) { d3d12_tex_upload(bt, bgra0, 4, bt->w * 4u); return; }
    n = d3d12_mip_count(bt->w, bt->h);
    if (n > D3D12_MAX_MIPS) n = D3D12_MAX_MIPS;
    if (bt->mip_levels < n && !d3d12_tex_make_mipped(bt, n)) {
        d3d12_tex_upload(bt, bgra0, 4, bt->w * 4u); return;
    }
    ref = (bt->mip_alpha_ref > 0) ? bt->mip_alpha_ref : 0x80;
    l0n = (size_t)bt->w * bt->h;
    levels[0] = (uint8_t *)malloc(l0n * 4);
    if (!levels[0]) return;
    memcpy(levels[0], bgra0, l0n * 4);
    target = d3d12_mip_coverage(levels[0], l0n, ref);
    for (i = 1; i < n; i++) {
        UINT pw = bt->w >> (i - 1), ph = bt->h >> (i - 1);
        UINT lw = bt->w >> i, lh = bt->h >> i;
        if (pw == 0) pw = 1; if (ph == 0) ph = 1;
        if (lw == 0) lw = 1; if (lh == 0) lh = 1;
        levels[i] = (uint8_t *)malloc((size_t)lw * lh * 4);
        if (!levels[i]) { UINT k; for (k = 0; k < i; k++) free(levels[k]); return; }
        d3d12_mip_box_down(levels[i - 1], pw, ph, levels[i], lw, lh);
        d3d12_mip_preserve_coverage(levels[i], (size_t)lw * lh, ref, target);
    }
    d3d12_tex_upload_chain(bt, levels, n);
    for (i = 0; i < n; i++) free(levels[i]);
}

/* ---- render-core init / teardown --------------------------------------- */

/* Reuse *pbt if it already matches w/h/fmt (just re-upload); else create a fresh
 * texture, release the old, and swap it in. `pixels` are tightly packed in `fmt`
 * at `pitch` bytes/row (already converted -- raw upload, no format handling). */
static void d3d12_bt_recreate_from_init(BackendTexture **pbt, UINT w, UINT h,
                                        DXGI_FORMAT fmt, const void *pixels, UINT pitch)
{
    BackendTexture *dst = pbt ? *pbt : NULL;
    if (dst && dst->res && dst->w == w && dst->h == h && dst->fmt == fmt) {
        d3d12_tex_upload(dst, pixels, 4, pitch);   /* reuse: no descriptor-slot churn */
        return;
    }
    {
        BackendTexture *nbt = d3d12_tex_create(w, h, fmt, 0);
        if (!nbt) return;
        d3d12_tex_upload(nbt, pixels, 4, pitch);
        if (pbt) { if (dst) Backend_TextureRelease(dst); *pbt = nbt; }
    }
}

/* Flushed init-diagnostic sink (WRAPPER_LOG is not captured in the standalone
 * exe, so root-sig serialize errors etc. would otherwise be invisible). */
static void d3d12_diag(const char *fmt, ...)
{
    FILE *f = fopen("log/d3d12_init.log", "a");
    if (f) { va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap); fputc('\n', f); fflush(f); fclose(f); }
}

/* [H4 CRASH 2026-10-02] See the forward declaration for why this is not
 * WRAPPER_LOG. Shares gpu_d3d_debug.log with the device-removal post-mortem. */
static void d3d12_forensic(const char *fmt, ...)
{
    FILE *f = fopen("log/gpu_d3d_debug.log", "a");
    if (f) { va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap); fputc('\n', f); fflush(f); fclose(f); }
}

static int d3d12_create_root_sig(void)
{
    D3D12_DESCRIPTOR_RANGE srv_range, samp_range, sunvis_range;
    D3D12_ROOT_PARAMETER params[6];
    D3D12_ROOT_SIGNATURE_DESC rsd;
    ID3D10Blob *sig = NULL, *err = NULL;
    HRESULT hr;

    ZeroMemory(&srv_range, sizeof(srv_range));
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1; srv_range.BaseShaderRegister = 0;
    srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ZeroMemory(&sunvis_range, sizeof(sunvis_range));   /* [RT2-P3] t1 sun-shadow mask */
    sunvis_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    sunvis_range.NumDescriptors = 1; sunvis_range.BaseShaderRegister = 1;
    sunvis_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ZeroMemory(&samp_range, sizeof(samp_range));
    samp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samp_range.NumDescriptors = 1; samp_range.BaseShaderRegister = 0;
    samp_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    ZeroMemory(params, sizeof(params));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;              /* b0 VS: viewport */
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;              /* b0 PS: fog */
    params[1].Descriptor.ShaderRegister = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; /* t0 PS: texture */
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &srv_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; /* s0 PS: sampler */
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &samp_range;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;              /* b1 PS: SDF/FX */
    params[4].Descriptor.ShaderRegister = 1;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; /* [RT2-P3] t1 PS: sunvis */
    params[5].DescriptorTable.NumDescriptorRanges = 1;
    params[5].DescriptorTable.pDescriptorRanges = &sunvis_range;
    params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    ZeroMemory(&rsd, sizeof(rsd));
    rsd.NumParameters = 6; rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        d3d12_diag("SerializeRootSignature 0x%08lX: %s", hr,
                   err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no blob)");
        WRAPPER_LOG("D3D12 SerializeRootSignature 0x%08lX", hr);
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    hr = ID3D12Device_CreateRootSignature(g_d3d12.device, 0,
            ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
            &IID_ID3D12RootSignature, (void **)&s_root_sig);
    ID3D10Blob_Release(sig);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) { d3d12_diag("CreateRootSignature 0x%08lX", hr); return 0; }
    d3d12_diag("root sig OK");
    return 1;
}

static void d3d12_create_samplers(void)
{
    D3D12_SAMPLER_DESC sd;
    int i;
    static const struct { D3D12_FILTER f; D3D12_TEXTURE_ADDRESS_MODE a; } tbl[SAMP_STATE_COUNT] = {
        { D3D12_FILTER_MIN_MAG_MIP_POINT,  D3D12_TEXTURE_ADDRESS_MODE_WRAP  }, /* SAMP_POINT_WRAP  */
        { D3D12_FILTER_MIN_MAG_MIP_POINT,  D3D12_TEXTURE_ADDRESS_MODE_CLAMP }, /* SAMP_POINT_CLAMP */
        { D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP  }, /* SAMP_LINEAR_WRAP */
        { D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP }, /* SAMP_LINEAR_CLAMP*/
    };
    /* [round I IB item 5] ANISOTROPIC filtering on the LINEAR + WRAP sampler: the world's tiled pages (road, verge,
     * walls) seen at a grazing angle. With MaxAnisotropy 1 the footprint was one isotropic tap set, so a road far
     * ahead shimmered (or, with the opaque mips on, went blurry along the view axis). TD5RE_ANISO = the max
     * anisotropy, default 8, 0 (or 1) = the old trilinear sampler; clamped to 16. The CLAMP samplers (HUD, fonts,
     * frontend, full-screen passes) and the POINT ones keep their filter. */
    static int s_aniso = -1;
    if (s_aniso < 0) {
        const char *e = getenv("TD5RE_ANISO");
        s_aniso = (e && e[0]) ? atoi(e) : 8;
        if (s_aniso < 0) s_aniso = 0;
        if (s_aniso > 16) s_aniso = 16;
        d3d12_diag("sampler: LINEAR_WRAP anisotropy %d (TD5RE_ANISO, %s)", s_aniso,
                   s_aniso > 1 ? "anisotropic" : "off, trilinear");
        WRAPPER_LOG("D3D12 sampler: LINEAR_WRAP max anisotropy %d (TD5RE_ANISO)", s_aniso);
    }
    for (i = 0; i < SAMP_STATE_COUNT; i++) {
        ZeroMemory(&sd, sizeof(sd));
        sd.Filter = tbl[i].f;
        sd.AddressU = sd.AddressV = sd.AddressW = tbl[i].a;
        sd.MaxAnisotropy = 1;
        if (i == SAMP_LINEAR_WRAP && s_aniso > 1) {
            sd.Filter = D3D12_FILTER_ANISOTROPIC;
            sd.MaxAnisotropy = (UINT)s_aniso;
        }
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sd.MinLOD = 0.0f; sd.MaxLOD = D3D12_FLOAT32_MAX;
        ID3D12Device_CreateSampler(g_d3d12.device, &sd, cpu_handle(s_sampler_heap, i, s_sampler_size));
    }
}

/* Create (or recreate on resize) the R32_TYPELESS scene depth: texture + 2 DSVs
 * (writable/read-only) + R32_FLOAT SRV. On resize the DSV heap + staging SRV
 * slot are reused; only the texture + views rebuild at the new size. Caller must
 * have the GPU idle. */
static int d3d12_create_depth(int w, int h)
{
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC td; D3D12_CLEAR_VALUE cv;
    D3D12_DEPTH_STENCIL_VIEW_DESC dvd; D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    HRESULT hr;
    if (s_depth_tex) { ID3D12Resource_Release(s_depth_tex); s_depth_tex = NULL; }
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&td, sizeof(td)); td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = (UINT64)w; td.Height = (UINT)h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    ZeroMemory(&cv, sizeof(cv)); cv.Format = DXGI_FORMAT_D32_FLOAT; cv.DepthStencil.Depth = 1.0f;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, &IID_ID3D12Resource, (void **)&s_depth_tex);
    if (FAILED(hr)) { d3d12_diag("depth create 0x%08lX (%dx%d)", hr, w, h); return 0; }
    s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    if (!s_dsv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd; ZeroMemory(&hd, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&s_dsv_heap))) return 0;
        s_dsv_size = ID3D12Device_GetDescriptorHandleIncrementSize(g_d3d12.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        s_depth_srv_slot = s_srv_stage_next++;
    }
    ZeroMemory(&dvd, sizeof(dvd)); dvd.Format = DXGI_FORMAT_D32_FLOAT; dvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateDepthStencilView(g_d3d12.device, s_depth_tex, &dvd, cpu_handle(s_dsv_heap, 0, s_dsv_size));
    dvd.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    ID3D12Device_CreateDepthStencilView(g_d3d12.device, s_depth_tex, &dvd, cpu_handle(s_dsv_heap, 1, s_dsv_size));
    ZeroMemory(&srvd, sizeof(srvd)); srvd.Format = DXGI_FORMAT_R32_FLOAT;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(g_d3d12.device, s_depth_tex, &srvd,
        cpu_handle(s_srv_stage, s_depth_srv_slot, s_srv_stage_size));
    return 1;
}

static int d3d12_render_core_init(int width, int height)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    HRESULT hr;
    UINT i;

    if (!d3d12_create_root_sig()) return 0;
    if (!d3d12_create_pass_root_sig()) return 0;

    /* Shader-visible SAMPLER heap (4 samplers). */
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; hd.NumDescriptors = SAMP_STATE_COUNT;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&s_sampler_heap))) return 0;
    s_sampler_size = ID3D12Device_GetDescriptorHandleIncrementSize(g_d3d12.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    d3d12_create_samplers();

    s_srv_stage_size = ID3D12Device_GetDescriptorHandleIncrementSize(g_d3d12.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    /* CPU-only staging SRV heap (one permanent slot per texture). */
    s_srv_stage_cap = 8192;
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = s_srv_stage_cap;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&s_srv_stage))) return 0;
    s_srv_stage_next = 1;   /* slot 0 reserved for a null/white default */

    /* Shader-visible SRV ring (one slot per textured draw, wraps per frame).
     * [RT2-P3] Slot 0 is RESERVED for the RT sun-visibility SRV (t1); the ring
     * cycles [1..cap) so it never clobbers it. */
    s_srv_ring_cap = 16384;
    s_srv_ring_next = 1;
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = s_srv_ring_cap;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&s_srv_ring))) return 0;

    /* RTV heap for render-target textures (surfaces / G-buffer). */
    s_tex_rtv_size = g_d3d12.rtv_size;
    s_tex_rtv_cap = 256;
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = s_tex_rtv_cap;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&s_tex_rtv_heap))) return 0;

    /* Scene depth buffer (R32_TYPELESS: DSV + SRV) -- see d3d12_create_depth. */
    if (!d3d12_create_depth(width, height)) return 0;

    /* Per-frame persistent-mapped UPLOAD ring. */
    for (i = 0; i < D3D12_FRAME_COUNT; i++) {
        D3D12_HEAP_PROPERTIES hp;
        D3D12_RESOURCE_DESC   bd;
        void *p = NULL;
        ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        ZeroMemory(&bd, sizeof(bd));
        bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=D3D12_UPLOAD_RING_BYTES; bd.Height=1;
        bd.DepthOrArraySize=1; bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1;
        bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&s_upload[i]);
        if (FAILED(hr)) return 0;
        { D3D12_RANGE r; r.Begin=0; r.End=0; ID3D12Resource_Map(s_upload[i], 0, &r, &p); }
        s_upload_cpu[i] = (unsigned char *)p;
        s_upload_gpu[i] = ID3D12Resource_GetGPUVirtualAddress(s_upload[i]);
        s_upload_off[i] = 0;
    }

    /* One-shot copy command list (texture uploads, closed until used). */
    if (FAILED(ID3D12Device_CreateCommandAllocator(g_d3d12.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&s_copy_alloc))) return 0;
    if (FAILED(ID3D12Device_CreateCommandList(g_d3d12.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            s_copy_alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&s_copy_list))) return 0;
    ID3D12GraphicsCommandList_Close(s_copy_list);

    /* Builtin PS bytecode table. */
    s_builtin_ps[PS_MODULATE].bc        = SH_BC(ps_modulate);        s_builtin_ps[PS_MODULATE].len        = SH_LEN(ps_modulate);
    s_builtin_ps[PS_MODULATE_ALPHA].bc  = SH_BC(ps_modulate_alpha);  s_builtin_ps[PS_MODULATE_ALPHA].len  = SH_LEN(ps_modulate_alpha);
    s_builtin_ps[PS_DECAL].bc           = SH_BC(ps_decal);           s_builtin_ps[PS_DECAL].len           = SH_LEN(ps_decal);
    s_builtin_ps[PS_LUMINANCE_ALPHA].bc = SH_BC(ps_luminance_alpha); s_builtin_ps[PS_LUMINANCE_ALPHA].len = SH_LEN(ps_luminance_alpha);
    s_builtin_ps[PS_MODULATE_G].bc      = SH_BC(ps_modulate_g);      s_builtin_ps[PS_MODULATE_G].len      = SH_LEN(ps_modulate_g);
    s_builtin_ps[PS_MODULATE_ALPHA_G].bc= SH_BC(ps_modulate_alpha_g);s_builtin_ps[PS_MODULATE_ALPHA_G].len= SH_LEN(ps_modulate_alpha_g);
    s_builtin_ps[PS_MODULATE_SHADOWED].bc       = SH_BC(ps_modulate_shadowed);       s_builtin_ps[PS_MODULATE_SHADOWED].len       = SH_LEN(ps_modulate_shadowed);
    s_builtin_ps[PS_MODULATE_ALPHA_SHADOWED].bc = SH_BC(ps_modulate_alpha_shadowed); s_builtin_ps[PS_MODULATE_ALPHA_SHADOWED].len = SH_LEN(ps_modulate_alpha_shadowed);

    /* Persistent viewport (b0 VS) + fog (b0 PS) const buffers. */
    s_viewport_cb = d3d12_cb_create(sizeof(ViewportCB));
    s_fog_cb      = d3d12_cb_create(sizeof(FogCB));
    if (!s_viewport_cb || !s_fog_cb) return 0;
    { ViewportCB vp; ZeroMemory(&vp,sizeof(vp)); vp.viewportWidth=(float)width; vp.viewportHeight=(float)height;
      memcpy(s_viewport_cb->mapped, &vp, sizeof(vp)); }
    { FogCB fog; ZeroMemory(&fog,sizeof(fog)); memcpy(s_fog_cb->mapped, &fog, sizeof(fog)); }

    /* 1x1 white default texture (also validates the whole texture upload path
     * -- CreateCommittedResource + staging + CopyTextureRegion + barriers + SRV
     * -- against the debug layer at init). */
    s_white_tex = d3d12_tex_create(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (!s_white_tex) return 0;
    { unsigned int wp = 0xFFFFFFFFu; d3d12_tex_upload(s_white_tex, &wp, 4, 4); }
    /* 1x1 zero texture: the offscreen passes bind it at t1/t2 until the real
     * gbuffer/scene-copy exist, mirroring d3d11's gbuffer cleared-to-0 (matid 0
     * = legacy fallback) so the shaders take the same path. */
    s_black_tex = d3d12_tex_create(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (!s_black_tex) return 0;
    { unsigned int bp = 0x00000000u; d3d12_tex_upload(s_black_tex, &bp, 4, 4); }
    d3d12_flush_uploads();

    /* Warm-up PSO: exercises get_pso + validates root-sig/shader/layout wiring
     * against the debug layer at init (before any frame). */
    if (!d3d12_get_pso(0, PS_MODULATE, BLEND_SRCALPHA_INVSRC, DS_Z_OFF_WRITE_OFF, 0, 0, 0)) return 0;

    /* Present-time fullscreen blit PSO (no input layout; SV_VertexID triangle). */
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        ZeroMemory(&pd, sizeof(pd));
        pd.pRootSignature = s_root_sig;
        pd.VS.pShaderBytecode = SH_BC(vs_fullscreen); pd.VS.BytecodeLength = SH_LEN(vs_fullscreen);
        pd.PS.pShaderBytecode = SH_BC(ps_composite);  pd.PS.BytecodeLength = SH_LEN(ps_composite);
        d3d12_fill_blend(BLEND_OPAQUE, &pd.BlendState);
        d3d12_fill_ds(DS_Z_OFF_WRITE_OFF, &pd.DepthStencilState);
        d3d12_fill_raster(0, &pd.RasterizerState);
        pd.SampleMask = 0xFFFFFFFFu;
        pd.InputLayout.NumElements = 0;   /* fullscreen triangle from SV_VertexID */
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT; pd.SampleDesc.Count = 1;
        if (FAILED(d3d12_create_pso("fsquad", -1, -1, -1, 0, &pd, &s_fsquad_pso))) {
            WRAPPER_LOG("D3D12 fsquad PSO create FAILED");
            return 0;
        }
    }

    d3d12_diag("render_core_init OK (samplers+heaps+upload+white+PSOs)");
    WRAPPER_LOG("D3D12 render core: root sig + %d samplers + heaps + %uMB upload ring x%d + warm PSO OK",
                SAMP_STATE_COUNT, D3D12_UPLOAD_RING_BYTES >> 20, D3D12_FRAME_COUNT);
    return 1;
}

static void d3d12_render_core_shutdown(void)
{
    int i;
    d3d12_flush_uploads();
    free(s_up_staging); s_up_staging = NULL; s_up_cap = 0;
    if (s_fsquad_pso)  { ID3D12PipelineState_Release(s_fsquad_pso); s_fsquad_pso = NULL; }
    for (i = 0; i < s_pass_pso_count; i++) if (s_pass_pso[i].pso) ID3D12PipelineState_Release(s_pass_pso[i].pso);
    s_pass_pso_count = 0;
    if (s_pass_root_sig) { ID3D12RootSignature_Release(s_pass_root_sig); s_pass_root_sig = NULL; }
    if (s_white_tex)   { if (s_white_tex->res) ID3D12Resource_Release(s_white_tex->res); free(s_white_tex); s_white_tex = NULL; }
    if (s_black_tex)   { if (s_black_tex->res) ID3D12Resource_Release(s_black_tex->res); free(s_black_tex); s_black_tex = NULL; }
    if (s_gbuffer_tex) { if (s_gbuffer_tex->res) ID3D12Resource_Release(s_gbuffer_tex->res); free(s_gbuffer_tex); s_gbuffer_tex = NULL; s_gbuffer_enabled = 0; s_gbuf_bound = 0; }
    if (s_scene_copy)  { if (s_scene_copy->res) ID3D12Resource_Release(s_scene_copy->res); free(s_scene_copy); s_scene_copy = NULL; }
    /* [PAUSE RENDER CACHE] freeze-frame texture (see Backend_SceneSnapshot*). */
    if (s_pause_snap)  { if (s_pause_snap->res) ID3D12Resource_Release(s_pause_snap->res); free(s_pause_snap); s_pause_snap = NULL; }
    s_pause_snap_valid = 0;
    if (s_copy_list)   { ID3D12GraphicsCommandList_Release(s_copy_list); s_copy_list = NULL; }
    if (s_copy_alloc)  { ID3D12CommandAllocator_Release(s_copy_alloc); s_copy_alloc = NULL; }
    if (s_viewport_cb) { if (s_viewport_cb->res) ID3D12Resource_Release(s_viewport_cb->res); free(s_viewport_cb); s_viewport_cb = NULL; }
    if (s_fog_cb)      { if (s_fog_cb->res)      ID3D12Resource_Release(s_fog_cb->res);      free(s_fog_cb);      s_fog_cb = NULL; }
    for (i = 0; i < s_pso_count; i++) if (s_pso_cache[i].pso) ID3D12PipelineState_Release(s_pso_cache[i].pso);
    s_pso_count = 0;
    for (i = 0; i < D3D12_FRAME_COUNT; i++) if (s_upload[i]) { ID3D12Resource_Release(s_upload[i]); s_upload[i] = NULL; s_upload_cpu[i] = NULL; }
    if (s_depth_tex)     { ID3D12Resource_Release(s_depth_tex); s_depth_tex = NULL; }
    if (s_dsv_heap)      { ID3D12DescriptorHeap_Release(s_dsv_heap); s_dsv_heap = NULL; }
    if (s_tex_rtv_heap)  { ID3D12DescriptorHeap_Release(s_tex_rtv_heap); s_tex_rtv_heap = NULL; }
    if (s_srv_ring)      { ID3D12DescriptorHeap_Release(s_srv_ring); s_srv_ring = NULL; }
    if (s_srv_stage)     { ID3D12DescriptorHeap_Release(s_srv_stage); s_srv_stage = NULL; }
    if (s_sampler_heap)  { ID3D12DescriptorHeap_Release(s_sampler_heap); s_sampler_heap = NULL; }
    if (s_root_sig)      { ID3D12RootSignature_Release(s_root_sig); s_root_sig = NULL; }
}

/* ---- display window (standalone passes hwnd=NULL -> backend owns it) ---- */

static HWND s_display_hwnd;

static LRESULT CALLBACK D3D12DisplayWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) { SetCursor(NULL); return TRUE; }
    /* Live resize: the platform doesn't subclass the backend's window, so its
     * TD5_WndProc WM_SIZE handler never runs here -- resize the swapchain
     * ourselves (else FLIP_DISCARD shows black bars in a shrunk window). */
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED && g_d3d12.device && g_d3d12.swapchain) {
        RECT rc;
        if (GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            /* [LOW-END PERF] rc is the window client; shrink to the internal render
             * size before resizing the swapchain (Backend_Reset no longer scales). */
            int rw = (int)rc.right, rh = (int)rc.bottom;
            d3d12_apply_render_scale(&rw, &rh);
            Backend_Reset(rw, rh, g_backend.bpp, g_backend.windowed);
        }
    }
    /* Per-Monitor-V2 DPI (the app opts into it): dragging the window to a monitor
     * of different DPI sends WM_DPICHANGED with a suggested rect (lParam). Apply
     * it so the window -- and thus the swapchain, via WM_SIZE -> Backend_Reset --
     * rescales to the new monitor. Without this the window keeps its old size on
     * the new screen. (Alt+Enter is handled in main.c's message pump so it can
     * drive the same window-mode path as the Graphics Options menu.) */
    if (msg == WM_DPICHANGED) {
        const RECT *r = (const RECT *)lp;
        if (r) SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                            SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND d3d12_create_display_window(int client_w, int client_h)
{
    WNDCLASSEXA wc;
    /* Created HIDDEN (no WS_VISIBLE): the taskbar button must not exist before
     * the window carries its icon, or Windows 11 keeps a stale image for it. */
    DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr = { 0, 0, client_w, client_h };
    int scr_w, scr_h, x, y;
    HWND hwnd;
    static char title_buf[256];
    const char *title = "Test Drive 5";
    DWORD n;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = D3D12DisplayWindowProc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    /* With no icon when its taskbar button appears, Windows 11 shows a stale
     * cached image (e.g. another open app's icon) and keeps it. Stamp the exe's
     * icon resource (id 1, td5re.rc) on the class (and, below, on the window
     * before its first show). LoadImage returns NULL harmlessly if absent. */
    wc.hIcon   = (HICON)LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXICON),
                                   GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    WRAPPER_LOG("D3D12 display window class icon: big=%p small=%p",
                (void *)wc.hIcon, (void *)wc.hIconSm);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "TD5_D3D12_Display";
    RegisterClassExA(&wc);

    AdjustWindowRect(&wr, style, FALSE);
    scr_w = GetSystemMetrics(SM_CXSCREEN);
    scr_h = GetSystemMetrics(SM_CYSCREEN);
    x = (scr_w - (wr.right - wr.left)) / 2;
    y = (scr_h - (wr.bottom - wr.top)) / 2;

    n = GetEnvironmentVariableA("TD5RE_WINDOW_TITLE", title_buf, sizeof(title_buf));
    if (n > 0 && n < sizeof(title_buf)) title = title_buf;

    hwnd = CreateWindowExA(0, "TD5_D3D12_Display", title, style, x, y,
                           wr.right - wr.left, wr.bottom - wr.top,
                           NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (hwnd) {
        /* Per-window icons BEFORE the first show, so the taskbar button is
         * born with them (class icons alone left it showing another app's
         * icon on the user's machine). */
        if (wc.hIcon)   SendMessageA(hwnd, WM_SETICON, ICON_BIG,   (LPARAM)wc.hIcon);
        if (wc.hIconSm) SendMessageA(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)wc.hIconSm);
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    else WRAPPER_LOG("D3D12 create_display_window FAILED");
    return hwnd;
}

/* ---- device lifecycle -------------------------------------------------- */

/* [LOW-END PERF 2026-09-12] Internal render-scale percentage (TD5RE_RENDER_SCALE,
 * default 100). 75/50 shrink the swapchain + every backend RT + the game's render
 * dims (via g_backend.target_*) below the window; the flip-model swapchain's
 * DXGI_SCALING_STRETCH upscales the smaller backbuffer to the full window on
 * Present. Cheapest genuine iGPU lever: fewer shaded pixels everywhere, window
 * unchanged. Read once (env fixed per process). Only 100/75/50 honoured. */
static int d3d12_render_scale_pct(void)
{
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("TD5RE_RENDER_SCALE");
        s = (e && e[0]) ? atoi(e) : 100;
        if (s != 100 && s != 75 && s != 50) s = 100;
    }
    return s;
}

/* Public: the internal render-scale percentage, so the platform layer can size
 * the game's render dims (g_render_width) to match the scaled swapchain. */
int Backend_RenderScalePct(void) { return d3d12_render_scale_pct(); }

/* Scale a window-client (w,h) to the internal render size. Clamped to a sane
 * floor so a bad value can't create a degenerate swapchain. */
static void d3d12_apply_render_scale(int *w, int *h)
{
    int rs = d3d12_render_scale_pct();
    if (rs == 100 || !w || !h || *w <= 0 || *h <= 0) return;
    {
        int sw = (*w * rs) / 100;
        int sh = (*h * rs) / 100;
        if (sw < 320) sw = 320;
        if (sh < 240) sh = 240;
        d3d12_diag("render-scale %d%%: internal %dx%d (window client %dx%d)",
                   rs, sw, sh, *w, *h);
        *w = sw; *h = sh;
    }
}

int Backend_CreateDevice(HWND hwnd, int width, int height, int bpp, int windowed)
{
    IDXGIFactory4 *factory = NULL;
    IDXGISwapChain1 *sc1 = NULL;
    DXGI_SWAP_CHAIN_DESC1 scd;
    D3D12_COMMAND_QUEUE_DESC qd;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    UINT i;
    HRESULT hr;

    ZeroMemory(&g_d3d12, sizeof(g_d3d12));

    /* [foliage AA 2026-08-10] Re-enable the 2D foliage/cutout edge-AA path on the
     * D3D12 backend (it shipped on the retired D3D11 backend @91e51a6f and was
     * left dormant across the port). Without it, colour-keyed trees/fences draw
     * through the plain sampler + hard alphaRef discard, so their silhouette is a
     * blocky, hard-cut edge — on Keswick the near-black tree canopies read as
     * blocky BLACK borders against the bright sky. When enabled, Backend_UpdateFogCB
     * routes exactly the colour-key cutout draws (alpha test on + a texture that
     * actually has alpha) through SampleFoliageAA (alpha-weighted manual bilinear
     * reconstruction -> smooth 0..1 edge ramp), softening the border. Opaque
     * sky/road/car-body draws have no alpha / no alpha-test and are untouched.
     * TD5RE_FOLIAGE_AA=0 restores the faithful hard cutout. */
    {
        const char *e = getenv("TD5RE_FOLIAGE_AA");
        g_backend.foliage_aa_enabled = (e && e[0]) ? (atoi(e) != 0) : 1;
    }

    /* Standalone (main.c) passes hwnd=NULL: the backend owns the display window,
     * exactly like the D3D11 backend. Without this, CreateSwapChainForHwnd(NULL)
     * fails and CreateDevice returns 0 (-> MessageBox + exit). */
    if (!hwnd && windowed) {
        if (!s_display_hwnd) s_display_hwnd = d3d12_create_display_window(width, height);
        hwnd = s_display_hwnd;
    }
    if (!hwnd) { d3d12_diag("CreateDevice: no window (hwnd NULL, windowed=%d)", windowed); return 0; }

    /* Match the D3D11 backend: size the render to the window's ACTUAL client
     * rect. AdjustWindowRect + a caption bar can push the outer window past the
     * screen, so Windows clamps it and the real client area ends up smaller
     * than the requested (INI) resolution. D3D11 renders to that clamped client
     * (GetClientRect); we must too, or the swapchain is larger than the window
     * (DXGI downscales on present) and framedumps disagree by the clamp delta. */
    if (windowed) {
        RECT crc;
        if (GetClientRect(hwnd, &crc) && crc.right > 0 && crc.bottom > 0) {
            if ((int)crc.right != width || (int)crc.bottom != height)
                d3d12_diag("CreateDevice: client rect %ldx%ld (requested %dx%d) -> using client",
                           crc.right, crc.bottom, width, height);
            width  = (int)crc.right;
            height = (int)crc.bottom;
        }
    }

    /* [LOW-END PERF 2026-09-12] Shrink the render below the window client. The
     * window was already created at the full requested size above; from here on
     * width/height are the INTERNAL render size, so the swapchain, depth, default
     * viewport and g_backend.width/height all follow, while g_backend.target_*
     * stays the FULL window client (below) — main.c reads it back as the window
     * size, and plat_resize_native re-derives the scaled render dims from it, so
     * the window never shrinks. DXGI (flip + STRETCH) upscales to the full window. */
    {
        int full_w = width, full_h = height;
        d3d12_apply_render_scale(&width, &height);
        s_createdev_full_w = full_w;
        s_createdev_full_h = full_h;
    }
    if (Backend_D3DDebugEnabled()) {
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&g_d3d12.debug))) {
            ID3D12Debug_EnableDebugLayer(g_d3d12.debug);
        } else {
            /* [round F FC 2026-12-03] Said nothing before: on a PC without the Graphics Tools optional
             * feature (no d3d12SDKLayers.dll) TD5RE_D3D_DEBUG=1 ran with NO validation and an empty
             * log/d3d12_debug.log read as "clean". */
            FILE *df = fopen("log/d3d12_debug.log", "a");
            if (df) {
                fprintf(df, "[init] TD5RE_D3D_DEBUG=1 but the D3D12 debug layer is NOT available "
                            "(D3D12GetDebugInterface failed: install Windows 'Graphics Tools'): NO validation this run\n");
                fclose(df);
            }
        }
        {
            ID3D12DeviceRemovedExtendedDataSettings *dred = NULL;
            if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12DeviceRemovedExtendedDataSettings, (void **)&dred))) {
                ID3D12DeviceRemovedExtendedDataSettings_SetAutoBreadcrumbsEnablement(dred, D3D12_DRED_ENABLEMENT_FORCED_ON);
                ID3D12DeviceRemovedExtendedDataSettings_SetPageFaultEnablement(dred, D3D12_DRED_ENABLEMENT_FORCED_ON);
                ID3D12DeviceRemovedExtendedDataSettings_Release(dred);
            }
        }
    }

    /* NB: do NOT pass DXGI_CREATE_FACTORY_DEBUG -- it requires the DXGI debug
     * layer (dxgidebug.dll), absent on some hosts, and fails factory creation.
     * The D3D12 debug layer (EnableDebugLayer above) provides the validation. */
    hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&factory);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateDXGIFactory2 0x%08lX", hr); return 0; }

    hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&g_d3d12.device);
    if (FAILED(hr) || !g_d3d12.device) {
        WRAPPER_LOG("D3D12: D3D12CreateDevice(FL11_0) 0x%08lX", hr);
        IDXGIFactory4_Release(factory);
        return 0;
    }

    if (Backend_D3DDebugEnabled())
        ID3D12Device_QueryInterface(g_d3d12.device, &IID_ID3D12InfoQueue, (void **)&g_d3d12.info_queue);

    /* [round F FC item 5] TD5RE_D3D_SHADER_CACHE_OFF=1 (dev measurement): this PROCESS does not use the driver's
     * shader caches, so every PSO / state object compiles as on a first launch after a driver update. The
     * driver's cache on disk is not touched (no CLEAR). Windows only honours it in developer mode; the result
     * is logged either way, so a measurement knows whether it was cold. */
    {
        const char *e = getenv("TD5RE_D3D_SHADER_CACHE_OFF");
        if (e && e[0] == '1') {
            ID3D12Device9 *d9 = NULL;
            HRESULT hc = E_NOINTERFACE;
            FILE *df;
            if (SUCCEEDED(ID3D12Device_QueryInterface(g_d3d12.device, &IID_ID3D12Device9, (void **)&d9)) && d9) {
                hc = ID3D12Device9_ShaderCacheControl(d9,
                        D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CACHE_FOR_DRIVER |
                        D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CONVERSIONS |
                        D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED,
                        D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE);
                ID3D12Device9_Release(d9);
            }
            df = fopen("log/d3d12_init.log", "a");
            if (df) {
                fprintf(df, "shader cache OFF for this process (TD5RE_D3D_SHADER_CACHE_OFF): hr=0x%08lX %s\n",
                        (unsigned long)hc, SUCCEEDED(hc) ? "COLD" : "refused (developer mode off?): WARM");
                fclose(df);
            }
        }
    }

    /* DXR capability (ray-traced lighting HIGH). Query OPTIONS5 tier, and only
     * if >= 1.0 QI ID3D12Device5. TD5RE_RT_DISABLE=1 forces caps off entirely.
     * device5 stays NULL on lack of DXR -> every RT entry point no-ops. */
    {
        const char *dis = getenv("TD5RE_RT_DISABLE");
        int rt_disabled = (dis && dis[0] && dis[0] != '0');
        if (!rt_disabled) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5;
            ZeroMemory(&o5, sizeof(o5));
            if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(g_d3d12.device, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5)))
                /* [round UA] 1_0 -> 1_1: rt_pipeline is lib_6_5 and the hit
                 * shaders call GeometryIndex() (DXR 1.1). A 1.0-only device
                 * (GTX 10xx/16xx DXR fallback) used to report RT available,
                 * then fail CreateStateObject while LIGHTING HIGH still
                 * switched the game into its RT-only shading paths. */
                && o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1) {
                if (FAILED(ID3D12Device_QueryInterface(g_d3d12.device, &IID_ID3D12Device5, (void **)&g_d3d12.device5)))
                    g_d3d12.device5 = NULL;
            }
            d3d12_diag("DXR: tier=%d device5=%p", (int)o5.RaytracingTier, (void *)g_d3d12.device5);
        } else {
            d3d12_diag("DXR: disabled by TD5RE_RT_DISABLE");
        }
    }

    /* Direct command queue. */
    ZeroMemory(&qd, sizeof(qd));
    qd.Type  = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = ID3D12Device_CreateCommandQueue(g_d3d12.device, &qd, &IID_ID3D12CommandQueue, (void **)&g_d3d12.queue);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateCommandQueue 0x%08lX", hr); goto fail; }

    /* Flip-discard swapchain, BufferCount=D3D12_FRAME_COUNT, B8G8R8A8 (forced change from the
     * D3D11 BufferCount=1/DISCARD -- harmless because the game never renders to
     * the swapchain directly in the finished port; skeleton clears it). */
    ZeroMemory(&scd, sizeof(scd));
    scd.BufferCount      = D3D12_FRAME_COUNT;
    scd.Width            = (UINT)width;
    scd.Height           = (UINT)height;
    scd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.SampleDesc.Count = 1;
    hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)g_d3d12.queue,
            hwnd, &scd, NULL, NULL, &sc1);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateSwapChainForHwnd 0x%08lX", hr); goto fail; }
    IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&g_d3d12.swapchain);
    IDXGISwapChain1_Release(sc1);
    /* Keep DXGI from stealing Alt+Enter; window management stays with the port. */
    IDXGIFactory4_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
    g_d3d12.frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(g_d3d12.swapchain);

    /* RTV heap + a view per backbuffer. */
    ZeroMemory(&hd, sizeof(hd));
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = D3D12_FRAME_COUNT;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    hr = ID3D12Device_CreateDescriptorHeap(g_d3d12.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&g_d3d12.rtv_heap);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateDescriptorHeap(RTV) 0x%08lX", hr); goto fail; }
    g_d3d12.rtv_size = ID3D12Device_GetDescriptorHandleIncrementSize(g_d3d12.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    for (i = 0; i < D3D12_FRAME_COUNT; i++) {
        hr = IDXGISwapChain3_GetBuffer(g_d3d12.swapchain, i, &IID_ID3D12Resource, (void **)&g_d3d12.backbuffers[i]);
        if (FAILED(hr)) { WRAPPER_LOG("D3D12: swapchain GetBuffer(%u) 0x%08lX", i, hr); goto fail; }
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = d3d12_rtv_handle(i);
            ID3D12Device_CreateRenderTargetView(g_d3d12.device, g_d3d12.backbuffers[i], NULL, rtv);
        }
        hr = ID3D12Device_CreateCommandAllocator(g_d3d12.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&g_d3d12.allocators[i]);
        if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateCommandAllocator(%u) 0x%08lX", i, hr); goto fail; }
        g_d3d12.fence_values[i] = 0;
    }

    /* Graphics command list (created open, immediately closed). */
    hr = ID3D12Device_CreateCommandList(g_d3d12.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            g_d3d12.allocators[g_d3d12.frame_index], NULL, &IID_ID3D12GraphicsCommandList, (void **)&g_d3d12.list);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateCommandList 0x%08lX", hr); goto fail; }
    ID3D12GraphicsCommandList_Close(g_d3d12.list);

    /* DXR command-list interface (only if the device supports DXR). */
    if (g_d3d12.device5) {
        if (FAILED(ID3D12GraphicsCommandList_QueryInterface(g_d3d12.list, &IID_ID3D12GraphicsCommandList4, (void **)&g_d3d12.list4)))
            g_d3d12.list4 = NULL;
    }
    d3d12_dxr_on_device(g_d3d12.device5, g_d3d12.list4);

    /* Fence + event. */
    hr = ID3D12Device_CreateFence(g_d3d12.device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&g_d3d12.fence);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12: CreateFence 0x%08lX", hr); goto fail; }
    g_d3d12.fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);

    /* Phase 2 render core: root sig, PSO cache, upload ring, descriptor heaps. */
    {
        int rc_ok = d3d12_render_core_init(width, height);
        Backend_DrainD3DDebug(rc_ok ? "render_core_init_ok" : "render_core_init_FAIL");
        if (!rc_ok) {
            WRAPPER_LOG("D3D12: render core init FAILED");
            IDXGIFactory4_Release(factory);
            Backend_Shutdown();
            return 0;
        }
    }

    IDXGIFactory4_Release(factory);

    /* Publish backend-agnostic state to the shared g_backend view. */
    g_backend.hwnd     = hwnd;
    g_backend.width    = width;    /* scaled internal render size (swapchain)   */
    g_backend.height   = height;
    /* [LOW-END PERF] target_* is the FULL window client, NOT the scaled render
     * size: main.c reads it back to size the window/platform (which must stay
     * full), and plat_resize_native re-derives the scaled render dims from it via
     * Backend_RenderScalePct(). Setting it to the scaled size shrank the window. */
    g_backend.target_width  = (s_createdev_full_w > 0) ? s_createdev_full_w : width;
    g_backend.target_height = (s_createdev_full_h > 0) ? s_createdev_full_h : height;
    g_backend.bpp      = bpp;
    g_backend.windowed = windowed;
    g_backend.swap_chain = (IDXGISwapChain *)g_d3d12.swapchain;  /* base pointer for HasSwapChain */
    g_backend.device_generation = (g_backend.device_generation ? g_backend.device_generation : 1);
    g_backend.device_removed = 0;

    WRAPPER_LOG("D3D12: device + swapchain created %dx%d (backbuffers=%d, flip-discard)",
                width, height, D3D12_FRAME_COUNT);
    return 1;

fail:
    if (factory) IDXGIFactory4_Release(factory);
    Backend_Shutdown();
    return 0;
}

/* Release EVERY D3D12 object (device-level + render-core + deferred queue) and
 * zero g_d3d12. `wait_gpu` waits for idle first (clean shutdown); pass 0 when
 * the device is REMOVED -- its fence will never signal, so a wait would hang.
 * Frees the whole deferred-deletion list unconditionally afterward (the GPU is
 * either idle or dead, so nothing can still reference the resources) -- this is
 * what fixes the per-recreation leak. */
static void d3d12_release_all(int wait_gpu)
{
    UINT i;
    if (wait_gpu) d3d12_wait_idle();
    d3d12_dxr_shutdown();          /* release all DXR objects before the device  */
    d3d12_render_core_shutdown();  /* its final flush_uploads may retire staging + signal */
    if (wait_gpu) d3d12_wait_idle();  /* ensure that last copy fence is passed */
    d3d12_flush_retired();         /* free every deferred resource (no live refs) */
    if (g_d3d12.list4)    ID3D12GraphicsCommandList4_Release(g_d3d12.list4);
    if (g_d3d12.list)     ID3D12GraphicsCommandList_Release(g_d3d12.list);
    if (g_d3d12.device5)  ID3D12Device5_Release(g_d3d12.device5);
    for (i = 0; i < D3D12_FRAME_COUNT; i++) {
        if (g_d3d12.backbuffers[i]) ID3D12Resource_Release(g_d3d12.backbuffers[i]);
        if (g_d3d12.allocators[i])  ID3D12CommandAllocator_Release(g_d3d12.allocators[i]);
    }
    if (g_d3d12.readback)   ID3D12Resource_Release(g_d3d12.readback);
    if (g_d3d12.rtv_heap)   ID3D12DescriptorHeap_Release(g_d3d12.rtv_heap);
    if (g_d3d12.fence)      ID3D12Fence_Release(g_d3d12.fence);
    if (g_d3d12.fence_event) CloseHandle(g_d3d12.fence_event);
    if (g_d3d12.swapchain)  IDXGISwapChain3_Release(g_d3d12.swapchain);
    if (g_d3d12.queue)      ID3D12CommandQueue_Release(g_d3d12.queue);
    if (g_d3d12.info_queue) ID3D12InfoQueue_Release(g_d3d12.info_queue);
    if (g_d3d12.device)     ID3D12Device_Release(g_d3d12.device);
    if (g_d3d12.debug)      ID3D12Debug_Release(g_d3d12.debug);
    ZeroMemory(&g_d3d12, sizeof(g_d3d12));
    g_backend.swap_chain = NULL;
}

void Backend_Shutdown(void)
{
    d3d12_pso_keys_dump();   /* [round F FC item 5] DEV capture of the prewarm list */
    d3d12_release_all(1);
}

/* ---- readiness --------------------------------------------------------- */

int Backend_HasDevice(void)     { return g_d3d12.device != NULL; }
int Backend_HasContext(void)    { return g_d3d12.list != NULL; }     /* command list == "context" */
int Backend_HasSwapChain(void)  { return g_d3d12.swapchain != NULL; }
int Backend_SwapChainReady(void){ return g_d3d12.device && g_d3d12.swapchain && g_d3d12.list; }

/* ---- clear / present --------------------------------------------------- */

void Backend_ClearBackbuffer(const float *rgba)
{
    if (!g_d3d12.device) return;
    s_dbg_clears++;
    d3d12_frame_begin();
    {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = d3d12_rtv_handle(g_d3d12.frame_index);
        ID3D12GraphicsCommandList_ClearRenderTargetView(g_d3d12.list, rtv, rgba, 0, NULL);
    }
}

void Backend_ClearSwapChainRT(const float *rgba) { Backend_ClearBackbuffer(rgba); }
void Backend_BindSwapChainRT(void)               { d3d12_frame_begin(); }
void Backend_ClearDepth(float z)
{
    if (!g_d3d12.device || !s_dsv_heap) return;
    d3d12_frame_begin();
    ID3D12GraphicsCommandList_ClearDepthStencilView(g_d3d12.list, cpu_handle(s_dsv_heap, 0, s_dsv_size),
        D3D12_CLEAR_FLAG_DEPTH, z, 0, 0, NULL);
}

void Backend_PresentSwapChain(int sync)          { d3d12_frame_present(sync); }

/* Present-time composite. Frontend (2D, scene_rendered==0): flush the primary
 * surface's CPU sys_buffer to its GPU texture and blit it to the swapchain.
 * Race (3D, scene_rendered==1): DrawPrimitive already rendered to the swapchain
 * in this Phase-2 bring-up, so present as-is. (Render-to-surface + the two-layer
 * HUD-overlay composite land with Phase-3 offscreen surfaces.) */
void Backend_CompositeAndPresent(WrapperSurface *rt, RECT *s, RECT *d)
{
    (void)s; (void)d;
    if (!g_d3d12.device || !g_d3d12.swapchain || g_backend.device_removed) return;
    if (!g_d3d12.frame_open) d3d12_frame_begin();

    {
        static int s_cc = 0;
        if ((s_cc % 120) == 0) { d3d12_diag("composite[%d] rt=%p bt=%p dirty=%d scene=%d draws=%u clears=%u srv=%p",
            s_cc, (void*)rt, rt?(void*)rt->bt:NULL, rt?rt->dirty:-1, g_backend.scene_rendered,
            s_dbg_draws, s_dbg_clears, (void*)s_cur_tex); }
        s_cc++;
    }
    /* The port renders every pane straight to the swapchain via the Rec/Plat
     * draw path (Backend_PlatDrawTris) -- there is no offscreen game RT to blit
     * here (unlike the D3D11 wrapper-DLL flow). Present what was drawn. A
     * dirty 2D BltFast surface (rare) is still composited over it. */
    if (rt && rt->bt && rt->bt->res && rt->dirty) {
        WrapperSurface_FlushDirty(rt);
        d3d12_fullscreen_blit(rt->bt);
    }

    Backend_CaptureIfRequested();
    d3d12_frame_present(g_backend.vsync ? 1 : 0);
}

HWND Backend_GetDisplayWindow(void) { return s_display_hwnd ? s_display_hwnd : g_backend.hwnd; }

/* ---- DXR seam (d3d12_backend_priv.h): expose the minimal frame environment +
 *      helpers the RT module needs, without exporting the static g_d3d12. ----- */

int Backend_RTAvailable(void) { return g_d3d12.device5 != NULL; }

void d3d12_priv_env(d3d12_dxr_env *out)
{
    if (!out) return;
    ZeroMemory(out, sizeof(*out));
    out->device5     = g_d3d12.device5;
    out->list        = g_d3d12.list;
    out->list4       = g_d3d12.list4;
    out->frame_index = g_d3d12.frame_index;
    out->frame_open  = g_d3d12.frame_open;
    out->width       = g_backend.width;
    out->height      = g_backend.height;
    if (g_d3d12.frame_index < D3D12_FRAME_COUNT)
        out->backbuffer = g_d3d12.backbuffers[g_d3d12.frame_index];
    out->rtv = d3d12_rtv_handle(g_d3d12.frame_index);
}

void d3d12_priv_frame_begin(void) { d3d12_frame_begin(); }
void d3d12_priv_retire(void *res) { d3d12_retire(res); }
UINT64 d3d12_priv_frame_serial(void) { return s_frame_serial; }
UINT64 d3d12_priv_serial_fence(UINT64 serial)
{
    if (serial >= s_frame_serial) return 0;                 /* not presented yet: no fence covers it */
    if (s_frame_serial - serial > 16u) return 1;            /* older than the ring: long complete     */
    return s_serial_fence[serial % 16u];
}
void d3d12_priv_fence(UINT64 *next_signal, UINT64 *completed)
{
    if (next_signal) *next_signal = s_fence_val + 1;
    if (completed) *completed = g_d3d12.fence ? ID3D12Fence_GetCompletedValue(g_d3d12.fence) : ~(UINT64)0;
}
D3D12_GPU_VIRTUAL_ADDRESS d3d12_priv_ring_cb(const void *data, UINT size) { return d3d12_ring_cb(data, size); }

void d3d12_priv_fullscreen_shaders(const void **vs, SIZE_T *vs_len,
                                   const void **ps, SIZE_T *ps_len)
{
    if (vs)     *vs     = SH_BC(vs_fullscreen);
    if (vs_len) *vs_len = SH_LEN(vs_fullscreen);
    if (ps)     *ps     = SH_BC(ps_composite);
    if (ps_len) *ps_len = SH_LEN(ps_composite);
}

/* [P2b] Expose depth + gbuffer to the DXR module + transition them for a DXR
 * read (NON_PIXEL_SHADER_RESOURCE). Restore returns them to their render states. */
int d3d12_priv_scene_inputs(d3d12_dxr_scene *out)
{
    if (!out) return 0;
    out->depth = s_depth_tex;
    out->gbuffer = (s_gbuffer_tex && s_gbuffer_enabled) ? s_gbuffer_tex->res : NULL;
    if (!out->depth || !out->gbuffer || !g_d3d12.frame_open) return 0;
    if (s_depth_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        s_depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    return 1;
}

void d3d12_priv_end_rt_pass(void)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = d3d12_rtv_handle(g_d3d12.frame_index);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu_handle(s_dsv_heap, 0, s_dsv_size);
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &rtv, FALSE, s_dsv_heap ? &dsv : NULL);
    /* The composite changed root sig + PSO + RT -> invalidate the main draw cache. */
    s_frame_static_bound = 0;
    s_last_pso  = NULL;
    s_last_topo = (D3D_PRIMITIVE_TOPOLOGY)-1;
    s_gbuf_bound = 0;
    s_soft_depth_bound = 0;   /* [round Y YI] writable DSV rebound above */
}

void d3d12_priv_restore_scene_inputs(void)
{
    if (s_depth_tex && s_depth_state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }
    if (s_gbuffer_tex && s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_RENDER_TARGET);
        s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
}

/* Framedump / render-golden capture: return the most recent PRE-FLIP frame
 * captured by d3d12_frame_present (flip-discard makes a post-present readback
 * undefined). Requires TD5RE_FRAMEDUMP / TD5RE_D3D12_CAPTURE to be set so the
 * per-present capture is armed. Freshly malloc'd RGBA8, caller frees. */
unsigned char *Backend_CaptureBackbufferRGBA(int *out_w, int *out_h)
{
    unsigned char *out;
    if (!s_cap_buf || s_cap_w == 0 || s_cap_h == 0) {
        if (!d3d12_capture_active())
            WRAPPER_LOG("D3D12 capture: set TD5RE_FRAMEDUMP/TD5RE_D3D12_CAPTURE to arm per-present capture");
        return NULL;
    }
    out = (unsigned char *)malloc((size_t)s_cap_w * s_cap_h * 4);
    if (!out) return NULL;
    memcpy(out, s_cap_buf, (size_t)s_cap_w * s_cap_h * 4);
    if (out_w) *out_w = (int)s_cap_w;
    if (out_h) *out_h = (int)s_cap_h;
    return out;
}

/* ======================================================================== *
 *  STUBS -- not yet implemented on D3D12 (fill in Phases 2-4). They let the
 *  library link so the window/clear/present skeleton runs.
 * ======================================================================== */

/* Deferred dynamic lights: additive fullscreen pass reconstructing world pos
 * from depth (t0) and accumulating each light's contribution. t1 (gbuffer
 * normals) is the zero placeholder -> N.L falls back to legacy (matches the
 * port's empty gbuffer on the PlatDrawTris path). Runs over the active pane's
 * viewport/scissor. BLEND_ONE_ONE (additive). */
/* [RT lighting P2b] HIGH-mode flag, set per frame by the game. */
void Backend_RTSetMode(int high) { s_rt_mode = (high && g_d3d12.device5) ? 1 : 0; }

/* [P3] Register the currently-bound page texture (s_cur_tex) into the DXR
 * bindless heap at slot `page_id`, so reflection hits on that page sample the
 * real texture. Called from the game's texture-page bind (which knows the page
 * id) only while RT is active. The texture must be readable by the RT dispatch
 * (a compute read) -- transition it ONCE to the combined PIXEL|NON_PIXEL
 * shader-resource state and leave it there (a superset of PIXEL, so subsequent
 * raster PS reads still work; static textures are never re-transitioned). The
 * DXR side dedups on the resource so this is cheap after the first bind. */
void Backend_RTRegisterBoundPage(unsigned page_id)
{
    BackendTexture *bt = s_cur_tex;
    const D3D12_RESOURCE_STATES rd =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!s_rt_mode || !g_d3d12.device5 || g_backend.device_removed) return;
    if (!bt || !bt->valid || !bt->res) return;
    if (g_d3d12.frame_open && bt->rstate != rd) {
        d3d12_resource_barrier(bt->res, bt->rstate, rd);
        bt->rstate = rd;
    }
    d3d12_dxr_register_texture(page_id, bt->res, bt->fmt);
}

void Backend_ApplyLightPass(const LightCB *cb)
{
    UINT srvs[1];
    if (!cb) return;
    if (s_rt_mode && d3d12_dxr_light_pass(cb)) return;   /* RT occlusion composite */
    srvs[0] = s_depth_srv_slot;
    d3d12_fullscreen_pass(SH_BC(ps_light), SH_LEN(ps_light), BLEND_ONE_ONE,
                          cb, sizeof(LightCB), srvs, 1);
}
/* Screen-space reflections: copy the current scene color to s_scene_copy, then
 * an alpha-blended fullscreen pass that marches reflections in screen space
 * (depth t0, gbuffer t1, scene copy t2). BLEND_SRCALPHA_INVSRC.
 * [round F FB] t1 WAS a black texture since the D3D12 port (5cb70761, written before the G-buffer existed: "gbuffer
 * t1=zero"); when the G-buffer arrived only the shadow pass was wired to it. ps_ssr discards every pixel whose
 * normal is zero, so raster reflections (car paint, glass, WET ROADS) drew nothing at all. Bound like the shadow
 * pass now; the black texture stays the fallback when no G-buffer was written this frame. */
void Backend_ApplySSRPass(const SSRCB *cb)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    UINT fi, srvs[3];
    if (!cb || !g_d3d12.device || g_backend.device_removed) return;
    if (s_rt_mode && d3d12_dxr_ssr_pass(cb)) return;   /* RT reflection composite */
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    fi = g_d3d12.frame_index;

    /* Ensure the scene-copy texture matches the backbuffer. */
    if (!s_scene_copy || s_scene_copy->w != (UINT)g_backend.width ||
        s_scene_copy->h != (UINT)g_backend.height) {
        if (s_scene_copy) { if (s_scene_copy->res) d3d12_retire(s_scene_copy->res); free(s_scene_copy); s_scene_copy = NULL; }
        s_scene_copy = d3d12_tex_create((UINT)g_backend.width, (UINT)g_backend.height,
                                        DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (!s_scene_copy) return;
    }

    /* Copy swapchain backbuffer -> scene_copy (reflections read the pre-SSR scene). */
    d3d12_resource_barrier(g_d3d12.backbuffers[fi], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (s_scene_copy->rstate != D3D12_RESOURCE_STATE_COPY_DEST)
        d3d12_resource_barrier(s_scene_copy->res, s_scene_copy->rstate, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyResource(cl, s_scene_copy->res, g_d3d12.backbuffers[fi]);
    d3d12_resource_barrier(s_scene_copy->res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    s_scene_copy->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    d3d12_resource_barrier(g_d3d12.backbuffers[fi], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

    srvs[0] = s_depth_srv_slot;
    srvs[1] = s_black_tex ? s_black_tex->srv_slot : s_depth_srv_slot;
    srvs[2] = s_scene_copy->srv_slot;
    {
        int gb = 0;
        static int s_ab = -1;   /* DEV A/B: TD5RE_SSR_GBUFFER=0 = the old black t1 (before the fix) */
        if (s_ab < 0) { const char *e = getenv("TD5RE_SSR_GBUFFER"); s_ab = (e && e[0] == '0') ? 0 : 1; }
        if (s_ab && s_gbuffer_tex && s_gbuffer_enabled) {
            if (s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
                d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
            srvs[1] = s_gbuffer_tex->srv_slot;
            gb = 1;
        }
        s_ssr_gbuf_frames += gb;   /* [round F FB] DEV stat: SSR passes that read the real G-buffer */
        s_ssr_frames++;
        d3d12_fullscreen_pass(SH_BC(ps_ssr), SH_LEN(ps_ssr), BLEND_SRCALPHA_INVSRC,
                              cb, sizeof(SSRCB), srvs, 3);
        if (gb && s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_RENDER_TARGET);
            s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
    }
}

/* [round F FB] DEV stats for the f-fb-wet-* rows: raster SSR passes run / with the G-buffer bound. */
void Backend_SSRStats(unsigned *passes, unsigned *with_gbuffer)
{
    if (passes) *passes = s_ssr_frames;
    if (with_gbuffer) *with_gbuffer = s_ssr_gbuf_frames;
}

/* ---- [PAUSE RENDER CACHE 2026-09-29] scene freeze-frame ------------------
 * Same machinery as the SSR scene copy above (CopyResource of the swapchain
 * backbuffer into a private SRV texture), kept alive across frames instead of
 * one frame. While the pause menu is up the sim is frozen, so every paused
 * frame re-renders a world that is pixel-identical to the one before it --
 * blitting the snapshot back costs one fullscreen triangle instead of the
 * track walk + actors + RT dispatches + deferred passes.
 * Deliberately NOT tied to the frame's own RT state machine: Capture is called
 * mid-frame with the backbuffer in RENDER_TARGET (the same assumption
 * Backend_ApplySSRPass makes), and Blit is a plain fullscreen draw. */
void Backend_SceneSnapshotInvalidate(void) { s_pause_snap_valid = 0; }

void Backend_SceneSnapshotCapture(void)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    UINT fi;
    if (!g_d3d12.device || g_backend.device_removed) return;
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    fi = g_d3d12.frame_index;

    if (!s_pause_snap || s_pause_snap->w != (UINT)g_backend.width ||
        s_pause_snap->h != (UINT)g_backend.height) {
        if (s_pause_snap) { if (s_pause_snap->res) d3d12_retire(s_pause_snap->res); free(s_pause_snap); s_pause_snap = NULL; }
        s_pause_snap_valid = 0;
        s_pause_snap = d3d12_tex_create((UINT)g_backend.width, (UINT)g_backend.height,
                                        DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (!s_pause_snap) return;
    }

    d3d12_resource_barrier(g_d3d12.backbuffers[fi], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (s_pause_snap->rstate != D3D12_RESOURCE_STATE_COPY_DEST)
        d3d12_resource_barrier(s_pause_snap->res, s_pause_snap->rstate, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyResource(cl, s_pause_snap->res, g_d3d12.backbuffers[fi]);
    d3d12_resource_barrier(s_pause_snap->res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    s_pause_snap->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    d3d12_resource_barrier(g_d3d12.backbuffers[fi], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    s_pause_snap_valid = 1;
}

int Backend_SceneSnapshotBlit(void)
{
    if (!g_d3d12.device || g_backend.device_removed) return 0;
    if (!s_pause_snap_valid || !s_pause_snap || !s_pause_snap->res) return 0;
    if (s_pause_snap->w != (UINT)g_backend.width || s_pause_snap->h != (UINT)g_backend.height) {
        s_pause_snap_valid = 0;   /* resized under us -- caller must render for real */
        return 0;
    }
    /* d3d12_fullscreen_blit SILENTLY no-ops without the fullscreen-quad PSO.
     * Returning 1 on that path would tell the caller "the world is painted" when
     * nothing was drawn, and it would skip the real render -- a stale or garbage
     * paused frame. Check the same precondition the blit checks, and report
     * failure so the caller renders for real. */
    if (!s_fsquad_pso) return 0;
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    d3d12_fullscreen_blit(s_pause_snap);
    return 1;
}

/* Screen-space ray-marched sun shadow: multiplicative fullscreen pass that
 * reconstructs world pos from scene depth (t0) and darkens shadowed pixels.
 * t1 is the G-buffer when the game produced one this frame, else unbound
 * (see below). BLEND_MULT so out = dst*src. */
/* [round UG] The march only counts an occluder whose G-buffer texel has a
 * material id (gbuf.a > 0: real geometry, not a camera-facing billboard), and
 * skips receivers that face away from the sun. Before round UG t1 was always the
 * 1x1 zero placeholder, so no occluder ever qualified and the pass multiplied
 * every pixel by 1.0 (dispatched, drew nothing). Bind the real G-buffer when the
 * game produced one this frame (the game turns it on for RT-off sun shadows),
 * and tell the shader through params3.y. */
static int s_shadow_mask_view;   /* [round UG] 1 = draw the pass as an opaque mask (dev row) */
void Backend_SetShadowMaskView(int on) { s_shadow_mask_view = on ? 1 : 0; }
void Backend_SetCaptureArmed(int on) { s_cap_on = (on < 0) ? -1 : (on ? 1 : 0); }   /* -1 = back to the env knobs */

void Backend_ApplyShadowPass(const ShadowCB *cb)
{
    UINT srvs[2];
    int nsrv = 1, gb = 0;
    ShadowCB c;
    if (!cb) return;
    if (s_rt_mode && d3d12_dxr_shadow_pass(cb)) return;   /* RT sun-shadow composite */
    c = *cb;
    srvs[0] = s_depth_srv_slot;
    if (s_gbuffer_tex && s_gbuffer_enabled && g_d3d12.frame_open) {
        if (s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
            d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        srvs[1] = s_gbuffer_tex->srv_slot;
        nsrv = 2; gb = 1;
    }
    c.params3[1] = gb ? 1.0f : 0.0f;
    if (s_shadow_mask_view) c.params3[0] = 5.0f;
    Backend_RTStamp("pre.ssshadow");   /* [round UG] GPU cost (TD5RE_RT_TIMESTAMPS=2) */
    d3d12_fullscreen_pass(SH_BC(ps_shadow), SH_LEN(ps_shadow), s_shadow_mask_view ? BLEND_OPAQUE : BLEND_MULT,
                          &c, sizeof(ShadowCB), srvs, nsrv);
    Backend_RTStamp("ss.shadow");
    if (gb && s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_RENDER_TARGET);
        s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
}

/* [P4] Sky-visibility GI: HIGH-only (no LOW screen-space fallback). The game
 * packs AO params into a ShadowCB (reusing its camera-reconstruction layout). */
void Backend_ApplyGIPass(const ShadowCB *cb)
{
    if (!cb || !s_rt_mode) return;
    d3d12_dxr_gi_pass(cb);
}
void Backend_ApplyStateCache(void) { }
/* b1 (SDF/FX) is the only game-bound CB slot; b0 VS/PS are backend-owned
 * (viewport/fog) and bound directly by the draw path. */
void Backend_BindConstBuffer(UINT slot, BackendConstBuffer *cb) { if (slot == 1) s_cur_cb1 = cb; }
void Backend_BindSampler(UINT slot, int sampler_idx) { (void)slot; (void)sampler_idx; }
/* [round Y YI item 2] Soft particles (smoke / dust): bind the scene depth as a
 * shader input (t1) while it stays bound READ-ONLY as the depth target, so the
 * hardware z-test still runs and the smoke PS fades each puff as it nears the
 * geometry behind it (ps_fx_smoke.hlsl, g_p0 > 0.5). The resource sits in
 * DEPTH_READ | PIXEL_SHADER_RESOURCE, the combined state D3D12 allows for a
 * read-only DSV that is also sampled.
 * Descriptor lifetime (the TDR fix a00b8af0 rule): no view is cached across
 * frames here. The staging SRV at s_depth_srv_slot is rewritten in place by
 * d3d12_create_depth whenever the depth buffer is (re)created (resize, render-
 * scale change, device reset), and every bind copies it into a FRESH ring slot,
 * so a draw can never read a view of a released depth texture. RenderScale < 100
 * shrinks the swapchain and the depth buffer together, so SV_Position (the Load
 * coordinate) and the depth texels share one pixel space.
 * Returns 1 = bound (caller passes soft=1 to the shader and MUST call Unbind),
 * 0 = unavailable (no depth / no frame / device lost / TD5RE_SOFT_PARTICLES=0). */
int Backend_BindSceneDepthReadonly(void)
{
    static int s_soft_on = -1;
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;
    const D3D12_RESOURCE_STATES rd =
        D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (s_soft_on < 0) {
        const char *e = getenv("TD5RE_SOFT_PARTICLES");
        s_soft_on = (e && e[0] == '0') ? 0 : 1;
        WRAPPER_LOG("D3D12 soft particles: %s (TD5RE_SOFT_PARTICLES)",
                    s_soft_on ? "ON (scene depth bound read-only at t1)" : "OFF (hard smoke edges)");
    }
    if (!s_soft_on || !g_d3d12.device || g_backend.device_removed) return 0;
    if (!g_d3d12.frame_open || !s_depth_tex || !s_dsv_heap) return 0;
    if (s_soft_depth_bound) return 1;

    if (s_depth_state != rd) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, rd);
        s_depth_state = rd;
    }
    /* Colour target only (no G-buffer MRT: smoke is blended, never a G-buffer
     * writer) + the READ-ONLY DSV. */
    rtv = d3d12_rtv_handle(g_d3d12.frame_index);
    dsv = cpu_handle(s_dsv_heap, 1, s_dsv_size);
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    s_gbuf_bound = 0;

    /* Fresh ring slot for the depth SRV (slot 0 stays reserved for the sunvis mask). */
    s_soft_depth_ring = s_srv_ring_next++;
    if (s_srv_ring_next >= s_srv_ring_cap) s_srv_ring_next = 1;
    ID3D12Device_CopyDescriptorsSimple(g_d3d12.device, 1,
        cpu_handle(s_srv_ring, s_soft_depth_ring, s_srv_stage_size),
        cpu_handle(s_srv_stage, s_depth_srv_slot, s_srv_stage_size),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s_soft_depth_bound = 1;
    return 1;
}
void Backend_CaptureIfRequested(void) { }
BackendConstBuffer *Backend_CreateConstBuffer(size_t size) { return d3d12_cb_create((UINT)size); }

/* Copy the bytecode: PSOs referencing it are built lazily, so it must outlive
 * the caller's buffer. */
BackendPixelShader *Backend_CreatePixelShader(const void *bytecode, size_t len)
{
    BackendPixelShader *ps;
    void *copy;
    if (!bytecode || !len) return NULL;
    d3d12_api_note("CreatePixelShader");   /* [H4 CRASH] object-lifetime breadcrumb */
    ps = (BackendPixelShader *)calloc(1, sizeof(*ps));
    if (!ps) return NULL;
    copy = malloc(len);
    if (!copy) { free(ps); return NULL; }
    memcpy(copy, bytecode, len);
    ps->bc = copy; ps->len = (SIZE_T)len;
    ps->id = PS_MODULATE;   /* fallback if the registry is full */
    {   /* [round X item 4 2026-12-01] reuse the lowest slot a release freed
         * before growing the table, so device-lost cycles (every generation
         * change releases + recreates the FX / vector-UI shaders) can never
         * exhaust it. A live shader keeps its slot: ids never move. */
        int ci;
        for (ci = 0; ci < s_custom_ps_count; ci++)
            if (!s_custom_ps[ci]) break;
        if (ci < s_custom_ps_count || s_custom_ps_count < D3D12_CUSTOM_PS_MAX) {
            ps->id = PS_COUNT + ci;
            s_custom_ps[ci] = ps;
            if (ci == s_custom_ps_count) s_custom_ps_count++;
        } else {
            WRAPPER_LOG("D3D12 CreatePixelShader: custom PS table full (%d live), falling back to PS_MODULATE",
                        D3D12_CUSTOM_PS_MAX);
        }
    }
    return ps;
}
/* Drain the D3D12 debug-layer InfoQueue to a flushed log file. This is the
 * interim headless verification net during render-core bring-up: validation
 * errors (bad barriers, root-sig/PSO mismatches, ...) land in log/d3d12_debug.log
 * immediately (fflush), surviving a force-kill unlike the buffered engine log. */
void Backend_DrainD3DDebug(const char *where)
{
    UINT64 n, i;
    FILE *f;
    if (!g_d3d12.info_queue) return;
    n = ID3D12InfoQueue_GetNumStoredMessages(g_d3d12.info_queue);
    if (!n) return;
    f = fopen("log/d3d12_debug.log", "a");
    for (i = 0; i < n; i++) {
        SIZE_T len = 0;
        D3D12_MESSAGE *m;
        ID3D12InfoQueue_GetMessage(g_d3d12.info_queue, i, NULL, &len);
        if (!len) continue;
        m = (D3D12_MESSAGE *)malloc(len);
        if (m && SUCCEEDED(ID3D12InfoQueue_GetMessage(g_d3d12.info_queue, i, m, &len)) && f) {
            fprintf(f, "[%s][sev=%d id=%d] %.*s\n", where ? where : "-",
                    (int)m->Severity, (int)m->ID,
                    (int)m->DescriptionByteLength, m->pDescription ? m->pDescription : "");
        }
        free(m);
    }
    if (f) { fflush(f); fclose(f); }
    ID3D12InfoQueue_ClearStoredMessages(g_d3d12.info_queue);
}
void Backend_DrawFullscreenQuad(ID3D11ShaderResourceView *srv) { (void)srv; }
void Backend_DrawFullscreenQuadRaw(void *srv) { (void)srv; }
void Backend_DrawPrimitive(DWORD prim, UINT stride, UINT base_vertex, UINT vert_count)
{
    const RenderStateCache *s = &g_backend.state;
    int tt; D3D_PRIMITIVE_TOPOLOGY topo;
    if (!g_d3d12.device) return;
    topo = d3d12_map_topo(prim, &tt);   /* FogCB refreshed per-draw inside bind_and_draw */
    d3d12_bind_and_draw(topo, tt, d3d12_sel_blend(s), d3d12_sel_ds(s), s->polygon_offset ? 1 : 0,
                        d3d12_sel_ps(s), d3d12_sel_samp(s), stride, 0, base_vertex, 0, vert_count);
}
void Backend_DrawIndexedPrimitive(DWORD prim, UINT stride, UINT base_vertex, UINT start_index, UINT index_count, UINT vert_count)
{
    const RenderStateCache *s = &g_backend.state;
    int tt; D3D_PRIMITIVE_TOPOLOGY topo;
    (void)vert_count;
    if (!g_d3d12.device) return;
    topo = d3d12_map_topo(prim, &tt);   /* FogCB refreshed per-draw inside bind_and_draw */
    d3d12_bind_and_draw(topo, tt, d3d12_sel_blend(s), d3d12_sel_ds(s), s->polygon_offset ? 1 : 0,
                        d3d12_sel_ps(s), d3d12_sel_samp(s), stride, 1, base_vertex, start_index, index_count);
}
/* Append GPU forensics to the SEH crash file (from the exe's crash handler).
 * NOT gated on debug -- a crash is rare and we always want it. Reads only
 * scalar/pointer VALUES, never derefs a GPU object -> safe in a fault handler. */
void Backend_DumpCrashDiag(const char *path)
{
    FILE *f = fopen(path ? path : "log/crash.log", "a");
    if (!f) return;
    fprintf(f,
        "\n---- D3D12 GPU crash diagnostics ----\n"
        "  device=%p queue=%p swapchain=%p\n"
        "  device_generation=%u device_removed=%d present_count=%lu\n"
        "  cur_tex=%p windowed=%d rt=%dx%d frame_index=%u\n"
        "  diag_context=\"%s\"\n"
        "  pso_in_flight=\"%s\"\n"
        "  d3d12_call_in_flight=\"%s\"\n"
        "  frame_open=%d pso_built_midframe=%u npso=%d ncustom=%d\n"
        "  heapcheck=%s runs=%u first_fail_present=%u\n",
        (void *)g_d3d12.device, (void *)g_d3d12.queue, (void *)g_d3d12.swapchain,
        g_backend.device_generation, g_backend.device_removed, g_backend.present_count,
        (void *)s_cur_tex, g_backend.windowed, g_backend.width, g_backend.height,
        g_d3d12.frame_index, g_backend.diag_context, s_pso_crumb,
        s_api_inflight,
        g_d3d12.frame_open, s_pso_midframe, s_pso_count, s_custom_ps_count,
        s_heapchk_every > 0 ? (s_heapchk_failed ? "CORRUPT" : "clean") : "off",
        s_heapchk_runs, s_heapchk_fail_present);
    d3d12_write_draw_ring(f, "SEH crash");
    fflush(f); fclose(f);
}
void Backend_EnforceWindowSize(void) { }
void Backend_EnsureCompositingTextures(int w, int h) { (void)w; (void)h; }
void Backend_ForceBlendState(int blend_idx) { (void)blend_idx; }
/* [RUN1 2026-09-26] Photo-booth frame grab (td5_game.c pb_write_frame), stubbed
 * since the D3D12 cutover so re/tools/td6_photobooth.py produced no frames.
 * Serves the latest per-present capture (armed by TD5RE_D3D12_CAPTURE /
 * TD5RE_FRAMEDUMP) as BGRA, the layout the caller expects. The buffer is owned
 * here and valid until the next call. */
int  Backend_GetCapture(unsigned char **px, int *w, int *h)
{
    static unsigned char *s_get_buf;
    static size_t s_get_cap;
    size_t n, i;
    if (!px || !s_cap_buf || s_cap_w == 0 || s_cap_h == 0) {
        if (!d3d12_capture_active())
            WRAPPER_LOG("Backend_GetCapture: set TD5RE_D3D12_CAPTURE to arm per-present capture");
        return 0;
    }
    n = (size_t)s_cap_w * s_cap_h * 4;
    if (s_get_cap < n) {
        unsigned char *nb = (unsigned char *)realloc(s_get_buf, n);
        if (!nb) return 0;
        s_get_buf = nb; s_get_cap = n;
    }
    for (i = 0; i < n; i += 4) {   /* RGBA -> BGRA */
        s_get_buf[i + 0] = s_cap_buf[i + 2];
        s_get_buf[i + 1] = s_cap_buf[i + 1];
        s_get_buf[i + 2] = s_cap_buf[i + 0];
        s_get_buf[i + 3] = s_cap_buf[i + 3];
    }
    *px = s_get_buf;
    if (w) *w = (int)s_cap_w;
    if (h) *h = (int)s_cap_h;
    return 1;
}
void Backend_MaybeTrim(void) { }
void *Backend_PixelShaderRaw(BackendPixelShader *ps) { return ps; }
/* The port's real render path: td5_platform_win32.c records TD5_D3DVertex (the
 * 32-byte XYZRHW layout) + an optional override pixel shader (BackendPixelShader*)
 * + a sampler index, and binds textures by BackendTexture*. Route straight through
 * the draw core (immediate; the deferred-context/pane machinery is bypassed). */
void Backend_PlatBindTextureSRV(WrapperRecCtx *rc, void *srv)
{
    (void)rc;
    s_cur_tex = (BackendTexture *)srv;   /* our SurfaceGetSRV / page cache returns BackendTexture* */
}
void Backend_PlatDrawTris(WrapperRecCtx *rc, const void *v, int vc, const void *idx, int ic, void *pso, int ss)
{
    /* Resolve blend/depth-stencil/raster from g_backend.state -- populated by
     * td5_plat_render_set_preset (rc/g_wrapper_rec is NULL in this backend, so
     * presets always land in g_backend.state). This is the D3D11
     * Backend_ApplyStateCache equivalent: without it the 3D world would draw
     * with fixed Z-OFF UI state and rely on draw order instead of depth test. */
    const RenderStateCache *s = &g_backend.state;
    BackendPixelShader *ps = (BackendPixelShader *)pso;
    /* PS + sampler: honour the MSDF/SDF override; otherwise mirror d3d11's
     * PlatDrawTris (ps = texblend_mode==5 ? PS_MODULATE_ALPHA : PS_MODULATE;
     * samp = mag_filter>=2 ? LINEAR_WRAP : POINT_WRAP). */
    int ps_id = ps ? ps->id
                   : (s->texblend_mode == 5 ? PS_MODULATE_ALPHA : PS_MODULATE);
    int samp  = ps ? ((ss >= 0 && ss < SAMP_STATE_COUNT) ? ss : SAMP_LINEAR_CLAMP)
                   : (s->mag_filter >= 2 ? SAMP_LINEAR_WRAP : SAMP_POINT_WRAP);
    UINT bv = 0, si = 0;
    int indexed = (idx && ic > 0);
    (void)rc;
    if (!g_d3d12.device || !v || vc <= 0) return;
    if (!Backend_StreamUpload(v, (UINT)vc, TD5_VERTEX_STRIDE, indexed ? idx : NULL, indexed ? (UINT)ic : 0, &bv, &si))
        return;
    d3d12_bind_and_draw(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, 0,
                        d3d12_sel_blend(s), d3d12_sel_ds(s), s->polygon_offset ? 1 : 0,
                        ps_id, samp,
                        TD5_VERTEX_STRIDE, indexed, bv, si, indexed ? (UINT)ic : (UINT)vc);
}
void Backend_PlatDrawWhite(WrapperRecCtx *rc, const void *v, int vc, const void *idx, int ic, int lines)
{
    UINT bv = 0, si = 0;
    BackendTexture *save;
    int indexed = (idx && ic > 0);
    (void)rc;
    if (!g_d3d12.device || !v || vc <= 0) return;
    if (!Backend_StreamUpload(v, (UINT)vc, TD5_VERTEX_STRIDE, indexed ? idx : NULL, indexed ? (UINT)ic : 0, &bv, &si))
        return;
    save = s_cur_tex; s_cur_tex = NULL;   /* PS_MODULATE * white == vertex colour */
    /* Match d3d11 PlatDrawWhite: opaque blend, Z-test on / Z-write off (occlude
     * correctly without poisoning depth), raster 0, point-clamp sampler. */
    d3d12_bind_and_draw(lines ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, lines ? 1 : 0,
                        BLEND_OPAQUE, DS_Z_ON_WRITE_OFF, 0, PS_MODULATE, SAMP_POINT_CLAMP,
                        TD5_VERTEX_STRIDE, indexed, bv, si, indexed ? (UINT)ic : (UINT)vc);
    s_cur_tex = save;
}
void Backend_PlatSetScissor(WrapperRecCtx *rc, int l, int t, int r, int b)
{
    (void)rc;
    s_cur_scissor.left = l; s_cur_scissor.top = t; s_cur_scissor.right = r; s_cur_scissor.bottom = b;
}
void Backend_PlatSetViewport(WrapperRecCtx *rc, int x, int y, int w, int h)
{
    (void)rc;
    s_cur_vp.TopLeftX = (float)x; s_cur_vp.TopLeftY = (float)y;
    s_cur_vp.Width = (float)w; s_cur_vp.Height = (float)h; s_cur_vp.MinDepth = 0.0f; s_cur_vp.MaxDepth = 1.0f;
    s_cur_scissor.left = x; s_cur_scissor.top = y; s_cur_scissor.right = x + w; s_cur_scissor.bottom = y + h;
}
WrapperRecCtx *Backend_RecBegin(int i, int x, int y, int w, int h) { (void)i;(void)x;(void)y;(void)w;(void)h; return NULL; }
void Backend_RecEnd(WrapperRecCtx *rc) { (void)rc; }
void Backend_RecExecute(int i) { (void)i; }
int  Backend_RecPoolEnsure(int c) { (void)c; return 0; }
void Backend_RecPoolRelease(void) { }
/* Recover from a removed device (TDR/hang): tear down every GPU object WITHOUT
 * waiting on the dead fence, recreate the device/swapchain/render-core on the
 * SAME window, and bump device_generation so the backend-agnostic surface/
 * texture rebuild machinery re-uploads on next use. Leak-free: d3d12_release_all
 * frees the whole deferred-deletion list. */
int Backend_RecreateDevice(void)
{
    int  w = g_backend.width, h = g_backend.height, bpp = g_backend.bpp, windowed = g_backend.windowed;
    UINT gen = g_backend.device_generation;
    HWND hwnd = s_display_hwnd;   /* reuse the existing window */
    /* A forced-test loss (TD5RE_FORCE_DEVICE_LOST) latches device_removed while
     * the GPU device is still ALIVE -> wait for idle so we release cleanly. A
     * real TDR/removal -> GetDeviceRemovedReason != S_OK -> skip the wait (the
     * dead fence never signals). */
    int alive = (g_d3d12.device &&
                 ID3D12Device_GetDeviceRemovedReason(g_d3d12.device) == S_OK);
    WRAPPER_LOG("D3D12 RecreateDevice: begin (gen %u -> %u) %dx%d alive=%d", gen, gen + 1, w, h, alive);

    d3d12_release_all(alive);
    /* The new device's fence restarts at completed-value 0, so our monotonic
     * counters MUST reset or the first wait_value(old-high) would hang forever. */
    s_fence_val  = 0;
    s_copy_fence = 0;

    if (!Backend_CreateDevice(hwnd, w, h, bpp, windowed)) {
        WRAPPER_LOG("D3D12 RecreateDevice: CreateDevice FAILED");
        return 0;
    }
    g_backend.device_generation = gen + 1;
    g_backend.device_removed    = 0;
    WRAPPER_LOG("D3D12 RecreateDevice: OK (gen=%u)", gen + 1);
    return 1;
}
void Backend_ReleaseConstBuffer(BackendConstBuffer *cb) { if (cb) { if (cb->res) ID3D12Resource_Release(cb->res); free(cb); } }
/* [CUSTOM PS UAF 2026-09-29] Drop the registry slot too: d3d12_resolve_ps reads
 * s_custom_ps[id - PS_COUNT]->bc when a PSO for that id is first built, so a
 * released shader left a dangling pointer there (released on every device-
 * generation change by fx_ensure_shader / frontend_ensure_vui_shaders). A NULL
 * slot resolves to PS_MODULATE instead of freed bytecode. */
void Backend_ReleasePixelShader(BackendPixelShader *ps)
{
    int ci;
    if (!ps) return;
    d3d12_api_note("ReleasePixelShader");   /* [H4 CRASH] object-lifetime breadcrumb */
    ci = ps->id - PS_COUNT;
    if (ci >= 0 && ci < s_custom_ps_count && s_custom_ps[ci] == ps) {
        int i;
        s_custom_ps[ci] = NULL;
        /* [round X item 4] the slot is now reusable by the next create, so a
         * PSO cached under this ps_id would hand the NEXT shader in the slot
         * this one's pipeline. Retire those cache keys (key bits 4..9 = ps_id).
         * The PSO objects stay in the array (an in-flight command list may
         * still reference them) and are released with the rest of the cache
         * in d3d12_render_core_shutdown(). */
        for (i = 0; i < s_pso_count; i++)
            if (s_pso_cache[i].key != D3D12_PSO_KEY_DEAD &&
                (int)((s_pso_cache[i].key >> 4) & 0x3F) == (ps->id & 0x3F))
                s_pso_cache[i].key = D3D12_PSO_KEY_DEAD;
    }
    free((void *)ps->bc);
    free(ps);
}
void Backend_RequestCapture(void) { }
/* Resize the swapchain + depth + viewport to a new client size. FLIP_DISCARD
 * REQUIRES ResizeBuffers on window resize (unlike the old D3D11 non-flip chain
 * that auto-stretched) -- without it a shrunk window shows black bars. */
int Backend_Reset(int w, int h, int bpp, int windowed)
{
    UINT i;
    HRESULT hr;
    (void)bpp;
    if (!g_d3d12.device || !g_d3d12.swapchain || w <= 0 || h <= 0) return 1;
    /* [LOW-END PERF] w,h are the INTERNAL render size (already render-scaled by the
     * caller — CreateDevice, the WM_SIZE proc, or plat_resize_native). Backend_Reset
     * is a dumb "resize the swapchain to exactly w,h"; DXGI (flip + STRETCH)
     * upscales the smaller backbuffer to the full window on Present. */
    if ((unsigned)w == g_backend.width && (unsigned)h == g_backend.height) return 1;  /* no change */

    d3d12_wait_idle();
    g_d3d12.frame_open = 0;
    for (i = 0; i < D3D12_FRAME_COUNT; i++)
        if (g_d3d12.backbuffers[i]) { ID3D12Resource_Release(g_d3d12.backbuffers[i]); g_d3d12.backbuffers[i] = NULL; }

    hr = IDXGISwapChain3_ResizeBuffers(g_d3d12.swapchain, D3D12_FRAME_COUNT,
            (UINT)w, (UINT)h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12 Backend_Reset ResizeBuffers 0x%08lX", hr); return 0; }

    g_d3d12.frame_index = IDXGISwapChain3_GetCurrentBackBufferIndex(g_d3d12.swapchain);
    for (i = 0; i < D3D12_FRAME_COUNT; i++) {
        if (FAILED(IDXGISwapChain3_GetBuffer(g_d3d12.swapchain, i, &IID_ID3D12Resource,
                (void **)&g_d3d12.backbuffers[i]))) return 0;
        ID3D12Device_CreateRenderTargetView(g_d3d12.device, g_d3d12.backbuffers[i], NULL, d3d12_rtv_handle(i));
    }
    if (!d3d12_create_depth(w, h)) return 0;   /* SSR scene_copy auto-resizes on next use */

    g_backend.width = (unsigned)w; g_backend.height = (unsigned)h; g_backend.windowed = windowed;
    /* Keep the game's render dims in lockstep with the swapchain, so the frontend
     * (laid out against fe_scale) and the 3D viewport fill the new size instead
     * of rendering at the old size in a resized surface. Mirrors plat_resize_native
     * -- done here too so resize is correct via ANY path into Backend_Reset. */
    g_backend.target_width = w; g_backend.target_height = h;
    g_backend.fe_scale.native_w = w; g_backend.fe_scale.native_h = h;
    if (g_backend.fe_scale.virtual_w > 0 && g_backend.fe_scale.virtual_h > 0 &&
        w > g_backend.fe_scale.virtual_w && h > g_backend.fe_scale.virtual_h) {
        g_backend.fe_scale.scale_x = (float)w / (float)g_backend.fe_scale.virtual_w;
        g_backend.fe_scale.scale_y = (float)h / (float)g_backend.fe_scale.virtual_h;
        g_backend.fe_scale.enabled = 1;
    } else {
        g_backend.fe_scale.scale_x = 1.0f; g_backend.fe_scale.scale_y = 1.0f;
        g_backend.fe_scale.enabled = 0;
    }
    s_cur_vp.TopLeftX = 0.0f; s_cur_vp.TopLeftY = 0.0f;
    s_cur_vp.Width = (float)w; s_cur_vp.Height = (float)h; s_cur_vp.MinDepth = 0.0f; s_cur_vp.MaxDepth = 1.0f;
    s_cur_scissor.left = 0; s_cur_scissor.top = 0; s_cur_scissor.right = w; s_cur_scissor.bottom = h;
    WRAPPER_LOG("D3D12 Backend_Reset: %dx%d OK", w, h);
    return 1;
}
void Backend_RestoreMainRenderTarget(void) { }
void Backend_SelectPixelShader(void) { }  /* PS chosen at draw time from g_backend.state */
void Backend_SetBuiltinPixelShader(int ps_idx) { if (ps_idx >= 0 && ps_idx < PS_COUNT) s_cur_ps = ps_idx; }
/* [RT lighting P2a] Per-frame G-buffer gate. on=1: (re)create the R8G8B8A8
 * normal+matid target at render size, clear it to 0 (matid 0 = no data), and
 * arm production (z-writing opaque draws bind it as RT1 + use the ps_*_g
 * variants). on=0: stop. Called once per rendered race frame BEFORE the world
 * pass. LOW keeps the placeholder in the deferred passes (pixel-identical);
 * consumption is wired in Phase 2b. */
void Backend_SetGBufferEnabled(int on)
{
    if (!g_d3d12.device || g_backend.device_removed) { s_gbuffer_enabled = 0; return; }
    if (!on) { s_gbuffer_enabled = 0; return; }

    {
        UINT w = (UINT)g_backend.width, h = (UINT)g_backend.height;
        if (s_gbuffer_tex && (s_gbuffer_tex->w != w || s_gbuffer_tex->h != h)) {
            if (s_gbuffer_tex->res) d3d12_retire(s_gbuffer_tex->res);
            free(s_gbuffer_tex); s_gbuffer_tex = NULL;
        }
        if (!s_gbuffer_tex) {
            s_gbuffer_tex = d3d12_tex_create(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (s_gbuffer_tex && s_gbuffer_tex->res) ID3D12Resource_SetName(s_gbuffer_tex->res, L"TD5 G-buffer");
        }
        if (!s_gbuffer_tex) { s_gbuffer_enabled = 0; return; }
    }
    /* Clear to 0 for this frame (needs the frame open + RT state; the debug blit
     * or a prior frame may have left it in PIXEL_SHADER_RESOURCE). */
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    if (s_gbuffer_tex->rstate != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        d3d12_resource_barrier(s_gbuffer_tex->res, s_gbuffer_tex->rstate, D3D12_RESOURCE_STATE_RENDER_TARGET);
        s_gbuffer_tex->rstate = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    {
        static const float z[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ID3D12GraphicsCommandList_ClearRenderTargetView(g_d3d12.list,
            cpu_handle(s_tex_rtv_heap, s_gbuffer_tex->rtv_slot, s_tex_rtv_size), z, 0, NULL);
    }
    s_gbuffer_enabled = 1;
}

/* [round F FC item 5] G-buffer created on the loading screen (RT warmup) instead of at the first race frame:
 * the same d3d12_tex_create at the same size and initial state as Backend_SetGBufferEnabled, which then does its
 * usual transition to RENDER_TARGET on the first frame. Nothing new is recorded on the command list. */
void d3d12_priv_gbuffer_prewarm(void)
{
    UINT w = (UINT)g_backend.width, h = (UINT)g_backend.height;
    if (!g_d3d12.device || g_backend.device_removed || s_gbuffer_tex || !w || !h) return;
    s_gbuffer_tex = d3d12_tex_create(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
    if (s_gbuffer_tex && s_gbuffer_tex->res) ID3D12Resource_SetName(s_gbuffer_tex->res, L"TD5 G-buffer (warmup prewarm)");
}

/* Debug (TD5RE_RT_GBUF_DEBUG): blit the G-buffer over the frame to verify normals
 * are being written. Returns 1 if armed (cached). */
static int d3d12_gbuf_debug(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("TD5RE_RT_GBUF_DEBUG"); on = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return on;
}
void Backend_SetViewport(float x, float y, float w, float h, float mn, float mx)
{
    s_cur_vp.TopLeftX = x; s_cur_vp.TopLeftY = y; s_cur_vp.Width = w; s_cur_vp.Height = h;
    s_cur_vp.MinDepth = mn; s_cur_vp.MaxDepth = mx;
}

/* Stream verts (+optional u16 indices) into the current frame's upload ring;
 * returns base_vertex / start_index for the VBV/IBV bound at ring base 0. */
int Backend_StreamUpload(const void *verts, UINT vc, UINT stride, const void *indices, UINT ic, UINT *obv, UINT *osi)
{
    UINT fi = g_d3d12.frame_index;
    UINT cur, vbytes, voff;
    if (!s_upload_cpu[fi] || !verts || vc == 0 || stride == 0) return 0;
    Backend_NoteVerts(verts, vc, stride);   /* crash-ring extent/NaN scan (debug-gated) */
    vbytes = vc * stride;
    cur = (s_upload_off[fi] + stride - 1) / stride * stride;   /* stride-align -> integer base_vertex */
    if ((UINT64)cur + vbytes > D3D12_UPLOAD_RING_BYTES) { WRAPPER_LOG("D3D12 VB ring overflow"); return 0; }
    memcpy(s_upload_cpu[fi] + cur, verts, vbytes);
    voff = cur; cur += vbytes;
    if (obv) *obv = voff / stride;
    if (indices && ic) {
        UINT ibytes = ic * 2u, ioff;
        cur = (cur + 1u) & ~1u;                                /* 2-align R16 indices */
        if ((UINT64)cur + ibytes > D3D12_UPLOAD_RING_BYTES) { WRAPPER_LOG("D3D12 IB ring overflow"); return 0; }
        memcpy(s_upload_cpu[fi] + cur, indices, ibytes);
        ioff = cur; cur += ibytes;
        if (osi) *osi = ioff / 2u;
    }
    s_upload_off[fi] = cur;
    return 1;
}
void Backend_SurfaceBindRenderTarget(WrapperSurface *s) { (void)s; }
/* The port treats the returned handle as an opaque texture token and passes it
 * back to Backend_PlatBindTextureSRV, so return the surface's BackendTexture*. */
ID3D11ShaderResourceView *Backend_SurfaceGetSRV(WrapperSurface *s) { return s ? (ID3D11ShaderResourceView *)s->bt : NULL; }
int  Backend_SurfaceHasRTV(WrapperSurface *s) { (void)s; return 0; }
void Backend_TextureAddRef(BackendTexture *bt) { if (bt) InterlockedIncrement(&bt->ref); }
BackendTexture *Backend_TextureAdopt(void *n) { (void)n; return NULL; }  /* n/a: no external ID3D11 texture on d3d12 */
int  Backend_TextureBind(BackendTexture *bt, UINT stage) { (void)stage; s_cur_tex = bt; return 1; }
/* [round I IB item 6] A no-op BY DESIGN on D3D12: every pass renders into the backend's own scene target and the
 * swap chain, never into a wrapper RT surface. Its two callers (device3.c SetRenderTarget, the OFFSCREENPLAIN |
 * 3DDEVICE surface create in surface4.c, i.e. plat_resize_native's backbuffer) only keep the old D3D11 call shape;
 * nothing reads the "bound" state. (Backend_TextureClearRT, which had no caller, was removed.) */
void Backend_TextureBindRenderTarget(BackendTexture *bt) { (void)bt; }
BackendTexture *Backend_TextureCreate(DWORD w, DWORD h, DXGI_FORMAT f, int rt, int st) { (void)st; return d3d12_tex_create((UINT)w, (UINT)h, f, rt); }
void Backend_TextureEnsureCurrent(BackendTexture *bt, DWORD w, DWORD h, DXGI_FORMAT f, int rt, int st) { (void)bt;(void)w;(void)h;(void)f;(void)rt;(void)st; /* Phase 3 (surface resize) */ }
BackendTexture *Backend_TextureFromBGRA(const void *px, int w, int h)
{
    BackendTexture *bt = d3d12_tex_create((UINT)w, (UINT)h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (bt && px) d3d12_tex_upload(bt, px, 4, (UINT)w * 4u);
    return bt;
}
int  Backend_TextureHasRTV(const BackendTexture *bt) { return bt && bt->has_rtv; }
int  Backend_TextureIsValid(const BackendTexture *bt) { return bt && bt->valid && bt->res != NULL; }
/* Decode M2DX source pixels (TGA/palette, 16 or 32 bpp) into the destination
 * GPU texture as B8G8R8A8 (all wrapper surfaces are forced to BGRA8), replicating
 * the D3D11 Backend_TextureLoad: A1R5G5B5-vs-R5G6B5 auto-detection, colorkey ->
 * alpha=0, 32bpp direct. Falls back to a GPU copy from src_bt when there are no
 * CPU pixels. (PNG-override path deferred.) */
int Backend_TextureLoad(BackendTexture **pbt, DWORD dst_w, DWORD dst_h, DXGI_FORMAT dst_fmt,
                        const void *src_pixels, LONG src_pitch, DWORD src_w, DWORD src_h, DWORD src_bpp,
                        int src_has_alpha, int has_colorkey, DWORD colorkey_low,
                        BackendTexture *src_bt, int *out_r5)
{
    DWORD copy_w, copy_h, y, x, row32;
    BackendTexture *dst = pbt ? *pbt : NULL;
    unsigned char *buf;
    (void)dst_fmt;
    if (!g_d3d12.device) return 0;

    if (src_pixels && src_w > 0 && src_h > 0) {
        const unsigned char *sp = (const unsigned char *)src_pixels;
        copy_w = dst_w < src_w ? dst_w : src_w;
        copy_h = dst_h < src_h ? dst_h : src_h;
        row32  = dst_w * 4u;
        buf = (unsigned char *)calloc((size_t)row32 * dst_h, 1);
        if (!buf) return 0;

        if (src_bpp == 16) {
            int is_a1 = 0;
            if (src_has_alpha) {
                const uint16_t *s = (const uint16_t *)sp;
                DWORD total = copy_w * copy_h, limit = total < 4096 ? total : 4096, i;
                DWORD nonzero = 0, bit15c = 0, bright = 0;
                for (i = 0; i < limit; i++) {
                    uint16_t px = s[i];
                    if (px) { nonzero++;
                        if (!(px & 0x8000)) { bit15c++;
                            if (((px>>10)&0x1F) + ((px>>5)&0x1F) + (px&0x1F) > 10) bright++; } }
                }
                is_a1 = !(nonzero > 16 && bit15c * 100 > nonzero && bright > bit15c / 4);
            }
            for (y = 0; y < copy_h; y++) {
                const uint16_t *s16 = (const uint16_t *)(sp + (size_t)y * src_pitch);
                uint32_t *d32 = (uint32_t *)(buf + (size_t)y * row32);
                if (is_a1) {
                    for (x = 0; x < copy_w; x++) {
                        uint16_t c = s16[x];
                        uint32_t a = (c & 0x8000) ? 0xFF000000u : 0u;
                        uint32_t r = ((c>>10)&0x1F)*255u/31u, g = ((c>>5)&0x1F)*255u/31u, b = (c&0x1F)*255u/31u;
                        d32[x] = a | (r<<16) | (g<<8) | b;
                    }
                    if (out_r5) *out_r5 = 0;
                } else {
                    int use_ck = has_colorkey; uint16_t ck = (uint16_t)(colorkey_low & 0xFFFF);
                    for (x = 0; x < copy_w; x++) {
                        uint16_t c = s16[x];
                        uint32_t r = ((c>>11)&0x1F)*255u/31u, g = ((c>>5)&0x3F)*255u/63u, b = (c&0x1F)*255u/31u;
                        uint32_t a = (use_ck && c == ck) ? 0u : 0xFF000000u;
                        d32[x] = a | (r<<16) | (g<<8) | b;
                    }
                    if (out_r5) *out_r5 = use_ck ? 0 : 1;
                }
            }
        } else {
            /* 32bpp source -> tight BGRA rows. */
            for (y = 0; y < copy_h; y++)
                memcpy(buf + (size_t)y * row32, sp + (size_t)y * src_pitch, (size_t)copy_w * 4);
        }
        d3d12_bt_recreate_from_init(pbt, dst_w, dst_h, DXGI_FORMAT_B8G8R8A8_UNORM, buf, row32);
        free(buf);
        return 1;
    }

    /* No CPU pixels: GPU copy from src_bt (surface->surface blit), same size. */
    if (src_bt && src_bt->res && src_bt->w == dst_w && src_bt->h == dst_h) {
        BackendTexture *nd = (dst && dst->res && dst->w == dst_w && dst->h == dst_h)
                             ? dst : d3d12_tex_create(dst_w, dst_h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        D3D12_RESOURCE_BARRIER b[2];
        ID3D12GraphicsCommandList *cl;
        if (!nd) return 0;
        d3d12_copy_ensure(); cl = s_copy_list;
        ZeroMemory(b, sizeof(b));
        b[0].Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[0].Transition.pResource=src_bt->res;
        b[0].Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[0].Transition.StateBefore=src_bt->rstate; b[0].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[1].Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[1].Transition.pResource=nd->res;
        b[1].Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[1].Transition.StateBefore=nd->rstate; b[1].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 2, b);
        ID3D12GraphicsCommandList_CopyResource(cl, nd->res, src_bt->res);
        b[0].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE; b[0].Transition.StateAfter=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[1].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;   b[1].Transition.StateAfter=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 2, b);
        src_bt->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        nd->rstate = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (nd != dst && pbt) { if (dst) Backend_TextureRelease(dst); *pbt = nd; }
        return 1;
    }
    if (out_r5) *out_r5 = 0;
    return 0;
}
void Backend_TextureRelease(BackendTexture *bt)
{
    if (!bt) return;
    if (InterlockedDecrement(&bt->ref) <= 0) {
        d3d12_api_note("tex_release");   /* [H4 CRASH] object-lifetime breadcrumb */
        if (bt == s_cur_tex) s_cur_tex = NULL;
        /* Defer the GPU resource free until the in-flight frame that may still
         * reference this texture (e.g. the mid-frame recreate path) completes.
         * The CPU-side struct is safe to free now -- nothing on the GPU touches it. */
        if (bt->res) {
            /* [TDR FIX 2026-09-07] Drop this resource from the DXR bindless table
             * FIRST. The retire below frees it once the GPU passes the fence, but
             * the bindless heap slot and its raw-pointer dedup entry would outlive
             * it -- chit_refl then samples freed memory, and a texture recreated at
             * the same address dedups against the dead pointer so the slot is never
             * repaired. Unrecoverable device removal. */
            d3d12_dxr_unregister_texture(bt->res);
            d3d12_retire(bt->res);
        }
        free(bt);
    }
}
void Backend_TextureUpload(BackendTexture *bt, const void *sys, LONG src_pitch, DWORD w, DWORD h, DWORD src_bpp)
{
    if (!bt || !bt->res || !sys) return;

    if (src_bpp == 16 && bt->fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
        /* Convert R5G6B5 -> B8G8R8A8 (opaque) then upload (matches D3D11). */
        DWORD row32 = w * 4u, y, x;
        unsigned char *buf = (unsigned char *)malloc((size_t)row32 * h);
        if (!buf) return;
        for (y = 0; y < h; y++) {
            const uint16_t *s16 = (const uint16_t *)((const unsigned char *)sys + (size_t)y * src_pitch);
            uint32_t       *d32 = (uint32_t *)(buf + (size_t)y * row32);
            for (x = 0; x < w; x++) {
                uint16_t c = s16[x];
                uint32_t r = ((c >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = ((c >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = ( c        & 0x1F) * 255u / 31u;
                d32[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        d3d12_tex_upload(bt, buf, 4, row32);   /* 16bpp path is opaque -> never mipped */
        free(buf);
    } else if (bt->want_mips && src_bpp == 32 && bt->fmt == DXGI_FORMAT_B8G8R8A8_UNORM &&
               (UINT)w == bt->w && (UINT)h == bt->h) {
        /* [SF FENCE MIPS] track alpha-keyed page: build + upload a coverage-
         * preserving mip chain from the tightly-packed BGRA8 level 0. */
        if (src_pitch == (LONG)(w * 4u)) {
            d3d12_tex_upload_mipped(bt, (const uint8_t *)sys);
        } else {
            DWORD row32 = w * 4u, y; uint8_t *buf = (uint8_t *)malloc((size_t)row32 * h);
            if (buf) {
                for (y = 0; y < h; y++)
                    memcpy(buf + (size_t)y * row32, (const unsigned char *)sys + (size_t)y * src_pitch, row32);
                d3d12_tex_upload_mipped(bt, buf);
                free(buf);
            } else {
                d3d12_tex_upload(bt, sys, 4, (UINT)src_pitch);
            }
        }
    } else {
        d3d12_tex_upload(bt, sys, src_bpp / 8u, (UINT)src_pitch);
    }
}

/* [round Y YD 2026-12-01] Upload ONE rectangle of a 32bpp CPU image into the
 * matching rectangle of an existing single-mip B8G8R8A8 texture. `sys` is the
 * whole image (pitch `src_pitch`); only rows y..y+h-1, columns x..x+w-1 are
 * read. The staging buffer is sized to the rectangle, so a new glyph in the
 * 2048x2048 font atlas costs its own few KB instead of 16 MB. Returns 0 (and
 * does nothing) when the texture cannot take a partial update: a mipped page
 * needs its chain rebuilt, which only the whole-texture path does. */
int Backend_TextureUploadRect(BackendTexture *bt, const void *sys, LONG src_pitch,
                              DWORD x, DWORD y, DWORD w, DWORD h)
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC bd;
    ID3D12Resource *staging = NULL;
    unsigned char *map = NULL;
    UINT row_bytes, pitch;
    UINT64 total;
    DWORD r;
    HRESULT hr;

    if (!g_d3d12.device || !bt || !bt->res || !sys) return 0;
    if (bt->want_mips || bt->fmt != DXGI_FORMAT_B8G8R8A8_UNORM) return 0;
    if (w == 0 || h == 0 || x + w > bt->w || y + h > bt->h) return 0;

    row_bytes = (UINT)w * 4u;
    pitch = (row_bytes + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) &
            ~(UINT)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    total = (UINT64)pitch * (h - 1) + row_bytes;

    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=total; bd.Height=1; bd.DepthOrArraySize=1;
    bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateCommittedResource(g_d3d12.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&staging);
    if (FAILED(hr)) { WRAPPER_LOG("D3D12 rect staging alloc 0x%08lX", hr); return 0; }

    { D3D12_RANGE rr; rr.Begin=0; rr.End=0; ID3D12Resource_Map(staging, 0, &rr, (void **)&map); }
    if (!map) { ID3D12Resource_Release(staging); return 0; }
    for (r = 0; r < h; r++)
        memcpy(map + (size_t)r * pitch,
               (const unsigned char *)sys + (size_t)(y + r) * (size_t)src_pitch + (size_t)x * 4u,
               row_bytes);
    ID3D12Resource_Unmap(staging, 0, NULL);

    ZeroMemory(&fp, sizeof(fp));
    fp.Offset = 0;
    fp.Footprint.Format   = DXGI_FORMAT_B8G8R8A8_UNORM;
    fp.Footprint.Width    = (UINT)w;
    fp.Footprint.Height   = (UINT)h;
    fp.Footprint.Depth    = 1;
    fp.Footprint.RowPitch = pitch;
    d3d12_tex_record_copy(bt, staging, &fp, total, (UINT)x, (UINT)y);
    return 1;
}

/* [SF FENCE MIPS 2026-08-10] Flag a texture for coverage-preserving mipmaps and
 * record the alpha_ref its page draws with (type 2 = 0x80, type 1 = 1). Called by
 * the platform layer only for track alpha-keyed race pages; the next upload
 * (first load, in-place refresh, or device-lost re-flush) builds the mip chain.
 * No-op idempotent when already set. */
void Backend_TextureRequestMips(BackendTexture *bt, int alpha_ref)
{
    if (!bt) return;
    bt->want_mips = 1;
    bt->mip_alpha_ref = (alpha_ref > 0) ? alpha_ref : 0x80;
}
void Backend_UnbindRenderTargets(void) { }
void Backend_UnbindSceneDepthReadonly(void)
{
    ID3D12GraphicsCommandList *cl = g_d3d12.list;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;
    if (!s_soft_depth_bound) return;
    s_soft_depth_bound = 0;
    if (!g_d3d12.device || !g_d3d12.frame_open || !s_depth_tex || !s_dsv_heap) return;
    /* [round Y YI item 2] Back to the writable depth target for the draws that
     * follow (frame begin resets the same way if a bracket was ever left open). */
    if (s_depth_state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        d3d12_resource_barrier(s_depth_tex, s_depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        s_depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }
    rtv = d3d12_rtv_handle(g_d3d12.frame_index);
    dsv = cpu_handle(s_dsv_heap, 0, s_dsv_size);
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    s_gbuf_bound = 0;   /* single RT bound; the next world draw rebinds MRT */
}
void Backend_UpdateConstBuffer(BackendConstBuffer *cb, const void *data, size_t size)
{
    UINT n;
    if (!cb || !data) return;
    n = (UINT)(size > cb->size ? cb->size : size);
    /* Also memcpy into the persistent buffer so CBs bound via ->res (fog/viewport)
     * keep working. */
    if (cb->mapped) memcpy(cb->mapped, data, n);
    /* Anti-alias the b1 SDF path: allocate a FRESH per-frame upload-ring slice per
     * update so multiple frontend shapes (roundrect/arrow/gauge selection etc.)
     * drawn this frame each get DISTINCT b1 params. Without this every shape read
     * the last Update's data (D3D11 got a versioned copy per UpdateSubresource;
     * the flip-model D3D12 needs distinct memory per draw). Ensure the frame is
     * open first so the ring is reset before we bump-allocate. */
    if (!g_d3d12.frame_open) d3d12_frame_begin();
    cb->gpu_va = d3d12_ring_cb(data, n);
}

/* Fold g_backend.state (populated by the shared device3.c) into the FogCB.
 * (foliageAA is set per-draw by the foliage path; left 0 here.) */
/* [CAR SUN 2026-08-03] Per-draw sunlit-car brighten gain, folded into every
 * draw's FogCB by Backend_UpdateFogCB. The game raises it just before a car-body
 * draw and clears it after (the draw flushes its own batch), so ps_modulate_g
 * multiplies ONLY car bodywork by (1 + gain) — a hue-preserving brighten the
 * capped CPU luminance / darken-only RT sun composite could not do. */
static float s_car_sun_gain = 0.0f;
void Backend_SetCarSun(float gain) { s_car_sun_gain = (gain > 0.0f) ? gain : 0.0f; }
/* [CAR SUN 2026-08-04] Frame-global unit sun dir (+Y-down world, same frame as the
 * packed COLOR1 normal), set once per frame; ps_modulate*_g uses N.L with it to make
 * the car brighten DIRECTIONAL (sun-facing panels only). Zero => no directional lift. */
static float s_car_sun_dir[3] = { 0.0f, 0.0f, 0.0f };
void Backend_SetCarSunDir(float x, float y, float z) { s_car_sun_dir[0] = x; s_car_sun_dir[1] = y; s_car_sun_dir[2] = z; }

/* [CAR REFL 2026-08-04] Per-texel car reflectivity is now driven by the offline
 * material mask (matid baked into the car skin alpha, read by ps_modulate*_g) —
 * the earlier runtime luma/saturation split (TD5RE_CAR_GLASS_LUM/_SAT via
 * FogCB.carSun.x/.y) is retired. */

void Backend_UpdateFogCB(void)
{
    FogCB fog;
    const RenderStateCache *st = &g_backend.state;
    if (!s_fog_cb) return;
    ZeroMemory(&fog, sizeof(fog));
    fog.fogEnabled = st->fog_enable;
    if (st->fog_enable) {
        DWORD c = st->fog_color;
        fog.fogColor[0] = ((c >> 16) & 0xFF) / 255.0f;
        fog.fogColor[1] = ((c >>  8) & 0xFF) / 255.0f;
        fog.fogColor[2] = ( c        & 0xFF) / 255.0f;
        fog.fogStart = st->fog_start; fog.fogEnd = st->fog_end; fog.fogDensity = st->fog_density;
    }
    fog.alphaTestEnabled = st->alpha_test_enable;
    fog.alphaRef = (float)st->alpha_ref / 255.0f;
    /* [foliage AA 2026-08-10] Route the 2D foliage/fence/sign cutout draws through
     * SampleFoliageAA (alpha-weighted manual bilinear reconstruction -> smooth 0..1
     * alpha edge ramp), re-enabling the edge-AA that shipped on the retired D3D11
     * backend (@91e51a6f) and went dormant across the port. Without it these cutouts
     * draw with a hard-cut, blocky silhouette — on Keswick the near-black tree
     * canopies read as blocky BLACK borders against the bright sky.
     *
     * Discriminator: the game draws foliage via TD5_PRESET_TRANSLUCENT_ANISO, which
     * is the ONLY preset that raises alpha_ref to 0x80 (every other colour-key draw
     * uses the default 0x01) and pairs it with SRCALPHA/INVSRCALPHA blend + z-write
     * off. Measured on Keswick: this signature matches ~5.6k draws/run and NOTHING
     * else (the D3D11 gate's current_tex_has_alpha is unusable here — the game's
     * textures are all flagged r5g6b5_source, so it is 0 for every draw). Opaque
     * sky/road/car/HUD draws don't match and keep foliageAA=0 (byte-identical). */
    /* [foliage occlusion 2026-08-17] Two foliage states now feed the AA sampler,
     * both keyed by the unique alpha_ref==0x80 colour-key discriminator:
     *   - TRANSLUCENT_ANISO  (type-2 pages): blend ON,  z-write OFF  (unchanged).
     *   - FOLIAGE_CUTOUT     (type-1 billboards): blend OFF, z-write ON — the new
     *     alpha-tested-opaque path so trees occlude houses behind them. The first
     *     clause is byte-identical to the old gate, so type-2 is unaffected. */
    fog.foliageAA = (g_backend.foliage_aa_enabled &&
                     st->alpha_test_enable &&
                     st->alpha_ref == 0x80 &&
                     ((st->blend_enable && !st->z_write) ||   /* TRANSLUCENT_ANISO */
                      (!st->blend_enable && st->z_write)))    /* FOLIAGE_CUTOUT    */
                    ? 1.0f : 0.0f;
    fog.carSun[0] = s_car_sun_dir[0];              /* [CAR SUN] frame sun dir (N.L) */
    fog.carSun[1] = s_car_sun_dir[1];
    fog.carSun[2] = s_car_sun_dir[2];
    fog.carSun[3] = s_car_sun_gain;                /* [CAR SUN] per-draw brighten gain */
    memcpy(s_fog_cb->mapped, &fog, sizeof(fog));   /* persistent copy -> ->res fallback + fullscreen passes */
    /* Per-draw ring slice so each draw's alpha-test/fog params are DISTINCT.
     * The FogCB (b0 pixel) was bound once per frame to the persistent ->res, so
     * every draw read the frame's LAST-written params -> a later draw's higher
     * alphaRef discarded earlier translucent HUD (the minimap green grid, LED
     * off-segments). Same flip-model aliasing the b1 SDF CB hit; same cure. */
    s_fog_cb->gpu_va = g_d3d12.frame_open ? d3d12_ring_cb(&fog, sizeof(fog)) : 0;
}

void Backend_UpdateViewportCB(float w, float h)
{
    ViewportCB vp;
    if (!s_viewport_cb) return;
    ZeroMemory(&vp, sizeof(vp));
    vp.viewportWidth = w; vp.viewportHeight = h;
    memcpy(s_viewport_cb->mapped, &vp, sizeof(vp));   /* persistent copy -> ->res fallback */
    /* Per-update ring slice so draws recorded between updates keep THIS value.
     * Split-screen writes 1920 / 960 / 960 within one frame; with only the
     * persistent buffer every draw read the last write (960) at execute time,
     * shearing the full-screen backdrop passes. 0 = frame not open yet; the
     * draw path lazily ring-allocs from the persistent copy. */
    s_viewport_cb->gpu_va = g_d3d12.frame_open ? d3d12_ring_cb(&vp, sizeof(vp)) : 0;
}
