/**
 * d3d12_dxr.c -- DirectX Raytracing (DXR) module for the ray-traced lighting
 * stack (LIGHTING QUALITY: HIGH). Wrapper-internal; talks to the D3D12 backend
 * only through d3d12_backend_priv.h (no shared globals). See RT_LIGHTING_PLAN.md.
 *
 * PHASE 0 SCOPE: acquire the DXR pipeline end to end and prove it runs --
 *   - a DXIL state object built from the single lib_6_3 blob (rgen_smoke),
 *   - a frozen global root signature (b0 CBV + u0 UAV table + static sampler),
 *   - a shader binding table (one raygen record, 32-byte identifier),
 *   - an owned shader-visible CBV/SRV/UAV heap,
 *   - a swapchain-sized UAV output texture,
 *   - DispatchRays writing a UV gradient, blitted over the backbuffer.
 * Everything is lazily created on first use and torn down in d3d12_dxr_shutdown.
 *
 * Later phases grow the state object (hit groups, miss/refl/shadow raygens),
 * the heap (bindless textures), and add BLAS/TLAS + G-buffer inputs. The SBT
 * layout, root signatures, and struct layouts are FROZEN in the plan -- follow
 * them; do not redesign.
 */

#define COBJMACROS
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#include "wrapper.h"
#include <d3d12.h>
#include "d3d12_backend_priv.h"
#include "shaders/rt_pipeline_bytes.h"   /* const unsigned char g_rt_pipeline[] */
#include "shaders/ps_shadow_rt_bytes_50.h"  /* MULT sun-shadow composite (this TU only) */
#include "shaders/ps_shadow_rt_bytes_60.h"
#include "shaders/cs_shadow_atrous_bytes_50.h" /* edge-aware à-trous denoise, R32F (shadow/GI) */
#include "shaders/cs_shadow_atrous_bytes_60.h"
#include "shaders/cs_color_atrous_bytes_50.h"  /* edge-aware à-trous denoise, RGBA16F (light/refl) */
#include "shaders/cs_color_atrous_bytes_60.h"
#include "shaders/cs_rt_upsample_bytes_50.h"       /* [round UA] half-res -> full-res, R32F */
#include "shaders/cs_rt_upsample_bytes_60.h"
#include "shaders/cs_rt_upsample_color_bytes_50.h" /* [round UA] half-res -> full-res, RGBA16F */
#include "shaders/cs_rt_upsample_color_bytes_60.h"
#include "shaders/ps_light_rt_bytes_50.h"   /* additive light composite  (this TU only) */
#include "shaders/ps_light_rt_bytes_60.h"
#include "shaders/ps_ssr_rt_bytes_50.h"     /* reflection composite      (this TU only) */
#include "shaders/ps_ssr_rt_bytes_60.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- diagnostics ------------------------------------------------------------
 * WRAPPER_LOG is invisible in the standalone port (no wrapper DLL log sink), so
 * DXR bring-up mirrors the backend and flushes to log/d3d12_init.log. */
static void dxr_log(const char *fmt, ...)
{
    FILE *f = fopen("log/d3d12_init.log", "a");
    if (f) { va_list ap; va_start(ap, fmt); fputs("[dxr] ", f); vfprintf(f, fmt, ap); va_end(ap); fputc('\n', f); fflush(f); fclose(f); }
}

/* ---- module state ---------------------------------------------------------- */

/* Shader-visible heap slots (fixed):
 *   0 = output UAV (u0)      1 = TLAS SRV (t0)      2 = blit SRV
 *   3 = VB pool SRV (t, P3)  4 = IB pool SRV (t, P3)  [16..] bindless (P3) */
/* Heap: UAV range u0-u2 (slots 0..2) + SRV range t0-t2 (slots 3..5) form the
 * global RS descriptor table; blit/composite SRVs live past it. */
#define DXR_HEAP_SLOTS        4096
#define DXR_SLOT_OUTPUT_UAV   0   /* u0 debug/smoke   */
#define DXR_SLOT_SUNVIS_UAV   1   /* u1 sun shade     */
#define DXR_SLOT_LIGHTCOL_UAV 2   /* u2 light color   */
#define DXR_SLOT_TLAS_SRV     3   /* t0 TLAS          */
#define DXR_SLOT_DEPTH_SRV    4   /* t1 depth R32F    */
#define DXR_SLOT_GBUF_SRV     5   /* t2 gbuffer       */
#define DXR_SLOT_BLIT_SRV     6   /* debug output blit */
#define DXR_SLOT_SUNVIS_SRV   7   /* shadow composite  */
#define DXR_SLOT_LIGHTCOL_SRV 8   /* light composite   */
#define DXR_SLOT_REFLCOL_UAV  9   /* u3 reflection color */
#define DXR_SLOT_VB_SRV       10  /* t3 vertex pool    */
#define DXR_SLOT_IB_SRV       11  /* t4 index pool     */
#define DXR_SLOT_GEO_SRV      12  /* t5 GeoRecord      */
#define DXR_SLOT_REFLCOL_SRV  13  /* reflection composite */
#define DXR_SLOT_GI_UAV       14  /* [P4] u4 sky-visibility GI mask (R32F) */
#define DXR_SLOT_GI_SRV       15  /* [P4] GI composite */
#define DXR_SLOT_TABLE_BASE   0   /* table 0 gpu handle = slot 0 */
/* P3 bindless per-page textures: heap slots [16 .. 16+DXR_BINDLESS_MAX) hold one
 * SRV per texture page (indexed by page id = GeoRecord.texture_index). A 1x1
 * magenta fallback fills every slot at init so any unregistered index samples
 * safely (no device removal); registration overwrites a slot with the real page
 * texture. Page ids are < MAT_PAGE_MAX (1024). Unbounded SRV range t0,space1. */
#define DXR_BINDLESS_BASE     16
#define DXR_BINDLESS_MAX      1024
/* à-trous denoise ping-pong scratch (past the bindless range 16..1039). */
#define DXR_SLOT_SUNVIS2_UAV   1040
#define DXR_SLOT_SUNVIS2_SRV   1041
#define DXR_SLOT_GI2_UAV       1042
#define DXR_SLOT_GI2_SRV       1043
#define DXR_SLOT_LIGHTCOL2_UAV 1044
#define DXR_SLOT_LIGHTCOL2_SRV 1045
#define DXR_SLOT_REFLCOL2_UAV  1046
#define DXR_SLOT_REFLCOL2_SRV  1047

#define DXR_SHADER_ID_SIZE   D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES   /* 32       */
#define DXR_REGION_ALIGN     D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT /* 64  */

/* SBT layout (plan sec.4): [raygen | miss | hitgroup]. Each REGION start is
 * 64-aligned. The single RayGenerationShaderRecord passed to DispatchRays must
 * ALSO be 64-aligned, so raygen records are strided by 64 (miss/hitgroup records
 * use the 32-byte record stride within their tables). Raygen slots: [0]=smoke,
 * [1]=debug (reserved [2]=shadow, [3]=refl). Miss: [0]=miss_shadow, [1]=miss_refl.
 * Hitgroup: [0]="hg". */
#define DXR_RAYGEN_SMOKE      0
#define DXR_RAYGEN_DEBUG      1
#define DXR_RAYGEN_SHADOW     2
#define DXR_RAYGEN_LIGHT      3
#define DXR_RAYGEN_REFL       4
#define DXR_RAYGEN_AO         5   /* [P4] sky-visibility GI */
#define DXR_RAYGEN_COUNT      6
#define DXR_MISS_SHADOW       0
#define DXR_MISS_REFL         1
#define DXR_MISS_COUNT        2
#define DXR_HITGROUP_COUNT    1

#define DXR_SBT_RAYGEN_STRIDE 64     /* each raygen record 64-aligned (dispatch req) */
#define DXR_SBT_RAYGEN_OFF    0
/* [GI HANG FIX 2026-08-02] There are 6 raygens (SMOKE,DEBUG,SHADOW,LIGHT,REFL,AO)
 * -> the raygen region is 6*64=384 bytes. The miss table MUST start after it.
 * It was 320 (stale "5 raygen slots"), which collided with the AO raygen slot
 * (5*64=320): miss_shadow overwrote rgen_ao's shader id, so DispatchRays(AO)
 * read a miss identifier as its raygen record and hung the GPU. GI never worked. */
#define DXR_SBT_MISS_OFF      384    /* 6 raygen slots * 64 = 384 (64-aligned)       */
#define DXR_SBT_HITGROUP_OFF  448    /* miss region (2*32=64) -> 384+64 = 448        */
#define DXR_SBT_BYTES         512    /* hitgroup (1*32) -> 480, rounded to 512       */

/* Max instances the TLAS is sized for. [RT2-P2] raised 128 -> 2048 for the
 * full-scene feed: a dense track (Moscow) has ~1600 MODELS.DAT scenery meshes +
 * billboards. TLAS build stays sub-ms at 2k (double-buffered, PREFER_FAST_BUILD).
 * Instance-desc + GeoRecord buffers scale with this but are tiny (64B / 16B). */
/* [RT WINDOW 2026-09-03] 2048 -> 4096. The game now feeds ONE merged BLAS per
 * MODELS.DAT display-list entry (all of an entry's scenery meshes as separate
 * geometry ranges of one BLAS) inside a span window around the player, so the
 * instance count is bounded by window entries + track chunks + actors, not by
 * the track's mesh total. The head-room is for split-screen (a window per pane). */
#define DXR_MAX_INSTANCES     4096
/* TDR guard: BLAS triangles built per frame during the warmup window. */
#define DXR_BLAS_TRIS_PER_FRAME 500000
/* [RT WARMUP 2026-08-08] Extra cap on BLAS COUNT per loading-screen warmup frame
 * (see g_dxr.blas_build_cap). Dense tracks are ~1600 small meshes well under the
 * tri budget; capping the count spreads them over ~6-7 fence-throttled frames so
 * no single warmup submit can approach the TDR watchdog on a slow GPU. */
#define DXR_WARMUP_MESHES_PER_FRAME 256
/* [RT2-P2] raised 512 -> 2048: one BLAS per scenery mesh + track chunks + actors.
 * [RT WINDOW 2026-09-03] 2048 -> 4096 (see DXR_MAX_INSTANCES). */
#define DXR_MAX_MESHES        4096
/* [RT WINDOW 2026-09-03] GeoRecord pool. One record per (mesh, range): a merged
 * entry BLAS carries one range per scenery mesh, so records are no longer 1:1
 * with mesh slots. InstanceID = the mesh's first record; the hit shaders index
 * g_geo[InstanceID() + GeometryIndex()]. 32k records * 16 B = 512 KB. */
#define DXR_GEO_MAX           32768
/* Free-list capacity for the VB / IB / GeoRecord range allocators. Ranges are
 * coalesced on free, so this is the number of HOLES, not allocations. */
#define DXR_FREE_MAX          4096
/* [RT2-P2] matid_flags bit: this range is alpha-tested cutout geometry -> build
 * its BLAS geometry NON-opaque so anyhit_cutout runs (mirror in td5_rt.c). */
#define DXR_MATID_CUTOUT      0x100u

typedef struct {
    ID3D12Resource *blas;          /* result buffer (owned)                     */
    D3D12_GPU_VIRTUAL_ADDRESS blas_va;
    ID3D12Resource *staging;       /* UPLOAD staging for VB+IB (retired after copy) */
    UINT   vb_offset, ib_offset;   /* byte offsets into the pools               */
    UINT   vb_bytes,  ib_bytes;    /* staging copy sizes                        */
    UINT   nverts, nidx;
    UINT   nranges;
    BackendRTRange *ranges;        /* nranges entries (malloc'd copy)           */
    UINT   geo_base;               /* first GeoRecord (nranges consecutive)      */
    UINT   tri_count;
    int    used;                   /* slot occupied                             */
    int    built;                  /* BLAS built (else pending)                 */
    int    needs_copy;             /* VB/IB not yet copied into the pools        */
    /* [round F FC item 3] pooled placement (0 = not pooled; else chunk index + 1) */
    int    blas_c1;  UINT blas_off, blas_size;   /* BLAS in the BLAS arena            */
    int    stage_c1; UINT stage_off;             /* VB+IB staging in the staging arena */
} DxrMesh;

typedef struct {
    ID3D12Device5              *device5;    /* cached from the backend (not owned) */
    ID3D12GraphicsCommandList4 *list4;      /* current frame list4 (not owned)     */

    int                         inited;     /* pipeline objects built              */
    int                         disabled;   /* TD5RE_RT_DISABLE latched            */

    ID3D12RootSignature        *global_rs;  /* b0 CBV + u0 table + static sampler  */
    ID3D12StateObject          *so;         /* raytracing pipeline state object    */
    ID3D12Resource             *sbt;        /* UPLOAD shader binding table         */
    D3D12_GPU_VIRTUAL_ADDRESS   sbt_va;

    ID3D12DescriptorHeap       *heap;       /* shader-visible CBV/SRV/UAV, owned    */
    UINT                        heap_inc;   /* descriptor increment                 */

    /* Blit (UAV -> backbuffer) -- dxr-owned so we never touch the backend heap. */
    ID3D12RootSignature        *blit_rs;
    ID3D12PipelineState        *blit_pso;         /* opaque (debug view)          */

    /* P2b: sun-shadow + dynamic-light masks (UAV write + SRV composite) + the
     * MULT/additive composite PSOs (share blit_rs). */
    ID3D12Resource             *sunvis;           /* R32_FLOAT                    */
    ID3D12Resource             *lightcol;         /* R16G16B16A16_FLOAT           */
    UINT                        mask_w, mask_h;
    D3D12_RESOURCE_STATES       sunvis_state, lightcol_state;
    ID3D12PipelineState        *shadow_pso;       /* ps_shadow_rt, MULT           */
    /* Edge-aware à-trous sun-shadow denoise (TD5RE_RT_DENOISE>0). COMPUTE pass:
     * root sig binds src mask SRV(t0) + depth/gbuf SRV(t1-t2) + dst mask UAV(u0) +
     * DenoiseCB(b0); cs_shadow_atrous PSO. Ping-pongs sunvis <-> sunvis2 (scratch
     * R32F). sunvis_final = buffer holding the denoised result this frame. */
    ID3D12RootSignature        *denoise_rs;
    ID3D12PipelineState        *denoise_pso;       /* cs_shadow_atrous  R32F  (shadow, GI) */
    ID3D12PipelineState        *denoise_color_pso; /* cs_color_atrous   RGBA16F (light, refl) */
    /* [round UA 2026-11-08] HALF-res tracing. res_shift[0] = shadow / GI /
     * dynamic light, res_shift[1] = reflection (0 = full, 1 = half), set by the
     * game every frame (Backend_RTSetResolution). The half-res mask is upsampled
     * back to full res (cs_rt_upsample) before the composite. */
    int                         res_shift[2];
    ID3D12PipelineState        *upsample_pso;       /* cs_rt_upsample  R32F            */
    ID3D12PipelineState        *upsample_color_pso; /* cs_rt_upsample  RGBA16F         */
    int                         upsample_failed;
    ID3D12Resource             *sunvis2;          /* R32_FLOAT à-trous ping-pong scratch */
    D3D12_RESOURCE_STATES       sunvis2_state;
    ID3D12Resource             *sunvis_final;     /* sunvis or sunvis2 (denoised)  */
    ID3D12Resource             *gi2, *lightcol2, *reflcol2;   /* à-trous scratch partners */
    D3D12_RESOURCE_STATES       gi2_state, lightcol2_state, reflcol2_state;
    ID3D12PipelineState        *light_pso;        /* ps_light_rt, additive        */
    /* [P4] sky-visibility GI mask: rgen_ao writes the FINAL multiplier
     * lerp(floor,1,gi), composited MULT via the shared shadow_pso. */
    ID3D12Resource             *gi;               /* R32_FLOAT                    */
    D3D12_RESOURCE_STATES       gi_state;

    /* P3 reflections: reflcol mask, composite PSO, GeoRecord (UPLOAD, mesh-indexed)
     * + VB/IB/GeoRecord SRVs (created once the pools exist). */
    ID3D12Resource             *reflcol;          /* R16G16B16A16_FLOAT rgb + weight */
    D3D12_RESOURCE_STATES       reflcol_state;
    ID3D12PipelineState        *refl_pso;         /* ps_ssr_rt, SRCALPHA_INVSRC   */
    ID3D12Resource             *geo_buf;          /* UPLOAD, GeoRecord[DXR_MAX_MESHES] */
    void                       *geo_mapped;
    int                         p3_srvs_ready;    /* vb/ib/geo SRVs created        */

    /* P3 bindless textures: 1x1 magenta fallback + per-page real-texture SRVs. */
    ID3D12Resource             *tex_fallback;     /* 1x1 magenta (owned)          */
    int                         bindless_ready;   /* fallback SRVs filled          */
    const void                 *bindless_res[DXR_BINDLESS_MAX]; /* last resource per slot (dedup) */

    /* Output UAV texture (swapchain-sized). */
    ID3D12Resource             *output;
    UINT                        out_w, out_h;
    D3D12_RESOURCE_STATES       out_state;

    int                         smoke;      /* TD5RE_RT_SMOKE latched (-1 = unread) */
    int                         debugview;  /* TD5RE_RT_DEBUGVIEW latched (-1)      */

    /* ---- Phase 1: acceleration structures ---- */
    unsigned                    generation; /* bumped on device recreation         */

    /* Pooled VB/IB (DEFAULT ByteAddressBuffers; grown geometrically). */
    ID3D12Resource             *vb_pool, *ib_pool;
    UINT                        vb_cap, ib_cap;    /* bytes                        */
    UINT                        vb_used, ib_used;  /* live payload bytes (stats)   */
    D3D12_RESOURCE_STATES       vb_state, ib_state;
    /* [RT WINDOW 2026-09-03] Range allocators over the pools + the GeoRecord
     * table. The pools used to be a bump allocator that only rewound when EVERY
     * mesh was gone; a scene that streams meshes in and out as the player
     * advances would have exhausted 128 MB within a lap. */
    struct DxrRangeAlloc {
        struct { UINT off, size; } r[DXR_FREE_MAX];   /* sorted free holes  */
        UINT n;                                        /* live holes         */
        UINT cap;                                      /* total capacity     */
    } vb_alloc, ib_alloc, geo_alloc;

    /* Shared growable BLAS scratch. */
    ID3D12Resource             *blas_scratch;
    UINT64                      blas_scratch_cap;

    /* [RT WARMUP 2026-08-08] Extra per-call cap on the NUMBER of BLASes built in
     * one dxr_build_pending call (0 = unlimited = race behavior, tri-budget only).
     * The loading-screen warmup sets this so a dense track's whole scenery set
     * (Moscow ~1600 meshes, well under the 500k-tri/frame budget) is spread over
     * several fence-throttled frames instead of one big submit -- keeps each
     * warmup frame trivially under the TDR watchdog even on a slow GPU. */
    UINT                        blas_build_cap;

    /* Mesh registry (handle = index+1). */
    DxrMesh                     meshes[DXR_MAX_MESHES];

    /* TLAS (double-buffered result + per-frame instance-desc upload + scratch). */
    ID3D12Resource             *tlas[2];
    UINT64                      tlas_cap;          /* result bytes per buffer      */
    ID3D12Resource             *tlas_scratch;
    UINT64                      tlas_scratch_cap;
    ID3D12Resource             *inst_upload[2];    /* D3D12_RAYTRACING_INSTANCE_DESC[] */
    int                         tlas_parity;       /* 0/1                          */
    int                         tlas_valid;        /* a TLAS has been built         */

    /* Scene assembly (Backend_RTSceneBegin..End). */
    D3D12_RAYTRACING_INSTANCE_DESC *scene_inst;    /* points into inst_upload[cur] */
    UINT                        scene_count;
    int                         scene_open;

    /* Per-frame view constants (mirror of rt_common.hlsli RTViewCB). */
    struct {
        float camPos[3];   float focal;
        float right[3];    float centerX;
        float up[3];       float centerY;
        float fwd[3];      float rayTMin;
        float sunDir[3];   float rayTMax;
        float paneOrigin[2];
        float paneSize[2];
    } view;
    int                         have_view;
} DxrState;

static DxrState g_dxr = { 0 };

static int dxr_ensure_init(void);   /* forward: used by the AS feed below */
static void dxr_prewarm_join(void); /* [round UA] forward: shutdown / device change */

/* ---- descriptor-handle helpers (aggregate-return -> explicit out-param) ----- */

/* [round F FC] ONE FIXED-TABLE COPY PER FRAME (the 2026-12-03 GPU hang). The fixed slots 0..15 of the shader-visible
 * heap (output/mask UAVs, TLAS t0, depth/G-buffer t1/t2, masks' SRVs, VB/IB/GeoRecord t3-t5) were ONE copy that the
 * CPU rewrote while recorded lists could still read it: the GPU reads a descriptor when it EXECUTES. Every TLAS build
 * rewrote slot 3 to its own buffer, so during the two-frame loading warmup frame A's second dispatch could traverse
 * the OTHER TLAS buffer, still holding the previous race's TLAS whose BLAS ranges the pool had given to new BLAS:
 * garbage traversal, a hang without a fault. Now (TD5RE_RT_TLAS_TABLE_PER_BUFFER=1, default) every write to a fixed
 * slot goes to a CPU-only staging heap, and every GPU handle to a fixed slot points into one of two shader-visible
 * copies, chosen by the frame serial's parity and refreshed from staging when the staging changed: a copy is only
 * rewritten by the frame that binds it, whose previous user (two frames back) has completed. 0 = the old single
 * table, with a dev log (TABLE HAZARD) when a TLAS / depth / G-buffer slot is rewritten while a frame that bound
 * the table is not finished. */
#define DXR_FIXED_SLOTS     16
#define DXR_TABLE_COPY_BASE 2048            /* copies at 2048 and 2064 (past the bindless + scratch slots) */
static ID3D12DescriptorHeap *s_fixed_staging;   /* CPU-only, DXR_FIXED_SLOTS descriptors */
static unsigned s_staging_ver = 1;              /* bumped by every staging write */
static unsigned s_copy_ver[2];                  /* staging version each copy holds */
static UINT64   s_copy_serial[2] = { ~(UINT64)0, ~(UINT64)0 };   /* frame that last refreshed each copy */
static UINT64   s_table_bind_serial = ~(UINT64)0;                 /* frame that last bound the table (mode 0) */
static unsigned s_table_hazards;

static int dxr_table_per_buffer(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_RT_TLAS_TABLE_PER_BUFFER");
        v = (e && e[0] == '0') ? 0 : 1;
    }
    return v;
}

static D3D12_CPU_DESCRIPTOR_HANDLE dxr_cpu(ID3D12DescriptorHeap *h, UINT idx)
{
    D3D12_CPU_DESCRIPTOR_HANDLE c;
    if (h == g_dxr.heap && idx < DXR_FIXED_SLOTS && dxr_table_per_buffer() && s_fixed_staging) {
        s_fixed_staging->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_fixed_staging, &c);
        c.ptr += (SIZE_T)idx * g_dxr.heap_inc;
        s_staging_ver++;
        return c;
    }
    h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &c);
    c.ptr += (SIZE_T)idx * g_dxr.heap_inc;
    return c;
}
static D3D12_GPU_DESCRIPTOR_HANDLE dxr_gpu(ID3D12DescriptorHeap *h, UINT idx)
{
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    h->lpVtbl->GetGPUDescriptorHandleForHeapStart(h, &g);
    if (h == g_dxr.heap && idx < DXR_FIXED_SLOTS) {
        if (dxr_table_per_buffer() && s_fixed_staging) {
            UINT64 serial = d3d12_priv_frame_serial();
            int sel = (int)(serial & 1u);
            UINT base = DXR_TABLE_COPY_BASE + (UINT)sel * DXR_FIXED_SLOTS;
            if (s_copy_ver[sel] != s_staging_ver) {
                D3D12_CPU_DESCRIPTOR_HANDLE dst, src;
                if (s_copy_serial[sel] != serial && s_copy_serial[sel] != ~(UINT64)0 && serial >= 2) {
                    /* guard: the copy's previous user (serial - 2) must have completed */
                    UINT64 next = 0, done = 0, f = d3d12_priv_serial_fence(serial - 2);
                    d3d12_priv_fence(&next, &done);
                    if (!(f && f <= done) && s_table_hazards++ < 8)
                        dxr_log("TABLE HAZARD: copy %d refreshed while frame %llu may still read it", sel,
                                (unsigned long long)(serial - 2));
                }
                h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &dst);
                dst.ptr += (SIZE_T)base * g_dxr.heap_inc;
                s_fixed_staging->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_fixed_staging, &src);
                ID3D12Device_CopyDescriptorsSimple((ID3D12Device *)g_dxr.device5, DXR_FIXED_SLOTS, dst, src,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                s_copy_ver[sel] = s_staging_ver;
                s_copy_serial[sel] = serial;
            }
            g.ptr += (UINT64)(base + idx) * g_dxr.heap_inc;
            return g;
        }
        s_table_bind_serial = d3d12_priv_frame_serial();   /* mode 0: the guard's reference */
    }
    g.ptr += (UINT64)idx * g_dxr.heap_inc;
    return g;
}

/* mode 0 guard: a per-frame slot (TLAS, depth, G-buffer) rewritten with NEW content while the frame that last bound
 * the single table has not completed. key = what the slot will point at. */
static void dxr_table_guard(UINT slot, UINT64 key)
{
    static UINT64 s_key[DXR_FIXED_SLOTS];
    UINT64 next = 0, done = 0, f;
    if (dxr_table_per_buffer() || slot >= DXR_FIXED_SLOTS) return;
    if (s_key[slot] == key) return;
    s_key[slot] = key;
    if (s_table_bind_serial == ~(UINT64)0) return;
    f = d3d12_priv_serial_fence(s_table_bind_serial);
    d3d12_priv_fence(&next, &done);
    if (!(f && f <= done) && s_table_hazards++ < 16)
        dxr_log("TABLE HAZARD: slot %u rewritten (key %llx) while frame %llu that bound the table is in flight",
                slot, (unsigned long long)key, (unsigned long long)s_table_bind_serial);
}

static void dxr_barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *res,
                        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b;
    if (before == after) return;
    ZeroMemory(&b, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
}
static void dxr_uav_barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *res)
{
    D3D12_RESOURCE_BARRIER b;
    ZeroMemory(&b, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
}

/* ---- capability ------------------------------------------------------------ */

void d3d12_dxr_on_device(ID3D12Device5 *dev5, ID3D12GraphicsCommandList4 *list4)
{
    /* Device (re)created: cached interfaces change; any previously built
     * pipeline objects belong to the old device and were already released by
     * d3d12_dxr_shutdown during teardown. Reset lazy-init. */
    dxr_prewarm_join();   /* [round UA] never swap the device under the compile thread */
    g_dxr.device5 = dev5;
    g_dxr.list4   = list4;
    g_dxr.inited  = 0;
    if (g_dxr.smoke == 0) g_dxr.smoke = -1;   /* re-read env after a fresh device */
    dxr_log("on_device dev5=%p list4=%p", (void *)dev5, (void *)list4);
}

int d3d12_dxr_available(void)
{
    if (g_dxr.disabled) return 0;
    return g_dxr.device5 != NULL;
}

int d3d12_dxr_smoke_enabled(void)
{
    if (g_dxr.smoke < 0) {
        const char *e = getenv("TD5RE_RT_SMOKE");
        g_dxr.smoke = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return g_dxr.smoke;
}

/* ---- pipeline construction (lazy) ------------------------------------------ */

static int dxr_create_global_rs(void)
{
    D3D12_DESCRIPTOR_RANGE ranges[5];
    D3D12_DESCRIPTOR_RANGE bindless_range;
    D3D12_ROOT_PARAMETER params[7];
    D3D12_STATIC_SAMPLER_DESC samp;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    ID3D10Blob *sig = NULL, *err = NULL;
    HRESULT hr;

    /* Fixed descriptor table 0 (heap-slot offsets): UAV u0-u2 @0, SRV t0-t2 @3
     * (TLAS/depth/gbuffer), UAV u3 @9 (reflcol), SRV t3-t5 @10 (VB/IB/GeoRecord). */
    ZeroMemory(ranges, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[0].NumDescriptors = 3; ranges[0].BaseShaderRegister = 0;   /* u0-u2 */
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[1].NumDescriptors = 3; ranges[1].BaseShaderRegister = 0;   /* t0-t2 */
    ranges[1].OffsetInDescriptorsFromTableStart = 3;
    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[2].NumDescriptors = 1; ranges[2].BaseShaderRegister = 3;   /* u3 reflcol */
    ranges[2].OffsetInDescriptorsFromTableStart = DXR_SLOT_REFLCOL_UAV;
    ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[3].NumDescriptors = 3; ranges[3].BaseShaderRegister = 3;   /* t3-t5 VB/IB/Geo */
    ranges[3].OffsetInDescriptorsFromTableStart = DXR_SLOT_VB_SRV;
    ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[4].NumDescriptors = 1; ranges[4].BaseShaderRegister = 4;   /* [P4] u4 GI mask */
    ranges[4].OffsetInDescriptorsFromTableStart = DXR_SLOT_GI_UAV;

    ZeroMemory(params, sizeof(params));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b0 debug view   */
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b1 ShadowCB     */
    params[1].Descriptor.ShaderRegister = 1;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b2 LightCB      */
    params[2].Descriptor.ShaderRegister = 2;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b3 SSRCB        */
    params[3].Descriptor.ShaderRegister = 3;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable.NumDescriptorRanges = 5;
    params[4].DescriptorTable.pDescriptorRanges = ranges;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    /* [P3] bindless per-page textures: a SEPARATE root table (param 5) holding one
     * unbounded SRV range (t0, space1) based at heap slot DXR_BINDLESS_BASE. Kept
     * distinct from the fixed table above so the working 2b shadow/light ranges are
     * untouched. chit_refl is the only shader that references it. */
    ZeroMemory(&bindless_range, sizeof(bindless_range));
    bindless_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    bindless_range.NumDescriptors = (UINT)-1;              /* unbounded            */
    bindless_range.BaseShaderRegister = 0;                 /* t0                   */
    bindless_range.RegisterSpace = 1;                      /* space1               */
    bindless_range.OffsetInDescriptorsFromTableStart = 0;  /* table base = slot 16 */
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[5].DescriptorTable.NumDescriptorRanges = 1;
    params[5].DescriptorTable.pDescriptorRanges = &bindless_range;
    params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    /* [round UA] b4 RTScaleCB: 4 root constants, rs_shift = trace resolution. */
    params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[6].Constants.ShaderRegister = 4;
    params[6].Constants.RegisterSpace  = 0;
    params[6].Constants.Num32BitValues = 4;
    params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    ZeroMemory(&samp, sizeof(samp));
    samp.Filter   = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    ZeroMemory(&rsd, sizeof(rsd));
    rsd.NumParameters = 7; rsd.pParameters = params;
    rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &samp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;   /* DXR global RS: no DENY flags */

    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        dxr_log("global rootsig serialize 0x%08lX: %s", hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no blob)");
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    hr = ID3D12Device_CreateRootSignature((ID3D12Device *)g_dxr.device5, 0,
            ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
            &IID_ID3D12RootSignature, (void **)&g_dxr.global_rs);
    ID3D10Blob_Release(sig);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) { dxr_log("global rootsig create 0x%08lX", hr); return 0; }
    return 1;
}

static int dxr_create_state_object(void)
{
    D3D12_DXIL_LIBRARY_DESC lib;
    D3D12_EXPORT_DESC        exports[10];
    D3D12_HIT_GROUP_DESC     hg;
    D3D12_RAYTRACING_SHADER_CONFIG   shcfg;
    D3D12_RAYTRACING_PIPELINE_CONFIG pcfg;
    D3D12_GLOBAL_ROOT_SIGNATURE      grs;
    D3D12_STATE_SUBOBJECT so[5];
    D3D12_STATE_OBJECT_DESC sod;
    HRESULT hr;

    ZeroMemory(exports, sizeof(exports));
    exports[0].Name = L"rgen_smoke";
    exports[1].Name = L"rgen_debug";
    exports[2].Name = L"chit_refl";
    exports[3].Name = L"miss_shadow";
    exports[4].Name = L"miss_refl";
    exports[5].Name = L"rgen_shadow";
    exports[6].Name = L"rgen_light";
    exports[7].Name = L"rgen_refl";
    exports[8].Name = L"anyhit_cutout";
    exports[9].Name = L"rgen_ao";   /* [P4] sky-visibility GI */
    ZeroMemory(&lib, sizeof(lib));
    lib.DXILLibrary.pShaderBytecode = g_rt_pipeline;
    lib.DXILLibrary.BytecodeLength  = sizeof(g_rt_pipeline);
    lib.NumExports = 10; lib.pExports = exports;

    /* One hit group "hg" (plan sec.4): closest-hit chit_refl + [RT2-P2]
     * anyhit_cutout (alpha-tests cutout billboards/foliage; a no-op on OPAQUE
     * geometry, which never invokes anyhit). */
    ZeroMemory(&hg, sizeof(hg));
    hg.HitGroupExport = L"hg";
    hg.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hg.ClosestHitShaderImport = L"chit_refl";
    hg.AnyHitShaderImport = L"anyhit_cutout";

    shcfg.MaxPayloadSizeInBytes   = 32;   /* frozen (plan sec.4) */
    shcfg.MaxAttributeSizeInBytes = 8;
    pcfg.MaxTraceRecursionDepth   = 2;    /* rgen_refl -> chit_refl -> sun shadow ray (P3) */
    grs.pGlobalRootSignature      = g_dxr.global_rs;

    ZeroMemory(so, sizeof(so));
    so[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;              so[0].pDesc = &lib;
    so[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;                 so[1].pDesc = &hg;
    so[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;  so[2].pDesc = &shcfg;
    so[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;so[3].pDesc = &pcfg;
    so[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;     so[4].pDesc = &grs;

    ZeroMemory(&sod, sizeof(sod));
    sod.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    sod.NumSubobjects = 5; sod.pSubobjects = so;

    d3d12_pso_crumb_set("dxr_state_object", g_rt_pipeline, sizeof(g_rt_pipeline));
    { LARGE_INTEGER t0, t1, fq; double ms;   /* [round UA] RT pipeline compile cost */
      QueryPerformanceCounter(&t0);
      hr = ID3D12Device5_CreateStateObject(g_dxr.device5, &sod, &IID_ID3D12StateObject, (void **)&g_dxr.so);
      QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
      ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
      Backend_NotePsoCompile(ms, 0);
      dxr_log("CreateStateObject %.1f ms (DXIL lib %u bytes)", ms, (unsigned)sizeof(g_rt_pipeline)); }
    d3d12_pso_crumb_clear();
    if (FAILED(hr)) { dxr_log("CreateStateObject 0x%08lX", hr); return 0; }
    return 1;
}

static int dxr_sbt_put(void *base, ID3D12StateObjectProperties *props,
                       UINT off, const wchar_t *name)
{
    const void *id = ID3D12StateObjectProperties_GetShaderIdentifier(props, name);
    if (!id) { dxr_log("GetShaderIdentifier NULL for a record"); return 0; }
    memcpy((unsigned char *)base + off, id, DXR_SHADER_ID_SIZE);
    return 1;
}

static int dxr_create_sbt(void)
{
    ID3D12StateObjectProperties *props = NULL;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC   bd;
    void  *mapped = NULL;
    int ok = 1;
    HRESULT hr;

    hr = ID3D12StateObject_QueryInterface(g_dxr.so, &IID_ID3D12StateObjectProperties, (void **)&props);
    if (FAILED(hr) || !props) { dxr_log("QI StateObjectProperties 0x%08lX", hr); return 0; }

    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = DXR_SBT_BYTES; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&g_dxr.sbt);
    if (FAILED(hr)) { dxr_log("SBT CreateCommittedResource 0x%08lX", hr); ID3D12StateObjectProperties_Release(props); return 0; }
    { D3D12_RANGE r; r.Begin = 0; r.End = 0; ID3D12Resource_Map(g_dxr.sbt, 0, &r, &mapped); }
    if (mapped) {
        memset(mapped, 0, DXR_SBT_BYTES);
        /* Raygen region: 64-strided so each record's StartAddress is 64-aligned. */
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_SMOKE  * DXR_SBT_RAYGEN_STRIDE, L"rgen_smoke");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_DEBUG  * DXR_SBT_RAYGEN_STRIDE, L"rgen_debug");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_SHADOW * DXR_SBT_RAYGEN_STRIDE, L"rgen_shadow");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_LIGHT  * DXR_SBT_RAYGEN_STRIDE, L"rgen_light");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_REFL   * DXR_SBT_RAYGEN_STRIDE, L"rgen_refl");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_RAYGEN_OFF + (UINT)DXR_RAYGEN_AO     * DXR_SBT_RAYGEN_STRIDE, L"rgen_ao");
        /* Miss region: [0]=miss_shadow, [1]=miss_refl. */
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_MISS_OFF + 0 * DXR_SHADER_ID_SIZE, L"miss_shadow");
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_MISS_OFF + 1 * DXR_SHADER_ID_SIZE, L"miss_refl");
        /* Hitgroup region: [0]="hg". */
        ok &= dxr_sbt_put(mapped, props, DXR_SBT_HITGROUP_OFF, L"hg");
        { D3D12_RANGE wr; wr.Begin = 0; wr.End = DXR_SBT_BYTES; ID3D12Resource_Unmap(g_dxr.sbt, 0, &wr); }
    } else ok = 0;
    g_dxr.sbt_va = ID3D12Resource_GetGPUVirtualAddress(g_dxr.sbt);
    ID3D12StateObjectProperties_Release(props);
    return ok;
}

static int dxr_create_heap(void)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = DXR_HEAP_SLOTS;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap((ID3D12Device *)g_dxr.device5, &hd,
            &IID_ID3D12DescriptorHeap, (void **)&g_dxr.heap))) { dxr_log("CreateDescriptorHeap FAILED"); return 0; }
    g_dxr.heap_inc = ID3D12Device_GetDescriptorHandleIncrementSize((ID3D12Device *)g_dxr.device5,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    {   /* [round F FC] CPU-only staging for the fixed slots (per-frame table copies) */
        D3D12_DESCRIPTOR_HEAP_DESC sd;
        ZeroMemory(&sd, sizeof(sd));
        sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        sd.NumDescriptors = DXR_FIXED_SLOTS;
        sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(ID3D12Device_CreateDescriptorHeap((ID3D12Device *)g_dxr.device5, &sd,
                &IID_ID3D12DescriptorHeap, (void **)&s_fixed_staging))) {
            s_fixed_staging = NULL;
            dxr_log("fixed-slot staging heap FAILED: single table (TD5RE_RT_TLAS_TABLE_PER_BUFFER ignored)");
        }
        s_copy_ver[0] = s_copy_ver[1] = 0; s_staging_ver = 1;
        s_copy_serial[0] = s_copy_serial[1] = ~(UINT64)0;
        dxr_log("fixed descriptor table: %s (TD5RE_RT_TLAS_TABLE_PER_BUFFER)",
                (dxr_table_per_buffer() && s_fixed_staging) ? "one copy per frame" : "single copy (old)");
    }
    return 1;
}

/* P3 bindless: create the 1x1 fallback texture and point EVERY bindless slot
 * [16..16+MAX) at it, so an unregistered texture_index (or a retired page) is
 * always a valid SRV -- sampling it is safe (no device removal), a benign flat
 * colour in a reflection. Registration later overwrites individual slots with the
 * real page textures. Created directly in the combined PIXEL|NON_PIXEL shader-
 * resource state (RT DispatchRays is a compute read) with undefined contents --
 * safe to sample; a real magenta upload is Step 2's registration machinery. */
static int dxr_fill_bindless_fallback(void)
{
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC td;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    UINT i;
    const D3D12_RESOURCE_STATES rd =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    if (!g_dxr.tex_fallback) {
        ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        ZeroMemory(&td, sizeof(td));
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 1; td.Height = 1; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp,
                D3D12_HEAP_FLAG_NONE, &td, rd, NULL,
                &IID_ID3D12Resource, (void **)&g_dxr.tex_fallback))) {
            dxr_log("bindless fallback tex FAILED"); return 0;
        }
    }
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    for (i = 0; i < DXR_BINDLESS_MAX; i++) {
        h = dxr_cpu(g_dxr.heap, DXR_BINDLESS_BASE + i);
        ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.tex_fallback, &srvd, h);
        g_dxr.bindless_res[i] = g_dxr.tex_fallback;
    }
    g_dxr.bindless_ready = 1;
    return 1;
}

/* [P3] Register a page's real texture into the bindless heap at slot
 * BINDLESS_BASE+index (index = game page id). Overwrites the fallback for that
 * slot; deduped on the resource pointer so re-binding the same page each frame is
 * a cheap no-op. `res` must already be in a shader-readable state (the backend
 * transitions it to PIXEL|NON_PIXEL before calling). Safe if RT isn't inited yet
 * (skips). */
void d3d12_dxr_register_texture(unsigned index, ID3D12Resource *res, DXGI_FORMAT fmt)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    if (!g_dxr.bindless_ready || !g_dxr.device5 || !res) return;
    if (index == 0u || index >= DXR_BINDLESS_MAX) return;   /* 0 = "no texture" */
    if (g_dxr.bindless_res[index] == (const void *)res) return;   /* dedup */
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = fmt; srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, res, &srvd,
        dxr_cpu(g_dxr.heap, DXR_BINDLESS_BASE + index));
    g_dxr.bindless_res[index] = (const void *)res;
    d3d12_api_note("bindless_register");   /* [H4 CRASH] object-lifetime breadcrumb */
    { static int n = 0; if (n < 8) { n++; dxr_log("bindless register page %u (res %p)", index, (void *)res); } }
}

/* [TDR FIX 2026-09-07] Drop every bindless slot that describes `res`, restoring
 * the 1x1 fallback SRV, and clear the dedup cache entry.
 *
 * MUST be called before a texture resource is released. Without it the heap slot
 * kept an SRV for freed memory and chit_refl sampled it on every RT pass -- and
 * because the dedup above compares a RAW POINTER, a new texture allocated at the
 * recycled address matched the dead entry and returned early, so the slot was
 * never repaired. That is an unrecoverable device removal (DXGI_ERROR_DEVICE_
 * REMOVED at Present, then DRIVER_INTERNAL_ERROR on every recreate attempt).
 *
 * Writing the fallback here is safe with frames in flight: tex_fallback outlives
 * every frame (released only in shutdown), so a command list still executing sees
 * either the old valid SRV or the fallback, never freed memory. */
void d3d12_dxr_unregister_texture(ID3D12Resource *res)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    unsigned i;
    if (!res) return;
    d3d12_api_note("bindless_unregister");   /* [H4 CRASH] object-lifetime breadcrumb */
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    for (i = 0; i < DXR_BINDLESS_MAX; i++) {
        if (g_dxr.bindless_res[i] != (const void *)res) continue;
        /* Repoint the slot at the fallback when the heap is live; either way the
         * dedup cache must forget this address so the next page id re-registers. */
        if (g_dxr.bindless_ready && g_dxr.device5 && g_dxr.tex_fallback) {
            ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5,
                g_dxr.tex_fallback, &srvd, dxr_cpu(g_dxr.heap, DXR_BINDLESS_BASE + i));
            g_dxr.bindless_res[i] = g_dxr.tex_fallback;
        } else {
            g_dxr.bindless_res[i] = NULL;
        }
    }
}

static int dxr_create_blit(void)
{
    D3D12_DESCRIPTOR_RANGE srv_range;
    D3D12_ROOT_PARAMETER param;
    D3D12_STATIC_SAMPLER_DESC samp;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    ID3D10Blob *sig = NULL, *err = NULL;
    const void *vs = NULL, *ps = NULL; SIZE_T vs_len = 0, ps_len = 0;
    HRESULT hr;

    ZeroMemory(&srv_range, sizeof(srv_range));
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1; srv_range.BaseShaderRegister = 0;   /* t0 */
    srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    ZeroMemory(&param, sizeof(param));
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = 1;
    param.DescriptorTable.pDescriptorRanges = &srv_range;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    ZeroMemory(&samp, sizeof(samp));
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0; samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    ZeroMemory(&rsd, sizeof(rsd));
    rsd.NumParameters = 1; rsd.pParameters = &param;
    rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &samp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;

    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        dxr_log("blit rootsig serialize 0x%08lX: %s", hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no blob)");
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    hr = ID3D12Device_CreateRootSignature((ID3D12Device *)g_dxr.device5, 0,
            ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
            &IID_ID3D12RootSignature, (void **)&g_dxr.blit_rs);
    ID3D10Blob_Release(sig);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) { dxr_log("blit rootsig create 0x%08lX", hr); return 0; }

    d3d12_priv_fullscreen_shaders(&vs, &vs_len, &ps, &ps_len);
    if (!vs || !ps) { dxr_log("blit shaders unavailable"); return 0; }
    ZeroMemory(&pd, sizeof(pd));
    pd.pRootSignature = g_dxr.blit_rs;
    pd.VS.pShaderBytecode = vs; pd.VS.BytecodeLength = vs_len;
    pd.PS.pShaderBytecode = ps; pd.PS.BytecodeLength = ps_len;
    /* Alpha-blend the blit so the debug view (raygen writes alpha 0.65 on hit,
     * 0 on miss) overlays the RT geometry on the raster scene. For the smoke
     * test the output alpha is 1.0 -> fully opaque, so this is harmless there. */
    pd.BlendState.RenderTarget[0].BlendEnable    = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pd.SampleDesc.Count = 1;
    d3d12_pso_crumb_set("dxr_blit_ps", pd.PS.pShaderBytecode, pd.PS.BytecodeLength);
    hr = ID3D12Device_CreateGraphicsPipelineState((ID3D12Device *)g_dxr.device5, &pd,
            &IID_ID3D12PipelineState, (void **)&g_dxr.blit_pso);
    d3d12_pso_crumb_clear();
    if (FAILED(hr)) { dxr_log("blit PSO FAILED"); return 0; }
    return 1;
}

/* (Re)create the output UAV texture + its UAV/SRV descriptors at w x h. */
static int dxr_ensure_output(int w, int h)
{
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC   rd;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    D3D12_SHADER_RESOURCE_VIEW_DESC  srv;
    HRESULT hr;
    if (g_dxr.output && g_dxr.out_w == (UINT)w && g_dxr.out_h == (UINT)h) return 1;
    if (g_dxr.output) { d3d12_priv_retire(g_dxr.output); g_dxr.output = NULL; }

    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&rd, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = (UINT64)w; rd.Height = (UINT)h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   /* typed-UAV safe (unlike BGRA8)    */
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&g_dxr.output);
    if (FAILED(hr)) { dxr_log("output tex create 0x%08lX (%dx%d)", hr, w, h); return 0; }
    g_dxr.out_w = (UINT)w; g_dxr.out_h = (UINT)h;
    g_dxr.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    ZeroMemory(&uav, sizeof(uav));
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.output, NULL, &uav,
            dxr_cpu(g_dxr.heap, DXR_SLOT_OUTPUT_UAV));

    ZeroMemory(&srv, sizeof(srv));
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.output, &srv,
            dxr_cpu(g_dxr.heap, DXR_SLOT_BLIT_SRV));
    return 1;
}

/* ---- Phase 1: acceleration structures ------------------------------------- */

#define DXR_VB_POOL_BYTES (128u * 1024u * 1024u)
#define DXR_IB_POOL_BYTES ( 48u * 1024u * 1024u)

static ID3D12Resource *dxr_default_buffer(UINT64 size, D3D12_RESOURCE_STATES state,
                                          D3D12_RESOURCE_FLAGS flags)
{
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC   bd;
    ID3D12Resource *res = NULL;
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = flags;
    if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp,
            D3D12_HEAP_FLAG_NONE, &bd, state, NULL, &IID_ID3D12Resource, (void **)&res)))
        return NULL;
    return res;
}

/* Write a null TLAS SRV into a heap slot (keeps the shared descriptor table
 * valid before any TLAS exists, e.g. the smoke path which never reads it). */
static void dxr_write_null_tlas_srv(UINT slot)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    ZeroMemory(&srv, sizeof(srv));
    srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.RaytracingAccelerationStructure.Location = 0;   /* null AS */
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, NULL, &srv, dxr_cpu(g_dxr.heap, slot));
}

static void dxr_refresh_tlas_srv(ID3D12Resource *tlas)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    ZeroMemory(&srv, sizeof(srv));
    srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.RaytracingAccelerationStructure.Location = ID3D12Resource_GetGPUVirtualAddress(tlas);
    dxr_table_guard(DXR_SLOT_TLAS_SRV, (UINT64)srv.RaytracingAccelerationStructure.Location);
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, NULL, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_TLAS_SRV));
}

/* ---- [RT WINDOW 2026-09-03] first-fit range allocator ----------------------
 * Sorted free-hole list with coalescing on free. First-fit is fine here: the
 * scene feed allocates in track order and frees the entries that fall behind
 * the window, so holes stay few and large. Alignment pad is left in the free
 * list (the hole keeps its head), never lost. */
static void dxr_ra_init(struct DxrRangeAlloc *a, UINT cap)
{
    a->n = 1; a->r[0].off = 0; a->r[0].size = cap; a->cap = cap;
}

static int dxr_ra_alloc(struct DxrRangeAlloc *a, UINT size, UINT align, UINT *out_off)
{
    UINT i;
    if (size == 0) { *out_off = 0; return 1; }
    if (align == 0) align = 1;
    for (i = 0; i < a->n; i++) {
        UINT off  = (a->r[i].off + align - 1) & ~(align - 1);
        UINT pad  = off - a->r[i].off;
        UINT end  = a->r[i].off + a->r[i].size;
        UINT tail;
        if (off < a->r[i].off || a->r[i].size < pad + size) continue;   /* (overflow-safe) */
        tail = end - (off + size);
        if (pad == 0 && tail == 0) {
            memmove(&a->r[i], &a->r[i + 1], (size_t)(a->n - i - 1) * sizeof(a->r[0]));
            a->n--;
        } else if (pad == 0) {
            a->r[i].off = off + size; a->r[i].size = tail;
        } else if (tail == 0) {
            a->r[i].size = pad;
        } else {
            if (a->n >= DXR_FREE_MAX) continue;      /* cannot split -- try the next hole */
            memmove(&a->r[i + 2], &a->r[i + 1], (size_t)(a->n - i - 1) * sizeof(a->r[0]));
            a->r[i].size = pad;
            a->r[i + 1].off = off + size; a->r[i + 1].size = tail;
            a->n++;
        }
        *out_off = off;
        return 1;
    }
    return 0;
}

static void dxr_ra_free(struct DxrRangeAlloc *a, UINT off, UINT size)
{
    UINT i;
    int merged = 0;
    if (size == 0) return;
    for (i = 0; i < a->n && a->r[i].off < off; i++) ;
    if (i > 0 && a->r[i - 1].off + a->r[i - 1].size == off) {   /* merge with previous */
        a->r[i - 1].size += size; i--; merged = 1;
    }
    if (!merged) {
        if (a->n >= DXR_FREE_MAX) { dxr_log("range free-list full -- %u bytes leaked", size); return; }
        memmove(&a->r[i + 1], &a->r[i], (size_t)(a->n - i) * sizeof(a->r[0]));
        a->r[i].off = off; a->r[i].size = size; a->n++;
    }
    if (i + 1 < a->n && a->r[i].off + a->r[i].size == a->r[i + 1].off) {   /* merge with next */
        a->r[i].size += a->r[i + 1].size;
        memmove(&a->r[i + 1], &a->r[i + 2], (size_t)(a->n - i - 2) * sizeof(a->r[0]));
        a->n--;
    }
}

/* ---- [round F FC item 3] BLAS + staging POOLS (RT_OLDER_GPU_PLAN step R4) ---------------------------
 * Before: every BLAS was its own committed DEFAULT buffer and every mesh upload its own committed UPLOAD
 * buffer, created on the main thread at feed time and released (fence-deferred) when the mesh went away.
 * A race load created ~one of each per scenery entry, the race track window and the roam tiles kept
 * creating and releasing them as the player moved, and a new race released the lot and created it again.
 *
 * Now both come from ARENAS of large chunks that live for the device's lifetime (across races, across
 * roam tiles), sub-allocated first-fit (the same range allocator as the VB / IB pools):
 *   - BLAS arena: DEFAULT chunks of DXR_BLAS_CHUNK_BYTES, created in RAYTRACING_ACCELERATION_STRUCTURE
 *     state with ALLOW_UNORDERED_ACCESS, exactly how each BLAS buffer was created before (an AS buffer is
 *     never transitioned), 256-byte aligned offsets (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT).
 *     The post-build UAV barrier names the chunk instead of the per-BLAS buffer.
 *   - staging arena: UPLOAD chunks of DXR_STAGE_CHUNK_BYTES, GENERIC_READ, persistently mapped; the copy
 *     into the VB / IB pools reads from the chunk at the mesh's offset.
 * A freed range goes back to its allocator only once the GPU has passed the fence of the frame that freed
 * it (the same rule d3d12_priv_retire applies to a whole resource). A request larger than a chunk, or with
 * every chunk full and DXR_*_CHUNKS_MAX reached, falls back to the old committed resource, so the pool
 * never refuses a mesh the old code would have built. No new resource state, transition, dispatch or root
 * signature. TD5RE_RT_BLAS_POOL=0 = the old per-mesh committed resources (A/B); on by default since round G GC. */
#define DXR_BLAS_CHUNK_BYTES   (16u * 1024u * 1024u)
#define DXR_BLAS_CHUNKS_MAX    32
#define DXR_STAGE_CHUNK_BYTES  (16u * 1024u * 1024u)
#define DXR_STAGE_CHUNKS_MAX   8
#define DXR_ARENA_CHUNKS_MAX   32
#define DXR_PEND_MAX           16384
enum { DXR_ARENA_BLAS = 0, DXR_ARENA_STAGE = 1 };

typedef struct {
    ID3D12Resource           *res;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    unsigned char            *map;      /* staging chunks only */
    struct DxrRangeAlloc      ra;
    UINT                      live;     /* bytes allocated (stats) */
} DxrArenaChunk;

typedef struct {
    DxrArenaChunk c[DXR_ARENA_CHUNKS_MAX];
    int           n, maxc;
    UINT          chunk_bytes;
} DxrArena;

static DxrArena s_arena[2];
static struct { unsigned char arena, chunk; UINT off, size; UINT64 serial, old_fence; } s_pend[DXR_PEND_MAX];
static unsigned s_early_prevented[2];   /* [round F FC] reclaims the old rule (fence s_fence_val+1) would have done too early */
static int s_npend;
static BackendRTAllocStats s_as;   /* counters (Backend_RTAllocStats) */

static double dxr_now_ms(void)
{
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* [round F FC, Mariano 2026-12-03] was OFF by default: the pool exposed a GPU hang (a fixed descriptor slot rewritten
 * while a recorded list could still read it let a TLAS reach reused BLAS memory), fixed by the per-buffer TLAS table
 * (TD5RE_RT_TLAS_TABLE_PER_BUFFER). [round G GC item 1, Mariano 2026-12-06] ON by default after a soak in the order that
 * hung (free roam RT, then 5 RT races, 4 rounds in one process): 24/24 rows, no hang, no device removed, no TABLE
 * HAZARD. TD5RE_RT_BLAS_POOL=0 = one committed resource per mesh (before). Read on every call (cheap) so a selftest row
 * can switch it for itself; ranges already placed keep their kind. */
static int dxr_pool_on(void)
{
    static int s_last = -1;
    const char *e = getenv("TD5RE_RT_BLAS_POOL");
    int v = (e && e[0] == '0') ? 0 : 1;
    if (v != s_last) {
        s_last = v;
        dxr_log("BLAS/staging pool: %s (TD5RE_RT_BLAS_POOL)", v ? "ON (default)" : "OFF (one committed resource per mesh)");
    }
    return v;
}

/* Give back every pending range the GPU is done with. */
static void dxr_arena_reclaim(void)
{
    UINT64 next = 0, done = 0;
    int i = 0;
    if (!s_npend) return;
    d3d12_priv_fence(&next, &done);
    while (i < s_npend) {
        /* [round F FC] the frame that freed it must be PRESENTED and its own fence passed (see d3d12_priv_frame_serial) */
        UINT64 f = d3d12_priv_serial_fence(s_pend[i].serial);
        if (!(f && f <= done) && s_pend[i].old_fence && s_pend[i].old_fence <= done) {
            /* the old rule would have handed this range out now, before its frame was even presented */
            s_early_prevented[s_pend[i].arena]++;
            if (s_early_prevented[0] + s_early_prevented[1] <= 8)
                dxr_log("arena %d: early reuse PREVENTED (freed in frame %llu, not yet presented; old fence %llu done %llu)",
                        s_pend[i].arena, (unsigned long long)s_pend[i].serial,
                        (unsigned long long)s_pend[i].old_fence, (unsigned long long)done);
            s_pend[i].old_fence = 0;   /* count each range once */
        }
        if (f && f <= done) {
            DxrArenaChunk *c = &s_arena[s_pend[i].arena].c[s_pend[i].chunk];
            dxr_ra_free(&c->ra, s_pend[i].off, s_pend[i].size);
            c->live -= s_pend[i].size;
            s_pend[i] = s_pend[--s_npend];
        } else {
            i++;
        }
    }
}

static void dxr_arena_free_later(int arena, int chunk, UINT off, UINT size)
{
    UINT64 next = 0, done = 0;
    if (!size) return;
    if (s_npend >= DXR_PEND_MAX) {      /* cannot track it: leak the range rather than reuse it early */
        dxr_log("arena pending list full -- %u bytes held until shutdown", size);
        return;
    }
    d3d12_priv_fence(&next, &done);
    s_pend[s_npend].old_fence = next;   /* diagnostic only: what the old rule waited for */
    s_pend[s_npend].arena = (unsigned char)arena; s_pend[s_npend].chunk = (unsigned char)chunk;
    s_pend[s_npend].off = off; s_pend[s_npend].size = size; s_pend[s_npend].serial = d3d12_priv_frame_serial();
    s_npend++;
}

static int dxr_arena_new_chunk(int arena)
{
    DxrArena *A = &s_arena[arena];
    DxrArenaChunk *c;
    double t0 = dxr_now_ms();
    if (!A->chunk_bytes) {
        A->chunk_bytes = arena == DXR_ARENA_BLAS ? DXR_BLAS_CHUNK_BYTES : DXR_STAGE_CHUNK_BYTES;
        A->maxc = arena == DXR_ARENA_BLAS ? DXR_BLAS_CHUNKS_MAX : DXR_STAGE_CHUNKS_MAX;
    }
    if (A->n >= A->maxc) return -1;
    c = &A->c[A->n];
    ZeroMemory(c, sizeof(*c));
    if (arena == DXR_ARENA_BLAS) {
        c->res = dxr_default_buffer(A->chunk_bytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    } else {
        D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
        ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        ZeroMemory(&bd, sizeof(bd));
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = A->chunk_bytes; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&c->res))) c->res = NULL;
        if (c->res) {
            D3D12_RANGE r; r.Begin = 0; r.End = 0;
            ID3D12Resource_Map(c->res, 0, &r, (void **)&c->map);
            if (!c->map) { ID3D12Resource_Release(c->res); c->res = NULL; }
        }
    }
    if (!c->res) { dxr_log("arena %d chunk alloc FAILED", arena); return -1; }
    c->va = ID3D12Resource_GetGPUVirtualAddress(c->res);
    {   /* [round F FC] named for DRED */
        WCHAR nm[64];
        swprintf(nm, 64, arena == DXR_ARENA_BLAS ? L"TD5 BLAS arena chunk %d" : L"TD5 staging arena chunk %d", A->n);
        ID3D12Resource_SetName(c->res, nm);
    }
    dxr_ra_init(&c->ra, A->chunk_bytes);
    s_as.chunk_ms += dxr_now_ms() - t0;
    if (arena == DXR_ARENA_BLAS) s_as.blas_chunks++; else s_as.stage_chunks++;
    dxr_log("arena %s: chunk %d created (%u MB)", arena == DXR_ARENA_BLAS ? "BLAS" : "staging", A->n, A->chunk_bytes >> 20);
    return A->n++;
}

/* [round F FC] DIAGNOSTIC (the 2026-12-03 hang): 1 = [off, off+size) of (arena, chunk) overlaps a range a live mesh
 * holds or a range still waiting for its fence. Logged; the caller then does not use the range. */
static int dxr_arena_overlaps(int arena, int chunk, UINT off, UINT size)
{
    int i, bad = 0;
    for (i = 0; i < DXR_MAX_MESHES && !bad; i++) {
        const DxrMesh *m = &g_dxr.meshes[i];
        UINT o2, s2;
        if (!m->used) continue;
        if (arena == DXR_ARENA_BLAS) { if (m->blas_c1 != chunk + 1) continue; o2 = m->blas_off; s2 = m->blas_size; }
        else { if (m->stage_c1 != chunk + 1) continue; o2 = m->stage_off; s2 = m->vb_bytes + m->ib_bytes; }
        if (off < o2 + s2 && o2 < off + size) {
            dxr_log("ARENA OVERLAP arena %d chunk %d [%u,+%u) vs live mesh %d [%u,+%u)", arena, chunk, off, size, i, o2, s2);
            bad = 1;
        }
    }
    for (i = 0; i < s_npend && !bad; i++)
        if (s_pend[i].arena == arena && s_pend[i].chunk == chunk &&
            off < s_pend[i].off + s_pend[i].size && s_pend[i].off < off + size) {
            dxr_log("ARENA OVERLAP arena %d chunk %d [%u,+%u) vs pending free [%u,+%u) serial %llu",
                    arena, chunk, off, size, s_pend[i].off, s_pend[i].size, (unsigned long long)s_pend[i].serial);
            bad = 1;
        }
    return bad;
}

/* First-fit over the chunks, a new chunk when none fits. 1 = got (chunk, off). */
static int dxr_arena_alloc(int arena, UINT size, UINT align, int *chunk, UINT *off)
{
    DxrArena *A = &s_arena[arena];
    int k;
    if (!dxr_pool_on() || size == 0) return 0;
    if (!A->chunk_bytes) { A->chunk_bytes = arena == DXR_ARENA_BLAS ? DXR_BLAS_CHUNK_BYTES : DXR_STAGE_CHUNK_BYTES;
                           A->maxc = arena == DXR_ARENA_BLAS ? DXR_BLAS_CHUNKS_MAX : DXR_STAGE_CHUNKS_MAX; }
    if (size > A->chunk_bytes) return 0;
    dxr_arena_reclaim();
    for (k = 0; k < A->n; k++)
        if (dxr_ra_alloc(&A->c[k].ra, size, align, off)) {
            if (dxr_arena_overlaps(arena, k, *off, size)) return 0;   /* range kept out of the allocator */
            *chunk = k; A->c[k].live += size; return 1;
        }
    k = dxr_arena_new_chunk(arena);
    if (k < 0 || !dxr_ra_alloc(&A->c[k].ra, size, align, off)) return 0;
    if (dxr_arena_overlaps(arena, k, *off, size)) return 0;
    *chunk = k; A->c[k].live += size;
    return 1;
}

static void dxr_arena_shutdown(void)
{
    int a, k;
    for (a = 0; a < 2; a++) {
        for (k = 0; k < s_arena[a].n; k++)
            if (s_arena[a].c[k].res) ID3D12Resource_Release(s_arena[a].c[k].res);
        ZeroMemory(&s_arena[a], sizeof(s_arena[a]));
    }
    s_npend = 0;
}

void Backend_RTAllocStats(BackendRTAllocStats *out)
{
    int k;
    UINT64 live = 0;
    if (!out) return;
    s_as.blas_pool_mb = (unsigned)(((UINT64)s_arena[DXR_ARENA_BLAS].n * DXR_BLAS_CHUNK_BYTES) >> 20);
    s_as.stage_pool_mb = (unsigned)(((UINT64)s_arena[DXR_ARENA_STAGE].n * DXR_STAGE_CHUNK_BYTES) >> 20);
    for (k = 0; k < s_arena[DXR_ARENA_BLAS].n; k++) live += s_arena[DXR_ARENA_BLAS].c[k].live;
    s_as.blas_live_mb = (unsigned)(live >> 20);
    s_as.early_prevented = s_early_prevented[0] + s_early_prevented[1];
    *out = s_as;
}
void Backend_RTAllocStatsReset(void)
{
    unsigned bc = s_as.blas_chunks, sc = s_as.stage_chunks;
    ZeroMemory(&s_as, sizeof(s_as));
    s_as.blas_chunks = bc; s_as.stage_chunks = sc;   /* chunks are the pool's lifetime state, not a counter */
}

static int dxr_ensure_pools(void)
{
    if (g_dxr.vb_pool && g_dxr.ib_pool) return 1;
    /* D3D12 creates all buffers effectively in COMMON regardless of the
     * requested initial state (debug-layer info 1328), so create + track as
     * COMMON; the copy path then explicitly transitions COMMON->COPY_DEST->
     * NON_PIXEL_SHADER_RESOURCE (the AS-build input state). Pre-sized to the
     * documented budget (Phase 1 has no geometric growth -- see as-built note). */
    g_dxr.vb_pool = dxr_default_buffer(DXR_VB_POOL_BYTES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    g_dxr.ib_pool = dxr_default_buffer(DXR_IB_POOL_BYTES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    if (!g_dxr.vb_pool || !g_dxr.ib_pool) { dxr_log("pool alloc FAILED"); return 0; }
    ID3D12Resource_SetName(g_dxr.vb_pool, L"TD5 RT vertex pool");   /* [round F FC] named for DRED */
    ID3D12Resource_SetName(g_dxr.ib_pool, L"TD5 RT index pool");
    g_dxr.vb_cap = DXR_VB_POOL_BYTES; g_dxr.ib_cap = DXR_IB_POOL_BYTES;
    g_dxr.vb_used = g_dxr.ib_used = 0;
    g_dxr.vb_state = g_dxr.ib_state = D3D12_RESOURCE_STATE_COMMON;
    dxr_ra_init(&g_dxr.vb_alloc,  DXR_VB_POOL_BYTES);
    dxr_ra_init(&g_dxr.ib_alloc,  DXR_IB_POOL_BYTES);
    dxr_ra_init(&g_dxr.geo_alloc, DXR_GEO_MAX);
    return 1;
}

/* P3 GeoRecord (mirror of the HLSL struct): one per mesh (single range each in
 * the Phase 1 feed) -> indexed by mesh slot = InstanceID. */
typedef struct { UINT vb_byte_off, ib_byte_off, texture_index, matid; } DxrGeoRecord;

static void dxr_ensure_geo_buf(void)
{
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
    if (g_dxr.geo_buf) return;
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    ZeroMemory(&bd, sizeof(bd));
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)DXR_GEO_MAX * sizeof(DxrGeoRecord);
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&g_dxr.geo_buf))) { dxr_log("geo_buf alloc FAILED"); return; }
    { D3D12_RANGE r; r.Begin = 0; r.End = 0; ID3D12Resource_Map(g_dxr.geo_buf, 0, &r, &g_dxr.geo_mapped); }
    if (g_dxr.geo_mapped) memset(g_dxr.geo_mapped, 0, (size_t)DXR_GEO_MAX * sizeof(DxrGeoRecord));
}

/* Write the mesh's GeoRecords: one per range, consecutive from m->geo_base.
 * [RT WINDOW 2026-09-03] Was "slot's single range r=0" -- a merged entry BLAS
 * carries one range per scenery mesh, each with its own page + material. */
static void dxr_write_geo(const DxrMesh *m)
{
    DxrGeoRecord *g;
    UINT r;
    dxr_ensure_geo_buf();
    if (!g_dxr.geo_mapped || !m->nranges) return;
    if ((UINT64)m->geo_base + m->nranges > DXR_GEO_MAX) return;
    g = &((DxrGeoRecord *)g_dxr.geo_mapped)[m->geo_base];
    for (r = 0; r < m->nranges; r++) {
        g[r].vb_byte_off   = m->vb_offset;
        g[r].ib_byte_off   = m->ib_offset + m->ranges[r].first_index * 2u;
        g[r].texture_index = m->ranges[r].texture_id;
        g[r].matid         = m->ranges[r].matid_flags;
    }
}

/* [RT WINDOW 2026-09-03] Give the mesh's pool ranges back to the allocators.
 * Replaces the 2026-08-28 "rewind when every mesh is gone" scheme: with the
 * scene feed streaming entries in and out per frame the pool is never empty,
 * so bump-plus-rewind would exhaust 128 MB within a lap. The GPU may still be
 * reading the old bytes this frame, but nothing can be written into the freed
 * range before Backend_RTMeshCreate stages a copy that lands in a LATER frame's
 * command list (the copy runs in dxr_build_pending on that frame's list, after
 * the fence-throttled frame that used the old mesh has retired its TLAS). */
static void dxr_free_mesh(DxrMesh *m)
{
    if (m->blas)    { d3d12_priv_retire(m->blas); m->blas = NULL; }
    if (m->staging) { d3d12_priv_retire(m->staging); m->staging = NULL; }
    /* [round F FC item 3] pooled ranges go back after the GPU passes this frame */
    if (m->blas_c1)  { dxr_arena_free_later(DXR_ARENA_BLAS, m->blas_c1 - 1, m->blas_off, m->blas_size); m->blas_c1 = 0; }
    if (m->stage_c1) { dxr_arena_free_later(DXR_ARENA_STAGE, m->stage_c1 - 1, m->stage_off, m->vb_bytes + m->ib_bytes); m->stage_c1 = 0; }
    if (m->vb_bytes) { dxr_ra_free(&g_dxr.vb_alloc, m->vb_offset, m->vb_bytes); g_dxr.vb_used -= m->vb_bytes; }
    if (m->ib_bytes) { dxr_ra_free(&g_dxr.ib_alloc, m->ib_offset, m->ib_bytes); g_dxr.ib_used -= m->ib_bytes; }
    if (m->nranges)  dxr_ra_free(&g_dxr.geo_alloc, m->geo_base, m->nranges);
    free(m->ranges); m->ranges = NULL;
    ZeroMemory(m, sizeof(*m));
}

int Backend_RTMeshCreate(const BackendRTVertex *verts, unsigned nverts,
                         const unsigned short *idx, unsigned nidx,
                         const BackendRTRange *ranges, unsigned nranges)
{
    int slot = -1; UINT i;
    UINT vb_bytes, ib_bytes, vb_off, ib_off;
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
    ID3D12Resource *staging = NULL; unsigned char *map = NULL;
    DxrMesh *m;

    if (!g_dxr.device5 || g_dxr.disabled) return 0;
    if (!verts || !idx || !ranges || nverts == 0 || nidx == 0 || nranges == 0) return 0;
    if (nidx % 3) return 0;
    if (!g_dxr.inited && !dxr_ensure_init()) return 0;
    if (!dxr_ensure_pools()) return 0;

    for (i = 0; i < DXR_MAX_MESHES; i++) if (!g_dxr.meshes[i].used) { slot = (int)i; break; }
    if (slot < 0) { dxr_log("mesh registry full"); return 0; }

    vb_bytes = nverts * (UINT)sizeof(BackendRTVertex);
    ib_bytes = nidx * 2u;
    /* [RT WINDOW 2026-09-03] first-fit ranges (16 B / 4 B aligned as before) +
     * one consecutive GeoRecord per range. */
    {
        UINT geo_base = 0;
        if (!dxr_ra_alloc(&g_dxr.vb_alloc, vb_bytes, 16u, &vb_off) ) {
            dxr_log("pool overflow (vb %u live/%u, need %u) -- mesh dropped", g_dxr.vb_used, g_dxr.vb_cap, vb_bytes);
            return 0;
        }
        if (!dxr_ra_alloc(&g_dxr.ib_alloc, ib_bytes, 4u, &ib_off)) {
            dxr_ra_free(&g_dxr.vb_alloc, vb_off, vb_bytes);
            dxr_log("pool overflow (ib %u live/%u, need %u) -- mesh dropped", g_dxr.ib_used, g_dxr.ib_cap, ib_bytes);
            return 0;
        }
        if (!dxr_ra_alloc(&g_dxr.geo_alloc, nranges, 1u, &geo_base)) {
            dxr_ra_free(&g_dxr.vb_alloc, vb_off, vb_bytes);
            dxr_ra_free(&g_dxr.ib_alloc, ib_off, ib_bytes);
            dxr_log("GeoRecord pool full (need %u) -- mesh dropped", nranges);
            return 0;
        }
        /* geo_base is carried through the local below into the DxrMesh. */
        i = geo_base;
    }

    /* Staging UPLOAD: [verts | indices], copied into the pools at build. [round F FC item 3] From the
     * staging arena when it can (no driver allocation), else its own committed buffer as before. */
    {
        int sc = -1; UINT soff = 0;
        double t0 = dxr_now_ms();
        if (dxr_arena_alloc(DXR_ARENA_STAGE, vb_bytes + ib_bytes, 16u, &sc, &soff)) {
            map = s_arena[DXR_ARENA_STAGE].c[sc].map + soff;
            memcpy(map, verts, vb_bytes);
            memcpy(map + vb_bytes, idx, ib_bytes);
            s_as.stage_pool++;
            s_as.pool_ms += dxr_now_ms() - t0;
            m = &g_dxr.meshes[slot];
            ZeroMemory(m, sizeof(*m));
            m->ranges = (BackendRTRange *)malloc((size_t)nranges * sizeof(BackendRTRange));
            if (!m->ranges) { dxr_arena_free_later(DXR_ARENA_STAGE, sc, soff, vb_bytes + ib_bytes); goto fail_ranges; }
            memcpy(m->ranges, ranges, (size_t)nranges * sizeof(BackendRTRange));
            m->stage_c1 = sc + 1; m->stage_off = soff;
            staging = NULL;
        } else {
            ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            ZeroMemory(&bd, sizeof(bd));
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = vb_bytes + ib_bytes; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&staging))) {
                dxr_log("mesh staging alloc FAILED"); goto fail_ranges;
            }
            { D3D12_RANGE r; r.Begin = 0; r.End = 0; ID3D12Resource_Map(staging, 0, &r, (void **)&map); }
            if (!map) { ID3D12Resource_Release(staging); goto fail_ranges; }
            memcpy(map, verts, vb_bytes);
            memcpy(map + vb_bytes, idx, ib_bytes);
            { D3D12_RANGE wr; wr.Begin = 0; wr.End = vb_bytes + ib_bytes; ID3D12Resource_Unmap(staging, 0, &wr); }
            s_as.stage_commit++;
            s_as.stage_commit_ms += dxr_now_ms() - t0;
            m = &g_dxr.meshes[slot];
            ZeroMemory(m, sizeof(*m));
            m->ranges = (BackendRTRange *)malloc((size_t)nranges * sizeof(BackendRTRange));
            if (!m->ranges) { ID3D12Resource_Release(staging); goto fail_ranges; }
            memcpy(m->ranges, ranges, (size_t)nranges * sizeof(BackendRTRange));
        }
    }
    m->staging = staging;
    m->vb_offset = vb_off; m->ib_offset = ib_off;
    m->vb_bytes = vb_bytes; m->ib_bytes = ib_bytes;
    m->nverts = nverts; m->nidx = nidx; m->nranges = nranges;
    m->geo_base = i;
    m->tri_count = nidx / 3;
    m->used = 1; m->built = 0; m->needs_copy = 1;

    g_dxr.vb_used += vb_bytes;
    g_dxr.ib_used += ib_bytes;
    dxr_write_geo(m);   /* P3: GeoRecords for the reflection / cutout hit shading */
    return slot + 1;   /* handle */

fail_ranges:
    dxr_ra_free(&g_dxr.vb_alloc, vb_off, vb_bytes);
    dxr_ra_free(&g_dxr.ib_alloc, ib_off, ib_bytes);
    dxr_ra_free(&g_dxr.geo_alloc, i, nranges);
    return 0;
}

/* [RT WINDOW 2026-09-03] Pool occupancy for the game's diag line. */
void Backend_RTPoolStats(unsigned *vb_used, unsigned *vb_cap, unsigned *ib_used,
                         unsigned *ib_cap, unsigned *meshes)
{
    UINT i, n = 0;
    for (i = 0; i < DXR_MAX_MESHES; i++) if (g_dxr.meshes[i].used) n++;
    if (vb_used) *vb_used = g_dxr.vb_used;
    if (vb_cap)  *vb_cap  = g_dxr.vb_cap;
    if (ib_used) *ib_used = g_dxr.ib_used;
    if (ib_cap)  *ib_cap  = g_dxr.ib_cap;
    if (meshes)  *meshes  = n;
}

void Backend_RTMeshDestroy(int handle)
{
    if (handle <= 0 || handle > DXR_MAX_MESHES) return;
    if (!g_dxr.meshes[handle - 1].used) return;
    dxr_free_mesh(&g_dxr.meshes[handle - 1]);
}

/* Copy staged meshes into the pools + build BLASes (chunked by tri budget).
 * Called from Backend_RTSceneEnd inside the open frame. */
static void dxr_build_pending(ID3D12GraphicsCommandList *cl, ID3D12GraphicsCommandList4 *cl4)
{
    UINT i;
    int any_copy = 0;
    UINT budget = DXR_BLAS_TRIS_PER_FRAME;
    UINT built_this_call = 0;

    if (!dxr_ensure_pools()) return;

    /* --- Phase A: copy all staged meshes into the pools (cheap). --- */
    for (i = 0; i < DXR_MAX_MESHES; i++) if (g_dxr.meshes[i].used && g_dxr.meshes[i].needs_copy) { any_copy = 1; break; }
    if (any_copy) {
        dxr_barrier(cl, g_dxr.vb_pool, g_dxr.vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
        dxr_barrier(cl, g_dxr.ib_pool, g_dxr.ib_state, D3D12_RESOURCE_STATE_COPY_DEST);
        g_dxr.vb_state = g_dxr.ib_state = D3D12_RESOURCE_STATE_COPY_DEST;
        for (i = 0; i < DXR_MAX_MESHES; i++) {
            DxrMesh *m = &g_dxr.meshes[i];
            if (!m->used || !m->needs_copy || (!m->staging && !m->stage_c1)) continue;
            if (m->stage_c1) {   /* [round F FC item 3] pooled staging: same copies, from the chunk */
                ID3D12Resource *src = s_arena[DXR_ARENA_STAGE].c[m->stage_c1 - 1].res;
                ID3D12GraphicsCommandList_CopyBufferRegion(cl, g_dxr.vb_pool, m->vb_offset, src, m->stage_off, m->vb_bytes);
                ID3D12GraphicsCommandList_CopyBufferRegion(cl, g_dxr.ib_pool, m->ib_offset, src, m->stage_off + m->vb_bytes, m->ib_bytes);
                dxr_arena_free_later(DXR_ARENA_STAGE, m->stage_c1 - 1, m->stage_off, m->vb_bytes + m->ib_bytes);
                m->stage_c1 = 0; m->needs_copy = 0;
                continue;
            }
            ID3D12GraphicsCommandList_CopyBufferRegion(cl, g_dxr.vb_pool, m->vb_offset, m->staging, 0, m->vb_bytes);
            ID3D12GraphicsCommandList_CopyBufferRegion(cl, g_dxr.ib_pool, m->ib_offset, m->staging, m->vb_bytes, m->ib_bytes);
            d3d12_priv_retire(m->staging);   /* freed after this frame's GPU work */
            m->staging = NULL; m->needs_copy = 0;
        }
        dxr_barrier(cl, g_dxr.vb_pool, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dxr_barrier(cl, g_dxr.ib_pool, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        g_dxr.vb_state = g_dxr.ib_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }

    /* --- Phase B: build BLASes for unbuilt meshes, within the tri budget
     * (and, during warmup, within the per-call mesh-count cap). --- */
    for (i = 0; i < DXR_MAX_MESHES; i++) {
        DxrMesh *m = &g_dxr.meshes[i];
        if (g_dxr.blas_build_cap && built_this_call >= g_dxr.blas_build_cap) break;
        D3D12_RAYTRACING_GEOMETRY_DESC *geo;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build;
        D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va;
        UINT r;
        if (!m->used || m->built || m->needs_copy) continue;
        if (budget != DXR_BLAS_TRIS_PER_FRAME && m->tri_count > budget) continue; /* leave big ones for next frame if some built */

        geo = (D3D12_RAYTRACING_GEOMETRY_DESC *)calloc(m->nranges, sizeof(*geo));
        if (!geo) continue;
        vb_va = ID3D12Resource_GetGPUVirtualAddress(g_dxr.vb_pool) + m->vb_offset;
        ib_va = ID3D12Resource_GetGPUVirtualAddress(g_dxr.ib_pool) + m->ib_offset;
        for (r = 0; r < m->nranges; r++) {
            geo[r].Type  = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            /* [RT2-P2] CUTOUT ranges build NON-opaque so anyhit_cutout runs the
             * alpha test; everything else stays OPAQUE (fast early-accept path,
             * esp. shadow rays). */
            geo[r].Flags = (m->ranges[r].matid_flags & DXR_MATID_CUTOUT)
                         ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE
                         : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geo[r].Triangles.VertexBuffer.StartAddress  = vb_va;   /* pos at offset 0 */
            geo[r].Triangles.VertexBuffer.StrideInBytes = sizeof(BackendRTVertex);
            geo[r].Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geo[r].Triangles.VertexCount  = m->nverts;
            geo[r].Triangles.IndexBuffer  = ib_va + (UINT64)m->ranges[r].first_index * 2u;
            geo[r].Triangles.IndexFormat  = DXGI_FORMAT_R16_UINT;
            geo[r].Triangles.IndexCount   = m->ranges[r].index_count;
        }
        ZeroMemory(&inputs, sizeof(inputs));
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = m->nranges;
        inputs.pGeometryDescs = geo;

        ZeroMemory(&pi, sizeof(pi));
        ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(g_dxr.device5, &inputs, &pi);
        if (pi.ResultDataMaxSizeInBytes == 0) { free(geo); continue; }

        /* Shared growable scratch. */
        if (g_dxr.blas_scratch_cap < pi.ScratchDataSizeInBytes) {
            if (g_dxr.blas_scratch) d3d12_priv_retire(g_dxr.blas_scratch);
            /* Scratch: created COMMON (buffers ignore initial state) and
             * common-promoted to UAV on the build's use. */
            g_dxr.blas_scratch = dxr_default_buffer(pi.ScratchDataSizeInBytes,
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            g_dxr.blas_scratch_cap = g_dxr.blas_scratch ? pi.ScratchDataSizeInBytes : 0;
            if (g_dxr.blas_scratch) ID3D12Resource_SetName(g_dxr.blas_scratch, L"TD5 BLAS scratch");
        }
        {   /* [round F FC item 3] the BLAS arena first (same state + flags, 256-aligned), else committed */
            int bc = -1; UINT boff = 0;
            double t0 = dxr_now_ms();
            UINT bsize = (UINT)((pi.ResultDataMaxSizeInBytes + 255u) & ~(UINT64)255u);
            if (pi.ResultDataMaxSizeInBytes <= 0xFFFFFF00ull && g_dxr.blas_scratch &&
                dxr_arena_alloc(DXR_ARENA_BLAS, bsize, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT, &bc, &boff)) {
                m->blas_c1 = bc + 1; m->blas_off = boff; m->blas_size = bsize;
                m->blas_va = s_arena[DXR_ARENA_BLAS].c[bc].va + boff;
                s_as.blas_pool++;
                s_as.pool_ms += dxr_now_ms() - t0;
            } else {
                m->blas = dxr_default_buffer(pi.ResultDataMaxSizeInBytes,
                            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                if (!m->blas || !g_dxr.blas_scratch) { if (m->blas){d3d12_priv_retire(m->blas);m->blas=NULL;} free(geo); continue; }
                m->blas_va = ID3D12Resource_GetGPUVirtualAddress(m->blas);
                { WCHAR nm[48]; swprintf(nm, 48, L"TD5 BLAS mesh %u", i); ID3D12Resource_SetName(m->blas, nm); }
                s_as.blas_commit++;
                s_as.blas_commit_ms += dxr_now_ms() - t0;
            }
        }

        ZeroMemory(&build, sizeof(build));
        build.DestAccelerationStructureData    = m->blas_va;
        build.Inputs                           = inputs;
        build.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(g_dxr.blas_scratch);
        ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl4, &build, 0, NULL);
        dxr_uav_barrier(cl, m->blas_c1 ? s_arena[DXR_ARENA_BLAS].c[m->blas_c1 - 1].res : m->blas);
        dxr_uav_barrier(cl, g_dxr.blas_scratch);   /* shared scratch reuse fence */
        free(geo);

        m->built = 1;
        built_this_call++;
        if (m->tri_count >= budget) budget = 0; else budget -= m->tri_count;
        /* RTMARK crumb for crash.log forensics. */
        Backend_NoteRTMark("blas_build");
        if (budget == 0) break;
    }
}

/* ---- TLAS assembly -------------------------------------------------------- */

void Backend_RTSceneBegin(void)
{
    d3d12_dxr_env e;
    int cur;
    if (!g_dxr.device5 || g_dxr.disabled) return;
    if (!g_dxr.inited && !dxr_ensure_init()) return;
    d3d12_priv_env(&e);
    if (!e.frame_open) return;
    cur = g_dxr.tlas_parity;

    /* Per-frame instance-desc upload (double-buffered). */
    if (!g_dxr.inst_upload[cur]) {
        D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC bd;
        ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        ZeroMemory(&bd, sizeof(bd));
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (UINT64)DXR_MAX_INSTANCES * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&g_dxr.inst_upload[cur]))) {
            dxr_log("inst upload alloc FAILED"); g_dxr.scene_open = 0; return;
        }
    }
    { D3D12_RANGE r; r.Begin = 0; r.End = 0; ID3D12Resource_Map(g_dxr.inst_upload[cur], 0, &r, (void **)&g_dxr.scene_inst); }
    g_dxr.scene_count = 0;
    g_dxr.scene_open = (g_dxr.scene_inst != NULL);
}

void Backend_RTSceneInstance(int mesh, const float m3x4[12], unsigned flags)
{
    D3D12_RAYTRACING_INSTANCE_DESC *d;
    DxrMesh *m;
    if (!g_dxr.scene_open || g_dxr.scene_count >= DXR_MAX_INSTANCES) return;
    if (mesh <= 0 || mesh > DXR_MAX_MESHES) return;
    m = &g_dxr.meshes[mesh - 1];
    if (!m->used || !m->built) return;   /* skip meshes whose BLAS isn't ready */

    d = &g_dxr.scene_inst[g_dxr.scene_count];
    memcpy(d->Transform, m3x4, 12 * sizeof(float));   /* row-major 3x4 */
    /* [RT WINDOW 2026-09-03] InstanceID = the mesh's first GeoRecord; the hit
     * shaders add GeometryIndex() (SM 6.5) to reach the range's record. */
    d->InstanceID = m->geo_base & 0x00FFFFFFu;
    /* [ROAD-CAST FIX 2026-08-03] `flags` = the TLAS InstanceMask (0 -> 0xFF for
     * back-compat). Bit 0 (0x01) = "sun-shadow caster"; the sun-shadow ray traces
     * with InstanceInclusionMask 0x01, so an instance fed with bit 0 CLEARED is
     * invisible to shadow rays but still seen by reflection/primary rays (which
     * trace 0xFF). Used to drop the flat synthetic road lane quads from shadow
     * casting -- they only caused per-span self-shadow acne, and a road is a
     * shadow RECEIVER (G-buffer pixel), not an occluder. */
    d->InstanceMask = flags ? (UINT8)flags : 0xFF;
    d->InstanceContributionToHitGroupIndex = 0;        /* single hit group */
    d->Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
    d->AccelerationStructure = m->blas_va;
    g_dxr.scene_count++;
}

void Backend_RTSceneEnd(void)
{
    d3d12_dxr_env e;
    ID3D12GraphicsCommandList  *cl;
    ID3D12GraphicsCommandList4 *cl4;
    int cur;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build;

    if (!g_dxr.scene_open) return;
    d3d12_priv_env(&e);
    if (!e.frame_open || !e.list || !e.list4) { g_dxr.scene_open = 0; return; }
    cl = e.list; cl4 = e.list4; cur = g_dxr.tlas_parity;
    if (g_dxr.inst_upload[cur]) { D3D12_RANGE wr; wr.Begin = 0; wr.End = g_dxr.scene_count * sizeof(D3D12_RAYTRACING_INSTANCE_DESC); ID3D12Resource_Unmap(g_dxr.inst_upload[cur], 0, &wr); }
    g_dxr.scene_inst = NULL;

    /* Build BLASes that are still pending (chunked) before the TLAS references them. */
    Backend_RTStamp("pre.as");
    dxr_build_pending(cl, cl4);
    Backend_RTStamp("rt.blas");

    /* TLAS sized for DXR_MAX_INSTANCES up front. */
    ZeroMemory(&inputs, sizeof(inputs));
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    /* [RT WINDOW 2026-09-03] PREFER_FAST_BUILD -> PREFER_FAST_TRACE. The
     * windowed feed keeps the instance count in the low hundreds (was ~1900),
     * so a higher-quality per-frame TLAS build is still ~0.2 ms, and every
     * shadow / GI / reflection ray then traverses the better tree. */
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.NumDescs = g_dxr.scene_count;
    inputs.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(g_dxr.inst_upload[cur]);

    if (!g_dxr.tlas[cur]) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS cap = inputs;
        cap.NumDescs = DXR_MAX_INSTANCES;
        ZeroMemory(&pi, sizeof(pi));
        ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(g_dxr.device5, &cap, &pi);
        g_dxr.tlas[cur] = dxr_default_buffer(pi.ResultDataMaxSizeInBytes,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (g_dxr.tlas_scratch_cap < pi.ScratchDataSizeInBytes) {
            if (g_dxr.tlas_scratch) d3d12_priv_retire(g_dxr.tlas_scratch);
            g_dxr.tlas_scratch = dxr_default_buffer(pi.ScratchDataSizeInBytes,
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            g_dxr.tlas_scratch_cap = g_dxr.tlas_scratch ? pi.ScratchDataSizeInBytes : 0;
        }
        if (!g_dxr.tlas[cur] || !g_dxr.tlas_scratch) { dxr_log("TLAS alloc FAILED"); g_dxr.scene_open = 0; return; }
        ID3D12Resource_SetName(g_dxr.tlas[cur], cur ? L"TD5 TLAS 1" : L"TD5 TLAS 0");
        ID3D12Resource_SetName(g_dxr.tlas_scratch, L"TD5 TLAS scratch");
    }

    ZeroMemory(&build, sizeof(build));
    build.DestAccelerationStructureData    = ID3D12Resource_GetGPUVirtualAddress(g_dxr.tlas[cur]);
    build.Inputs                           = inputs;
    build.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(g_dxr.tlas_scratch);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl4, &build, 0, NULL);
    dxr_uav_barrier(cl, g_dxr.tlas[cur]);
    dxr_refresh_tlas_srv(g_dxr.tlas[cur]);
    Backend_NoteRTMark("tlas_build");
    Backend_RTStamp("rt.tlas");

    g_dxr.tlas_valid = 1;
    g_dxr.tlas_parity ^= 1;   /* double-buffer for the next frame */
    g_dxr.scene_open = 0;
}

unsigned Backend_RTGeneration(void) { return g_dxr.generation; }

void Backend_RTSetView(const float cam_pos[3], const float basis9[9],
                       float focal, float center_x, float center_y,
                       int pane_x, int pane_y, int pane_w, int pane_h,
                       const float sun_dir[3])
{
    int i;
    if (!cam_pos || !basis9) return;
    for (i = 0; i < 3; i++) {
        g_dxr.view.camPos[i] = cam_pos[i];
        g_dxr.view.right[i]  = basis9[0 + i];
        g_dxr.view.up[i]     = basis9[3 + i];
        g_dxr.view.fwd[i]    = basis9[6 + i];
        g_dxr.view.sunDir[i] = sun_dir ? sun_dir[i] : 0.0f;
    }
    g_dxr.view.focal   = focal;
    g_dxr.view.centerX = center_x;
    g_dxr.view.centerY = center_y;
    g_dxr.view.rayTMin = 0.5f;
    g_dxr.view.rayTMax = 1.0e7f;
    g_dxr.view.paneOrigin[0] = (float)pane_x; g_dxr.view.paneOrigin[1] = (float)pane_y;
    g_dxr.view.paneSize[0]   = (float)pane_w; g_dxr.view.paneSize[1]   = (float)pane_h;
    g_dxr.have_view = 1;
}

/* ---- P2b: RT sun-shadow + dynamic-light passes ---------------------------- */

static ID3D12Resource *dxr_uav_texture(int w, int h, DXGI_FORMAT fmt)
{
    D3D12_HEAP_PROPERTIES hp; D3D12_RESOURCE_DESC rd; ID3D12Resource *r = NULL;
    ZeroMemory(&hp, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ZeroMemory(&rd, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = (UINT64)w; rd.Height = (UINT)h;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = fmt; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(ID3D12Device_CreateCommittedResource((ID3D12Device *)g_dxr.device5, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&r)))
        return NULL;
    return r;
}

/* (Re)create the sun-visibility + light-color mask textures + their UAV/SRV. */
static int dxr_ensure_masks(int w, int h)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    if (g_dxr.sunvis && g_dxr.sunvis2 && g_dxr.gi2 && g_dxr.lightcol2 && g_dxr.reflcol2 &&
        g_dxr.lightcol && g_dxr.reflcol && g_dxr.gi && g_dxr.mask_w == (UINT)w && g_dxr.mask_h == (UINT)h) return 1;
    if (g_dxr.sunvis)    { d3d12_priv_retire(g_dxr.sunvis);    g_dxr.sunvis = NULL; }
    if (g_dxr.sunvis2)   { d3d12_priv_retire(g_dxr.sunvis2);   g_dxr.sunvis2 = NULL; }
    if (g_dxr.lightcol)  { d3d12_priv_retire(g_dxr.lightcol);  g_dxr.lightcol = NULL; }
    if (g_dxr.lightcol2) { d3d12_priv_retire(g_dxr.lightcol2); g_dxr.lightcol2 = NULL; }
    if (g_dxr.reflcol)   { d3d12_priv_retire(g_dxr.reflcol);   g_dxr.reflcol = NULL; }
    if (g_dxr.reflcol2)  { d3d12_priv_retire(g_dxr.reflcol2);  g_dxr.reflcol2 = NULL; }
    if (g_dxr.gi)        { d3d12_priv_retire(g_dxr.gi);        g_dxr.gi = NULL; }
    if (g_dxr.gi2)       { d3d12_priv_retire(g_dxr.gi2);       g_dxr.gi2 = NULL; }
    g_dxr.sunvis   = dxr_uav_texture(w, h, DXGI_FORMAT_R32_FLOAT);
    g_dxr.sunvis2  = dxr_uav_texture(w, h, DXGI_FORMAT_R32_FLOAT);              /* à-trous scratch */
    g_dxr.lightcol = dxr_uav_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
    g_dxr.lightcol2= dxr_uav_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
    g_dxr.reflcol  = dxr_uav_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
    g_dxr.reflcol2 = dxr_uav_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
    g_dxr.gi       = dxr_uav_texture(w, h, DXGI_FORMAT_R32_FLOAT);             /* [P4] */
    g_dxr.gi2      = dxr_uav_texture(w, h, DXGI_FORMAT_R32_FLOAT);
    if (!g_dxr.sunvis || !g_dxr.sunvis2 || !g_dxr.lightcol || !g_dxr.lightcol2 ||
        !g_dxr.reflcol || !g_dxr.reflcol2 || !g_dxr.gi || !g_dxr.gi2) { dxr_log("mask alloc FAILED"); return 0; }
    g_dxr.mask_w = (UINT)w; g_dxr.mask_h = (UINT)h;
    g_dxr.sunvis_state = g_dxr.sunvis2_state = g_dxr.lightcol_state = g_dxr.lightcol2_state =
        g_dxr.reflcol_state = g_dxr.reflcol2_state = g_dxr.gi_state = g_dxr.gi2_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g_dxr.sunvis_final = g_dxr.sunvis;

    ZeroMemory(&uav, sizeof(uav)); uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.sunvis, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_SUNVIS_UAV));
    uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.lightcol, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_LIGHTCOL_UAV));

    ZeroMemory(&srv, sizeof(srv)); srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.sunvis, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_SUNVIS_SRV));
    /* à-trous scratch: R32F UAV + SRV (ping-pong partner of sunvis). */
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.sunvis2, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_SUNVIS2_UAV));
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.sunvis2, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_SUNVIS2_SRV));
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.lightcol, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_LIGHTCOL_SRV));

    uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.reflcol, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_REFLCOL_UAV));
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.reflcol, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_REFLCOL_SRV));

    uav.Format = DXGI_FORMAT_R32_FLOAT;   /* [P4] GI mask */
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.gi, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_GI_UAV));
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.gi, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_GI_SRV));

    /* à-trous scratch partners for GI (R32F) + light/reflection (RGBA16F). */
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.gi2, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_GI2_UAV));
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.gi2, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_GI2_SRV));
    uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.lightcol2, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_LIGHTCOL2_UAV));
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.lightcol2, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_LIGHTCOL2_SRV));
    uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateUnorderedAccessView((ID3D12Device *)g_dxr.device5, g_dxr.reflcol2, NULL, &uav, dxr_cpu(g_dxr.heap, DXR_SLOT_REFLCOL2_UAV));
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.reflcol2, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_REFLCOL2_SRV));
    return 1;
}

/* P3: create the VB/IB (ByteAddressBuffer) + GeoRecord (StructuredBuffer) SRVs
 * into the DXR heap once the pools + geo buffer exist. */
static int dxr_ensure_p3_srvs(void)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC srv;
    if (g_dxr.p3_srvs_ready) return 1;
    if (!g_dxr.vb_pool || !g_dxr.ib_pool) return 0;
    dxr_ensure_geo_buf();
    if (!g_dxr.geo_buf) return 0;

    ZeroMemory(&srv, sizeof(srv));
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    srv.Buffer.NumElements = g_dxr.vb_cap / 4;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.vb_pool, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_VB_SRV));
    srv.Buffer.NumElements = g_dxr.ib_cap / 4;
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.ib_pool, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_IB_SRV));

    ZeroMemory(&srv, sizeof(srv));
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.Buffer.NumElements = DXR_GEO_MAX;
    srv.Buffer.StructureByteStride = sizeof(DxrGeoRecord);
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, g_dxr.geo_buf, &srv, dxr_cpu(g_dxr.heap, DXR_SLOT_GEO_SRV));
    g_dxr.p3_srvs_ready = 1;
    return 1;
}

static ID3D12PipelineState *dxr_make_composite_pso(const void *ps, SIZE_T ps_len, int additive)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; ID3D12PipelineState *pso = NULL; HRESULT hr;
    const void *vs = NULL, *cps = NULL; SIZE_T vs_len = 0, cps_len = 0;
    D3D12_RENDER_TARGET_BLEND_DESC *rt;
    d3d12_priv_fullscreen_shaders(&vs, &vs_len, &cps, &cps_len);
    ZeroMemory(&pd, sizeof(pd));
    pd.pRootSignature = g_dxr.blit_rs;
    pd.VS.pShaderBytecode = vs; pd.VS.BytecodeLength = vs_len;
    pd.PS.pShaderBytecode = ps; pd.PS.BytecodeLength = ps_len;
    rt = &pd.BlendState.RenderTarget[0];
    rt->BlendEnable = (additive != 2);   /* 2 = opaque debug (raw mask) */
    if (additive == 1)      { rt->SrcBlend = D3D12_BLEND_ONE;        rt->DestBlend = D3D12_BLEND_ONE; }        /* additive */
    else if (additive == 0) { rt->SrcBlend = D3D12_BLEND_DEST_COLOR; rt->DestBlend = D3D12_BLEND_ZERO; }       /* MULT     */
    else if (additive == 3) { rt->SrcBlend = D3D12_BLEND_SRC_ALPHA;  rt->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; } /* refl alpha */
    rt->BlendOp = D3D12_BLEND_OP_ADD;
    /* Preserve the destination (backbuffer) alpha: out.a = dst.a. The scene
     * arrives opaque (a=1); the reflection shader emits its Fresnel weight in
     * alpha as the COLOR src-blend factor, but that must NOT be written back to
     * the backbuffer alpha -- doing so left the frame with a~0, which the
     * swapchain ignores on present (screen is correct) but a captured framedump
     * PNG renders as transparent -> a phantom "near-white washout". Keeping dst
     * alpha makes framedump-based verification match what the player sees. */
    rt->SrcBlendAlpha = D3D12_BLEND_ZERO; rt->DestBlendAlpha = D3D12_BLEND_ONE; rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN; pd.SampleDesc.Count = 1;
    d3d12_pso_crumb_set(additive ? "dxr_composite_add_ps" : "dxr_composite_ps",
                        pd.PS.pShaderBytecode, pd.PS.BytecodeLength);
    hr = ID3D12Device_CreateGraphicsPipelineState((ID3D12Device *)g_dxr.device5, &pd,
            &IID_ID3D12PipelineState, (void **)&pso);
    d3d12_pso_crumb_clear();
    if (FAILED(hr)) { dxr_log("composite PSO FAILED (add=%d)", additive); return NULL; }
    return pso;
}

/* ---- Sun-shadow denoise (edge-aware à-trous, COMPUTE) --------------------- *
 * Multi-iteration edge-aware bilateral filter run on the sunvis UAV BEFORE the
 * composite, to kill the cone-jitter grain (heaviest on OVERCAST, whose 5x-wide
 * cone leaves blotches on cars / guardrails that a single pass can't reach). Done
 * as a compute pass: sunvis is already a UAV, and depth/gbuf are already left in
 * the compute-read state by d3d12_priv_scene_inputs, so this needs no RTV heap
 * and no extra resource transitions. Ping-pongs sunvis <-> a scratch R32F UAV for
 * N iterations at doubling à-trous step (1,2,4,...); the final buffer feeds the
 * plain MULT composite. Gated by TD5RE_RT_DENOISE (iterations, 0=off);
 * TD5RE_RT_DENOISE_EDGE (default 1.0) trades grain-kill vs edge sharpness. */
typedef struct { float rect[4]; float params[4]; float map[4]; float full[4]; } DxrDenoiseCB; /* rect=paneXYWH (mask space); params={step,radius,depthSigma,normalPow}; [round UA] map.x=shift, full=pane XYWH full-res */
/* [round UA] cs_rt_upsample constants (mirror of UpCB). */
typedef struct { float rect[4]; float neutral[4]; float half[4]; float params[4]; float depth[4]; } DxrUpsampleCB;

/* Cached knobs: iterations (0=off, clamped 0..4), edge = normal/depth sharpness.
 * [NIGHT SPECKLE 2026-08-10] Default 2 -> 3. At night the headlight-lit road and
 * the car body are lit almost entirely by the jittered RT passes (sun-shadow, GI,
 * dynamic light), so their under-sampled grain reads as heavy dot/speckle noise
 * against the dark ambient (invisible in daylight, where the base scene swamps
 * it). One more a-trous iteration doubles the smoothing footprint (compute-only,
 * ~sub-ms, no extra rays -> TDR-neutral) and clears the residual speckle the
 * 2-iter default left on the car + light pools. The reflection mask is capped at
 * 2 iters at the call site so glossy car reflections don't over-soften. */
static int   dxr_denoise_iters(void)
{ static int v = -1; if (v < 0) { const char *e = getenv("TD5RE_RT_DENOISE"); v = (e && e[0]) ? atoi(e) : 3; if (v < 0) v = 0; if (v > 4) v = 4; } return v; }
static float dxr_denoise_edge(void)
{ static float v = -1.0f; if (v < 0.0f) { const char *e = getenv("TD5RE_RT_DENOISE_EDGE"); v = (e && e[0]) ? (float)atof(e) : 1.0f; if (v < 0.05f) v = 0.05f; } return v; }

/* Build the compute root sig + both PSOs (R32F mask + RGBA16F color) once.
 * Returns 1 when the R32F PSO is ready (color PSO is best-effort). */
static int dxr_ensure_denoise_psos(void)
{
    D3D12_DESCRIPTOR_RANGE   r_mask, r_scene, r_dst;
    D3D12_ROOT_PARAMETER     params[4];
    D3D12_ROOT_SIGNATURE_DESC rsd;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    ID3D10Blob *sig = NULL, *err = NULL; HRESULT hr;

    if (g_dxr.denoise_pso && g_dxr.denoise_color_pso) return 1;

    if (!g_dxr.denoise_rs) {
        ZeroMemory(&r_mask, sizeof(r_mask));
        r_mask.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        r_mask.NumDescriptors = 1; r_mask.BaseShaderRegister = 0;   /* t0 src mask */
        r_mask.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        ZeroMemory(&r_scene, sizeof(r_scene));
        r_scene.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        r_scene.NumDescriptors = 2; r_scene.BaseShaderRegister = 1; /* t1 depth, t2 gbuf */
        r_scene.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        ZeroMemory(&r_dst, sizeof(r_dst));
        r_dst.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        r_dst.NumDescriptors = 1; r_dst.BaseShaderRegister = 0;     /* u0 dst mask */
        r_dst.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        ZeroMemory(params, sizeof(params));
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 1;
        params[0].DescriptorTable.pDescriptorRanges = &r_mask;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &r_scene;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &r_dst;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;    /* b0 DenoiseCB */
        params[3].Descriptor.ShaderRegister = 0;
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        ZeroMemory(&rsd, sizeof(rsd));
        rsd.NumParameters = 4; rsd.pParameters = params;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (FAILED(hr)) {
            dxr_log("denoise rootsig serialize 0x%08lX: %s", hr,
                    err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no blob)");
            if (err) ID3D10Blob_Release(err);
            return 0;
        }
        hr = ID3D12Device_CreateRootSignature((ID3D12Device *)g_dxr.device5, 0,
                ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void **)&g_dxr.denoise_rs);
        ID3D10Blob_Release(sig);
        if (err) ID3D10Blob_Release(err);
        if (FAILED(hr)) { dxr_log("denoise rootsig create 0x%08lX", hr); return 0; }
    }

    if (!g_dxr.denoise_pso) {
        ZeroMemory(&pd, sizeof(pd));
        pd.pRootSignature = g_dxr.denoise_rs;
        pd.CS.pShaderBytecode = SH_BC(cs_shadow_atrous); pd.CS.BytecodeLength = SH_LEN(cs_shadow_atrous);
        d3d12_pso_crumb_set("dxr_denoise_r32_cs", pd.CS.pShaderBytecode, pd.CS.BytecodeLength);
        hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)g_dxr.device5, &pd,
                &IID_ID3D12PipelineState, (void **)&g_dxr.denoise_pso);
        d3d12_pso_crumb_clear();
        if (FAILED(hr)) { dxr_log("denoise R32 CS PSO FAILED"); return 0; }
    }
    if (!g_dxr.denoise_color_pso) {   /* RGBA16F variant (light/reflection masks); best-effort */
        ZeroMemory(&pd, sizeof(pd));
        pd.pRootSignature = g_dxr.denoise_rs;
        pd.CS.pShaderBytecode = SH_BC(cs_color_atrous); pd.CS.BytecodeLength = SH_LEN(cs_color_atrous);
        d3d12_pso_crumb_set("dxr_denoise_color_cs", pd.CS.pShaderBytecode, pd.CS.BytecodeLength);
        hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)g_dxr.device5, &pd,
                &IID_ID3D12PipelineState, (void **)&g_dxr.denoise_color_pso);
        d3d12_pso_crumb_clear();
        if (FAILED(hr)) { dxr_log("denoise COLOR CS PSO FAILED"); }
    }
    return g_dxr.denoise_pso != NULL;
}

/* Run N à-trous iterations over ANY RT mask (ping-pong buf0<->buf1). Called after
 * the pass' DispatchRays UAV barrier, before restore_scene_inputs -- depth/gbuf
 * are still compute-readable and the mask is UAV. Tracked states keep the
 * transitions correct across frames regardless of final-buffer parity. Returns the
 * SRV heap slot of the FINAL denoised buffer (for the composite) and writes it to
 * *final_out. On any failure returns srv0 (undenoised passthrough). */
static UINT dxr_denoise_mask(ID3D12GraphicsCommandList *cl,
                             int paneX, int paneY, int paneW, int paneH, int shift, int iters,
                             ID3D12PipelineState *pso,
                             ID3D12Resource *buf0, D3D12_RESOURCE_STATES *s0, UINT uav0, UINT srv0,
                             ID3D12Resource *buf1, D3D12_RESOURCE_STATES *s1, UINT uav1, UINT srv1,
                             ID3D12Resource **final_out)
{
    ID3D12Resource *bufs[2];   D3D12_RESOURCE_STATES *st[2];
    UINT uav_slot[2], srv_slot[2];   int i;
    float edge = dxr_denoise_edge();
    /* [round UA] mask-space rect: the pane's quarter at half res. */
    int mX = paneX >> shift, mY = paneY >> shift;
    int mW = (paneW + (1 << shift) - 1) >> shift, mH = (paneH + (1 << shift) - 1) >> shift;
    if (iters <= 0 || !buf1 || !pso) { if (final_out) *final_out = buf0; return srv0; }
    bufs[0] = buf0; st[0] = s0; uav_slot[0] = uav0; srv_slot[0] = srv0;
    bufs[1] = buf1; st[1] = s1; uav_slot[1] = uav1; srv_slot[1] = srv1;

    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.denoise_rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, pso);

    for (i = 0; i < iters; i++) {
        int src = i & 1, dst = (i & 1) ^ 1;   /* 0->1,1->0,... : reads the raw mask first */
        DxrDenoiseCB dcb; D3D12_GPU_VIRTUAL_ADDRESS cbva;
        if (*st[src] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            dxr_barrier(cl, bufs[src], *st[src], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            *st[src] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        if (*st[dst] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            dxr_barrier(cl, bufs[dst], *st[dst], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            *st[dst] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        dcb.rect[0] = (float)mX; dcb.rect[1] = (float)mY; dcb.rect[2] = (float)mW; dcb.rect[3] = (float)mH;
        dcb.map[0] = (float)shift; dcb.map[1] = dcb.map[2] = dcb.map[3] = 0.0f;
        dcb.full[0] = (float)paneX; dcb.full[1] = (float)paneY; dcb.full[2] = (float)paneW; dcb.full[3] = (float)paneH;
        dcb.params[0] = (float)(1 << i);       /* à-trous step: 1,2,4,...           */
        dcb.params[1] = 2.0f;                  /* radius (taps/side) -> 5-tap kernel */
        dcb.params[2] = 3.0f / edge;           /* planar-depth tolerance mult (smaller = sharper) */
        dcb.params[3] = 8.0f * edge;           /* normal power (gentle -> curves smooth) */
        cbva = d3d12_priv_ring_cb(&dcb, (UINT)sizeof(dcb));
        if (!cbva) { if (final_out) *final_out = bufs[src]; return srv_slot[src]; }   /* bail: newest */
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 0, dxr_gpu(g_dxr.heap, srv_slot[src]));
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 1, dxr_gpu(g_dxr.heap, DXR_SLOT_DEPTH_SRV));
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 2, dxr_gpu(g_dxr.heap, uav_slot[dst]));
        ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 3, cbva);
        ID3D12GraphicsCommandList_Dispatch(cl, (UINT)((mW + 7) / 8), (UINT)((mH + 7) / 8), 1);
        dxr_uav_barrier(cl, bufs[dst]);
    }
    if (final_out) *final_out = bufs[iters & 1];   /* dst of the last iteration (UAV) */
    return srv_slot[iters & 1];
}

/* [round UA 2026-11-08] Upsample compute PSOs (share denoise_rs). Returns 1
 * when both exist; a failure latches so the half-res path is never tried
 * again (the passes then stay full-res, exactly as before). */
static int dxr_ensure_upsample_psos(void)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    HRESULT hr;
    if (g_dxr.upsample_pso && g_dxr.upsample_color_pso) return 1;
    if (g_dxr.upsample_failed) return 0;
    if (!dxr_ensure_denoise_psos() || !g_dxr.denoise_rs) { g_dxr.upsample_failed = 1; return 0; }
    if (!g_dxr.upsample_pso) {
        ZeroMemory(&pd, sizeof(pd));
        pd.pRootSignature = g_dxr.denoise_rs;
        pd.CS.pShaderBytecode = SH_BC(cs_rt_upsample); pd.CS.BytecodeLength = SH_LEN(cs_rt_upsample);
        d3d12_pso_crumb_set("dxr_upsample_r32_cs", pd.CS.pShaderBytecode, pd.CS.BytecodeLength);
        hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)g_dxr.device5, &pd,
                &IID_ID3D12PipelineState, (void **)&g_dxr.upsample_pso);
        d3d12_pso_crumb_clear();
        if (FAILED(hr)) { dxr_log("upsample R32 CS PSO FAILED 0x%08lX", hr); g_dxr.upsample_failed = 1; return 0; }
    }
    if (!g_dxr.upsample_color_pso) {
        ZeroMemory(&pd, sizeof(pd));
        pd.pRootSignature = g_dxr.denoise_rs;
        pd.CS.pShaderBytecode = SH_BC(cs_rt_upsample_color); pd.CS.BytecodeLength = SH_LEN(cs_rt_upsample_color);
        d3d12_pso_crumb_set("dxr_upsample_color_cs", pd.CS.pShaderBytecode, pd.CS.BytecodeLength);
        hr = ID3D12Device_CreateComputePipelineState((ID3D12Device *)g_dxr.device5, &pd,
                &IID_ID3D12PipelineState, (void **)&g_dxr.upsample_color_pso);
        d3d12_pso_crumb_clear();
        if (FAILED(hr)) { dxr_log("upsample COLOR CS PSO FAILED 0x%08lX", hr); g_dxr.upsample_failed = 1; return 0; }
    }
    return 1;
}

/* [round UA] Half-res mask (src, top-left quarter) -> full-res mask (dst, pane
 * rect). depth/gbuf must still be compute-readable (call before
 * restore_scene_inputs). Returns 1 when it ran. */
static int dxr_upsample_mask(ID3D12GraphicsCommandList *cl, ID3D12PipelineState *pso,
                             ID3D12Resource *src, D3D12_RESOURCE_STATES *s_src, UINT srv_src,
                             ID3D12Resource *dst, D3D12_RESOURCE_STATES *s_dst, UINT uav_dst,
                             int paneX, int paneY, int paneW, int paneH,
                             const float neutral[4], int nogbuf_neutral,
                             float depth_scale, float depth_bias)
{
    DxrUpsampleCB ucb; D3D12_GPU_VIRTUAL_ADDRESS cbva;
    if (!pso || !src || !dst) return 0;
    if (*s_src != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        dxr_barrier(cl, src, *s_src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        *s_src = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (*s_dst != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        dxr_barrier(cl, dst, *s_dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        *s_dst = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    ZeroMemory(&ucb, sizeof(ucb));
    ucb.rect[0] = (float)paneX; ucb.rect[1] = (float)paneY; ucb.rect[2] = (float)paneW; ucb.rect[3] = (float)paneH;
    memcpy(ucb.neutral, neutral, sizeof(ucb.neutral));
    ucb.half[0] = (float)(paneX >> 1); ucb.half[1] = (float)(paneY >> 1);
    ucb.half[2] = (float)((paneW + 1) >> 1); ucb.half[3] = (float)((paneH + 1) >> 1);
    ucb.params[0] = 0.05f;                 /* view-Z tolerance: 5 % of the distance */
    ucb.params[1] = 8.0f;                  /* normal power (same as the denoiser)   */
    ucb.params[3] = nogbuf_neutral ? 1.0f : 0.0f;
    ucb.depth[0] = depth_scale; ucb.depth[1] = depth_bias;
    cbva = d3d12_priv_ring_cb(&ucb, (UINT)sizeof(ucb));
    if (!cbva) return 0;
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.denoise_rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, pso);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 0, dxr_gpu(g_dxr.heap, srv_src));
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 1, dxr_gpu(g_dxr.heap, DXR_SLOT_DEPTH_SRV));
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 2, dxr_gpu(g_dxr.heap, uav_dst));
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 3, cbva);
    ID3D12GraphicsCommandList_Dispatch(cl, (UINT)((paneW + 7) / 8), (UINT)((paneH + 7) / 8), 1);
    dxr_uav_barrier(cl, dst);
    return 1;
}

void Backend_RTSetResolution(int shadow_half, int refl_half)
{
    g_dxr.res_shift[0] = shadow_half ? 1 : 0;
    g_dxr.res_shift[1] = refl_half ? 1 : 0;
}

/* Shared shadow/light pass: dispatch the raygen against the TLAS (reading depth +
 * G-buffer), then composite the mask over the pane. cb is the game's ShadowCB (b1)
 * or LightCB (b2). Returns 1 if it ran (caller skips the LOW march). */
/* mode: 0 = sun shadow, 1 = dynamic light, 2 = reflection. */
static int dxr_lighting_pass(const void *cb, UINT cb_size, int mode)
{
    d3d12_dxr_env e; d3d12_dxr_scene scene;
    ID3D12GraphicsCommandList  *cl; ID3D12GraphicsCommandList4 *cl4;
    ID3D12DescriptorHeap *heaps[1];
    D3D12_GPU_VIRTUAL_ADDRESS cbva;
    D3D12_DISPATCH_RAYS_DESC d;
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
    D3D12_VIEWPORT vp; D3D12_RECT sc;
    const float *f = (const float *)cb;
    int paneX, paneY, paneW, paneH; UINT raygen, cb_param;
    ID3D12Resource *mask; D3D12_RESOURCE_STATES *mask_state; UINT mask_srv; ID3D12PipelineState *comp;
    int shift;   /* [round UA] 0 = full-res trace, 1 = half-res (+ upsample) */

    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list4 || !e.frame_open || !g_dxr.tlas_valid) return 0;
    g_dxr.device5 = e.device5; g_dxr.list4 = e.list4;
    if (!dxr_ensure_init() || !dxr_ensure_masks(e.width, e.height)) return 0;
    if (mode == 2) {
        if (!dxr_ensure_p3_srvs()) return 0;
        if (!g_dxr.refl_pso) g_dxr.refl_pso = dxr_make_composite_pso(SH_BC(ps_ssr_rt), SH_LEN(ps_ssr_rt), 3);
        comp = g_dxr.refl_pso;
        { static int dbg = -1; static ID3D12PipelineState *s_rdbg;
          if (dbg < 0) { const char *ev = getenv("TD5RE_RT_REFLDBG"); dbg = (ev && ev[0] && ev[0] != '0') ? 1 : 0; }
          if (dbg) { if (!s_rdbg) s_rdbg = dxr_make_composite_pso(SH_BC(ps_ssr_rt), SH_LEN(ps_ssr_rt), 2);
                     if (s_rdbg) comp = s_rdbg; } }
    } else if (mode == 1) {
        if (!g_dxr.light_pso)  g_dxr.light_pso  = dxr_make_composite_pso(SH_BC(ps_light_rt),  SH_LEN(ps_light_rt),  1);
        comp = g_dxr.light_pso;
    } else if (mode == 3) {
        /* [P4] GI: rgen_ao writes the FINAL multiplier, composite MULT (reuse the
         * shadow composite PSO, which just multiplies rgb by the mask). */
        if (!g_dxr.shadow_pso) g_dxr.shadow_pso = dxr_make_composite_pso(SH_BC(ps_shadow_rt), SH_LEN(ps_shadow_rt), 0);
        comp = g_dxr.shadow_pso;
    } else {
        if (!g_dxr.shadow_pso) g_dxr.shadow_pso = dxr_make_composite_pso(SH_BC(ps_shadow_rt), SH_LEN(ps_shadow_rt), 0);
        comp = g_dxr.shadow_pso;
        /* Debug: opaque grayscale mask (TD5RE_RT_MASK) -- shadow pass only. */
        { static int dbg = -1; static ID3D12PipelineState *s_dbgpso;
          if (dbg < 0) { const char *ev = getenv("TD5RE_RT_MASK"); dbg = (ev && ev[0] && ev[0] != '0') ? 1 : 0; }
          if (dbg) { if (!s_dbgpso) s_dbgpso = dxr_make_composite_pso(SH_BC(ps_shadow_rt), SH_LEN(ps_shadow_rt), 2);
                     if (s_dbgpso) comp = s_dbgpso; } }
    }
    if (!comp) return 0;
    if (!d3d12_priv_scene_inputs(&scene)) return 0;   /* needs depth + gbuffer; transitions them */
    cl = e.list; cl4 = e.list4;
    /* [round UA] GPU per-pass stamps (TD5RE_RT_TIMESTAMPS=2). */
    static const char *const k_ts_pre[4]   = { "pre.shadow", "pre.light", "pre.refl", "pre.gi" };
    static const char *const k_ts_trace[4] = { "rt.shadow.trace", "rt.light.trace", "rt.refl.trace", "rt.gi.trace" };
    static const char *const k_ts_dn[4]    = { "rt.shadow.denoise", "rt.light.denoise", "rt.refl.denoise", "rt.gi.denoise" };
    static const char *const k_ts_comp[4]  = { "rt.shadow.comp", "rt.light.comp", "rt.refl.comp", "rt.gi.comp" };
    Backend_RTStamp(k_ts_pre[mode & 3]);

    /* depth SRV (R32_FLOAT) t1 / gbuffer SRV (R8G8B8A8) t2 into the DXR heap. */
    ZeroMemory(&srvd, sizeof(srvd)); srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srvd.Texture2D.MipLevels = 1;
    srvd.Format = DXGI_FORMAT_R32_FLOAT;
    dxr_table_guard(DXR_SLOT_DEPTH_SRV, (UINT64)(uintptr_t)scene.depth);
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, scene.depth, &srvd, dxr_cpu(g_dxr.heap, DXR_SLOT_DEPTH_SRV));
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dxr_table_guard(DXR_SLOT_GBUF_SRV, (UINT64)(uintptr_t)scene.gbuffer);
    ID3D12Device_CreateShaderResourceView((ID3D12Device *)g_dxr.device5, scene.gbuffer, &srvd, dxr_cpu(g_dxr.heap, DXR_SLOT_GBUF_SRV));

    /* Pane rect from the CB. Shadow/SSR: vpX/Y=misc.y/z (idx17,18), paneW=params.w(27),
     * paneH=params2.x(28). Light: vpX/Y=misc.z/w (idx18,19), paneW=ext.y(21), paneH=ext.z(22). */
    if (mode == 1) { paneX = (int)f[18]; paneY = (int)f[19]; paneW = (int)f[21]; paneH = (int)f[22]; }
    else           { paneX = (int)f[17]; paneY = (int)f[18]; paneW = (int)f[27]; paneH = (int)f[28]; }
    if (paneW <= 0 || paneH <= 0) { paneX = 0; paneY = 0; paneW = e.width; paneH = e.height; }
    /* [round UA] Half-res only when the upsample pipeline exists (else the
     * composite would read an unfilled full-res mask). Pane origin/size are
     * the full-res numbers; the dispatch below covers ceil(W/2) x ceil(H/2). */
    shift = g_dxr.res_shift[mode == 2 ? 1 : 0];
    if (shift && !dxr_ensure_upsample_psos()) shift = 0;

    cbva = d3d12_priv_ring_cb(cb, cb_size);
    if (!cbva) { d3d12_priv_restore_scene_inputs(); return 0; }

    switch (mode) {
    case 2:  mask = g_dxr.reflcol;  mask_state = &g_dxr.reflcol_state;  mask_srv = DXR_SLOT_REFLCOL_SRV;  raygen = DXR_RAYGEN_REFL;   cb_param = 3; break;
    case 1:  mask = g_dxr.lightcol; mask_state = &g_dxr.lightcol_state; mask_srv = DXR_SLOT_LIGHTCOL_SRV; raygen = DXR_RAYGEN_LIGHT;  cb_param = 2; break;
    case 3:  mask = g_dxr.gi;       mask_state = &g_dxr.gi_state;       mask_srv = DXR_SLOT_GI_SRV;       raygen = DXR_RAYGEN_AO;     cb_param = 1; break;  /* [P4] AO reuses ShadowCB layout (camera reconstruct) */
    default: mask = g_dxr.sunvis;   mask_state = &g_dxr.sunvis_state;   mask_srv = DXR_SLOT_SUNVIS_SRV;   raygen = DXR_RAYGEN_SHADOW; cb_param = 1; break;
    }
    if (*mask_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        dxr_barrier(cl, mask, *mask_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        *mask_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    heaps[0] = g_dxr.heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.global_rs);
    ID3D12GraphicsCommandList4_SetPipelineState1(cl4, g_dxr.so);
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, cb_param, cbva);  /* b1 shadow / b2 light / b3 ssr */
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 4, dxr_gpu(g_dxr.heap, DXR_SLOT_TABLE_BASE));
    /* [P3] bindless texture table (param 5) -> heap slot 16. Bound for every pass
     * (only chit_refl references it; harmless for shadow/light). */
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 5, dxr_gpu(g_dxr.heap, DXR_BINDLESS_BASE));
    { UINT rc[4]; rc[0] = (UINT)shift; rc[1] = rc[2] = rc[3] = 0;   /* [round UA] b4 RTScaleCB */
      ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 6, 4, rc, 0); }
    ZeroMemory(&d, sizeof(d));
    d.RayGenerationShaderRecord.StartAddress = g_dxr.sbt_va + DXR_SBT_RAYGEN_OFF + (UINT64)raygen * DXR_SBT_RAYGEN_STRIDE;
    d.RayGenerationShaderRecord.SizeInBytes  = DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StartAddress  = g_dxr.sbt_va + DXR_SBT_MISS_OFF;
    d.MissShaderTable.SizeInBytes   = (UINT64)DXR_MISS_COUNT * DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StrideInBytes = DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StartAddress    = g_dxr.sbt_va + DXR_SBT_HITGROUP_OFF;
    d.HitGroupTable.SizeInBytes     = (UINT64)DXR_HITGROUP_COUNT * DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StrideInBytes   = DXR_SHADER_ID_SIZE;
    d.Width  = (UINT)((paneW + (1 << shift) - 1) >> shift);
    d.Height = (UINT)((paneH + (1 << shift) - 1) >> shift);
    d.Depth  = 1;
    ID3D12GraphicsCommandList4_DispatchRays(cl4, &d);
    dxr_uav_barrier(cl, mask);
    Backend_NoteRTMark(mode == 2 ? "dispatch_refl" : mode == 1 ? "dispatch_light" : "dispatch_shadow");
    Backend_RTStamp(k_ts_trace[mode & 3]);

    /* [denoise] Edge-aware à-trous over the just-written mask, while depth/gbuf are
     * still compute-readable (before restore). Applies to every jittered pass:
     * shadow + GI (R32F), dynamic-light + reflection (RGBA16F). Redirect the
     * composite to whichever ping-pong buffer holds the denoised result.
     * [round UA 2026-11-08] Table-driven (one pair of ping-pong buffers per
     * pass) so the half-res path can follow the denoise with the 2x upsample
     * into the OTHER buffer of the pair. Full-res behaviour is unchanged:
     * same iterations, same buffers, same final selection. */
    {
        struct {
            ID3D12Resource *b[2]; D3D12_RESOURCE_STATES *st[2]; UINT uav[2], srv[2];
            ID3D12PipelineState *dn, *up; int iter_cap; float neutral[4]; int ngn;
        } P;
        int iters = dxr_denoise_iters(), have_dn;
        ID3D12Resource *final = mask; int fi = 0;
        ZeroMemory(&P, sizeof(P));
        switch (mode) {
        case 0: P.b[0] = g_dxr.sunvis;   P.st[0] = &g_dxr.sunvis_state;   P.uav[0] = DXR_SLOT_SUNVIS_UAV;   P.srv[0] = DXR_SLOT_SUNVIS_SRV;
                P.b[1] = g_dxr.sunvis2;  P.st[1] = &g_dxr.sunvis2_state;  P.uav[1] = DXR_SLOT_SUNVIS2_UAV;  P.srv[1] = DXR_SLOT_SUNVIS2_SRV;
                P.dn = g_dxr.denoise_pso; P.up = g_dxr.upsample_pso; P.iter_cap = 4;
                P.neutral[0] = 1.0f; P.ngn = 1; break;
        case 3: P.b[0] = g_dxr.gi;       P.st[0] = &g_dxr.gi_state;       P.uav[0] = DXR_SLOT_GI_UAV;       P.srv[0] = DXR_SLOT_GI_SRV;
                P.b[1] = g_dxr.gi2;      P.st[1] = &g_dxr.gi2_state;      P.uav[1] = DXR_SLOT_GI2_UAV;      P.srv[1] = DXR_SLOT_GI2_SRV;
                P.dn = g_dxr.denoise_pso; P.up = g_dxr.upsample_pso; P.iter_cap = 4;
                P.neutral[0] = 1.0f; P.ngn = 1; break;
        case 1: P.b[0] = g_dxr.lightcol; P.st[0] = &g_dxr.lightcol_state; P.uav[0] = DXR_SLOT_LIGHTCOL_UAV; P.srv[0] = DXR_SLOT_LIGHTCOL_SRV;
                P.b[1] = g_dxr.lightcol2;P.st[1] = &g_dxr.lightcol2_state;P.uav[1] = DXR_SLOT_LIGHTCOL2_UAV;P.srv[1] = DXR_SLOT_LIGHTCOL2_SRV;
                P.dn = g_dxr.denoise_color_pso; P.up = g_dxr.upsample_color_pso; P.iter_cap = 4;
                P.ngn = 0; break;   /* sky -> 0; rgen_light still lights no-G-buffer pixels */
        default:/* 2 */
                P.b[0] = g_dxr.reflcol;  P.st[0] = &g_dxr.reflcol_state;  P.uav[0] = DXR_SLOT_REFLCOL_UAV;  P.srv[0] = DXR_SLOT_REFLCOL_SRV;
                P.b[1] = g_dxr.reflcol2; P.st[1] = &g_dxr.reflcol2_state; P.uav[1] = DXR_SLOT_REFLCOL2_UAV; P.srv[1] = DXR_SLOT_REFLCOL2_SRV;
                P.dn = g_dxr.denoise_color_pso; P.up = g_dxr.upsample_color_pso;
                /* [NIGHT SPECKLE 2026-08-10] Cap reflection denoise at 2
                 * iters: the wider footprint that de-speckles shadow/GI/
                 * light would over-soften a glossy car reflection into a
                 * smear. Reflections carry only 1 ray but are a sharp
                 * mirror signal, not stochastic grain. */
                P.iter_cap = 2;
                P.ngn = 1; break;
        }
        if (iters > P.iter_cap) iters = P.iter_cap;
        /* [round UA] At half res every à-trous step spans 2 full pixels, so one
         * iteration fewer keeps the same screen footprint (1,2 half = 2,4 full). */
        if (shift && iters > 1) iters--;
        have_dn = iters > 0 && dxr_ensure_denoise_psos() && P.dn;
        if (have_dn) {
            mask_srv = dxr_denoise_mask(cl, paneX,paneY,paneW,paneH, shift, iters, P.dn,
                        P.b[0], P.st[0], P.uav[0], P.srv[0],
                        P.b[1], P.st[1], P.uav[1], P.srv[1], &final);
        } else {
            final = P.b[0]; mask_srv = P.srv[0];
        }
        fi = (final == P.b[1]) ? 1 : 0;
        if (shift) {
            /* half-res result in b[fi] -> full-res into b[fi^1] */
            if (dxr_upsample_mask(cl, P.up, P.b[fi], P.st[fi], P.srv[fi],
                                  P.b[fi ^ 1], P.st[fi ^ 1], P.uav[fi ^ 1],
                                  paneX, paneY, paneW, paneH, P.neutral, P.ngn, f[15], f[16])) {
                fi ^= 1; final = P.b[fi]; mask_srv = P.srv[fi];
            }
        }
        mask = final;
        mask_state = P.st[fi];
        if (mode == 0) g_dxr.sunvis_final = final;
    }

    Backend_RTStamp(k_ts_dn[mode & 3]);
    d3d12_priv_restore_scene_inputs();
    if (*mask_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
        dxr_barrier(cl, mask, *mask_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        *mask_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    /* Composite over the pane (color-only RT; MULT for shadow, additive for light). */
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &e.rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, g_dxr.blit_rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, comp);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 0, dxr_gpu(g_dxr.heap, mask_srv));
    vp.TopLeftX = (float)paneX; vp.TopLeftY = (float)paneY; vp.Width = (float)paneW; vp.Height = (float)paneH;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    sc.left = paneX; sc.top = paneY; sc.right = paneX + paneW; sc.bottom = paneY + paneH;
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);
    Backend_RTStamp(k_ts_comp[mode & 3]);

    d3d12_priv_end_rt_pass();   /* restore RTV+DSV + invalidate backend draw cache */
    return 1;
}

int d3d12_dxr_shadow_pass(const ShadowCB *cb) { return cb ? dxr_lighting_pass(cb, sizeof(ShadowCB), 0) : 0; }
/* [P4] Sky-visibility GI: AO raygen writes the final multiplier, composited MULT.
 * Reuses the ShadowCB layout (camera reconstruction); the game packs the AO params
 * (K = params2.z, TMax = sun.w, floor = misc.w) into a fresh ShadowCB. */
int d3d12_dxr_gi_pass(const ShadowCB *cb) { return cb ? dxr_lighting_pass(cb, sizeof(ShadowCB), 3) : 0; }

/* [RT2-P3] Expose the sun-visibility mask for the translucent shadow-receive
 * path. The shadow pass leaves it in PIXEL_SHADER_RESOURCE state (dxr_lighting_
 * pass), so translucent draws later in the frame can sample it directly. Ready
 * only when the shadow pass ran this frame (state == PSR) so the backend never
 * binds a UAV-state mask. Returns NULL / 0 otherwise. */
/* sunvis_final = the denoised result (sunvis or the à-trous scratch sunvis2);
 * falls back to sunvis when denoise is off. */
ID3D12Resource *d3d12_dxr_sunvis_resource(void) { return g_dxr.sunvis_final ? g_dxr.sunvis_final : g_dxr.sunvis; }
int d3d12_dxr_sunvis_ready(void)
{
    ID3D12Resource *r = g_dxr.sunvis_final ? g_dxr.sunvis_final : g_dxr.sunvis;
    D3D12_RESOURCE_STATES s = (r == g_dxr.sunvis2) ? g_dxr.sunvis2_state : g_dxr.sunvis_state;
    return r != NULL && s == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}
int d3d12_dxr_light_pass(const LightCB *cb)   { return cb ? dxr_lighting_pass(cb, sizeof(LightCB), 1)  : 0; }
int d3d12_dxr_ssr_pass(const SSRCB *cb)       { return cb ? dxr_lighting_pass(cb, sizeof(SSRCB), 2)    : 0; }

/* ---- RT loading-screen warmup (2026-08-08) -------------------------------- *
 * See the wrapper.h header comment. Front-loads every first-frame RT cost onto
 * the loading screen so the first race frame is cheap. Prevents the frame-1 TDR
 * seen on slower GPUs (RTX 3070). */

int Backend_RTWarmupPending(void)
{
    UINT i; int n = 0;
    if (g_dxr.disabled || !g_dxr.device5) return 0;
    for (i = 0; i < DXR_MAX_MESHES; i++) {
        const DxrMesh *m = &g_dxr.meshes[i];
        if (m->used && (!m->built || m->needs_copy)) n++;
    }
    return n;
}

void Backend_RTWarmupBegin(void)
{
    d3d12_dxr_env e;
    ID3D12GraphicsCommandList  *cl;
    ID3D12GraphicsCommandList4 *cl4;
    ID3D12DescriptorHeap *heaps[1];
    D3D12_DISPATCH_RAYS_DESC d;

    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list4 || !e.frame_open) return;
    g_dxr.device5 = e.device5; g_dxr.list4 = e.list4;

    /* Pipeline objects: state object, SBT, heap, blit PSO, bindless fallback. */
    if (!dxr_ensure_init()) return;

    /* Mask + output UAV textures (swapchain-sized) so the first lighting frame
     * doesn't allocate them. */
    dxr_ensure_output(e.width, e.height);
    dxr_ensure_masks(e.width, e.height);

    /* Every composite PSO the deferred passes lazily create on their first frame
     * (shadow=MULT, GI reuses shadow, light=additive, reflection=src-alpha). PSO
     * creation only needs the device + root sig + shader bytecode -- no render
     * context -- so it is safe to force here. */
    if (!g_dxr.shadow_pso) g_dxr.shadow_pso = dxr_make_composite_pso(SH_BC(ps_shadow_rt), SH_LEN(ps_shadow_rt), 0);
    if (!g_dxr.light_pso)  g_dxr.light_pso  = dxr_make_composite_pso(SH_BC(ps_light_rt),  SH_LEN(ps_light_rt),  1);
    if (!g_dxr.refl_pso)   g_dxr.refl_pso   = dxr_make_composite_pso(SH_BC(ps_ssr_rt),    SH_LEN(ps_ssr_rt),    3);
    dxr_ensure_p3_srvs();       /* reflection VB/IB/GeoRecord SRVs */
    dxr_ensure_denoise_psos();  /* à-trous compute PSOs (best-effort) */
    /* [round F FC item 5] the half-res upsample PSOs (LIGHTING MEDIUM's first frame compiled them) and the
     * G-buffer texture: created here, before the race, like the PSOs above. TD5RE_RT_COLD_PREWARM=0 = old. */
    {
        const char *pe = getenv("TD5RE_RT_COLD_PREWARM");
        if (!(pe && pe[0] == '0')) {
            dxr_ensure_upsample_psos();
            d3d12_priv_gbuffer_prewarm();
        }
    }

    /* Force RT-pipeline DRIVER RESIDENCY now: the first DispatchRays against the
     * state object is where the driver finalizes/pages the RT shaders, a stall
     * that (stacked on frame 1's BLAS wave) blew the TDR watchdog on the 3070.
     * Dispatch the smoke raygen (rgen record 0 -- issues no TraceRay, needs no
     * TLAS or scene inputs) at a tiny 8x8 tile into the output UAV; result is
     * discarded. Mirrors d3d12_dxr_smoke_blit's dispatch minus the blit. */
    cl = e.list; cl4 = e.list4;
    if (g_dxr.output && g_dxr.so && g_dxr.sbt_va) {
        if (g_dxr.out_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            dxr_barrier(cl, g_dxr.output, g_dxr.out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            g_dxr.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        heaps[0] = g_dxr.heap;
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
        ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.global_rs);
        ID3D12GraphicsCommandList4_SetPipelineState1(cl4, g_dxr.so);
        ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 0, g_dxr.sbt_va); /* b0 (unused by smoke) */
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 4, dxr_gpu(g_dxr.heap, DXR_SLOT_TABLE_BASE));
        ZeroMemory(&d, sizeof(d));
        d.RayGenerationShaderRecord.StartAddress = g_dxr.sbt_va + DXR_SBT_RAYGEN_OFF; /* rgen_smoke */
        d.RayGenerationShaderRecord.SizeInBytes  = DXR_SHADER_ID_SIZE;
        d.Width = 8; d.Height = 8; d.Depth = 1;
        ID3D12GraphicsCommandList4_DispatchRays(cl4, &d);
        dxr_uav_barrier(cl, g_dxr.output);
    }
    Backend_NoteRTMark("rt_warmup_begin");
    dxr_log("warmup begin: pipeline + PSOs + residency dispatch ready");
}

void Backend_RTWarmupStep(void)
{
    d3d12_dxr_env e;
    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list || !e.list4 || !e.frame_open) return;
    if (!g_dxr.inited) return;
    /* One bounded BLAS build chunk (copy staged VB/IB + build BLASes) into the
     * current frame's list. The race path caps only by tri budget (500k/frame),
     * but a dense track's scenery is many SMALL meshes whose total is under that
     * budget -- so it would all build in one submit. Cap the mesh COUNT per warmup
     * frame too, so the wave spreads over several fence-throttled loading frames
     * and each frame's GPU work stays trivially under the TDR watchdog even on a
     * slow card. Restored to 0 (unlimited) after, so the race path is unchanged. */
    g_dxr.blas_build_cap = DXR_WARMUP_MESHES_PER_FRAME;
    dxr_build_pending(e.list, e.list4);
    g_dxr.blas_build_cap = 0;
    Backend_NoteRTMark("rt_warmup_step");
}

/* [round Y YI item 3] Loading-screen warmup, last step: the BLAS wave is drained,
 * the game has just built a real TLAS (Backend_RTSceneBegin/Instance/End on its
 * actual scene) and set a tiny 8x8 view. Dispatch ONE primary-ray trace
 * (rgen_debug: TraceRay against the TLAS through the miss shaders and the hit
 * group's closest-hit / any-hit) into the output UAV and discard it. Before this
 * the warmup's only DispatchRays was rgen_smoke, which issues no TraceRay, so the
 * first race frame still paid the TLAS buffer allocation (both parities), the
 * first traversal and the first hit-shader execution, plus the half-res upsample
 * PSOs on first use. Same dispatch as Backend_RTDebugView minus the blit. */
/* Bind EVERY global root argument for a primary-ray (DXR_RAYGEN_DEBUG) dispatch: b0 = the
 * view, the fixed table (4) and the bindless table (5), and zeroed b1 / b2 / b3 / b4. The hit
 * and miss shaders the debug raygen reaches read more than b0: chit_refl and miss_refl read the
 * reflection constants (b3 sr_sun / sr_params) and chit_refl the bindless pages, and an unbound
 * root CBV hung the GPU (DXGI_ERROR_DEVICE_HUNG, round Y YI warmup trace, 4e4ab0cd). Zeroed
 * constants: sr_sun.w = 0 -> no sun shadow ray from a hit, so the trace stays at depth 1.
 * [round Z ZD item 3a] shared by Backend_RTWarmupTrace and Backend_RTDebugView (which bound only
 * b0 + table 4, the same bug). Returns 0 when the zero buffer cannot be allocated (no dispatch). */
static int dxr_bind_primary_ray_args(ID3D12GraphicsCommandList *cl, D3D12_GPU_VIRTUAL_ADDRESS cbva)
{
    static const unsigned char k_zero[sizeof(LightCB) > sizeof(SSRCB)
                                      ? (sizeof(LightCB) > sizeof(ShadowCB) ? sizeof(LightCB) : sizeof(ShadowCB))
                                      : (sizeof(SSRCB) > sizeof(ShadowCB) ? sizeof(SSRCB) : sizeof(ShadowCB))];
    D3D12_GPU_VIRTUAL_ADDRESS zva = d3d12_priv_ring_cb(k_zero, (UINT)sizeof(k_zero));
    UINT rc[4] = { 0, 0, 0, 0 };
    if (!zva) return 0;
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 0, cbva);   /* b0 view     */
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 1, zva);    /* b1 ShadowCB */
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 2, zva);    /* b2 LightCB  */
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 3, zva);    /* b3 SSRCB    */
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 4, dxr_gpu(g_dxr.heap, DXR_SLOT_TABLE_BASE));
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 5, dxr_gpu(g_dxr.heap, DXR_BINDLESS_BASE));
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 6, 4, rc, 0);   /* b4 RTScaleCB */
    return 1;
}

void Backend_RTWarmupTrace(void)
{
    d3d12_dxr_env e;
    ID3D12GraphicsCommandList  *cl;
    ID3D12GraphicsCommandList4 *cl4;
    ID3D12DescriptorHeap *heaps[1];
    D3D12_GPU_VIRTUAL_ADDRESS cbva;
    D3D12_DISPATCH_RAYS_DESC d;
    int pw, ph;

    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list4 || !e.frame_open) return;
    if (!g_dxr.inited) return;
    g_dxr.device5 = e.device5; g_dxr.list4 = e.list4;
    (void)dxr_ensure_upsample_psos();   /* half-res (MEDIUM) composite path, first use */
    if (!g_dxr.tlas_valid || !g_dxr.have_view) return;
    if (!dxr_ensure_output(e.width, e.height) || !g_dxr.output) return;
    cl = e.list; cl4 = e.list4;
    pw = (int)g_dxr.view.paneSize[0]; ph = (int)g_dxr.view.paneSize[1];
    if (pw <= 0 || ph <= 0 || pw > 64 || ph > 64) { pw = 8; ph = 8; }

    cbva = d3d12_priv_ring_cb(&g_dxr.view, (UINT)sizeof(g_dxr.view));
    if (!cbva) return;
    if (g_dxr.out_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        dxr_barrier(cl, g_dxr.output, g_dxr.out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g_dxr.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    heaps[0] = g_dxr.heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.global_rs);
    ID3D12GraphicsCommandList4_SetPipelineState1(cl4, g_dxr.so);
    if (!dxr_bind_primary_ray_args(cl, cbva)) return;
    ZeroMemory(&d, sizeof(d));
    d.RayGenerationShaderRecord.StartAddress = g_dxr.sbt_va + DXR_SBT_RAYGEN_OFF + (UINT64)DXR_RAYGEN_DEBUG * DXR_SBT_RAYGEN_STRIDE;
    d.RayGenerationShaderRecord.SizeInBytes  = DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StartAddress  = g_dxr.sbt_va + DXR_SBT_MISS_OFF;
    d.MissShaderTable.SizeInBytes   = (UINT64)DXR_MISS_COUNT * DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StrideInBytes = DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StartAddress    = g_dxr.sbt_va + DXR_SBT_HITGROUP_OFF;
    d.HitGroupTable.SizeInBytes     = (UINT64)DXR_HITGROUP_COUNT * DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StrideInBytes   = DXR_SHADER_ID_SIZE;
    d.Width = (UINT)pw; d.Height = (UINT)ph; d.Depth = 1;
    ID3D12GraphicsCommandList4_DispatchRays(cl4, &d);
    dxr_uav_barrier(cl, g_dxr.output);
    /* The view was a warmup view: drop it so nothing reads it before the race's
     * first td5_rt_frame sets the real one. */
    g_dxr.have_view = 0;
    Backend_NoteRTMark("rt_warmup_trace");
    dxr_log("warmup trace: TLAS + %dx%d primary-ray dispatch recorded", pw, ph);
}

void Backend_RTDebugView(void)
{
    d3d12_dxr_env e;
    ID3D12GraphicsCommandList  *cl;
    ID3D12GraphicsCommandList4 *cl4;
    ID3D12DescriptorHeap *heaps[1];
    D3D12_GPU_VIRTUAL_ADDRESS cbva;
    D3D12_DISPATCH_RAYS_DESC d;
    D3D12_VIEWPORT vp; D3D12_RECT sc;
    int pw, ph;

    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list4 || !e.frame_open) return;
    if (!g_dxr.tlas_valid || !g_dxr.have_view) return;
    g_dxr.device5 = e.device5; g_dxr.list4 = e.list4;
    if (!dxr_ensure_init() || !dxr_ensure_output(e.width, e.height)) return;
    cl = e.list; cl4 = e.list4;
    pw = (int)g_dxr.view.paneSize[0]; ph = (int)g_dxr.view.paneSize[1];
    if (pw <= 0 || ph <= 0) { pw = e.width; ph = e.height; }

    cbva = d3d12_priv_ring_cb(&g_dxr.view, (UINT)sizeof(g_dxr.view));
    if (!cbva) return;

    if (g_dxr.out_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        dxr_barrier(cl, g_dxr.output, g_dxr.out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g_dxr.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    heaps[0] = g_dxr.heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.global_rs);
    ID3D12GraphicsCommandList4_SetPipelineState1(cl4, g_dxr.so);
    if (!dxr_bind_primary_ray_args(cl, cbva)) return;   /* [round Z ZD item 3a] all 7 root args */
    {
        static int s_logged;
        if (!s_logged) { s_logged = 1; dxr_log("debug view: primary-ray dispatch with every root argument bound"); }
    }

    ZeroMemory(&d, sizeof(d));
    d.RayGenerationShaderRecord.StartAddress = g_dxr.sbt_va + DXR_SBT_RAYGEN_OFF + (UINT64)DXR_RAYGEN_DEBUG * DXR_SBT_RAYGEN_STRIDE;
    d.RayGenerationShaderRecord.SizeInBytes  = DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StartAddress  = g_dxr.sbt_va + DXR_SBT_MISS_OFF;
    d.MissShaderTable.SizeInBytes   = (UINT64)DXR_MISS_COUNT * DXR_SHADER_ID_SIZE;
    d.MissShaderTable.StrideInBytes = DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StartAddress    = g_dxr.sbt_va + DXR_SBT_HITGROUP_OFF;
    d.HitGroupTable.SizeInBytes     = (UINT64)DXR_HITGROUP_COUNT * DXR_SHADER_ID_SIZE;
    d.HitGroupTable.StrideInBytes   = DXR_SHADER_ID_SIZE;
    d.Width = (UINT)pw; d.Height = (UINT)ph; d.Depth = 1;
    ID3D12GraphicsCommandList4_DispatchRays(cl4, &d);
    dxr_uav_barrier(cl, g_dxr.output);
    Backend_NoteRTMark("dispatch_debug");

    /* Blit the output over the pane rect. */
    dxr_barrier(cl, g_dxr.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g_dxr.out_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &e.rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, g_dxr.blit_rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, g_dxr.blit_pso);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 0, dxr_gpu(g_dxr.heap, DXR_SLOT_BLIT_SRV));
    vp.TopLeftX = g_dxr.view.paneOrigin[0]; vp.TopLeftY = g_dxr.view.paneOrigin[1];
    vp.Width = (float)pw; vp.Height = (float)ph; vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    sc.left = (LONG)g_dxr.view.paneOrigin[0]; sc.top = (LONG)g_dxr.view.paneOrigin[1];
    sc.right = sc.left + pw; sc.bottom = sc.top + ph;
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);
    /* [round Z ZD item 3a] Hand the list back like the lighting composite does: the
     * scene keeps drawing after this blit, and without the restore its next draws ran
     * on blit_rs / blit_pso with the backend's draw cache still believing its own root
     * signature was bound (access violation in the NVIDIA user-mode driver on the first
     * race frame with TD5RE_RT_DEBUGVIEW=1, round Z ZD launch). */
    d3d12_priv_end_rt_pass();
}

/* ---- [round UA 2026-11-08] RT pipeline compile OFF the race-load path ------
 * CreateStateObject is the single most expensive RT load step: 177 ms with a
 * WARM driver shader cache on an RTX 5070 Ti (round UA measurement), more on a
 * cold cache / slower CPU, and it used to run inside the race load (first
 * dxr_ensure_init). Backend_RTPrewarmAsync (called by the game once, in the
 * frontend, when LIGHTING is HIGH) compiles the global root signature + state
 * object on a worker thread. The thread touches ONLY g_dxr.global_rs and
 * g_dxr.so, and nothing on the main thread reads either before
 * dxr_ensure_init, which joins the thread first; shutdown / device change join
 * too. If the thread failed, ensure_init simply builds them itself. */
static HANDLE s_prewarm_thread;
static volatile LONG s_prewarm_ok;

static DWORD WINAPI dxr_prewarm_proc(LPVOID arg)
{
    (void)arg;
    if (!g_dxr.global_rs && !dxr_create_global_rs()) return 0;
    if (!g_dxr.so && !dxr_create_state_object()) return 0;
    InterlockedExchange(&s_prewarm_ok, 1);
    return 0;
}

static void dxr_prewarm_join(void)
{
    if (!s_prewarm_thread) return;
    WaitForSingleObject(s_prewarm_thread, INFINITE);
    CloseHandle(s_prewarm_thread);
    s_prewarm_thread = NULL;
    dxr_log("prewarm joined (ok=%ld)", (long)s_prewarm_ok);
}

void Backend_RTPrewarmAsync(void)
{
    if (g_dxr.disabled || !g_dxr.device5 || g_dxr.inited || s_prewarm_thread) return;
    if (g_dxr.global_rs && g_dxr.so) return;
    s_prewarm_ok = 0;
    s_prewarm_thread = CreateThread(NULL, 0, dxr_prewarm_proc, NULL, 0, NULL);
    dxr_log("prewarm: RT pipeline compile started on a worker thread (%s)",
            s_prewarm_thread ? "ok" : "CreateThread FAILED, will compile at race load");
}

static int dxr_ensure_init(void)
{
    if (g_dxr.inited) return 1;
    if (!g_dxr.device5) return 0;
    dxr_prewarm_join();
    if (!dxr_create_heap())        goto fail;
    dxr_write_null_tlas_srv(DXR_SLOT_TLAS_SRV);   /* valid descriptor before any TLAS */
    if (!dxr_fill_bindless_fallback()) goto fail; /* [P3] valid SRV in every bindless slot */
    if (!g_dxr.global_rs && !dxr_create_global_rs())   goto fail;   /* [round UA] may be prewarmed */
    if (!g_dxr.so && !dxr_create_state_object())       goto fail;
    if (!dxr_create_sbt())         goto fail;
    if (!dxr_create_blit())        goto fail;
    g_dxr.inited = 1;
    dxr_log("pipeline init OK (state object + SBT + heap + blit)");
    return 1;
fail:
    dxr_log("pipeline init FAILED");
    d3d12_dxr_shutdown();
    return 0;
}

/* ---- Phase 0 smoke: DispatchRays gradient + blit over the backbuffer -------- */

void d3d12_dxr_smoke_blit(void)
{
    d3d12_dxr_env e;
    ID3D12GraphicsCommandList  *cl;
    ID3D12GraphicsCommandList4 *cl4;
    ID3D12DescriptorHeap *heaps[1];
    D3D12_DISPATCH_RAYS_DESC d;
    D3D12_VIEWPORT vp;
    D3D12_RECT sc;

    d3d12_priv_env(&e);
    if (g_dxr.disabled || !e.device5 || !e.list4 || !e.frame_open) return;
    g_dxr.device5 = e.device5;
    g_dxr.list4   = e.list4;
    if (!dxr_ensure_init()) return;
    if (!dxr_ensure_output(e.width, e.height)) return;
    cl  = e.list;
    cl4 = e.list4;

    /* --- DispatchRays: fill the output UAV --- */
    if (g_dxr.out_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        dxr_barrier(cl, g_dxr.output, g_dxr.out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g_dxr.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    heaps[0] = g_dxr.heap;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, g_dxr.global_rs);
    ID3D12GraphicsCommandList4_SetPipelineState1(cl4, g_dxr.so);
    /* param 0 = b0 CBV (unused by rgen_smoke, but the RS declares it: bind the
     * SBT VA as a harmless valid CBV so the root arg is initialized). */
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(cl, 0, g_dxr.sbt_va);   /* b0 (unused) */
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 4, dxr_gpu(g_dxr.heap, DXR_SLOT_TABLE_BASE));

    ZeroMemory(&d, sizeof(d));
    d.RayGenerationShaderRecord.StartAddress = g_dxr.sbt_va + DXR_SBT_RAYGEN_OFF;
    d.RayGenerationShaderRecord.SizeInBytes  = DXR_SHADER_ID_SIZE;
    /* No miss / hit-group tables in Phase 0 (rgen_smoke issues no TraceRay). */
    d.Width = (UINT)e.width; d.Height = (UINT)e.height; d.Depth = 1;
    ID3D12GraphicsCommandList4_DispatchRays(cl4, &d);
    dxr_uav_barrier(cl, g_dxr.output);

    /* --- Blit the UAV over the current backbuffer --- */
    dxr_barrier(cl, g_dxr.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g_dxr.out_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &e.rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 1, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, g_dxr.blit_rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, g_dxr.blit_pso);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 0, dxr_gpu(g_dxr.heap, DXR_SLOT_BLIT_SRV));
    vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f; vp.Width = (float)e.width; vp.Height = (float)e.height;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    sc.left = 0; sc.top = 0; sc.right = e.width; sc.bottom = e.height;
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);
}

/* ---- teardown -------------------------------------------------------------- */

void d3d12_dxr_shutdown(void)
{
    int i;
    dxr_prewarm_join();   /* [round UA] the compile thread may still own so/global_rs */
    /* Meshes + pools + scratch (device-lost drill: everything torn down here). */
    for (i = 0; i < DXR_MAX_MESHES; i++) {
        DxrMesh *m = &g_dxr.meshes[i];
        if (m->blas)    { ID3D12Resource_Release(m->blas); m->blas = NULL; }
        if (m->staging) { ID3D12Resource_Release(m->staging); m->staging = NULL; }
        free(m->ranges); m->ranges = NULL;
        ZeroMemory(m, sizeof(*m));
    }
    for (i = 0; i < 2; i++) {
        if (g_dxr.tlas[i])        { ID3D12Resource_Release(g_dxr.tlas[i]);        g_dxr.tlas[i] = NULL; }
        if (g_dxr.inst_upload[i]) { ID3D12Resource_Release(g_dxr.inst_upload[i]); g_dxr.inst_upload[i] = NULL; }
    }
    if (g_dxr.tlas_scratch) { ID3D12Resource_Release(g_dxr.tlas_scratch); g_dxr.tlas_scratch = NULL; }
    if (g_dxr.blas_scratch) { ID3D12Resource_Release(g_dxr.blas_scratch); g_dxr.blas_scratch = NULL; }
    if (g_dxr.vb_pool)      { ID3D12Resource_Release(g_dxr.vb_pool);      g_dxr.vb_pool = NULL; }
    if (g_dxr.ib_pool)      { ID3D12Resource_Release(g_dxr.ib_pool);      g_dxr.ib_pool = NULL; }
    dxr_arena_shutdown();   /* [round F FC item 3] the BLAS / staging chunks (device idle here) */
    g_dxr.vb_cap = g_dxr.ib_cap = g_dxr.vb_used = g_dxr.ib_used = 0;
    g_dxr.blas_scratch_cap = g_dxr.tlas_scratch_cap = g_dxr.tlas_cap = 0;
    g_dxr.tlas_parity = 0; g_dxr.tlas_valid = 0;
    g_dxr.scene_open = 0; g_dxr.scene_inst = NULL; g_dxr.scene_count = 0;

    if (g_dxr.sunvis)    { ID3D12Resource_Release(g_dxr.sunvis);       g_dxr.sunvis = NULL; }
    if (g_dxr.sunvis2)   { ID3D12Resource_Release(g_dxr.sunvis2);      g_dxr.sunvis2 = NULL; }
    g_dxr.sunvis_final = NULL;
    if (g_dxr.lightcol)  { ID3D12Resource_Release(g_dxr.lightcol);     g_dxr.lightcol = NULL; }
    if (g_dxr.lightcol2) { ID3D12Resource_Release(g_dxr.lightcol2);    g_dxr.lightcol2 = NULL; }
    if (g_dxr.reflcol)   { ID3D12Resource_Release(g_dxr.reflcol);      g_dxr.reflcol = NULL; }
    if (g_dxr.reflcol2)  { ID3D12Resource_Release(g_dxr.reflcol2);     g_dxr.reflcol2 = NULL; }
    if (g_dxr.gi)        { ID3D12Resource_Release(g_dxr.gi);           g_dxr.gi = NULL; }
    if (g_dxr.gi2)       { ID3D12Resource_Release(g_dxr.gi2);          g_dxr.gi2 = NULL; }
    if (g_dxr.shadow_pso){ ID3D12PipelineState_Release(g_dxr.shadow_pso); g_dxr.shadow_pso = NULL; }
    if (g_dxr.denoise_pso){ ID3D12PipelineState_Release(g_dxr.denoise_pso); g_dxr.denoise_pso = NULL; }
    if (g_dxr.denoise_color_pso){ ID3D12PipelineState_Release(g_dxr.denoise_color_pso); g_dxr.denoise_color_pso = NULL; }
    if (g_dxr.denoise_rs) { ID3D12RootSignature_Release(g_dxr.denoise_rs); g_dxr.denoise_rs = NULL; }
    /* [round UA] half-res upsample PSOs (must not survive a device loss). */
    if (g_dxr.upsample_pso)       { ID3D12PipelineState_Release(g_dxr.upsample_pso);       g_dxr.upsample_pso = NULL; }
    if (g_dxr.upsample_color_pso) { ID3D12PipelineState_Release(g_dxr.upsample_color_pso); g_dxr.upsample_color_pso = NULL; }
    g_dxr.upsample_failed = 0;
    if (g_dxr.light_pso) { ID3D12PipelineState_Release(g_dxr.light_pso);  g_dxr.light_pso = NULL; }
    if (g_dxr.refl_pso)  { ID3D12PipelineState_Release(g_dxr.refl_pso);   g_dxr.refl_pso = NULL; }
    if (g_dxr.geo_buf)   { ID3D12Resource_Release(g_dxr.geo_buf); g_dxr.geo_buf = NULL; g_dxr.geo_mapped = NULL; }
    if (g_dxr.tex_fallback) { ID3D12Resource_Release(g_dxr.tex_fallback); g_dxr.tex_fallback = NULL; }
    g_dxr.bindless_ready = 0;
    ZeroMemory(g_dxr.bindless_res, sizeof(g_dxr.bindless_res));
    g_dxr.p3_srvs_ready = 0;
    g_dxr.mask_w = g_dxr.mask_h = 0;
    if (g_dxr.output)    { ID3D12Resource_Release(g_dxr.output);       g_dxr.output = NULL; }
    if (g_dxr.blit_pso)  { ID3D12PipelineState_Release(g_dxr.blit_pso);g_dxr.blit_pso = NULL; }
    if (g_dxr.blit_rs)   { ID3D12RootSignature_Release(g_dxr.blit_rs); g_dxr.blit_rs = NULL; }
    if (g_dxr.sbt)       { ID3D12Resource_Release(g_dxr.sbt);          g_dxr.sbt = NULL; }
    if (g_dxr.so)        { ID3D12StateObject_Release(g_dxr.so);        g_dxr.so = NULL; }
    if (g_dxr.global_rs) { ID3D12RootSignature_Release(g_dxr.global_rs);g_dxr.global_rs = NULL; }
    if (g_dxr.heap)      { ID3D12DescriptorHeap_Release(g_dxr.heap);   g_dxr.heap = NULL; }
    if (s_fixed_staging) { ID3D12DescriptorHeap_Release(s_fixed_staging); s_fixed_staging = NULL; }
    g_dxr.out_w = g_dxr.out_h = 0;
    g_dxr.sbt_va = 0;
    g_dxr.inited = 0;
    g_dxr.generation++;   /* device-lost: game re-feeds meshes (handles now stale) */
    /* device5/list4 are backend-owned; do not release here. */
}
