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
#ifndef TD5RE_RELEASE
#include <windows.h>
#include "td5_platform.h"
#endif

/* Match MSVC's per-thread _holdrand sentinel: 1 at startup, mutated by
 * srand(). Single-threaded since TD5 is single-threaded gameplay. */
static uint32_t s_holdrand = 1u;

void srand(unsigned int seed) {
    s_holdrand = (uint32_t)seed;
}

#ifndef TD5RE_RELEASE
/* [round Y YK] DEV rand() AUDIT (TD5RE_RAND_AUDIT=1). The CRT sequence is ONE global shared by
 * every caller, so a draw made outside the fixed sim tick (per rendered frame, or from a worker
 * thread) shifts every later sim draw by an amount that depends on frame timing. The game marks
 * the race phase (td5_rand_set_phase: 0 = not racing, 1 = race frame outside the sim loop,
 * 2 = inside a sim tick); with the audit on, every draw made in phase 1 or off the main thread is
 * counted by its return address and td5_rand_audit_dump() logs the table (map the addresses with
 * `addr2line -f -e td5re.exe`). */
static volatile int s_rand_phase;
static int          s_audit = -1;
static DWORD        s_main_tid;
#define RA_MAX 96
static struct { void *ra; long n_frame, n_thread; } s_ra[RA_MAX];
static long s_ra_overflow;

void td5_rand_set_phase(int phase)
{
    if (!s_main_tid) s_main_tid = GetCurrentThreadId();
    s_rand_phase = phase;
}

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
        TD5_LOG_I("rand", "RAND_AUDIT %s: caller %p draws outside the sim tick %ld, off the main thread %ld", why,
                  s_ra[i].ra, s_ra[i].n_frame, s_ra[i].n_thread);
        n++;
    }
    TD5_LOG_I("rand", "RAND_AUDIT %s: %d caller(s), %ld draw(s) past the table", why, n, s_ra_overflow);
    memset(s_ra, 0, sizeof s_ra);
    s_ra_overflow = 0;
}
#else
void td5_rand_set_phase(int phase) { (void)phase; }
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
    s_holdrand = s_holdrand * 0x343FDU + 0x269EC3U;
    return (int)((s_holdrand >> 16) & 0x7FFFU);
}
