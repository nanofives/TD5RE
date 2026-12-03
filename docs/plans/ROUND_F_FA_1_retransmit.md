# Round F FA feature 1: lockstep retransmit, peer liveness, sim-knob handshake

TD5RE-only (netplay has no original counterpart: the original used DirectPlay's reliable channel).

## Goal
One or several dropped, duplicated, delayed or reordered UDP datagrams must never stall or desync a
network race. A peer that is really gone is detected, named on screen, and dropped (client) or ends
the race (host). Peers with different sim-affecting `TD5RE_*` knobs cannot join each other.

## What exists today (master 485b8f04)
- Star lockstep, one round per 30 Hz sim tick (`TD5RE_NET_RENDER_DECOUPLE`, default on):
  `td5_net_host_frame_nb` / `td5_net_client_frame_nb` (td5_net.c:3506 / :3552), driven by
  `td5_game_net_try_sync` (td5_game.c:6901). Legacy blocking path: `td5_net_handle_*_frame`
  (td5_net.c:3275 / :3405).
- Client sends `TD5_NetFrame` (td5_types.h:1053) with its bits, no round number (`sync_sequence`=0).
  Host stores whatever arrives as "this round" (`handle_frame`, td5_net.c:632). Client adopts any
  broadcast, a sequence mismatch only logs.
- No retransmit. Decoupled path: a lost datagram stalls BOTH sides FOREVER (the nb functions have no
  timeout; render keeps running, sim frozen, ESC unreachable because the pause logic sits after the
  `nb <= 0` break, td5_game.c:7681). Blocking path: 20 s timeout then quit to menu.
- Duplicates can DESYNC today: a duplicated client input for round N that lands after broadcast N is
  taken by the host as round N+1's input; if broadcast N was lost, the client then adopts broadcast
  N+1 as N.
- Host mid-race DXPDISCONNECT clears `s_roster[slot].active` on the host at once and pushes
  ROSTER_INFO, so the roster (read by `td5_game_is_local_participant`, td5_game.c:12388) changes at an
  arbitrary tick, differently per peer.

## Design (protocol v3)
1. **Round numbers.** `TD5_NetFrame.sync_sequence` = the round the frame is for, both directions.
   Host accepts a client input only for the round it is collecting; an input for an OLDER round means
   that client missed that broadcast, so the host re-sends it from a 64-round history ring (unicast).
   Client accepts only the broadcast for the round it expects; older = duplicate, dropped.
2. **Client-driven resend.** While a client waits for broadcast R it re-sends its input for R every
   RTO = srtt + 4*rttvar of rounds that needed no re-send (Karn), floor `TD5RE_NET_RESEND_MS`
   (default 25 ms), cap 500 ms. That one timer repairs both directions: a lost
   input is re-sent, a lost broadcast is re-sent by the host when the stale input arrives.
   Redundancy (last K inputs per datagram) adds nothing here: only one round is ever in flight, the
   input for R+1 does not exist before broadcast R arrives. Input delay (pipelining) is out of scope.
3. **Liveness.** The worker thread sends a `DXPHEARTBEAT` (new type 13, token-enveloped like every
   DXPTYPE) every 250 ms while lockstep is active, so a peer that is still loading the level counts as
   alive. Host heartbeat carries `wait_mask` (slots the host still lacks input from).
4. **Stall UI.** After 1 s without completing a round: "WAITING FOR <name>" overlay (client names the
   slots in the host's wait_mask, or the host when the mask is empty), "ESC TO LEAVE" works.
5. **Drop.** Host: a client silent (no datagram at all) for `TD5RE_NET_DROP_MS` (default 10000) is
   dropped AS A LOCKSTEP EVENT: from round R its bits are 0 on every peer, the broadcast carries
   `dropped_mask`, the host sends it a DXPDISCONNECT and stops sending to it. Roster changes are
   deferred until lockstep ends (the roster stays frozen during a race). A mid-race DXPDISCONNECT from
   a client takes the same path. Client: host silent for `TD5RE_NET_DROP_MS` -> existing quit-to-menu.
   `TD5RE_NET_RELIABLE=0` keeps the v2 behaviour for A/B (still speaks v3 on the wire).
6. **Sim-knob handshake.** JOIN_REQ carries a hash of every `TD5RE_*` environment variable present
   AT LAUNCH (snapshot in a constructor before `main`, because the game later `_putenv`s its own
   TD5RE_ variables from menu / INI choices: render scale, geo place, auto-track sliders) except a
   local-only list (window title, control port, logs/trace/tick-hash files, framedump, RT/D3D12/graphics,
   free-cam, minimap, net harness, test-slot). Host refuses a mismatch with `JOIN_NAK(KNOBS=5)`;
   the client shows "The host runs different TD5RE_ test settings". Both sides log the hashed names.
7. **Found while testing, fixed in the same item.** (a) The generation-counted resync barrier, armed
   by lobby joins, fired on the first race round with 3+ peers and reset clients' round to 0 (a client
   that had already taken broadcast 0 could take it twice): disabled while a reliable race runs, the
   START handshake is the barrier. (b) Windows turns an ICMP port-unreachable into WSAECONNRESET on
   the next `recvfrom`: one client quitting or crashing made the host flag connection lost and end the
   race for everyone. SIO_UDP_CONNRESET is turned off and 10054 is ignored in reliable mode.
   (c) Elapsed times across threads use a signed difference (`ls_since`): an unsigned
   `now - stamp` wrapped to 4294967295 ms when the worker stamped after the game thread read `now`.
8. **Stats.** Per race: rounds, resends, duplicates, stale replies, worst and mean wait per round
   (`[NETSTAT]` log line at lockstep end), read by the harness.

## Wire / format changes
`TD5_NET_PROTO_VERSION` 2 -> 3. `TD5_NetFrame` keeps 128 bytes (new fields take reserved bytes:
`dropped_mask`, `flags`). New DXPTYPE 13 HEARTBEAT (16 B). `DiscoveryMsg` gains `sim_knob_hash`
appended last (v0..v2 peers still parse as before and get NAK(VERSION)). No save/INI format change.

## Authentication of the new messages
All new traffic is DXPTYPE: session-token envelope + source check (`ws2_transport_recv`): a client
accepts only the dialled host's address, the host only a joined peer's address, and the host maps the
sender to its slot by address (a client cannot submit or ack for another slot). JOIN_REQ's knob hash
rides the existing JOIN door (no new control type).

## What could break
Net races between this build and older builds (refused at join, by design). The decoupled and the
legacy path both change. Drop logic must never fire during a normal level load (heartbeats cover it).

## Tests (verify/net_loopback.py)
Loopback host + N clients, each from its own copy of the exe folder, Direct IP, dev autostart, a
deterministic test input (`TD5RE_NET_TEST_INPUT=1`, bits = f(round, slot)), pinned seed, tick hash.
A Python UDP relay between each client and the host drops / bursts / delays / duplicates / reorders.
Rows: `ffa-ls-clean-2p/4p`, `ffa-ls-loss5-2p/4p`, `ffa-ls-burst20-2p/4p`, `ffa-ls-jitter100-2p/4p`,
`ffa-ls-dup-2p`, `ffa-ls-drop-3p` (one client killed: host drops it, race goes on, hashes match).
Pass = every peer's race tick hashes identical to each other AND to the clean run of the same seed.

## Out of scope
Input delay / prediction, host migration in a race, several humans per PC, internet peers,
INI-side sim settings that are not in `TD5_NetRaceConfig` (listed in the report if found).
