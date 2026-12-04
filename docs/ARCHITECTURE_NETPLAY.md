# TD5RE Netplay Architecture

> Status (2026-12-03): round F FA item 1 added the reliability layer (protocol v3, §4b). Where the
> older text below says "no retransmit" or "20 s timeout", §4b is what runs by default;
> `TD5RE_NET_RELIABLE=0` restores the v2 behaviour for A/B.

Source-port replacement for the original game's DirectPlay 4A layer (DXPlay in M2DX.dll). Implementation: `td5mod/src/td5re/td5_net.c` (+`td5_net.h`), UPnP in `td5_upnp.c`, lobby/browse UI in `td5_fe_net.c`, lockstep consumption in `td5_game.c`. The model is **input lockstep with NO correction**: only per-frame input bitmasks + the host's frame dt cross the wire; every machine runs the full simulation and must stay bit-identical. The port's wire format is **not** interoperable with original `TD5_d3d.exe` peers (`td5_fe_net.c` ~line 789 `[ARCH-DIVERGENCE: DXPTYPE]`).

## 1. Transport

Winsock2 **UDP**, two sockets (`td5_net.c`):

- **Game socket** — non-blocking, `WSAEventSelect(FD_READ|FD_CLOSE)`. Host binds `WS2_GAME_PORT` **37050** (INI `[Network] GamePort`, `main.c:768`); clients bind ephemeral (port 0). Carries all DXPTYPE traffic *and* the magic-tagged control channel (so JOIN crosses NAT via the one opened port).
- **Discovery socket** — bound to **37051** (`WS2_DISCOVERY_PORT`), `SO_BROADCAST|SO_REUSEADDR`, polled in `td5_net_tick()` (max 16 datagrams/frame). Session *listing* only.

All discovery/control datagrams start with magic `0x54443552` ("TD5R"). `ws2_transport_recv` checks dword 0 against the magic **before** DXPTYPE dispatch and routes those to `ws2_handle_game_control`.

Two modes (`td5_net_set_mode`): `TD5_NET_MODE_LAN` (0) and `TD5_NET_MODE_DIRECT` (1).

- **LAN discovery** (`ws2_transport_enum`): non-blocking incremental browser — ~2 s window, re-broadcasts `QUERY` to 255.255.255.255:37051 + loopback every 250 ms, zero-timeout `select` drain, dedup by host addr+game_port, sealed sessions skipped, max 50 (`MAX_ENUM_SESSIONS`). Hosts answer `QUERY` with `ANNOUNCE` and additionally beacon `ANNOUNCE` (broadcast) every 1000 ms while LAN-mode + unsealed (`td5_net_tick`).
- **Direct IP** (`td5_net_join_direct`): resolves `ip[:port]` (inet_addr, getaddrinfo fallback), no enumeration.
- **UPnP** (`td5_upnp.c`, host + Direct mode + `[Network] EnableUPnP` only): SSDP M-SEARCH 239.255.255.250:1900 → device-description HTTP GET → SOAP `AddPortMapping`/`GetSpecificPortMappingEntry` (verify) on the WANIP/WANPPPConnection control URL. Short timeouts (SSDP 2 s, TCP 3 s), best-effort, status in `td5_net_get_upnp_status()` (`TD5_NET_UPNP_*`); mapping deleted in `td5_net_shutdown`. Entirely outside the determinism path.

**Threading** (mirrors original `DirectPlayWorkerThreadProc @0x1000c3e0`): one worker thread waits on {receive WSAEVENT, stop}; drains the socket and dispatches by type via `s_handlers[13]`. Non-frame messages are pushed to a 16-entry lock-free SPSC ring (`RingEntry` = 0x244 bytes: 4B type + 4B size + 0x23C payload; **oldest entry silently overwritten when full**); the game thread pops via `td5_net_receive`. Four Win32 events: receive, stop, `frame_ack` (auto-reset), `sync` (manual-reset).

## 2. Packet protocol (DXPTYPE 0–12)

First uint32 of every non-magic datagram is the type (`TD5_NetMsgType`, `td5_types.h:292`). Handlers in `td5_net.c` `s_handlers[]`.

| Type | Name | Payload (on wire) | Sent when / by |
|---|---|---|---|
| 0 | DXPFRAME | 0x80 B `TD5_NetFrame`: type, `control_bits[6]`, `frame_delta_time` (float), `sync_sequence`, 92 B reserved | Client→host: own slot's input, once per render frame. Host→all: merged frame. |
| 1 | DXPDATA | `[type][u32 payload_size][payload]` | Broadcast; carries frontend lobby opcodes (payload byte 0): 0x12 LOBBY_KICK, 0x13 LOBBY_REQUEST_CONFIG, 0x15 LOBBY_SETTINGS (0x80 B) — legacy path, see §3. |
| 2 | DXPCHAT | `[type][NUL-terminated text]` | Lobby chat submit (`Screen_NetworkLobby` state 4). |
| 3 | DXPDATA_TARGETED | same as DXPDATA | Queued under a distinct ring type. |
| 4 | DXPSTART | 4 B + `TD5_NetRaceConfig` (S31: rng_seed, track, direction, laps, per-slot car/paint) | Host→each client at race launch (lobby state 0x10); both sides archive the config (`td5_net_get_race_config`). Client auto-replies ONE type 6. |
| 5 | DXPACK_REQUEST | 4 B | Host→client; client auto-replies type 6. |
| 6 | DXPACK_REPLY | 4 B | Client→host. When `s_pending_ack_count` hits 0 the host broadcasts type 7, sets `s_active=1`, `sync_sequence=0`. |
| 7 | DXPSTART_CONFIRM | 4 B | Host→all; client sets `s_active=1`, seq=0 → lockstep live. |
| 8 | DXPROSTER | 0x34 B `TD5_NetRoster`: type, `player_ids[6]`, `active_flags[6]`, `host_id` | Host→all on join/leave. A client whose id == `host_id` promotes itself (host migration). |
| 9 | DXPDISCONNECT | 4 B | Sets `s_connection_lost`. |
| 10 | DXPRESYNCREQ | 4 B | Host→clients, resync barrier phase 1. |
| 11 | DXPRESYNC | 4 B | Client→host, phase 2. |
| 12 | DXPRESYNCACK | 4 B | Host→clients, phase 3; both sides reset `sync_sequence=0`. |
| 13 | DXPHEARTBEAT | 16 B: type, round, wait_mask, 0 | v3. Worker thread, every 250 ms while lockstep is active: client→host, host→every live client (wait_mask = slots the host still lacks input from). |

v3 `TD5_NetFrame`: `sync_sequence` is the ROUND in both directions; `dropped_mask` (host→all) and
`flags` (`TD5_NETFRAME_F_RESEND`) take 8 of the 92 reserved bytes (still 128 B).
`DiscoveryMsg.sim_knob_hash` is appended after `proto_version` (JOIN_NAK reason 5 on a mismatch).

**Magic control channel** (`DiscoveryMsg`/`PingMsg`/`RosterInfoMsg`, `#pragma pack(1)`): QUERY(1), ANNOUNCE(2: session name, player/max counts, game_type, sealed, game_port, has_password), JOIN_REQ(3: player name in the `session_name` field + password), JOIN_ACK(4: assigned_slot, assigned_id), JOIN_NAK(5: reason 1=full 2=password), PING(6)/PONG(7: token = host send-time ms; RTT clamped 5000), ROSTER_INFO(8: per-slot active/latency/name[32] + host_slot), CAR_INFO(9, S31: client-to-host slot/car/paint announce, re-sent on every lobby entry incl. the CHANGE CAR return). Host sends PING + ROSTER_INFO every 1000 ms **in the lobby only** (`td5_net_tick`, gated `!s_active`).

## 3. Session model

- **Host**: `td5_net_create_session_ex(name, player, max, port, upnp)` (`td5_net_create_session` = LAN wrapper, default port, no UPnP). Host is slot 0, id 1. `SessionInfo.seed` is set but never transmitted (see §4 caveat).
- **Join**: `td5_net_join_session(idx,…)` (LAN) / `td5_net_join_direct(ip,port,…)` → `net_begin_client_join`: `s_local_slot=-1`, send JOIN_REQ; `td5_net_tick` retries every 500 ms, **12 attempts (~6 s)** then `connection_lost`. JOIN_ACK assigns slot/id and pins the host's game address.
- **Accept** (`ws2_accept_join`, host): idempotent for retried REQs; password gate (`s_host_password`, set via `td5_net_set_session_limits(max 2–6, pw)`) then capacity gate → NAK; new joiner gets lowest free slot 1..5, id = slot+1, `s_sync_generation++`, then `broadcast_roster()` + ROSTER_INFO.
- **Sealing** (`td5_net_seal_session`): sealed host NAKs joins, stops beaconing, browsers skip it. The lobby unseals on entry.
- **Lobby** (`Screen_NetworkLobby` [11], `td5_fe_net.c:808`): buttons START / CHANGE CAR / SELECT TRACK (returns via `s_flow_context==4`) / EXIT / OPTIONS (host: max-players + password modal). Roster mirrored each frame from `td5_net_is_slot_active`. Host START with ≥2 players: state 5 → **0x10** (8-tick countdown, `td5_net_send(DXPSTART)`) → **0x11** (wait `td5_net_is_active()`) → launch. Clients auto-launch when `td5_net_is_active()` flips (worker thread completed the 4→6→7 rendezvous). Solo-host START deliberately launches a plain single-player race (`network_active` stays 0).
- **Race-config replication (S31, 2026-06-10)**: the host builds a `TD5_NetRaceConfig` at state 0x10 (seed, `s_selected_track`, direction, per-slot cars from the CAR_INFO announcements) and broadcasts it in the DXPSTART payload. Clients adopt track/direction before running their schedule; the schedule fills net-player slots from the config and re-seeds the CRT with the shared seed so the rand()-driven AI fill picks identical cars everywhere. The legacy DXPDATA config-push states 0xC-0xF remain vestigial. `Screen_SessionLocked` [29] shows on `s_kicked_flag`, which the kicked client sets itself when a LOBBY_KICK for its own slot arrives (see Kick in §5).
- **Launch wiring**: `s_launching_net_race` → `g_td5.network_active` (`td5_frontend.c:2684`); each net player occupies a racer slot 0..N−1 (currently rendered as N split viewports — documented follow-up, `td5_frontend.c:2625`). `network_active` forces drag-race mode, 4 laps, traffic/encounters/wanted OFF (`td5_game.c:1402`), skips traffic asset load (:1924), replaces AI rubber-banding with flat 0x100 throttle/steer bias (`td5_ai.c:1467`), and routes participant checks to `td5_net_is_slot_active` (`td5_game.c:6125`).

## 4. In-race lockstep

Once per **render frame** (not per 30 Hz tick), `td5_game_run_race_frame` calls `td5_game_net_sync_frame` (`td5_game.c:3338`) when `g_td5.network_active && td5_net_is_active()`:

1. Poll local input once; place its control bits at the local net slot.
2. `td5_net_handle_host_frame` (orig `HandlePadHost @0x1000b680`): host stores its bits, waits on `frame_ack` (20 s) until every active remote slot's DXPFRAME arrived, merges `control_bits[6]`, broadcasts DXPFRAME with its `frame_delta_time` + `sync_sequence`, seq++. `td5_net_handle_client_frame` (orig `@0x1000b8b0`): send own frame to host, wait for the broadcast (20 s), adopt merged bits + host dt. A `sync_sequence` mismatch only logs a warning — **no correction of any kind**.
3. The client corrects this frame's `sim_time_accumulator` by (host dt − local dt) so all machines execute the **same number of fixed 30 Hz sim ticks**.
4. Merged bits are written into all 6 slots (`td5_input_set_control_bits`) and the per-substep input poll is skipped (`net_lockstep`, `td5_game.c:3631`) — every substep this frame uses identical bits on every machine.

**Determinism is the whole protocol.** Since no game state is replicated, any divergence is permanent. `td5_msvc_rand.c` (DO NOT remove) overrides mingw's `rand()/srand()` with the MSVC 6.0 CRT LCG (`x*0x343FD+0x269EC3`, `>>16 & 0x7FFF`) — a different `rand()` stream changes AI cardef picks and cascades into physics. Any physics/AI change on a net-active path must be per-tick deterministic: no wall-clock reads, no frame-rate dependence, no order-dependent parallel reductions (this is why the multithreading work deferred parallel physics).

**RNG seed (S31, 2026-06-10): exchanged.** The host's `TD5_NetRaceConfig.rng_seed` rides the DXPSTART payload; InitRace step 0 seeds from it on every machine (takes precedence over the trace fixed seed), and the race schedule re-seeds before the AI car fill. Verified by a 2-instance loopback run: 600 sim ticks, pose/motion/track/progress CSVs byte-identical across host and client.

**Resync barrier** (generation-counted 3-phase, types 10→11→12): `s_sync_generation` increments on topology events (join accept, RESYNCREQ received). `run_resync_barrier_host` loops: send REQ to each client, wait `sync` event for all RESYNCs, send RESYNCACK to each, decrement generation; client mirror in `run_resync_barrier_client`; both reset `sync_sequence=0`. The frame handlers run the barrier before and re-check after their waits. Host migration: a client promoted via DXPROSTER switches to the host barrier/frame path mid-call.

## 4b. Reliability layer (protocol v3, round F FA, default on)

One round is ever in flight (input R+1 is sampled only after merged frame R arrived), so the repair is
retransmission, not redundancy. Code: SECTION "LOCKSTEP RELIABILITY" in `td5_net.c`.

- **Round numbers.** The host takes a client input only for the round it collects; an input for an
  older round means the client missed that broadcast, and the host re-sends it from a 64-round history
  (unicast). A client takes only the broadcast for the round it expects; older copies are duplicates,
  newer ones are never adopted. Round completion on the client is read from state, not from the
  auto-reset event.
- **Client re-send.** While waiting for broadcast R the client re-sends its input R every RTO:
  `srtt + 4*rttvar` of rounds that needed no re-send (Karn), floor `TD5RE_NET_RESEND_MS` (25), cap
  500 ms. One timer repairs both directions.
- **Start handshake.** The host re-sends DXPSTART every 250 ms to clients that have not ACKed; ACKs
  are a per-slot set (duplicates ignored); a client re-sends ACK_REPLY until START_CONFIRM; an ACK
  after the start gets CONFIRM again; a CONFIRM after the start is ignored (it used to reset a running
  client's round to 0). The generation-counted resync barrier is disabled while a reliable race runs.
- **Liveness and drops.** Any datagram (heartbeats included, so a peer loading its level is alive)
  stamps the sender. Host: a client silent for `TD5RE_NET_DROP_MS` (10000), or one that sends
  DXPDISCONNECT mid-race, is dropped as a lockstep event: its bits are 0 from the round the host
  decides, on every peer (`dropped_mask` in the merged frame), the host sends it DXPDISCONNECT and
  stops sending to it, and removes it from the roster only after the race (the roster is sim state).
  Client: host silent for `TD5RE_NET_DROP_MS` → connection lost → the quit-to-menu fade.
- **UI.** A round waiting longer than `TD5RE_NET_WAIT_SHOW_MS` (1000) shows WAITING FOR <name>
  (`td5_hud_draw_net_wait_overlay`); ESC then leaves the race. A dropped slot shows "<name> LEFT THE
  RACE" for 5 s.
- **Sim-knob handshake.** JOIN_REQ carries a hash of the `TD5RE_*` environment as launched (snapshot
  before `main`, so variables the game writes from menus do not count), minus local-only knobs
  (`net_knob_is_local_only`). Mismatch → JOIN_NAK(5) "DIFFERENT TEST SETTINGS".
- **Mods handshake (v4).** JOIN_REQ also carries `td5_mods_sim_hash()` (0 = no race-affecting mod;
  cosmetic files do not count). Mismatch → JOIN_NAK(6) with the host's `td5_mods_sim_summary()` in
  `session_name`; the client shows "DIFFERENT MODS (HOST: id@version,...)".
- **WSAECONNRESET.** The game socket has SIO_UDP_CONNRESET off and 10054 is ignored: Windows used to
  report an ICMP port-unreachable (a peer that quit) as a receive error, which ended the race for
  everyone. Liveness decides who is gone.
- **Pause-menu race actions (v7).** RESTART (host only, with a new seed), BACK TO LOBBY / QUIT TO
  MENU and END RACE ride `TD5_NetFrame.action`: the requester's input carries it (holding the pause)
  until the host stamps it into a merged round; every peer applies it on that round
  (`net_apply_round_action`). The old one-shot DXPDATA 0x19/0x17/0x1A remain for
  `TD5RE_NET_RELIABLE=0` only.
- **Stats.** `[NETSTAT]` in engine.log at lockstep end: rounds, re-sends, duplicates, stale replies,
  worst / mean round wait (round 0 apart: it is the level-load wait), RTO.
- **Harness.** `verify/net_loopback.py` (host + N clients on 127.0.0.1, per-peer exe folders, an
  impairing UDP relay per client, `TD5RE_NET_TEST_INPUT=1` scripted input by round, tick-hash compare
  between peers and against the clean run).

## 5. Failure modes

- **Lockstep timeout**: `SYNC_TIMEOUT_MS` = 20 000 ms on every barrier/frame wait → handler returns 0 → `td5_game_net_sync_frame` sets `TD5_INPUT_ESCAPE` on the local slot → race exits via the normal quit/fade path.
- **No reliability layer**: raw UDP, no retransmit of DXPTYPE messages. A lost DXPFRAME stalls the peer until the 20 s timeout. Lost START/CONFIRM is partially covered by the JOIN_REQ retry (join only), not at race start.
- **`s_connection_lost` setters**: DXPDISCONNECT, `FD_CLOSE`, `WSAECONNRESET`, barrier with zero remote players, RESYNCREQ send with no clients, JOIN_REQ retry exhaustion. Read via `td5_net_is_connection_lost()`; the Direct-connect UI additionally has its own 8 s join wait + password re-prompt (`Screen_DirectConnect` states 5/7/8).
- **Fixed (S31)**: the historical double-ACK_REPLY on DXPSTART is gone (single reply). Two lockstep deadlock races also fixed: the client now ARMS its frame-ack wait *before* sending (a low-latency broadcast could land before a post-send ResetEvent and be thrown away), and the host wipes `s_player_sync_received[]` *before* broadcasting (a fast client's next frame could beat a post-broadcast wipe and be erased). Either race stalled both sides to the 20 s timeout - reproduced and fixed via the loopback harness.
- **Kick**: the host's network lobby has a KICK button per remote row (`Screen_NetworkLobby` buttons 5..9, `s_kick_button_slot`); pressing one broadcasts LOBBY_KICK, DXPDATA `[0x12][target slot]` (8 bytes, `td5_fe_net.c` ~:1851). The host also sends it to every non-ready participant when it seals the session for the race (~:1989). Every client drains its lobby messages each frame (~:1644) and sets `s_kicked_flag` only when the target slot is its own `td5_net_local_slot()`; the flag tears the session down (`frontend_net_destroy`) and shows `Screen_SessionLocked` [29] (checked at ~:1472, ~:1657, ~:1866, ~:1927). Like every DXPDATA message it is raw UDP with no retransmit: a lost kick leaves the client in the lobby until the host seals or quits.

## 6. Key entry points

| Entry point | File:line | Role |
|---|---|---|
| `td5_net_init` / `td5_net_shutdown` | td5_net.c:2036 / :2138 | Events + worker + WS2 transport up/down; UPnP unmap on shutdown |
| `td5_net_tick` | td5_net.c:2176 (called td5_game.c:853, every game tick) | Discovery poll, ANNOUNCE beacon, JOIN_REQ retry, lobby PING/ROSTER_INFO |
| `td5_net_create_session_ex` / `td5_net_join_session` / `td5_net_join_direct` | td5_net.c:2388 / :2471 / :2506 | Host / LAN join / direct join |
| `td5_net_handle_host_frame` / `_client_frame` | td5_net.c:2684 / :2794 | Per-frame lockstep barrier |
| `td5_game_net_sync_frame` | td5_game.c:3338 | Game-side lockstep driver (engaged td5_game.c:3489) |
| `worker_thread_proc` / `handle_app_message` | td5_net.c:437 / :502 | Receive thread + DXPTYPE dispatch |
| `ws2_handle_game_control` / `ws2_accept_join` | td5_net.c:1706 / :1571 | Magic control channel; join accept/NAK |
| `td5_net_send` / `td5_net_receive` | td5_net.c:2949 / :3089 | Typed send (per-type routing) / ring pop |
| `Screen_NetworkLobby` / `Screen_DirectConnect` / `Screen_SessionPicker` | td5_fe_net.c:808 / :481 / :650 | Lobby FSM / direct host-join UI / LAN browser |
| `td5_upnp_map_port` / `td5_upnp_verify_port` / `td5_upnp_unmap_port` | td5_upnp.c:529 / :562 / :618 | Router port mapping |
| `rand` / `srand` override | td5_msvc_rand.c:30 | MSVC CRT LCG — lockstep/replay determinism keystone |

Dev harness: `TD5RE_NET_SELFTEST=host|join` (+`_IP`/`_PW`/`_MAX`) runs the Direct-IP join handshake headlessly (`main.c:515`, dev builds); `TD5RE_NET_LOBBY=1` boots a host lobby via `--StartScreen=11`, `TD5RE_NET_LOBBY=join` boots a client that joins 127.0.0.1, and `TD5RE_NET_AUTOSTART=1` makes the host fire START once a client joins (`td5_fe_net.c`) - together these run a full 2-instance loopback race headlessly. Logs under tag `net` -> `log/engine.log`.
