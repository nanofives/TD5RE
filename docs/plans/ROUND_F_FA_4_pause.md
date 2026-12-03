# Round F FA feature 4: pause and resume over the network

TD5RE-only.

## Goal
A pause holds every machine at the same tick; the resume runs a short countdown in sync; defined
behaviour for who may pause and for a pausing player who disconnects.

## What existed (master 2849026c)
- [S31] PAUSE SYNC: a player with the pause menu open sets TD5_INPUT_NET_PAUSE in their lockstep
  input; the merged bit (identical on every peer) freezes the sim from the same round
  (`td5_game.c` sim loop, `s_net_pause_round`); remote peers show PAUSED BY <name>.
- Resume was immediate. The 3-2-1 resume countdown existed for local split-screen only
  (`arm_resume_cd ... && !g_td5.network_active`).
- Any player could pause; nothing defined a disconnect while paused.

## Design
- `net_pause_update` (both lockstep paths): derives the pause from the merged bits, logs
  `NET PAUSE: on/off at sim tick N`, and when the pause ends arms the existing 3-2-1
  (TD5_RESUME_COUNTDOWN_TICKS, one lockstep round per tick) on every peer at the same round.
  A pause during the 3-2-1 cancels it; it restarts when that pause ends. `TD5RE_NET_RESUME_COUNTDOWN`
  (default 1; sim-affecting, so part of the join knob hash).
- Who may pause: ANY player (default, unchanged). `TD5RE_NET_PAUSE_HOST_ONLY=1` on the host strips
  every other slot's pause bit at the host merge, so the frame every peer applies says "not paused".
  (Mariano's call: the default or a host-only rule, possibly as a lobby option.)
- Pausing player disconnects: feature 1's drop merges their input as 0 from the drop round, so the
  pause ends there for every peer, the 3-2-1 runs and the rest race on; "<name> LEFT THE RACE" shows.
  No pause time limit (a player can hold the pause; the others can still leave from their own menu).
- PAUSED BY <name> uses the race-frozen name; strings through TR with es_AR entries.

## Wire
No change (the pause is an existing input bit; the countdown is derived, not sent).

## Tests (verify/net_loopback.py, dev knob TD5RE_NET_TEST_PAUSE="slot:from:to,...")
`ffa-pause-2p` (client pauses 100 rounds), `ffa-pause-4p` and `-burst20-4p` (two overlapping
pauses; the burst run must equal the lossless one), `ffa-pause-kill-3p` (the pauser is killed while
holding the pause: dropped, pause ends, 3-2-1, the others finish), `ffa-pause-hostonly-2p` (the
client's pause is stripped: no NET PAUSE at all, race equals the clean run). Every row: identical
pause/countdown log lines and tick hashes on every peer.

## Out of scope
Making the pause-menu actions (RESTART 0x19, BACK TO LOBBY 0x17, END RACE 0x1A) lockstep events: they
are still one-shot DXPDATA (see the round report).
