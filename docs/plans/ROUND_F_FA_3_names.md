# Round F FA feature 3: names and colours over the network

TD5RE-only.

## Goal
Each player's nickname ([Network] Nickname) and car colour reach every peer and show in the lobby,
on an in-race positions list and on the results, identically on every machine.

## What existed (master 3a45860d)
- Names: the host learns each joiner's name from JOIN_REQ; clients get the roster names only from
  the 1 Hz lobby ROSTER_INFO (no retry). Results already read those (`frontend_human_display_name`).
- Colours: each client's TD6 colour reaches the HOST (CAR_INFO) and every peer in the race config
  (cars render painted), but the lobby swatch was a fixed per-slot colour ("net play does not
  replicate identity colours").
- HUD: name plates / pane frames / standings exist for LOCAL split-screen only (identities set by
  `td5_fe_mp_setup.c`); a net race (one pane) had no positions list and no identities.
- Found while testing: on a fresh td5re.ini (every new install, every harness peer) the RT options
  migration saved the options halfway through loading the INI, zeroing every later option including
  both paint colours (black cars). Fixed separately (commit 341da20a).

## Design (protocol 6)
- `TD5_NetRaceConfig.names[6][32]` (488 -> 680 bytes; datagram limit 1024): the host's roster
  names, frozen for the race, in the reliable DXPSTART. `td5_net_get_race_slot_name` reads that copy,
  falling back to the roster.
- `RosterInfoMsg.td6_color[6]`: every player's CAR_INFO colour reaches every lobby.
- `td5_net_get_slot_display_rgb`: the chosen colour, else a fixed per-slot colour.
- InitRace (net): HUD identities (name + colour) for every roster slot, logged as `NET NAMES`.
- `td5_hud_draw_net_standings`: compact positions list at the right edge of the single pane, live
  race order, names in car colours, AI as CAR n (`TD5RE_NET_STANDINGS`, default 1).
- Lobby swatch: the player's car colour.

## Authentication
Names ride DXPSTART (token envelope, dialled host only, re-sent until ACKed); colours ride
ROSTER_INFO (accepted only from the dialled host, round X rule) and CAR_INFO (accepted only from
the slot's own peer, round X rule).

## Tests
Harness peers get `Nickname=Peer<i>` and distinct `TD6PaintColor`; every race row checks that all
peers log the same NET NAMES (names + colours) and that the host's list names every player.
Framedumps of the positions list and the results (`ffa-cc-results-2p`).

## Out of scope
Name plates over other cars in a net race (the split-screen plates are gated to >= 2 panes), AI
driver names, the lobby showing the paint pattern.
