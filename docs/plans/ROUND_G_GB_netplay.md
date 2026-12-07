# Round G GB: netplay rejoin, drop rules, input delay, mod check

TD5RE-only (netplay has no original counterpart). Decisions: Mariano 2026-12-06 (relayed by the
round G orchestrator). Builds on round F FA (docs/plans/ROUND_F_FA_*.md).

## Item 1: a dropped player's car, and rejoin

**AI takeover.** FA already drops a silent or leaving client as a lockstep event: from round R its
bit is in `dropped_mask` of every merged frame, identical on every peer. New: at the round whose
mask first carries the slot, every peer hands that car to the AI driver in all three slot tables
(`s_slot_state` in td5_game.c, `g_slot_state` in td5_ai.c, the physics dispatch), in
`net_apply_slot_drivers` (td5_game.c). A finished car stays finished. A RESTART after a drop
re-applies it at InitRace. Name plate `<name> (AI)`. `TD5RE_NET_DROP_AI=0` = before (no driver).

**Result of a dropped player (Mariano: DNF).** A player who dropped and is not back by the race end
is DNF: the live order and the results rank that slot behind every other racer, its summary reads
DNF, cup points are last place. A finish from before the drop stays. A player who rejoined gets
the real result. `TD5RE_NET_DROP_RESULT=1` keeps the AI's result instead.

**Rejoin.** The lockstep sim is tick-exact, so the joiner does not need a state transfer: it
REPLAYS the race. The host keeps every merged round of the race in a round store (44 bytes per
round, 262144 rounds = 2.4 h). A dropped player who joins again under the same nickname (password
checked again) gets a JOIN_ACK flagged REJOIN and the race's original DXPSTART (same seed, roster,
cars). Its game loads the same race and plays rounds 0, 1, 2 ... from the store as fast as it can
simulate (up to 25 ms of ticks per rendered frame, sound off), fed by DXPHISTREQ/DXPHIST pulls
(20 rounds per datagram, 8 datagrams per request) and the live broadcasts. While it catches up,
the AI drives its car on every peer. Within 1/3 s of live it says READY; the host picks a
takeover round T = now + `TD5RE_NET_REJOIN_LEAD` (90 rounds = 3 s: the player watches its car
with YOUR CAR IN 3, 2, 1) and, when it opens round T, clears the slot from the dropped mask. Every
peer hands the car back at that round's tick. Refused (with the reason on the join screen) after
the race-end trigger, when the car already finished, past 2.4 h, or with `TD5RE_NET_REJOIN=0`.

**Proof of sync.** Same exe + same race config + same merged inputs = same state on a tick-exact
sim; the replay goes through the same per-tick code as live play. The harness checks it on every
row: the rejoiner's per-tick hash rows (`TD5RE_TICK_HASH`) equal the host's from tick 0, the
replayed ones included, and every peer logs `NET DRIVER: slot N -> player` at the same sim tick.

## Item 2: drop timeout

`TD5RE_NET_DROP_MS` (default 10000, FA) stays the rule. The others see `WAITING FOR <name>` after
1 s and now also `DROPPED IN N S`; at the drop the AI takes the car (item 1).

## Item 3: input delay

The host picks it at every START from the worst client round trip of its lobby pings (last 4 per
client): 0 up to 23 ms (LAN unchanged), else ceil((rtt + 10) / 33.3) - 1, clamped 0..6;
`TD5RE_NET_INPUT_DELAY=0..6` on the host forces it. It rides the race config. An input sampled at
round R is for round R + D on every peer; rounds below D carry no input. Clients send every input
not yet confirmed (up to 8 rounds) in each frame, so a re-send repairs them all; the host keeps a
32-round input ring per slot; a client consumes merged rounds from the round store in order.

## Wire (protocol 7 -> 8)

`TD5_NetFrame` gains `rejoin_mask`, `in_first`, `in_count`, `in_bits[8]` (reserved bytes, still
128). `TD5_NetRaceConfig.input_delay` (680 -> 684). New DXPTYPE 14 DXPHIST and 15 DXPHISTREQ.
JOIN_ACK `game_type = "RJON"` marks a rejoin; JOIN_NAK reason 7 = cannot rejoin (sub-reason).

## Tests (verify/net_loopback.py, loopback only)

`g-gb-drop-ai-3p` (+ burst20, + noai), `g-gb-drop-dnf-3p`, `g-gb-drop-airesult-3p`,
`g-gb-rejoin-3p` (+ burst20, + delay2), `g-gb-timeout10-3p`, `g-gb-delay-auto-2p/4p`,
`g-gb-delay-forced-4p` (+ burst20), plus the FA rows as regressions. Dev knobs:
`TD5RE_NET_TEST_DROP=slot:round`, `TD5RE_NET_TEST_REJOIN_ROUND=N` (repeatable rows).

## Item 4: mods

Separate design, approved by the orchestrator with changes; see ROUND_G_GB_mods.md.

## Out of scope

Host migration, rejoin of the host, rejoin with different mods (the mods check runs first),
spectators that never had a slot.
