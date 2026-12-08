/**
 * td5_platform_win32_window.c -- Window/Display + Timing platform primitives
 * (C9 module split, fourth slice, see REFACTOR_PLAN.md).
 *
 * Extracted verbatim from td5_platform_win32.c's "Window / Display" and
 * "Timing" sections, plus the module-level window/timing/wndproc-subclass
 * statics they own. td5_platform_win32_init() (staying in td5_platform_win32.c)
 * still seeds the window/mode/resolution fields and wires up the WndProc
 * subclass, so those symbols (window dims/mode/fullscreen/chosen-res,
 * s_primary, s_original_wndproc, TD5_WndProc, td5_load_app_icon) are shared
 * back via td5_platform_internal.h -- same pattern as the audio-device slice.
 * (td5_platform_win32_init()'s redundant QPC primer was removed, not shared:
 * td5_plat_time_us() below already lazily initializes s_qpc_freq/inited on
 * first call, so priming it a second time in Init was always a no-op.)
 * The one reverse-direction read (td5_plat_present's texture-page/frame-stat
 * lookups) is also bridged through td5_platform_internal.h.
 */

#include <float.h>       /* _controlfp: see the FP-environment section */
#include <xmmintrin.h>   /* _mm_getcsr / _mm_setcsr */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <dinput.h>
#include <d3d11.h>
#include <d3d12.h>   /* [AUTO PERF TIERS] td5_plat_dxr_probe: OPTIONS5.RaytracingTier */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Frame-dump PNG encoder (dev tool, see td5_plat_dump_frame_png).
 *
 * [x64 Stage 3] The x86_64 toolchain ships no libz.a, so the encoder supplies
 * the three zlib entry points it needs itself (zlib-free block below).
 * Framedump is kept working rather than compiled out because it is the ONLY
 * reliable screenshot path (desktop capture of the swapchain comes back
 * black). */

#include "td5_platform.h"
#include "td5_platform_internal.h"
#include "td5_config.h"
#include "td5_rcmd.h"
#include "td5_render.h"  /* g_render_width/_height(+_f) resize cache */
#include "td5re.h"       /* td5re_set_render_dims, g_td5 (selftest/control flags) */
#include "td5_race_state.h"  /* dev span-triggered framedump: player span */
#include "td5_rt.h"       /* [DEVICE-LOST] force LOW on recovery to avoid re-TDR */

/* Pull in the wrapper types and backend access */
#include "../../ddraw_wrapper/src/wrapper.h"

#define LOG_TAG "platform"
#include "td5_color.h"

/* Module-level state moved from td5_platform_win32.c -- owned here now. */
WrapperSurface      *s_primary       = NULL;

int      s_window_w      = 640;
int      s_window_h      = 480;
int      s_window_bpp    = 16;
int      s_fullscreen    = 0;
/* [S01 Display options 2026-06-04] 3-way window mode + the user's chosen
 * windowed/fullscreen resolution. Borderless overrides the render size to the
 * desktop; windowed and exclusive-fullscreen render at the chosen resolution. */
int      s_window_mode   = 1;   /* 0=fullscreen exclusive, 1=windowed, 2=borderless */
int      s_chosen_w      = 0;   /* last resolution picked in Display options */
int      s_chosen_h      = 0;
/* Re-entrancy guard so the WM_SIZE-driven live resize ignores our own
 * programmatic SetWindowPos inside td5_plat_set_window_mode (which already
 * resizes the swap chain explicitly). */
static int      s_suppress_wm_size = 0;
static int      plat_resize_native(int width, int height, int bpp, int do_swap_reset);

static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_inited = 0;

WNDPROC s_original_wndproc = NULL;

/* ========================================================================
 * Window / Display
 * ======================================================================== */

uint32_t s_mouse_click_latch = 0; /* sticky per-button click flags */

/* WM_CHAR ring buffer for robust text input. Windows queues every typed
 * character (with correct shift/caps/repeat) and we drain it once per frame, so
 * input is never dropped by frame-rate spikes or GetAsyncKeyState '&1' polling
 * contention (the old text path missed keys whenever the menu's other
 * GetAsyncKeyState calls consumed the "pressed since last call" bit first). */
#define TD5_CHAR_QUEUE_SIZE 128
volatile unsigned char s_char_queue[TD5_CHAR_QUEUE_SIZE];
volatile int s_char_q_head;   /* producer (window proc) */
volatile int s_char_q_tail;   /* consumer (frontend)    */

/* WM_KEYDOWN navigation FIFO. Same robustness model as the WM_CHAR queue above,
 * but for menu cursor/Enter keys: Windows posts a WM_KEYDOWN for every genuine
 * press, so we queue each one (auto-repeat filtered via lParam bit 30) and the
 * frontend drains them in order. A burst of taps during a frame-time spike is
 * preserved press-for-press instead of being collapsed into a single bit (the
 * previous OR-latch did exactly that — three quick DOWNs became one move), and
 * unlike the once-per-frame DirectInput immediate read, a press that lands AND
 * releases inside one slow frame is still captured. The old GetAsyncKeyState '&1'
 * approach was rejected for a poll-contention bug (other GetAsyncKeyState callers
 * consumed the "pressed since last call" bit first — see td5_frontend.c);
 * WM_KEYDOWN has no such contention. */
#define TD5_NAV_QUEUE_SIZE 64
volatile unsigned char s_nav_queue[TD5_NAV_QUEUE_SIZE];
volatile int s_nav_q_head;   /* producer (window proc) */
volatile int s_nav_q_tail;   /* consumer (frontend)    */
/* ESC stays a one-shot latch rather than a FIFO entry: a back-out is applied at
 * most once per frame so a buffered burst can't pop several screens at once. */
volatile int s_esc_latch = 0;

/* [PERF FIX 2026-06-05] Set by WM_DEVICECHANGE; consumed by
 * td5_plat_input_devices_changed(). Lets the frontend run the ~120ms blocking
 * EnumDevices rescan ONLY when the OS signals a USB device change, instead of
 * polling it every ~90 frames (the dominant frontend frame-time spike). */
volatile int s_devices_dirty = 0;

/* [PICK] When set, WM_SETCURSOR shows a crosshair over the client area instead
 * of hiding the cursor. Driven by the dev geometry picker (free camera only) so
 * the user can see where they are selecting. */
static int s_os_cursor_show = 0;
/* [AUTO PERF 2026-09-27] See td5_platform.h. */
int td5_plat_gpu_probe(unsigned *vendor_id, unsigned *device_id,
                       unsigned *dedicated_mb, char *name, int name_cap)
{
    IDXGIFactory1 *f = NULL;
    IDXGIAdapter1 *a = NULL;
    DXGI_ADAPTER_DESC1 d;
    int ok = 0;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f)) || !f) return 0;
    if (SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, 0, &a)) && a) {
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d))) {
            if (vendor_id)    *vendor_id    = d.VendorId;
            if (device_id)    *device_id    = d.DeviceId;
            if (dedicated_mb) *dedicated_mb = (unsigned)(d.DedicatedVideoMemory / (1024u * 1024u));
            if (name && name_cap > 0) {
                if (!WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, name_cap, NULL, NULL))
                    name[0] = '\0';
                name[name_cap - 1] = '\0';
            }
            ok = 1;
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    return ok;
}

/* [AUTO PERF TIERS 2026-09-29] See td5_platform.h. Creates a throwaway D3D12
 * device on the default adapter purely to read OPTIONS5.RaytracingTier, then
 * releases it. Done via GetProcAddress so a machine with no d3d12.dll (or a
 * pre-1809 OS whose CheckFeatureSupport rejects OPTIONS5) reports 0 instead of
 * failing to start. */
int td5_plat_dxr_probe(void)
{
    typedef HRESULT (WINAPI *PFN_D3D12CREATEDEVICE)(IUnknown *, D3D_FEATURE_LEVEL,
                                                    REFIID, void **);
    HMODULE lib;
    PFN_D3D12CREATEDEVICE create;
    ID3D12Device *dev = NULL;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5;
    int dxr = 0;

    lib = LoadLibraryA("d3d12.dll");
    if (!lib) return 0;
    create = (PFN_D3D12CREATEDEVICE)(void *)GetProcAddress(lib, "D3D12CreateDevice");
    if (create &&
        SUCCEEDED(create(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev)) && dev) {
        ZeroMemory(&o5, sizeof(o5));
        if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS5,
                                                       &o5, sizeof(o5))))
            dxr = (o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1) ? 1 : 0;   /* [round UA] lib_6_5 needs DXR 1.1 */
        ID3D12Device_Release(dev);
    }
    FreeLibrary(lib);
    return dxr;
}

/* [AUTO PERF TIERS 2026-09-29] See td5_platform.h. */
int td5_plat_cpu_logical_cores(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (si.dwNumberOfProcessors > 0) ? (int)si.dwNumberOfProcessors : 1;
}

/* [PAUSE RENDER CACHE 2026-09-29] See td5_platform.h. Read by the frame-cap
 * block in td5_plat_present below. */
static int s_idle_frame_cap = 0;
void td5_plat_set_idle_frame_cap(int fps) { s_idle_frame_cap = (fps > 0) ? fps : 0; }

/* [MENU FPS 2026-10-01] See td5_platform.h. Queries the monitor the game window
 * actually sits on (not just the primary) so a 120 Hz TV as a second display
 * reports 120. EnumDisplaySettings is a registry/driver round-trip, so the value
 * is cached for TD5_REFRESH_TTL_MS -- long enough that the per-frame caller in
 * td5_plat_present costs nothing, short enough that dragging the window to
 * another monitor, or changing the refresh rate, is picked up while running.
 * dmDisplayFrequency returns 0 or 1 for "hardware default" on some drivers;
 * both are meaningless as a rate, so they are reported as 0 (unknown). */
#define TD5_REFRESH_TTL_MS 1000u

/* [round G GD] CPU-only frame times (see td5_plat_present) and the frame cap the last present paced to (0 = none):
 * the free-roam RT radius controller's budget is the slowest of refresh, cap and CPU. */
#define CPUF_RING 256
static float    s_cpuf[CPUF_RING];
static unsigned s_cpuf_head, s_cpuf_tail;
static uint64_t s_cpuf_exit_us;
static int      s_cap_applied_fps;
int td5_plat_cpu_frame_ms_take(float *out, int max)
{
    int n = 0;
    while (s_cpuf_tail != s_cpuf_head && n < max) out[n++] = s_cpuf[s_cpuf_tail++ % CPUF_RING];
    s_cpuf_tail = s_cpuf_head;
    return n;
}
int td5_plat_frame_cap_applied_fps(void) { return s_cap_applied_fps; }
static float    s_wallf[CPUF_RING];
static unsigned s_wallf_head, s_wallf_tail;
static uint64_t s_wallf_last_us;
int td5_plat_wall_frame_ms_take(float *out, int max)
{
    int n = 0;
    while (s_wallf_tail != s_wallf_head && n < max) out[n++] = s_wallf[s_wallf_tail++ % CPUF_RING];
    s_wallf_tail = s_wallf_head;
    return n;
}
int td5_plat_display_refresh_hz(void)
{
    static int      s_hz = 0;
    static uint32_t s_last_ms = 0;
    uint32_t now = td5_plat_time_ms();
    DEVMODEW dm;
    MONITORINFOEXW mi;
    HMONITOR mon;
    const WCHAR *dev = NULL;

    if (s_last_ms != 0 && (now - s_last_ms) < TD5_REFRESH_TTL_MS) {
        return s_hz;
    }
    s_last_ms = now;

    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize = sizeof(mi);
    mon = s_hwnd ? MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST) : NULL;
    if (mon && GetMonitorInfoW(mon, (MONITORINFO *)&mi)) {
        dev = mi.szDevice;      /* NULL below = primary display fallback */
    }

    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(dev, ENUM_CURRENT_SETTINGS, &dm) &&
        (dm.dmFields & DM_DISPLAYFREQUENCY) && dm.dmDisplayFrequency > 1) {
        s_hz = (int)dm.dmDisplayFrequency;
    } else {
        s_hz = 0;
    }
    return s_hz;
}

/* [PAUSE RENDER CACHE 2026-09-29] See td5_platform.h. */
void td5_plat_scene_snapshot_capture(void)    { Backend_SceneSnapshotCapture(); }
int  td5_plat_scene_snapshot_blit(void)       { return Backend_SceneSnapshotBlit(); }
void td5_plat_scene_snapshot_invalidate(void) { Backend_SceneSnapshotInvalidate(); }

void td5_plat_set_os_cursor_visible(int visible) { s_os_cursor_show = visible ? 1 : 0; }

/* [PICK] Real left-click latch: set ONLY on a WM_LBUTTONDOWN delivered to this
 * window (so it respects focus and never fires on a stray global button read the
 * way GetAsyncKeyState did). Read-and-cleared by the picker each frame. */
static int s_pick_click_latch = 0;
int td5_plat_pick_take_click(void) { int c = s_pick_click_latch; s_pick_click_latch = 0; return c; }

/* [roam G6] Every left press delivered to this window, and where (the geo map's click counter). */
static unsigned s_lb_presses;
static int      s_lb_press_x, s_lb_press_y;
unsigned td5_plat_input_mouse_left_presses(int *client_x, int *client_y)
{
    if (client_x) *client_x = s_lb_press_x;
    if (client_y) *client_y = s_lb_press_y;
    return s_lb_presses;
}

LRESULT CALLBACK TD5_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_CHAR: {
        /* Queue the translated character (handles shift/caps + key repeat). */
        int next = (s_char_q_head + 1) % TD5_CHAR_QUEUE_SIZE;
        if (next != s_char_q_tail) {
            s_char_queue[s_char_q_head] = (unsigned char)wParam;
            s_char_q_head = next;
        }
        return 0;
    }
    case WM_SYSKEYDOWN:
        /* Alt+F4 — explicit handler so it always closes even if original proc drops it */
        if (wParam == VK_F4) {
            PostQuitMessage(0);
            return 0;
        }
        break;
    case WM_DEVICECHANGE:
        /* USB controller arrival/removal. DBT_DEVNODES_CHANGED is broadcast to
         * every top-level window without RegisterDeviceNotification, so a flag is
         * all we need: the frontend rescans on the next poll instead of running
         * EnumDevices (a ~120ms blocking HID enumeration) on a frame timer. */
        s_devices_dirty = 1;
        break;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            /* [PICK] The client cursor is normally hidden; the dev geometry
             * picker asks for a visible crosshair so the user can see exactly
             * where they are selecting. */
            if (s_os_cursor_show) {
                SetCursor(LoadCursor(NULL, IDC_CROSS));
                return TRUE;
            }
            SetCursor(NULL);
            return TRUE;
        }
        break;
    case WM_SIZE:
        /* [S01 2026-06-04] Live window resize (drag the sizing border / maximize)
         * in windowed mode: match the swap chain, backbuffer and render dims to
         * the new client area. Skip when minimized, during our own programmatic
         * resizes (s_suppress_wm_size), and in borderless / exclusive-fullscreen
         * (those own their size). */
        if (wParam != SIZE_MINIMIZED && !s_suppress_wm_size && s_window_mode == 1) {
            int cw = (int)LOWORD(lParam);
            int ch = (int)HIWORD(lParam);
            if (cw > 0 && ch > 0 && (cw != s_window_w || ch != s_window_h)) {
                s_chosen_w = cw;   /* keep the resolution selector + manual size in sync */
                s_chosen_h = ch;
                plat_resize_native(cw, ch, s_window_bpp, 1);
            }
        }
        break;
    /* Latch mouse clicks so a quick click released within one 33ms frame is not missed */
    case WM_LBUTTONDOWN:
        s_mouse_click_latch |= 1; s_pick_click_latch = 1;
        s_lb_presses++;
        s_lb_press_x = (int)(short)LOWORD(lParam);
        s_lb_press_y = (int)(short)HIWORD(lParam);
        break;
    case WM_RBUTTONDOWN: s_mouse_click_latch |= 2; break;
    case WM_MBUTTONDOWN: s_mouse_click_latch |= 4; break;
    /* Queue genuine nav-key presses (auto-repeat filtered via lParam bit 30) so
     * menu navigation is never dropped OR collapsed at high MS: each press is one
     * FIFO entry, drained in order by the frontend. ESC uses a separate one-shot
     * latch. Falls through to the default proc below so WM_CHAR is still produced
     * for text-entry screens. */
    case WM_KEYDOWN:
        if (!(lParam & (1L << 30))) {
            unsigned code = 0;
            switch (wParam) {
            case VK_LEFT:   code = TD5_NAVKEY_LEFT;  break;
            case VK_RIGHT:  code = TD5_NAVKEY_RIGHT; break;
            case VK_UP:     code = TD5_NAVKEY_UP;    break;
            case VK_DOWN:   code = TD5_NAVKEY_DOWN;  break;
            case VK_RETURN: code = TD5_NAVKEY_ENTER; break;
            case VK_ESCAPE: s_esc_latch = 1;         break;
            default: break;
            }
            if (code) {
                int next = (s_nav_q_head + 1) % TD5_NAV_QUEUE_SIZE;
                if (next != s_nav_q_tail) {   /* drop only if 64-deep queue is full */
                    s_nav_queue[s_nav_q_head] = (unsigned char)code;
                    s_nav_q_head = next;
                }
            }
        }
        break;
    }
    if (s_original_wndproc)
        return CallWindowProcA(s_original_wndproc, hwnd, msg, wParam, lParam);
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

int td5_plat_window_create(const char *title, const TD5_DisplayMode *mode)
{
    HWND existing;
    int w, h;

    if (!mode) return 0;

    w = mode->width;
    h = mode->height;
    s_window_bpp = mode->bpp;
    s_fullscreen = mode->fullscreen;

    /* If the wrapper already created a display window, use it */
    existing = Backend_GetDisplayWindow();
    if (existing) {
        s_hwnd = existing;
        s_window_w = w;
        s_window_h = h;
        return 1;
    }

    /* Otherwise create via Backend_CreateDevice which creates the window */
    if (Backend_CreateDevice(NULL, w, h, mode->bpp, !mode->fullscreen)) {
        s_hwnd = g_backend.hwnd;
        s_window_w = g_backend.width;
        s_window_h = g_backend.height;
        return 1;
    }

    /* Fallback: create a plain Win32 window */
    {
        WNDCLASSEXA wc;
        DWORD style;
        RECT wr;

        /* Big icon for the class/Alt-Tab, small for the title bar/taskbar,
         * each picked from the matching frame of the multi-size .ico. */
        HICON hIconBig = td5_load_app_icon(GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON));
        HICON hIconSm  = td5_load_app_icon(GetSystemMetrics(SM_CXSMICON),
                                           GetSystemMetrics(SM_CYSMICON));

        ZeroMemory(&wc, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = TD5_WndProc;
        wc.hInstance      = GetModuleHandleA(NULL);
        wc.hIcon          = hIconBig;
        wc.hIconSm        = hIconSm;
        wc.hCursor        = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground  = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName  = "TD5RE_Window";
        RegisterClassExA(&wc);

        style = mode->fullscreen
            ? (WS_POPUP | WS_VISIBLE)
            : (WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE);

        wr.left = 0; wr.top = 0;
        wr.right = w; wr.bottom = h;
        AdjustWindowRect(&wr, style, FALSE);

        {
            static char env_title[256];
            const char *win_title = title ? title : "TD5RE";
            DWORD n = GetEnvironmentVariableA("TD5RE_WINDOW_TITLE",
                                              env_title, sizeof(env_title));
            if (n > 0 && n < sizeof(env_title)) win_title = env_title;

            s_hwnd = CreateWindowExA(0, "TD5RE_Window",
                win_title,
                style,
                CW_USEDEFAULT, CW_USEDEFAULT,
                wr.right - wr.left, wr.bottom - wr.top,
                NULL, NULL, GetModuleHandleA(NULL), NULL);
        }

        if (!s_hwnd) return 0;
        if (hIconBig)
            SendMessageA(s_hwnd, WM_SETICON, ICON_BIG,   (LPARAM)hIconBig);
        if (hIconSm)
            SendMessageA(s_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSm);
        ShowCursor(FALSE);
        SetCursor(NULL);
        s_window_w = w;
        s_window_h = h;
    }

    return 1;
}

void td5_plat_window_destroy(void)
{
    if (s_hwnd) {
        DestroyWindow(s_hwnd);
        s_hwnd = NULL;
    }
}

int td5_plat_pump_messages(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT)
            return 0;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 1;
}

/* ----------------------------------------------------------------------------
 * Frame dump (dev tool): copy the swap-chain backbuffer to a PNG so the rendered
 * frame can be inspected. OS-level capture of the D3D11 window does not work here
 * (PrintWindow returns black; CopyFromScreen is occlusion-prone), so this gives a
 * reliable visual ground-truth loop for frontend faithfulness work. Enabled by
 * setting env var TD5RE_FRAMEDUMP=<path>; the path is (re)written every 30 frames.
 * -------------------------------------------------------------------------- */
/* Backbuffer readback (staging texture) lives in the backend now
 * (Backend_CaptureBackbufferRGBA). */

/* ---- zlib-free PNG support (x64 Stage 3) -------------------------------
 * Only three zlib entry points are used here, and all three are small enough
 * to supply directly rather than take a dependency on a 64-bit zlib build.
 *
 * The deflate stream is written as STORED (uncompressed) blocks, which is a
 * valid deflate encoding, so the output is a spec-conformant PNG that any
 * viewer reads. It trades file size for having no dependency at all -- correct
 * for a dev-only frame dump, and cheap in CPU (the frame path already costs a
 * GPU readback and a file write).
 * ------------------------------------------------------------------------ */
typedef unsigned long uLong;
typedef unsigned long uLongf;
typedef unsigned char Bytef;

static uLong crc32(uLong crc, const Bytef *buf, unsigned len)
{
    static uLong tbl[256];
    static int built = 0;
    if (!built) {
        unsigned i, k;
        for (i = 0; i < 256; i++) {
            uLong c = i;
            for (k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320UL ^ (c >> 1)) : (c >> 1);
            tbl[i] = c;
        }
        built = 1;
    }
    /* zlib's chaining convention: the running value is kept in finalised form,
     * so invert on entry and exit. crc32(0, ...) therefore starts correctly. */
    crc ^= 0xFFFFFFFFUL;
    while (len--)
        crc = tbl[(crc ^ *buf++) & 0xFF] ^ (crc >> 8);
    return (crc ^ 0xFFFFFFFFUL) & 0xFFFFFFFFUL;
}

static uLong png_adler32(const unsigned char *d, unsigned long n)
{
    unsigned long a = 1, b = 0;
    while (n--) {
        a += *d++; if (a >= 65521UL) a -= 65521UL;
        b += a;    if (b >= 65521UL) b -= 65521UL;
    }
    return (b << 16) | a;
}

#define PNG_STORE_MAX 65535UL   /* max payload of one stored deflate block */

static uLong compressBound(uLong n)
{
    /* 2-byte zlib header + 5 bytes per stored block + payload + 4-byte adler */
    return 2 + 5 * ((n + PNG_STORE_MAX - 1) / PNG_STORE_MAX + 1) + n + 4;
}

#define Z_OK 0
static int compress2(unsigned char *out, uLongf *outlen,
                     const unsigned char *in, uLong inlen, int level)
{
    const unsigned char *src = in;      /* keep the base: adler is over INPUT */
    unsigned char *p = out;
    uLong left = inlen;
    uLong adler;
    (void)level;                 /* stored blocks: no compression level */
    if (*outlen < compressBound(inlen)) return -1;

    *p++ = 0x78;                 /* CMF: deflate, 32K window                */
    *p++ = 0x01;                 /* FLG: no dict, check bits make %31 == 0  */
    do {
        uLong n = (left > PNG_STORE_MAX) ? PNG_STORE_MAX : left;
        int final = (left - n) == 0;
        *p++ = (unsigned char)(final ? 1 : 0);        /* BFINAL, BTYPE=00 */
        *p++ = (unsigned char)(n & 0xFF);             /* LEN  (little-endian) */
        *p++ = (unsigned char)((n >> 8) & 0xFF);
        *p++ = (unsigned char)(~n & 0xFF);            /* NLEN (ones complement) */
        *p++ = (unsigned char)((~n >> 8) & 0xFF);
        if (n) { memcpy(p, in, n); p += n; in += n; }
        left -= n;
    } while (left);              /* do/while: a zero-length input still needs
                                  * one final empty block for a valid stream */

    /* zlib trailer: adler32 of the UNCOMPRESSED data, big-endian. */
    adler = png_adler32(src, inlen);
    *p++ = (unsigned char)((adler >> 24) & 0xFF);
    *p++ = (unsigned char)((adler >> 16) & 0xFF);
    *p++ = (unsigned char)((adler >>  8) & 0xFF);
    *p++ = (unsigned char)( adler        & 0xFF);

    *outlen = (uLongf)(p - out);
    return Z_OK;
}

static void td5_png_chunk(FILE *f, const char *type, const unsigned char *data, unsigned len) {
    unsigned char be[4];
    uLong crc;
    be[0]=(unsigned char)(len>>24); be[1]=(unsigned char)(len>>16);
    be[2]=(unsigned char)(len>>8);  be[3]=(unsigned char)len;
    fwrite(be,1,4,f); fwrite(type,1,4,f);
    if (len && data) fwrite(data,1,len,f);
    crc = crc32(0,(const Bytef*)type,4);
    if (len && data) crc = crc32(crc,(const Bytef*)data,len);
    be[0]=(unsigned char)(crc>>24); be[1]=(unsigned char)(crc>>16);
    be[2]=(unsigned char)(crc>>8);  be[3]=(unsigned char)crc;
    fwrite(be,1,4,f);
}

static int td5_write_png_rgba(const char *path, const unsigned char *rgba, int w, int h) {
    FILE *f;
    unsigned char ihdr[13];
    unsigned char *raw, *comp;
    uLongf comp_len;
    unsigned long raw_len;
    int y, ok = 0;
    static const unsigned char sig[8] = {137,80,78,71,13,10,26,10};
    f = fopen(path,"wb"); if (!f) return 0;
    fwrite(sig,1,8,f);
    ihdr[0]=(unsigned char)(w>>24);ihdr[1]=(unsigned char)(w>>16);ihdr[2]=(unsigned char)(w>>8);ihdr[3]=(unsigned char)w;
    ihdr[4]=(unsigned char)(h>>24);ihdr[5]=(unsigned char)(h>>16);ihdr[6]=(unsigned char)(h>>8);ihdr[7]=(unsigned char)h;
    ihdr[8]=8; ihdr[9]=6; ihdr[10]=0; ihdr[11]=0; ihdr[12]=0;  /* 8-bit RGBA */
    td5_png_chunk(f,"IHDR",ihdr,13);
    raw_len = (unsigned long)h * (1u + (unsigned long)w*4u);
    raw = (unsigned char*)malloc(raw_len);
    if (raw) {
        for (y=0;y<h;y++){
            raw[(size_t)y*(1+w*4)] = 0;  /* filter type 0 (none) */
            memcpy(raw+(size_t)y*(1+w*4)+1, rgba+(size_t)y*w*4, (size_t)w*4);
        }
        comp_len = compressBound(raw_len);
        comp = (unsigned char*)malloc(comp_len);
        if (comp && compress2(comp,&comp_len,raw,raw_len,6)==Z_OK) {
            td5_png_chunk(f,"IDAT",comp,(unsigned)comp_len);
            td5_png_chunk(f,"IEND",NULL,0);
            ok = 1;
        }
        free(comp); free(raw);
    }
    fclose(f);
    return ok;
}

/* Public platform wrapper (see td5_platform.h): expose the zlib-free RGBA PNG
 * encoder to generators/tools (e.g. the auto-track native-res tree-line pages). */
int td5_plat_write_png_rgba(const char *path, const unsigned char *rgba, int w, int h) {
    if (!path || !rgba || w <= 0 || h <= 0) return 0;
    return td5_write_png_rgba(path, rgba, w, h);
}

static void td5_plat_dump_frame_png(const char *path) {
    int w = 0, h = 0;
    unsigned char *rgba;
    if (!path) return;
    rgba = Backend_CaptureBackbufferRGBA(&w, &h);   /* RGBA readback of the backbuffer */
    if (rgba) {
        if (!td5_write_png_rgba(path, rgba, w, h))
            TD5_LOG_W("plat", "frame dump NOT written: could not write %s", path);
        free(rgba);
    } else {
        /* [round F FB] the callers log "frame dumped -> <path>" either way; with the capture not armed nothing is
         * written, and that line alone read as a dump that vanished */
        TD5_LOG_W("plat", "frame dump NOT written (capture not armed: set TD5RE_D3D12_CAPTURE=1 or TD5RE_FRAMEDUMP): %s",
                  path);
    }
}

#ifndef TD5RE_RELEASE
/* [round UG] ug-shadow-visible row hooks (see td5_platform.h). */
void td5_plat_render_shadow_mask_view(int on) { Backend_SetShadowMaskView(on); }
void td5_plat_capture_arm(int on) { Backend_SetCaptureArmed(on); }
#endif

/* Runtime one-shot frame-dump request (live-control `framedump` verb).
 * Latched on the main thread (td5_control_tick), serviced at the next
 * present by the same td5_plat_dump_frame_png path as the env dump. */
static char s_fd_request[300];

void td5_plat_request_frame_dump(const char *path)
{
    if (!path || !path[0]) return;
    strncpy(s_fd_request, path, sizeof(s_fd_request) - 1);
    s_fd_request[sizeof(s_fd_request) - 1] = '\0';
}

/* [DEVICE-LOST 2026-07-13] The STANDALONE present path (this file) calls
 * IDXGISwapChain_Present directly on several branches -- NOT through the
 * wrapper's Backend_CompositeAndPresent -- so its Present HRESULTs were never
 * checked for device-lost. Races (the crash-prone path) present here. Route
 * every direct present through this helper so a TDR is caught + latched
 * (Backend_NoteDeviceRemoved logs GetDeviceRemovedReason to
 * log/gpu_device_lost.log) instead of cascading into the driver NULL-deref
 * (0xC0000005) that killed the process. */
static void plat_present_swapchain(int sync)
{
#ifndef TD5RE_RELEASE
    /* Dev fault injection: TD5RE_FORCE_DEVICE_LOST=N simulates a
     * DEVICE_REMOVED on present frame N to exercise the survival path with no
     * real GPU hang. TD5RE_FORCE_DEVICE_LOST_PERIOD=P re-arms every P frames
     * afterward (leak-soak: exercise N recreations in one process). Compiled
     * out of release. */
    {
        static int s_fdl_trip = -2;      /* -2 = unread env, -1 = disabled */
        static int s_fdl_period = 0;     /* 0 = one-shot */
        static unsigned s_fdl_frame = 0;
        if (s_fdl_trip == -2) {
            const char *e = getenv("TD5RE_FORCE_DEVICE_LOST");
            const char *p = getenv("TD5RE_FORCE_DEVICE_LOST_PERIOD");
            s_fdl_trip = (e && e[0]) ? atoi(e) : -1;
            s_fdl_period = (p && p[0]) ? atoi(p) : 0;
        }
        if (s_fdl_trip >= 0 && (int)(s_fdl_frame++) >= s_fdl_trip) {
            Backend_NoteDeviceRemoved(DXGI_ERROR_DEVICE_REMOVED,
                                      "td5_plat_present/forced-test");
            /* Re-arm periodically, else one-shot. */
            s_fdl_trip = (s_fdl_period > 0) ? (int)s_fdl_frame + s_fdl_period : -1;
            return;
        }
    }
#endif
    Backend_PresentSwapChain(sync);
    s_cpuf_exit_us = td5_plat_time_us();   /* [round G GD] the CPU's next frame starts here */
}

void td5_plat_set_diag_context(const char *ctx)
{
    if (!ctx) { g_backend.diag_context[0] = '\0'; return; }
    snprintf(g_backend.diag_context, sizeof(g_backend.diag_context), "%s", ctx);
}

int td5_plat_device_lost(void)
{
    return g_backend.device_removed;
}

uint32_t td5_plat_present_count(void)
{
    return (uint32_t)g_backend.present_count;
}

/* [crash-diag 2026-07-21] Seam so the exe SEH crash handler (main.c) can append
 * GPU forensics to crash.log without pulling in wrapper headers. Safe from an
 * AV handler: reads only VALUES from g_backend + the recent-draw ring. */
void td5_plat_dump_gpu_crash_diag(const char *path)
{
    Backend_DumpCrashDiag(path);
}

/* [DEVICE-LOST recovery] Try to bring the GPU back after a TDR removed the
 * device. Rate-limited (recreating a device is expensive and the driver may
 * need a moment after a TDR) and capped so a permanently dead adapter (physical
 * removal, driver uninstall) doesn't spin D3D11CreateDevice forever. On success
 * Backend_RecreateDevice clears g_backend.device_removed and the game's texture
 * pages are rebuilt from their retained CPU copies. */
/* [TDR MITIGATION 2026-07-22] Frames remaining in the post-recovery "ease-in"
 * window: while >0, td5_plat_present clamps the frame rate hard (<=60) even if
 * the normal cap is higher/uncapped, so we don't slam a just-recreated (and
 * still-fragile) driver with a submission burst — the DXGI debug layer's own
 * advice after a DEVICE_HUNG is to "fallback to less aggressive use of the
 * display hardware". Set on a successful recover; counts down in present. */
static int s_recover_ease_frames = 0;

/* [DEVICE-LOST recovery] Attempt cap. Was 240 — but each failed attempt does a
 * full release+recreate, so 240 of them on a wedged adapter is a long, pointless
 * thrash on a frozen screen. A hard TDR that can be recovered in-process comes
 * back within a handful of tries; if it hasn't by ~40 the adapter needs an OS/
 * driver reset (process restart / reboot) that in-process recovery can't force.
 * Fail fast, then take a terminal action instead of freezing forever. Knob
 * TD5RE_DEVICE_LOST_MAX_TRIES (dev A/B). */
static int recover_max_attempts(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_DEVICE_LOST_MAX_TRIES");
        v = (e && e[0]) ? atoi(e) : 15;   /* ~15 tries x ~1s = ~15s of real wait */
        if (v < 1)   v = 1;
        if (v > 240) v = 240;
    }
    return v;
}

/* Wall-clock spacing between recreate attempts. A GPU TDR takes the driver
 * ~2-5 s to fully reset; retrying on a *frame* counter is useless because a
 * device-lost frame doesn't present (the loop free-spins, so 30 "frames" is
 * microseconds and all attempts elapse before the driver is back). Space them
 * on the real clock instead. Knob TD5RE_DEVICE_LOST_RETRY_MS. */
static unsigned recover_retry_ms(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_DEVICE_LOST_RETRY_MS");
        v = (e && e[0]) ? atoi(e) : 1000;
        if (v < 100)   v = 100;
        if (v > 10000) v = 10000;
    }
    return (unsigned)v;
}

static void plat_try_recover_device(void)
{
    static int      s_attempts    = 0;
    static uint64_t s_next_try_ms = 0;
    static int      s_gave_up     = 0;   /* terminal action fires exactly once */

    if (!g_backend.device_removed) { s_attempts = 0; s_next_try_ms = 0; s_gave_up = 0; return; }

    /* [DEVICE-LOST terminal] Out of attempts: the adapter is wedged and won't
     * come back in-process. Rather than sit on the last frame FOREVER (no
     * present, no quit, no message — the "0 FPS freeze"), fail gracefully:
     * log fatal, tell the user (unless automated), and request a normal window
     * close so shutdown flushes logs cleanly. Fires once. */
    if (s_attempts >= recover_max_attempts()) {
        if (!s_gave_up) {
            s_gave_up = 1;
            TD5_LOG_E(LOG_TAG,
                "device lost: UNRECOVERABLE after %d attempts (adapter wedged / hard TDR). "
                "Closing cleanly — please restart the game; if it persists, reboot and/or "
                "lower LIGHTING QUALITY (Graphics Options -> Lighting Options).", s_attempts);
            /* Skip the modal dialog under selftest/control automation (it would
             * block the harness); those runs are killed by the driver anyway. */
            if (!g_td5.ini.selftest_enabled && !g_td5.ini.control_enabled)
                MessageBoxA(s_hwnd,
                    "The graphics device was lost and could not be recovered "
                    "(GPU reset / TDR).\n\n"
                    "The game will now close. Please restart it. If this keeps "
                    "happening, reboot and/or lower LIGHTING QUALITY under "
                    "Graphics Options -> Lighting Options.",
                    "TD5RE - graphics device lost",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
            if (s_hwnd) PostMessageA(s_hwnd, WM_CLOSE, 0, 0);
        }
        return;
    }

    /* Wall-clock pacing: wait recover_retry_ms() between attempts (sleep a beat
     * so we don't burn a core busy-spinning while the driver resets). First
     * attempt fires immediately. */
    {
        uint64_t now = td5_plat_time_ms();
        if (s_next_try_ms == 0) s_next_try_ms = now;   /* first try: now */
        if (now < s_next_try_ms) { td5_plat_sleep(32); return; }
        s_next_try_ms = now + recover_retry_ms();
    }
    s_attempts++;

    TD5_LOG_W(LOG_TAG, "device lost: recovery attempt %d/%d", s_attempts, recover_max_attempts());
    if (Backend_RecreateDevice()) {
        td5_plat_render_recover_textures();
        /* [TDR MITIGATION 2026-07-22] Give the freshly-recreated driver a beat
         * to settle before we resume submitting — a hard 0xC0000005 in Present
         * on the just-recovered device is the residual crash class, and the GPU
         * has just come back from a hang. Cheap (only on the rare recovery) and
         * then ease frame submission back in for ~2s (see s_recover_ease_frames). */
        td5_plat_sleep(80);
        s_recover_ease_frames = 120;
        /* [DEVICE-LOST re-TDR guard] The heavy RT load is what hung the GPU;
         * the recreated driver is fragile. Drop LIGHTING QUALITY to LOW so the
         * next frame doesn't immediately re-TDR the just-recovered device into
         * a recover->re-hang loop. The user re-enables HIGH in LIGHTING OPTIONS
         * (or after a restart). No-op if already LOW. */
        if (td5_rt_quality_high()) {
            td5_rt_set_quality(0);
            TD5_LOG_W(LOG_TAG,
                "device recovered: LIGHTING QUALITY forced to LOW to avoid re-hang "
                "(re-enable in Graphics Options -> Lighting Options)");
        }
        TD5_LOG_W(LOG_TAG, "device recovered after %d attempt(s)", s_attempts);
        s_attempts    = 0;
        s_next_try_ms = 0;
    }
}

void td5_plat_present(int vsync)
{
    static int s_present_log_count = 0;
    {   /* [round G GD] CPU-only frame time: previous swap-chain present returned -> this present entered.
         * Excludes the frame-cap wait, Present and the frame-slot fence wait (all inside the present). */
        const uint64_t now = td5_plat_time_us();
        if (s_cpuf_exit_us && now > s_cpuf_exit_us && now - s_cpuf_exit_us < 1000000u) {
            s_cpuf[s_cpuf_head++ % CPUF_RING] = (float)(now - s_cpuf_exit_us) / 1000.0f;
            if (s_cpuf_head - s_cpuf_tail > CPUF_RING) s_cpuf_tail = s_cpuf_head - CPUF_RING;
        }
        if (s_wallf_last_us && now > s_wallf_last_us && now - s_wallf_last_us < 1000000u) {   /* present to present */
            s_wallf[s_wallf_head++ % CPUF_RING] = (float)(now - s_wallf_last_us) / 1000.0f;
            if (s_wallf_head - s_wallf_tail > CPUF_RING) s_wallf_tail = s_wallf_head - CPUF_RING;
        }
        s_wallf_last_us = now;
    }
    float fallback_rgba[4] = { 0.20f, 0.32f, 0.46f, 1.0f };
    int empty_scene_fallback = 0;

    /* [D3D DEBUG 2026-07-19] Flush the debug-layer InfoQueue for the frame just
     * drawn to log/gpu_d3d_debug.log (crash-safe: fopen+fflush+fclose per drain)
     * so the messages immediately preceding a driver crash are on disk. No-op
     * unless TD5RE_D3D_DEBUG=1. */
    Backend_DrainD3DDebug("present");

    /* [DEVICE-LOST recovery] On a removed device, attempt recovery instead of
     * presenting a frame that was drawn as no-ops on the dead device. Whether or
     * not the attempt succeeds this call, skip present; the next frame renders
     * cleanly on the recovered device (device_removed is cleared on success). */
    if (g_backend.device_removed) {
        plat_try_recover_device();
        return;
    }

    /* [FRAME CAP 2026-07-19] When the present is effectively unsynced (VSync off,
     * or a bypassed present path), pace the frame loop to a sane maximum so the
     * GPU isn't flooded with tens of thousands of back-to-back submissions per
     * second. That submission storm — the results/frontend screen was spinning
     * at ~35k FPS — is what drove the GPU into a TDR (DEVICE_HUNG) at the
     * race->results transition; capping it prevents the hang the device-lost
     * recovery path only recovers from. No effect when VSync is on (the vblank
     * wait already paces). Knob TD5RE_FRAME_CAP=<fps> overrides; 0 = uncapped
     * (e.g. benchmarking). [TDR MITIGATION 2026-07-22] Default lowered 300->144:
     * the residual crash is a hardware TDR under load (D3D debug layer confirmed
     * DEVICE_HUNG, no API misuse), and its own guidance is "less aggressive use
     * of the display hardware"; 144 FPS is still smooth+imperceptible for a 1999
     * game and roughly halves steady-state GPU submission vs 300. Additionally,
     * for ~2s after a device recovery the effective cap is clamped to <=60
     * (s_recover_ease_frames) to ease a still-fragile driver back in. */
    {
        static int s_cap_fps = -1;            /* -1 = unread env */
        static uint64_t s_cap_last_us = 0;
        int eff_cap;
        int pace_even_with_vsync = 0;
        if (s_cap_fps < 0) {
            const char *e = getenv("TD5RE_FRAME_CAP");
            s_cap_fps = (e && e[0]) ? atoi(e) : 144;
            if (s_cap_fps < 0) s_cap_fps = 0;
        }
        eff_cap = s_cap_fps;
        if (s_recover_ease_frames > 0) {      /* post-recovery ease-in window */
            s_recover_ease_frames--;
            if (eff_cap == 0 || eff_cap > 60) eff_cap = 60;
            pace_even_with_vsync = 1;         /* ease a fragile driver back in */
        }
        /* [PAUSE RENDER CACHE 2026-09-29] The idle ceiling (paused race / static
         * menu) is the tighter of the two AND overrides the "vsync already paces
         * it" skip below: at 60 Hz vsync a paused race still redraws 60 unchanged
         * frames/second, which is exactly the GPU burn this is here to stop.
         *
         * [MENU FPS 2026-10-01] ...but ONLY when the ceiling is meaningfully
         * BELOW the display refresh. Overriding the vsync skip means we Sleep+spin
         * until min_dt has passed and THEN wait for a vblank. When min_dt equals
         * the vblank period, normal jitter makes the spin finish just after the
         * vblank we were aiming for about half the time, so we miss it and wait a
         * whole extra interval -- a beat that HALVES the rate (a 120 Hz menu
         * asking for a 120 fps ceiling lands on 60). The idle cap exists to stop
         * redundant redraws, and with vsync on the vblank wait already does that
         * job at exactly the right rate, so the hard pacer is only needed for a
         * ceiling genuinely under the refresh -- the 30 Hz pause cap. 95% of
         * refresh is the threshold: comfortably above any real sub-refresh cap,
         * and below the refresh itself even after the driver rounds 59.94 to 60. */
        {
            int idle = s_idle_frame_cap;
            if (idle > 0) {
                int hz = td5_plat_display_refresh_hz();
                if (eff_cap == 0 || idle < eff_cap) eff_cap = idle;
                if (hz <= 0 || idle < (hz * 19) / 20) pace_even_with_vsync = 1;
            }
        }
        s_cap_applied_fps = (eff_cap > 0 && (pace_even_with_vsync || !(vsync && g_backend.vsync))) ? eff_cap : 0;
        if (eff_cap > 0 && (pace_even_with_vsync || !(vsync && g_backend.vsync))) {
            uint64_t min_dt = 1000000ULL / (uint64_t)eff_cap;
            uint64_t now = td5_plat_time_us();
            if (s_cap_last_us != 0 && now > s_cap_last_us &&
                (now - s_cap_last_us) < min_dt) {
                uint64_t remain = min_dt - (now - s_cap_last_us);
                /* Sleep the bulk (leave ~1ms) to yield the CPU, then spin the
                 * remainder — Sleep granularity is ~1ms even with
                 * timeBeginPeriod(1), too coarse for exact pacing alone. */
                if (remain > 1500) td5_plat_sleep((uint32_t)((remain - 1000) / 1000));
                do { now = td5_plat_time_us(); } while (now - s_cap_last_us < min_dt);
            }
            s_cap_last_us = now;
        }
    }

    /* [S01] effective sync interval = caller's request AND the Display-options
     * VSync toggle (g_backend.vsync). Loading screens pass vsync=0 to stay
     * uncapped; race/frontend pass 1 and thus follow the option. */

    /* Dev frame-dump: when TD5RE_FRAMEDUMP=<path> is set, write the swap-chain
     * backbuffer to that PNG every 30 frames (overwrite). Captures buffer 0 at
     * the top of present = the last presented frame; for a static frontend
     * screen this equals the current frame. Cheap no-op when unset. */
    {
        static int s_fd_init = 0, s_fd_on = 0, s_fd_count = 0, s_fd_seq = 0, s_fd_isseq = 0;
        static char s_fd_path[300];
        if (!s_fd_init) {
            const char *e = getenv("TD5RE_FRAMEDUMP");
            s_fd_init = 1;
            if (e && e[0]) {
                s_fd_on = 1; strncpy(s_fd_path, e, sizeof(s_fd_path)-1); s_fd_path[sizeof(s_fd_path)-1]='\0';
                /* If the path contains a '%', treat it as a printf format and write a
                 * numbered sequence (one PNG per dump tick) instead of overwriting. */
                s_fd_isseq = (strchr(s_fd_path, '%') != NULL);
            }
        }
        /* [FRAMEDUMP TICK 2026-09-29] TD5RE_FRAMEDUMP_TICK=N: one dump only, on the
         * first race present whose sim tick has reached N, so two builds (or two
         * shader sets) can be compared at the same simulated moment instead of at
         * a wall-clock frame count. */
        /* [round UB 2026-11-08] TD5RE_FRAMEDUMP_EVERY=N: dump every N presents (default 30;
         * 1 catches the few presents of a loading screen). */
        static int s_fd_every = 0;
        if (s_fd_every == 0) {
            const char *ev = getenv("TD5RE_FRAMEDUMP_EVERY");
            s_fd_every = (ev && atoi(ev) > 0) ? atoi(ev) : 30;
        }
        static int s_fd_tick = -2;
        /* [round F FC 2026-12-03] TD5RE_FRAMEDUMP_TICKS="450,700,1000": one dump per listed sim tick (ascending),
         * TD5RE_FRAMEDUMP a printf format with one %d (the tick), so an A/B pair of runs gives several matched
         * moments from one launch each. */
        static int s_fd_ticks[16], s_fd_nticks = -1, s_fd_tick_i;
        if (s_fd_nticks < 0) {
            const char *t = getenv("TD5RE_FRAMEDUMP_TICKS");
            s_fd_nticks = 0;
            while (t && *t && s_fd_nticks < 16) {
                s_fd_ticks[s_fd_nticks++] = atoi(t);
                t = strchr(t, ',');
                if (t) t++;
            }
        }
        if (s_fd_tick == -2) {
            const char *t = getenv("TD5RE_FRAMEDUMP_TICK");
            s_fd_tick = (t && t[0]) ? atoi(t) : -1;
        }
        if (s_fd_on && s_fd_nticks > 0) {
            if (s_fd_tick_i < s_fd_nticks && g_td5.game_state == TD5_GAMESTATE_RACE &&
                (int)g_td5.simulation_tick_counter >= s_fd_ticks[s_fd_tick_i]) {
                char buf[320];
                snprintf(buf, sizeof(buf), s_fd_path, s_fd_ticks[s_fd_tick_i]);
                td5_plat_dump_frame_png(buf);
                TD5_LOG_I("plat", "frame dumped at sim tick %d (target %d) -> %s",
                          (int)g_td5.simulation_tick_counter, s_fd_ticks[s_fd_tick_i], buf);
                s_fd_tick_i++;
            }
        } else if (s_fd_on && s_fd_tick >= 0) {
            if (g_td5.game_state == TD5_GAMESTATE_RACE &&
                (int)g_td5.simulation_tick_counter >= s_fd_tick) {
                td5_plat_dump_frame_png(s_fd_path);
                TD5_LOG_I("plat", "frame dumped at sim tick %d (target %d) -> %s",
                          (int)g_td5.simulation_tick_counter, s_fd_tick, s_fd_path);
                s_fd_tick = -1;
                s_fd_on = 0;
            }
        } else if (s_fd_on && (s_fd_count++ % s_fd_every) == 0) {
            if (s_fd_isseq) {
                char buf[320];
                snprintf(buf, sizeof(buf), s_fd_path, s_fd_seq++);
                td5_plat_dump_frame_png(buf);
            } else {
                td5_plat_dump_frame_png(s_fd_path);
            }
        }
    }

#ifndef TD5RE_RELEASE
    /* [FRAMEDUMP SPAN 2026-10-07] TD5RE_FRAMEDUMP_SPANS="600,1100,1149": dump
     * once each time the PLAYER's live span first reaches one of the listed
     * targets, to TD5RE_FRAMEDUMP_SPAN_PATH (a printf format with a single %d,
     * default "log/span_%d.png"). Lets a harness capture a named point on the
     * track WITHOUT the control socket (sockets are opt-in per Mariano). The
     * targets are driven straight from the game's own span counter, so a slow
     * or fast AI lands the same frames. Compiled out of RELEASE. */
    {
        static int   s_sp_init, s_sp_n, s_sp_targets[16], s_sp_done[16];
        static char  s_sp_path[300];
        if (!s_sp_init) {
            const char *e = getenv("TD5RE_FRAMEDUMP_SPANS");
            const char *pp = getenv("TD5RE_FRAMEDUMP_SPAN_PATH");
            s_sp_init = 1;
            snprintf(s_sp_path, sizeof s_sp_path, "%s",
                     (pp && pp[0]) ? pp : "log/span_%d.png");
            if (e && e[0]) {
                const char *p = e;
                while (*p && s_sp_n < 16) {
                    int v = atoi(p);
                    if (v > 0) s_sp_targets[s_sp_n++] = v;
                    while (*p && *p != ',') p++;
                    if (*p == ',') p++;
                }
            }
        }
        if (s_sp_n && g_td5.game_state == TD5_GAMESTATE_RACE) {
            int ps = td5_game_get_player_slot(0);
            int span = (ps >= 0) ? td5_game_get_slot_span(ps) : -1;
            int i;
            for (i = 0; i < s_sp_n; i++) {
                if (!s_sp_done[i] && span >= s_sp_targets[i]) {
                    char buf[320];
                    snprintf(buf, sizeof buf, s_sp_path, s_sp_targets[i]);
                    td5_plat_dump_frame_png(buf);
                    s_sp_done[i] = 1;
                    TD5_LOG_I("plat", "frame dumped at player span %d "
                              "(target %d) -> %s", span, s_sp_targets[i], buf);
                }
            }
        }
    }
#endif

    /* One-shot runtime dump request (live-control `framedump` verb). */
    if (s_fd_request[0]) {
        td5_plat_dump_frame_png(s_fd_request);
        TD5_LOG_I("plat", "frame dumped -> %s", s_fd_request);
        s_fd_request[0] = '\0';
    }

    if (s_present_log_count < 120 && g_backend.scene_rendered) {
        TD5_LOG_I("plat",
                  "present: scene=%d draws=%d verts=%d indices=%d tex=%d backbuffer_bt=%p backbuffer_srv=%p swap_rtv=%p",
                  g_backend.scene_rendered,
                  s_frame_draw_calls,
                  s_frame_vertices,
                  s_frame_indices,
                  s_last_bound_texture_page,
                  (void*)(g_backend.backbuffer ? g_backend.backbuffer->bt : NULL),
                  Backend_SurfaceGetSRV(g_backend.backbuffer),
                  g_backend.swap_rtv);
        s_present_log_count++;
    }

    /* A scene frame that reached present with no draw call at all (a pane with
     * nothing in view, a load hiccup): bypass the wrapper flip/composite path and
     * clear the swap chain directly so the window still shows a live frame
     * instead of the previous back-buffer contents. */
    if (g_backend.scene_rendered && s_frame_draw_calls == 0 && Backend_SwapChainReady()) {
        Backend_BindSwapChainRT();
        Backend_ClearSwapChainRT(fallback_rgba);
        plat_present_swapchain((vsync && g_backend.vsync) ? 1 : 0);
        empty_scene_fallback = 1;
    }

    if (empty_scene_fallback) {
        Backend_SurfaceBindRenderTarget(g_backend.backbuffer);
        return;
    }

    /* Standalone race rendering does not need the wrapper's multi-layer
     * present path. Blit the backbuffer SRV straight to the swap chain so
     * standalone scene draws remain visible while wrapper compositing is
     * still under reconstruction. */
    if (g_backend.standalone && g_backend.scene_rendered && Backend_SwapChainReady() &&
        Backend_SurfaceGetSRV(g_backend.backbuffer)) {
        Backend_UnbindRenderTargets();
        Backend_BindSwapChainRT();
        Backend_DrawFullscreenQuadRaw(Backend_SurfaceGetSRV(g_backend.backbuffer));
        Backend_CaptureIfRequested();  /* photo-booth: grab the composited race frame */
        plat_present_swapchain((vsync && g_backend.vsync) ? 1 : 0);

        Backend_SurfaceBindRenderTarget(g_backend.backbuffer);
        return;
    }

    /* Present via the primary surface Flip, which triggers
     * Backend_CompositeAndPresent inside the wrapper */
    if (s_primary && s_primary->vtbl) {
        s_primary->vtbl->Flip(s_primary, NULL, DDFLIP_WAIT);
    } else if (Backend_HasSwapChain()) {
        plat_present_swapchain((vsync && g_backend.vsync) ? 1 : 0);
    }
}

void td5_plat_present_texture_page(int page_index, int vsync)
{
    if (g_backend.device_removed) return;
    void *srv = NULL;

    if (page_index >= 0 && page_index < MAX_TEXTURE_PAGES) {
        if (s_tex_srvs[page_index])
            srv = s_tex_srvs[page_index];
        else
            srv = Backend_SurfaceGetSRV(s_tex_surfaces[page_index]);
    }

    if (!Backend_SwapChainReady() || !srv) return;

    Backend_BindSwapChainRT();
    Backend_DrawFullscreenQuadRaw(srv);
    plat_present_swapchain((vsync && g_backend.vsync) ? 1 : 0);

    Backend_SurfaceBindRenderTarget(g_backend.backbuffer);
}

void td5_plat_get_window_size(int *width, int *height)
{
    if (width)  *width  = s_window_w;
    if (height) *height = s_window_h;
}

/* [round I IB item 4] The size of the back buffer the game draws into: the window client scaled by RENDER SCALE
 * (plat_resize_native keeps g_render_width/height in step with the swapchain; DXGI stretches it to the window).
 * Anything that lays out in screen pixels (frontend, FMV, loading screen) must use this, not the window size: at
 * RENDER SCALE 50 the frontend computed sx = window/640 and drew a 2x-zoomed menu whose right and bottom halves fell
 * off the render target. Equal to the window size at 100. */
int td5_plat_render_scale_pct(void) { return Backend_RenderScalePct(); }

void td5_plat_get_render_size(int *width, int *height)
{
    const int ok = g_render_width > 0 && g_render_height > 0;
    if (width)  *width  = ok ? g_render_width  : s_window_w;
    if (height) *height = ok ? g_render_height : s_window_h;
}

void td5_plat_set_fullscreen(int fullscreen)
{
    s_fullscreen = fullscreen;
    if (g_backend.swap_chain) {
        /* [LOW-END PERF] s_window_w/h are the full window client; Backend_Reset
         * takes the internal (render-scaled) size. */
        int rs = Backend_RenderScalePct();
        int rw = s_window_w, rh = s_window_h;
        if (rs != 100) {
            rw = (s_window_w * rs) / 100; if (rw < 320) rw = 320;
            rh = (s_window_h * rs) / 100; if (rh < 240) rh = 240;
        }
        Backend_Reset(rw, rh, s_window_bpp, !fullscreen);
    }
}

void *td5_plat_get_native_window(void)
{
    return (void *)s_hwnd;
}

static int display_mode_exists(const TD5_DisplayMode *modes, int count,
                               int width, int height, int bpp)
{
    int i;
    for (i = 0; i < count; i++) {
        if (modes[i].width == width &&
            modes[i].height == height &&
            modes[i].bpp == bpp) {
            return 1;
        }
    }
    return 0;
}

int td5_plat_enum_display_modes(TD5_DisplayMode *modes, int max_count)
{
    DEVMODEW dm;
    int mode_index = 0;
    int count = 0;

    if (!modes || max_count <= 0) {
        return 0;
    }

    /* [S01 2026-06-04] Prefer the wrapper's DXGI output enumeration
     * (IDXGIOutput::GetDisplayModeList, run once at Backend_Init into
     * g_backend.modes) so the resolution selector lists true DXGI display
     * modes. DXGI lists every refresh-rate variant, so dedup by WxH and filter
     * to >=640x480. All enumerated DXGI formats are 32-bit BGRA/RGBA. Fall back
     * to the GDI EnumDisplaySettings list below if DXGI produced nothing. */
    if (g_backend.modes && g_backend.mode_count > 0) {
        int i;
        for (i = 0; i < g_backend.mode_count && count < max_count; i++) {
            int w = (int)g_backend.modes[i].Width;
            int h = (int)g_backend.modes[i].Height;
            if (w < 640 || h < 480) continue;
            if (display_mode_exists(modes, count, w, h, 32)) continue;
            modes[count].width      = w;
            modes[count].height     = h;
            modes[count].bpp        = 32;
            modes[count].fullscreen = 1;
            count++;
        }
        if (count > 0) {
            TD5_LOG_I(LOG_TAG, "enum_display_modes: %d modes from DXGI", count);
            return count;
        }
        /* else fall through to the GDI fallback */
    }

    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);

    while (EnumDisplaySettingsW(NULL, (DWORD)mode_index, &dm)) {
        if ((int)dm.dmPelsWidth >= 640 &&
            (int)dm.dmPelsHeight >= 480 &&
            (int)dm.dmBitsPerPel >= 16 &&
            !display_mode_exists(modes, count,
                (int)dm.dmPelsWidth, (int)dm.dmPelsHeight, (int)dm.dmBitsPerPel)) {
            modes[count].width = (int)dm.dmPelsWidth;
            modes[count].height = (int)dm.dmPelsHeight;
            modes[count].bpp = (int)dm.dmBitsPerPel;
            modes[count].fullscreen = 1;
            count++;
            if (count >= max_count) {
                break;
            }
        }
        mode_index++;
    }

    return count;
}

/* [S01 Display options 2026-06-04] Resize the swap-chain RT, the offscreen 3D
 * backbuffer, the wrapper frontend-scale and the source-port render-dim globals
 * to a new native client size. Does NOT touch the HWND style/position (callers
 * own those). do_swap_reset==0 skips the Backend_Reset/ResizeBuffers. */
static int plat_resize_native(int width, int height, int bpp, int do_swap_reset)
{
    /* [LOW-END PERF 2026-09-12] width/height arrive as the WINDOW client size. The
     * internal render (swapchain, offscreen backbuffer, fe_scale, g_render_width)
     * is shrunk by TD5RE_RENDER_SCALE; the swapchain's DXGI_SCALING_STRETCH
     * upscales it to the full window. rw/rh are the scaled render size; the
     * persisted window size (s_window_w/h below) stays FULL. rs==100 leaves every
     * value byte-identical to the pre-scale path. */
    int rs = Backend_RenderScalePct();
    int rw = width, rh = height;
    if (rs != 100 && width > 0 && height > 0) {
        rw = (width * rs) / 100; if (rw < 320) rw = 320;
        rh = (height * rs) / 100; if (rh < 240) rh = 240;
    }

    g_backend.target_width  = rw;
    g_backend.target_height = rh;

    if (do_swap_reset && g_backend.swap_chain) {
        int reset_w, reset_h;
        if (rs != 100) {
            /* Backend_Reset takes the internal size directly (it no longer scales). */
            reset_w = rw; reset_h = rh;
        } else {
            reset_w = g_backend.width  > 0 ? g_backend.width  : width;
            reset_h = g_backend.height > 0 ? g_backend.height : height;
        }
        if (!Backend_Reset(reset_w, reset_h, bpp, 1)) {
            TD5_LOG_E(LOG_TAG, "plat_resize_native: Backend_Reset FAILED");
            return 0;
        }
    }

    /* Recreate the offscreen 3D backbuffer so render_clear / set_viewport /
     * set_clip_rect (which read backbuffer->width/height) and the present blit
     * match the swap chain. */
    if (g_backend.standalone) {
        WrapperSurface *new_bb = WrapperSurface_Create(
            (DWORD)rw, (DWORD)rh, (DWORD)bpp,
            DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE);
        if (new_bb) {
            WrapperSurface *old_bb = g_backend.backbuffer;
            g_backend.backbuffer = new_bb;
            if (old_bb && old_bb->vtbl && old_bb->vtbl->Release) {
                old_bb->vtbl->Release(old_bb);
            }
        } else {
            TD5_LOG_W(LOG_TAG, "plat_resize_native: backbuffer recreate FAILED at %dx%d",
                      rw, rh);
        }
    }

    /* Frontend-scale: the 2D UI is laid out at a 640x480 virtual resolution and
     * scaled to the internal render size (which DXGI then upscales to the window). */
    g_backend.fe_scale.native_w = rw;
    g_backend.fe_scale.native_h = rh;
    if (g_backend.fe_scale.virtual_w > 0 && g_backend.fe_scale.virtual_h > 0 &&
        rw > g_backend.fe_scale.virtual_w &&
        rh > g_backend.fe_scale.virtual_h) {
        g_backend.fe_scale.scale_x = (float)rw / (float)g_backend.fe_scale.virtual_w;
        g_backend.fe_scale.scale_y = (float)rh / (float)g_backend.fe_scale.virtual_h;
        g_backend.fe_scale.enabled = 1;
    } else {
        g_backend.fe_scale.scale_x = 1.0f;
        g_backend.fe_scale.scale_y = 1.0f;
        g_backend.fe_scale.enabled = 0;
    }

    /* Persisted window size stays the FULL client (render-scale must not shrink
     * the window or leak into [Display] Width/Height). */
    s_window_w   = width;
    s_window_h   = height;
    s_window_bpp = bpp;

    /* Sync the source-port render-dim globals (race viewport, HUD layout, VFX
     * projection, debug overlay) to the INTERNAL render size so they match the
     * scaled swapchain. */
    {
        g_render_width    = rw;
        g_render_height   = rh;
        g_render_width_f  = (float)rw;
        g_render_height_f = (float)rh;
        td5re_set_render_dims(rw, rh);
    }
    return 1;
}

/* Apply a resolution picked in Display options. Records it as the chosen
 * windowed/fullscreen resolution and re-applies the current window mode so the
 * change takes effect consistently (borderless ignores it and stays desktop). */
int td5_plat_apply_display_mode(int width, int height, int bpp)
{
    if (width <= 0 || height <= 0) return 0;
    s_chosen_w = width;
    s_chosen_h = height;
    TD5_LOG_I(LOG_TAG, "apply_display_mode: chosen=%dx%d bpp=%d mode=%d",
              width, height, bpp, s_window_mode);
    return td5_plat_set_window_mode(s_window_mode);
}

/* 0 = exclusive fullscreen, 1 = windowed, 2 = borderless. */
int td5_plat_get_window_mode(void)
{
    return s_window_mode;
}

int td5_plat_set_window_mode(int mode)
{
    HMONITOR mon;
    MONITORINFO mi;
    int desk_w, desk_h, bpp;
    DWORD style;

    if (mode < 0 || mode > 2) mode = 1;
    bpp = s_window_bpp > 0 ? s_window_bpp : 32;

    if (!s_hwnd) {
        s_window_mode = mode;
        s_fullscreen  = (mode == 0);
        g_backend.window_mode = mode;
        return 0;
    }

    mi.cbSize = sizeof(mi);
    mon = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (!mon || !GetMonitorInfoA(mon, &mi)) {
        mi.rcMonitor.left = 0; mi.rcMonitor.top = 0;
        mi.rcMonitor.right  = GetSystemMetrics(SM_CXSCREEN);
        mi.rcMonitor.bottom = GetSystemMetrics(SM_CYSCREEN);
        mi.rcWork = mi.rcMonitor; /* no taskbar info -> full monitor */
    }
    desk_w = mi.rcMonitor.right  - mi.rcMonitor.left;
    desk_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (s_chosen_w <= 0 || s_chosen_h <= 0) {
        s_chosen_w = s_window_w;
        s_chosen_h = s_window_h;
    }

    TD5_LOG_I(LOG_TAG, "set_window_mode: %d (was %d) chosen=%dx%d desktop=%dx%d",
              mode, s_window_mode, s_chosen_w, s_chosen_h, desk_w, desk_h);

    /* Suppress the WM_SIZE-driven live resize for the duration of this function:
     * the SetWindowPos / SetFullscreenState calls below fire WM_SIZE, but we
     * resize the swap chain explicitly via plat_resize_native. */
    s_suppress_wm_size = 1;

    if (mode == 1) {
        /* Windowed: a fully resizable (WS_OVERLAPPEDWINDOW) bordered window at
         * the chosen resolution, centered in the monitor work area. The client
         * is clamped so the *framed* window fits the work area (taskbar-aware) —
         * without this a >=desktop pick pushes the title bar / lower menu rows
         * off screen and you can't change it again. The user can still drag the
         * sizing border or maximize afterwards (handled by WM_SIZE). */
        int w = s_chosen_w, h = s_chosen_h;
        int work_w = mi.rcWork.right  - mi.rcWork.left;
        int work_h = mi.rcWork.bottom - mi.rcWork.top;
        RECT wr;
        int outer_w, outer_h, frame_w, frame_h, x, y;
        s_fullscreen = 0;
        style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        SetWindowLongA(s_hwnd, GWL_STYLE, (LONG)style);
        wr.left = 0; wr.top = 0; wr.right = w; wr.bottom = h;
        AdjustWindowRectEx(&wr, style, FALSE, 0);
        frame_w = (wr.right - wr.left) - w;   /* chrome overhead (borders+caption) */
        frame_h = (wr.bottom - wr.top) - h;
        if (w + frame_w > work_w) w = work_w - frame_w;
        if (h + frame_h > work_h) h = work_h - frame_h;
        if (w < 320) w = 320;
        if (h < 240) h = 240;
        outer_w = w + frame_w;
        outer_h = h + frame_h;
        x = mi.rcWork.left + (work_w - outer_w) / 2;
        y = mi.rcWork.top  + (work_h - outer_h) / 2;
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y < mi.rcWork.top)  y = mi.rcWork.top;
        SetWindowPos(s_hwnd, HWND_NOTOPMOST, x, y, outer_w, outer_h,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
        plat_resize_native(w, h, bpp, 1);
    } else if (mode == 2) {
        /* Borderless: WS_POPUP covering the whole monitor at desktop res. */
        s_fullscreen = 0;
        style = WS_POPUP | WS_VISIBLE;
        SetWindowLongA(s_hwnd, GWL_STYLE, (LONG)style);
        SetWindowPos(s_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     desk_w, desk_h, SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
        plat_resize_native(desk_w, desk_h, bpp, 1);
    } else {
        /* FULLSCREEN (mode 0) at the chosen resolution. [round I IB item 6] There is
         * no exclusive (DXGI SetFullscreenState) mode: borderless is the design, and
         * Backend_SetExclusiveFullscreen was a no-op returning 1, so this branch only
         * restyled the window to WS_POPUP where it stood (no move, no resize) and
         * resized the buffers. Now it covers the monitor like BORDERLESS, but the
         * swap chain stays at the CHOSEN resolution and DXGI_SCALING_STRETCH scales
         * it to the screen (BORDERLESS renders at the desktop resolution). */
        int w = s_chosen_w, h = s_chosen_h;
        s_fullscreen = 1;
        style = WS_POPUP | WS_VISIBLE;
        SetWindowLongA(s_hwnd, GWL_STYLE, (LONG)style);
        if (td5_env_int("TD5RE_FULLSCREEN_COVER", 1, 0, 1)) {
            SetWindowPos(s_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         desk_w, desk_h, SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
            plat_resize_native(w, h, bpp, 1);
            TD5_LOG_I(LOG_TAG, "set_window_mode: FULLSCREEN = %dx%d buffers stretched over the %dx%d monitor "
                      "(borderless, no exclusive mode; TD5RE_FULLSCREEN_COVER=1)", w, h, desk_w, desk_h);
        } else {
            /* TD5RE_FULLSCREEN_COVER=0: the pre-round-I path, minus the no-op exclusive call it made: the
             * style change only (no move, no resize, no SWP_FRAMECHANGED) and the swap chain left at its
             * old size (do_swap_reset 0) while the game's render dims take the chosen size. */
            g_backend.target_width  = w;
            g_backend.target_height = h;
            plat_resize_native(w, h, bpp, 0);
            TD5_LOG_I(LOG_TAG, "set_window_mode: FULLSCREEN legacy (TD5RE_FULLSCREEN_COVER=0): popup style in "
                      "place, %dx%d render dims, swap chain not reset", w, h);
        }
    }

    s_suppress_wm_size = 0;
    s_window_mode = mode;
    g_backend.window_mode = mode;
    return 1;
}

/* [S01 2026-06-04] Toggle the present sync interval (Display options VSync). */
void td5_plat_set_vsync(int on)
{
    g_backend.vsync = on ? 1 : 0;
    TD5_LOG_I(LOG_TAG, "set_vsync: %d", g_backend.vsync);
}

/* [S01 2026-06-04] The user's current windowed/fullscreen resolution — tracks
 * drag-resizes (WM_SIZE updates s_chosen_*) but NOT the borderless desktop
 * override. Persisted as [Display] Width/Height so the window reopens at the
 * same size next launch (there is no Resolution row any more). */
void td5_plat_get_chosen_resolution(int *w, int *h)
{
    if (w) *w = (s_chosen_w > 0) ? s_chosen_w : s_window_w;
    if (h) *h = (s_chosen_h > 0) ? s_chosen_h : s_window_h;
}

/* ========================================================================
 * Timing
 * ======================================================================== */

/* ========================================================================
 * Floating-point environment
 *
 * See the contract note in td5_platform.h. The short version: the FP control
 * state is PER-THREAD, this port deliberately runs round-down / 64-bit
 * precision to match the original binary, and a thread created later starts
 * with the process default instead -- which silently costs one unit in the
 * last place on every float, and flips outright any decision made on a
 * threshold. These two calls are how a worker adopts the main thread's mode.
 *
 * Both halves are set explicitly rather than trusting one to imply the other:
 * _controlfp and MXCSR are separate registers, whether a CRT's _controlfp
 * also writes MXCSR on x86_64 is an implementation detail, and getting this
 * subtly wrong is invisible until someone byte-compares two builds.
 * ======================================================================== */

void td5_plat_fpenv_capture(TD5_FpEnv *out)
{
    if (!out) return;
    out->mxcsr = (unsigned int)_mm_getcsr();
    out->x87cw = (unsigned int)_controlfp(0, 0);
}

void td5_plat_fpenv_apply(const TD5_FpEnv *env)
{
    if (!env) return;
    /* Rounding + precision + exception masks + denormal handling: everything
     * that can change a result, and nothing that cannot. */
    _controlfp(env->x87cw, _MCW_RC | _MCW_PC | _MCW_EM | _MCW_DN);
    /* MXCSR last, so it is authoritative if _controlfp also touched it. */
    _mm_setcsr(env->mxcsr);
}

uint64_t td5_plat_time_us(void)
{
    LARGE_INTEGER now;
    if (!s_qpc_inited) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_inited = 1;
    }
    QueryPerformanceCounter(&now);
    /* Convert to microseconds: (count * 1000000) / freq */
    return (uint64_t)((now.QuadPart * 1000000LL) / s_qpc_freq.QuadPart);
}

uint32_t td5_plat_time_ms(void)
{
    return (uint32_t)timeGetTime();
}

void td5_plat_sleep(uint32_t ms)
{
    Sleep((DWORD)ms);
}

