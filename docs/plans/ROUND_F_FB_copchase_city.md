# Round F FB feature 3: COP CHASE in the city (TD5RE-only)

## Goal
The Cop Chase game mode (cops vs suspects, arrests, INFECT, CHASE RESULTS) on a planned city route, single
player and local split screen, built on the mode's existing rules (td5_game.c / td5_ai.c) and the city race.

## What exists today (master ac154096)
- Strip Cop Chase: `g_td5.wanted_mode_enabled` + `mp_mode_config` (mode COP_CHASE, cop_slot / cop_slot_mask /
  cop_is_ai, cop_infect_enabled, cop_win_condition). Roles: `td5_game_cop_chase_cop_slot / _is_cop / _is_suspect`
  (td5_game.c:13942-14075). Arrest = the wanted damage bar drained by cop->suspect rams, from the shared V2V hook
  (`td5_ai_wanted_cop_hit`, td5_physics_collision.c:2346). INFECT: an arrested suspect is converted at a sim tick
  (round F FA: `td5_game_process_pending_infections`, police car via `td5_asset_load_vehicle`, AI driver via the
  STRIP cop AI). End: all suspects arrested / INFECT all converted / sudden death (`mp_cop_chase_resolved`), and a
  net race ends when every player is through or out. Results: `cop_chase_capture_outcomes` -> COP / BUSTED /
  ESCAPED, CHASE RESULTS screen whenever `td5_game_is_wanted_mode()`.
- City race: `td5_roam_apply_overrides` forces wanted mode off and the MP mode to RACE (td5_roam_mode.c:574-585);
  suspects can be the roam AI racers (td5_roam_ai.c route driver); the race ends through `roam_check_completion`.
- Free-roam police (td5_roam_cops.c) is a separate ambient layer (heat, bust after 2 s close and slow).

## Design
1. **Entry.** SPRINT / CIRCUIT screen: RACE TYPE gains COP CHASE (sprint routes; a circuit route raced as one lap).
   Local split screen: the lobby's game mode COP CHASE (ROLES as today) with the GEOSPATIAL / city entry races in
   the city instead of falling back to a strip.
2. **Roles.** Single player: the player is the COP (as the stock Cop Chase), suspects = OPPONENTS AI racers (at
   least 1). Split screen: the lobby's roles (cop mask, AI cop, INFECT); AI racers fill the field as suspects; an AI
   cop is a roam AI racer in COP MODE (below).
3. **Mode switch at the city race start, not at race init.** The city race starts inside a running session, so
   `td5_game_roam_cop_chase(on)` sets `wanted_mode_enabled` + `mp_mode_config.mode` for this race and resets the
   chase state (damage bars, arrests, INFECT masks); the race end / session end switches it off. Human cops get a
   police car swapped in at that moment (the INFECT swap path).
4. **Spawn.** Suspects on the existing grid at START. Cops behind the grid: the route's START point moved back by
   the grid depth + 15 m (one lane apart for 2+ cops). HEAD START: cops are held for 3 s after GO
   (`TD5RE_ROAM_COPCHASE_HEADSTART_S`).
5. **Play area.** The route corridor: the race barriers stay up for everyone. No traffic or ambient police by
   default (the race's TRAFFIC row still works; COPS row is ignored: the chase's cops are the cops).
6. **Arrest.** The mode's own rule: rams drain the suspect's bar (`td5_ai_wanted_cop_hit`); a busted AI suspect
   stops where it is; with INFECT it becomes a cop (AI: COP MODE; human: keeps driving, police car).
7. **Escape.** A suspect ESCAPES at the FINISH, or (as the free-roam police lose you) when it stays more than
   320 m from every cop for 6 s (`TD5RE_ROAM_COPCHASE_ESCAPE_M`, 0 = finish only). Time cap 5 min: who is still free
   escapes (`TD5RE_ROAM_COPCHASE_MAX_S`).
8. **End + results.** The race ends when no suspect is left free (busted, escaped or infected), through the city
   race's normal end (`roam_check_completion`), with wanted mode still on so the CHASE RESULTS table shows COP /
   BUSTED / ESCAPED (escaped-by-distance counts as ESCAPED).
9. **AI COP MODE** (td5_roam_ai.c): the route driver at full pace, no rubber band, no yielding to suspects; it aims
   at the nearest free suspect ahead along the route (within 120 m), directly at it under 25 m (a ram).

## Knobs
`TD5RE_ROAM_COPCHASE` (default 1; 0 = no city cop chase: the old strip fallback / no RACE TYPE value),
plus the three numbers above.

## What could break
The city race end (a cop never "finishes"), the strip cop chase (untouched: everything new is behind roam),
wanted-mode HUD pieces that read spans (checked by frames), INFECT over the net (not in roam: no netplay there).

## Test rows
`f-fb-cc-solo` (player cop, scripted ram of the first suspect, the rest escape: BUSTED 1 / ESCAPED n-1, CHASE
RESULTS), `f-fb-cc-ai` (AI cop vs AI suspects, a test human suspect: arrests by COP MODE), `f-fb-cc-infect`
(split screen, INFECT: an arrested AI suspect turns cop), `f-fb-cc-escape` (distance escape). 3 runs each.

## Out of scope
Netplay in the city; ambient roam police joining a chase; road blocks; a cop chase on a closed circuit with laps.
