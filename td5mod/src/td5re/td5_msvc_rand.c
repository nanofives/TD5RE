/*
 * td5_msvc_rand.c -- MSVC-compatible rand()/srand() override.
 *
 * Overrides mingw libc's rand()/srand() so the port's RNG sequence matches
 * MSVC 6.0's CRT (the compiler TD5_d3d.exe was built with). Verified by
 * paired Frida + pool13 capture: identical srand(0x1A2B3C4D) seed produces
 * DIFFERENT sequences on mingw vs MSVC, causing AI car selection to land
 * on different cardefs for slots 1..5 -> different body_probes -> different
 * RS_RIGHT_BOUNDARY_A/B -> different active_upper/lower_bound, with cascade
 * into find_offset_peer AABB gate -> lat_offset_bias accumulation pattern.
 *
 * MSVC CRT linear-congruential generator (since MSC 6.0):
 *   _holdrand = _holdrand * 0x343FD + 0x269EC3
 *   return (_holdrand >> 16) & 0x7FFF
 *
 * Constants: 0x343FD = 214013, 0x269EC3 = 2531011, mask = 32767 (RAND_MAX).
 *
 * Linker: defining rand/srand at file scope here makes them strong symbols
 * that the mingw libc weak/static rand definitions yield to. No --wrap or
 * -Wl,-u needed: GNU ld resolves to our definitions when libtd5re.a comes
 * before -lmingw32/-lmsvcrt on the link line (which it does in
 * build_standalone.bat).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "td5_msvc_rand.h"
#include <windows.h>
#include "td5_platform.h"

/* Match MSVC's per-thread _holdrand sentinel: 1 at startup, mutated by
 * srand(). Single-threaded since TD5 is single-threaded gameplay. */
static uint32_t s_holdrand = 1u;

/* [integ round Z] The FRAME stream. During a race, rand() calls made outside the fixed sim tick
 * (td5_rand_set_phase 1: the audio mix td5_sound_update_audio_mix and the smoke spawners
 * td5_vfx_spawn_random_smoke_puff / vfx_spawn_smoke_at_position draw per RENDERED frame, ~4,800 draws
 * in a 20 s row) or off the main thread advanced the one CRT state the simulation draws from, so the
 * sim's random sequence depended on how many frames were drawn: a selftest row gave another final tick
 * hash when it ran after another race (warm caches = other frame count before the first tick), and in
 * principle on a slower PC. Those draws now come from this second LCG (same MSVC constants), seeded with
 * the CRT state by every srand(), so the sim stream only moves inside sim ticks and race init.
 * TD5RE_RAND_FRAME_STREAM=0: one shared stream, as before (A/B). TD5RE-only (the original draws from
 * one stream, frame-locked; the port runs a fixed tick decoupled from the frame rate). */
static uint32_t     s_holdrand_frame = 1u;
static volatile int s_rand_phase;     /* 0 = not racing, 1 = race frame outside the sim loop, 2 = in a sim tick */
static DWORD        s_main_tid;
static int          s_frame_stream = -1;

void srand(unsigned int seed) {
    s_holdrand = (uint32_t)seed;
    s_holdrand_frame = (uint32_t)seed ^ 0x5A17F00Du;
}

void td5_rand_set_phase(int phase)
{
    if (!s_main_tid) s_main_tid = GetCurrentThreadId();
    s_rand_phase = phase;
}

#ifndef TD5RE_RELEASE
/* [round Y YK] DEV rand() AUDIT (TD5RE_RAND_AUDIT=1). The CRT sequence is ONE global shared by
 * every caller, so a draw made outside the fixed sim tick (per rendered frame, or from a worker
 * thread) shifts every later sim draw by an amount that depends on frame timing. The game marks
 * the race phase (td5_rand_set_phase: 0 = not racing, 1 = race frame outside the sim loop,
 * 2 = inside a sim tick); with the audit on, every draw made in phase 1 or off the main thread is
 * counted by its return address and td5_rand_audit_dump() logs the table (map the addresses with
 * `addr2line -f -e td5re.exe`). */
static int          s_audit = -1;
#define RA_MAX 96
static struct { void *ra; long n_frame, n_thread; } s_ra[RA_MAX];
static long s_ra_overflow;

static void rand_audit_note(void *ra)
{
    const int off_thread = s_main_tid && GetCurrentThreadId() != s_main_tid;
    int i;
    if (!off_thread && s_rand_phase != 1) return;
    for (i = 0; i < RA_MAX; i++) {
        if (s_ra[i].ra == ra || s_ra[i].ra == NULL) {
            s_ra[i].ra = ra;
            if (off_thread) s_ra[i].n_thread++; else s_ra[i].n_frame++;
            return;
        }
    }
    s_ra_overflow++;
}

void td5_rand_audit_dump(const char *why)
{
    int i, n = 0;
    if (s_audit <= 0) return;
    for (i = 0; i < RA_MAX && s_ra[i].ra; i++) {
        /* [integ round Z] + the address at the PE image base 0x140000000 (ASLR moves the module), for
         * `nm --numeric-sort td5re.exe` */
        TD5_LOG_I("rand", "RAND_AUDIT %s: caller %p (image 0x%llx) draws outside the sim tick %ld, off the main "
                  "thread %ld", why, s_ra[i].ra,
                  (unsigned long long)((const char *)s_ra[i].ra - (const char *)GetModuleHandleA(NULL)) + 0x140000000ull,
                  s_ra[i].n_frame, s_ra[i].n_thread);
        n++;
    }
    TD5_LOG_I("rand", "RAND_AUDIT %s: %d caller(s), %ld draw(s) past the table", why, n, s_ra_overflow);
    memset(s_ra, 0, sizeof s_ra);
    s_ra_overflow = 0;
}
#else
void td5_rand_audit_dump(const char *why) { (void)why; }
#endif

unsigned int td5_rand_state(void) { return s_holdrand; }

int rand(void) {
#ifndef TD5RE_RELEASE
    if (s_audit != 0) {
        if (s_audit < 0) {
            const char *e = getenv("TD5RE_RAND_AUDIT");
            s_audit = (e && e[0] == '1') ? 1 : 0;
        }
        if (s_audit > 0) rand_audit_note(__builtin_return_address(0));
    }
#endif
    if (s_frame_stream != 0 && (s_rand_phase == 1 || (s_main_tid && GetCurrentThreadId() != s_main_tid))) {
        if (s_frame_stream < 0) {
            const char *e = getenv("TD5RE_RAND_FRAME_STREAM");
            s_frame_stream = (e && e[0] == '0') ? 0 : 1;
            TD5_LOG_I("rand", "frame stream: TD5RE_RAND_FRAME_STREAM=%d (%s)", s_frame_stream,
                      s_frame_stream ? "draws outside the sim tick use their own stream"
                                     : "one shared stream (old)");
        }
        if (s_frame_stream) {
            s_holdrand_frame = s_holdrand_frame * 0x343FDU + 0x269EC3U;
            return (int)((s_holdrand_frame >> 16) & 0x7FFFU);
        }
    }
    s_holdrand = s_holdrand * 0x343FDU + 0x269EC3U;
    return (int)((s_holdrand >> 16) & 0x7FFFU);
}
