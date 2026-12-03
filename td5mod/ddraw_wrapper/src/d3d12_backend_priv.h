/**
 * d3d12_backend_priv.h -- wrapper-internal seam between d3d12_backend.c and the
 * DXR module d3d12_dxr.c (ray-traced lighting, LIGHTING QUALITY: HIGH).
 *
 * d3d12_backend.c keeps all of its state static; the small surface the DXR code
 * needs (device, current frame's command list4, deferred-release + fence + CB
 * ring helpers, current backbuffer / frame index) is published here through
 * accessor functions and a per-frame env snapshot -- NOT exported globals.
 *
 * Both TUs compile with COBJMACROS + WIDL_EXPLICIT_AGGREGATE_RETURNS before
 * <d3d12.h>; include that (via wrapper.h) before this header.
 */
#ifndef D3D12_BACKEND_PRIV_H
#define D3D12_BACKEND_PRIV_H

#include <d3d12.h>

/* Per-frame environment the DXR module reads from the backend. Snapshot it with
 * d3d12_priv_env() at the point RT work runs (inside an OPEN frame). Any pointer
 * may be NULL when RT is unavailable / the frame is closed -- callers check. */
typedef struct {
    ID3D12Device5              *device5;      /* NULL when the GPU lacks DXR      */
    ID3D12GraphicsCommandList  *list;         /* current frame's list (base)      */
    ID3D12GraphicsCommandList4 *list4;        /* same list, DXR interface         */
    ID3D12Resource             *backbuffer;   /* current backbuffer               */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;          /* current backbuffer RTV handle    */
    UINT                        frame_index;  /* 0..D3D12_FRAME_COUNT-1           */
    int                         width, height;/* swapchain / render dimensions    */
    int                         frame_open;   /* 1 if the command list is open    */
} d3d12_dxr_env;

/* ---- accessors implemented in d3d12_backend.c ------------------------------ */

/* Fill `out` with the current frame environment (see above). */
void  d3d12_priv_env(d3d12_dxr_env *out);

/* [P2b] Scene inputs for RT shadows: the depth buffer + G-buffer resources and
 * their SRV descriptor formats, so the DXR module can create SRVs of them into
 * its own heap. Also transitions them to NON_PIXEL_SHADER_RESOURCE for a compute/
 * DXR read (call d3d12_priv_restore_scene_inputs after the dispatch). depth is
 * R32_FLOAT, gbuffer is R8G8B8A8_UNORM. Either may be NULL (returns 0). */
typedef struct {
    ID3D12Resource *depth;      /* s_depth_tex (read as R32_FLOAT)  */
    ID3D12Resource *gbuffer;    /* s_gbuffer_tex->res (R8G8B8A8)    */
} d3d12_dxr_scene;
int   d3d12_priv_scene_inputs(d3d12_dxr_scene *out);   /* 1 if both present + transitioned */
void  d3d12_priv_restore_scene_inputs(void);           /* depth->DEPTH_WRITE, gbuffer->RT */

/* Call after an RT composite draw: rebind the backbuffer RTV + DSV for the
 * subsequent world/VFX draws and invalidate the backend's per-draw bind cache
 * (root sig / PSO / topology / gbuffer-RT) which the composite disturbed. */
void  d3d12_priv_end_rt_pass(void);
/* Ensure the frame command list is open (mirrors d3d12_frame_begin). */
void  d3d12_priv_frame_begin(void);
/* Deferred-release a COM resource once the in-flight frame's fence passes
 * (routes to the backend's retire queue; identical policy to d3d12_retire). */
void  d3d12_priv_retire(void *res);
/* [round F FC item 3] The fence value the current in-flight frame will signal (what d3d12_priv_retire waits
 * for) and the value the GPU has completed. Sub-allocated ranges freed now are reusable once done >= next. */
void  d3d12_priv_fence(UINT64 *next_signal, UINT64 *completed);
/* [round F FC] the serial of the frame being recorded, and the fence its present signalled (0 = not presented
 * yet). Use these, not next_signal, for anything the CURRENT frame's command list may still read. */
UINT64 d3d12_priv_frame_serial(void);
UINT64 d3d12_priv_serial_fence(UINT64 serial);
/* [round F FC item 5] create the G-buffer texture now (loading screen), same desc / state as its first use. */
void  d3d12_priv_gbuffer_prewarm(void);
/* Bump-allocate a 256-aligned CB slice from the current frame's upload ring and
 * copy `data` in; returns the GPU VA (0 on overflow / no ring). */
D3D12_GPU_VIRTUAL_ADDRESS d3d12_priv_ring_cb(const void *data, UINT size);
/* Backend's fullscreen-triangle VS + passthrough composite PS bytecode (SM5.0
 * DXBC), reused by the DXR module's UAV->backbuffer blit so the shader arrays
 * live in exactly one TU (they are external-linkage globals). */
void  d3d12_priv_fullscreen_shaders(const void **vs, SIZE_T *vs_len,
                                    const void **ps, SIZE_T *ps_len);

/* ---- DXR module entry points implemented in d3d12_dxr.c -------------------- */

/* Called from Backend_CreateDevice once the Device5 / CommandList4 interfaces
 * are (or are not) available -- caches them and resets the lazy-init flag.
 * dev5/list4 may be NULL (RT unavailable). */
void  d3d12_dxr_on_device(ID3D12Device5 *dev5, ID3D12GraphicsCommandList4 *list4);
/* Release every DXR object (called from d3d12_release_all before device teardown
 * and on device-lost). Safe to call when nothing was created. */
void  d3d12_dxr_shutdown(void);
/* 1 if DXR is usable (Device5 present, not disabled). */
int   d3d12_dxr_available(void);
/* Phase 0 smoke: lazily init + DispatchRays a UV gradient into the DXR output
 * UAV and blit it over the current backbuffer. Gated by TD5RE_RT_SMOKE at the
 * call site. Runs inside the currently-open frame's command list. */
void  d3d12_dxr_smoke_blit(void);
/* 1 if TD5RE_RT_SMOKE is set (cached). */
int   d3d12_dxr_smoke_enabled(void);

/* [P2b] RT sun-shadow / dynamic-light passes. Each reads the SAME ShadowCB /
 * LightCB the game already builds (camera reconstruction + sun / lights),
 * dispatches a raygen against the TLAS reading depth+G-buffer, and composites
 * the result over the pane (MULT for shadow, additive for light). Return 1 if
 * the RT pass ran (caller skips the LOW march), 0 to fall back. */
int   d3d12_dxr_shadow_pass(const ShadowCB *cb);
int   d3d12_dxr_light_pass(const LightCB *cb);
int   d3d12_dxr_ssr_pass(const SSRCB *cb);   /* P3: RT reflections */
int   d3d12_dxr_gi_pass(const ShadowCB *cb); /* [P4] sky-visibility GI */

/* [RT2-P3] Sun-visibility mask for the translucent shadow-receive path. */
struct ID3D12Resource *d3d12_dxr_sunvis_resource(void);
int   d3d12_dxr_sunvis_ready(void);          /* 1 = allocated + in PSR state this frame */

/* [P3] Bindless: write a page's SRV into the bindless heap slot (index = page
 * id). Deduped on the resource; res must be in a shader-readable state. */
void  d3d12_dxr_register_texture(unsigned index, ID3D12Resource *res, DXGI_FORMAT fmt);
/* [P3] Bindless: forget `res` -- restore the fallback SRV in every slot that
 * describes it and clear the dedup cache. MUST be called before releasing a
 * texture resource, or the RT reflection table samples freed memory (and the
 * raw-pointer dedup then refuses to repair the slot when the address is reused). */
void  d3d12_dxr_unregister_texture(ID3D12Resource *res);

/* [H4 CRASH 2026-10-02] D3D12 CALL WATCH. Record a non-per-draw D3D12 call
 * (object create / release) on ENTRY; call d3d12_api_done() when it returns.
 * The ring plus the still-set in-flight tag are printed by Backend_DumpCrashDiag,
 * so a fault inside the runtime names the call that was running instead of
 * requiring a disassembly of D3D12Core. Per-draw traffic is NOT marked here --
 * DRAW WATCH already covers it. See the long comment in d3d12_backend.c. */
void  d3d12_api_mark(const char *tag);
void  d3d12_api_done(void);
/* Ring-only variant: records the event without claiming a call is in flight.
 * Use at object create/release sites (many return paths). */
void  d3d12_api_note(const char *tag);

/* [PSO CRASH CRUMB 2026-09-29] Record the pipeline being built (site + shader
 * bytecode size/hash) so an SEH crash inside the runtime's DXBC->DXIL converter
 * (dxilconv.dll) is attributed in crash.log (pso_in_flight). Clear afterwards. */
void  d3d12_pso_crumb_set(const char *site, const void *bc, SIZE_T len);
void  d3d12_pso_crumb_clear(void);

/* [DXIL 2026-09-29] Shader-set selector. 1 (default) = the SM 6.0 DXIL builds
 * (g_<name>_60, compile_shaders.bat) so the runtime never converts DXBC in
 * dxilconv.dll; 0 = the SM 5.0 DXBC builds (g_<name>_50). TD5RE_SHADER_DXIL.
 * Global on purpose: a PSO must not mix DXBC and DXIL stages. */
int   d3d12_shader_dxil(void);
#define SH_BC(n)  (d3d12_shader_dxil() ? (const void *)g_##n##_60 : (const void *)g_##n##_50)
#define SH_LEN(n) (d3d12_shader_dxil() ? (SIZE_T)sizeof(g_##n##_60) : (SIZE_T)sizeof(g_##n##_50))

/* [round UA] PSO / RT state-object compile timing, summed into the
 * Backend_GpuStatsDump report (graphics, compute and state objects). */
void Backend_NotePsoCompile(double ms, int midframe);

#endif /* D3D12_BACKEND_PRIV_H */
