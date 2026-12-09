/**
 * td5_ai_line.h -- SMART racing line (PORT-ONLY, round Z ZC)
 *
 * A per-race lateral racing line over the primary ring plus a corner-speed plan
 * derived from that line's radius, used by the SMART opponent AI (td5_ai.c):
 *
 *   - LINE: per ring span, a lateral fraction t in [0,1] across the route rails
 *     (0 = left rail, 1 = right rail; the same frame as SMART's lane u). It
 *     minimises path curvature: an elastic band relaxed between per-span bounds
 *     (a margin off each rail, or the TD6 drivable band), out-in-out through
 *     every corner. The tightest corners blend back toward the route line.
 *   - SPEED: the corner speed the line allows, v = VREF * sqrt(R / RREF) with R
 *     the radius of the line (track units, three-point circle) and VREF the
 *     authored full speed (1024 units/tick: route byte 255), then a backward
 *     braking pass, so the value at a span is the fastest speed from which the
 *     car can still brake down to every corner ahead.
 *
 * Moved here from the retired DRIVER model (td5_ai_driver.c C2+C3, 2026-08-19)
 * and reworked. Built once per race at AI init from track geometry only:
 * deterministic, no wall clock, no RNG, rebuilt (or cleared) every race.
 *
 * Knob TD5RE_AI_SMART_LINE (see td5_ai_line.c for the default and the rest).
 */
#ifndef TD5_AI_LINE_H
#define TD5_AI_LINE_H

/* Build the line for this race. ring = primary ring span count, circuit = 1
 * when the ring wraps. lo/hi = optional per-span lateral bounds (fractions,
 * NULL = the default rail margin). ref = optional per-span reference u the
 * tightest corners blend back to (NULL = road centre). auth = optional per-span
 * authored coast-gate speed of that reference line (units/tick, route byte 2 scaled
 * to 0x400; NULL = none), see TD5RE_AI_SMART_LINE_AUTH_ACCEL in td5_ai_line.c.
 * Clears any previous table. */
void   td5_ai_line_build(int ring, int circuit, const float *lo, const float *hi,
                         const float *ref, const float *auth);
/* Drop the table (CLASSIC races, line off). */
void   td5_ai_line_clear(void);

/* Knob: the line is wanted this race (TD5RE_AI_SMART_LINE, and the track is on
 * the measured track list / TD5RE_AI_SMART_LINE_TRACKS, and not on
 * TD5RE_AI_SMART_LINE_EXCLUDE). Read at race init only. */
int    td5_ai_line_wanted(int track_index, int reverse, int td6_level);
/* A table is built and valid for this race. */
int    td5_ai_line_active(void);
/* Speed mode (TD5RE_AI_SMART_LINE_SPEED): 0 = extra cap on top of SMART's own
 * corner slow-in (default), 1 = the line speed replaces the authored coast gate
 * and the slow-in (and still caps), 2 = no speed effect. */
int    td5_ai_line_speed_mode(void);
/* SMART aims at the line (TD5RE_AI_SMART_LINE_AIM, default 1) and a table exists. */
int    td5_ai_line_aim_on(void);
/* Line lateral fraction at a ring span (wrapped), or -1 when inactive. */
double td5_ai_line_u(int span);
/* Planned speed (units/tick, along the track) at a ring span, or -1. */
double td5_ai_line_speed(int span);
/* Line weight at a ring span: 0 at a road discontinuity (lane count / width
 * jump: fork, merge, TD6 gate), ramping to 1 over TD5RE_AI_SMART_LINE_PAD spans.
 * SMART blends its own authored line back in by (1 - weight). 0 when inactive. */
double td5_ai_line_weight(int span);
/* Raw line radius (track units) at a ring span, or -1. */
double td5_ai_line_radius(int span);
/* Per-slot skill scale on the planned speed. */
double td5_ai_line_skill_scale(float skill);

/* DEV stats (compiled out of RELEASE; read-only, never touch sim state):
 * per-slot finish tick, stall and spin episodes, for the round Z ZC evidence
 * table (verify/zc_smart_line.py). Tick once per AI racer per sim tick. */
void   td5_ai_line_stats_reset(void);
void   td5_ai_line_stats_tick(int slot);
void   td5_ai_line_stats_report(const char *why);
/* Selftest: force the stats on (before the race), then read one slot back:
 * returns 1 when it finished; fin_tick / stalls / spins may be NULL. */
void   td5_ai_line_stats_force(int on);
int    td5_ai_line_stats_get(int slot, int *fin_tick, int *stalls, int *spins);

/* [round I ID item 1] CREST SPEED LIMIT (PORT-ONLY). A table over EVERY span (ring and corridors) of the speed a
 * car may carry so that a jump off a crest lands and settles before the next hazard (a lane that ends, a fork's
 * nose, a corridor's end, a road that narrows, a bend). Built from the strip's own geometry and the race's gravity;
 * see td5_ai_line.c. td5_ai_crest_speed: u/t allowed at the raw span, < 0 = no table / no limit there. */
void   td5_ai_crest_build(int gravity_fp8, int verbose);
void   td5_ai_crest_clear(void);
double td5_ai_crest_speed(int span_raw);

#endif /* TD5_AI_LINE_H */
