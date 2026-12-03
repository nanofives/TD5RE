# Round F FA feature 2: COP CHASE over the network

TD5RE-only (the original has no MP cop chase; the arrest path it does have, 0x0043D690, is untouched).

## Goal
INFECT, host-picked COP / SUSPECT roles and the COPS / SUSPECTS results work in a network race, with
every decision made inside the lockstep sim so every peer sees the same thing.

## What existed (master a628cde9), measured, not assumed
- Net cop chase was already armed (`td5_game.c` net branch of InitRace): wanted mode on, mode_config
  (INFECT, win condition, head start, suspect speed) replicated in DXPSTART. But `cop_random` was
  forced to 1: roles could not be picked over the net (MODE CONFIG OK went straight to the lobby,
  `td5_fe_race.c` ~:5350).
- Random cop and INFECT took "humans" as net slots 0..np-1 (wrong once a slot leaves a hole).
- INFECT conversions ran once per RENDERED FRAME (td5_game.c frame_check_completion) unless
  TD5RE_RACE_END_PER_TICK=1; the arrest itself is a sim-tick event.
- The results summary returned at once in any net session (`if (s_network_active) return;`), so the
  COPS / SUSPECTS table never drew online, although the net-name code below it existed.
- Net race completion counted only slot 0 as human (`num_human_players` is forced to 1 in a net
  race): every net race ended when the HOST finished, or (cop chase) was arrested.

## Design
- Roles: MODE CONFIG (net) with RANDOM COP off opens COP CHASE - ROLES in a net branch: the host
  sets COP / SUSPECT per connected player (net slot + name). The mask rides `mode_config` in DXPSTART
  (no new message). InitRace keeps it when it names >= 1 cop and >= 1 suspect of the race roster,
  else falls back to the random cop. Decision: the HOST picks (players do not pick their own role:
  that would need a lobby message round; question for Mariano).
- Random cop / INFECT human test: the race roster (`td5_net_is_slot_active`, from DXPSTART).
- INFECT: conversion at the head of a sim tick (`TD5RE_INFECT_PER_TICK`, default 1).
- Results: the summary table renders for a net cop chase (`TD5RE_NET_CHASE_RESULTS`, default 1).
- Race end: the humans of a net race are the roster; a slot dropped from the lockstep counts as done
  (`TD5RE_NET_ALL_HUMANS_FINISH`, default 1).
- Dev test affordances: host-only `TD5RE_NET_FORCE_MODE/_COP_MASK/_COP_WIN/_INFECT` (compose the
  replicated config), all-peer `TD5RE_TEST_ARREST="tick:slot,..."` (arrest through the real ram path).

## Authentication
No new message type: roles, INFECT and results all come from DXPSTART (re-sent, ACKed, token
envelope, accepted only from the dialled host) and from the lockstep sim.

## Tests (verify/net_loopback.py)
`ffa-cc-random-2p/4p`, `ffa-cc-roles-4p` (cops 0x6, both suspects arrested, race ends),
`ffa-cc-infect-4p` and `-burst20-4p` (3 arrests -> 3 conversions -> cops win), `ffa-cc-results-2p`
(framedumps of the table on host and client). Every row: the cop chase log lines (roles, arrests,
conversions, per-slot results) must be identical on every peer, plus the tick hashes.

## Out of scope
Player names (feature 3: both test peers read the same default name), AI cops over the net,
a lobby display of the picked roles.
