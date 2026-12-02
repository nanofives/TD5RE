/*
 * td5_msvc_rand.h -- the MSVC-compatible CRT rand() of td5_msvc_rand.c: state read-back and the
 * DEV draw audit (round Y YK). rand()/srand() themselves keep the <stdlib.h> declarations.
 */
#ifndef TD5_MSVC_RAND_H
#define TD5_MSVC_RAND_H

/* The current _holdrand (the whole CRT sequence position). Read-only, for the tick hash. */
unsigned int td5_rand_state(void);

/* Race phase for the DEV audit: 0 = not racing, 1 = race frame outside the sim loop,
 * 2 = inside a sim tick. No-op in RELEASE. */
void td5_rand_set_phase(int phase);

/* DEV: with TD5RE_RAND_AUDIT=1, log every caller that drew outside the sim tick or off the
 * main thread since the last dump, then clear the table. No-op otherwise. */
void td5_rand_audit_dump(const char *why);

#endif /* TD5_MSVC_RAND_H */
