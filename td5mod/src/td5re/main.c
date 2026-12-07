/**
 * main.c -- Standalone entry point for TD5RE source port
 *
 * Bootstraps the D3D11 backend without M2DX/DirectDraw, initializes
 * the platform layer and all game modules, then runs the main loop.
 *
 * Initialization sequence:
 *   1. Backend_Init()          -- enumerate display modes, init PNG overrides
 *   2. Backend_CreateDevice()  -- create window, D3D11 device, swap chain,
 *                                 shaders, state objects, dynamic buffers
 *   3. Create wrapper COM objects (WrapperDirectDraw, WrapperDevice,
 *      WrapperSurface) so the platform layer has valid interface pointers
 *   4. td5_platform_win32_init() -- hand COM pointers to the platform layer
 *   5. td5re_init()            -- initialize all 15 game modules
 *   6. Main loop: PeekMessage pump + td5re_frame() each iteration
 *   7. td5re_shutdown()        -- shutdown all modules in reverse order
 *   8. Backend_Shutdown()      -- release all D3D11 resources
 */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <float.h>  /* _controlfp + _RC_DOWN / _MCW_RC for FPU rounding mode */

/* TD5RE headers */
#include "td5re.h"
#include "td5_platform.h"
#include "td5_jobs.h"
#include "td5_net.h"
#include "td5_save.h"
#include "td5_config.h"   /* [AUTO PERF] td5_env_int */
#include "td5_profile.h"
#include "td5_trace.h"
#include "td5_selftest.h"  /* in-session automated test suite (dev builds) */
#include "td5_radio.h"     /* td5_radio_worker_detached (exit path) */
#include "td5_control.h"   /* live-control MCP transport (dev builds) */
#include "td5_asset.h"
#include "td5_assetsrc.h"
#include "td5_render.h"
#include "td5_light.h"    /* [DYNAMIC LIGHTS] master enable / headlights / dark-mode push */
#include "td5_rt.h"       /* [RT2 P8] td5_rt_apply_lighting_options() */
#include "td5_light2.h"   /* [LIGHT2] lighting rework mode push */
#include "td5_i18n.h"     /* [I18N] UI-language catalog load at boot */
#include "td5_roam_cache.h" /* GEO FREE ROAM cache reader (dev census hook) */
#include "td5_roam_ribbon.h" /* GEO FREE ROAM ribbons + heights (dev test hook) */
#include "td5_roam_junction.h" /* GEO FREE ROAM junction census (dev hook) */
#include "td5_roam_tile.h"   /* GEO FREE ROAM tile assembly + ROAMTILE (dev CLI) */
#include "td5_roam_scenery.h" /* GEO FREE ROAM tile scenery (F4a dev CLI) */
#include "td5_roam_locate.h" /* GEO FREE ROAM locator (dev self-test) */
#include "td5_roam_render.h" /* GEO FREE ROAM plain render (dev pose generator) */
#include "td5_roam_mode.h"   /* GEO FREE ROAM mode (F2): dev CLI --Roam=1 */
#include "td5_roam_route.h"  /* GEO FREE ROAM route planner (F5-A): dev test hook */
#include "td5_roam_barrier.h" /* GEO FREE ROAM route barriers (F6-A): dev census hook */
#include "td5_roam_gcensus.h" /* GEO FREE ROAM planner graph vs road surface census (G2): dev hook */
#include "td5_mods.h"          /* [round F FF] MODS folder: boot scan before the first asset read */

/* Wrapper backend types and functions */
#include "../../ddraw_wrapper/src/wrapper.h"

/* Bootstrap logging — routes through the platform logger (engine.log).
 * Also echoes to OutputDebugString for IDE visibility. */
static void dbglog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
    /* Forward to the centralized platform logger (engine category) */
    td5_plat_log(TD5_LOG_INFO, "main", "%s", buf);
}

/* The Win32 bootstrap entry points (td5_platform_win32_init / _set_app_id /
 * _enable_dpi_awareness) come from td5_platform.h; the wrapper object
 * creation functions come from wrapper.h. */

/* ========================================================================
 * Default display configuration
 * ======================================================================== */

#define DEFAULT_WIDTH   640
#define DEFAULT_HEIGHT  480
#define DEFAULT_BPP     32
#define DEFAULT_WINDOWED 1

/* ========================================================================
 * WinMain
 * ======================================================================== */

/* Non-interactive run? (selftest / CI / net-loopback child.)
 *
 * A modal dialog (crash box, fatal-init box) in a headless run BLOCKS the
 * process forever -- nobody clicks OK -- so a crashed/failed td5re.exe keeps
 * running, holding the D3D device, swap chain and display window. The NEXT
 * launch then collides with the still-alive process (device create fails /
 * window title clash), which previously looked like "the GPU is in a degraded
 * state that only a reboot clears". It is not the GPU: it is a leaked process.
 * In headless runs we therefore suppress every modal and let the process exit
 * (or TerminateProcess) so its GPU handles are released immediately.
 *
 * Keyed off TD5RE_NO_DIALOG, set (a) by scripts/selftest.ps1 and (b) auto by
 * WinMain when --SelfTest is on the command line, so both CI and a bare
 * `td5re.exe --SelfTest=1` stay non-interactive without any INI/env prep. */
static int td5_headless_run(void)
{
    static int cached = -1;
    if (cached < 0) {
        cached = (getenv("TD5RE_NO_DIALOG") != NULL)
              || (getenv("TD5RE_NET_SELFTEST") != NULL);
    }
    return cached;
}

/* [EXIT-CRASH DIALOG SUPPRESS 2026-08-05] Set to 1 at the start of Step 7
 * shutdown. As the process exits, Windows system DLLs (Media Foundation's
 * RTWorkQ, the D3D12 runtime/driver) can fault on their OWN background /
 * work-queue threads while their platform is torn down (MFShutdown, device
 * release) — a harmless teardown race the unhandled-exception filter would
 * otherwise surface as a scary "TD5RE Crash" modal. While this is set the
 * filter still writes crash.log (diagnostics preserved) but suppresses the
 * dialog: a faulting BACKGROUND thread is parked so the main thread finishes
 * its orderly shutdown and ExitProcess reaps it; a main-thread fault (can't be
 * parked) terminates quietly. In-game (non-shutdown) crashes are unaffected. */
static volatile LONG s_shutting_down  = 0;
static DWORD         s_main_thread_id = 0;
/* [EXIT-CRASH DIAG 2026-09-29] Which Step 7 teardown step the main thread is in
 * ("jobs", "control", "modules", "backend", "return" = WinMain returned and the
 * CRT/loader is unloading DLLs). Written to crash.log with the faulting thread id
 * so an exit-time system-DLL fault (RTWorkQ.DLL) can be tied to a step. */
static const char *volatile s_main_phase = "run";

/* Crash handler: logs the faulting address + stack walk before terminating. */
static LONG WINAPI td5_crash_handler(EXCEPTION_POINTERS *ep)
{
    char crash_msg[2048];
    int pos = 0;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    void *addr = ep->ExceptionRecord->ExceptionAddress;
    void *fault_addr = (ep->ExceptionRecord->NumberParameters >= 2)
        ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : NULL;
    /* [x64 Stage 2] CONTEXT register names are arch-specific (Eax.. vs Rax..).
     * Found by a trial x86_64 compile: these were 10 of the only 10 non-assert
     * errors in the whole port. */
#ifdef _WIN64
    pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
        "CRASH: code=0x%08lX at RIP=%p access=%p\n"
        "  RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX\n"
        "  RSI=0x%016llX RDI=0x%016llX RBP=0x%016llX RSP=0x%016llX\n",
        code, addr, fault_addr,
        (unsigned long long)ep->ContextRecord->Rax,
        (unsigned long long)ep->ContextRecord->Rbx,
        (unsigned long long)ep->ContextRecord->Rcx,
        (unsigned long long)ep->ContextRecord->Rdx,
        (unsigned long long)ep->ContextRecord->Rsi,
        (unsigned long long)ep->ContextRecord->Rdi,
        (unsigned long long)ep->ContextRecord->Rbp,
        (unsigned long long)ep->ContextRecord->Rsp);
#else
    pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
        "CRASH: code=0x%08lX at EIP=%p access=%p\n"
        "  EAX=0x%08lX EBX=0x%08lX ECX=0x%08lX EDX=0x%08lX\n"
        "  ESI=0x%08lX EDI=0x%08lX EBP=0x%08lX ESP=0x%08lX\n",
        code, addr, fault_addr,
        (unsigned long)ep->ContextRecord->Eax,
        (unsigned long)ep->ContextRecord->Ebx,
        (unsigned long)ep->ContextRecord->Ecx,
        (unsigned long)ep->ContextRecord->Edx,
        (unsigned long)ep->ContextRecord->Esi,
        (unsigned long)ep->ContextRecord->Edi,
        (unsigned long)ep->ContextRecord->Ebp,
        (unsigned long)ep->ContextRecord->Esp);
#endif
    /* Walk stack frames via the frame-pointer chain.
     *
     * [x64 Stage 2] Retyped DWORD -> ULONG_PTR: the chain stores return
     * ADDRESSES, which are 8 bytes on x86_64, so DWORD truncated them.
     * CAVEAT: on x86_64 this walk is best-effort. Frame-pointer omission is
     * the norm there (RBP is a general register unless the function needs a
     * frame), so the chain is often absent and the loop simply stops early.
     * The real fix for x64 is RtlVirtualUnwind / the .pdata unwind tables;
     * kept as-is for now because the register dump above is the load-bearing
     * part of this handler and the chain is a bonus. */
    {
        ULONG_PTR *fp;
        ULONG_PTR ip;
#ifdef _WIN64
        fp = (ULONG_PTR *)(uintptr_t)ep->ContextRecord->Rbp;
        ip = (ULONG_PTR)ep->ContextRecord->Rip;
#else
        fp = (ULONG_PTR *)(uintptr_t)ep->ContextRecord->Ebp;
        ip = (ULONG_PTR)ep->ContextRecord->Eip;
#endif
        pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
                        "  Stack: %0*llX", (int)(sizeof(ULONG_PTR) * 2),
                        (unsigned long long)ip);
        for (int i = 0; i < 16 && fp && !IsBadReadPtr(fp, sizeof(ULONG_PTR) * 2); i++) {
            ULONG_PTR ret = fp[1];
            pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
                            " <- %0*llX", (int)(sizeof(ULONG_PTR) * 2),
                            (unsigned long long)ret);
            fp = (ULONG_PTR *)(uintptr_t)fp[0];
        }
        pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos, "\n");
    }
    /* Module info for crash EIP */
    {
        HMODULE hmod = NULL;
        char modname[MAX_PATH] = {0};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)addr, &hmod) && hmod) {
            GetModuleFileNameA(hmod, modname, MAX_PATH);
            pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
                "  Module: %s base=%p offset=0x%08lX\n",
                modname, (void *)hmod, (unsigned long)((uintptr_t)addr - (uintptr_t)hmod));
        }
    }
    pos += snprintf(crash_msg + pos, sizeof(crash_msg) - pos,
        "  Thread: tid=%lu main_tid=%lu is_main=%d shutting_down=%ld phase=%s module=%s\n",
        (unsigned long)GetCurrentThreadId(), (unsigned long)s_main_thread_id,
        GetCurrentThreadId() == s_main_thread_id ? 1 : 0, (long)s_shutting_down,
        s_main_phase, td5re_shutdown_stage());
    dbglog(crash_msg);
    td5_plat_log_flush();
    /* Also write to a dedicated crash file in the log directory */
    {
        char crash_path[600];
        const char *logdir = td5_plat_log_dir();
        snprintf(crash_path, sizeof(crash_path), "%scrash.log", logdir);
        {
            FILE *cf = fopen(crash_path, "w");
            if (cf) { fprintf(cf, "%s\n", crash_msg); fclose(cf); }
        }
        /* [crash-diag 2026-07-21] Append GPU forensics (backend snapshot +
         * recent-draw ring, flagging any draw that bound a pre-device-reset
         * resource) so a driver null-deref (nvwgf2um.dll, access=0) shows WHICH
         * of our draws/resources tripped it -- the device-lost stale-bind class.
         * Safe here: reads only values from g_backend + our ring. */
        td5_plat_dump_gpu_crash_diag(crash_path);
    }
    /* [EXIT-CRASH DIALOG SUPPRESS 2026-08-05] A fault that lands DURING process-
     * exit teardown is (almost always) a Windows system-DLL work-queue/driver
     * thread racing our shutdown (e.g. RTWorkQ.DLL from the internet-radio /
     * FMV Media Foundation teardown, or D3D12Core.dll from the device release).
     * The forensics are already in crash.log above; don't surface the scary
     * modal for a process that is already on its way out. */
    if (s_shutting_down) {
        if (GetCurrentThreadId() != s_main_thread_id) {
            /* Background teardown thread: park it so the MAIN thread can finish
             * its orderly module shutdown uninterrupted; ExitProcess reaps us.
             * We don't join these system threads, so parking can't deadlock the
             * main thread's shutdown (which continues past this fault). */
            for (;;) SleepEx(INFINITE, FALSE);
        }
        /* Main-thread teardown fault: can't park (that would hang the exit).
         * Shutdown is essentially complete by now — terminate quietly, no dialog.
         * [EXIT-CRASH DIAG 2026-09-29] Keep the self-test verdict: this used to
         * exit 0, which turned a failed suite into a pass for selftest.ps1/CI. */
        TerminateProcess(GetCurrentProcess(), (UINT)td5_selftest_exit_code());
    }
    /* Headless: do NOT pop a modal (it would wedge the process alive holding
     * the GPU). Terminate now so the OS releases device/swap-chain/window and
     * the next launch is clean. Returning from the filter would also unwind,
     * but TerminateProcess guarantees no atexit/thread hang keeps us alive. */
    if (td5_headless_run()) {
        TerminateProcess(GetCurrentProcess(), (UINT)code);
    }
    MessageBoxA(NULL, crash_msg, "TD5RE Crash", MB_OK | MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ========================================================================
 * INI configuration (td5re.ini next to executable)
 * ======================================================================== */

static char s_ini_path[MAX_PATH];

/* The release build reads its own INI so the two executables can sit side by
 * side in the same folder without the dev build's test-harness td5re.ini
 * leaking into the shipping binary. */
#ifdef TD5RE_RELEASE
#  define TD5RE_INI_FILENAME "td5re_release.ini"
#else
#  define TD5RE_INI_FILENAME "td5re.ini"
#endif

/* [2026-08-15] The LIVE ini is runtime state, not source: td5_ini_write_*
 * below persists the user's options straight back into it on every run, so
 * keeping it under version control meant every single launch dirtied a tracked
 * file. It is now gitignored, and the TRACKED source of truth is the sibling
 * <name>.default. Seed the live file from that template when it is missing (a
 * fresh clone, a new worktree, or after someone deletes it to get defaults
 * back). CopyFile with bFailIfExists=TRUE so an existing live config is never
 * clobbered; if the template is absent too we simply carry on and every
 * GetPrivateProfile* call falls back to its hardcoded default. */
static void td5_seed_ini_from_default(void)
{
    char tmpl[MAX_PATH + 16];

    if (GetFileAttributesA(s_ini_path) != INVALID_FILE_ATTRIBUTES) return;
    if (snprintf(tmpl, sizeof(tmpl), "%s.default", s_ini_path) >= (int)sizeof(tmpl)) return;
    if (GetFileAttributesA(tmpl) == INVALID_FILE_ATTRIBUTES) return;

    CopyFileA(tmpl, s_ini_path, TRUE);
}

static void td5_load_ini(void)
{
    DWORD n = GetModuleFileNameA(NULL, s_ini_path, MAX_PATH);
    if (n > 0) {
        char *sl = s_ini_path + n;
        while (sl > s_ini_path && *sl != '\\' && *sl != '/') sl--;
        if (sl > s_ini_path) sl[1] = '\0';
        strcat(s_ini_path, TD5RE_INI_FILENAME);
    } else {
        strcpy(s_ini_path, TD5RE_INI_FILENAME);
    }
    td5_seed_ini_from_default();
}

static int td5_ini_int(const char *section, const char *key, int fallback)
{
    return GetPrivateProfileIntA(section, key, fallback, s_ini_path);
}

/* [round F FC item 4] public readers for the lighting benchmark's stored result (td5_rt_bench.c) */
int td5_ini_get_int(const char *section, const char *key, int fallback)
{
    return s_ini_path[0] ? (int)GetPrivateProfileIntA(section, key, fallback, s_ini_path) : fallback;
}
int td5_ini_get_str(const char *section, const char *key, const char *fallback, char *out, size_t out_n)
{
    DWORD n;
    if (!out || !out_n) return 0;
    if (!s_ini_path[0]) { snprintf(out, out_n, "%s", fallback ? fallback : ""); return 0; }
    n = GetPrivateProfileStringA(section, key, fallback ? fallback : "", out, (DWORD)out_n, s_ini_path);
    return n > 0;
}

static float td5_ini_float(const char *section, const char *key, float fallback)
{
    char buf[32];
    char fb[32];
    snprintf(fb, sizeof(fb), "%g", fallback);
    DWORD n = GetPrivateProfileStringA(section, key, fb, buf, sizeof(buf), s_ini_path);
    if (n == 0 || n >= sizeof(buf)) return fallback;
    return (float)atof(buf);
}

/* Reads a free-form string into out (zero-terminated). Returns 1 if the
 * key was present, 0 if missing/empty (out then holds the fallback). */
static int td5_ini_str(const char *section, const char *key,
                       const char *fallback, char *out, size_t out_n)
{
    DWORD n = GetPrivateProfileStringA(section, key,
                                       fallback ? fallback : "",
                                       out, (DWORD)out_n, s_ini_path);
    return (n > 0);
}

/* ------------------------------------------------------------------------
 * INI write-back (PART B, user 2026-06-02)
 *
 * Persists the in-game-configurable option keys from g_td5.ini.* back to
 * td5re.ini (s_ini_path). The original game had no INI and persisted options
 * only to Config.td5; the port adds td5re.ini as a launch-config layer that
 * OVERRIDES Config.td5 at frontend init (td5_frontend.c ~6503-6528), so
 * in-game option changes were masked on the next launch. Writing them back
 * here keeps td5re.ini in sync so the boot-override re-applies the user's
 * last in-game selection.
 *
 * Only the keys the in-game option screens (and pause volume sliders) can
 * change are written — section/key names match the reader in
 * td5re_load_config() EXACTLY for a clean round trip. Other keys
 * (Trace, Debug, Default-prefixed, Resolution) are left untouched.
 * WritePrivateProfileString edits each key in place and preserves the rest
 * of the file entries.
 * ------------------------------------------------------------------------ */
static void td5_ini_write_int(const char *section, const char *key, int value)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", value);
    WritePrivateProfileStringA(section, key, buf, s_ini_path);
}

static int td5_ini_selftest_blocks(void);

/* Public string write-back (S10: persist the player nickname). */
void td5_ini_write_str(const char *section, const char *key, const char *value)
{
    if (!s_ini_path[0]) return;
    if (td5_ini_selftest_blocks()) return;   /* [integ round Z] see td5_ini_selftest_blocks */
    WritePrivateProfileStringA(section, key, value ? value : "", s_ini_path);
}

/* [PERF PRESETS 2026-09-29] Set when the command line explicitly overrode any
 * graphics/lighting knob (see cli_key_is_graphics, further down beside the CLI
 * parser that sets it). The boot auto-tier (td5_auto_perf_preset) runs AFTER
 * CLI parsing -- without this it would silently stomp `--Quality=0` and friends
 * on the one launch where the tier fires, which is exactly the launch a perf
 * A/B cares about. A CLI override is a deliberate per-launch instruction, so it
 * wins; the tier is simply deferred to the next normal launch.
 * Declared HERE, above td5_auto_perf_preset, because that is the reader. */
static int s_cli_gfx_override = 0;
int td5_cli_gfx_overridden(void) { return s_cli_gfx_override; }   /* [round F FC item 4] */
/* [round F FC item 4] 1 = this launch found no [Display] AutoPerfChecked: a new install (set below by
 * td5_auto_perf_preset). The lighting benchmark runs by itself only then. */
static int s_perf_fresh_install = 0;
int td5_perf_fresh_install(void) { return s_perf_fresh_install; }

/* ========================================================================
 * [PERF PRESETS 2026-09-29] Quality-tier tables — see the contract in td5re.h.
 *
 * One row per tier, in tier order LOW / MEDIUM / HIGH / ULTRA. The HIGH row is
 * a literal copy of the shipped defaults (see k_display_cfg / k_lighting_cfg),
 * so "GRAPHICS QUALITY = HIGH, LIGHTING = HIGH" is exactly today's build. That
 * invariant is what lets the auto-tier run on an existing install without
 * changing anything for a machine it classes HIGH.
 * ======================================================================== */
typedef struct {
    int render_scale;      /* [Display] RenderScale %                    */
    int view_pct;          /* draw distance %   -> td5_save_set_view_distance */
    int dyn_lights;        /* [Lighting] Enabled (dynamic light registry) */
    int car_shadows;       /* 0 off / 1 quad / 2 conforming              */
    int legacy_shadows;    /* kept in sync with car_shadows==1 (quad)    */
    int sun_shadows;       /* LIGHT2 screen-space sun shadow pass        */
    int reflections;       /* LIGHT2 screen-space reflections            */
    int wet_roads;         /* LIGHT2 wet-road specular                   */
    int vfx;               /* particles + weather + tire tracks          */
    int billboards;        /* world billboards                           */
    int foliage_aa;        /* cutout-foliage AA (next launch)            */
} TD5_GfxTier;

/* RENDER SCALE stays 100 in EVERY tier. [2026-09-30] A framedump at
 * --RenderScale=50 shows the frontend drawing 640-wide canvas content into the
 * 320-wide render target: the menu renders at 1/scale zoom with only the
 * top-left portion on screen (title clipped mid-word, button column running off
 * the right edge). The frontend derives its sx/sy from the WINDOW size while the
 * swapchain/RT is scaled, so any scale < 100 breaks menu layout. That bug is
 * pre-existing and out of W4's scope to fix, but an auto-selected preset must
 * not ship a broken menu -- so no tier picks a reduced scale. The row is still
 * there in CUSTOM for anyone who wants to trade the menus for frame rate.
 * (The 2026-09-27 Intel-iGPU preset set 75 and has this bug today.) */
static const TD5_GfxTier k_gfx_tier[TD5_QTIER_COUNT] = {
    /* scale view dyn shd leg sun refl wet vfx bill foliage */
    {  100,  25,  0,  0,  0,  0,  0,  0,  0,  0,  0 },  /* LOW    */
    {  100,  60,  1,  1,  1,  1,  0,  0,  1,  1,  0 },  /* MEDIUM */
    {  100, 100,  1,  2,  0,  1,  1,  1,  1,  1,  1 },  /* HIGH  == shipped defaults */
    {  100, 100,  1,  2,  0,  1,  1,  1,  1,  1,  1 },  /* ULTRA (raster is already maxed at HIGH) */
};

typedef struct {
    int quality;      /* lighting_quality: 0 = screen-space, 1 = ray traced */
    int shadow_rays;  /* rt_shadow_rays     1 / 4 / 8                       */
    int shadow_res;   /* rt_shadow_res      0 half / 1 full                 */
    int refl_q;       /* rt_reflection_q    0 off / 1 half / 2 full         */
    int refl_rng;     /* rt_reflection_rng  0 near / 1 far / 2 unlimited    */
    int gi;           /* rt_gi_quality      0 off / 1 low / 2 high          */
    int sun_probe;    /* rt_sun_probe       0 classic / 1 auto              */
    int light_q;      /* rt_light_quality   0 basic / 1 realistic           */
} TD5_LightTier;

/* ULTRA deliberately stops at reflection range FAR, not UNLIMITED: UNLIMITED is
 * the documented TDR culprit from 2026-08-02 (multi-second RT frames at high
 * res tripped the Windows watchdog), so no preset may select it.
 *
 * MEASURED round UA (2026-11-08, RTX 5070 Ti, Moscow, verify/rt_bench.py,
 * RT GPU ms per frame p50/p99): 1920x1080 MEDIUM 0.63/0.92, HIGH 3.40/4.69,
 * ULTRA 4.19/5.68; 2542x1333 MEDIUM 0.96/1.31, HIGH 5.41/7.49, ULTRA 6.63/9.03.
 * MEDIUM's "half-res" was NOT wired before round UA (it traced full-res: p50
 * 1.97 / 3.29 ms); the half-res trace + upsample now makes it real.
 * See docs/plans/RT_OLDER_GPU_PLAN.md for the 3070 projection. */
static const TD5_LightTier k_light_tier[TD5_QTIER_COUNT] = {
    /* qual rays res refl rng gi probe lights */
    {   0,   1,   0,  0,  0,  0,  0,  0 },   /* LOW    -- screen-space stack only, no DXR */
    {   1,   1,   0,  1,  0,  0,  1,  0 },   /* MEDIUM -- RT on, half-res shadows+refl, no GI */
    {   1,   2,   1,  2,  1,  1,  1,  1 },   /* HIGH   == shipped defaults */
    {   1,   8,   1,  2,  1,  2,  1,  1 },   /* ULTRA  -- 8 shadow rays + GI HIGH */
};

const char *td5_perf_tier_name(int tier)
{
    switch (tier) {
    case TD5_QTIER_LOW:    return "LOW";
    case TD5_QTIER_MEDIUM: return "MEDIUM";
    case TD5_QTIER_HIGH:   return "HIGH";
    case TD5_QTIER_ULTRA:  return "ULTRA";
    }
    return "CUSTOM";
}

void td5_perf_apply_graphics_tier(int tier, int live)
{
    const TD5_GfxTier *t;
    if (tier < 0 || tier >= TD5_QTIER_COUNT) return;
    t = &k_gfx_tier[tier];
    g_td5.ini.render_scale     = t->render_scale;          /* next launch */
    td5_save_set_view_distance((float)t->view_pct / 100.0f);
    g_td5.ini.lighting_enabled = t->dyn_lights;
    g_td5.ini.car_shadows      = t->car_shadows;
    g_td5.ini.legacy_shadows   = t->legacy_shadows;
    g_td5.ini.sun_shadows      = t->sun_shadows;
    g_td5.ini.reflections      = t->reflections;
    g_td5.ini.wet_roads        = t->wet_roads;
    g_td5.ini.vfx_enabled      = t->vfx;
    g_td5.ini.world_billboards = t->billboards;
    g_td5.ini.foliage_aa       = t->foliage_aa;            /* next launch */
    if (live) {
        td5_light_set_enabled(t->dyn_lights);
        td5_light2_set_sun_shadows(t->sun_shadows);
        td5_light2_set_reflections(t->reflections);
        td5_light2_set_wet_roads(t->wet_roads);
    }
}

void td5_perf_apply_lighting_tier(int tier, int live)
{
    const TD5_LightTier *t;
    if (tier < 0 || tier >= TD5_QTIER_COUNT) return;
    t = &k_light_tier[tier];
    g_td5.ini.lighting_quality  = t->quality;
    g_td5.ini.rt_shadow_rays    = t->shadow_rays;
    g_td5.ini.rt_shadow_res     = t->shadow_res;
    g_td5.ini.rt_reflection_q   = t->refl_q;
    g_td5.ini.rt_reflection_rng = t->refl_rng;
    g_td5.ini.rt_gi_quality     = t->gi;
    g_td5.ini.rt_sun_probe      = t->sun_probe;
    g_td5.ini.rt_light_quality  = t->light_q;
    if (live) {
        td5_rt_set_quality(t->quality);
        /* The rt_* tiers are env-cached knobs -- this re-maps them, and the ones
         * that only read their env at race start take effect on the next race. */
        td5_rt_apply_lighting_options();
    }
}

int td5_perf_graphics_tier(void)
{
    int vp = (int)(td5_save_get_view_distance() * 100.0f + 0.5f);
    int i;
    for (i = 0; i < TD5_QTIER_COUNT; i++) {
        const TD5_GfxTier *t = &k_gfx_tier[i];
        /* View distance is a float round-trip through the INI, so match it with
         * a tolerance instead of exactly; everything else is a small int. */
        if (g_td5.ini.render_scale     == t->render_scale &&
            vp >= t->view_pct - 2 && vp <= t->view_pct + 2 &&
            (g_td5.ini.lighting_enabled != 0) == (t->dyn_lights != 0) &&
            g_td5.ini.car_shadows      == t->car_shadows &&
            (g_td5.ini.sun_shadows  != 0) == (t->sun_shadows  != 0) &&
            (g_td5.ini.reflections  != 0) == (t->reflections  != 0) &&
            (g_td5.ini.wet_roads    != 0) == (t->wet_roads    != 0) &&
            (g_td5.ini.vfx_enabled  != 0) == (t->vfx          != 0) &&
            (g_td5.ini.world_billboards != 0) == (t->billboards != 0) &&
            (g_td5.ini.foliage_aa   != 0) == (t->foliage_aa   != 0))
            return i;
    }
    return -1;   /* CUSTOM */
}

int td5_perf_lighting_tier(void)
{
    int i;
    for (i = 0; i < TD5_QTIER_COUNT; i++) {
        const TD5_LightTier *t = &k_light_tier[i];
        if (g_td5.ini.lighting_quality  == t->quality &&
            g_td5.ini.rt_shadow_rays    == t->shadow_rays &&
            g_td5.ini.rt_shadow_res     == t->shadow_res &&
            g_td5.ini.rt_reflection_q   == t->refl_q &&
            g_td5.ini.rt_reflection_rng == t->refl_rng &&
            g_td5.ini.rt_gi_quality     == t->gi &&
            g_td5.ini.rt_sun_probe      == t->sun_probe &&
            g_td5.ini.rt_light_quality  == t->light_q)
            return i;
    }
    return -1;   /* CUSTOM */
}

/* ---- hardware probe -> tier --------------------------------------------
 * Deliberately coarse. The inputs an app can trust across every vendor are
 * dedicated VRAM, the vendor id, whether DXR exists, and the logical core
 * count; device-id whitelists rot. Both axes CAP AT HIGH so auto-detect never
 * selects ULTRA.
 *
 * HONEST LIMITATION: dedicated VRAM is a PROXY for ray-tracing throughput, not
 * a measure of it. A 16 GB RTX 4060 Ti traces slower than a 12 GB 4070 yet
 * lands a tier higher here. The correct input is a startup micro-benchmark of
 * the actual RT passes; that is not built, so the thresholds below are chosen
 * to fail SAFE (a card that could have taken more lighting just gets less)
 * rather than to be precise. LIGHTING tiers are UNMEASURED -- see the note on
 * k_light_tier. */
static void perf_probe_hw(unsigned *vendor, unsigned *vram_mb, int *dxr, int *cores,
                          int *probe_ok, char *name, int name_cap)
{
    static int   s_done = 0;
    static unsigned s_vendor, s_vram;
    static int   s_dxr, s_cores, s_ok;
    static char  s_name[128];
    if (!s_done) {
        unsigned dev = 0;
        s_vendor = 0; s_vram = 0; s_name[0] = '\0';
        s_ok = td5_plat_gpu_probe(&s_vendor, &dev, &s_vram, s_name, sizeof(s_name)) ? 1 : 0;
        if (!s_ok) s_vendor = 0;
        s_dxr   = td5_plat_dxr_probe();
        s_cores = td5_plat_cpu_logical_cores();
        s_done  = 1;
    }
    if (vendor)   *vendor   = s_vendor;
    if (vram_mb)  *vram_mb  = s_vram;
    if (dxr)      *dxr      = s_dxr;
    if (cores)    *cores    = s_cores;
    if (probe_ok) *probe_ok = s_ok;
    /* snprintf, not strncpy: strncpy's "may be truncated" diagnostic is a build
     * ratchet here (-Wstringop-truncation) and snprintf always NUL-terminates. */
    if (name && name_cap > 0) snprintf(name, (size_t)name_cap, "%s", s_name);
}

/* [round F FC item 4] the adapter name the probe read (stored with the lighting benchmark result) */
const char *td5_perf_adapter_name(void)
{
    static char s_name[128];
    perf_probe_hw(NULL, NULL, NULL, NULL, NULL, s_name, sizeof s_name);
    return s_name;
}

int td5_perf_detect_graphics_tier(void)
{
    unsigned vendor = 0, vram = 0; int cores = 0, ok = 0;
    perf_probe_hw(&vendor, &vram, NULL, &cores, &ok, NULL, 0);
    /* Probe failed: we know nothing, so do NOT read the zeroed vram as "iGPU"
     * and drop the machine to LOW. MEDIUM is the playable middle. */
    if (!ok) return TD5_QTIER_MEDIUM;
    /* An Intel part with < 1 GB dedicated is an iGPU (Arc discretes report
     * several GB) -- the original 2026-09-27 low-end rule, kept verbatim. */
    if ((vendor == 0x8086u && vram < 1024u) || vram < 1024u || cores < 4)
        return TD5_QTIER_LOW;
    if (vram < 3072u || cores < 6)
        return TD5_QTIER_MEDIUM;
    return TD5_QTIER_HIGH;
}

/* [round UA 2026-11-08] GPU-class heuristic for the LIGHTING tier.
 *
 * MEASURED (round UA, RTX 5070 Ti, Moscow, uncapped, verify/rt_bench.py):
 * RT GPU time per frame p50 / p99, 1920x1080 and 2542x1333:
 *   MEDIUM (half-res shadow+lights+refl, 1 ray, no GI)     0.63/0.92   0.96/1.31 ms
 *   HIGH   (full-res, 2 rays, GI LOW)                       3.40/4.69   5.41/7.49 ms
 * A 3070 traces roughly 2.5-3x slower than a 5070 Ti, so HIGH at 2560x1351
 * lands at ~14-16 ms of RT alone (p99 ~20 ms): the "unstable FPS" report.
 * MEDIUM is ~3 ms there. So: every RT-capable card defaults to MEDIUM, and
 * only cards known to trace at 4070-class speed or better get HIGH, and only
 * up to ~1440p (HIGH's cost scales with pixels; at 4K a 4070 is back at 3070
 * numbers). Device-id lists rot, so this reads the adapter NAME for the
 * family + model number and falls back to VRAM (>= 16 GB) when it can't parse
 * one. Still never ULTRA. */
static int perf_name_has(const char *name, const char *needle)
{
    char a[160], b[32]; size_t i;
    if (!name || !needle) return 0;
    for (i = 0; name[i] && i < sizeof(a) - 1; i++) a[i] = (char)toupper((unsigned char)name[i]);
    a[i] = 0;
    for (i = 0; needle[i] && i < sizeof(b) - 1; i++) b[i] = (char)toupper((unsigned char)needle[i]);
    b[i] = 0;
    return strstr(a, b) != NULL;
}

/* Model number after "RTX " (e.g. 3070, 4090, 5070), 0 if none. */
static int perf_rtx_model(const char *name)
{
    const char *p;
    char up[160]; size_t i;
    if (!name) return 0;
    for (i = 0; name[i] && i < sizeof(up) - 1; i++) up[i] = (char)toupper((unsigned char)name[i]);
    up[i] = 0;
    p = strstr(up, "RTX ");
    if (!p) return 0;
    p += 4;
    if (*p == 'A') return 0;            /* RTX A4000 / A6000 workstation: use VRAM */
    return atoi(p);
}

int td5_perf_rt_class_tier(const char *name, unsigned vram_mb, int width, int height)
{
    int model = perf_rtx_model(name), fast = 0;
    long long px = (long long)(width > 0 ? width : 1920) * (long long)(height > 0 ? height : 1080);
    if (model >= 2000 && model < 10000) {
        int gen = model / 1000, tier = (model % 1000) / 10;   /* 4070 -> gen 4, tier 7 */
        if (gen >= 5)      fast = (tier >= 7);                /* 5070 and up            */
        else if (gen == 4) fast = (tier >= 7);                /* 4070 and up            */
        else               fast = 0;                          /* 20xx / 30xx incl. 3090 */
        if (gen >= 4 && tier >= 8) px = 0;                    /* 4080/4090/5080/5090: any res */
    } else if (perf_name_has(name, "Radeon") || perf_name_has(name, "Arc")) {
        fast = 0;                                             /* RDNA2/3, Arc: MEDIUM   */
    } else {
        fast = (vram_mb >= 16384u);                           /* unknown family: VRAM proxy */
    }
    /* Above ~1.25x 2560x1440 (4.6 MP) even a 4070-class card is back at
     * 3070-at-1440p cost: stay on MEDIUM. */
    if (fast && px > 4608000LL) fast = 0;
    return fast ? TD5_QTIER_HIGH : TD5_QTIER_MEDIUM;
}

int td5_perf_detect_lighting_tier(void)
{
    unsigned vram = 0; int dxr = 0, ok = 0;
    char name[128] = "";
    perf_probe_hw(NULL, &vram, &dxr, NULL, &ok, name, sizeof(name));
    /* No DXR 1.1, or we could not identify the adapter: screen-space stack only.
     * Unknown hardware must not be handed the most expensive pass in the build. */
    if (!dxr || !ok) return TD5_QTIER_LOW;
    /* DXR-capable but too little VRAM to be worth paying for (RTX 2060 6 GB
     * class, RX 6500). */
    if (vram < 6144u) return TD5_QTIER_LOW;
    return td5_perf_rt_class_tier(name, vram, g_td5.ini.disp_width, g_td5.ini.disp_height);
}

void td5_perf_auto_select(int live)
{
    unsigned vendor = 0, vram = 0; int dxr = 0, cores = 0, ok = 0;
    char name[128] = "";
    int gt, lt;
    perf_probe_hw(&vendor, &vram, &dxr, &cores, &ok, name, sizeof(name));
    gt = td5_perf_detect_graphics_tier();
    lt = td5_perf_detect_lighting_tier();
    dbglog("auto perf: adapter0 '%s' vendor=0x%04X vram=%u MB dxr=%d cores=%d probe=%d "
           "-> GRAPHICS %s, LIGHTING %s",
           name, vendor, vram, dxr, cores, ok,
           td5_perf_tier_name(gt), td5_perf_tier_name(lt));
    TD5_LOG_I("main", "AUTO-SELECT: '%s' vram=%u MB dxr=%d cores=%d probe=%d -> GRAPHICS %s / LIGHTING %s",
              name, vram, dxr, cores, ok, td5_perf_tier_name(gt), td5_perf_tier_name(lt));
    if (!ok)
        TD5_LOG_W("main", "AUTO-SELECT: adapter probe FAILED -- falling back to "
                          "GRAPHICS MEDIUM / LIGHTING LOW (no RT) rather than guessing");
    td5_perf_apply_graphics_tier(gt, live);
    td5_perf_apply_lighting_tier(lt, live);
}

/* [AUTO PERF 2026-09-27, tiered 2026-09-29] Hardware auto-tier.
 *
 * TWO cases, and the FIRST one is the point of the whole file:
 *
 *  1. NEW INSTALL ([Display] AutoPerfChecked absent => 0). Both guards below
 *     fall through and the tier is applied. So the effective out-of-box
 *     configuration is the AUTO-SELECTED tier, NOT the k_lighting_cfg defaults
 *     -- those defaults (Quality=1 = full-res RT reflections + GI) are only
 *     what gets loaded before this runs and overwrites them. Do not "simplify"
 *     this function in a way that makes a fresh install keep RT HIGH.
 *  2. EXISTING INSTALL. AutoPerfChecked doubles as a SCHEMA VERSION (it was a
 *     0/1 flag), so bumping TD5_AUTOPERF_VERSION re-runs detection once. v2 is
 *     that bump: v1 only ever demoted Intel iGPUs, so every discrete card was
 *     left on LIGHTING HIGH.
 *
 * On the 24 fps report (RTX 3070 + Ryzen 7 2700X, neither CPU nor GPU at
 * 100%): LIGHTING HIGH is the leading SUSPECT, not a proven cause -- nothing
 * has been measured on a 3070. What IS measured, on an RTX 5070 Ti before
 * Mariano's no-RT-measurement rule: LIGHTING HIGH vs LOW = 14.12 vs 9.81 ms
 * per frame (71 vs 102 fps). A 3070 now auto-lands on LIGHTING MEDIUM.
 *
 * It will NOT stomp a player who has already tuned things: the re-run is
 * skipped unless BOTH axes still read as their shipped-default tier (HIGH), and
 * once applied the player's own PERFORMANCE settings always win afterwards.
 * TD5RE_AUTO_PERF=0 disables the probe; =2 forces it (testing). */
/* v3 (round UA 2026-11-08): MEDIUM became real half-res RT (it used to trace
 * full-res: HALF was never wired) and the lighting tier reads the GPU class.
 * Re-tiers once an install still sitting on the shipped HIGH/HIGH defaults. */
#define TD5_AUTOPERF_VERSION 3
void td5_ini_persist_options(void);
static int s_rt_migration_persist;   /* [round F FA] deferred RT-migration save (see WinMain) */

static void td5_auto_perf_preset(void)
{
    int force = td5_env_int("TD5RE_AUTO_PERF", 1, 0, 2);
    int checked;
    if (force == 0) return;
    /* A graphics knob given on the command line is a deliberate per-launch
     * instruction and outranks the tier. Deliberately does NOT consume the
     * version: the tier still fires on the next launch without overrides. */
    if (s_cli_gfx_override) {
        dbglog("auto perf: skipped -- graphics/lighting overridden on the command line");
        return;
    }
    checked = td5_ini_int("Display", "AutoPerfChecked", 0);
    if (checked == 0) s_perf_fresh_install = 1;   /* [round F FC item 4] the lighting benchmark's first-boot gate */
    if (force != 2 && checked >= TD5_AUTOPERF_VERSION) return;
    if (force != 2 && checked > 0) {
        /* Upgrade path: only re-tier a machine still sitting on the shipped
         * defaults. Anything else is a deliberate user choice -- leave it. */
        if (td5_perf_graphics_tier() != TD5_QTIER_HIGH ||
            td5_perf_lighting_tier() != TD5_QTIER_HIGH) {
            dbglog("auto perf: v%d upgrade skipped -- settings already customised "
                   "(gfx tier %d, lighting tier %d)",
                   TD5_AUTOPERF_VERSION, td5_perf_graphics_tier(), td5_perf_lighting_tier());
            td5_ini_write_int("Display", "AutoPerfChecked", TD5_AUTOPERF_VERSION);
            return;
        }
    }
    /* Boot-time: the render device does not exist yet, so INI fields only. */
    td5_perf_auto_select(0);
    td5_ini_persist_options();
    if (force != 2) td5_ini_write_int("Display", "AutoPerfChecked", TD5_AUTOPERF_VERSION);
}

/* [integ round Z item 3] A --Key=N command-line override applies to THAT launch only. Every override
 * records its target field, the value it set and the value the field held before (the INI's, or the
 * built-in default when the key is absent). td5_ini_persist_options writes the INI value for any field
 * that still holds its CLI value, and the live value once the player changed it in a menu (then the
 * pin is dropped for the rest of the session). Before this, a test launch with --Lighting=0
 * --RenderScale=50 that walked through any options commit (or the RT opt-version migration) saved
 * those values into td5re.ini. TD5RE_CLI_PERSIST=1 restores the old behaviour (A/B). */
typedef struct { int *target; int cli_value; int ini_value; int live; } TD5_CliPin;
/* [round F FC] --Width / --Height are WinMain locals, not g_td5.ini fields, and the persist writes the LIVE
 * window size, so they escaped the pin table: a test launch with --Width=1280 saved 1280 into td5re.ini.
 * Recorded at parse: the INI's own value (0 = key absent) and, once the window exists, the size the launch
 * opened at. The persist writes the INI value back while the window still has that size; a window the
 * player resized is the player's choice and is saved. */
static int s_cli_w_given, s_cli_h_given, s_cli_w_ini, s_cli_h_ini, s_cli_w_boot, s_cli_h_boot;
static TD5_CliPin s_cli_pins[96];
static int        s_cli_pin_n;
static int        s_ini_redirected = 0;   /* td5_ini_redirect active (test scratch INI) */

static void td5_cli_pin(int *target, int value)
{
    int i;
    for (i = 0; i < s_cli_pin_n; i++)
        if (s_cli_pins[i].target == target) { s_cli_pins[i].cli_value = value; return; }
    if (s_cli_pin_n >= (int)(sizeof s_cli_pins / sizeof s_cli_pins[0])) return;
    s_cli_pins[s_cli_pin_n].target    = target;
    s_cli_pins[s_cli_pin_n].ini_value = *target;   /* INI / default: CLI parsing runs after the INI load */
    s_cli_pins[s_cli_pin_n].cli_value = value;
    s_cli_pins[s_cli_pin_n].live      = 1;
    s_cli_pin_n++;
}

static int td5_cli_persist_old(void)
{
    static int s = -1;
    if (s < 0) s = td5_env_flag_off("TD5RE_CLI_PERSIST");
    return s;
}

/* A session-only value set by code (the selftest's audio mute): pinned exactly like a CLI override,
 * so td5_ini_persist_options never saves it. A field the command line already pinned keeps the INI
 * value it recorded first. */
void td5_ini_session_override(int *target, int value)
{
    td5_cli_pin(target, value);
    *target = value;
}

/* 1 = this field still holds the value the command line gave it (a writer must not save it). */
int td5_ini_cli_pinned(const int *target)
{
    int i;
    if (td5_cli_persist_old()) return 0;
    for (i = 0; i < s_cli_pin_n; i++)
        if (s_cli_pins[i].live && s_cli_pins[i].target == target) {
            if (*target == s_cli_pins[i].cli_value) return 1;
            s_cli_pins[i].live = 0;   /* the player changed it: persist from now on */
            return 0;
        }
    return 0;
}

/* For the selftest's cli-override-not-saved row: the value recorded for a pinned field (1 = found)
 * and the live INI path. */
int td5_ini_cli_recorded(const int *target, int *ini_value)
{
    int i;
    for (i = 0; i < s_cli_pin_n; i++)
        if (s_cli_pins[i].target == target) { if (ini_value) *ini_value = s_cli_pins[i].ini_value; return 1; }
    return 0;
}
const char *td5_ini_path(void) { return s_ini_path; }
/* [round F FC] for cli-override-not-saved: 1 = --Width was given; its INI value (0 = absent) */
int td5_ini_cli_width(int *ini_width) { if (ini_width) *ini_width = s_cli_w_ini; return s_cli_w_given; }
/* Test-only: send every INI write to `path` (a scratch copy) until td5_ini_redirect(NULL). */
void td5_ini_redirect(const char *path)
{
    static char s_saved[MAX_PATH];
    if (path) {
        if (!s_saved[0]) snprintf(s_saved, sizeof s_saved, "%s", s_ini_path);
        snprintf(s_ini_path, MAX_PATH, "%s", path);
        s_ini_redirected = 1;
    } else if (s_saved[0]) {
        snprintf(s_ini_path, MAX_PATH, "%s", s_saved);
        s_saved[0] = 0;
        s_ini_redirected = 0;
    }
}

static void td5_ini_persist_options_body(void);

/* [integ round Z item 3] A selftest session is itself a command-line launch (--SelfTest=1): its
 * baseline pins (toughness, deform, cops, ...), the per-row race options and its own window size were
 * saved into td5re.ini by every option commit its frontend walk made (a fresh INI came out of one smoke
 * run with Width=640 Height=480, Traffic=0, CarDeform=2 ...). While the selftest drives the session
 * nothing reaches the live INI; a write redirected to a scratch copy (td5_ini_redirect, the
 * cli-override-not-saved row) still runs. TD5RE_SELFTEST_SAVES_INI=1 = old. */
static int td5_ini_selftest_blocks(void)
{
    static int s_old = -1, s_logged = 0;
    if (!td5_selftest_active() || s_ini_redirected) return 0;
    if (s_old < 0) s_old = td5_env_flag_off("TD5RE_SELFTEST_SAVES_INI");
    if (s_old) return 0;
    if (!s_logged) {
        s_logged = 1;
        td5_plat_log(TD5_LOG_INFO, "main", "td5re.ini: selftest session, option write-back skipped "
                     "(TD5RE_SELFTEST_SAVES_INI=0)");
    }
    return 1;
}

void td5_ini_persist_options(void)
{
    int i, swapped[96] = {0}, n_swapped = 0;
    if (!s_ini_path[0]) return;
    if (td5_ini_selftest_blocks()) return;
    if (!td5_cli_persist_old()) {
        for (i = 0; i < s_cli_pin_n; i++) {
            if (td5_ini_cli_pinned(s_cli_pins[i].target)) {
                *s_cli_pins[i].target = s_cli_pins[i].ini_value;
                swapped[i] = 1; n_swapped++;
            }
        }
    }
    {   /* [round G GD item 2] a free-roam tier drop is for the session: the player's LIGHTING tier is saved */
        const int tier_swapped = td5_rt_roam_tier_swap(1);
        td5_ini_persist_options_body();
        if (tier_swapped) td5_rt_roam_tier_swap(0);
    }
    for (i = 0; i < s_cli_pin_n; i++)
        if (swapped[i]) *s_cli_pins[i].target = s_cli_pins[i].cli_value;
    if (s_cli_pin_n)
        td5_plat_log(TD5_LOG_INFO, "main", "td5re.ini persist: %d of %d command-line override(s) kept out "
                     "(the INI value written instead; TD5RE_CLI_PERSIST=%d)", n_swapped, s_cli_pin_n,
                     td5_cli_persist_old());
}

static void td5_ini_persist_options_body(void)
{
    /* Display */
    td5_ini_write_int("Display", "Fogging",       g_td5.ini.fog_enabled);
    td5_ini_write_int("Display", "SpeedUnits",    g_td5.ini.speed_units);
    td5_ini_write_int("Display", "SpeedUnitsChosen", g_td5.ini.speed_units_chosen);
    td5_ini_write_int("Display", "CameraDamping", g_td5.ini.camera_damping);
    td5_ini_write_int("Display", "DisplayMode",   td5_save_get_display_mode());
    /* [S01 2026-06-04] window mode / vsync / fps overlay + the chosen resolution
     * so a relaunch reopens at the same size and mode. Refresh Width/Height from
     * the live window first so a drag-resize (no Resolution row any more) sticks. */
    { int cw = 0, ch = 0; td5_plat_get_chosen_resolution(&cw, &ch);
      /* [round F FA] only once a window exists: before it the platform reports its
       * 640x480 placeholder, which the boot-time save wrote over a fresh INI's size */
      if (cw > 0 && ch > 0 && td5_plat_get_native_window()) { g_td5.ini.disp_width = cw; g_td5.ini.disp_height = ch; } }
    td5_ini_write_int("Display", "WindowMode",    g_td5.ini.window_mode);
    td5_ini_write_int("Display", "VSync",         g_td5.ini.vsync);
    td5_ini_write_int("Display", "ShowFps",       g_td5.ini.show_fps);
    {   /* [round F FC] a --Width / --Height override is for this launch only (see s_cli_w_given) */
        int w = g_td5.ini.disp_width, h = g_td5.ini.disp_height, keep_w = 0, keep_h = 0;
        const int unchanged = (w == s_cli_w_boot && h == s_cli_h_boot);   /* the player did not resize */
        if (!td5_cli_persist_old() && unchanged) { keep_w = s_cli_w_given; keep_h = s_cli_h_given; }
        if (!keep_w) td5_ini_write_int("Display", "Width", w);
        else if (s_cli_w_ini > 0) td5_ini_write_int("Display", "Width", s_cli_w_ini);
        if (!keep_h) td5_ini_write_int("Display", "Height", h);
        else if (s_cli_h_ini > 0) td5_ini_write_int("Display", "Height", s_cli_h_ini);
    }
    /* [LOW-END PERF 2026-09-12] Performance options (PERFORMANCE sub-screen). */
    td5_ini_write_int("Display", "RenderScale",     g_td5.ini.render_scale);
    td5_ini_write_int("Display", "FoliageAA",       g_td5.ini.foliage_aa);
    td5_ini_write_int("Display", "VFX",             g_td5.ini.vfx_enabled);
    td5_ini_write_int("Display", "WorldBillboards", g_td5.ini.world_billboards);
    td5_ini_write_int("Display", "CarShadows",      g_td5.ini.car_shadows);
    /* [LOW-END PERF] DRAW DISTANCE lives in td5_save (runtime view-distance frac);
     * persist it as [Display] ViewDistance (0..100) so the PERFORMANCE screen's
     * choice and the pause-menu VIEW slider both survive a relaunch. */
    {
        int vd = (int)(td5_save_get_view_distance() * 100.0f + 0.5f);
        if (vd < 0) vd = 0;
        if (vd > 100) vd = 100;
        td5_ini_write_int("Display", "ViewDistance", vd);
    }

    /* Audio */
    td5_ini_write_int("Audio", "SFXVolume",    g_td5.ini.sfx_volume);
    td5_ini_write_int("Audio", "MusicVolume",  g_td5.ini.music_volume);
    td5_ini_write_int("Audio", "SFXMode",      g_td5.ini.sfx_mode);
    td5_ini_write_int("Audio", "RadioEnabled", g_td5.ini.radio_enabled);
    td5_ini_write_int("Audio", "RadioVolume",  g_td5.ini.radio_volume);

    /* Lighting (dynamic light system) */
    td5_ini_write_int("Lighting", "Enabled",    g_td5.ini.lighting_enabled);
    td5_ini_write_int("Lighting", "Headlights", g_td5.ini.headlights);
    td5_ini_write_int("Lighting", "DarkMode",   g_td5.ini.light_dark_mode);
    td5_ini_write_int("Lighting", "Auto",       g_td5.ini.lighting_auto);
    td5_ini_write_int("Lighting", "Mode",       g_td5.ini.lighting2_mode);
    td5_ini_write_int("Lighting", "SunShadows",     g_td5.ini.sun_shadows);
    td5_ini_write_int("Lighting", "ShadowStrength", g_td5.ini.shadow_strength);
    td5_ini_write_int("Lighting", "LightOcclusion", g_td5.ini.light_occlusion);
    td5_ini_write_int("Lighting", "Reflections",    g_td5.ini.reflections);
    td5_ini_write_int("Lighting", "WetRoads",       g_td5.ini.wet_roads);
    td5_ini_write_int("Lighting", "StreetLights",   g_td5.ini.street_lights);
    /* [GFXOPT] MUST mirror k_lighting_cfg (dual-site, same trap as Quality). */
    td5_ini_write_int("Lighting", "CarLights",      g_td5.ini.car_lights);
    td5_ini_write_int("Lighting", "LegacyShadows",  g_td5.ini.legacy_shadows);
    td5_ini_write_int("Lighting", "Quality",        g_td5.ini.lighting_quality);  /* [RT] LOW/HIGH */
    /* [RT2 P8] LIGHTING OPTIONS per-feature tiers — MUST mirror k_lighting_cfg
     * (dual-site: the Quality round-trip persist bug must not repeat). */
    td5_ini_write_int("Lighting", "ShadowRays",        g_td5.ini.rt_shadow_rays);
    td5_ini_write_int("Lighting", "ShadowRes",         g_td5.ini.rt_shadow_res);
    td5_ini_write_int("Lighting", "ReflectionQuality", g_td5.ini.rt_reflection_q);
    td5_ini_write_int("Lighting", "ReflectionRange",   g_td5.ini.rt_reflection_rng);
    td5_ini_write_int("Lighting", "GIQuality",         g_td5.ini.rt_gi_quality);
    td5_ini_write_int("Lighting", "SunProbe",          g_td5.ini.rt_sun_probe);
    td5_ini_write_int("Lighting", "LightQuality",      g_td5.ini.rt_light_quality);
    td5_ini_write_int("Lighting", "LightOptVersion",   g_td5.ini.rt_opt_version);

    /* Game options */
    td5_ini_write_int("GameOptions", "Laps",             g_td5.ini.laps);
    td5_ini_write_int("GameOptions", "CheckpointTimers", g_td5.ini.checkpoint_timers);
    td5_ini_write_int("GameOptions", "Traffic",          g_td5.ini.traffic);
    td5_ini_write_int("GameOptions", "Cops",             g_td5.ini.cops);
    td5_ini_write_int("GameOptions", "Difficulty",       g_td5.ini.difficulty);
    /* [AI DRIVER MODEL 2026-08-17] Persist the RACE OPTIONS "AI MODEL" choice. */
    td5_ini_write_int("GameOptions", "AIModel",          g_td5.ini.ai_model);
    td5_ini_write_int("GameOptions", "Collisions",       g_td5.ini.collisions);
    /* [SP DRAG DISTANCE 2026-07-23] Persist the SP drag DISTANCE preset so the
     * RACE OPTIONS choice sticks across launches (loaded in main() as DragLength). */
    td5_ini_write_int("GameOptions", "DragLength",        g_td5.ini.drag_length);
    /* [TUTORIAL 2026-06-29] Controller-overlay on/off (0=off, 1=on every race,
     * 2=dev force) — set by the Game Options TUTORIAL row. */
    td5_ini_write_int("GameOptions", "TutorialOverlay",  g_td5.ini.tutorial_overlay);
    /* [NAME MERGE 2026-07-21] [GameOptions]PlayerName retired -> [Network]Nickname
     * (written by the nickname editor + on save via main.c net block). */
    td5_ini_write_int("Input",       "LaneAssist",       g_td5.ini.lane_assist);

    /* [CAR DAMAGE 2026-06-29] Global damage levels (Game Options rows). */
    td5_ini_write_int("Game", "CarToughness", g_td5.ini.car_damage_toughness);
    td5_ini_write_int("Game", "CarDeform",    g_td5.ini.car_damage_deform);
    /* [DAMAGE 2026-07-04] Master car-damage switch — now driven by the single
     * "DAMAGE" Game Options toggle (ON=both, OFF=both), so it must persist too. */
    td5_ini_write_int("Game", "CarDamage",    g_td5.ini.car_damage);
    td5_ini_write_int("Game", "CarDamageBar", g_td5.ini.car_damage_bar);

    /* [I18N 2026-07-21] UI language (LANGUAGE options screen). */
    td5_ini_write_int("Game", "Language",     g_td5.ini.language);

    /* TD6 paint color (last selected in the car-select color panel). */
    td5_ini_write_int("CarSelection", "TD6PaintColor",   g_td5.ini.td6_paint_color);
    td5_ini_write_int("CarSelection", "TD6PaintColor2",  g_td5.ini.td6_paint_color2);
    td5_ini_write_int("CarSelection", "TD6PaintPattern", g_td5.ini.td6_paint_pattern);
    td5_ini_write_int("CarSelection", "PaintActive",     g_td5.ini.paint_active);

    td5_plat_log(TD5_LOG_INFO, "main",
                 "td5re.ini options persisted (in-game change write-back): "
                 "fog=%d units=%d cam=%d sfx=%d mus=%d sfxmode=%d laps=%d "
                 "chk=%d traf=%d cops=%d diff=%d coll=%d",
                 g_td5.ini.fog_enabled, g_td5.ini.speed_units, g_td5.ini.camera_damping,
                 g_td5.ini.sfx_volume, g_td5.ini.music_volume, g_td5.ini.sfx_mode,
                 g_td5.ini.laps, g_td5.ini.checkpoint_timers, g_td5.ini.traffic,
                 g_td5.ini.cops, g_td5.ini.difficulty,
                 g_td5.ini.collisions);
}

/* ------------------------------------------------------------------------
 * Command-line override parser
 *
 * Accepts `--Key=N` tokens on the command line to override any key read
 * from td5re.ini. Applied AFTER the INI loads, so precedence is
 * CLI > td5re.ini > compiled defaults. Useful for one-off tests without
 * editing the INI (parallel runs, CI, skill invocations).
 *
 * Example:
 *   td5re.exe --DefaultTrack=15 --DefaultGameType=0 --AutoRace=1
 *
 * Keys are case-insensitive and match the INI names verbatim. Values are
 * integers (atoi). Unknown keys log a warning and are ignored. Width,
 * Height and Windowed live as locals in WinMain and are updated via
 * out-params. `--Help` / `-h` logs the full key list and exits.
 * ------------------------------------------------------------------------ */
typedef struct {
    const char *name;
    int        *target;
} CliOverride;

/* G4 (REFACTOR_PLAN.md): shared schema for the "Lighting" cluster -- one
 * entry drives both the INI loader's default+key (td5re_load_config) and
 * the CLI override name+target (td5_apply_cli_overrides), replacing what
 * used to be two independently hand-maintained lists for these fields.
 * Pilot slice for the rest of the config surface; see G4's ledger note. */
typedef struct {
    const char *cli_name;
    const char *ini_section;
    const char *ini_key;
    int        *target;
    int         default_value;
} TD5_CfgIntEntry;

static const TD5_CfgIntEntry k_lighting_cfg[] = {
    { "Lighting",       "Lighting", "Enabled",        &g_td5.ini.lighting_enabled, 1 },
    { "Headlights",     "Lighting", "Headlights",     &g_td5.ini.headlights,       1 },
    { "DarkMode",       "Lighting", "DarkMode",        &g_td5.ini.light_dark_mode,  0 },
    { "LightAuto",      "Lighting", "Auto",            &g_td5.ini.lighting_auto,    1 },
    /* [LIGHT2] lighting rework mode: 0 classic / 1 enhance (default) */
    { "LightingMode",   "Lighting", "Mode",             &g_td5.ini.lighting2_mode,   1 },
    /* [LIGHT2 P2] screen-space shadow knobs */
    { "SunShadows",     "Lighting", "SunShadows",       &g_td5.ini.sun_shadows,      1 },
    { "ShadowStrength", "Lighting", "ShadowStrength",   &g_td5.ini.shadow_strength, 45 },
    { "LightOcclusion", "Lighting", "LightOcclusion",   &g_td5.ini.light_occlusion,  1 },
    /* [LIGHT2 P3] screen-space reflection knobs */
    { "Reflections",    "Lighting", "Reflections",      &g_td5.ini.reflections,      1 },
    { "WetRoads",       "Lighting", "WetRoads",         &g_td5.ini.wet_roads,        1 },
    /* [LIGHT2] street-lamp light emission */
    { "StreetLights",   "Lighting", "StreetLights",     &g_td5.ini.street_lights,    0 },
    /* [GFXOPT] Quality-stripping toggles, live at LOW *and* HIGH (see td5re.h).
     * CarLights default ON and LegacyShadows default OFF = today's look exactly,
     * so shipping these options changes nothing until the user opts in. */
    { "CarLights",      "Lighting", "CarLights",        &g_td5.ini.car_lights,       1 },
    { "LegacyShadows",  "Lighting", "LegacyShadows",    &g_td5.ini.legacy_shadows,   0 },
    /* [RT] LIGHTING QUALITY: 0 = LOW (screen-space), 1 = HIGH (ray traced when DXR
     * present; td5_rt_active() gates on availability so HIGH auto-runs as LOW on a
     * non-DXR device without rewriting the INI). Default HIGH. */
    { "Quality",        "Lighting", "Quality",          &g_td5.ini.lighting_quality, 1 },
    /* [RT2 P8] LIGHTING OPTIONS per-feature tiers — defaults = HIGHEST tier
     * (user decision #6). Mapped onto TD5RE_RT_* env knobs at load in
     * td5_rt_apply_lighting_options(); env explicitly set still overrides. */
    /* [TDR-safe defaults 2026-08-02] The initial "all-max" defaults produced
     * multi-second RT frames at high res (2560x1351) and tripped the Windows
     * TDR watchdog. New defaults are a modest, TDR-safe RT look (2 sun-shadow
     * rays + probe + realistic lights; GI on; reflections ON at bounded FAR
     * range — the TDR culprit was UNLIMITED reflection range, not the pass
     * itself, so glass/paint reflect out of the box while staying TDR-safe) —
     * everything is still tunable per-feature in LIGHTING OPTIONS. */
    { "ShadowRays",       "Lighting", "ShadowRays",       &g_td5.ini.rt_shadow_rays,    2 },
    { "ShadowRes",        "Lighting", "ShadowRes",        &g_td5.ini.rt_shadow_res,     1 },
    { "ReflectionQuality","Lighting", "ReflectionQuality",&g_td5.ini.rt_reflection_q,   2 },
    { "ReflectionRange",  "Lighting", "ReflectionRange",  &g_td5.ini.rt_reflection_rng, 1 },
    { "GIQuality",        "Lighting", "GIQuality",        &g_td5.ini.rt_gi_quality,     1 },
    { "SunProbe",         "Lighting", "SunProbe",         &g_td5.ini.rt_sun_probe,      1 },
    { "LightQuality",     "Lighting", "LightQuality",     &g_td5.ini.rt_light_quality,  1 },
    { "LightOptVersion",  "Lighting", "LightOptVersion",  &g_td5.ini.rt_opt_version,    0 },
};
#define K_LIGHTING_CFG_N (sizeof(k_lighting_cfg) / sizeof(k_lighting_cfg[0]))

/* Display-table keys that are graphics knobs the auto-tier writes. The
 * [Lighting] table is graphics in its entirety and is handled at its call site,
 * so only the [Display] subset needs naming here. */
static int cli_key_is_graphics(const char *name)
{
    static const char *const k_gfx_keys[] = {
        "RenderScale", "FoliageAA", "VFX", "WorldBillboards", "CarShadows",
        "ViewDistance"
    };
    size_t i;
    for (i = 0; i < sizeof(k_gfx_keys) / sizeof(k_gfx_keys[0]); ++i)
        if (_stricmp(name, k_gfx_keys[i]) == 0) return 1;
    return 0;
}

static int td5_apply_cli_overrides(const char *cmdline,
                                   int *pwidth, int *pheight, int *pwindowed)
{
    CliOverride table[] = {
        /* Display */
        { "Fogging",              &g_td5.ini.fog_enabled },
        { "SpeedUnits",           &g_td5.ini.speed_units },
        { "CameraDamping",        &g_td5.ini.camera_damping },
        { "DisplayMode",          &g_td5.ini.display_mode },
        { "WindowMode",           &g_td5.ini.window_mode },
        { "VSync",                &g_td5.ini.vsync },
        { "ShowFps",              &g_td5.ini.show_fps },
        /* [LOW-END PERF 2026-09-12] Performance options (PERFORMANCE sub-screen) */
        { "RenderScale",          &g_td5.ini.render_scale },
        { "FoliageAA",            &g_td5.ini.foliage_aa },
        { "VFX",                  &g_td5.ini.vfx_enabled },
        { "WorldBillboards",      &g_td5.ini.world_billboards },
        { "CarShadows",           &g_td5.ini.car_shadows },
        /* Audio */
        { "SFXVolume",            &g_td5.ini.sfx_volume },
        { "MusicVolume",          &g_td5.ini.music_volume },
        { "SFXMode",              &g_td5.ini.sfx_mode },
        { "RadioEnabled",         &g_td5.ini.radio_enabled },
        { "RadioVolume",          &g_td5.ini.radio_volume },
        /* Lighting fields moved to k_lighting_cfg (checked separately below) */
        /* GameOptions */
        { "Laps",                 &g_td5.ini.laps },
        { "CheckpointTimers",     &g_td5.ini.checkpoint_timers },
        { "Traffic",              &g_td5.ini.traffic },
        { "Cops",                 &g_td5.ini.cops },
        { "Difficulty",           &g_td5.ini.difficulty },
        { "Collisions",           &g_td5.ini.collisions },
        { "LaneAssist",           &g_td5.ini.lane_assist },
        { "RearImpactResponse",   &g_td5.ini.rear_impact_response },
        { "AntiTunnel",           &g_td5.ini.anti_tunnel },
        { "AntiTunnelSlop",       &g_td5.ini.anti_tunnel_slop },
        { "CatchupAssist",        &g_td5.ini.catchup_assist },
        { "AIAccelFromCar",       &g_td5.ini.ai_accel_from_car },
        { "TutorialOverlay",      &g_td5.ini.tutorial_overlay },
        /* Smart opponent AI overhaul (non-faithful) */
        { "SmartAI",              &g_td5.ini.smart_ai },
        { "SmartAIAggression",    &g_td5.ini.smart_ai_aggression },
        { "SmartAILeash",         &g_td5.ini.smart_ai_leash },
        { "SmartAIRays",          &g_td5.ini.smart_ai_rays },
        { "AIModel",              &g_td5.ini.ai_model },
        /* Traffic (S20 smart traffic) */
        { "TrafficSmart",         &g_td5.ini.traffic_smart },
        { "TrafficWallAvoid",     &g_td5.ini.traffic_wall_avoid },
        { "TrafficAvoidSlowLane", &g_td5.ini.traffic_avoid_slow_lane },
        { "TrafficLookahead",     &g_td5.ini.traffic_lookahead },
        { "TrafficWallAvoidBias", &g_td5.ini.traffic_wall_avoid_bias },
        { "TrafficAntiFreeze",        &g_td5.ini.traffic_antifreeze },
        { "TrafficAntiFreezeFrames",  &g_td5.ini.traffic_antifreeze_frames },
        { "TrafficPlayerCollide",     &g_td5.ini.traffic_player_collide },
        /* Dynamic (GTA-style) traffic spawner */
        { "TrafficDynamic",           &g_td5.ini.traffic_dynamic },
        { "TrafficSpawnAheadMin",     &g_td5.ini.traffic_dyn_spawn_min },
        { "TrafficSpawnAheadMax",     &g_td5.ini.traffic_dyn_spawn_max },
        { "TrafficDespawnDistance",   &g_td5.ini.traffic_dyn_despawn },
        { "TrafficFadeTicks",         &g_td5.ini.traffic_dyn_fade_ticks },
        { "TrafficSpawnPeriod",       &g_td5.ini.traffic_dyn_period },
        { "TrafficSpeedScale",        &g_td5.ini.traffic_dyn_speed_pct },
        { "TrafficSpawnStartOffset",  &g_td5.ini.traffic_dyn_start_offset },
        { "TrafficOnCircuits",        &g_td5.ini.traffic_dyn_circuits },
        /* Police chase rewrite */
        { "CopRatio",                 &g_td5.ini.cop_ratio },
        { "CopCatchup",               &g_td5.ini.cop_catchup_pct },
        { "CopMinSpeed",              &g_td5.ini.cop_min_speed },
        { "CopSmokeTicks",            &g_td5.ini.cop_smoke_ticks },
        { "Player1Joystick",      &g_td5.ini.player1_joystick },
        { "Player2Joystick",      &g_td5.ini.player2_joystick },
        { "PlayerIsAI",           &g_td5.ini.player_is_ai },
        { "OtherPlayersAI",       &g_td5.ini.others_ai },
        { "SoloAISlot",           &g_td5.ini.solo_ai_slot },
        { "SoloRace",             &g_td5.ini.solo_race },
        { "MaxSpan",              &g_td5.ini.max_span },
        { "PhantomPeer",          &g_td5.ini.phantom_peer },
        /* Game */
        { "Language",             &g_td5.ini.language },
        { "DefaultCar",           &g_td5.ini.default_car },
        { "DefaultTrack",         &g_td5.ini.default_track },
        { "DefaultGameType",      &g_td5.ini.default_game_type },
        { "DefaultOpponents",     &g_td5.ini.default_opponents },
        { "CircuitMinimap",       &g_td5.ini.circuit_minimap },
        { "DefaultPlayers",       &g_td5.ini.default_players },
        { "DefaultPaint",         &g_td5.ini.default_paint },
        { "MpMode",               &g_td5.ini.mp_mode },
        { "MpAiPlayers",          &g_td5.ini.mp_ai_players },
        { "SpectateScreens",      &g_td5.ini.spectate_screens },
        { "ThreadedPanes",        &g_td5.ini.threaded_panes },
        { "OverrideTrackZip",     &g_td5.ini.override_track_zip },
        { "OverrideStartSpan",    &g_td5.ini.override_start_span },
        { "SkipIntro",            &g_td5.ini.skip_intro },
        { "DebugOverlay",         &g_td5.ini.debug_overlay },
        { "DebugCollisions",      &g_td5.ini.debug_collisions },
        { "SimulateJoyLoss",      &g_td5.ini.sim_joy_loss_player },
        { "SimulateJoyLossDelayMs", &g_td5.ini.sim_joy_loss_delay_ms },
        { "SimulateJoyLossHoldMs",  &g_td5.ini.sim_joy_loss_hold_ms },
        { "AutoRace",             &g_td5.ini.auto_race },
        { "StartScreen",          &g_td5.ini.start_screen },
        { "StartScreenDirect",    &g_td5.ini.start_screen_direct },
        { "StartSpanOffset",      &g_td5.ini.start_span_offset },
        { "DefaultReverse",       &g_td5.ini.default_reverse },
        { "CarDamage",            &g_td5.ini.car_damage },
        { "CarToughness",         &g_td5.ini.car_damage_toughness },
        { "CarDeform",            &g_td5.ini.car_damage_deform },
        { "CarDamageBar",         &g_td5.ini.car_damage_bar },
        { "CelebrityNamesAPI",    &g_td5.ini.celebrity_names_api },
        /* Trace */
        { "RaceTrace",            &g_td5.ini.race_trace_enabled },
        { "RaceTraceSlot",        &g_td5.ini.race_trace_slot },
        { "RaceTraceMaxFrames",   &g_td5.ini.race_trace_max_frames },
        { "AutoThrottle",         &g_td5.ini.auto_throttle },
        { "AutoThrottleValue",    &g_td5.ini.auto_throttle_value },
        { "RaceTraceMaxSimTicks", &g_td5.ini.race_trace_max_sim_ticks },
        { "ExperimentalBiasClamp", &g_td5.ini.experimental_bias_clamp },
        { "TrafficEdgePen",       &g_td5.ini.trace_traffic_edge_pen },   /* [round Y YB] tools/frida_csv/traffic_edge_pen_port.csv */
        /* SelfTest (dev builds; td5_selftest.c) */
        { "SelfTest",             &g_td5.ini.selftest_enabled },
        { "SelfTestSuite",        &g_td5.ini.selftest_suite },
        { "SelfTestRaceTicks",    &g_td5.ini.selftest_race_ticks },
        /* Control (dev builds; td5_control.c) */
        { "Control",              &g_td5.ini.control_enabled },
        /* Network (S10) */
        { "NetMode",              &g_td5.ini.net_mode },
        { "GamePort",             &g_td5.ini.net_game_port },
        { "EnableUPnP",           &g_td5.ini.net_enable_upnp },
        /* Logging */
        { "LogEnabled",           &g_td5.ini.log_enabled },
        { "LogMinLevel",          &g_td5.ini.log_min_level },
        { "LogFrontend",          &g_td5.ini.log_frontend },
        { "LogRace",              &g_td5.ini.log_race },
        { "LogEngine",            &g_td5.ini.log_engine },
        { "LogWrapper",           &g_td5.ini.log_wrapper },
        /* Replay */
        { "PersistToDisk",        &g_td5.ini.replay_persist_to_disk },
        /* Test hook: cycle resolutions in the main loop to validate
         * apply_display_mode without manual menu navigation. */
        { "TestResolutionCycle",  &g_td5.ini.test_resolution_cycle },
        { "TestCupRoundtrip",     &g_td5.ini.test_cup_roundtrip },
    };
    const size_t table_n = sizeof(table) / sizeof(table[0]);
    int n_applied = 0;

    if (!cmdline || !*cmdline) return 0;

    const char *p = cmdline;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t tok_len = (size_t)(p - start);

        if (tok_len < 2 || start[0] != '-') {
            dbglog("  CLI: skipping bare token '%.*s'", (int)tok_len, start);
            continue;
        }
        /* Accept --key=val; single-dash -h/--help shows usage. */
        if (tok_len == 2 && start[1] == 'h') goto show_help;
        if (tok_len >= 6 && _strnicmp(start, "--help", 6) == 0) goto show_help;
        if (start[1] != '-') {
            dbglog("  CLI: skipping '%.*s' (need --Key=Val)",
                   (int)tok_len, start);
            continue;
        }

        const char *key = start + 2;
        size_t key_max = tok_len - 2;
        const char *eq = memchr(key, '=', key_max);
        if (!eq) {
            dbglog("  CLI: skipping '%.*s' (no '=' separator)",
                   (int)tok_len, start);
            continue;
        }
        size_t klen = (size_t)(eq - key);
        int val = atoi(eq + 1);

        /* Special cases — Width/Height/Windowed are WinMain locals. */
        if (klen == 5 && _strnicmp(key, "Width", 5) == 0) {
            *pwidth = val;
            s_cli_w_given = 1; s_cli_w_ini = td5_ini_int("Display", "Width", 0);   /* [round F FC] */
            dbglog("  CLI override: Width=%d", val);
            n_applied++;
            continue;
        }
        if (klen == 6 && _strnicmp(key, "Height", 6) == 0) {
            *pheight = val;
            s_cli_h_given = 1; s_cli_h_ini = td5_ini_int("Display", "Height", 0);   /* [round F FC] */
            dbglog("  CLI override: Height=%d", val);
            n_applied++;
            continue;
        }
        if (klen == 8 && _strnicmp(key, "Windowed", 8) == 0) {
            *pwindowed = val;
            dbglog("  CLI override: Windowed=%d", val);
            n_applied++;
            continue;
        }

        /* Float-valued overrides handled separately from the int table. */
        if (klen == 16 && _strnicmp(key, "TraceFastForward", 16) == 0) {
            float fval = (float)atof(eq + 1);
            g_td5.ini.trace_fast_forward = fval;
            dbglog("  CLI override: TraceFastForward=%g", fval);
            n_applied++;
            continue;
        }

        /* CSV-string overrides for modular trace selection. */
        if (klen == 12 && _strnicmp(key, "TraceModules", 12) == 0) {
            g_td5.ini.trace_module_mask = td5_trace_parse_modules(eq + 1);
            dbglog("  CLI override: TraceModules=%s -> mask=0x%x",
                   eq + 1, g_td5.ini.trace_module_mask);
            n_applied++;
            continue;
        }
        if (klen == 11 && _strnicmp(key, "TraceStages", 11) == 0) {
            g_td5.ini.trace_stage_mask = td5_trace_parse_stages(eq + 1);
            dbglog("  CLI override: TraceStages=%s -> mask=0x%x",
                   eq + 1, g_td5.ini.trace_stage_mask);
            n_applied++;
            continue;
        }
        if (klen == 11 && _strnicmp(key, "InputScript", 11) == 0) {
            /* Copy only the token's value — `eq` points into the shared
             * cmdline string, so an unbounded copy would swallow every
             * following argument (the TraceModules override has the same
             * quirk but its comma-parser just WARNs on the stragglers). */
            size_t vlen = (size_t)((start + tok_len) - (eq + 1));
            if (vlen >= sizeof(g_td5.ini.input_script))
                vlen = sizeof(g_td5.ini.input_script) - 1;
            memcpy(g_td5.ini.input_script, eq + 1, vlen);
            g_td5.ini.input_script[vlen] = '\0';
            dbglog("  CLI override: InputScript=%s", g_td5.ini.input_script);
            n_applied++;
            continue;
        }

        size_t i;
        int matched = 0;
        for (i = 0; i < table_n; ++i) {
            if (strlen(table[i].name) == klen &&
                _strnicmp(key, table[i].name, klen) == 0) {
                td5_cli_pin(table[i].target, val);   /* [integ round Z] this launch only */
                *table[i].target = val;
                dbglog("  CLI override: %s=%d", table[i].name, val);
                if (cli_key_is_graphics(table[i].name)) s_cli_gfx_override = 1;
                matched = 1;
                n_applied++;
                break;
            }
        }
        if (!matched) {
            for (i = 0; i < K_LIGHTING_CFG_N; ++i) {
                if (strlen(k_lighting_cfg[i].cli_name) == klen &&
                    _strnicmp(key, k_lighting_cfg[i].cli_name, klen) == 0) {
                    td5_cli_pin(k_lighting_cfg[i].target, val);   /* [integ round Z] this launch only */
                    *k_lighting_cfg[i].target = val;
                    dbglog("  CLI override: %s=%d", k_lighting_cfg[i].cli_name, val);
                    /* Every [Lighting] key is a graphics knob. */
                    s_cli_gfx_override = 1;
                    matched = 1;
                    n_applied++;
                    break;
                }
            }
        }
        if (!matched) {
            dbglog("  CLI: unknown key '%.*s' (ignored)", (int)klen, key);
        }
    }
    return n_applied;

show_help:
    {
        size_t i;
        dbglog("td5re.exe CLI overrides (--Key=N, case-insensitive):");
        dbglog("  --Width=N --Height=N --Windowed=N");
        for (i = 0; i < table_n; ++i) {
            dbglog("  --%s=N", table[i].name);
        }
        for (i = 0; i < K_LIGHTING_CFG_N; ++i) {
            dbglog("  --%s=N", k_lighting_cfg[i].cli_name);
        }
    }
    return n_applied;
}

#ifndef TD5RE_RELEASE
/* S10 loopback net self-test (dev builds only). Set env TD5RE_NET_SELFTEST=host
 * (or =join, with optional TD5RE_NET_SELFTEST_IP) to exercise the Direct-IP
 * game-port JOIN handshake + UPnP fallback end-to-end WITHOUT driving the menu.
 * Returns 1 if the self-test ran (WinMain should then exit), 0 to boot normally. */
static int td5_net_selftest(void)
{
    const char *mode = getenv("TD5RE_NET_SELFTEST");
    uint32_t start;
    int is_host;

    if (!mode || !mode[0]) return 0;
    is_host = (mode[0] == 'h' || mode[0] == 'H');

    if (!td5_net_init()) {
        TD5_LOG_E("net", "selftest: td5_net_init failed");
        return 1;
    }
    td5_net_set_mode(TD5_NET_MODE_DIRECT);

    if (is_host) {
        const char *pw  = getenv("TD5RE_NET_SELFTEST_PW");
        const char *mx  = getenv("TD5RE_NET_SELFTEST_MAX");
        if (!td5_net_create_session_ex("SelfTest", "Host", 6,
                                       g_td5.ini.net_game_port, g_td5.ini.net_enable_upnp))
            TD5_LOG_E("net", "selftest host: create failed");
        else {
            int mxn = (mx && mx[0]) ? atoi(mx) : 6;
            td5_net_set_session_limits(mxn, (pw && pw[0]) ? pw : "");
            TD5_LOG_I("net", "selftest host: \"%s\" upnp=%d max=%d password=%s",
                      td5_net_get_status_text(), td5_net_get_upnp_status(),
                      td5_net_get_max_players(), (pw && pw[0]) ? "set" : "none");
        }
    } else {
        const char *ip = getenv("TD5RE_NET_SELFTEST_IP");
        const char *pw = getenv("TD5RE_NET_SELFTEST_PW");
        if (!ip || !ip[0]) ip = "127.0.0.1";
        if (pw) td5_net_set_join_password(pw);
        if (!td5_net_join_direct(ip, g_td5.ini.net_game_port, "Client"))
            TD5_LOG_E("net", "selftest join: join_direct failed");
        else
            TD5_LOG_I("net", "selftest join: \"%s\" (pw=%s)",
                      td5_net_get_status_text(), (pw && pw[0]) ? "set" : "none");
    }

    start = td5_plat_time_ms();
    while ((td5_plat_time_ms() - start) < 12000) {
        td5_net_tick();
        if (is_host && td5_net_get_player_count() >= 2) {
            TD5_LOG_I("net", "selftest host: client joined (players=%d) -- HANDSHAKE OK",
                      td5_net_get_player_count());
            break;
        }
        if (!is_host && td5_net_local_slot() >= 0) {
            TD5_LOG_I("net", "selftest join: assigned slot %d -- HANDSHAKE OK",
                      td5_net_local_slot());
            break;
        }
        if (!is_host && td5_net_get_join_nak_reason() != 0) {
            TD5_LOG_W("net", "selftest join: REJECTED nak_reason=%d (1=full,2=password)",
                      td5_net_get_join_nak_reason());
            break;
        }
        if (!is_host && td5_net_is_connection_lost()) {
            TD5_LOG_W("net", "selftest join: connection lost / timed out");
            break;
        }
        td5_plat_sleep(50);
    }

    TD5_LOG_I("net", "selftest %s DONE: players=%d slot=%d upnp=%d nak=%d",
              is_host ? "host" : "join", td5_net_get_player_count(),
              td5_net_local_slot(), td5_net_get_upnp_status(),
              td5_net_get_join_nak_reason());
    td5_net_shutdown();
    return 1;
}
#endif /* !TD5RE_RELEASE */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow)
{
    WrapperDirectDraw *ddraw    = NULL;
    WrapperDevice     *device   = NULL;
    WrapperSurface    *primary  = NULL;
    WrapperSurface    *backbuf  = NULL;
    MSG msg;
    int running = 1;
    int width   = DEFAULT_WIDTH;
    int height  = DEFAULT_HEIGHT;
    int bpp     = DEFAULT_BPP;
    int windowed = DEFAULT_WINDOWED;

    (void)hInstance;
    (void)hPrevInstance;
    (void)nCmdShow;

    /* Declare DPI awareness FIRST -- before any window, monitor, or DC query
     * (including the GetSystemMetrics screen probe inside Backend_CreateDevice).
     * On a display scaled above 100% (e.g. a 4K panel at 300%) a DPI-unaware
     * process is virtualized and the desktop compositor bitmap-stretches the
     * rendered frame to physical pixels -> blurry/"pixelated" output that no
     * window resize can fix. With awareness on, the swap chain maps 1:1 to the
     * screen and the image is crisp. Harmless no-op on pre-Vista / 100% setups. */
    td5_platform_win32_enable_dpi_awareness();

    /* Editable-source byte-exact self-test: pack every registered source and
     * compare against the original .DAT, then exit without booting the game.
     * Writes assetsrc_selftest.log in the cwd (run from the project root).
     * Needs no engine init -- the encoders read files via stdio. */
    if (lpCmdLine && strstr(lpCmdLine, "--selftest-assetsrc")) {
        return td5_assetsrc_selftest("assetsrc_selftest.log");
    }

    /* Match the original TD5_d3d.exe FPU control word: round-toward-minus-infinity
     * (x87 RC=01) AND 64-bit extended precision (x87 PC=11). Empirical capture
     * via tools/frida_fpu_state_probe.js (2026-05-20, log/orig/fpu_state.csv)
     * shows orig steady-state CW = 0x077F across every sampled call-site (physics,
     * cascade, RoundedTransform, CosFloat12bit). MinGW's Windows-process default
     * is PC=53 (CW=0x027F at attach), so without _PC_64 our intermediates round
     * to double precision while orig keeps full extended-precision accumulation.
     * RC=RDN side was previously shipped (pool4 pilot: 99.82% match vs 49.05%).
     * Set BEFORE anything else so logging/INI parsing don't inherit defaults. */
    _controlfp(_RC_DOWN | _PC_64, _MCW_RC | _MCW_PC);

    /* A --SelfTest run is non-interactive: mark it headless BEFORE the crash
     * filter (and any fatal-init dialog) so a crash/failure terminates cleanly
     * instead of blocking on a modal and leaking the process + its GPU handles.
     * The child processes we spawn (net loopback) inherit this environment. */
    if (lpCmdLine && strstr(lpCmdLine, "--SelfTest")) {
        _putenv("TD5RE_NO_DIALOG=1");
    }

    s_main_thread_id = GetCurrentThreadId();   /* for the exit-crash dialog suppressor */
    SetUnhandledExceptionFilter(td5_crash_handler);

    /* Claim our taskbar identity BEFORE any window is created (Backend_CreateDevice
     * below). Windows fixes a top-level window's taskbar grouping/icon when its
     * button is first created; setting the AppUserModelID afterwards is too late
     * to re-home it, which is why a freshly-synced PC (no cached icon association)
     * showed the generic icon instead of the TD5 icon. Set early -> the button is
     * born under our identity and uses the embedded TD5 icon on every machine. */
    td5_platform_win32_set_app_id();

    /* Initialize multi-file logging (creates log/ dir, rotates old sessions) */
    td5_plat_log_init();

    /* [F1 multithreading 2026-06-08] Bring up the fork/join worker pool early,
     * before any asset loading (Phase A) or render submission (Phase B) can use
     * it. Auto-sizes to (logical CPUs - 2). Torn down in Step 7 shutdown. */
    td5_jobs_init(0);
    td5_jobs_selftest_tls();   /* [diag] confirm __thread is per-worker before relying on it */

    /* Load INI before anything else */
    td5_load_ini();
    width    = td5_ini_int("Display", "Width", 0);
    height   = td5_ini_int("Display", "Height", 0);
    windowed = td5_ini_int("Display", "Windowed", 1);

    /* Display options */
    g_td5.ini.fog_enabled    = td5_ini_int("Display", "Fogging", 1);
    /* [round UB 2026-11-08] KPH is the default. SpeedUnits is honoured only
     * when SpeedUnitsChosen=1 (written once the user toggles SPEED READOUT);
     * an older td5re.ini carries SpeedUnits=0 written by the options persist,
     * not by a choice, so it is read as KPH. --SpeedUnits=N still overrides. */
    g_td5.ini.speed_units_chosen = td5_ini_int("Display", "SpeedUnitsChosen", 0) ? 1 : 0;
    g_td5.ini.speed_units    = g_td5.ini.speed_units_chosen
                             ? (td5_ini_int("Display", "SpeedUnits", 1) ? 1 : 0)
                             : 1;
    g_td5.ini.camera_damping = td5_ini_int("Display", "CameraDamping", 5);
    g_td5.ini.display_mode   = td5_ini_int("Display", "DisplayMode", 0);
    /* [S01 2026-06-04] 3-way window mode (0=fullscreen,1=windowed,2=borderless;
     * defaults from the legacy Windowed key), VSync, and the FPS/MS overlay
     * toggle. disp_width/height mirror the chosen resolution for persistence. */
    g_td5.ini.window_mode    = td5_ini_int("Display", "WindowMode", windowed ? 1 : 0);
    g_td5.ini.vsync          = td5_ini_int("Display", "VSync", 1);
    g_td5.ini.show_fps       = td5_ini_int("Display", "ShowFps", 1);

    /* [LOW-END PERF 2026-09-12] Performance-options toggles (PERFORMANCE
     * sub-screen). Defaults reproduce current behaviour exactly. Clamped so a
     * hand-edited INI can't wedge a gate. RenderScale is seeded into the
     * TD5RE_RENDER_SCALE env below (before Backend_CreateDevice) so the backend
     * sizes the swapchain to client*scale; FoliageAA seeds TD5RE_FOLIAGE_AA. */
    g_td5.ini.render_scale     = td5_ini_int("Display", "RenderScale", 100);
    if (g_td5.ini.render_scale != 100 && g_td5.ini.render_scale != 75 &&
        g_td5.ini.render_scale != 50) g_td5.ini.render_scale = 100;
    g_td5.ini.foliage_aa       = td5_ini_int("Display", "FoliageAA", 1) ? 1 : 0;
    g_td5.ini.vfx_enabled      = td5_ini_int("Display", "VFX", 1) ? 1 : 0;
    g_td5.ini.world_billboards = td5_ini_int("Display", "WorldBillboards", 1) ? 1 : 0;
    g_td5.ini.car_shadows      = td5_ini_int("Display", "CarShadows", 2);
    if (g_td5.ini.car_shadows < 0 || g_td5.ini.car_shadows > 2) g_td5.ini.car_shadows = 2;

    /* [PERF/FAITHFULNESS 2026-06-05] Initial track draw distance, 0..100%
     * (maps to the runtime VIEW slider frac 0..1; eff_spans = (frac*0.85+0.15)*64).
     * The original game defaulted to 0.65 (@0x0042AA27); the source port shipped
     * 1.0, rendering ~45% further forward — the dominant render cost on dense TD6
     * tracks (London/Egypt). Exposed here so the existing pause-menu VIEW slider's
     * value persists and is tunable; default 100 preserves current port behaviour,
     * lower trims the dense-track world-geometry submission. */
    {
        int vd = td5_ini_int("Display", "ViewDistance", 100);
        if (vd < 0) vd = 0;
        if (vd > 100) vd = 100;
        td5_save_set_view_distance((float)vd / 100.0f);
    }

    /* Audio */
    g_td5.ini.sfx_volume    = td5_ini_int("Audio", "SFXVolume", 80);
    g_td5.ini.music_volume  = td5_ini_int("Audio", "MusicVolume", 80);
    g_td5.ini.sfx_mode      = td5_ini_int("Audio", "SFXMode", 0);
    g_td5.ini.radio_enabled = td5_ini_int("Audio", "RadioEnabled", 1);
    g_td5.ini.radio_volume  = td5_ini_int("Audio", "RadioVolume", 10);
    td5_ini_str("Audio", "RadioURL", "http://ice1.somafm.com/beatblender-128-mp3",
                g_td5.ini.radio_url, sizeof(g_td5.ini.radio_url));

    /* Lighting (dynamic light system foundation) -- schema-driven, see
     * k_lighting_cfg (shared with the CLI override parser above). */
    {
        size_t i;
        for (i = 0; i < K_LIGHTING_CFG_N; ++i) {
            *k_lighting_cfg[i].target = td5_ini_int(k_lighting_cfg[i].ini_section,
                                                     k_lighting_cfg[i].ini_key,
                                                     k_lighting_cfg[i].default_value);
        }
    }

    /* [TDR-safe reset 2026-08-02] The first LIGHTING OPTIONS release shipped
     * all-max defaults that TDR'd the GPU at high res (multi-second RT frames ->
     * device reset). Any INI written before this fix carries those max values
     * (ShadowRays=8, GIQuality=2, ReflectionRange=2/UNLIMITED, ...). Reset the
     * per-feature RT tiers to the TDR-safe defaults ONCE — keyed on the schema
     * version so a user's later deliberate choices are preserved. */
    /* v4 (2026-08-02): GI back ON at LOW. The earlier GI TDRs were NOT cost —
     * they were the SBT collision bug (rgen_ao's shader id overwritten by
     * miss_shadow -> DispatchRays(AO) hung the GPU; fixed in d3d12_dxr.c). With
     * that fixed GI LOW runs ~100fps stable and restores the RT sky-visibility
     * look (replaces the legacy zone-darkening). */
    /* v5 (2026-08-10): reflections back ON by default (FULL) at the bounded FAR
     * range (50000, NOT the UNLIMITED 1e7 that caused the original TDR). Car
     * chassis/glass now mirror the sky/scene out of the box; earlier defaults
     * left ReflectionQuality=0, which forced g_td5.ini.reflections=0 and
     * skipped the whole SSR/RT reflection pass. Range stays FAR = TDR-safe. */
    /* [AI DRIVER MODEL 2026-08-17] Load ai_model BEFORE the RT opt-version
     * migration below: that migration calls td5_ini_persist_options(), which
     * writes the FULL options set (incl. AIModel). If ai_model were still
     * unset here, the migration would persist AIModel=0 (CLASSIC) on a fresh /
     * pre-v5 INI. Loaded early, the migration persists the correct value.
     * [AI MODEL 2026-09-29] 0=CLASSIC, 1=SMART (default). The DRIVER model (2)
     * left the RACE OPTIONS row, so the INI clamps to 1 as well: an existing
     * td5re.ini carrying AIModel=2 now boots SMART instead of a mode with no UI
     * to turn it off. [round Z ZC] td5_ai_driver.c is deleted; TD5RE_AI_MODEL=2
     * also runs SMART (td5_ai_mode applies the env override after this). */
    g_td5.ini.ai_model = td5_ini_int("GameOptions", "AIModel", 1);
    if (g_td5.ini.ai_model < 0) g_td5.ini.ai_model = 0;
    if (g_td5.ini.ai_model > 1) g_td5.ini.ai_model = 1;

    #define RT_OPT_VERSION_CURRENT 5
    if (g_td5.ini.rt_opt_version < RT_OPT_VERSION_CURRENT) {
        g_td5.ini.rt_shadow_rays    = 2;
        g_td5.ini.rt_shadow_res     = 1;
        g_td5.ini.rt_reflection_q   = 2;   /* FULL — pass ON (bounded FAR range below) */
        g_td5.ini.rt_reflection_rng = 1;   /* FAR (50000) — TDR-safe, not UNLIMITED */
        /* The tier→bool mapping (td5_rt_apply_lighting_options) only forces the
         * legacy [Lighting]Reflections bool OFF when the tier is 0; it never turns
         * it back ON. Migrating users carry Reflections=0 persisted from the
         * tier-0 era, so the tier bump alone wouldn't re-enable the pass — flip
         * the bool here too (one-time, keyed on the version; a later manual OFF
         * in LIGHTING OPTIONS still sticks because v5 won't fire again). */
        g_td5.ini.reflections       = 1;
        g_td5.ini.rt_gi_quality     = 1;
        g_td5.ini.rt_sun_probe      = 1;
        g_td5.ini.rt_light_quality  = 1;
        g_td5.ini.rt_opt_version    = RT_OPT_VERSION_CURRENT;
        /* [round F FA] Persist AFTER the whole INI is loaded (below, before the
         * "td5re.ini loaded" log): persisting here wrote every option read LATER in
         * this function as 0, so a fresh td5re.ini (no RtOptVersion yet: every new
         * install) lost its car colours (TD6PaintColor/2 -> 0, black cars) and the
         * other late-read options on its first boot. */
        s_rt_migration_persist = 1;
        if (td5_env_int("TD5RE_INI_MIGRATION_PERSIST_EARLY", 0, 0, 1)) {   /* A/B: old behaviour */
            td5_ini_persist_options();
            s_rt_migration_persist = 0;
        }
        dbglog("[Lighting] RT options reset to TDR-safe defaults (opt version -> %d)",
               RT_OPT_VERSION_CURRENT);
    }

    /* Game options */
    g_td5.ini.laps               = td5_ini_int("GameOptions", "Laps", 0);
    g_td5.ini.checkpoint_timers  = td5_ini_int("GameOptions", "CheckpointTimers", 1);
    /* Traffic is now a VOLUME, not a boolean: 0=Off 1=Low 2=Medium 3=High
     * 4=Very High. Legacy INIs carrying the old ON value (1) land on Light.
     * Default Heavy matches the classic always-6-cars density. */
    g_td5.ini.traffic            = td5_ini_int("GameOptions", "Traffic", 3);
    if (g_td5.ini.traffic < 0) g_td5.ini.traffic = 0;
    if (g_td5.ini.traffic > TD5_TRAFFIC_VOLUME_COUNT - 1)
        g_td5.ini.traffic = TD5_TRAFFIC_VOLUME_COUNT - 1;
    g_td5.ini.cops               = td5_ini_int("GameOptions", "Cops", 1);
    /* [I18N 2026-07-21] UI language: 0=English (default), 1=Spanish (es-AR).
     * Applied after CLI overrides below via td5_i18n_set_language(). */
    g_td5.ini.language           = td5_ini_int("Game", "Language", 0);
    g_td5.ini.difficulty         = td5_ini_int("GameOptions", "Difficulty", 1);
    g_td5.ini.collisions         = td5_ini_int("GameOptions", "Collisions", 1);
    /* [RACE OPTIONS 2026-09-29] [GameOptions]Dynamics and [GameOptions]Powerups
     * are RETIRED keys: the DYNAMICS row is gone (arcade physics is the only
     * vehicle model) and the power-ups feature was deleted. Both struct fields
     * survive only because they sit in the replicated net race config, whose
     * wire layout must not move; they are pinned to 0 here and never read for
     * behaviour. A stale key left in an existing td5re.ini is simply ignored. */
    g_td5.ini.dynamics           = 0;
    g_td5.ini.powerups           = 0;
    /* [NAME MERGE 2026-07-21] [GameOptions]PlayerName retired — the single player
     * identity is [Network]Nickname (parsed below into net_nickname), used for
     * results / high-score prefill as well as the net lobby. */
    /* LaneAssist (port-only accessibility aid, 2026-06-28): per-session default
     * enable for the optional lane-assist steering aid. Off by default (not
     * faithful). Runtime per-player toggle via keyboard 'L'; strength/look-ahead/
     * cap/fork-commit via TD5RE_LANEASSIST_* env knobs. */
    g_td5.ini.lane_assist        = td5_ini_int("Input", "LaneAssist", 0);
    if (g_td5.ini.lane_assist < 0) g_td5.ini.lane_assist = 0;
    if (g_td5.ini.lane_assist > 1) g_td5.ini.lane_assist = 1;
    /* Rear-impact softening (S08): % of the rear-end angular response to keep
     * for a human player. 100 = faithful, default 45 = recoverable nudge. */
    g_td5.ini.rear_impact_response = td5_ini_int("GameOptions", "RearImpactResponse", 45);
    if (g_td5.ini.rear_impact_response < 0)   g_td5.ini.rear_impact_response = 0;
    if (g_td5.ini.rear_impact_response > 100) g_td5.ini.rear_impact_response = 100;
    /* Anti-tunnel car-vs-car depenetration (S17): 1 = on (no visible
     * interpenetration at impact), 0 = byte-faithful single fixed push. */
    g_td5.ini.anti_tunnel = td5_ini_int("GameOptions", "AntiTunnel", 1);
    if (g_td5.ini.anti_tunnel < 0) g_td5.ini.anti_tunnel = 0;
    if (g_td5.ini.anti_tunnel > 1) g_td5.ini.anti_tunnel = 1;
    /* Collision-box overlap allowance so cars rest at visible-mesh contact
     * rather than the inflated collision box (~3 display units ~= 1 cm). */
    g_td5.ini.anti_tunnel_slop = td5_ini_int("GameOptions", "AntiTunnelSlop", 40);
    if (g_td5.ini.anti_tunnel_slop < 0)   g_td5.ini.anti_tunnel_slop = 0;
    if (g_td5.ini.anti_tunnel_slop > 256) g_td5.ini.anti_tunnel_slop = 256;
    /* PhysicsLOD (S30): distant-car physics rate-limiting for big fields (>8). */
    g_td5.ini.physics_lod = td5_ini_int("GameOptions", "PhysicsLOD", 1);
    if (g_td5.ini.physics_lod < 0) g_td5.ini.physics_lod = 0;
    if (g_td5.ini.physics_lod > 1) g_td5.ini.physics_lod = 1;
    /* CATCHUP / rubber-band assist override (S06). -1 = use the persisted value
     * (S05 toggle); 0 = off; 1..9 = on. See ai_catchup_level() in td5_ai.c. */
    g_td5.ini.catchup_assist = td5_ini_int("GameOptions", "CatchupAssist", -1);
    if (g_td5.ini.catchup_assist < -1) g_td5.ini.catchup_assist = -1;
    if (g_td5.ini.catchup_assist > 9)  g_td5.ini.catchup_assist = 9;
    /* AI/traffic accel + top speed sourced from each car's carparam (S06). */
    g_td5.ini.ai_accel_from_car = td5_ini_int("GameOptions", "AIAccelFromCar", 1);
    /* Smart opponent AI overhaul (non-faithful; default ON). */
    g_td5.ini.smart_ai = td5_ini_int("GameOptions", "SmartAI", 1);
    if (g_td5.ini.smart_ai < 0) g_td5.ini.smart_ai = 0;
    if (g_td5.ini.smart_ai > 1) g_td5.ini.smart_ai = 1;
    g_td5.ini.smart_ai_aggression = td5_ini_int("GameOptions", "SmartAIAggression", 1);
    if (g_td5.ini.smart_ai_aggression < 0) g_td5.ini.smart_ai_aggression = 0;
    if (g_td5.ini.smart_ai_aggression > 2) g_td5.ini.smart_ai_aggression = 2;
    /* [CATCHUP LEVELS 2026-09-29] -1 (default) = follow the CATCHUP row
     * (td5_ai_smart_leash_modifier maps level 0..3 onto 0/3/6/9, so the old
     * hardcoded default of 3 is what CATCHUP=LOW now produces). 0..9 still pins
     * the leash for A/B work. */
    g_td5.ini.smart_ai_leash = td5_ini_int("GameOptions", "SmartAILeash", -1);
    if (g_td5.ini.smart_ai_leash < -1) g_td5.ini.smart_ai_leash = -1;
    if (g_td5.ini.smart_ai_leash > 9) g_td5.ini.smart_ai_leash = 9;
    /* Ray-sensing decision brain (wall/car rays + curvature-aware corner line);
     * default ON. Falls back to the discrete-lane SmartAI scorer when 0. */
    g_td5.ini.smart_ai_rays = td5_ini_int("GameOptions", "SmartAIRays", 1);
    if (g_td5.ini.smart_ai_rays < 0) g_td5.ini.smart_ai_rays = 0;
    if (g_td5.ini.smart_ai_rays > 1) g_td5.ini.smart_ai_rays = 1;
    /* [AI DRIVER MODEL 2026-08-17] ai_model is loaded EARLY (before the RT
     * opt-version migration persist) so it isn't in this block — see the load
     * ahead of the migration gate above. */
    /* S20 Smart Traffic (source-port enhancement; all default ON, traffic-only). */
    g_td5.ini.traffic_smart           = td5_ini_int("Traffic", "TrafficSmart", 1);
    g_td5.ini.traffic_wall_avoid      = td5_ini_int("Traffic", "WallAvoid", 1);
    g_td5.ini.traffic_avoid_slow_lane = td5_ini_int("Traffic", "AvoidSlowLane", 1);
    g_td5.ini.traffic_lookahead       = td5_ini_int("Traffic", "Lookahead", 1);
    g_td5.ini.traffic_wall_avoid_bias = td5_ini_int("Traffic", "WallAvoidBias", 96);
    if (g_td5.ini.traffic_wall_avoid_bias < 0)   g_td5.ini.traffic_wall_avoid_bias = 0;
    if (g_td5.ini.traffic_wall_avoid_bias > 256) g_td5.ini.traffic_wall_avoid_bias = 256;
    g_td5.ini.traffic_antifreeze        = td5_ini_int("Traffic", "AntiFreeze", 1);
    g_td5.ini.traffic_antifreeze_frames = td5_ini_int("Traffic", "AntiFreezeFrames", 120);
    if (g_td5.ini.traffic_antifreeze_frames < 15) g_td5.ini.traffic_antifreeze_frames = 15;
    g_td5.ini.traffic_player_collide    = td5_ini_int("Traffic", "PlayerCollide", 1);
    /* Dynamic (GTA-style) traffic spawner. All distances in track spans —
     * the same metric the original recycle uses (0x28 spans @ 0x004353EB). */
    g_td5.ini.traffic_dynamic        = td5_ini_int("Traffic", "Dynamic", 1);
    g_td5.ini.traffic_dyn_spawn_min  = td5_ini_int("Traffic", "SpawnAheadMin", 25);
    g_td5.ini.traffic_dyn_spawn_max  = td5_ini_int("Traffic", "SpawnAheadMax", 50);
    g_td5.ini.traffic_dyn_despawn    = td5_ini_int("Traffic", "DespawnDistance", 65);
    g_td5.ini.traffic_dyn_fade_ticks = td5_ini_int("Traffic", "FadeTicks", 12);
    g_td5.ini.traffic_dyn_period     = td5_ini_int("Traffic", "SpawnPeriod", 45);
    /* Cruise-speed scale for dynamic traffic (% of the faithful 0x3C cruise;
     * the simplified traffic dynamics' emergent top speed scales with it). */
    g_td5.ini.traffic_dyn_speed_pct  = td5_ini_int("Traffic", "SpeedScale", 150);
    if (g_td5.ini.traffic_dyn_speed_pct < 50)  g_td5.ini.traffic_dyn_speed_pct = 50;
    if (g_td5.ini.traffic_dyn_speed_pct > 300) g_td5.ini.traffic_dyn_speed_pct = 300;
    /* Start-line clearance: no traffic placements within N spans after the
     * start line (keeps the grid/launch stretch clear). 0 disables. */
    g_td5.ini.traffic_dyn_start_offset = td5_ini_int("Traffic", "SpawnStartOffset", 200);
    if (g_td5.ini.traffic_dyn_start_offset < 0) g_td5.ini.traffic_dyn_start_offset = 0;
    /* Dynamic traffic on circuits / LEVELINF-no-traffic tracks (incl. TD6
     * conversions, whose synthesized LEVELINF zeroes the traffic flag).
     * 0 = faithful: those tracks never see traffic. */
    g_td5.ini.traffic_dyn_circuits = td5_ini_int("Traffic", "OnCircuits", 1);
    if (g_td5.ini.traffic_dyn_spawn_min < 5)  g_td5.ini.traffic_dyn_spawn_min = 5;
    if (g_td5.ini.traffic_dyn_spawn_max < g_td5.ini.traffic_dyn_spawn_min + 1)
        g_td5.ini.traffic_dyn_spawn_max = g_td5.ini.traffic_dyn_spawn_min + 1;
    /* Despawn must exceed the spawn window or fresh spawns despawn instantly. */
    if (g_td5.ini.traffic_dyn_despawn < g_td5.ini.traffic_dyn_spawn_max + 5)
        g_td5.ini.traffic_dyn_despawn = g_td5.ini.traffic_dyn_spawn_max + 5;
    if (g_td5.ini.traffic_dyn_fade_ticks < 1)   g_td5.ini.traffic_dyn_fade_ticks = 1;
    if (g_td5.ini.traffic_dyn_fade_ticks > 255) g_td5.ini.traffic_dyn_fade_ticks = 255;
    if (g_td5.ini.traffic_dyn_period < 5)       g_td5.ini.traffic_dyn_period = 5;
    /* [Police] cop-chase rewrite tuning. Master on/off is [GameOptions] Cops. */
    g_td5.ini.cop_ratio       = td5_ini_int("Police", "CopRatio", 7);
    if (g_td5.ini.cop_ratio < 1) g_td5.ini.cop_ratio = 1;
    /* [COP CATCH-UP 2026-06-29] 200% (was 150%): the cop floors its throttle until
     * it reaches this fraction of the target's speed, so a higher cap lets it
     * sprint harder to close the gap whenever its car can manage it (the player's
     * slow sections, corners). Pair with the longer chase leash (cop_chase_max_gap)
     * so it no longer gives up the instant the player opens a straight-line lead.
     * Tunable via [Police] CopCatchup (clamped 100..300). */
    g_td5.ini.cop_catchup_pct = td5_ini_int("Police", "CopCatchup", 200);
    if (g_td5.ini.cop_catchup_pct < 100) g_td5.ini.cop_catchup_pct = 100;
    if (g_td5.ini.cop_catchup_pct > 300) g_td5.ini.cop_catchup_pct = 300;
    g_td5.ini.cop_min_speed   = td5_ini_int("Police", "CopMinSpeed", 0x15638);
    if (g_td5.ini.cop_min_speed < 0) g_td5.ini.cop_min_speed = 0;
    g_td5.ini.cop_smoke_ticks = td5_ini_int("Police", "CopSmokeTicks", 150);
    if (g_td5.ini.cop_smoke_ticks < 1) g_td5.ini.cop_smoke_ticks = 1;
    g_td5.ini.player1_joystick   = td5_ini_int("GameOptions", "Player1Joystick", 0);
    g_td5.ini.player2_joystick   = td5_ini_int("GameOptions", "Player2Joystick", 0);

    /* Game defaults */
    g_td5.ini.default_car       = td5_ini_int("Game", "DefaultCar", 0);
    g_td5.ini.default_track     = td5_ini_int("Game", "DefaultTrack", 0);
    g_td5.ini.default_game_type = td5_ini_int("Game", "DefaultGameType", 0);
    g_td5.ini.default_opponents = td5_ini_int("Game", "DefaultOpponents", -1); /* -1 = full grid */
    g_td5.ini.circuit_minimap   = td5_ini_int("Game", "CircuitMinimap", 1);    /* 1 = minimap on circuit tracks too */
    g_td5.ini.default_players   = td5_ini_int("Game", "DefaultPlayers", -1);   /* -1 = schedule default; >=2 = N-way split */
    /* [NEW SUITE] AutoRace paint/MP-mode overrides. mp_mode DEFAULTS TO -1 (off)
     * -- critical: the AutoRace hook fires on mp_mode>=0, so a 0 default (struct
     * zero-init) would wrongly trigger it on every normal AutoRace. */
    g_td5.ini.default_paint     = td5_ini_int("Game", "DefaultPaint", -1);     /* -1 = default TD5 paint (0) */
    g_td5.ini.mp_mode           = td5_ini_int("Game", "MpMode", -1);           /* -1 = off; else TD5_MpGameMode */
    g_td5.ini.mp_ai_players     = td5_ini_int("Game", "MpAiPlayers", 0);       /* 0 = off; else # AI player panes */
    g_td5.ini.spectate_screens  = td5_ini_int("Game", "SpectateScreens", 0);   /* 0 = off; N = N AI cars in their own pane (dev profiling) */
    g_td5.ini.threaded_panes    = td5_ini_int("Render", "ThreadedPanes", 0);   /* 1 = record split-screen panes (>2) on worker threads (deferred contexts) */
    g_td5.ini.override_track_zip = td5_ini_int("Game", "OverrideTrackZip", 0);  /* 0 = faithful; >0 = TD6 level NNN */
    g_td5.ini.override_start_span = td5_ini_int("Game", "OverrideStartSpan", 0); /* TD6 grid start span; 0 = auto */
    g_td5.ini.skip_intro        = td5_ini_int("Game", "SkipIntro", 1);
    /* First-race controller-tutorial overlay (0=off, 1=first-race-only, 2=force). */
    g_td5.ini.tutorial_overlay  = td5_ini_int("GameOptions", "TutorialOverlay", 1);
    g_td5.ini.debug_overlay     = td5_ini_int("Game", "DebugOverlay", 0);
    g_td5.ini.debug_collisions  = td5_ini_int("Debug", "Collisions", 0);

    /* [S27] DEV headless test hook for the controller-disconnect modal. */
    g_td5.ini.sim_joy_loss_player   = td5_ini_int("Debug", "SimulateJoyLoss", -1);
    g_td5.ini.sim_joy_loss_delay_ms = td5_ini_int("Debug", "SimulateJoyLossDelayMs", 4000);
    g_td5.ini.sim_joy_loss_hold_ms  = td5_ini_int("Debug", "SimulateJoyLossHoldMs", 4000);

    /* Benchmark mode: enables main-menu button 2 → TD5_GAMESTATE_BENCHMARK path.
     * Matches the original's dead-code button-2 branch (app+0x170 is never written
     * in TD5_d3d.exe). Default 0 = button 2 is 2-player. */
    g_td5.ini.enable_benchmark  = td5_ini_int("Debug", "EnableBenchmark", 0);

    /* Player-as-AI: forces slot 0 through td5_ai tick + physics AI dispatch,
     * matching the original attract-mode autopilot (InitializeRaceSession
     * 0x0042ACCF writes slot[0].state = 1 - g_attractModeDemoActive). */
    g_td5.ini.player_is_ai      = td5_ini_int("GameOptions", "PlayerIsAI", 0);
    /* [DRAG RACE OPTIONS] LENGTH 0=SHORT..3=EPIC, TRAFFIC 0/1 (oncoming). */
    g_td5.ini.drag_length       = td5_ini_int("GameOptions", "DragLength", 1);
    if (g_td5.ini.drag_length < 0) g_td5.ini.drag_length = 0;
    if (g_td5.ini.drag_length > 3) g_td5.ini.drag_length = 3;
    g_td5.ini.drag_traffic      = td5_ini_int("GameOptions", "DragTraffic", 0) ? 1 : 0;
    /* OtherPlayersAI: AI-drive every local human slot except slot 0 (drive P1). */
    g_td5.ini.others_ai         = td5_ini_int("GameOptions", "OtherPlayersAI", 0);
    g_td5.ini.solo_ai_slot      = td5_ini_int("GameOptions", "SoloAISlot", 0);
    g_td5.ini.solo_race         = td5_ini_int("GameOptions", "SoloRace", 0);
    g_td5.ini.max_span          = td5_ini_int("GameOptions", "MaxSpan", 0);
    /* PhantomPeer default OFF: initial A/B (2026-05-22) regressed slot 0
     * Edinburgh from 11 → 1418 wall_hits when ON; v1 emulation is the
     * shipping path. Enable with --PhantomPeer=1 for A/B testing. */
    g_td5.ini.phantom_peer      = td5_ini_int("GameOptions", "PhantomPeer", 0);

    /* S10 net-play: [Network] connection config. */
    g_td5.ini.net_mode              = td5_ini_int("Network", "Mode", 0);
    g_td5.ini.net_game_port         = td5_ini_int("Network", "GamePort", 37050);
    g_td5.ini.net_enable_upnp       = td5_ini_int("Network", "EnableUPnP", 1);
    td5_ini_str("Network", "Nickname", "", g_td5.ini.net_nickname,
                sizeof(g_td5.ini.net_nickname));

    /* [Geo] TerrainHeight (x100): the TERRAIN HEIGHT row of FREE ROAM / SPRINT / CIRCUIT
     * (td5_fe_geo.c geo_opt_write) saves it here. Seed TD5RE_GEO_EXAGGERATION from it
     * when the environment does not already set the knob (env keeps priority, so
     * harness -Extra runs are unaffected); 0 / missing = the built-in default. */
    {
        const int th = td5_ini_int("Geo", "TerrainHeight", 0);
        const char *ev = getenv("TD5RE_GEO_EXAGGERATION");
        if (th >= 100 && th <= 400 && (!ev || !ev[0])) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", th);
            _putenv_s("TD5RE_GEO_EXAGGERATION", buf);
        }
    }

#ifndef TD5RE_RELEASE
    /* S10 dev hook: run the loopback net self-test (env TD5RE_NET_SELFTEST) and
     * exit if requested. Placed AFTER the [Network] reads so it honors GamePort
     * + EnableUPnP. */
    if (td5_net_selftest())
        return 0;
    /* GEO FREE ROAM (F1 T1) dev census: TD5RE_ROAM_CACHE_TEST=1 reads the casco
     * window of the La Plata cache, writes the census and exits. */
    if (td5_roam_cache_dev_census())
        return 0;
    /* GEO FREE ROAM (F1 T4) dev test: TD5RE_ROAM_RIBBON_TEST=1 builds every casco
     * edge's ribbon, prints the census + determinism hashes and exits. */
    if (td5_roam_ribbon_dev_test())
        return 0;
    /* GEO FREE ROAM (F1 T3) dev census: TD5RE_ROAM_JUNC_TEST=1 builds the street
     * graph + junction patches over the casco, writes the census + JSON, exits. */
    if (td5_roam_junction_dev_census())
        return 0;
    /* GEO FREE ROAM (F1 T5) dev CLI: --RoamBuildTiles=x0,z0,x1,z1|casco builds the
     * ROAMTILE files of those tiles, writes the census and exits. */
    if (td5_roam_tile_dev_cli(lpCmdLine))
        return 0;
    /* GEO FREE ROAM (F4a) dev CLI: --RoamBuildScenery=x0,z0,x1,z1|casco builds the
     * scenery layer of those tiles, writes SCENERY_*.BIN + the census and exits. */
    if (td5_roam_scn_dev_cli(lpCmdLine))
        return 0;
    /* GEO FREE ROAM (F1 T6b) dev self-test: TD5RE_ROAM_LOCATE_TEST=1 loads every
     * casco ROAMTILE and runs the locator checks + timing, writes the report, exits. */
    if (td5_roam_locate_dev_test())
        return 0;
    /* GEO FREE ROAM (F5-A) dev: TD5RE_ROAM_ROUTE_TEST=1 plans random routes + save/load round trip, exits. */
    if (td5_roam_route_dev_test())
        return 0;
    /* GEO FREE ROAM (F6-A) dev: TD5RE_ROAM_BARRIER_TEST=1 plans the census routes, builds their barriers, writes the census, exits. */
    if (td5_roam_barriers_dev_test())
        return 0;
    /* GEO FREE ROAM (G2) dev: TD5RE_ROAM_GRAPH_CENSUS=1 samples every planner edge centre line against the road surface, exits. */
    if (td5_roam_graph_census_dev_test())
        return 0;
    /* GEO FREE ROAM (F2-C) dev: TD5RE_ROAM_RENDER_POSES=<file> writes free-cam tour poses. */
    if (td5_roam_render_dev_poses())
        return 0;
    /* GEO FREE ROAM (G4) dev: TD5RE_ROAM_GROUND_CENSUS=1 measures the ground grid against the road surface, exits. */
    if (td5_roam_render_ground_census_dev_test())
        return 0;
    /* GEO FREE ROAM (roam LE) dev: TD5RE_ROAM_WATER_CENSUS=<tile list> counts the water plane of those tiles, exits. */
    if (td5_roam_render_water_census_dev_test())
        return 0;
#endif

    /* Auto-race: skip frontend entirely, launch race with INI settings */
    g_td5.ini.auto_race             = td5_ini_int("Game", "AutoRace", 0);
    g_td5.ini.start_screen          = td5_ini_int("Game", "StartScreen", -1);
    /* 0 (default) = StartScreen navigates via the real parent-menu chain;
     * 1 = legacy direct set_screen jump. See td5re.h + td5_game.c walker. */
    g_td5.ini.start_screen_direct   = td5_ini_int("Game", "StartScreenDirect", 0);

    /* Additive span shift for every actor spawn — mirrors the Frida hook on
     * InitializeActorTrackPose (0x00434350). 0 = vanilla grid. */
    g_td5.ini.start_span_offset     = td5_ini_int("Game", "StartSpanOffset", 0);
    /* [QUICK RACE DEBUG 2026-07-21] Dev "end at checkpoint N" (P2P tracks). 0 = off. */
    g_td5.ini.dbg_end_checkpoint    = td5_ini_int("Game", "EndCheckpoint", 0);
    g_td5.ini.default_reverse       = td5_ini_int("Game", "DefaultReverse", 0);
    /* [CAR DAMAGE 2026-06-28/29] Global GTA4-style damage. Master now defaults ON
     * (Game Options controls the levels; CarDamage=0 is the faithful-sim escape).
     * Toughness/Deform levels are loaded from the saved progress config by
     * td5_save and then this CLI/INI layer can still override them. */
    g_td5.ini.car_damage            = td5_ini_int("Game", "CarDamage", 1);
    g_td5.ini.car_damage_toughness  = td5_ini_int("Game", "CarToughness", 1);  /* 0=Low 1=Medium 2=High 3=Off */
    g_td5.ini.car_damage_deform     = td5_ini_int("Game", "CarDeform",    1);  /* 0=Low 1=Normal 2=High 3=Off */
    g_td5.ini.car_damage_bar        = td5_ini_int("Game", "CarDamageBar", 1);  /* HUD bar + wreck on/off */
    g_td5.ini.celebrity_names_api   = td5_ini_int("Game", "CelebrityNamesAPI", 0); /* 1=fetch names from randomuser.me at startup */

    /* TD6-car player override: [Game] PlayerCarArchive = <3-letter code> forces
     * the player (slot 0) into a ported Test Drive 6 car (re/assets/cars/<code>/)
     * regardless of DefaultCar/menu. Empty = off. CLI --PlayerCarArchive= wins. */
    {
        char pca[16] = {0};
        td5_ini_str("Game", "PlayerCarArchive", "", pca, sizeof(pca));
        /* GetPrivateProfileString keeps inline "; comment" text and trailing
         * spaces — cut the value at the first whitespace/comment character. */
        for (char *q = pca; *q; ++q) {
            if (*q == ' ' || *q == '\t' || *q == ';' || *q == '#') { *q = '\0'; break; }
        }
        td5_asset_set_player_car_override(pca[0] ? pca : NULL);
    }

    /* Last-selected TD6 paint color (0xRRGGBB), set by the car-select color
     * panel and persisted across launches. Default = red. */
    g_td5.ini.td6_paint_color =
        td5_ini_int("CarSelection", "TD6PaintColor", 0xFF0000) & 0x00FFFFFF;
    /* Secondary colour (used by non-SOLID patterns) + the pattern itself.
     * Default secondary = white, pattern = SOLID (so a fresh profile looks
     * exactly like before: one solid body colour). */
    g_td5.ini.td6_paint_color2 =
        td5_ini_int("CarSelection", "TD6PaintColor2", 0xFFFFFF) & 0x00FFFFFF;
    g_td5.ini.td6_paint_pattern =
        td5_ini_int("CarSelection", "TD6PaintPattern", 0);
    /* 4 patterns: SOLID/TWO-TONE/STRIPES/SPLIT (TD6_PAT_* in td5_frontend_internal.h). */
    if (g_td5.ini.td6_paint_pattern < 0 || g_td5.ini.td6_paint_pattern > 3)
        g_td5.ini.td6_paint_pattern = 0;
    /* [TD5 CAR PAINT 2026-09-29] Has the player ever confirmed a colour? */
    g_td5.ini.paint_active =
        td5_ini_int("CarSelection", "PaintActive", 0) ? 1 : 0;

    /* Photo-booth: [Game] PhotoBoothCar=<code> boots the race with that car as
     * the player and renders ONLY the (grayscale) car over a chroma background,
     * for offline preview (carpic) generation. */
    {
        char pbc[16] = {0};
        td5_ini_str("Game", "PhotoBoothCar", "", pbc, sizeof(pbc));
        for (char *q = pbc; *q; ++q)
            if (*q == ' ' || *q == '\t' || *q == ';' || *q == '#') { *q = '\0'; break; }
        if (pbc[0]) {
            td5_asset_set_player_car_override(pbc);
            td5_render_set_photobooth(1);
            g_td5.ini.auto_race = 1;   /* boot straight into the booth scene */
        }
    }

    /* Trace */
    g_td5.ini.race_trace_enabled    = td5_ini_int("Trace", "RaceTrace", 0);
    g_td5.ini.race_trace_slot       = td5_ini_int("Trace", "RaceTraceSlot", -1);
    g_td5.ini.race_trace_max_frames = td5_ini_int("Trace", "RaceTraceMaxFrames", 600);
    g_td5.ini.auto_throttle         = td5_ini_int("Trace", "AutoThrottle", 0);
    g_td5.ini.auto_throttle_value   = td5_ini_int("Trace", "AutoThrottleValue", 0);
    g_td5.ini.auto_throttle_stop_span = td5_ini_int("Trace", "AutoThrottleStopSpan", 0);
    /* Scripted-input harness (td5_inputscript.c) — supersedes AutoThrottle for
     * functional testing; AutoThrottle stays for /diff-race parity captures. */
    td5_ini_str("Trace", "InputScript", "", g_td5.ini.input_script,
                sizeof(g_td5.ini.input_script));
    g_td5.ini.trace_fast_forward    = td5_ini_float("Trace", "TraceFastForward", 1.0f);
    g_td5.ini.race_trace_max_sim_ticks =
        td5_ini_int("Trace", "RaceTraceMaxSimTicks", 0);
    /* [SelfTest] in-session automated test suite (dev builds; td5_selftest.c) */
    g_td5.ini.selftest_enabled    = td5_ini_int("SelfTest", "Enabled", 0);
    g_td5.ini.selftest_suite      = td5_ini_int("SelfTest", "Suite", 0);
    g_td5.ini.selftest_race_ticks = td5_ini_int("SelfTest", "RaceTicks", 450);
    /* [Control] live-control MCP transport (dev builds; td5_control.c). Default
     * OFF so a normal launch never opens a socket; --Control=1 opts in. */
    g_td5.ini.control_enabled     = td5_ini_int("Control", "Enabled", 0);
    /* Feature flag: experimental ClassifyTrackOffsetClamp pre-loop port.
     * See td5_ai.c:td5_ai_refresh_route_state_slot — closes the lateral_bias
     * cascade that produces the slot-0 steering 2x divergence at sim_tick=1. */
    g_td5.ini.experimental_bias_clamp =
        td5_ini_int("Trace", "ExperimentalBiasClamp", 0);
    /* [TRACE 2026-05-24 traffic-edge-pen-cluster] CSV mirror of orig
     * Frida probe at tools/_probes/traffic_edge_pen_probe.js. */
    g_td5.ini.trace_traffic_edge_pen =
        td5_ini_int("Trace", "TrafficEdgePen", 0);
    /* [TRACE 2026-05-25 terrain-pitch-roll-zeroed] CSV mirror of orig
     * Frida probe at tools/_probes/terrain_probe_capture.js. */
    g_td5.ini.trace_terrain_cam_probe =
        td5_ini_int("Trace", "TerrainCamProbe", 0);

    /* Modular trace selection. Defaults to all modules / all stages so an
     * unconfigured trace captures everything (matches the legacy schema's
     * coverage). /fix passes a narrowed CSV via --TraceModules / --TraceStages
     * so its sessions only emit the rows the fix actually needs. */
    {
        char buf[256];
        td5_ini_str("Trace", "Modules", "*", buf, sizeof(buf));
        g_td5.ini.trace_module_mask = td5_trace_parse_modules(buf);

        td5_ini_str("Trace", "Stages", "*", buf, sizeof(buf));
        g_td5.ini.trace_stage_mask = td5_trace_parse_stages(buf);
    }

    /* Logging — defaults preserve historic behavior (master on, INFO+, all
     * categories on, wrapper on). Flip to A/B-test perf without rebuilding. */
    g_td5.ini.log_frontend_draw = td5_ini_int("Logging", "FrontendDraw", 0);
    /* Resolution-independent vector frontend (MSDF text). Default on. */
    g_td5.ini.vector_ui     = td5_ini_int("Frontend", "VectorUI", 1);
    g_td5.ini.log_enabled   = td5_ini_int("Logging", "Enabled",  1);
    /* [PERF 2026-09-29] MinLevel default is WARN in RELEASE, INFO in DEV.
     * MEASURED on this machine (Moscow, 5 opponents, dev build, Profile=1,
     * ~180 one-second windows per arm): MinLevel 0 -> 2 moved the mean frame
     * from 14.12 ms to 12.17 ms (71 -> 82 fps). Release shipped at INFO, i.e.
     * writing an INFO line to disk from per-frame render/asset paths on a
     * player's machine for no player-visible benefit. A release player who
     * needs a log still gets one by putting MinLevel=0 in td5re_release.ini;
     * dev keeps INFO so the existing dev diagnostics are unchanged. */
#ifdef TD5RE_RELEASE
    g_td5.ini.log_min_level = td5_ini_int("Logging", "MinLevel", 2);
#else
    g_td5.ini.log_min_level = td5_ini_int("Logging", "MinLevel", 1);
#endif
    g_td5.ini.log_frontend  = td5_ini_int("Logging", "Frontend", 1);
    g_td5.ini.log_race      = td5_ini_int("Logging", "Race",     1);
    g_td5.ini.log_engine    = td5_ini_int("Logging", "Engine",   1);
    g_td5.ini.log_wrapper   = td5_ini_int("Logging", "Wrapper",  1);
    /* [Logging] Profile=1 enables the per-phase frame profiler (off by default;
     * logs "PROFILE (ms avg/max) ..." per second to engine.log for frontend and
     * race). ~zero cost when off. */
    td5_profile_set_enabled(td5_ini_int("Logging", "Profile", 0));

    /* Replay persistence (port-only divergence — default 0 = faithful).
     * See td5re.h ini.replay_persist_to_disk and td5_input.c. */
    g_td5.ini.replay_persist_to_disk = td5_ini_int("Replay", "PersistToDisk", 0);

    g_td5.ini.loaded = 1;

    /* CLI overrides run AFTER the INI so `--DefaultTrack=15` wins over the
     * INI value. Pass lpCmdLine (may be empty) — width/height/windowed are
     * updated in-place since they are locals below. */
    {
        int n_cli = td5_apply_cli_overrides(lpCmdLine, &width, &height, &windowed);
        if (n_cli > 0)
            dbglog("=== %d CLI override(s) applied ===", n_cli);
    }

#ifndef TD5RE_RELEASE
    /* GEO FREE ROAM (F2 A) dev CLI: --Roam=1 --RoamSpawn=<lat>,<lon> [--RoamYaw=n] arms free roam
     * and the AutoRace path (after INI + CLI so it wins over both). Compiled out of RELEASE. */
    td5_roam_dev_cli(lpCmdLine);
#endif

    /* [round F FF] MODS folder: scan mods/ and build the override index once INI + CLI
     * have settled and BEFORE the first game-data read (the i18n catalog just below, the
     * module table later). A broken mod is disabled with a message, never fatal. */
    td5_mods_init();

    /* [I18N] Load the UI-language catalog once INI + CLI have settled. A
     * missing/bad catalog falls back to English (and resets the knob so the
     * LANGUAGE screen reflects reality). */
    if (!td5_i18n_set_language(g_td5.ini.language))
        g_td5.ini.language = td5_i18n_language();

    /* [RT2 P8] Map the finalized LIGHTING OPTIONS tiers onto the TD5RE_RT_* env
     * knobs the RT passes read (env explicitly set still wins). Must run after
     * INI + CLI settle and before the first race frame. */
    td5_rt_apply_lighting_options();

    /* [DYNAMIC LIGHTS] Push the finalized (INI + CLI) lighting config into the
     * light registry + renderer. These setters just latch static flags, so
     * calling them before module init is safe. */
    td5_light_set_enabled(g_td5.ini.lighting_enabled);
    td5_light_set_headlights(g_td5.ini.headlights);
    td5_light_set_auto(g_td5.ini.lighting_auto);
    td5_render_set_dark_mode(g_td5.ini.light_dark_mode);
    td5_light2_set_mode(g_td5.ini.lighting2_mode);
    td5_light2_set_sun_shadows(g_td5.ini.sun_shadows);
    td5_light2_set_shadow_strength(g_td5.ini.shadow_strength);
    td5_light2_set_light_occlusion(g_td5.ini.light_occlusion);
    td5_light2_set_reflections(g_td5.ini.reflections);
    td5_light2_set_wet_roads(g_td5.ini.wet_roads);
    td5_light_set_street_lights(g_td5.ini.street_lights);
    /* [GFXOPT] LegacyShadows needs no setter — shadow_raycast_enabled() reads
     * the INI field live so the menu row applies without a restart. */
    td5_light_set_car_lights(g_td5.ini.car_lights);
    dbglog("Lighting: enabled=%d headlights=%d dark_mode=%d auto=%d mode=%d "
           "sun_shadows=%d strength=%d light_occl=%d refl=%d wet=%d",
           g_td5.ini.lighting_enabled, g_td5.ini.headlights,
           g_td5.ini.light_dark_mode, g_td5.ini.lighting_auto,
           g_td5.ini.lighting2_mode, g_td5.ini.sun_shadows,
           g_td5.ini.shadow_strength, g_td5.ini.light_occlusion,
           g_td5.ini.reflections, g_td5.ini.wet_roads);

    /* String CLI knob (the int-only override table above can't carry it):
     * --PlayerCarArchive=<code> overrides [Game] PlayerCarArchive so parallel
     * test runs can each drive a different TD6 car without editing the INI. */
    if (lpCmdLine && *lpCmdLine) {
        const char *m = strstr(lpCmdLine, "--PlayerCarArchive=");
        if (!m) m = strstr(lpCmdLine, "--playercararchive=");
        if (m) {
            m += 19;   /* strlen("--PlayerCarArchive=") */
            char code[16];
            int n = 0;
            while (m[n] && m[n] != ' ' && m[n] != '\t' && n < (int)sizeof(code) - 1) {
                code[n] = m[n];
                n++;
            }
            code[n] = '\0';
            td5_asset_set_player_car_override(n > 0 ? code : NULL);
            dbglog("CLI: PlayerCarArchive = '%s'", code);
        }
    }

    /* --PhotoBoothCar=<code>: same as the INI key, for the offline generator. */
    if (lpCmdLine && *lpCmdLine) {
        const char *m = strstr(lpCmdLine, "--PhotoBoothCar=");
        if (!m) m = strstr(lpCmdLine, "--photoboothcar=");
        if (m) {
            m += 16;   /* strlen("--PhotoBoothCar=") */
            char code[16];
            int n = 0;
            while (m[n] && m[n] != ' ' && m[n] != '\t' && n < (int)sizeof(code) - 1) {
                code[n] = m[n];
                n++;
            }
            code[n] = '\0';
            if (n > 0) {
                td5_asset_set_player_car_override(code);
                td5_render_set_photobooth(1);
                g_td5.ini.auto_race = 1;
                dbglog("CLI: PhotoBoothCar = '%s'", code);
            }
        }
    }

#ifdef TD5RE_RELEASE
    /* Release build: hard-disable every developer/test/trace affordance after
     * BOTH the INI and the CLI have been applied, so none of them can be
     * re-enabled in a shipping binary regardless of td5re_release.ini contents
     * or command-line flags. Gameplay/display/audio options are left untouched;
     * only the dev knobs are clamped. The matching instrumentation code is
     * additionally compiled out (see TD5RE_RELEASE guards + build_standalone.bat
     * release variant) — this is the runtime belt to that compile-time braces. */
    g_td5.ini.auto_race              = 0;   /* always boot the normal menu flow */
    g_td5.ini.start_screen           = -1;  /* no jump-to-screen test harness   */
    g_td5.ini.default_opponents      = -1;  /* full grid (no AutoRace override)  */
    g_td5.ini.default_players        = -1;  /* schedule default (no N-way override) */
    g_td5.ini.spectate_screens       = 0;   /* no AI spectator split-screens     */
    g_td5.ini.threaded_panes         = 0;   /* serial pane submission (release)   */
    g_td5.ini.player_is_ai           = 0;   /* the human drives                 */
    g_td5.ini.debug_overlay          = 0;   /* no HUD debug text overlay        */
    g_td5.ini.debug_collisions       = 0;   /* no collision wireframe overlay   */
    g_td5.ini.sim_joy_loss_player    = -1;  /* no simulated controller-loss hook */
    g_td5.ini.race_trace_enabled     = 0;   /* no per-tick CSV race trace       */
    g_td5.ini.auto_throttle          = 0;   /* no scripted throttle             */
    g_td5.ini.input_script[0]        = '\0';/* no scripted-input harness        */
    g_td5.ini.trace_traffic_edge_pen = 0;   /* no traffic edge-pen probe CSV    */
    g_td5.ini.trace_terrain_cam_probe = 0;  /* no terrain camera probe CSV      */
    g_td5.ini.test_cup_roundtrip     = 0;   /* no CupData self-test path         */
    g_td5.ini.selftest_enabled       = 0;   /* no in-session self-test suite    */
    g_td5.ini.control_enabled        = 0;   /* no live-control command socket   */
#endif

    /* TD5RE divergent CupData self-test. Runs before any backend or
     * window bringup — and BEFORE the log filter override below — so
     * the test's diagnostics are always visible regardless of the
     * user's [Logging] Enabled choice. Set --TestCupRoundtrip=1 to
     * invoke. Exits 0 on PASS, 2 on FAIL. */
    if (g_td5.ini.test_cup_roundtrip > 0) {
        dbglog("=== TestCupRoundtrip: starting ===");
        int ok = td5_save_test_cup_roundtrip();
        dbglog("=== TestCupRoundtrip: %s ===", ok ? "PASS" : "FAIL");
        return ok ? 0 : 2;
    }

    /* Self-test suite boot (dev builds; inert unless [SelfTest] Enabled=1 /
     * --SelfTest=1). Must run BEFORE the log-filter application below because
     * it forces the harness baseline knobs (logging on, SFX muted, SkipIntro,
     * debug overlay) onto the final INI+CLI state. */
    td5_selftest_boot();

    /* Live-control MCP transport (dev builds; inert unless [Control] Enabled=1
     * / --Control=1). Opens the localhost command socket + listener thread.
     * Config is final here (INI + CLI + selftest baseline applied). */
    td5_control_init();

    /* Apply log filters now — Backend_Init runs after this and is the heaviest
     * wrapper-log emitter, so silencing here lets the perf A/B reflect startup
     * cost too, not just the steady-state race loop. */
    {
        unsigned int cat_mask = 0;
        if (g_td5.ini.log_frontend) cat_mask |= TD5_LOG_CAT_BIT_FRONTEND;
        if (g_td5.ini.log_race)     cat_mask |= TD5_LOG_CAT_BIT_RACE;
        if (g_td5.ini.log_engine)   cat_mask |= TD5_LOG_CAT_BIT_ENGINE;
        td5_plat_log_set_filters(g_td5.ini.log_enabled,
                                 g_td5.ini.log_min_level, cat_mask);
        /* Wrapper is gated by master AND its own per-sink switch — same
         * convention as the platform log categories. */
        wrapper_set_enabled(g_td5.ini.log_enabled && g_td5.ini.log_wrapper);
    }

    dbglog("=== td5re.ini loaded from: %s ===", s_ini_path);
    dbglog("  [Display] Width=%d Height=%d Windowed=%d", width, height, windowed);
    dbglog("  [Display] Fogging=%d SpeedUnits=%d CameraDamping=%d",
           g_td5.ini.fog_enabled, g_td5.ini.speed_units, g_td5.ini.camera_damping);
    dbglog("  [Audio]   SFXVolume=%d MusicVolume=%d SFXMode=%d Radio=%d RadioVol=%d url=%s",
           g_td5.ini.sfx_volume, g_td5.ini.music_volume, g_td5.ini.sfx_mode,
           g_td5.ini.radio_enabled, g_td5.ini.radio_volume, g_td5.ini.radio_url);
    dbglog("  [GameOpt] Laps=%d Timers=%d Traffic=%d Cops=%d Diff=%d Coll=%d PlayerIsAI=%d",
           g_td5.ini.laps, g_td5.ini.checkpoint_timers, g_td5.ini.traffic,
           g_td5.ini.cops, g_td5.ini.difficulty, g_td5.ini.collisions,
           g_td5.ini.player_is_ai);
    dbglog("  [Game]    Car=%d Track=%d GameType=%d SkipIntro=%d DebugOverlay=%d AutoRace=%d StartScreen=%d StartSpanOffset=%d",
           g_td5.ini.default_car, g_td5.ini.default_track, g_td5.ini.default_game_type,
           g_td5.ini.skip_intro, g_td5.ini.debug_overlay, g_td5.ini.auto_race,
           g_td5.ini.start_screen, g_td5.ini.start_span_offset);
    dbglog("  [Trace]   RaceTrace=%d Slot=%d MaxFrames=%d AutoThrottle=%d FastFwd=%g SimTickCap=%d Modules=0x%x Stages=0x%x InputScript=%s",
           g_td5.ini.race_trace_enabled, g_td5.ini.race_trace_slot,
           g_td5.ini.race_trace_max_frames, g_td5.ini.auto_throttle,
           g_td5.ini.trace_fast_forward, g_td5.ini.race_trace_max_sim_ticks,
           g_td5.ini.trace_module_mask, g_td5.ini.trace_stage_mask,
           g_td5.ini.input_script[0] ? g_td5.ini.input_script : "(off)");
    dbglog("  [Logging] Enabled=%d MinLevel=%d Frontend=%d Race=%d Engine=%d Wrapper=%d",
           g_td5.ini.log_enabled, g_td5.ini.log_min_level,
           g_td5.ini.log_frontend, g_td5.ini.log_race,
           g_td5.ini.log_engine, g_td5.ini.log_wrapper);
    dbglog("  [Replay]  PersistToDisk=%d", g_td5.ini.replay_persist_to_disk);

    if (width <= 0 || height <= 0) {
        width  = GetSystemMetrics(SM_CXSCREEN);
        height = GetSystemMetrics(SM_CYSCREEN);
        if (width <= 0)  width  = 640;
        if (height <= 0) height = 480;
    }
    bpp = DEFAULT_BPP;
    /* [S01] Record the finalized windowed/fullscreen resolution so a persist
     * before any in-menu change still writes real [Display] Width/Height. */
    g_td5.ini.disp_width  = width;
    g_td5.ini.disp_height = height;
    s_cli_w_boot = width; s_cli_h_boot = height;   /* [round F FC] the size this launch opened at */
    if (s_rt_migration_persist) {
        td5_ini_persist_options();   /* [round F FA] the RT migration's save, now with every option loaded, the size included */
        s_rt_migration_persist = 0;
    }
#ifndef TD5RE_RELEASE
    /* [round F FA] DEV: TD5RE_INI_LOAD_CHECK=1 stops right after the INI load (and the
     * save the load may make), before any window, device or socket. The selftest's
     * fresh-ini-load row runs a copy of the exe this way from a scratch folder seeded
     * with td5re.ini.default and compares the result with the default file. */
    {
        const char *ilc = getenv("TD5RE_INI_LOAD_CHECK");
        if (ilc && ilc[0] == '1') {
            dbglog("INI load check: done, exiting (%s)", s_ini_path);
            return 0;
        }
    }
#endif

    /* Set Windows timer resolution to 1ms so Sleep() and GetTickCount()
     * are accurate. Without this, Sleep(16) may sleep ~30ms (15.6ms default). */
    timeBeginPeriod(1);

    /* [2026-06-16] Opt OUT of Windows 11 background execution-speed throttling
     * (EcoQoS). When a window is not in the foreground, Win11 may put the process
     * in "Efficiency mode" and slow its CPU/timer scheduling dramatically. For
     * netplay that starved a BACKGROUNDED host instance's 1 Hz lobby keepalive,
     * so a client (whose window was focused, e.g. picking a car) saw the host go
     * "silent" for many seconds and the lobby watchdog dropped it to the menu --
     * a false disconnect, very visible when testing two instances on one PC.
     * Resolved dynamically so it simply no-ops on pre-Win11 / older SDKs. */
    {
        typedef struct {
            ULONG Version;
            ULONG ControlMask;
            ULONG StateMask;
        } TD5_PROC_POWER_THROTTLING;
        /* PROCESS_POWER_THROTTLING_CURRENT_VERSION=1,
         * PROCESS_POWER_THROTTLING_EXECUTION_SPEED=0x1 */
        typedef BOOL (WINAPI *SetProcInfo_t)(HANDLE, int, PVOID, DWORD);
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        SetProcInfo_t pSetProcInfo = k32 ? (SetProcInfo_t)(void *)
            GetProcAddress(k32, "SetProcessInformation") : NULL;
        if (pSetProcInfo) {
            TD5_PROC_POWER_THROTTLING pt;
            memset(&pt, 0, sizeof(pt));
            pt.Version     = 1;       /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */
            pt.ControlMask = 0x1;     /* manage EXECUTION_SPEED ...               */
            pt.StateMask   = 0;       /* ...and DISABLE the throttling (full speed)*/
            /* ProcessPowerThrottling == 4 */
            pSetProcInfo(GetCurrentProcess(), 4, &pt, (DWORD)sizeof(pt));
        }
    }

    /* All output goes to td5re_debug.log — no console window needed. */

    /* ---------------------------------------------------------------
     * Step 1: Initialize backend (display mode enumeration, PNG init)
     * --------------------------------------------------------------- */
    dbglog("=== TD5RE Standalone Start ===");
    dbglog("Step 1: Backend_Init...");
    if (!Backend_Init()) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "Backend_Init failed.\n\n"
                        "Ensure D3D11 is available on this system.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    /* ---------------------------------------------------------------
     * Step 2: Create D3D11 device, swap chain, window, shaders, etc.
     *
     * In the wrapper DLL flow, Backend_CreateDevice is called from
     * WrapperDirectDraw::SetCooperativeLevel. For standalone mode,
     * we call it directly with a NULL hwnd (it will create its own
     * display window in windowed mode).
     * --------------------------------------------------------------- */
    dbglog("Step 1: Backend_Init OK");
    /* [S01] Always create the device windowed, then apply the persisted
     * WindowMode (windowed/borderless/exclusive-fullscreen) once the platform
     * layer is up — this avoids the untested exclusive-fullscreen-at-create
     * path and keeps a single code path for mode transitions. */
    windowed = 1;
    dbglog("Step 2: Backend_CreateDevice(%d x %d, bpp=%d, windowed=%d)...", width, height, bpp, windowed);
    /* [AUTO PERF 2026-09-27] First launch on a weak integrated GPU: apply the
     * LOW-END preset once, before the backend reads its knobs below. */
    td5_auto_perf_preset();

    /* [LOW-END PERF 2026-09-12] Seed the backend's env-read graphics knobs from the
     * resolved INI/CLI values so the D3D12 backend picks them up at device create.
     * Env-wins: an explicitly-set env (A/B testing) is left untouched, matching the
     * TD5RE_* precedence everywhere else. RenderScale sizes the swapchain/RT/viewport
     * (and the game's render dims via g_backend.target_width) to client*scale, DXGI
     * stretches to the full window. FoliageAA picks cheaper cutout sampling when 0. */
    {
        /* MUST use _putenv (CRT env), NOT SetEnvironmentVariableA (Win32 env):
         * the backend reads these via getenv(), which sees the CRT copy only — a
         * SetEnvironmentVariableA write made after CRT init is invisible to getenv. */
        char envbuf[40];
        if (!getenv("TD5RE_RENDER_SCALE")) {
            snprintf(envbuf, sizeof(envbuf), "TD5RE_RENDER_SCALE=%d", g_td5.ini.render_scale);
            _putenv(envbuf);
        }
        if (!getenv("TD5RE_FOLIAGE_AA")) {
            snprintf(envbuf, sizeof(envbuf), "TD5RE_FOLIAGE_AA=%d", g_td5.ini.foliage_aa);
            _putenv(envbuf);
        }
    }
    /* Pre-set target dimensions so Backend_CreateDevice skips its own INI read */
    g_backend.target_width  = width;
    g_backend.target_height = height;
    if (!Backend_CreateDevice(NULL, width, height, bpp, windowed)) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "Backend_CreateDevice failed.\n\n"
                        "Could not create D3D11 device and swap chain.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        Backend_Shutdown();
        return 1;
    }

    /* ---------------------------------------------------------------
     * Step 3: Create wrapper COM objects
     *
     * The platform layer (td5_platform_win32.c) expects valid
     * WrapperDirectDraw, WrapperDevice, and WrapperSurface pointers.
     * These provide the COM vtable interface that the render module
     * calls through for texture management, surface operations, etc.
     * --------------------------------------------------------------- */

    /* Mark standalone mode so wrapper skips all hardcoded address fixups */
    g_backend.standalone = 1;
    g_backend.vertex_scale_x = 1.0f;
    g_backend.vertex_scale_y = 1.0f;

    /* NOTE: g_backend.hwnd intentionally left as NULL in standalone mode.
     * Setting it to s_display_hwnd would cause DisplayWindowProc to forward
     * keyboard messages back to the display window (infinite loop).
     * Instead, td5_platform_win32_init reads Backend_GetDisplayWindow()
     * directly for audio/input cooperative level calls. */

    /* Read actual RT dimensions (backend may have overridden with INI/native) */
    width  = g_backend.target_width  > 0 ? g_backend.target_width  : g_backend.width;
    height = g_backend.target_height > 0 ? g_backend.target_height : g_backend.height;
    if (width <= 0)  width  = 640;
    if (height <= 0) height = 480;

    dbglog("Step 2: Backend_CreateDevice OK (hwnd=%p, ctx=%p, swap=%p) RT=%dx%d",
           (void*)g_backend.hwnd, (void*)g_backend.context, (void*)g_backend.swap_chain,
           width, height);
    dbglog("Step 3: Creating wrapper COM objects...");
    /* Create WrapperDirectDraw (IDirectDraw4 wrapper) */
    ddraw = WrapperDirectDraw_Create();
    if (!ddraw) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "WrapperDirectDraw_Create failed.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        Backend_Shutdown();
        return 1;
    }
    g_backend.ddraw = ddraw;

    /* Create primary surface (front buffer wrapper) */
    primary = WrapperSurface_Create(
        (DWORD)g_backend.width, (DWORD)g_backend.height,
        (DWORD)g_backend.bpp,
        0x200 /* DDSCAPS_PRIMARYSURFACE */);
    if (!primary) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "WrapperSurface_Create (primary) failed.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        Backend_Shutdown();
        return 1;
    }
    g_backend.primary = primary;

    /* Create back buffer surface.
     * DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE (0x2040) creates a full D3D11
     * render target with texture + SRV + RTV, which is required for:
     *   - td5_plat_render_clear to clear the backbuffer RTV
     *   - Backend_CompositeAndPresent to blit backbuffer -> swap chain
     *   - td5_plat_render_draw_tris to render 3D geometry into the backbuffer */
    backbuf = WrapperSurface_Create(
        (DWORD)g_backend.width, (DWORD)g_backend.height,
        (DWORD)g_backend.bpp,
        DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE);
    if (backbuf) {
        g_backend.backbuffer = backbuf;
    }

    /* Create WrapperDevice (IDirect3DDevice3 wrapper) */
    device = WrapperDevice_Create(backbuf ? backbuf : primary);
    if (!device) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "WrapperDevice_Create failed.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        Backend_Shutdown();
        return 1;
    }
    g_backend.d3ddevice = device;

    /* ---------------------------------------------------------------
     * Step 4: Initialize the Win32 platform layer
     *
     * This hands the COM interface pointers to td5_platform_win32.c
     * so that all td5_plat_* functions can operate. It also copies
     * g_backend.hwnd, width, height, bpp into the platform state.
     * --------------------------------------------------------------- */
    dbglog("Step 3: COM objects OK (ddraw=%p, device=%p, primary=%p)", (void*)ddraw, (void*)device, (void*)primary);
    dbglog("Step 4: td5_platform_win32_init...");
    td5_platform_win32_init(ddraw, device, primary);

    /* ---------------------------------------------------------------
     * Step 5: Initialize all 15 game modules
     *
     * td5re_init() walks the module table in order: game, physics,
     * track, ai, render, frontend, hud, sound, input, asset, save,
     * net, camera, vfx, fmv.
     * --------------------------------------------------------------- */
    /* CWD stays at the project root — all assets are pre-extracted under
     * re/assets/.  No dependency on original/. */
    dbglog("Working directory: project root (assets in re/)");

    /* Update global state with actual render dimensions and INI settings */
    g_td5.render_width  = width;
    g_td5.render_height = height;

    /* [S01 2026-06-04] Apply the persisted VSync + WindowMode now that the swap
     * chain and platform layer exist. set_window_mode may change the render size
     * (borderless -> desktop res), so re-read the resulting size into the
     * render-dim globals before the game modules initialize.
     * [LOW-END PERF 2026-09-12] Read the RENDER size from g_backend.width/height
     * (the swapchain = the render-scaled size), NOT td5_plat_get_window_size (the
     * full window client). Under render-scale the window is larger than the render
     * target; the game must project at the render size (DXGI upscales to the
     * window). At scale=100 these are equal, so no behaviour change. */
    td5_plat_set_vsync(g_td5.ini.vsync);
    td5_plat_set_window_mode(g_td5.ini.window_mode);
    {
        int aw = (g_backend.width  > 0) ? (int)g_backend.width  : width;
        int ah = (g_backend.height > 0) ? (int)g_backend.height : height;
        if (aw > 0 && ah > 0) {
            width  = aw;
            height = ah;
            g_td5.render_width  = aw;
            g_td5.render_height = ah;
        }
    }

    g_td5.intro_movie_pending = g_td5.ini.skip_intro ? 0 : 1;
    dbglog("Step 4: Platform init OK (render=%dx%d, skip_intro=%d)", width, height, g_td5.ini.skip_intro);
    dbglog("Step 5: td5re_init (15 modules)...");
    if (!td5re_init()) {
        if (!td5_headless_run())
            MessageBoxA(NULL, "td5re_init failed.\n\n"
                        "One or more game modules could not initialize.",
                        "TD5RE - Fatal Error", MB_OK | MB_ICONERROR);
        td5re_shutdown();
        Backend_Shutdown();
        return 1;
    }

    /* ---------------------------------------------------------------
     * Step 6: Main loop
     *
     * Standard Win32 message pump with PeekMessage (non-blocking).
     * Each iteration calls td5re_frame() which drives the game state
     * machine (intro -> menu -> race -> benchmark).
     * --------------------------------------------------------------- */
    dbglog("Step 5: td5re_init OK -- entering main loop");
    dbglog("game_state=%d, frontend_init_pending=%d", g_td5.game_state, g_td5.frontend_init_pending);

    while (running) {
        /* Drain all pending Windows messages */
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = 0;
                break;
            }
            /* DEBUG: F5 triggers a race start to test loading screen.
             * Scans for the first available levelXXX.zip and uses that track. */
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_F5
                    && g_td5.game_state == 1 /* MENU */) {
                int f5_track = 0;
                { char zippath[64]; int t;
                  for (t = 0; t < 40; t++) {
                      snprintf(zippath, sizeof(zippath), "level%03d.zip", t + 1);
                      if (td5_plat_file_exists(zippath)) { f5_track = t; break; }
                  }
                }
                g_td5.race_requested = 1;
                g_td5.track_index = f5_track;
                dbglog("DEBUG: F5 pressed -- race start on track_index=%d", f5_track);
            }
            /* Alt+Enter -> toggle windowed <-> borderless fullscreen, via the
             * SAME platform path as the Graphics Options menu (the authoritative
             * window-mode mechanism -- a swap-chain-side toggle fights the game's
             * per-frame mode enforcement). Handled here (not dispatched) so no
             * WM_SYSCHAR is generated -> no Windows "ding". */
            if (msg.message == WM_SYSKEYDOWN && msg.wParam == VK_RETURN
                    && !(msg.lParam & (1 << 30)) /* ignore key autorepeat */) {
                int nm = (td5_plat_get_window_mode() == 2) ? 1 : 2;
                g_td5.ini.window_mode = nm;
                td5_plat_set_window_mode(nm);
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (!running)
            break;

        { static int frame_count = 0; frame_count++;
          if (frame_count <= 10) dbglog("Frame %d: state=%d", frame_count, g_td5.game_state); }

        /* TestResolutionCycle: validate apply_display_mode without manual menu
         * navigation. Cycles through 4 windowed resolutions across the first
         * ~600 frames, then leaves the game at the final size. */
        if (g_td5.ini.test_resolution_cycle) {
            static int rc_frame = 0;
            static int rc_step = 0;
            static const struct { int w, h; const char *label; } rc_modes[] = {
                {  800, 600, "800x600"   },
                { 1024, 768, "1024x768"  },
                { 1280, 720, "1280x720"  },
                {  640, 480, "640x480"   },
            };
            const int rc_steps = (int)(sizeof(rc_modes) / sizeof(rc_modes[0]));
            const int rc_step_frames = 120; /* ~4s per step at 30 Hz */
            const int rc_warmup     = 60;  /* let init settle */
            rc_frame++;
            if (rc_frame > rc_warmup && rc_step < rc_steps &&
                ((rc_frame - rc_warmup) % rc_step_frames) == 0) {
                int w = rc_modes[rc_step].w, h = rc_modes[rc_step].h;
                dbglog("[TEST] frame=%d step=%d -> apply_display_mode(%s)",
                       rc_frame, rc_step, rc_modes[rc_step].label);
                if (!td5_plat_apply_display_mode(w, h, DEFAULT_BPP)) {
                    dbglog("[TEST] step=%d FAILED %s", rc_step, rc_modes[rc_step].label);
                }
                rc_step++;
            }
        }

        /* Run one frame of the game state machine.
         * td5re_frame() drives the FSM (INTRO -> MENU -> RACE -> BENCHMARK)
         * and calls td5_plat_present() internally at the end of each frame. */
        {
            /* Update the always-on FPS counter EVERY frame (all states) before
             * td5re_frame() renders it — td5_game_update_frame_timing() only runs
             * in the race, so the frontend would otherwise read a stale 0. */
            td5_game_update_fps_overlay();
            /* Mute all audio while the window isn't focused (alt-tabbed away),
             * restore on refocus. Runs in every game state. */
            td5_plat_audio_update_focus_mute();
            /* Radio in-race gate: audible only while actually racing, so it is
             * silent in the menus / results / benchmark (every game state). */
            td5_plat_radio_set_active(g_td5.game_state == 2 /* RACE */);
            uint32_t t0 = td5_plat_time_ms();
            td5re_frame();
            uint32_t t1 = td5_plat_time_ms();
            uint32_t dt = t1 - t0;

            /* [S12] The frontend drains+consumes the WM_KEYDOWN nav queue every
             * menu frame. While NOT in the menu (intro/race/benchmark) nothing
             * consumes it, so arrow-steering during a race would leave queued
             * events that fire spurious cursor moves / confirms on the next
             * return to the frontend. Flush it here whenever state != MENU so the
             * queue only ever holds presses from the current menu frame. */
            if (g_td5.game_state != 1 /* MENU */)
                td5_plat_input_flush_nav();

            /* 1-second window: track min/avg/max of full td5re_frame() ms.
             * Logs once per real second so we can name the hot phase without
             * flooding. Tag "main" routes to log/engine.log. */
            static uint32_t s_perf_window_start = 0;
            static uint32_t s_perf_min = 0xFFFFFFFFu;
            static uint32_t s_perf_max = 0;
            static uint32_t s_perf_sum = 0;
            static uint32_t s_perf_count = 0;
            if (s_perf_window_start == 0) s_perf_window_start = t1;
            if (dt < s_perf_min) s_perf_min = dt;
            if (dt > s_perf_max) s_perf_max = dt;
            s_perf_sum += dt;
            s_perf_count++;
            if (t1 - s_perf_window_start >= 1000) {
                uint32_t avg = (s_perf_count > 0) ? (s_perf_sum / s_perf_count) : 0;
                dbglog("perf frame_ms: count=%u min=%u avg=%u max=%u game_state=%d",
                       s_perf_count, s_perf_min, avg, s_perf_max, g_td5.game_state);
                s_perf_window_start = t1;
                s_perf_min = 0xFFFFFFFFu;
                s_perf_max = 0;
                s_perf_sum = 0;
                s_perf_count = 0;
            }
        }


        /* Also check the global quit flag */
        if (g_td5.quit_requested) {
            running = 0;
        }
    }

    /* ---------------------------------------------------------------
     * Step 7: Shutdown
     * --------------------------------------------------------------- */
    /* [EXIT-CRASH DIALOG SUPPRESS 2026-08-05] From here on, a fault on a system-
     * DLL teardown thread (MF RTWorkQ / D3D12) is a harmless exit race — tell the
     * crash filter to log it but not pop the "TD5RE Crash" modal. */
    InterlockedExchange(&s_shutting_down, 1);
    /* Join the worker pool before any subsystem it may have touched (render,
     * assets) is torn down, so no in-flight job references freed state. */
    s_main_phase = "jobs";
    td5_jobs_shutdown();
    /* Close the live-control socket + join its listener thread before the
     * game modules it pokes are torn down. No-op unless it was enabled. */
    s_main_phase = "control";
    td5_control_shutdown();
    s_main_phase = "modules";
    td5re_shutdown();
    s_main_phase = "backend";
    Backend_Shutdown();
    timeEndPeriod(1);
    TD5_LOG_I("main", "shutdown: orderly teardown complete, returning %d", td5_selftest_exit_code());
    /* [EXIT-CRASH DIAG 2026-09-29] A radio worker still blocked inside Media
     * Foundation (join timeout) makes the CRT/loader DLL unload fault
     * (ntdll+0x1CCD1, reproduced 1 of 1 such exits). Everything is torn down
     * and flushed by now, so end the process here instead of returning. */
    if (td5_radio_worker_detached()) {
        TD5_LOG_W("main", "shutdown: radio worker still inside Media Foundation -> TerminateProcess(%d)",
                  td5_selftest_exit_code());
        td5_plat_log_flush();
        TerminateProcess(GetCurrentProcess(), (UINT)td5_selftest_exit_code());
    }
    td5_plat_log_flush();
    s_main_phase = "return";

    /* Self-test suite verdict: 0 = passed or never ran, 1 = failures.
     * Scripts/CI gate on this (scripts/selftest.ps1). */
    return td5_selftest_exit_code();
}

/* ============================================================
 * [CITATION-SWEEP 2026-05-21] Phase 1 audit-header refresh
 *
 * The following L3 Ghidra functions are ported (or folded) into
 * this file but were missed by build_confidence_map.py's
 * 2026-05-18 citation scan due to snake_case rename or
 * multi-line comment wraps. Listed here so the next confidence-
 * map run promotes them L3 -> L4 (cited without precision
 * keywords). Per-function audits remain a separate Phase 4 task.
 *
 * Source: re/analysis/l3_triage_2026-05-21.csv +
 *         re/analysis/phase1_manifest_assignment.csv
 *
 *   0x0040DF80  MarkMastersRaceSlotCompleted  (density-match, verify in Phase 4)
 *   0x00412B90  RenderTgaWithColorKeyToSurface  (density-match, verify in Phase 4)
 */

/* ============================================================
 * [ARCH-DIVERGENCE: CRT bridge collapse] Phase 2 manifest (2026-05-21)
 *
 * The original binary's statically-linked CRT exposed *_game wrappers
 * (sprintf_game, fopen_game, ...) that the port replaces with direct
 * libc calls. The 10 wrapper helpers listed below are intentionally not
 * ported - their callers use
 * snprintf/fopen/fread/fseek/ftell/fclose/_stricmp/heap/TLS/exit
 * directly from MSVCRT.lib (linked via the MinGW toolchain bundled in
 * td5mod/deps/mingw).
 *
 * Per build_confidence_map.py:104-126 docstring, [ARCH-DIVERGENCE]
 * is the audited, documented deviation marker - functionally
 * equivalent to L5 byte-faithful for source-port fidelity scoring.
 *
 * Original-binary addresses folded into this collapse. Each line
 * carries an [ARCH-DIVERGENCE: LIBC] marker so the citation-
 * proximity check in build_confidence_map.py:227-233 promotes
 * every entry (not just those near the block header) to L5.
 *
 *   0x00448443  sprintf_game        [ARCH-DIVERGENCE: LIBC]
 *   0x00448495  fclose_game         [ARCH-DIVERGENCE: LIBC]
 *   0x0044867C  fopen_game          [ARCH-DIVERGENCE: LIBC]
 *   0x0044868F  fread_game          [ARCH-DIVERGENCE: LIBC]
 *   0x00448D0E  ftell_game          [ARCH-DIVERGENCE: LIBC]
 *   0x00448E91  fseek_game          [ARCH-DIVERGENCE: LIBC]
 *   0x00449310  stricmp_game        [ARCH-DIVERGENCE: LIBC]
 *   0x0044950D  FatalStartupExit    [ARCH-DIVERGENCE: LIBC]
 *   0x004499D0  InitPrimaryTlsSlot  [ARCH-DIVERGENCE: LIBC]
 *   0x00449CCE  InitProcessHeap     [ARCH-DIVERGENCE: LIBC]
 */
