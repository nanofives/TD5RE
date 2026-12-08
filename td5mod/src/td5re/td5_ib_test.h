/* td5_ib_test.h -- round I IB self-test rows (PORT-ONLY, DEV-ONLY). See td5_ib_test.c.
 *
 * Hooks, called from td5_selftest.c only (one line each, so the suite's own verdict code stays untouched):
 *   td5_ib_test_arm(mode)          at row entry, after st_apply_scenario (mode = the row's .ib_check)
 *   td5_ib_test_tick(rel_tick)     every sim tick of the row's race (rel_tick = ticks since the race start)
 *   td5_ib_test_verdict(note, n)   when the row is judged: ST_PASS 0 / ST_WARN 1 / ST_FAIL 2
 *   td5_ib_test_disarm()           in the per-row reset (puts every knob the row touched back)
 */
#ifndef TD5_IB_TEST_H
#define TD5_IB_TEST_H

#include <stddef.h>

enum {
    TD5_IB_TEST_NONE        = 0,
    TD5_IB_TEST_STOP_SPAN   = 1,   /* i1-stop-span: AutoThrottleStopSpan brakes the car to rest */
    TD5_IB_TEST_SPLIT_VOICE = 3,   /* i3-split-voices: 2 panes, every pane's engine loop has its own voice */
    TD5_IB_TEST_FE_SCALE    = 4    /* i4-fe-renderscale: the frontend fills the render target at any RENDER SCALE */
};

#ifndef TD5RE_RELEASE
void td5_ib_test_arm(int mode);
void td5_ib_test_disarm(void);
void td5_ib_test_tick(long rel_tick);
int  td5_ib_test_verdict(char *note, size_t n);
#else
static inline void td5_ib_test_arm(int mode) { (void)mode; }
static inline void td5_ib_test_disarm(void) {}
static inline void td5_ib_test_tick(long rel_tick) { (void)rel_tick; }
static inline int  td5_ib_test_verdict(char *note, size_t n) { (void)note; (void)n; return 0; }
#endif

#endif
