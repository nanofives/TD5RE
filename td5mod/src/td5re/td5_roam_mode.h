/**
 * td5_roam_mode.h -- GEO FREE ROAM: the ROAM game mode (PORT-ONLY, F2 task A).
 * See docs/plans/GEO_FREE_ROAM.md (F2 row) and GEO_FREE_ROAM_DESIGN.md 0 item 7, 2.
 *
 * ROAM is a new mode: off unless entered through the FREE ROAM button of the geo
 * selector (td5_fe_geo.c) or the dev CLI --Roam=1 --RoamSpawn=<lat>,<lon>. In roam
 * the strip is unloaded, the ring length is 0, every actor span field is -1 and the
 * roam street-piece id lives in a per-slot side table (not in the int16 fields).
 *
 * THE SHARED CONTRACT BELOW IS FROZEN for the F2-1 siblings:
 *   task A (this file)  td5_roam_mode.c    session, entry/exit, gating
 *   task B              td5_roam_physics.c fills td5_roam_resident() via td5_roam_set_resident()
 *   task C              td5_roam_render.c  reads td5_roam_active() / td5_roam_world_origin()
 * A change goes through _archive/roam/F2/IFACE_REQUESTS.txt.
 *
 * LIFE CYCLE. td5_roam_begin() ARMS the mode (frontend, or the dev CLI at boot).
 * td5_roam_active() turns 1 when the race session that follows starts
 * (td5_roam_session_start, top of td5_game_init_race_session) and stays 1 until
 * td5_roam_end(). So the car-select screens and the menus in between never see
 * an active roam. A pause-menu RESTART re-inits the session without ending it.
 */
#ifndef TD5_ROAM_MODE_H
#define TD5_ROAM_MODE_H

#include <stdint.h>
#include <stddef.h>

struct TD5_RoamResident;   /* td5_roam_locate.h */

typedef struct {
    char    place[64];         /* "la_plata_partido" */
    int32_t spawn_px, spawn_pz;/* spawn point, PLACE frame units (430/m) */
    int32_t spawn_yaw;         /* 0..4095, or -1 = along the nearest street (0 when no locator) */
    int     car_index;         /* chosen car */
} TD5_RoamSpawn;

int  td5_roam_active(void);                  /* 1 while a free-roam session runs */
void td5_roam_begin(const TD5_RoamSpawn *s); /* called by the frontend; sets up the session */
void td5_roam_end(void);

/* world origin (design 0 item 7): the spawn tile origin at session start; [F9b] moved by
 * td5_roam_rebase.c (the only caller of td5_roam_set_world_origin) as the car drives away */
void td5_roam_world_origin(int32_t *ox, int32_t *oz);    /* PLACE units; world = place - origin */
void td5_roam_set_world_origin(int32_t ox, int32_t oz);

/* resident tile set, owned by task B. NULL until B registers one. */
const struct TD5_RoamResident *td5_roam_resident(void);

/* ---- hooks beyond the frozen contract (additive, task A) ---- */
void td5_roam_set_resident(const struct TD5_RoamResident *rs);   /* B registers / clears (NULL) */
const TD5_RoamSpawn *td5_roam_spawn(void);                       /* the session spawn; NULL unless armed or active */

/* per-slot roam street-piece id (side table, design 2.2 / F0b "span fields -1"):
 * 0 = none. Slots 0..39 ([F10] traffic 6..29 + the cops after it). */
uint64_t td5_roam_slot_edge(int slot);
void     td5_roam_set_slot_edge(int slot, uint64_t edge_key);

/* ---- entry / session plumbing (frontend + game flow) ---- */
int  td5_roam_armed(void);                   /* begin() called, session not ended */
void td5_roam_cancel(void);                  /* = td5_roam_end(), for "back out of car select" */
int  td5_roam_host_track(void);              /* track index of the level whose textures/sky host the roam world */
int  td5_roam_host_is_geo(void);             /* 1 when the host is the place's own geo level (F2-F) */
void td5_roam_host_pages(int *road, int *ground, int *kerb);   /* page ids in the host's TEXTURES.DAT; kerb -1 = HUD white */
int  td5_roam_host_water_page(void);                            /* [roam LE] the host's water page, -1 = none (shipped host) */
int  td5_roam_host_sky_path(char *out, size_t n);              /* sky file override for the host, 0 = level's own */
void td5_roam_session_start(void);           /* race init: armed -> active, force the single-player overrides */
void td5_roam_apply_overrides(void);         /* the overrides alone (idempotent; re-asserted after the mode setup) */
void td5_roam_session_spawn(int slot, void *actor);    /* places a human's actor (td5_game.c spawn loop, slots 0..humans-1) */

/* [roam RA] LOCAL SPLIT-SCREEN in a roam race. The humans drive racer slots 0..humans-1 (one pane each, the
 * same slot model the strip's local multiplayer uses); the AI opponents take the slots after them. The roam
 * racer field lives on the legacy 6-slot grid (the traffic pool starts at slot 6, the cops after it), so
 * humans + opponents <= 6: TD5_ROAM_MAX_HUMANS humans, 0 opponents at the cap. Fixed at session start from
 * g_td5.num_human_players (the frontend's local MP flow, or AutoRace DefaultPlayers); 1 outside a session. */
#define TD5_ROAM_MAX_HUMANS 6
/* [round F FB item 4] the city race field: humans + opponents <= TD5_ROAM_FIELD_MAX (the humans cap above stays).
 * A session that loads more than 6 racers takes the game's own big-field rule (InitRace): the traffic base moves
 * from 6 to TD5_TRAFFIC_SLOT_BASE (16), so traffic sits at 16..39 and the cops at 40..47, and racer slots
 * 10..15 stay empty (state 3). Every roam per-slot table (mode, physics, stream, cops, replay) holds
 * TD5_ROAM_MAX_SLOTS. */
#define TD5_ROAM_FIELD_MAX  10
#define TD5_ROAM_MAX_SLOTS  48
int  td5_roam_humans(void);
/* [round F FB item 3] 1 when the session was armed from the lobby's COP CHASE game mode (local split screen): its
 * city races are cop chases with the lobby's roles. Fixed at session start (the overrides force the MP mode to RACE). */
int  td5_roam_lobby_cop_chase(void);
/* [round F FB item 5] the session's weather (TD5_WeatherType: RAIN 0 or CLEAR 2), fixed at session start from the
 * FREE ROAM setup's WEATHER row (TD5RE_ROAM_WEATHER 0 clear / 1 rain overrides it); CLEAR outside a session. */
int  td5_roam_session_weather(void);
/* 1 when human slot `slot` is a simulated test player (g_td5.mp_ai_player_mask): the roam route driver
 * steers it (td5_roam_ai.c "pilots"), it still races as a human (pane, HUD, progress, results). */
int  td5_roam_human_ai_driven(int slot);
/* Metres the session's spawn point was moved onto the drivable surface (0 = the click was already
 * on the road, -1 = no road found near it). The click is snapped by td5_roam_session_spawn (F2-D). */
double td5_roam_spawn_snap_m(void);
/* [F6-B] put the player on a PLACE-frame point with a fixed yaw (0..4095), the session spawn's reset
 * without its snap search (the sprint grid). No-op unless a session is active. */
void td5_roam_place_actor(int slot, void *actor, int32_t px, int32_t pz, int yaw12);
long td5_roam_placements(void);    /* [F9a] how many actors td5_roam_place_actor has put down (self-test: a placement is not a jump) */

/* lat/lon -> PLACE frame units of `slug` (PLACE.JSON projection). 1 on success. */
int  td5_roam_latlon_to_place(const char *slug, double lat, double lon, int32_t *px, int32_t *pz);
/* [F5-A] PLACE frame units -> lat/lon of `slug` (the inverse of the above). 1 on success. */
int  td5_roam_place_to_latlon(const char *slug, double px, double pz, double *lat, double *lon);
/* 1 when `slug` can be roamed: roam/ROAMGRID.JSON present, or written now from the default lattice
 * for a place with the tiled OSM source ([roam G6]; the road tiles stream in on demand). */
int  td5_roam_place_has_tiles(const char *slug);
/* The place a map point can be roamed in (F2 A, FREE ROAM button): the first known place whose
 * ROAMGRID covers lat/lon AND whose ROAMTILE file for that tile exists. Fills `slug` (cap bytes)
 * and the PLACE-frame point. 0 when the point is outside every built tile. */
int  td5_roam_place_for_latlon(double lat, double lon, char *slug, size_t cap,
                               int32_t *px, int32_t *pz);
/* [roam G6] The same, never waiting: -1 = cannot tell yet (the place's street layer is loading in
 * the background, ask again next frame). For the geo map, which asks every frame. */
int  td5_roam_place_for_latlon_try(double lat, double lon, char *slug, size_t cap,
                                   int32_t *px, int32_t *pz);
/* [roam G6] Start loading the shipped roam place's street layer in the background (idempotent), so
 * the first _try above does not have to wait. The geo map calls it when it opens. */
void td5_roam_prefetch_streets(void);

#ifndef TD5RE_RELEASE
/* Dev CLI: --Roam=1 --RoamSpawn=<lat>,<lon> [--RoamYaw=n] [--RoamPlace=slug]. Arms roam and
 * the AutoRace path with the default car. Call after the INI + CLI overrides are applied. */
void td5_roam_dev_cli(const char *cmdline);
/* Self-test entry (task F2-D, `roam` rows): arm a session at lat/lon of la_plata_partido with the
 * current ini car, yaw along the street. Does not touch the AutoRace ini (the director owns it).
 * 1 when armed. */
int td5_roam_selftest_arm(double lat, double lon);
#endif

#endif /* TD5_ROAM_MODE_H */
