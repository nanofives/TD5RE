/**
 * td5_game.c -- Main game loop, state machine, game flow
 *
 * Reimplements the 4-state game FSM: INTRO -> MENU -> RACE -> BENCHMARK
 * and the per-frame simulation/render pipeline.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "td5_game.h"
#include "td5_mods.h"   /* [round F FF] MODS folder: td5_mods_fopen */
#include "td5_track.h"
#include "td5_rt.h"
#include "td5_rt_bench.h"   /* [round F FC item 4] */
#include "td5_track_registry.h"
#include "td5_trackgen_stream.h" /* streamed scenery: completion passes + countdown hold */
#include "td5_fmv.h"
#include "td5_sound.h"
#include "td5_input.h"
#include "td5_ai.h"
#include "td5_ai_line.h"     /* [round Z ZC] DEV line stats report */
#include "td5_asset.h"
#include "td5_trackgen.h"   /* [R14 GENPERF] auto-track build under the splash */
#include "td5_trackgen_preview.h" /* [STUDIO] join the route preview before we build */
#include "td5_physics.h"
#include "td5_render.h"
#include "td5_jobs.h"     /* Phase B Stage 2b: threaded pane recording */
#include "td5_rcmd.h"     /* Phase B render-transform: per-pane CPU command lists */
/* [Phase B render-transform] TD5_MT_PARALLEL_BUILD: build the per-pane CPU
 * command lists on the worker pool. ENABLED 2026-06-11 — the blocker (the mesh
 * transform / lighting / proj-UV writers stomping the SHARED mesh blob from
 * concurrent panes) is fixed: the transform now copies each mesh into a
 * per-pane g_rs vertex workspace, dispatch rebases pointers into it, and
 * depth-bucket prims are copied at queue time (see the RenderScratch workspace
 * note in td5_render.c). Replay stays serial-in-pane-order on the main thread.
 * Whole path remains gated behind [Render] ThreadedPanes (default 0). */
#define TD5_MT_PARALLEL_BUILD 1
#include "../../../re/include/td5_actor_struct.h"
#include "td5_carparam.h"   /* car mass/accel offsets + td5cp_heaviness_q8 (get_state) */
#include "td5_camera.h"
#include "td5_pick.h"   /* dev free-cam geometry picker */
#include "td5_roam_mode.h"   /* GEO FREE ROAM mode (F2): session, spawn, gates */
#include "td5_roam_stream.h" /* GEO FREE ROAM tile streaming (F3): per-frame install + start gate line */
#include "td5_roam_furniture.h" /* GEO FREE ROAM street furniture (F4c): signal clock + lamp registry per frame */
#include "td5_roam_route_ui.h" /* GEO FREE ROAM route planner (F5-A): keys, map overlay, guidance */
#include "td5_roam_route.h"    /* [round Y YK] the planner graph adopted at sim ticks */
#include "td5_roam_rebase.h"     /* [F9b] world-origin rebase at the top of each sim tick */
#include "td5_roam_barrier.h"  /* GEO FREE ROAM route barriers (F6-A): panels + chevrons */
#include "td5_roam_race.h"     /* GEO FREE ROAM sprint race (F6-B): flow, progress, results, barrier layer */
#include "td5_roam_ai.h"       /* GEO FREE ROAM AI racers (F7): opponents on the route, parked while roaming */
#include "td5_roam_traffic.h"  /* GEO FREE ROAM ambient traffic (F8): pool slots, lane follower, signals */
#include "td5_roam_cops.h"     /* GEO FREE ROAM police (F10): cop slots after the traffic pool */
#include "td5_roam_handoff.h"  /* [round VE] the finished city race is remembered for RACE AGAIN / SELECT NEW CAR */
#include "td5_police.h"        /* [round H HH] police pursuit in the normal races */
#include "td5_frontend.h"
#include "td5_horns.h"   /* [SELECTABLE HORNS] per-player horn catalogue */
#include "td5_laneassist.h"   /* seed each human's lane-assist enable at race start */
#include "td5_hud.h"
#include "td5re.h"
#include "td5_platform.h"
#include "td5_net.h"
#include "td5_i18n.h"   /* [round G GB] TR() for the "(AI)" name tag */
#include "td5_save.h"
#include "td5_config.h" /* shared TD5RE_* env-knob accessors */

#include "td5_vfx.h"
#include "td5_light.h"    /* [DYNAMIC LIGHTS] per-frame headlight registry */
#include "td5_replay.h"   /* ghost-state "View Replay" recorder/poser */
#include "td5_damage.h"   /* [CAR DAMAGE] health reset + knockout completion gate */
#include "td5_tutorial.h" /* first-race controller-tutorial overlay */
#include "td5_chaos.h"    /* [CHAOS CO-OP] seat table, role rotation, input slots */
#include "td5_trace.h"
#include "td5_profile.h"
#include "td5_benchmark.h"
#include "td5_selftest.h"  /* in-session automated test suite (dev builds) */
#include "td5_backend_capture.h" /* photo-booth framebuffer read-back API */
#include "td5_inputscript.h" /* scripted-input harness ([Trace] InputScript) */
#include "td5_control.h"     /* live-control MCP transport (dev builds) */
#include "td5_msvc_rand.h"   /* [round Y YK] rand state for the tick hash + the DEV draw audit */
#include "td5_font.h"        /* loading-screen phase status line (TTF glyph cache) */
#include "td5_script.h"      /* [round F FF item 2] mod scripting: race lifecycle + per-tick events */

/* [PER-PLAYER TRAFFIC CAP 2026-07-21] The render/per-slot arrays are sized by
 * TD5_ACTOR_MAX_TOTAL_SLOTS (re/include/td5_actor_struct.h) while the actor pool
 * and AI/traffic arrays are sized by TD5_MAX_TOTAL_ACTORS (td5_types.h). They are
 * two independent literals in separate headers; if they ever drift the render
 * loop over-runs its arrays. Pin them equal here (td5_game.c sees both headers)
 * so growing the traffic pool can never silently under-size the render arrays. */
_Static_assert(TD5_ACTOR_MAX_TOTAL_SLOTS == TD5_MAX_TOTAL_ACTORS,
               "render slot bound (td5_actor_struct.h) must equal actor-pool size (td5_types.h)");

int td5_trace_current_sim_tick(void) {
    return g_td5.simulation_tick_counter;
}

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

/* ========================================================================
 * Game State Globals (migrated from td5re_stubs.c — owned by this module)
 * ======================================================================== */

int     g_actorSlotForView[TD5_MAX_VIEWPORTS] = {0};
/* [x64 Stage 2] g_actorBaseAddr deleted -- it was an `int` holding a truncated
 * pointer to the actor table, redundant with the correctly-typed
 * g_actor_table_base / g_actor_base / g_actor_pool set beside it below. */
void   *g_actor_pool            = NULL;
/* g_actor_base: owned by td5_ai.c, declared in td5_ai.h [round X item 8] */
uint8_t *g_actor_table_base     = NULL;
int     g_actor_slot_map[TD5_MAX_VIEWPORTS] = {0};
int     g_racer_count           = 0;
int     g_game_type             = 0;
int     g_split_screen_mode     = 0;
int     g_traffic_slot_base     = TD5_LEGACY_RACE_SLOTS;  /* racer/traffic boundary; see td5_types.h */
int     g_replay_mode           = 0;
/* Attract-demo flag (orig g_replayModeFlag @ 0x4AAF64). Distinct from
 * g_replay_mode (orig g_inputPlaybackActive @ 0x466E9C). See td5_game.h. */
int     g_demo_mode             = 0;
/* [FIX 2026-05-24 OVERSIGHT: wanted-mode-init; orig 0x004aaf68]
 * Removed orphan g_wanted_mode_enabled (was never written; shadowed
 * the live flag g_td5.wanted_mode_enabled). Consumers re-routed to the
 * real flag. Header extern in td5_game.h also dropped. */
int     g_special_encounter     = 0;
int     g_race_rule_variant     = 0;
uint32_t g_tick_counter         = 0;
int     g_special_render_mode   = 0;
int     g_pending_finish_timer  = 0;
int     g_race_end_state        = 0;
int32_t g_actor_best_lap        = 0;
int32_t g_actor_best_race       = 0;
void   *g_route_data            = NULL;


/* Checkpoint logging now routes through the centralized logger (race.log) */

/* ========================================================================
 * Original function addresses and implementation status
 *
 * 0x4493E0  entry                              -- N/A (CRT, not reimplemented)
 * 0x430A90  GameWinMain                        -- DONE (td5_game_init/tick/shutdown)
 * 0x442170  RunMainGameLoop                    -- DONE (td5_game_tick)
 * 0x42AA10  InitializeRaceSession              -- DONE (td5_game_init_race_session)
 * 0x42B580  RunRaceFrame                       -- DONE (td5_game_run_race_frame)
 * 0x42C8E0  ShowLegalScreens                   -- DONE (td5_game_show_legal_screens)
 * 0x442160  InitializeRaceVideoConfiguration   -- ARCH-DIVERGENCE (thunk JMP 0x0042a950;
 *                                                 body collapsed into td5_render_init +
 *                                                 platform bootstrap; see audit note below)
 * 0x414740  InitializeFrontendResourcesAndState-- DONE (delegates to td5_frontend)
 * 0x414B50  RunFrontendDisplayLoop             -- DONE (delegates to td5_frontend)
 * 0x42C2B0  InitializeRaceViewportLayout       -- DONE (td5_game_init_viewport_layout)
 * 0x430CB0  ResetGameHeap                      -- DONE (delegates to td5_plat_heap_reset)
 * 0x40A2B0  AdvancePendingFinishState          -- DONE (advance_pending_finish_state)
 * 0x40A3D0  AccumulateVehicleSpeedBonusScore   -- DONE (accumulate_speed_bonus)
 * 0x40A440  DecayUltimateVariantTimer          -- DONE (decay_ultimate_timer)
 * 0x40A530  AdjustCheckpointTimersByDifficulty -- DONE (adjust_checkpoint_timers)
 * 0x42CC20  BeginRaceFadeOutTransition         -- DONE (td5_game_begin_fade_out)
 * 0x42CBE0  IsLocalRaceParticipantSlot         -- DONE (td5_game_is_local_participant)
 * 0x42CCD0  StoreRoundedVector3Ints            -- DONE (td5_game_store_rounded_vec3)
 * ======================================================================== */

/* ========================================================================
 * L5 promotion sweep audit -- 2026-05-18 (worktree wave3-l5-promo-9-small-game-tier)
 *
 * InitializeRaceVideoConfiguration thunk @ 0x00442160 [ARCH-DIVERGENCE]
 *   Orig body: 5 bytes `JMP 0x0042a950` (single tail-call to the impl). The
 *   thunk itself contains no logic — it is the public symbol that GameWinMain
 *   calls. Port-side there is no thunk because the body has been collapsed.
 *
 * InitializeRaceVideoConfiguration body @ 0x0042a950 [ARCH-DIVERGENCE]
 *   Orig responsibilities (183 bytes):
 *     1) Resolve g_renderDetailLevelPtr = gRenderDetailLevelTable[lang_id]
 *        clamped to 5, where lang_id = SNK_LangDLL_exref[8] - 0x30.
 *     2) Call InitializeRaceRenderGlobals @ 0x0040AE10.
 *     3) Call QueryRaceSharedPointer(4, &g_vehicleProjectionEffectMode, 4).
 *     4) Set _g_raceRenderInitialized = 1.
 *     5) Cache _g_raceVideoConfigCached = *g_appExref.
 *     6) Hard-set g_renderWidthF/g_renderHeightF = 640/480.
 *     7) Call ConfigureProjectionForViewport(640, 480).
 *         [ARCH-DIVERGENCE @ 0x0043E7E0 ConfigureProjectionForViewport]
 *         See td5_render.c:2087 td5_render_configure_projection() for the
 *         port equivalent: orig writes globals (g_projectionDepth,
 *         g_frustumLeftPlaneNormalX/Z, g_frustumTopPlaneNormalY/Z,
 *         g_cachedViewportWidth/Height) consumed by the D3D3 fixed-pipeline
 *         clipper; port writes static module-locals consumed by the D3D11
 *         software-transform path. Same focal/half-plane math
 *         (focal = w*0.5625, h_cos = focal/h_len, etc.). Caller also
 *         resets g_projectionDepthBias = 0x1000 — port mirrors this at
 *         td5_render.c:2537 [CONFIRMED @ 0x0043E7E0].
 *     8) Center pos: gRenderCenter{X,Y} = render{W,H}F * g_halfFloatConstant (= 0.5).
 *     9) Call InitializeRaceViewportLayout @ 0x0042C2B0.
 *     10) Call LoadStaticTrackTextureHeader.
 *         [ARCH-DIVERGENCE @ 0x00442560 LoadStaticTrackTextureHeader]
 *         Orig: GetArchiveEntrySize/ReadArchiveEntry from "static.hed"
 *         inside "static.zip" allocated via _malloc, parses gTrackTextureCount
 *         (-= 4 unless projection mode == 2), gStaticHedEntryCount, and a
 *         per-page transparency table at Texture_exref+0x24/+0x28 with a
 *         min/max swap gated on DAT_004c3d04. Port equivalent
 *         td5_asset_init_static_atlas() (td5_asset.c:528) reads the same
 *         static.hed directly from "re/assets/static/static.hed" (extracted
 *         offline, no zip archive at runtime) and stores into s_atlas_table
 *         + s_page_metadata. Same end-state — per-page (atlas_x, atlas_y,
 *         w, h, tex_slot) plus per-page metadata. Port skips the orig
 *         DAT_004c3d04 transparency-swap (port writes width/height directly,
 *         not min/max-of-pair, because the static.hed shipped in assets/ is
 *         the already-canonicalised form). [CONFIRMED @ 0x00442560 entry
 *         table parser + 0x004425D0 page-metadata parser; see also
 *         reference_smoke_atlas_static_hed_parse_trap.md for the entry-stride
 *         trap (correct stride = 64 bytes, ints at offset 0x2C).]
 *     11) Set SetRaceTexturePageLoader(LoadRaceTexturePages).
 *         [ARCH-DIVERGENCE @ 0x0040B580 SetRaceTexturePageLoader]
 *         Orig is a 13-byte one-liner that writes a function pointer at
 *         (Set_exref + 0xC), turning LoadRaceTexturePages into the indirect
 *         callback used by the page-build path. Port has no indirect
 *         dispatch — td5_asset.c:1516 LoadRaceTexturePages @ 0x00442770 is
 *         invoked directly by name from the per-race init. Functionally
 *         equivalent at the call site; the function-pointer indirection is
 *         a D3D3-era pattern that doesn't survive the D3D11 rewrite.
 *         [CONFIRMED @ 0x0040B580 single-store body — `MOV [Set_exref+0xC],
 *         param_1; RET`. No port equivalent needed.]
 *     12) Wire CreateEffects_exref = CreateRaceForceFeedbackEffects (FFB
 *         virtual dispatch slot on the DX::FF singleton).
 *         [ARCH-DIVERGENCE @ 0x004285B0 CreateRaceForceFeedbackEffects]
 *         Orig is 719 bytes of DirectInput 5/7 effect creation:
 *         DXInput::EnumerateEffects(joystick, 3) for constant-force candidates,
 *         creates 4 effects at js_exref+0x1c/+0x20/+0x24/+0x28 via the
 *         IDirectInputDevice2/3 vtable (slot 0=steering resistance,
 *         slot 1=frontal impact, slot 2=side impact, slot 3=spring/condition).
 *         Joystick-type bit 0x600 (wheel) selects condition-type 0x22; other
 *         joysticks get 0x12. Port equivalent td5_plat_ff_init() in
 *         td5_platform_win32.c:1274 + td5_input_ff_init() in td5_input.c:1314
 *         enumerates effects via DirectInput8 (IDirectInputDevice8_EnumEffects
 *         filtered by GUID_ConstantForce), then calls
 *         td5_ff_create_constant_effect for slots 0/1/2 and
 *         td5_ff_create_periodic_effect for slot 3. Same 4-effect slot
 *         layout, same per-slot semantics (slot 0/2 X-axis, slot 1 Y-axis,
 *         slot 3 periodic), different DI version (5/7 -> 8) and different
 *         struct sizes (DIEFFECT_DX5 vs DIEFFECT/DI8). The orig's virtual
 *         dispatch through CreateEffects_exref is replaced by a direct
 *         function call. [CONFIRMED @ 0x004285B0 4-effect creation loop.]
 *
 *   Port handles (1)-(8) implicitly via td5_render_init() / DDraw wrapper.
 *   Steps (10)-(12) are spread across the per-race init in
 *   td5_game_init_race_session() and the platform abstraction
 *   (td5_input_ff_*). Steps (3) (4) (5) (12) carry orig-specific machinery
 *   (QueryRaceSharedPointer dpu accessor, virtual FFB dispatch, app cached
 *   handle) that the port replaced with direct calls. Functionally
 *   equivalent at the user-visible level. The header comment above used to
 *   claim "DONE (in td5_game_init)" but td5_game_init handles only FSM
 *   state init — not the video bootstrap. Re-labelled to ARCH-DIVERGENCE
 *   to reflect that the orig's monolithic bootstrap was split.
 *
 * ResetRaceResultsTable @ 0x0040a880 [ARCH-DIVERGENCE]
 *   Orig writes a 6-entry, 20-byte-stride table at 0x0048d988. Per entry:
 *     byte[0] = 0, byte[1] = entry_idx (0..5), word[2] = 0, dword[4..14]=0;
 *     after the loop, entry[0].byte[0] = 1.
 *   Port helper reset_results_table() (td5_game.c:3729) memsets s_results
 *   to zero, then sets s_results[0].slot_flags = 1. Behaviour-equivalent
 *   end-state but port does NOT prime byte[1] = entry_idx. That priming is
 *   redundant in practice because build_results_table() (td5_game.c:3674)
 *   always overwrites slot_index with `i` before any sort/read. No port
 *   reader observes the post-reset/pre-build window where byte[1] would
 *   matter. Documented divergence; not L4.
 *
 * ResetGameHeap @ 0x00430cb0 [ARCH-DIVERGENCE]
 *   Orig: HeapDestroy gGameHeapHandle (gated on first-call sentinel
 *   DAT_004aee4c), HeapCreate(0, 24_000_000, 0), zero gGameHeapAllocTotal,
 *   set sentinel. Port td5_plat_heap_reset() (td5_platform_win32.c:808)
 *   destroys s_game_heap then HeapCreate(0, 1_048_576, 0). Two divergences:
 *     - Initial size 1 MB vs 24 MB (both growable on Windows; no
 *       functional difference at allocation runtime).
 *     - First-call sentinel replaced with `if (s_game_heap)` null-check
 *       (semantically equivalent — same one-shot destroy).
 *
 * IsLocalRaceParticipantSlot @ 0x0042cbe0 [L5 — byte-faithful]
 *   Three-branch dispatch matched exactly: network -> dpu[0xBCC+slot*4],
 *   split-screen -> slot < 2, else -> slot == 0. Port wrapper
 *   td5_game_is_local_participant() (td5_game.c:3912) calls
 *   td5_net_is_slot_active(slot) for the network path, which reads the
 *   same dpu field. Byte-equivalent.
 *
 * DecayTrackedActorMarkerIntensity @ 0x0043d7e0 [L5 — byte-faithful]
 *   Orig: gate on audio-options-overlay; decrement 0x200/tick; clamp
 *   [0, 0x1000] with early-return at zero. Port tick_wanted_target_tracker()
 *   (td5_game.c:322) mirrors all three operations using the pause-menu
 *   gate (orig's audio-options-overlay is the same overlay surface).
 *   Byte-equivalent decrement + bounds.
 *
 * UpdateRaceCameraTransitionTimer @ 0x0040a490 [ARCH-DIVERGENCE]
 *   See detailed audit comment at tick_race_countdown() — same-shape
 *   timer/level/indicator state machine; intentional port-side semantic
 *   choices for paused-flip timing and indicator gating on blank atlas
 *   cells. The orig's ResetRaceCameraSelectionState call at the timer-zero
 *   crossing IS wired (Phase 2 follow-up 2026-05-18 — see delta A note at
 *   tick_race_countdown).
 *
 * BeginRaceFadeOutTransition @ 0x0042cc20 [ARCH-DIVERGENCE]
 *   See detailed audit comment at td5_game_begin_fade_out(). Port
 *   collapses orig's dual-axis dispatch (param drives radial-pulse gate;
 *   g_raceViewportLayoutMode drives fade direction) into a single `param`
 *   axis that already encodes split_screen_mode at all call sites.
 *   Radial-pulse RESET now wired (Tier 4 port 2026-05-24): port calls
 *   td5_hud_reset_radial_pulse() when the orig gate triggers, mirroring
 *   ResetHudRadialPulseOverlay @ 0x0043a210. The pulse render itself
 *   already lives in td5_render_radial_pulse + td5_hud.c:2514 gate.
 *   Fade-direction alternator collapses orig's complex `& 0x80000001`
 *   repair into a single `^= 1` toggle; both converge to alternating
 *   0/1, byte-equivalent in observable state.
 *
 * ResetRaceCameraSelectionState @ 0x00402000 [L5 — byte-faithful]
 *   Port td5_camera.c:1246 mirrors orig's two-branch dispatch (param==0
 *   restore from packed save bytes, param==1 zero everything) and the
 *   two LoadCameraPresetForView calls with identical view indices.
 *   Byte-equivalent.
 * ======================================================================== */

/* ========================================================================
 * Key globals (from original binary)
 *
 * 0x4C3CE8  g_gameState (dword, enum)
 * 0x45D53C  g_appExref (pointer to DX::app object)
 * 0x474C00  g_introMoviePendingFlag
 * 0x474C04  g_frontendResourceInitPending
 * 0x495248  g_startRaceRequestFlag
 * 0x49524C  g_startRaceConfirmFlag
 * 0x4C3D80  g_raceEndFadeState
 * 0x45D5F4  tick decrement constant
 * 0x45D650  max sim tick budget (4.0f)
 * 0x4AAD60  g_gamePaused
 * ======================================================================== */

#define LOG_TAG "td5_game"
/* Original: g_cameraTransitionActive init=0xA000, -=0x100/tick, 160 ticks total
 * Level = timer / 0x2800; levels 4..0 → digits 5..1, then GO at level<0 */
#define TD5_COUNTDOWN_INIT    0xA000
#define TD5_COUNTDOWN_DECR    0x100
#define TD5_COUNTDOWN_LEVEL_DIV 0x2800
/* [RESUME COUNTDOWN 2026-08-05] PORT-ONLY (no original equivalent). A brief
 * 3-2-1 shown in every pane after CONTINUE before the split-screen field
 * unfreezes, so all seated players re-orient before control returns. 15 sim
 * ticks per digit at 30 Hz = 0.5 s/digit (3 digits ~= 1.5 s) -- deliberately
 * quicker than the race-start countdown. Local split-screen MP only. */
#define TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT 15
#define TD5_RESUME_COUNTDOWN_TICKS (TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT * 3)

/* ========================================================================
 * Module-private state
 * ======================================================================== */

/* Fade system */
static float s_fade_accumulator;            /* 0.0 -> 255.0 */
static int   s_fade_direction_alternator;   /* toggles 0/1 per race */
/* g_raceEndRadialPulseEnabled (orig dword @ 0x004aaefc). Latched to 1 in
 * td5_game_begin_fade_out when the 1st-place victory star pulse fires. When
 * set, the directional race-end fade is SUPPRESSED so the win shows the star
 * wipe ONLY (mutually exclusive in orig RunRaceFrame @ 0x0042b791/0x0042b797).
 * Reset to 0 per race. */
static int   s_race_end_radial_pulse_enabled;

/* Race completion */
static uint32_t s_post_finish_cooldown;     /* 0x483980: 0 = phase1, >0 = phase2 accumulator */

/* Per-actor race state (6 racer slots) */
typedef struct RaceSlotState {
    uint8_t  state;              /* 0=AI-inactive, 1=active, 2=completed, 3=disabled */
    uint8_t  companion_1;       /* 0=racing, 1=finished */
    uint8_t  companion_2;       /* 0=ok, 1=completed-ok, 2=DNF */
    uint8_t  reserved;
} RaceSlotState;

static RaceSlotState s_slot_state[TD5_MAX_RACER_SLOTS];
/* [round G GB item 1] net slots handed to the AI after a drop (see net_apply_slot_drivers) */
static uint32_t s_net_ai_slots;
static uint32_t s_net_fin_at_drop;   /* slots that had already finished when they dropped */
static uint32_t s_net_drop_seen;     /* TD5RE_NET_DROP_AI=0: the drop mask last seen (logs only) */
static void net_apply_slot_drivers(uint32_t dropped, const char *why);
static int  net_slot_dnf(int slot);
static void net_dnf_to_back(void);
static int   s_last_race_span_offset;       /* [integ V] StartSpanOffset the last race started with */

/* Per-actor metrics */
typedef struct ActorRaceMetric {
    int32_t  post_finish_metric_base;   /* cumulative timer at finish; 0 = not finished */
    int32_t  cumulative_timer;          /* running race timer (ticks) */
    int16_t  checkpoint_index;          /* current checkpoint or lap */
    uint8_t  checkpoint_bitmask;        /* circuit sector bitmask (4-bit) */
    int16_t  normalized_span;           /* position on track (forward progress) */
    int16_t  timer_ticks;               /* countdown timer for checkpoint mode */
    int32_t  accumulated_score;         /* points / speed bonus */
    int32_t  speed_bonus;               /* running speed bonus accumulator */
    int32_t  top_speed;                 /* max speed seen */
    int32_t  average_speed_raw;         /* for finish calculation */
    int16_t  display_position;          /* 0=1st .. 5=6th */
    int16_t  wanted_kills;              /* cop chase busts */
    int16_t  forward_speed;             /* current speed */
    int16_t  skid_factor;               /* current skid intensity */
    int16_t  contact_count;             /* collision count */
    int16_t  lap_split_times[9];        /* per-lap split deltas, 9 entries mirroring actor+0x34E
                                         * [CONFIRMED: checkpoint_split_times[9] in td5_actor_struct.h]
                                         * Circuit: delta loop @ 0x00409E98; P2P: raw at crossing. */
    int32_t  finish_time_1000;          /* [round Z ZE] the original's DRAG finish value
                                         * ticks*1000 - subtick*1000/256 [0x0040A13B]; 0 = n/a */
} ActorRaceMetric;

static ActorRaceMetric s_metrics[TD5_MAX_RACER_SLOTS];
static int s_countdown_physics_ticks;   /* [integ round Z] full-physics countdown ticks run this race (reset at init) */

/* Race order array (indices into slot table, sorted by position) */
static uint8_t s_race_order[TD5_MAX_RACER_SLOTS];

/* Results table (0x48d988 in original, 6 entries x 20 bytes) */
typedef struct RaceResultEntry {
    uint8_t  slot_flags;
    uint8_t  slot_index;
    int16_t  final_position;
    uint16_t pad1;
    uint16_t pad2;
    int32_t  primary_metric;     /* finish time */
    int32_t  secondary_metric;   /* accumulated points */
    uint8_t  wanted_kills;
    int16_t  speed_bonus;
    int16_t  top_speed;
} RaceResultEntry;

static RaceResultEntry s_results[TD5_MAX_RACER_SLOTS];

/* [MP COP CHASE results 2026-06-25] Per-slot race-timer value (ticks) at the
 * moment a suspect was arrested (busted) in a cop chase. 0 = never arrested.
 * Stamped once at the bust transition (td5_ai_wanted_cop_hit); the cop-chase
 * results screen shows it as the suspect's TIME OF ARREST ('-' when 0). The
 * original binary stores no arrest time — AwardWantedDamageScore @ 0x0043d690
 * writes only the bust count + ram score — so this is a port-added field. */
static int32_t s_arrest_time[TD5_MAX_RACER_SLOTS];
/* [round VC 2026-11-09] Cop-chase results: per-suspect count of material rams by
 * a cop (every hit td5_ai_wanted_cop_hit accepts, first hit included), and the
 * per-suspect OUTCOME frozen when the results table is built (TD5_CHASE_*), so the
 * results screen reads the race's real state, not the live damage bar that the
 * next race init clears. Both survive a View Replay through the snapshot. */
static int16_t s_wanted_rams[TD5_MAX_RACER_SLOTS];
static uint8_t s_chase_outcome[TD5_MAX_RACER_SLOTS];

/* Checkpoint timing record (24 bytes = 12 x uint16, from binary at 0x46CBB0)
 * Loaded per-track via pointer table at 0x46CF6C (1-based index). */
typedef struct CheckpointRecord {
    uint16_t checkpoint_count;   /* always 5 in shipped data */
    uint16_t initial_time;       /* countdown start (8.8 fixed-point seconds) */
    struct {
        uint16_t span_threshold; /* span index where checkpoint triggers */
        uint16_t time_bonus;     /* time added on crossing (8.8 FP seconds) */
    } checkpoints[5];
} CheckpointRecord;

static CheckpointRecord s_active_checkpoint;

/* LEVELINF.DAT checkpoint span storage (+0x08..+0x24) */
static int32_t s_levelinf_checkpoint_spans[7]; /* +0x0C..+0x24 from LEVELINF.DAT */
static int32_t s_levelinf_checkpoint_config;   /* +0x08 from LEVELINF.DAT */
/* Finish span for a migrated point-to-point TD6 track (0 = circuit / non-TD6).
 * Resolved once at race init from the TD6 registry; consumed by the P2P finish
 * path in advance_pending_finish_state (TD6 P2P tracks have no checkpoint data,
 * so reaching this span is the only finish trigger). */
static int s_td6_finish_span = 0;

/* [TD6 SYNTHESIZED CHECKPOINTS] Drive-through markers derived from the in-track
 * ring/banner mesh positions (TD6.exe ships NO checkpoint-trigger data — RE'd
 * 2026-06-04: CHECKPT.NUM is loaded but never read, the banner-texture tables
 * and RINGO have zero code refs; the only per-track span table drives fog). So
 * the visible ring/banner meshes are decoration; these spans make them
 * FUNCTIONAL. s_td6_cp_count is 0 for the 8 migrated tracks without banner art
 * and for ALL faithful TD5 tracks (gated on g_active_td6_level at race init, so
 * a TD5 level reusing a TD6 output-level number is never affected). */
static int     s_td6_cp_count = 0;
static int     s_td6_cp_spans[5];
static uint8_t s_td6_cp_index[TD5_MAX_RACER_SLOTS];

/* [#R3-7 2026-06-19] TD6 P2P checkpoint-timer knobs. TD6.exe shipped NO checkpoint
 * timer for these tracks (RE-confirmed: the system was removed), so there are no
 * original values — these are tunable invented defaults (packed hi-byte = seconds). */
/* [integ round Y] read at every race init (its only caller), not cached per process,
 * so one self-test launch can run a row with it off (yh2-rome-finish) between rows
 * that keep it on. Same default, same values. */
static int td6_cp_timer_enabled(void) {
    return td5_env_flag_on("TD5RE_TD6_CP_TIMER");
}
/* [round Y YH] TD5RE_TD6_CP_SAT (default 1): a TD6 checkpoint bonus saturates the
 * packed 16-bit timer at 255 s 59 sub-ticks instead of wrapping it. */
static int td6_cp_sat_enabled(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_TD6_CP_SAT");
        TD5_LOG_I(LOG_TAG, "td6_cp_sat knob: TD5RE_TD6_CP_SAT=%d", s);
    }
    return s;
}
/* [round Y YH] TD5RE_CP_TIMER_UNSIGNED (default 1): checkpoint timer expiry and the
 * actor +0x344 mirror treat timer_ticks as the original's unsigned ushort. */
static int cp_timer_unsigned(void) {
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_CP_TIMER_UNSIGNED");
        TD5_LOG_I(LOG_TAG, "cp_timer_unsigned knob: TD5RE_CP_TIMER_UNSIGNED=%d", s);
    }
    return s;
}
static int td6_cp_time_secs(void) {
    static int s = -1;
    if (s < 0) { const char *e = getenv("TD5RE_TD6_CP_TIME"); int v = (e && e[0]) ? atoi(e) : 0;
                 s = (v >= 10 && v <= 250) ? v : 90; }
    return s;
}
static int td6_cp_bonus_secs(void) {
    static int s = -1;
    if (s < 0) { const char *e = getenv("TD5RE_TD6_CP_BONUS"); int v = (e && e[0]) ? atoi(e) : -1;
                 s = (v >= 0 && v <= 250) ? v : 30; }
    return s;
}
/* [round Z ZF item 1] TD5RE_TD6_CP_OBEY_OPTION (default 1): the TD6 checkpoint timer runs only when
 * the race would run one on a stock track (g_special_encounter: RACE OPTIONS > CHECKPOINT TIMERS on,
 * single race, single screen, no net, not a circuit). 0 = the 2026-06-19 rule (always on). */
static int td6_cp_obey_option(void) {
    return td5_env_flag_on("TD5RE_TD6_CP_OBEY_OPTION");
}
/* [round Z ZF item 1] TD5RE_TD6_CP_SIZED (default 1): size the TD6 timer from the track (below);
 * 0 = the flat TD5RE_TD6_CP_TIME / TD5RE_TD6_CP_BONUS values (90 s + 30 s per banner). */
static int td6_cp_sized(void) {
    return td5_env_flag_on("TD5RE_TD6_CP_SIZED");
}
/* Road length (integer world units) along the loaded strip from span a to span b (a < b): the sum
 * of the steps between consecutive near-row midpoints. */
static double td6_cp_road_length(int a, int b) {
    double len = 0.0;
    int pa[3], pb[3], prev[3], have = 0, i;
    if (a < 0) a = 0;
    for (i = a; i <= b; i++) {
        int cur[3];
        if (!td5_track_get_span_row_ends(i, pa, pb)) continue;
        cur[0] = (pa[0] + pb[0]) / 2; cur[1] = (pa[1] + pb[1]) / 2; cur[2] = (pa[2] + pb[2]) / 2;
        if (have) {
            double dx = cur[0] - prev[0], dy = cur[1] - prev[1], dz = cur[2] - prev[2];
            len += sqrt(dx * dx + dy * dy + dz * dz);
        }
        prev[0] = cur[0]; prev[1] = cur[1]; prev[2] = cur[2]; have = 1;
    }
    return len;
}
/* Seconds for one stretch of road: length x rate. The rate comes from the stock checkpoint
 * records (k_checkpoint_table, the 12 point-to-point tracks): their time over the road from the
 * grid to the last checkpoint is 0.053 (Sydney) to 0.072 (Honolulu, Munich) s per 1000 world
 * units, mean 0.067, Moscow 0.063 (scratchpad cp_ratio2.py, same road-length measure as here).
 * The stock records are tuned for the PLAYER only (the original runs the timer for state-1 slots,
 * 0x0040A2DC): measured on Moscow with them, the AI-driven slot 0 timed out at Hard and 3 of 5 AI
 * opponents would have run out at Easy. The TD6 budget instead has to carry the whole field: the
 * default TD5RE_TD6_CP_RATE = 120 ms per 1000 units (1.8x the stock mean, 1.7x the stock maximum)
 * and TD5RE_TD6_CP_START = 30 s on the first stretch (standing start + the grid bunching out; the
 * stock records give their first stretch 20-30% more per unit than the others) left every car of a
 * full SMART field at least +10 s at every banner and the line on all five TD6 point-to-point tracks,
 * Easy and Hard (round Z ZF, selftest zf1-td6-timer-budget-*; tightest London Easy). The first
 * stretch is at least 20 s (Rome's first banner is its start gantry). Every value is held in
 * [10, 212] s so the Easy x1.2 of adjust_checkpoint_timers stays within the timer's 255 s byte. */
static int td6_cp_stretch_secs(double len, int first) {
    static int s_rate = -1, s_start = -1;
    double secs;
    if (s_rate < 0) {
        s_rate  = td5_env_int("TD5RE_TD6_CP_RATE", 120, 30, 300);
        s_start = td5_env_int("TD5RE_TD6_CP_START", 30, 0, 60);
    }
    secs = len * (double)s_rate / 1000000.0 + (first ? (double)s_start : 0.0);
    if (secs < (first ? 20.0 : 10.0)) secs = first ? 20.0 : 10.0;
    if (secs > 212.0) secs = 212.0;
    return (int)(secs + 0.5);
}
/* [round F FD] The sized budget of a point-to-point race with `n` intermediate checkpoints at `spans` (ascending,
 * in the basis the crossing test uses) and the finish at `fin`: out[0] = the initial time (grid -> checkpoint 0),
 * out[k] = the time checkpoint k-1 grants (checkpoint k-1 -> checkpoint k, the last one -> the finish). One helper
 * for the TD6 tracks (round Z ZF) and the auto track, so they cannot drift apart. The grid's rear row sits 18
 * spans behind the start span (s_staggered_span_offsets). `who` names the track kind in the log. */
static int cp_sized_budget(const int *spans, int n, int fin, const char *who, int *out)
{
    const int grid = g_td5.track_start_span_index - 18;
    int k, from = grid;
    for (k = 0; k <= n; k++) {
        int to = (k < n) ? spans[k] : fin;
        double len = (to > from) ? td6_cp_road_length(from, to) : 0.0;
        out[k] = td6_cp_stretch_secs(len, k == 0);
        TD5_LOG_I(LOG_TAG, "%s checkpoint stretch %d: span %d -> %d, road %.0f units, %d s",
                  who, k, from, to, len, out[k]);
        if (to > from) from = to;
    }
    return out[0];
}
/* [round Z ZF item 1] per-slot record of the TD6 checkpoint timer (selftest + log): timed out,
 * the smallest time left when reaching a banner (before its bonus), the banners reached. */
static uint8_t s_td6_cp_timed_out[TD5_MAX_RACER_SLOTS];
static int16_t s_td6_cp_min_left[TD5_MAX_RACER_SLOTS];
/* VIRTUAL time left: the budget so far (initial + the bonuses of the banners passed, as scaled for the
 * difficulty) minus the slot's race time. The original runs the timer only for slots in state 1 (the
 * human player, gate @ 0x0040A2DC): AI opponents never time out, so this is what says whether the AI
 * field WOULD have made it on the same budget. 0x7FFF = not measured. */
static int16_t s_td6_cp_vmin[TD5_MAX_RACER_SLOTS];
static int td6_cp_virtual_left(const ActorRaceMetric *m, int banners_passed) {
    int b = (int)((s_active_checkpoint.initial_time >> 8) & 0xFF), j;
    for (j = 0; j < banners_passed && j < (int)s_active_checkpoint.checkpoint_count && j < 5; j++)
        b += (int)((s_active_checkpoint.checkpoints[j].time_bonus >> 8) & 0xFF);
    return b - m->cumulative_timer / 30;
}
int td5_game_td6_cp_slot_report(int slot, int *timed_out, int *min_left_secs, int *banners, int *vmin_secs) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (timed_out) *timed_out = s_td6_cp_timed_out[slot];
    if (min_left_secs) *min_left_secs = s_td6_cp_min_left[slot];
    if (banners) *banners = s_td6_cp_index[slot];
    if (vmin_secs) *vmin_secs = s_td6_cp_vmin[slot];
    return 1;
}
/* [round Z ZF] DEV: TD5RE_RACE_WAIT_ALL_AI=1 (selftest zf1 budget rows) keeps a race running after the humans
 * finished until every AI car finished, timed out or broke down. Read at race init; never in RELEASE. */
static int s_wait_all_ai = 0;
/* [round F FD] the auto track runs the same drive-through checkpoints (init_race_checkpoints) */
static int s_auto_cp_active = 0;
int td5_game_td6_cp_timer_active(void) {
    return (g_active_td6_level > 0 || s_auto_cp_active) && s_td6_cp_count > 0 && g_special_encounter != 0;
}

/* LEVELINF.DAT additional fields */
static int32_t s_levelinf_track_subvariant;  /* +0x54: 36 for race, -1 for cup */
static int32_t s_levelinf_span_count;        /* +0x58: track ring length (redundant with STRIP.DAT) */

/* Hardcoded checkpoint timing table extracted from DAT_0046CBB0.
 * 40 records, each 12 uint16s = 24 bytes (record_count × 0x18 = 0x3C0 bytes,
 * table ends at 0x0046CF70 which is the pointer-array base DAT_0046CF6C+4).
 *
 * Indexing: the original binary routes schedule_index → pool_id (via
 * gScheduleToPoolIndex @ 0x00466894) → g_trackPoolIndex (via
 * gTrackPoolSpanCountTable @ 0x00466D50) → record_idx = g_trackPoolIndex - 1.
 *
 * k_schedule_to_checkpoint_index below collapses that two-stage chain for
 * the 19 UI schedule slots (schedule 19 = drag race, hardcoded). Comments
 * label each record with the schedule slot that actually reaches it, not
 * with the sequential record order. */
static const uint16_t k_checkpoint_table[40][12] = {
    {5,25659,  869,15360, 1511,11520, 2061,15360, 2618,10240, 3074,    0}, /* 0  ← sched 10 Keswick */
    /* [H5 2026-10-02] initial_time was 25659 here; the original has 17979
     * (verified against original/TD5_d3d.exe @ 0x0046CBB0 + 1*24). A stray 25659
     * (record 0's value) gave forward San Francisco a 100 s checkpoint timer
     * instead of 70 s. Reachable: sched 11 -> pool 1 -> record 1. */
    {5,17979,  826,11520, 1429, 5120, 1652, 7680, 1926,15360, 2516,    0}, /* 1  ← sched 11 SanFrancisco */
    {5,20539,  768,17920, 1379,16640, 2090,16640, 2776,11520, 3221,    0}, /* 2  ← sched 12 Bern */
    {5,17979,  623,12800, 1175,15360, 1751, 8960, 2181, 8960, 2552,    0}, /* 3  ← sched 13 Kyoto */
    {5,17979,  747, 7680, 1006,12800, 1533,14080, 1978,17920, 2754,    0}, /* 4  ← sched 14 Washington */
    {5,16699,  609,10240, 1029,10240, 1560,12800, 2140,16640, 2567,    0}, /* 5  ← sched 15 Munich */
    {5,17979,  556,17920, 1113,14080, 1663,14080, 2305,23040, 3060,    0}, /* 6 */
    {5,20539,  715, 8960,  989, 8960, 1212,14080, 1815,12800, 2508,    0}, /* 7 */
    {5,15419,  585,19200, 1271,20480, 1982,17920, 2593,17920, 3282,    0}, /* 8 */
    {5,15419,  466, 8960,  896,12800, 1472,14080, 2024,12800, 2528,    0}, /* 9 */
    {5,21819,  901,10240, 1346,11520, 1873, 7680, 2132,14080, 2755,    0}, /*10 */
    {5,15419,  519,15360, 1099,11520, 1630, 7680, 2050, 8960, 2523,    0}, /*11 */
    {5,17979,  651,14080, 1128,12800, 1599,14080, 2115,11520, 2574,    0}, /*12 ← sched  8 Honolulu */
    {5,10299,  486,10240, 1057,11520, 1655, 8960, 2071,11520, 2658,    0}, /*13 ← sched  2 Sydney */
    {5,17979,  660,15360, 1297,14080, 1840,10240, 2193,12800, 2656,    0}, /*14 ← sched  9 Tokyo */
    {5,23099,  629,10240, 1182,11520, 1608,12800, 2211,14080, 2644,    0}, /*15 ← sched  1 Scotland */
    {5,17979,  685,16640, 1446,11520, 1842,12800, 2281,17920, 2988,    0}, /*16 ← sched  3 BlueRidge */
    {5,16699,  606,15360, 1122,12800, 1593,16640, 2070,15360, 2610,    0}, /*17 */
    {5,15419,  665,10240, 1081,12800, 1679,11520, 2250,11520, 2635,    0}, /*18 */
    {5,17979,  583,11520,  936,14080, 1479,17920, 2116,14080, 2657,    0}, /*19 */
    {5,16699,  544,19200, 1147,11520, 1573,14080, 2126,14080, 2684,    0}, /*20 */
    {5,23099,  827,12800, 1266,12800, 1662,19200, 2423,15360, 2989,    0}, /*21 */
    {5,17979,  738, 7680, 1116,14080, 1707,10240, 2094,11520, 2649,    0}, /*22 ← sched  0 Moscow */
    {5,17979,  694, 8960, 1081,16640, 1672, 8960, 2050,17920, 2668,    0}, /*23 */
    {5,30779,  106,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*24 ← sched 16 Cheddar */
    {5,30779,   25,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*25 ← sched  4 Jordan */
    {5,30779,  119,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*26 ← sched  7 Italy */
    {5,30779,   56,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*27 ← sched  6 Hawaii */
    {5,30779,  116,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*28 ← sched  5 Newcastle */
    {1,30779,  204,    0,    0,    0,    0,    0,    0,    0,    0,    0}, /*29 */
    {1,30779,  204,    0,    0,    0,    0,    0,    0,    0,    0,    0}, /*30 */
    /* [H5 2026-10-02] first span was 119 / 56; the original has 106 / 25.
     * Unreachable records (no pool row resolves to 31 or 32), so this is a
     * transcription correction only -- but the table is documented as a
     * byte-faithful mirror, so it has to actually be one. */
    {5,30779,  106,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*31 */
    {5,30779,   25,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*32 */
    {5,30779,  119,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*33 */
    {5,30779,   56,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*34 */
    {5,30779,  116,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*35 */
    {5,30779,   47,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*36 ← sched 18 HouseOfBez */
    {5,30779,   47,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*37 */
    {5,30779,   35,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*38 ← sched 17 Jamaica */
    {5,30779,   35,10240, 1511,11520, 2061,12800, 2618,14080, 3120,    0}, /*39 */
};

/* schedule_index → checkpoint record index.
 * Derived from the original's two-stage lookup:
 *   pool_id = gScheduleToPoolIndex[schedule_index]
 *   record_idx = gTrackPoolSpanCountTable[pool_id] - 1
 * 19 UI schedule slots (slot 19 is drag race; hardcoded elsewhere). */
static const uint8_t k_schedule_to_checkpoint_index[19] = {
    22, /* 0  Moscow */
    15, /* 1  Scotland */
    13, /* 2  Sydney */
    16, /* 3  BlueRidge */
    25, /* 4  Jordan */
    28, /* 5  Newcastle */
    27, /* 6  Hawaii */
    26, /* 7  Italy */
    12, /* 8  Honolulu */
    14, /* 9  Tokyo */
     0, /*10  Keswick */
     1, /*11  SanFrancisco */
     2, /*12  Bern */
     3, /*13  Kyoto */
     4, /*14  Washington */
     5, /*15  Munich */
    24, /*16  Cheddar */
    38, /*17  Jamaica */
    36, /*18  HouseOfBez */
};

/* Benchmark state */
static int   s_benchmark_image_load_pending;
static void *s_benchmark_image_data;

/* Position points tables */
static const int s_championship_points[TD5_MAX_RACER_SLOTS] = {15, 12, 10, 5, 4, 3};
static const int s_ultimate_points[TD5_MAX_RACER_SLOTS]     = {1000, 500, 250, 0, 0, 0};

/* Viewport layout */
typedef struct ViewportRect {
    int x, y, w, h;
} ViewportRect;

static ViewportRect s_viewports[TD5_MAX_VIEWPORTS];

/* [#9 SPLIT-LAYOUT FIX 2026-06-15] Per-race viewport -> grid-cell map.
 * s_view_cell[vp] = the split-grid cell (0..cols*rows-1, row-major) that
 * viewport vp is laid out in. Built once per race in
 * td5_game_init_viewport_layout() from the position-screen permutation
 * (td5_frontend_mp_view_actor_slot): each viewport is placed in the cell its
 * driver actually CHOSE, and the cell(s) no player chose are left for the HUD
 * map/standings filler. Without the fix (or with the identity permutation that
 * AutoRace / the harness / non-positioned MP use) this is simply vp==cell, so
 * the layout is byte-identical to the old "panes fill cells 0..N-1" behaviour.
 * s_view_cell_count mirrors the live viewport_count for query-time clamping. */
static int s_view_cell[TD5_MAX_VIEWPORTS];
static int s_view_cell_count = 0;

/* TD5RE_SPLIT_LAYOUT_FIX: default ON; exactly "0" reverts to the legacy
 * identity cell map (viewport vp -> cell vp, empty cells = the tail). Cached. */
static int td5_split_layout_fix_on(void) {
    static int s_cached = -1;
    if (s_cached < 0) {
        const char *e = getenv("TD5RE_SPLIT_LAYOUT_FIX");
        s_cached = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "split-layout cell map (#9) %s (TD5RE_SPLIT_LAYOUT_FIX=%s)",
                  s_cached ? "ENABLED" : "disabled", e ? e : "default");
    }
    return s_cached;
}

/* Replay / benchmark timing */
static uint32_t s_race_end_timer_start;

/* Victory-overlay window. When the 1st-place star fires, hold the race (and
 * thus the fade-to-results exit) for this long so the white star animation and
 * the centered finishing number are readable instead of a ~0.5s flash.
 * [user 2026-05-30: "animation too fast" / "number sometimes not present".] */
#define TD5_VICTORY_HOLD_MS 2500u
static uint32_t s_victory_hold_start;   /* ms timestamp the star armed (0 = none) */
/* [round Y YK] The race end in SIM TICKS (TD5RE_RACE_END_PER_TICK, default 1). Before, the finish check ran once per
 * rendered frame with that frame's delta, the fade-out added the frame's wall time, the victory hold and the replay
 * timeout read the wall clock, and every sim tick drained in the frames of the fade still ran: how many ticks a race
 * got after its finish (and so its final state) followed the frame rate and the machine load. Now the check runs at
 * the head of each race tick with one tick of delta, the fade is TD5_FADE_TICKS ticks (30 = 1 s, what a 60 fps
 * fade took), the hold TD5_VICTORY_HOLD_TICKS, and no tick runs once the fade is complete. At 60 fps the player sees
 * the same 1 s fade, drawn with the sub-tick fraction so it still moves every frame. 0 = the old per-frame rules. */
#define TD5_FADE_TICKS          30
#define TD5_VICTORY_HOLD_TICKS  ((int)(TD5_VICTORY_HOLD_MS * 30u / 1000u))
#define TD5_REPLAY_END_TICKS    (45 * 30)
static int      s_race_end_per_tick = -1;
static int      s_fade_ticks;                /* fade ticks run since td5_game_begin_fade_out */
static int      s_victory_hold_ticks = -1;   /* hold ticks run since the star armed (-1 = none) */
static uint32_t s_race_end_tick;             /* simulation_tick_counter + 1 when the finish latched (0 = none) */
static int td5_game_race_end_per_tick(void)
{
    if (s_race_end_per_tick < 0) {
        s_race_end_per_tick = td5_env_int("TD5RE_RACE_END_PER_TICK", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "race end per tick: TD5RE_RACE_END_PER_TICK=%d (1 = finish check, fade and hold counted in sim "
                  "ticks; 0 = per rendered frame / wall clock)", s_race_end_per_tick);
    }
    return s_race_end_per_tick;
}
static int      s_finish_position_display; /* 1-based place captured at finish (0 = none) */
static int      s_roam_finish_results;     /* [round VE] this fade ends a FINISHED free-roam race: results screen */
/* [MP per-viewport finish 2026-06-13] 1-based finishing place captured PER SLOT
 * the moment that slot crosses the line (0 = still racing). Drives each
 * split-screen viewport's own end-of-race indicator + coast-to-stop, so one
 * player finishing no longer ends the race for the others. */
static int      s_slot_finish_place[TD5_MAX_RACER_SLOTS];

/* [TRAFFIC BATTLE 2026-06-28] CHECKPOINTS win-condition "chaser": a deadline that
 * creeps up the track. s_battle_chase_span is its track position in 24.8 fixed
 * spans; any racer whose progress falls behind it is caught (eliminated). Inert
 * unless the battle win condition is CHECKPOINTS. */
static int      s_battle_chase_active;
static int32_t  s_battle_chase_span;          /* 24.8 fixed track span of the deadline */
static int      s_battle_chase_caught[TD5_MAX_RACER_SLOTS];

/* [TRAFFIC BATTLE FINISH TIMER 2026-08-05] Once the FIRST racer finishes the race,
 * everyone else gets a fixed countdown (TD5RE_BATTLE_FINISH_SECS, default 60s)
 * before the battle is force-ended and standings lock (most wrecks wins). Stops
 * players deliberately crawling to farm wrecks long after the leader is home.
 * Sim-tick based so it stays lockstep-deterministic in netplay. -1 = unarmed. */
static int32_t  s_battle_finish_ticks_left = -1;

/* [REPLAY RESULTS PRESERVE 2026-06-27] A "View Replay" re-enters the race via
 * g_td5.race_requested -> init_race_session, which WIPES the live race-results
 * display state (s_results / s_metrics / s_slot_state / ...) so the recorded run
 * can play back from the start. The port's playback is NOT a faithful re-run (the
 * recorded input buffer runs out, cars coast and only partly re-cross the line),
 * so letting the replay's completion rebuild the results would show the player the
 * replay's PARTIAL outcome instead of the real race — most visibly in MP cup,
 * where the polluted table also fed the cup standings ("replay counts as a new
 * race"). The original avoided this with a per-race table reset + faithful
 * playback (RE: completion runs during replay @0x42B5ED-0x42B626; table reset
 * @0x40A880, rebuild @0x40A8C0); the port instead snapshots the real results when
 * a replay starts and restores them when it ends. Knob TD5RE_REPLAY_KEEP_RESULTS=0
 * reverts to the old (polluting) behaviour. */
static int             s_replay_results_saved = 0;
static RaceResultEntry s_saved_results[TD5_MAX_RACER_SLOTS];
static ActorRaceMetric s_saved_metrics[TD5_MAX_RACER_SLOTS];
static RaceSlotState   s_saved_slot_state[TD5_MAX_RACER_SLOTS];
static uint8_t         s_saved_race_order[TD5_MAX_RACER_SLOTS];
static int             s_saved_slot_finish_place[TD5_MAX_RACER_SLOTS];
static int32_t         s_saved_arrest_time[TD5_MAX_RACER_SLOTS];
static int16_t         s_saved_wanted_rams[TD5_MAX_RACER_SLOTS];     /* [round VC] */
static uint8_t         s_saved_chase_outcome[TD5_MAX_RACER_SLOTS];   /* [round VC] */
static int             s_saved_finish_position_display;
/* [REPLAY RESULTS STATS 2026-07-27] Several post-race summary columns don't read
 * s_results/s_metrics: COLLISIONS/AIR TIME come from g_race_metrics[] (wiped by
 * td5_physics_reset_metrics during the replay's init), and AVG SPEED / HIGHEST
 * POSITION plus the TOP-SPEED/ARRESTS fallbacks read live actor fields the replay
 * overwrites. Snapshot those too so the whole table survives the replay. */
static TD5_RaceMetrics s_saved_race_metrics[TD5_MAX_RACER_SLOTS];
static int16_t         s_saved_peak_speed[TD5_MAX_RACER_SLOTS];
static int16_t         s_saved_avg_speed_metric[TD5_MAX_RACER_SLOTS];
static uint8_t         s_saved_grip_reduction[TD5_MAX_RACER_SLOTS];
static int32_t         s_saved_special_enc[TD5_MAX_RACER_SLOTS];
static uint8_t         s_saved_actor_meta_valid[TD5_MAX_RACER_SLOTS];

/* TD5RE_REPLAY_KEEP_RESULTS gate (default ON). Cached + logged once. "0" reverts
 * to the legacy behaviour where a View Replay rebuilds (and pollutes) the
 * race-results table / MP cup standings. */
static int replay_keep_results_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TD5RE_REPLAY_KEEP_RESULTS");
        v = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
        TD5_LOG_I(LOG_TAG, "replay keep-results %s (TD5RE_REPLAY_KEEP_RESULTS=%s)",
                  v ? "ENABLED" : "disabled", e ? e : "default");
    }
    return v;
}

static int      s_replay_mode;       /* 1 = input-playback "View Replay" race */
static int      s_demo_mode;         /* 1 = attract-mode demo race */
/* Per-race RNG seed captured at the start of a recorded (non-replay) race and
 * restored when that race is replayed, so the AI/traffic RNG reproduces the
 * recorded run. Mirrors the original's g_savedRngSeed (@0x4AAD64) save/restore
 * in InitializeRaceSession @0x42AA22-0x42AA4B. */
static uint32_t s_saved_race_seed;
static int      s_replay_abort_pending; /* 1 = ESC pressed during replay → exit to results */
static int      s_race_countdown_ticks;
static int      s_race_countdown_state;
/* [RESUME COUNTDOWN 2026-08-05] Split-screen MP resume 3-2-1 (see
 * TD5_RESUME_COUNTDOWN_TICKS). s_resume_countdown_ticks>0 keeps the field
 * frozen while tick_resume_countdown() drives the per-pane HUD digit. */
static int      s_resume_countdown_ticks;
static int      s_resume_countdown_state;   /* last digit pushed to the HUD */
/* [GEO FREE ROAM F6-B] the same 3-2-1 freeze starts a roam sprint: its own digit length, and no
 * audio hold / music restart at GO (the field is already live and audible). */
static int      s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
static int      s_resume_countdown_roam;
static int      s_net_pause_prev;   /* [round F FA item 4] last round's merged net pause */
/* [PAUSED-BY INDICATOR 2026-08-05] 0-based player slot that opened the
 * currently-active local pause menu, for the "PLAYER N PAUSED" label above the
 * shared split-screen pause panel. -1 = unknown. Only surfaced when >1 human. */
static int      s_pause_local_slot = -1;
static int      s_pause_menu_active;
/* [PAUSE RENDER CACHE 2026-09-29] Frame-rate ceiling applied while the pause
 * menu is up. The sim is frozen and the world is a cached blit, so the only
 * thing a higher rate buys is a smoother cursor -- 30 Hz covers that while
 * handing the GPU (and a laptop's battery) back most of the frame budget. */
#define TD5_PAUSE_FRAME_CAP 30
/* Master knob for the pause render cache + its frame cap. TD5RE_PAUSE_CACHE=0
 * restores the pre-2026-09-29 behaviour exactly (full world render every paused
 * frame, no idle cap), so the two can be A/B'd from one binary and the feature
 * can be switched off if a driver ever mishandles the snapshot copy. */
static int pause_render_cache_enabled(void)
{
    static int s_on = -1;
    /* td5_env_flag_on defaults ON when the var is unset -- the wanted default. */
    if (s_on < 0) s_on = td5_env_flag_on("TD5RE_PAUSE_CACHE");
    return s_on;
}
static int      s_pause_menu_cursor;   /* [S31][END RACE NOW 2026-06-30][GATED 2026-07-02]
                                        * 0=VIEW 1=SOUND 2=RADIO 3=CONTINUE 4=RESTART.
                                        * Rows past 4 are conditional and computed
                                        * dynamically (row_endrace/row_lobby/row_quit/
                                        * row_exit locals in the input-handling block):
                                        * END RACE NOW only if num_human_players>1
                                        * (local split-screen MP); BACK TO LOBBY only if
                                        * network_active or num_human_players>1 (any MP);
                                        * QUIT TO MENU / EXIT GAME always last. */
static int      s_pause_lobby_pending; /* [S31] BACK TO LOBBY fade in progress;
                                        * run-race-frame returns 4 when done */

/* [S27 2026-06-05] Controller-disconnect pause + per-viewport reconnect modal.
 * SOURCE-PORT FEATURE — the 1999 binary had no hot-plug handling, so this is
 * documented new code, not an RE reconstruction. While ANY required (joystick)
 * player's controller is missing the race is frozen and that player's split-
 * screen pane shows a "reconnect" modal. */
static uint32_t s_player_disconnected_mask;   /* bit p = player p's controller is gone */
static int      s_disconnect_pause_active;    /* sim frozen because a pad is missing */
static int      s_disconnect_prev_paused;     /* g_td5.paused to restore on reconnect */
#ifndef TD5RE_RELEASE
static uint32_t s_sim_loss_mask;              /* DEV: simulate loss for these players */
static uint32_t s_sim_loss_race_start_ms;     /* DEV: race-start wall clock for timed sim */
#endif

/* Wanted-mode tracker marker intensity (DecayTrackedActorMarkerIntensity @ 0x43D7E0).
 * Original global g_wantedTargetTrackerActive. Decays 0x200/sub-tick, clamped to
 * [0, 0x1000]. Gate: audio-options overlay (= pause menu) pauses decay.
 *
 * [CONFIRMED @ 0x0043d7e0 DecayTrackedActorMarkerIntensity; L5 promotion
 *  sweep audit 2026-05-18] -- Byte-faithful port. Operations matched:
 *    1) Gate on overlay/pause-menu (orig: g_audioOptionsOverlayActive).
 *    2) Decrement 0x200 only when value > 0.
 *    3) Early-return after clamp-to-zero on underflow.
 *    4) Upper-clamp 0x1000.
 *  Identical control flow, identical constants. */
static int32_t  s_wanted_target_tracker;

static void tick_wanted_target_tracker(void) {
    if (s_pause_menu_active) return;
    if (s_wanted_target_tracker > 0) {
        s_wanted_target_tracker -= 0x200;
    }
    if (s_wanted_target_tracker < 0) {
        s_wanted_target_tracker = 0;
        return;
    }
    if (s_wanted_target_tracker > 0x1000) {
        s_wanted_target_tracker = 0x1000;
    }
}
static int      s_pause_input_done;    /* reset per-frame, set after first tick processes input */
static int      s_prev_esc_state;      /* edge detector for ESC key */
static int      s_prev_pause_act;      /* edge detector for the rebindable PAUSE action */
/* [BUG 5a 2026-06-15] Per-FRAME ESC edge for the cinematic (View Replay / attract
 * demo) abort. The faithful ESC handling lives INSIDE the fixed-step sim while-loop
 * (s_prev_esc_state, esc_edge), which only runs on frames that drain a 30 Hz tick.
 * At render rates above 30 Hz most frames drain zero ticks, so a brief ESC tap that
 * lands entirely on no-tick frames was never edge-detected and the replay would not
 * exit (the controller exit worked because it latches a one-shot across frames).
 * s_prev_esc_frame mirrors the live ESC key once per frame, OUTSIDE the loop, and
 * arms s_replay_esc_exit on the rising edge during a cinematic race so the abort is
 * caught regardless of tick cadence. Gated by TD5RE_REPLAY_EXIT (shared with the
 * controller exit): "0" reverts to the in-loop-ESC-only behaviour. */
static int      s_prev_esc_frame;      /* per-frame edge detector for cinematic ESC exit */
static int      s_replay_esc_exit;     /* one-shot: set on a per-frame ESC edge in a cinematic race */
/* [BUGFIX #15 2026-06-15] Pause-menu nav edge-detection state. PROMOTED from
 * function-static block locals to file scope so the pause-menu OPEN block can
 * SEED them with the currently-held direction keys (UP is usually accelerate,
 * DOWN is brake). Without seeding, opening the menu while holding UP fired the
 * up-nav edge on the first menu frame and moved the cursor off CONTINUE (row 2)
 * onto SOUND (row 1). Latching the held state on open makes navigation act only
 * on a fresh release-then-press edge after the menu is up. Keyboard + pad. */
static int      s_prev_down;           /* edge detector: pause-menu DOWN nav */
static int      s_prev_up;             /* edge detector: pause-menu UP nav */
static int      s_prev_left;           /* edge detector: pause-menu LEFT (slider) */
static int      s_prev_right;          /* edge detector: pause-menu RIGHT (slider) */
static int      s_prev_enter;          /* edge detector: pause-menu CONFIRM (Enter / pad A) */
static int      s_prev_jb;             /* edge detector: pause-menu pad B = back/continue */
static int      s_pause_exit_pending;  /* 1 = ESC exit fade in progress, return 2 when fade done */
#define LOADSCREEN_SCRATCH_TEXTURE_PAGE 598   /* loading splash page (splash + auto-track pump) */
static int      s_race_reinit_is_restart;   /* [R14 GENPERF] see autotrack_generate_under_splash */
static int      s_loadscreen_index;         /* defined (initialised) below, used by the splash pump */
static int      s_pause_restart_pending; /* [REWORK 2026-06-05/S15] 1 = pause-menu RESTART RACE fade in progress, return 3 when fade done */
static int      s_pause_options_dirty; /* 1 = a pause volume slider changed; flush to td5re.ini on close [PART B] */
static int      s_pause_endrace_confirm; /* [END RACE NOW 2026-06-30] 1 = force-finish confirm prompt up in the pause menu */
static int      s_pause_action_confirm; /* [PAUSE CONFIRM 2026-07-02] 0=none, else which pause-menu action
                                          * is awaiting Y/N confirm: 1=RESTART RACE 2=QUIT TO MENU 3=EXIT GAME
                                          * 4=BACK TO LOBBY. Armed only in local split-screen MP
                                          * (num_human_players>1) -- a shared pause menu means one pad's stray
                                          * press shouldn't silently end the race for everyone else on the
                                          * screen. Single-player and network-only (1 local human) keep the
                                          * original immediate behavior (BACK TO LOBBY is MP-only regardless). */

/* ========================================================================
 * Forward declarations (internal helpers)
 * ======================================================================== */

static int  check_race_completion(uint32_t sim_delta);
static void battle_chase_tick(void);                  /* [TRAFFIC BATTLE checkpoints] */
static void battle_finish_timer_tick(void);           /* [TRAFFIC BATTLE FINISH TIMER] */
static void build_results_table(void);
static void reset_results_table(void);
static void capture_replay_results_snapshot(void);   /* [REPLAY RESULTS PRESERVE] */
static void restore_replay_results_snapshot(void);   /* [REPLAY RESULTS PRESERVE] */
static void sort_results_by_time_asc(void);
static void sort_results_by_score_desc(void);
static void update_race_order(void);
static int  actor_order_faithful(void);
static int  finish_time_1000_on(void);
static int  two_car_flag(void);
static void actor_tick_interleaved(int paused_split, int race_end_brake);
static void race_end_brake_slot(int fb);
static void td5_game_force_finish_race(void); /* [END RACE NOW 2026-06-30] pause-menu force-finish */
static void td5_game_pause_execute_action(int which); /* [PAUSE CONFIRM 2026-07-02] RESTART/QUIT/EXIT body */
static int  active_racer_count(void);   /* # of participating racers (state != 3) */
static void advance_pending_finish_state(int slot, uint32_t sim_delta);
static void tick_pending_finish_timer(int slot);
static void sync_actor_race_metrics(int slot);
static void accumulate_speed_bonus(int slot);
static void decay_ultimate_timer(int slot);
static void adjust_checkpoint_timers(int slot);
static void display_loading_screen_tga(void);
static void rt_warmup_loading_pump(void);   /* [RT WARMUP 2026-08-08] */
/* [LOADSCREEN DETAIL 2026-09-08] per-phase status line on the loading splash */
static void loadscreen_phase(int step, const char *label);
static void loadscreen_draw_frame(int pct, int pump);
static void loadscreen_draw_frame_ex(int pct, int pump, int rt_warmup);
static void loadscreen_ensure_pixels(void);
static void loadscreen_upload(void);
static void loadscreen_release(void);
static void reset_race_countdown(void);
#ifndef TD5RE_RELEASE
static void td5_game_tickhash_race_begin(void);   /* [round Y YK] TICK HASH section */
static void td5_game_tickhash_race_end(void);
#else
#define td5_game_tickhash_race_begin() ((void)0)
#define td5_game_tickhash_race_end()   ((void)0)
#define td5_game_tickhash_tick(p)      ((void)0)
#endif
static void tick_race_countdown(void);
static void tick_resume_countdown(void);   /* [RESUME COUNTDOWN 2026-08-05] */
static const char *td5_game_state_name(TD5_GameState state);
static uint32_t td5_game_normalized_dt_to_accum(float dt_normalized);
static float td5_game_normalized_dt_to_seconds(float dt_normalized);

/* Per-racer car archive, cached at InitRace so the engine voice pool can reload
 * a bank mid-race without re-deriving the TD6-player-override logic. */
static char s_racer_car_zip[TD5_MAX_RACER_SLOTS][260];
/* [round G GC item 3] free-roam opponents whose mesh + skins wait for a race (carparam loaded) */
static uint8_t s_roam_deferred[TD5_MAX_RACER_SLOTS];
static int     s_roam_deferred_car[TD5_MAX_RACER_SLOTS], s_roam_deferred_paint[TD5_MAX_RACER_SLOTS];

TD5_Actor *td5_game_get_actor(int slot)
{
    int total = td5_game_get_total_actor_count();

    if (!g_actor_table_base || slot < 0 || slot >= total) {
        return NULL;
    }

    return (TD5_Actor *)(g_actor_table_base + (size_t)slot * TD5_ACTOR_STRIDE);
}

int td5_game_get_total_actor_count(void)
{
    int total = g_td5.total_actor_count;

    if (total <= 0 && g_actor_table_base) {
        if (g_td5.time_trial_enabled) {
            total = (g_td5.split_screen_mode > 0) ? 2 : 1;
        } else if (g_td5.traffic_enabled) {
            total = TD5_MAX_TOTAL_ACTORS;
        } else {
            total = TD5_MAX_RACER_SLOTS;
        }
    }

    if (total < 0) {
        return 0;
    }
    if (total > TD5_MAX_TOTAL_ACTORS) {
        return TD5_MAX_TOTAL_ACTORS;
    }

    return total;
}

/* Number of RACER slots in the current field (player(s) + AI opponents,
 * excluding traffic/scenery actors). Read-only query for leaf modules
 * (td5_race_state.h) — the live-control get_state bounds its racers[]
 * array with this instead of the total actor count. */
int td5_game_get_racer_count(void)
{
    int n = g_racer_count;
    if (n < 0) return 0;
    if (n > TD5_MAX_RACER_SLOTS) return TD5_MAX_RACER_SLOTS;
    return n;
}

/* Minimap checkpoint-connector accessors. RenderTrackMinimapOverlay @ 0x0043A220
 * reads checkpoint spans from g_raceCheckpointTablePtr (0x4aed88) to draw the
 * connector road quads (Quad3/Quad4). s_active_checkpoint is the byte-faithful
 * mirror of that table: count at +0, then 4-byte entries with the span at +0
 * (CheckpointRecord layout). Expose the spans so td5_hud.c can replicate the
 * connector draws. The original reads the count as a single byte. */
int td5_game_get_minimap_checkpoint_count(void)
{
    /* [2026-06-12 task#11] TD6 tracks have no native checkpoint records
     * (s_active_checkpoint is empty), but we synthesize functional checkpoints
     * from the in-track banner meshes into s_td6_cp_spans. Surface THOSE to the
     * minimap so the dashed checkpoint markers draw on migrated TD6 tracks like
     * the original game. Native TD5 keeps s_active_checkpoint. */
    if (g_active_td6_level > 0 && s_td6_cp_count > 0) {
        int c = s_td6_cp_count;
        return (c > 5) ? 5 : c;
    }
    int c = (int)(uint8_t)s_active_checkpoint.checkpoint_count;
    if (c > 5) c = 5; /* checkpoints[] is sized 5 */
    return c;
}

int td5_game_get_minimap_checkpoint_span(int idx)
{
    if (idx < 0 || idx >= td5_game_get_minimap_checkpoint_count())
        return -1;
    if (g_active_td6_level > 0 && s_td6_cp_count > 0)
        return s_td6_cp_spans[idx];
    return (int)s_active_checkpoint.checkpoints[idx].span_threshold;
}

static void set_countdown_indicator_state(int value);

/* ========================================================================
 * Module Init / Shutdown
 * ======================================================================== */

/* [L5 promotion sweep audit 2026-05-18 — ARCH-DIVERGENCE]
 *   GameWinMain @ 0x00430A90 (orig WinMain bootstrap) is decomposed in
 *   the source port across three locations:
 *     - main.c:WinMain      -- Win32 entry; FPU rounding (_RC_DOWN per
 *                              pool4 pilot), INI load, crash handler,
 *                              D3D11/wrapper backend bring-up, message
 *                              pump, td5re_frame loop, shutdown.
 *     - td5re.c:td5re_init  -- module bring-up dispatcher equivalent to
 *                              orig DXWin::Initialize + initial state
 *                              transition prep.
 *     - td5_game_init       -- THIS function. Mirrors the post-DXWin
 *                              GameWinMain block that seeds the 4-state
 *                              FSM into INTRO and clears all per-race
 *                              slot/metric/result state.
 *
 *   Orig 0x00430A90 layout (line-by-line audit):
 *     1. DXWin::Environment(lpCmdLine)                       → main.c (INI parse + log init).
 *     2. Width/Height/BPP defaults (0x280/0x1e0/0x10) +
 *        g_appExref[0x20]=g_titleStr +
 *        g_appExref[0x188]=1 (run flag).                     → main.c WinMain locals + Backend_Init.
 *     3. DXWin::Initialize()                                 → Backend_CreateDevice + td5_platform_win32_init.
 *     4. while (!quit) {
 *          PeekMessage drain;
 *          if (DAT_00473b6c == 0)
 *              RunMainGameLoop();    ← per-frame game tick
 *          else
 *              DXDraw::ConfirmDX6 +
 *              DXWin::DXInitialize +
 *              InitializeRaceVideoConfiguration;
 *        }                                                   → main.c:while(running) PeekMessage + td5re_frame.
 *     5. DXWin::Uninitialize + DestroyWindow                 → td5re_shutdown + Backend_Shutdown.
 *
 *   ARCH-DIVERGENCEs:
 *     a. DDraw → D3D11: original uses DXWin/DXDraw/DXInput COM stack.
 *        Port uses Backend_* + WrapperDirectDraw shim (ddraw_wrapper/).
 *     b. DXWin::ConfirmDX6 / DXDraw recreation path (DAT_00473b6c branch)
 *        has no port equivalent — D3D11 device-lost handling is via the
 *        wrapper backend instead. Functionally equivalent: rebuild
 *        graphics resources without quitting.
 *     c. g_appExref hot-fields (+0x180 quit latch, +0x184/+0x168 gates,
 *        +0x188 run flag, +0x138 shutdown callback, +0x4 hInstance,
 *        +0xc8 nCmdShow) collapsed into g_td5 + main.c's `running`.
 *     d. nCmdShow / hPrevInstance / hInstance ignored (no SDI app shell).
 *     e. FPU rounding mode is set BEFORE everything else (_RC_DOWN, pool4
 *        pilot finding) — port-only INI/log init must run under the same
 *        rounding regime as the sim core.
 *   Game-loop semantics (PeekMessage drain → game tick → loop until quit)
 *   are wire-equivalent. The 4-state FSM and per-frame logic live in
 *   td5_game_tick (= RunMainGameLoop @ 0x00442170).
 */
int td5_game_init(void) {
    /* Initialize game state machine (0x442170 entry, 0x430A90 GameWinMain setup) */
    g_td5.game_state = TD5_GAMESTATE_INTRO;
    g_td5.intro_movie_pending = g_td5.ini.skip_intro ? 0 : 1;
    g_td5.frontend_init_pending = 1;

    s_fade_accumulator = 0.0f;
    s_fade_direction_alternator = 0;
    s_post_finish_cooldown = 0;
    s_benchmark_image_load_pending = 1;
    s_benchmark_image_data = NULL;
    s_replay_mode = 0;
    s_demo_mode = 0;
    s_replay_abort_pending = 0;
    s_race_end_timer_start = 0;
    s_race_countdown_ticks = 0;
    s_race_countdown_state = 0;

    memset(s_slot_state, 0, sizeof(s_slot_state));
    memset(s_metrics, 0, sizeof(s_metrics));
    memset(s_results, 0, sizeof(s_results));
    memset(s_viewports, 0, sizeof(s_viewports));
    g_td5.total_actor_count = 0;

    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++)
        s_race_order[i] = (uint8_t)i;

    TD5_LOG_I(LOG_TAG, "Game module initialized, state=INTRO");
    return 1;
}

void td5_game_shutdown(void) {
    /* Release any lingering benchmark data */
    if (s_benchmark_image_data) {
        td5_plat_heap_free(s_benchmark_image_data);
        s_benchmark_image_data = NULL;
    }
    /* Release the benchmark sample buffer (mirrors orig's process-exit
     * cleanup of g_benchmarkSampleBuffer; safe to call without prior
     * init). */
    td5_benchmark_shutdown();
    TD5_LOG_I(LOG_TAG, "Game module shut down");
}

/* ========================================================================
 * Main tick -- one frame of RunMainGameLoop (0x442170)
 *
 * 4-state FSM: INTRO -> MENU -> RACE -> BENCHMARK
 * Called once per frame from td5re_frame().
 *
 * L5 promotion sweep audit (2026-05-18, TD5_pool0 read-only) -- the
 * 4-state FSM dispatcher is structurally faithful to orig 991 bytes
 * (0x00442170..0x0044254F). Three ARCH-DIVERGENCEs documented.
 *
 *   Per-state mapping (orig switch(g_gameState) -> port td5_game_tick):
 *
 *   case GAMESTATE_INTRO:
 *     orig: if (g_introMoviePendingFlag) {
 *             if (g_appExref+0x14C && !g_appExref+0x13C) {
 *               LogReport("Playing Movie\n");
 *               PlayIntroMovie();
 *             }
 *             g_introMoviePendingFlag = 0;
 *           }
 *           DXD3D::InitializeMemoryManagement();
 *           DXD3D::SetRenderState();
 *           ShowLegalScreens();
 *           g_gameState = GAMESTATE_MENU; (fallthrough)
 *     port: identical sequence -- intro_movie_pending guard +
 *           td5_game_play_intro_movie() (delegates to td5_fmv) +
 *           td5_render_init() (replaces D3D3 memory-manager init +
 *           render-state setup) + td5_game_show_legal_screens()
 *           (delegates to td5_fmv_show_legal_screens) + fallthrough to
 *           MENU. Behaviour-equivalent.
 *
 *   case GAMESTATE_MENU:
 *     orig: g_frontendResourceInitPending guard ->
 *           InitializeFrontendResourcesAndState();
 *           RunFrontendDisplayLoop();
 *           if (g_startRaceRequestFlag || g_startRaceConfirmFlag) {
 *             g_frontendResourceInitPending = 1; flags = 0;
 *             InitializeRaceSession(); g_gameState = RACE;
 *           }
 *           g_appExref+0x16C = 1; (frontend active mirror)
 *     port: 1:1 mapping -- frontend_init_pending +
 *           td5_frontend_init_resources, td5_frontend_display_loop,
 *           race_requested/race_confirmed flags + td5_game_init_race_session.
 *           Adds AutoRace + StartScreen handling for the INI-driven test
 *           harness (cosmetic, gated to ini.auto_race / ini.start_screen).
 *           [ARCH-DIVERGENCE: g_appExref+0x16C mirror (frontend-active
 *           flag fed back to the DX::app exref) does not exist in the
 *           port -- that exref carried DDraw/DSound capability flags and
 *           there is no consumer in the source-port equivalent. The
 *           orig +0x180 quit latch maps to g_td5.quit_requested.]
 *
 *   case GAMESTATE_RACE:
 *     orig: iVar2 = RunRaceFrame();
 *           g_appExref+0x16C = 0;
 *           if (iVar2) {
 *             dd_exref+0x1730 = 0;
 *             if (g_appExref+0x150) DXD3D::FullScreen(dd_exref+0x1690);
 *             g_gameState = (benchmark ? BENCHMARK : MENU);
 *             DXPlay::UnSync();
 *           }
 *     port: result = td5_game_run_race_frame();
 *           result=1 -> normal completion -> RaceResults screen,
 *           result=2 -> ESC quit -> MainMenu,
 *           benchmark flag routes to GAMESTATE_BENCHMARK.
 *           Behaviour-equivalent. DXPlay::UnSync analog is in
 *           td5_net_tick() teardown (the port's net layer owns its own
 *           synchronisation lifecycle).
 *           [ARCH-DIVERGENCE: orig's DXD3D::FullScreen restore-on-race-
 *           exit (gated on g_appExref+0x150 fullscreen-mode flag) is
 *           absent -- D3D11 swap-chain mode-switch is owned by the
 *           wrapper, not by the game's render-state.]
 *
 *   case GAMESTATE_BENCHMARK:
 *     orig: g_benchmarkModeActive = 0;
 *           if (g_benchmarkImageLoadPending) {
 *             DX::FOpen(FPSName)
 *             + DX::Allocate(0x50000) + DX::Allocate(0xA0000)
 *             + DX::FRead + DX::ImageProTGA;
 *             g_benchmarkImageLoadPending = 0;
 *           }
 *           IDirectDrawSurface::Lock(..., DDLOCK_NOSYSLOCK, ...) ->
 *             manual blit 640x480 16bpp pixels into back surface ->
 *             IDirectDrawSurface::Unlock + DXDraw::Flip;
 *           if (DXInputGetKBStick(0)) {
 *             DX::DeAllocate(decoded);
 *             DX::DeAllocate(raw);
 *             g_benchmarkImageLoadPending = 1;
 *             g_gameState = GAMESTATE_MENU;
 *           }
 *     port: td5_asset_load_png_to_buffer("re/assets/benchmark.png", ...)
 *           + td5_plat_render_upload_texture(0, pixels, w, h, 0)
 *           + td5_plat_present(0); polls td5_plat_input_get_keyboard()
 *           for any keypress -> back to MENU.
 *           [ARCH-DIVERGENCE: the orig's DDraw Lock + manual 16bpp
 *           per-row copy with bounds clipping (iVar4 < 0x280, iVar5 <
 *           0x4B000, /2 ptr math) does not exist in D3D11. The port
 *           uploads as a 32bpp texture and lets the swap-chain present
 *           it. Pixel format flags 0xF800/0x7E0/0x1F (5/6/5 RGB) in the
 *           orig Image_exref are obsolete; the port's PNG loader emits
 *           BGRA and the upload accepts that natively.]
 *
 *   No code edit needed. Effective level after audit: L5 +
 *   [ARCH-DIVERGENCE] (3 items above) for the DX::app+exref mirrors and
 *   the DDraw Lock/blit/Flip benchmark presentation path.
 * ======================================================================== */

/* ========================================================================
 * [STARTSCREEN WALK 2026-07-03] StartScreen nav walker.
 *
 * A direct td5_frontend_set_screen jump runs the target screen's own init but
 * SKIPS everything its parent menus do on the way there — the nav handlers'
 * side effects (e.g. Quick Race stamps game_type=0 + ConfigureGameTypeFlags,
 * td5_fe_menu.c:1066), inherited cursor visibility, flow context, return
 * screens. So a screen opened via --StartScreen=N historically displayed/
 * behaved differently from one navigated to by hand, and each difference got
 * a bespoke per-screen patch.
 *
 * The walker fixes the class: it NAVIGATES for real. Boot lands on MAIN_MENU
 * (the selftest-blessed root), then for each route step it waits for the
 * screen to become interactive, moves the keyboard focus onto the step's
 * button (td5_frontend_harness_select) and injects one ENTER through the
 * platform layer — the confirm fires through the genuine frontend_poll_input
 * path, handler side effects, sounds and all. Fallbacks: any step that times
 * out or can't find its button degrades to the legacy direct jump (WARN in
 * frontend.log). Screens with no click route (boot/net-session/post-race)
 * and the TD5RE_INJECT_POSTRACE / TD5RE_MP_SIMUL_PREVIEW preview harnesses
 * always jump direct; --StartScreenDirect=1 restores the old behaviour
 * wholesale. Button indices come from the screens' dispatch switches
 * (td5_fe_menu.c Screen_MainMenu / Screen_RaceTypeCategory / Screen_OptionsHub,
 * td5_fe_net.c connection browser, td5_fe_devscreens.c changelog).
 * ======================================================================== */
typedef struct { uint8_t at_screen; int8_t btn; } SSW_NavStep; /* btn -1 = plain ENTER */

/* Main menu buttons: 0=Race Menu 1=Quick Race 2=Two Player 3=Net Play
 * 4=Options 5=Hi-Score 6=Exit 7=Changelog (td5_fe_menu.c:1051). */
static const SSW_NavStep k_ssw_race_type[]  = { { TD5_SCREEN_MAIN_MENU, 0 } };
static const SSW_NavStep k_ssw_quick_race[] = { { TD5_SCREEN_MAIN_MENU, 1 } };
static const SSW_NavStep k_ssw_browser[]    = { { TD5_SCREEN_MAIN_MENU, 3 } };
static const SSW_NavStep k_ssw_optshub[]    = { { TD5_SCREEN_MAIN_MENU, 4 } };
static const SSW_NavStep k_ssw_hiscore[]    = { { TD5_SCREEN_MAIN_MENU, 5 } };
static const SSW_NavStep k_ssw_mp_lobby[]   = { { TD5_SCREEN_MAIN_MENU, 2 } };
static const SSW_NavStep k_ssw_changelog[]  = { { TD5_SCREEN_MAIN_MENU, 7 } };
/* Options hub rows, as actually created by Screen_OptionsHub:
 *   0=Control 1=Sound 2=Graphics 3=Multiplayer 4=Language 5=Mods 6=OK  ([round F FF] row 5)
 *
 * [STARTSCREEN OFF-BY-ONE FIX 2026-09-08] These four routes were all one row
 * too high. [CONSOLIDATION 2026-07-21] retired GAME OPTIONS (then hub row 0)
 * and every remaining row shifted up, but the route indices (and the comment
 * that justified them, which still listed a PlayerName row 0) were left as
 * they were. Net effect: --StartScreen=15 (SOUND_OPTIONS) clicked hub row 2
 * and landed on GRAPHICS OPTIONS; CONTROL landed on SOUND; DISPLAY landed on
 * MULTIPLAYER; TWO_PLAYER landed on LANGUAGE. Dev/QA harness only -- the
 * player-facing hub was always correct -- but it meant the jump-to-screen
 * harness could not reach the screen it was asked for. */
static const SSW_NavStep k_ssw_ctrl_opts[]  = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                { TD5_SCREEN_OPTIONS_HUB, 0 } };
static const SSW_NavStep k_ssw_sound_opts[] = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                { TD5_SCREEN_OPTIONS_HUB, 1 } };
static const SSW_NavStep k_ssw_disp_opts[]  = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                { TD5_SCREEN_OPTIONS_HUB, 2 } };
static const SSW_NavStep k_ssw_2p_opts[]    = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                { TD5_SCREEN_OPTIONS_HUB, 3 } };
static const SSW_NavStep k_ssw_mods[]       = { { TD5_SCREEN_MAIN_MENU, 4 },     /* [round F FF] */
                                                { TD5_SCREEN_OPTIONS_HUB, 5 } };
/* [LOW-END PERF 2026-09-12] PERFORMANCE sub-screen: hub row 2 = GRAPHICS OPTIONS,
 * then Display row 6 = the "PERFORMANCE ->" nav row (rows: 0 Display Mode, 1 VSync,
 * 2 Fogging, 3 Speed Readout, 4 Show FPS, 5 Camera Damping, 6 PERFORMANCE, 7 OK;
 * round UA moved the LIGHTING OPTIONS row under PERFORMANCE). Without this route --StartScreen=53 cannot land and the selftest screen
 * walk -- the frontend's only automated regression net -- never covers the screen. */
static const SSW_NavStep k_ssw_perf_opts[]  = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                { TD5_SCREEN_OPTIONS_HUB, 2 },
                                                { TD5_SCREEN_DISPLAY_OPTIONS, 6 } };
/* [PERF PRESETS 2026-09-29] CUSTOM PERFORMANCE is one row deeper: PERFORMANCE
 * row 4 = the "CUSTOM ->" nav row (rows: 0 AUTO-SELECT, 1 GRAPHICS QUALITY,
 * 2 LIGHTING, 3 LIGHTING OPTIONS, 4 CUSTOM, 5 OK). Same reason as the route above -- without it
 * --StartScreen=55 cannot land and the selftest screen walk skips the screen. */
static const SSW_NavStep k_ssw_perf_custom[] = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                 { TD5_SCREEN_OPTIONS_HUB, 2 },
                                                 { TD5_SCREEN_DISPLAY_OPTIONS, 6 },
                                                 { TD5_SCREEN_PERFORMANCE_OPTIONS, 4 } };
/* [round UA 2026-11-08] LIGHTING OPTIONS: PERFORMANCE row 3. */
static const SSW_NavStep k_ssw_light_opts[] = { { TD5_SCREEN_MAIN_MENU, 4 },
                                                 { TD5_SCREEN_OPTIONS_HUB, 2 },
                                                 { TD5_SCREEN_DISPLAY_OPTIONS, 6 },
                                                 { TD5_SCREEN_PERFORMANCE_OPTIONS, 3 } };
/* Race type menu: 0=Single Race (→ car selection with game_type=0). */
static const SSW_NavStep k_ssw_car_sel[]    = { { TD5_SCREEN_MAIN_MENU, 0 },
                                                { TD5_SCREEN_RACE_TYPE_MENU, 0 } };
/* [SELECT CUP PROMOTION 2026-07-27] RACE TYPE button 1 = CUP RACE -> SELECT CUP. */
static const SSW_NavStep k_ssw_select_cup[] = { { TD5_SCREEN_MAIN_MENU, 0 },
                                                { TD5_SCREEN_RACE_TYPE_MENU, 1 } };
/* Connection browser: 0=LAN GAME 1=DIRECT IP (td5_fe_net.c:624). */
static const SSW_NavStep k_ssw_lan_menu[]   = { { TD5_SCREEN_MAIN_MENU, 3 },
                                                { TD5_SCREEN_CONNECTION_BROWSER, 0 } };
static const SSW_NavStep k_ssw_direct_ip[]  = { { TD5_SCREEN_MAIN_MENU, 3 },
                                                { TD5_SCREEN_CONNECTION_BROWSER, 1 } };
/* Changelog screen: 0=PENDING TO TEST, 2=UI GUIDE (dev builds;
 * td5_fe_devscreens.c Screen_Changelog state 0 creation order). */
static const SSW_NavStep k_ssw_pending[]    = { { TD5_SCREEN_MAIN_MENU, 7 },
                                                { TD5_SCREEN_CHANGELOG, 0 } };
static const SSW_NavStep k_ssw_ui_guide[]   = { { TD5_SCREEN_MAIN_MENU, 7 },
                                                { TD5_SCREEN_CHANGELOG, 2 } };
/* UI GUIDE row 5 = MP TOOLS (Screen_UiGuide state 0 creation order:
 * standard, selector, disabled, column A, column B, MP TOOLS, BACK). */
static const SSW_NavStep k_ssw_mp_guide[]   = { { TD5_SCREEN_MAIN_MENU, 7 },
                                                { TD5_SCREEN_CHANGELOG, 2 },
                                                { TD5_SCREEN_UI_GUIDE, 5 } };
/* [CHAOS CO-OP 2026-09-30] TD5_SCREEN_CHAOS_TEAMS (55) has NO route, on purpose
 * — do not "fix" this by adding one. A faithful walk would be
 *   MAIN MENU 2 -> MP LOBBY (30) -> MP MODE VOTE (35) -> MP MODE CONFIG (36) -> 54
 * and it is unreachable by injected keypresses at step one: the lobby only
 * advances on a real per-device press-to-join edge (td5_plat_input_scan_join),
 * and the CHAOS row on MODE VOTE stays greyed until 4, 6 or 8 devices have
 * joined (frontend_chaos_mode_selectable). --StartScreen cannot fabricate pads.
 *
 * A partial route (just the lobby step) would be strictly WORSE than none: the
 * walker can never see screen 55, so it burns its full 300-frame deadline, logs
 * "stalled ... falling back to direct jump", and lands in the SAME state the
 * direct jump reaches immediately — the lobby entry clears s_mp_flow anyway, so
 * nothing is gained. Returning NULL is this walker's designed way to say "no
 * click route" (see the header comment); the log then reads
 * "StartScreen=55: direct jump (no nav route)".
 *
 * So the way in is the direct jump, which is what --StartScreen=55 already does
 * on its own; --StartScreenDirect=1 is accepted and equivalent here. On direct
 * entry the board seeds a dev FAKE ROSTER of 4 seats (chaos_screen_init in
 * td5_fe_chaos.c, dev builds only, with a "DEV: FAKE ROSTER" footer) so the
 * layout renders for a framedump. Seat CLAIMING is not reachable that way and
 * must be tested by hand with real pads — see pending_to_test.csv.
 * This matches every other MP-setup screen: 35, 36, 39 (MP TEAM SELECT) and 49
 * have no route either, and 20/39 use the same env-fabricated-roster + direct
 * jump pattern (TD5RE_MP_SIMUL_PREVIEW). */

#define SSW_ROUTE(arr) do { *out_len = (int)(sizeof(arr)/sizeof(arr[0])); return arr; } while (0)
static const SSW_NavStep *startscreen_route(int target, int *out_len)
{
    switch (target) {
    case TD5_SCREEN_RACE_TYPE_MENU:     SSW_ROUTE(k_ssw_race_type);
    case TD5_SCREEN_SELECT_CUP:         SSW_ROUTE(k_ssw_select_cup);
    case TD5_SCREEN_QUICK_RACE:         SSW_ROUTE(k_ssw_quick_race);
    case TD5_SCREEN_CONNECTION_BROWSER: SSW_ROUTE(k_ssw_browser);
    case TD5_SCREEN_OPTIONS_HUB:        SSW_ROUTE(k_ssw_optshub);
    case TD5_SCREEN_CONTROL_OPTIONS:    SSW_ROUTE(k_ssw_ctrl_opts);
    case TD5_SCREEN_SOUND_OPTIONS:      SSW_ROUTE(k_ssw_sound_opts);
    case TD5_SCREEN_DISPLAY_OPTIONS:    SSW_ROUTE(k_ssw_disp_opts);
    case TD5_SCREEN_PERFORMANCE_OPTIONS: SSW_ROUTE(k_ssw_perf_opts);  /* [LOW-END PERF] */
    case TD5_SCREEN_LIGHTING_OPTIONS:    SSW_ROUTE(k_ssw_light_opts); /* [round UA] */
    case TD5_SCREEN_PERFORMANCE_CUSTOM: SSW_ROUTE(k_ssw_perf_custom); /* [PERF PRESETS] */
    case TD5_SCREEN_TWO_PLAYER_OPTIONS: SSW_ROUTE(k_ssw_2p_opts);
    case TD5_SCREEN_MODS:               SSW_ROUTE(k_ssw_mods);      /* [round F FF] */
    case TD5_SCREEN_CAR_SELECTION:      SSW_ROUTE(k_ssw_car_sel);
    case TD5_SCREEN_HIGH_SCORE:         SSW_ROUTE(k_ssw_hiscore);
    case TD5_SCREEN_MP_LOBBY:           SSW_ROUTE(k_ssw_mp_lobby);
    case TD5_SCREEN_LAN_MENU:           SSW_ROUTE(k_ssw_lan_menu);
    case TD5_SCREEN_DIRECT_CONNECT:     SSW_ROUTE(k_ssw_direct_ip);
    case TD5_SCREEN_CHANGELOG:          SSW_ROUTE(k_ssw_changelog);
    case TD5_SCREEN_PENDING_TEST:       SSW_ROUTE(k_ssw_pending);
#ifndef TD5RE_RELEASE
    case TD5_SCREEN_UI_GUIDE:           SSW_ROUTE(k_ssw_ui_guide);
    case TD5_SCREEN_MP_GUIDE:           SSW_ROUTE(k_ssw_mp_guide);
#endif
    default: *out_len = 0; return NULL;   /* no route — direct jump */
    }
}
#undef SSW_ROUTE

static struct {
    int active;
    const SSW_NavStep *route;
    int len, pos;
    int target;
    int frames;          /* frames since walk start */
    int step_deadline;   /* frames value at which the current wait times out */
    int key_release_at;  /* frames value to release the injected ENTER (0 = none) */
    int clicked_wait;    /* clicked the current step; waiting to leave its screen */
    int click_frame;
    int settle;          /* frames the screen has been interactive before we click */
    int retries;
} s_ssw;

static void startscreen_walk_finish(void)
{
    if (s_ssw.key_release_at) td5_plat_input_inject_key(0x1C, 0);
    td5_frontend_harness_force_input(0);
    s_ssw.active = 0;
}

static void startscreen_walk_begin(int target, const SSW_NavStep *route, int len)
{
    memset(&s_ssw, 0, sizeof(s_ssw));
    s_ssw.active = 1;
    s_ssw.route  = route;
    s_ssw.len    = len;
    s_ssw.target = target;
    s_ssw.step_deadline = 300;
    td5_frontend_harness_force_input(1);
    td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
    TD5_LOG_I(LOG_TAG, "StartScreen=%d: nav-walking %d step(s) from MAIN_MENU "
              "(StartScreenDirect=1 for the legacy direct jump)", target, len);
}

static void startscreen_walk_tick(void)
{
    TD5_ScreenIndex cur = td5_frontend_get_screen();
    s_ssw.frames++;

    if (s_ssw.key_release_at && s_ssw.frames >= s_ssw.key_release_at) {
        td5_plat_input_inject_key(0x1C, 0);
        s_ssw.key_release_at = 0;
    }

    if ((int)cur == s_ssw.target) {
        TD5_LOG_I(LOG_TAG, "StartScreen walk: reached screen %d via real "
                  "navigation in %d frames", s_ssw.target, s_ssw.frames);
        startscreen_walk_finish();
        return;
    }

    if (s_ssw.frames > s_ssw.step_deadline) {
        TD5_LOG_W(LOG_TAG, "StartScreen walk: stalled at screen %d (step %d/%d) "
                  "— falling back to direct jump to %d",
                  (int)cur, s_ssw.pos, s_ssw.len, s_ssw.target);
        startscreen_walk_finish();
        td5_frontend_set_screen((TD5_ScreenIndex)s_ssw.target);
        return;
    }

    if (s_ssw.pos >= s_ssw.len) return;   /* all clicked; waiting for target */

    {
        const SSW_NavStep *st = &s_ssw.route[s_ssw.pos];
        if ((int)cur == (int)st->at_screen) {
            if (s_ssw.clicked_wait) {
                /* Still on the step's screen after the click — either the
                 * slide-out is playing (fine) or the confirm edge was lost
                 * (e.g. it landed on a stabilize state). Retry twice. */
                if (s_ssw.frames - s_ssw.click_frame > 120 && s_ssw.retries < 2) {
                    s_ssw.retries++;
                    s_ssw.clicked_wait = 0;
                    s_ssw.settle = 0;
                    TD5_LOG_W(LOG_TAG, "StartScreen walk: confirm lost on step "
                              "%d, retry %d", s_ssw.pos, s_ssw.retries);
                }
            }
            if (!s_ssw.clicked_wait && td5_frontend_harness_ready()) {
                /* Give the screen a few frames past anim-complete: several
                 * screens run 1-2 stabilize states before reading input, and
                 * an ENTER edge that lands there is consumed unseen. */
                if (s_ssw.settle < 6) { s_ssw.settle++; return; }
                if (st->btn >= 0 && !td5_frontend_harness_select(st->btn)) {
                    TD5_LOG_W(LOG_TAG, "StartScreen walk: button %d missing on "
                              "screen %d — direct jump to %d",
                              st->btn, (int)cur, s_ssw.target);
                    startscreen_walk_finish();
                    td5_frontend_set_screen((TD5_ScreenIndex)s_ssw.target);
                    return;
                }
                td5_plat_input_inject_key(0x1C, 1);
                s_ssw.key_release_at = s_ssw.frames + 3;
                s_ssw.clicked_wait   = 1;
                s_ssw.click_frame    = s_ssw.frames;
                TD5_LOG_I(LOG_TAG, "StartScreen walk: step %d/%d — clicking "
                          "button %d on screen %d", s_ssw.pos + 1, s_ssw.len,
                          st->btn, (int)cur);
            }
        } else if (s_ssw.clicked_wait) {
            /* Left the step's screen — the click landed. Next step. */
            s_ssw.pos++;
            s_ssw.clicked_wait  = 0;
            s_ssw.settle        = 0;
            s_ssw.retries       = 0;
            s_ssw.step_deadline = s_ssw.frames + 300;
        }
        /* else: transition frames between screens — the deadline guards. */
    }
}

int td5_game_tick(void) {
    /* Scripted-input harness clock ([Trace] InputScript) — one tick per
     * rendered frame across every game state; inert when no script loaded. */
    td5_inputscript_frame_tick();

    /* Self-test director (dev builds; inert unless [SelfTest] Enabled=1).
     * Runs before the state switch so it can observe MENU/RACE transitions
     * and re-arm auto_race between scripted scenarios. */
    td5_selftest_tick();

    /* Live-control MCP transport (dev builds; inert unless [Control] Enabled=1).
     * Drains queued external commands on the main thread — right beside the
     * self-test director so it observes the same MENU/RACE transitions. */
    td5_control_tick();
#ifndef TD5RE_RELEASE
    /* end_race is inverted (control can't include td5_game.h): perform the
     * abort here where the mutator is in scope. Guarded because the mutator
     * itself is compiled out of release. */
    if (td5_control_take_end_race_request())
        td5_game_selftest_end_race();
#endif

    /* Poll network subsystem (discovery, connection management) */
    td5_net_tick();

    /* [SCENERY STREAMING] Main-thread half of the scenery worker: notices when
     * it has finished and runs the four table-walking passes InitRace normally
     * does at step 8 (they ran at load against an empty table). Inert unless a
     * generated track is streaming. */
    td5_tgstream_tick();
    /* [GEO FREE ROAM F3] Main-thread half of the roam tile stream: install what the
     * worker loaded / built / baked (budgeted per frame), request, unload. Inert
     * outside a streamed roam session. */
    td5_roam_stream_tick();

    switch (g_td5.game_state) {

    /* ------------------------------------------------------------------
     * GAMESTATE_INTRO (0): Play intro movie, init render, show legals,
     * then fall through to MENU.
     * ------------------------------------------------------------------ */
    case TD5_GAMESTATE_INTRO:
        /* Step 1: Play intro movie if pending and capable */
        if (g_td5.intro_movie_pending) {
            td5_game_play_intro_movie();
            if (g_td5.quit_requested) return 1;
            g_td5.intro_movie_pending = 0;
        }

        /* Step 2: Initialize render memory management and state */
        td5_render_init();

        /* Step 3: Show legal / splash screens (skip if SkipIntro is set) */
        if (!g_td5.ini.skip_intro)
            td5_game_show_legal_screens();

        /* Step 4: Transition to MENU (fallthrough) */
        TD5_LOG_I(LOG_TAG, "State transition: %s -> %s",
                  td5_game_state_name(TD5_GAMESTATE_INTRO),
                  td5_game_state_name(TD5_GAMESTATE_MENU));
        g_td5.game_state = TD5_GAMESTATE_MENU;
        /* FALLTHROUGH */

    /* ------------------------------------------------------------------
     * GAMESTATE_MENU (1): Frontend resource init, display loop, race
     * start detection.
     * ------------------------------------------------------------------ */
    case TD5_GAMESTATE_MENU:
        /* Initialize frontend resources if pending */
        if (g_td5.frontend_init_pending) {
            td5_frontend_init_resources();
            g_td5.frontend_init_pending = 0;
        }

        /* [round F FC item 4] lighting benchmark: launches its race through AutoRace below, lands the
         * frontend back where it was afterwards, and arms the first-boot run */
        td5_rt_bench_menu_tick();

        /* AutoRace: skip frontend, set up race from INI and go straight to loading */
        if (g_td5.ini.auto_race && !g_td5.race_requested) {
            td5_frontend_auto_race_setup();
            g_td5.ini.auto_race = 0;  /* one-shot: don't re-trigger after race ends */
        }

        /* StartScreen: go to a specific screen on first frontend entry.
         * Fires once after resources are ready; ignored when AutoRace consumed
         * the boot slot above.  -1 = normal flow.
         * [STARTSCREEN WALK 2026-07-03] Default path now NAVIGATES to the
         * target through its real parent-menu chain (see the walker above) so
         * the screen displays/behaves exactly as if reached by hand. Direct
         * jump remains for: StartScreenDirect=1, screens with no click route,
         * and the preview harnesses whose fabricated context a walk would
         * clobber. */
        if (g_td5.ini.start_screen >= 0 && g_td5.ini.start_screen < TD5_SCREEN_COUNT) {
            int ss_target = g_td5.ini.start_screen;
            int ss_direct = g_td5.ini.start_screen_direct ? 1 : 0;
            TD5_LOG_I(LOG_TAG, "StartScreen=%d: going to screen %d",
                      ss_target, ss_target);
            /* Natural flow runs init_resources via Screen_LocalizationInit.
             * StartScreen bypasses that; load resources directly so fonts,
             * the white fallback page, and the bg gallery are present on
             * the first tick of the target screen. Idempotent: each loader
             * has an internal guard. */
            td5_frontend_init_resources();
#ifndef TD5RE_RELEASE
            /* Post-race preview harness: when TD5RE_INJECT_POSTRACE is set and
             * the jump targets a post-race screen (23..27), fabricate a finished
             * race so the screen renders real data instead of all-zero columns.
             * Must run BEFORE the screen's case-0 (next display-loop tick) reads
             * the result statics. See td5_game_inject_demo_results. */
            if (ss_target >= TD5_SCREEN_HIGH_SCORE &&
                ss_target <= TD5_SCREEN_CUP_WON) {
                const char *inj = getenv("TD5RE_INJECT_POSTRACE");
                if (inj && inj[0] && inj[0] != '0') {
                    td5_game_inject_demo_results();
                    ss_direct = 1;   /* fabricated context — don't re-walk it */
                    TD5_LOG_I(LOG_TAG, "StartScreen=%d: injected demo post-race "
                              "results (TD5RE_INJECT_POSTRACE)", ss_target);
                }
            }
            /* [layout preview harness 2026-06-29] TD5RE_MP_SIMUL_PREVIEW=N with
             * StartScreen=20 (CAR_SELECTION) jumps straight to the N-player
             * simultaneous car-select grid so the split-screen pane layout can be
             * screenshotted without N controllers. See frontend_mp_simul_preview_setup.
             * [CUP TEAM ROSTER 2026-07-04] Also honoured for StartScreen=39
             * (MP_TEAM_SELECT): slot 0 becomes the host, slots 1..N-1 become dev
             * "ADD AI PLAYER" bots (team_select_slot_is_ai's existing dev-bot
             * branch already treats them as AI opponents), so the roster box +
             * AI skill-slider layout can be screenshotted without N controllers
             * or a real cup AI-opponent count. */
            if (ss_target == TD5_SCREEN_CAR_SELECTION ||
                ss_target == TD5_SCREEN_MP_TEAM_SELECT) {
                const char *mpv = getenv("TD5RE_MP_SIMUL_PREVIEW");
                if (mpv && mpv[0]) {
                    extern void frontend_mp_simul_preview_setup(int);
                    frontend_mp_simul_preview_setup(atoi(mpv));
                    ss_direct = 1;   /* fabricated MP grid — don't re-walk it */
                }
            }
#endif
            {
                int ss_route_len = 0;
                const SSW_NavStep *ss_route =
                    startscreen_route(ss_target, &ss_route_len);
                if (ss_direct || !ss_route) {
                    td5_frontend_set_screen((TD5_ScreenIndex)ss_target);
                    TD5_LOG_I(LOG_TAG, "StartScreen=%d: direct jump (%s)",
                              ss_target,
                              g_td5.ini.start_screen_direct ? "StartScreenDirect=1"
                              : (ss_direct ? "preview harness" : "no nav route"));
                } else {
                    startscreen_walk_begin(ss_target, ss_route, ss_route_len);
                }
            }
            g_td5.ini.start_screen = -1;  /* one-shot */
        }

        /* StartScreen nav walker: one step per frontend frame while active. */
        if (s_ssw.active)
            startscreen_walk_tick();

        /* Run one frame of the frontend display loop */
        td5_frontend_display_loop();

        /* Check if a race was requested */
        if (g_td5.race_requested || g_td5.race_confirmed) {
            g_td5.frontend_init_pending = 1;   /* re-init frontend on return */
            g_td5.race_confirmed = 0;
            g_td5.race_requested = 0;

            /* Heavy synchronous race session init (loading screen shown inside) */
            td5_game_init_race_session();

            TD5_LOG_I(LOG_TAG, "State transition: %s -> %s",
                      td5_game_state_name(TD5_GAMESTATE_MENU),
                      td5_game_state_name(TD5_GAMESTATE_RACE));
            g_td5.game_state = TD5_GAMESTATE_RACE;
            return 0;
        }
        break;

    /* ------------------------------------------------------------------
     * GAMESTATE_RACE (2): Run one race frame. On completion, transition
     * to MENU or BENCHMARK.
     * ------------------------------------------------------------------ */
    case TD5_GAMESTATE_RACE: {
        int result = td5_game_run_race_frame();
        if (result == 3) {
            /* [REWORK 2026-06-05/S15] Pause-menu RESTART RACE: the fade-out in
             * run_race_frame already released race resources; re-init the SAME
             * race session (reads track/car/opponents/laps/direction straight
             * from g_td5, all unchanged) and stay in RACE. Mirrors the
             * menu->race entry path's init call without rebuilding the AI
             * schedule, so opponents/track/laps are identical. */
            TD5_LOG_I(LOG_TAG, "Pause RESTART RACE: re-initializing race session (same params)");
            s_race_reinit_is_restart = 1;   /* [R14 GENPERF] auto track keeps its seed */
            td5_game_init_race_session();
            g_td5.game_state = TD5_GAMESTATE_RACE;
            return 0;
        }
        if (result != 0) {
            /* Race is over. Determine next state.
             * result=1: normal race completion (fade finished) -> results screen
             * result=2: ESC/pause menu exit -> main menu */

            /* [round Y YH item 9] A RaceTraceMaxSimTicks run whose race FINISHED before the
             * cap (1-lap AI races on Newcastle / Courmayeur end at sim tick ~2400) sat on
             * the results screen forever: the cap is only tested inside the race frame, so
             * the harness killed the process and lost the unflushed logs. Quit cleanly here.
             * TD5RE_TRACE_CAP_QUIT_ON_FINISH=0 keeps the old behaviour. */
            td5_ai_line_stats_report(result == 1 ? "finish" : "exit");   /* [round Z ZC] DEV stats */
            if (result == 1 && g_td5.ini.race_trace_max_sim_ticks > 0 &&
                td5_env_flag_on("TD5RE_TRACE_CAP_QUIT_ON_FINISH")) {
                TD5_LOG_I(LOG_TAG, "Race finished at sim tick %d before RaceTraceMaxSimTicks=%d -> quit",
                          (int)g_td5.simulation_tick_counter, g_td5.ini.race_trace_max_sim_ticks);
                td5_trace_shutdown();
                g_td5.quit_requested = 1;
            }

            /* [REPLAY RESULTS PRESERVE 2026-06-27] If the race that just ended was
             * a View Replay, restore the real race results captured at replay-init
             * so the results / cup-standings screen shows the genuine outcome (not
             * the replay's partial result), and clear the replay flags so the next
             * race is treated as a normal race. */
            const int was_replay = s_replay_mode;   /* [round F FB] a city race's replay goes back to its results */
            if (s_replay_results_saved) {
                restore_replay_results_snapshot();
                td5_game_set_replay_mode(0);
                td5_input_set_replay_mode(0);
                td5_input_set_playback_active(0);
                TD5_LOG_I(LOG_TAG, "Replay ended (result=%d) -> real results restored, replay flags cleared", result);
            }

            /* [GEO FREE ROAM F2-A] leaving free roam (pause menu "LEAVE FREE ROAM", or END
             * RACE NOW) goes back to the geo selector the player came from: no results screen */
            if (td5_roam_active()) {
                /* [round VE] a FINISHED city race (roam_check_completion) ends like a normal race: the
                 * results screen and its post-race menu, which re-arms the route for RACE AGAIN */
                const int roam_results = (result == 1 && s_roam_finish_results) || was_replay;
                s_roam_finish_results = 0;
                td5_roam_end();
                g_td5.game_state = TD5_GAMESTATE_MENU;
                if (roam_results) {
                    TD5_LOG_I(LOG_TAG, "Race finished (free roam race) -> results screen");
                    frontend_roam_postrace_begin();
                    td5_frontend_set_screen(TD5_SCREEN_RACE_RESULTS);
                    return 0;
                }
                TD5_LOG_I(LOG_TAG, "Race exited (result=%d) -> leave free roam -> geo selector", result);
                td5_frontend_set_screen(td5_frontend_roam_origin_screen());   /* [roam QA] map or FREE ROAM setup */
                return 0;
            }

            if (g_td5.benchmark_active) {
                /* [CONFIRMED @ 0x00428D80 WriteBenchmarkResultsTgaReport]:
                 * orig RunRaceFrame calls this on race-end when benchmark
                 * mode is active.  Port emits a portable plain-text
                 * report (ARCH-DIVERGENCE: no DDraw TGA glyph blit). */
                td5_benchmark_write_report(NULL);
                TD5_LOG_I(LOG_TAG, "State transition: %s -> %s",
                          td5_game_state_name(TD5_GAMESTATE_RACE),
                          td5_game_state_name(TD5_GAMESTATE_BENCHMARK));
                g_td5.game_state = TD5_GAMESTATE_BENCHMARK;
            } else {
                g_td5.game_state = TD5_GAMESTATE_MENU;
                if (result == 4) {
                    /* [S31] BACK TO LOBBY -- the frontend picks the lobby this
                     * race was launched from (net / local MP / main menu). */
                    TD5_LOG_I(LOG_TAG, "Race exited -> back to lobby");
                    td5_frontend_return_to_lobby();
                } else if (result == 2) {
                    /* ESC quit OR a net lockstep loss -> leave the session. A
                     * genuine connection loss (host quit / timeout / dropped link)
                     * shows the CONNECTION LOST notice; a deliberate ESC goes
                     * straight to the main menu. [2026-06-19] */
                    int net_lost = g_td5.network_active && td5_net_is_connection_lost();
                    TD5_LOG_I(LOG_TAG, "Race aborted -> %s",
                              net_lost ? "connection-lost notice" : "main menu");
                    td5_frontend_leave_net_session();
                    if (net_lost)
                        td5_frontend_show_net_disconnect("Lost connection to the host");
                    else
                        td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                } else if (s_demo_mode) {
                    /* [ATTRACT DEMO 2026-06-25] A demo race that runs to a natural
                     * finish goes straight back to the main menu — NO results screen
                     * (an attract demo never shows standings). ESC during the demo
                     * already returns via the result==2 path above; this handles the
                     * AI-driven race actually reaching the finish. Clear the demo flag
                     * so the menu is in a normal state (the next race launch re-clears
                     * it via frontend_init_race_schedule anyway). */
                    TD5_LOG_I(LOG_TAG, "Demo race finished -> main menu (no results)");
                    td5_game_set_demo_mode(0);
                    td5_frontend_set_screen(TD5_SCREEN_MAIN_MENU);
                } else {
                    /* Normal race finish — go to race results screen */
                    TD5_LOG_I(LOG_TAG, "Race finished -> results screen");
                    td5_frontend_set_screen(TD5_SCREEN_RACE_RESULTS);
                }
            }
            return 0;
        }
        break;
    }

    /* ------------------------------------------------------------------
     * GAMESTATE_BENCHMARK (3): Display benchmark TGA, wait for keypress,
     * return to MENU.
     * ------------------------------------------------------------------ */
    case TD5_GAMESTATE_BENCHMARK: {
        g_td5.benchmark_active = 0;

        /* Load and display benchmark results TGA if pending */
        if (s_benchmark_image_load_pending) {
            /*
             * Original loads FPSName_exref TGA file:
             *   alloc 0x50000 for raw data + 0xA0000 for decoded pixels,
             *   decode via DX::ImageProTGA, blit 640x480 to primary surface.
             *
             * Source port: load the TGA through the asset pipeline and
             * present it via the platform render clear + present path.
             */
            void *bm_pixels = NULL;
            int bm_w = 0, bm_h = 0;
            if (td5_asset_load_png_to_buffer("re/assets/benchmark.png",
                                              TD5_COLORKEY_NONE, &bm_pixels, &bm_w, &bm_h)) {
                td5_plat_render_upload_texture(0, bm_pixels, bm_w, bm_h, 0);
                td5_plat_present(0);
                free(bm_pixels);
            } else {
                TD5_LOG_W(LOG_TAG, "benchmark.png not found");
            }
            s_benchmark_image_load_pending = 0;
        }

        /* Poll for any keypress to dismiss */
        const uint8_t *kb = td5_plat_input_get_keyboard();
        if (kb) {
            for (int k = 0; k < 256; k++) {
                if (kb[k]) {
                    /* Keypress detected: return to MENU */
                    s_benchmark_image_load_pending = 1;
                    TD5_LOG_I(LOG_TAG, "State transition: %s -> %s",
                              td5_game_state_name(TD5_GAMESTATE_BENCHMARK),
                              td5_game_state_name(TD5_GAMESTATE_MENU));
                    g_td5.game_state = TD5_GAMESTATE_MENU;
                    break;
                }
            }
        }
        break;
    }

    default:
        TD5_LOG_E(LOG_TAG, "Unknown game state %d", g_td5.game_state);
        g_td5.game_state = TD5_GAMESTATE_MENU;
        break;
    }

    return g_td5.quit_requested;
}

/* ========================================================================
 * State Machine Accessors
 * ======================================================================== */

void td5_game_set_state(TD5_GameState state) {
    g_td5.game_state = state;
}

TD5_GameState td5_game_get_state(void) {
    return g_td5.game_state;
}

static TD5_Actor *td5_game_local_player_actor(void);  /* defined below */

/* [round F FC item 4] The pause-menu QUIT TO MENU sequence without the menu, in every build: the lighting
 * benchmark (td5_rt_bench.c) leaves its measuring race with it. Same recipe as the selftest's exit below. */
void td5_game_request_race_exit(void)
{
    if (g_td5.game_state != TD5_GAMESTATE_RACE) return;
    if (s_pause_exit_pending) return;   /* exit already in flight */
    TD5_Actor *pl = td5_game_local_player_actor();
    s_pause_menu_active = 0;
    s_pause_exit_pending = 1;
    s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
    td5_game_begin_fade_out(0);
    TD5_LOG_I(LOG_TAG, "race exit requested by code (fade-out started)");
}

#ifndef TD5RE_RELEASE

/* [SELFTEST 2026-07-02] Programmatic race exit for the self-test director:
 * the pause-menu QUIT TO MENU sequence without the menu (same recipe the
 * net-lockstep-failure path uses) — fade out, release resources when the
 * fade completes, run_race_frame returns 2, FSM goes back to MENU. */
void td5_game_selftest_end_race(void)
{
    if (g_td5.game_state != TD5_GAMESTATE_RACE) return;
    if (s_pause_exit_pending) return;   /* exit already in flight */
    TD5_Actor *pl = td5_game_local_player_actor();
    s_pause_menu_active = 0;
    s_pause_exit_pending = 1;
    s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
    td5_game_begin_fade_out(0);
    TD5_LOG_I(LOG_TAG, "selftest: forced race exit (fade-out started)");
}
#endif

int td5_game_get_player_lap(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return (int)s_metrics[slot].checkpoint_index;
}

/* Live forward-progress span index (actor +0x82) for a slot, or 0 when out of
 * range / no actor. Used by the race-results table to estimate a still-racing
 * car's finish time from its pace (remaining spans / average pace). */
int td5_game_get_slot_span(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    TD5_Actor *a = td5_game_get_actor(slot);
    return a ? (int)a->track_span_normalized : 0;
}

/* Car heaviness (Q8, 0x100 = median; higher = heavier), for physics-comparison
 * scenarios. car_definition_ptr +0x88 is int16 INVERSE-mass (higher = lighter);
 * td5cp_heaviness_q8 maps it. 0 if the slot has no car bound. Read-only. */
int td5_game_get_slot_heaviness_q8(int slot)
{
    TD5_Actor *a;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    a = td5_game_get_actor(slot);
    if (!a || !a->car_definition_ptr) return 0;
    {
        int16_t inv_mass = *(const int16_t *)((const char *)a->car_definition_ptr
                                              + TD5CP_OFF_COLLISION_MASS);
        return (int)td5cp_heaviness_q8(inv_mass);
    }
}

/* Power-to-weight ACCEL score = drive torque * inverse-mass (mirrors the MORE
 * STATS ACCEL figure in td5_fe_carstats.c; higher = accelerates harder).
 * Runtime torque lives at tuning_data_ptr +0x68 (== carparam file 0xF4),
 * inv_mass at car_definition_ptr +0x88. 0 if no car/tuning bound. Read-only. */
int td5_game_get_slot_accel(int slot)
{
    TD5_Actor *a;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    a = td5_game_get_actor(slot);
    if (!a || !a->car_definition_ptr || !a->tuning_data_ptr) return 0;
    {
        int16_t inv_mass = *(const int16_t *)((const char *)a->car_definition_ptr
                                              + TD5CP_OFF_COLLISION_MASS);
        int16_t torque   = *(const int16_t *)((const char *)a->tuning_data_ptr + 0x68);
        if (inv_mass <= 0) inv_mass = 1;
        return (int)((int32_t)torque * (int32_t)inv_mass);
    }
}

/* Monotonic cumulative track progress = lap * ring + folded span. Unlike the
 * folded track_span_normalized (which resets to ~0 each lap), this keeps
 * rising, so a real track-walker WARP shows as a mid-lap DROP while the legit
 * lap-wrap (span resets, lap increments) keeps the product climbing. Circuit
 * only: on a P2P/checkpoint track the "lap" counter is a checkpoint index and
 * the ring is a sentinel, so fall back to the folded span. 0 if no actor. */
int td5_game_get_slot_progress(int slot)
{
    TD5_Actor *a;
    int ring, lap;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    a = td5_game_get_actor(slot);
    if (!a) return 0;
    ring = td5_track_get_ring_length();
    if (ring <= 0 || ring >= 9000)          /* no track / P2P sentinel */
        return (int)a->track_span_normalized;
    lap = td5_game_get_player_lap(slot);
    if (lap < 0) lap = 0;
    return lap * ring + (int)a->track_span_normalized;
}

/* Signed per-tick climb rate (world_pos.y - prev_frame_y_position, 24.8 fixed):
 * >0 = climbing (uphill), <0 = descending, ~0 = flat/stopped. Same terrain
 * delta the slope-decel physics reacts to; lets a scenario know WHEN a car is
 * on an uphill. 0 if no actor. Read-only. */
int td5_game_get_slot_climb(int slot)
{
    TD5_Actor *a;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    a = td5_game_get_actor(slot);
    if (!a) return 0;
    return (int)(a->world_pos.y - a->prev_frame_y_position);
}

/* Returns cumulative race timer ticks (30/sec) for lap_index 0,
 * or the split time for lap_index 1-9. Used by HUD. */
int32_t td5_game_get_race_timer(int slot, int lap_index)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (lap_index == 0) return s_metrics[slot].cumulative_timer;
    if (lap_index >= 1 && lap_index <= 9)
        return (int32_t)s_metrics[slot].lap_split_times[lap_index - 1];
    return 0;
}

/* ========================================================================
 * Race results / metrics accessors (for td5_frontend.c post-race screen)
 * [CONFIRMED @ 0x0048d988] s_results mirrors original ResultsTable at that addr
 * [CONFIRMED @ 0x40AAD0 / 0x40AB80] sort functions populate final_position
 * ======================================================================== */

/* Race-results accessors.
 *
 * Normally s_results is populated by build_results_table() when the race
 * completes naturally (all racers finished). If the player quits / DNFs,
 * build_results_table never runs and s_results stays zero — but the
 * underlying s_metrics has been ticked the whole race. Fall back to the
 * raw metric so Screen_RaceResults' View Race Data path shows the
 * actual run instead of all "-" / 0. */

/* Returns the primary_metric (finish time ticks) for a given slot.
 * 0 = not finished or out-of-range. [CONFIRMED: g_raceFinalResultsSlot0_primaryMetric = primary base] */
int32_t td5_game_get_result_primary(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    int32_t v = s_results[slot].primary_metric;
    if (v == 0) v = s_metrics[slot].post_finish_metric_base;
    return v;
}

/* Returns the secondary_metric (accumulated score/points) for a given slot.
 * [CONFIRMED: DAT_0048d98c = secondary base] */
int32_t td5_game_get_result_secondary(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    int32_t v = s_results[slot].secondary_metric;
    if (v == 0) v = s_metrics[slot].accumulated_score;
    return v;
}

/* Returns the top_speed for a given slot (in internal units).
 * [CONFIRMED: results entry +0x18 = top_speed]
 *
 * [FIX 2026-05-25 hud-metrics; orig 0x004066E2 / 0x00422061]
 *   ActorRaceMetric.top_speed has ZERO writers in the port (dead field).
 *   Orig BuildResultsTable @ 0x0040A8C0 reads peak from actor +0x330
 *   (psVar7[0x155]) and orig results-screen @ 0x00422061 reads from
 *   accumulated_distance / timing_frame_counter table separately.
 *   The actual peak-speed accumulator IS populated on actor->peak_speed
 *   (+0x330) by td5_physics_update_vehicle_actor:1015. Fall back to the
 *   live actor field so the HUD shows the correct value even when the
 *   stale s_metrics/s_results pair is zero. */
int32_t td5_game_get_result_top_speed(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    int32_t v = (int32_t)s_results[slot].top_speed;
    if (v == 0) v = (int32_t)s_metrics[slot].top_speed;
    if (v == 0) {
        TD5_Actor *actor = td5_game_get_actor(slot);
        if (actor) v = (int32_t)actor->peak_speed;
    }
    return v;
}

/* [#10] Per-racer extended telemetry accessor for the post-race summary screen.
 * Thin forwarder to the physics-owned g_race_metrics[] array (collisions, air
 * time, drifts, plus a running top/avg from planar velocity). NULL out of range. */
const TD5_RaceMetrics *td5_game_get_metrics(int slot)
{
    return td5_physics_get_metrics(slot);
}

/* Returns the average speed accumulator (raw) for a given slot.
 * Port uses s_metrics.average_speed_raw for the actor avg speed.
 * [CONFIRMED: DAT_0048d994 in ScreenPostRaceNameEntry case 4]
 *
 * [FIX 2026-05-25 hud-metrics; orig 0x0040672B/0x00422001]
 *   ActorRaceMetric.average_speed_raw has ZERO writers in the port (dead
 *   field). Orig actor +0x332 (average_speed_metric) IS populated by
 *   td5_physics_update_vehicle_actor:1032 as
 *     accumulated_distance / timing_frame_counter.
 *   Fall back to the live actor field so the HUD avg-speed reading is
 *   non-zero even when build_results_table never ran (DNF/quit). */
int32_t td5_game_get_result_avg_speed(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    int32_t v = s_metrics[slot].average_speed_raw;
    if (v == 0) {
        TD5_Actor *actor = td5_game_get_actor(slot);
        if (actor) v = (int32_t)actor->average_speed_metric;
    }
    return v;
}

/* Returns the highest (best) position achieved during the race for slot.
 * [CONFIRMED @ 0x00422216 DrawRaceDataSummaryPanel reads actor+0x380 grip_reduction]
 *
 * The orig overloads actor +0x380 as the running MIN of race_position
 * observed during the race; UpdateVehicleActor @ 0x00406823 clamps
 *   grip_reduction = min(grip_reduction, race_position)
 * so the field naturally tracks "best position ever seen".
 *
 * [FIX 2026-05-25 hud-metrics; orig 0x00422216]
 *   Port's frontend previously printed "-" placeholder for HIGHEST_POSITION;
 *   wire it to actor->grip_reduction. Returns 0-based (0 = 1st place);
 *   caller adds +1 for display. */
int td5_game_get_highest_position(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    TD5_Actor *actor = td5_game_get_actor(slot);
    if (!actor) return -1;
    return (int)actor->grip_reduction;
}

/* Returns wanted_kills (cop-chase arrests) for slot.
 * [CONFIRMED @ 0x0040AA0F BuildResultsTable: psVar7[0x17f] = actor+0x384]
 *
 * Orig stores arrest count in actor->special_encounter_state (+0x384),
 * incremented by td5_ai_wanted_cop_hit on first-hit branch (port
 * td5_ai.c:447 after 2026-05-24 OVERSIGHT fix).
 *
 * [FIX 2026-05-25 hud-metrics; orig 0x0040AA0F]
 *   Port's frontend previously printed "0" placeholder for ARRESTS; wire
 *   it to the actor field directly (matches orig BuildResultsTable read).
 *   ActorRaceMetric.wanted_kills has ZERO writers (dead field). */
int td5_game_get_wanted_kills(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    int32_t v = (int32_t)s_results[slot].wanted_kills;
    if (v == 0) v = (int32_t)s_metrics[slot].wanted_kills;
    if (v == 0) {
        TD5_Actor *actor = td5_game_get_actor(slot);
        if (actor) v = actor->special_encounter_state & 0xFF;
    }
    return v;
}

/* Cop-chase scoring (port wiring for fields the HUD/results read).
 *
 * [FIX 2026-05-30 cop-chase] td5_ai_wanted_cop_hit previously accumulated
 * private write-only counters that nothing displayed, so the cop-chase score
 * and bust count never appeared. The original AwardWantedDamageScore @
 * 0x0043D690 awards ram points to the player/cop at gap_01f8+0xD0 (=actor
 * +0x2C8, the same field the speed bonus uses, mirrored here by
 * accumulated_score) and counts busts in the field BuildResultsTable reads
 * back (actor+0x384, special_encounter_state). Wire both. Awarded to the
 * player/cop (slot 0 = the wanted-scoring actor). */
void td5_game_add_wanted_score(int slot, int points)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    s_metrics[slot].accumulated_score += points;
    TD5_Actor *a = td5_game_get_actor(slot);
    if (a) a->clean_driving_score += points;   /* mirror orig +0x2C8 */
}

void td5_game_add_wanted_kill(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    s_metrics[slot].wanted_kills++;
    /* Mirror into actor+0x384 (the low byte is the bust count read by
     * BuildResultsTable @ 0x0040AA0F). Safe in cop chase: the special-
     * encounter system is disabled (gSpecialEncounterEnabled=0). */
    TD5_Actor *a = td5_game_get_actor(slot);
    if (a) a->special_encounter_state++;
}

/* [MP COP CHASE results 2026-06-25] Stamp the time (race-timer ticks) at which a
 * suspect was arrested. Called once at the bust transition. Idempotent: only the
 * FIRST arrest stamps (a re-call keeps the original time). Stores a non-zero
 * value so the results screen distinguishes "arrested" (>0, formatted MM:SS.cc)
 * from "finished un-arrested" (0, shown as '-'). */
void td5_game_set_arrest_time(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    if (s_arrest_time[slot] != 0) return;                 /* already stamped */
    int32_t t = s_metrics[slot].cumulative_timer;         /* elapsed race time */
    s_arrest_time[slot] = (t > 0) ? t : 1;                /* keep it non-zero  */
    TD5_LOG_I(LOG_TAG, "arrest_time: suspect slot=%d stamped t=%d", slot, s_arrest_time[slot]);
}

/* Returns the arrest time (ticks) for a slot, or 0 if it was never arrested.
 * The cop-chase results screen formats >0 as MM:SS.cc and 0 as '-'. */
int32_t td5_game_get_arrest_time(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return s_arrest_time[slot];
}

/* [round VC 2026-11-09] One material cop ram on `slot` (a suspect). Called from
 * td5_ai_wanted_cop_hit for every hit it accepts (first hit and re-hits alike), so
 * the cop-chase results can list who the cop rammed, busted or not. */
void td5_game_add_wanted_ram(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    if (s_wanted_rams[slot] < 0x7FFF) s_wanted_rams[slot]++;
}

/* [round VC] The cop's ram score alone (10 / 20 per hit + 50 per bust, the HUD's
 * POINTS), without the placing points build_results_table adds to the results'
 * secondary metric. */
int td5_game_get_wanted_score(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return (int)s_metrics[slot].accumulated_score;
}

int td5_game_get_wanted_rams(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return s_wanted_rams[slot];
}

/* [round VC 2026-11-09] Freeze each cop-chase racer's outcome from the mode's own
 * state at the moment the results table is built: a SUSPECT whose wanted damage
 * bar is drained (the arrest td5_ai_wanted_cop_hit completes, which also stamps
 * the arrest time) is BUSTED; every other suspect got away: ESCAPED. Cops get
 * TD5_CHASE_COP. Logs one line per racer (the v6-copchase-results row checks the
 * screen's outcomes against these). No-op outside a cop chase. */
static void cop_chase_capture_outcomes(void)
{
    int s;
    if (!g_td5.wanted_mode_enabled) return;
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        uint8_t oc = TD5_CHASE_NONE;
        if (s < g_traffic_slot_base && s_slot_state[s].state != 3) {
            if (td5_game_cop_chase_is_cop(s)) {
                oc = TD5_CHASE_COP;
            } else if (td5_game_cop_chase_is_suspect(s)) {
                oc = (g_wanted_damage_state[s] <= 0 || s_arrest_time[s] != 0)
                         ? TD5_CHASE_BUSTED : TD5_CHASE_ESCAPED;
            }
        }
        s_chase_outcome[s] = oc;
        if (oc == TD5_CHASE_NONE) continue;
        TD5_LOG_I(LOG_TAG,
                  "COP CHASE RESULT: slot=%d car=%d outcome=%s rams=%d damage_left=%d "
                  "arrest_time=%d arrests=%d points=%d finished=%d",
                  s, td5_game_get_slot_driven_car(s), td5_game_cop_chase_outcome_name(oc),
                  (int)s_wanted_rams[s], (int)g_wanted_damage_state[s], (int)s_arrest_time[s],
                  td5_game_get_wanted_kills(s), (int)s_metrics[s].accumulated_score,
                  (int)s_slot_state[s].companion_1);
    }
}

int td5_game_cop_chase_outcome(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return TD5_CHASE_NONE;
    return s_chase_outcome[slot];
}

const char *td5_game_cop_chase_outcome_name(int outcome)
{
    switch (outcome) {
    case TD5_CHASE_COP:     return "COP";
    case TD5_CHASE_BUSTED:  return "BUSTED";
    case TD5_CHASE_ESCAPED: return "ESCAPED";
    default:                return "-";
    }
}

/* [round VC 2026-11-09] Mariano 2026-11-09 item 5: a SINGLE-PLAYER cop chase has
 * no finishing position. The player is the cop chasing speeders, so "1ST" / the
 * centred place digit means nothing; the race just fades out. (The victory star
 * was already off for game type 8, see td5_game_begin_fade_out.) [integ-roamV,
 * Mariano 2026-11-09] MP cop chase too: no place digit on any pane and no
 * placing points on top of the ram score. */
int td5_game_finish_place_hidden(void)
{
    return g_td5.wanted_mode_enabled;
}

/* Returns the race order slot index at position 'pos' (0=1st, ...).
 * [CONFIRMED: g_raceOrderTable = s_race_order at 0x004ae279] */
int td5_game_get_race_order(int pos)
{
    if (pos < 0 || pos >= TD5_MAX_RACER_SLOTS) return pos;
    return (int)s_race_order[pos];
}

/* Returns whether a slot is in a finished state (post_finish_metric_base != 0).
 * [CONFIRMED: actor+0x328 / companion_1 in slot state] */
int td5_game_slot_is_finished(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return (s_metrics[slot].post_finish_metric_base != 0) ? 1 : 0;
}

/* [TD5RE HS-DNF] Returns whether a slot reached a GENUINE finish-line crossing,
 * as opposed to merely being "in a finished state".
 *
 * td5_game_slot_is_finished() above is only `post_finish_metric_base != 0`, and
 * that field is deliberately seeded nonzero by several NON-finish paths so the
 * results aggregator can still sort every slot:
 *   - P2P checkpoint-timer expiry (the FAIL/DNF case) sets it to cumulative_timer
 *     or the sentinel 1 (tick_pending_finish_timer, ~:9005)
 *   - the aggregator backfills non-crossers with an ESTIMATED pace time (~:9704,
 *     ~:10265) and the force-finish/bulk-seed paths use `(t > 0) ? t : 1`
 *     (~:11516, ~:11596)
 * so a timed-out or force-ended run reads as "finished" and used to be eligible
 * for a high score. companion_2 is the discriminator (0 = still racing,
 * 1 = completed-ok, 2 = DNF) and is written ONLY by the three genuine
 * finish-line sites (~:9315 circuit lap, ~:9426 P2P finish span, ~:9510
 * checkpoint finish) and by the DNF site (~:9011); none of the backfills touch
 * it. Requiring companion_2 == 1 is therefore the only reliable "crossed the
 * line" test. Used to gate high-score posting (SP name entry + MP register). */
int td5_game_slot_finished_at_line(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (s_slot_state[slot].companion_2 != 1) return 0;
    return (s_metrics[slot].post_finish_metric_base != 0) ? 1 : 0;
}

/* [MP per-viewport finish 2026-06-13] 1-based finishing place captured when
 * this slot crossed the line, or 0 if it is still racing. The HUD draws this as
 * a per-viewport end-of-race indicator so each split-screen player gets their
 * own finish transition independent of the others. */
int td5_game_slot_finish_place(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (td5_game_finish_place_hidden()) return 0;   /* [round VC] SP cop chase */
    return s_slot_finish_place[slot];
}

/* 0-based finish position for a slot (0=1st, 1=2nd, ...).
 * [CONFIRMED @ 0x004233E0 dispatch] mirrors g_raceResults._2_2_ — the int16 at
 * offset +2 of s_results entry (stride 0x14 = 20 bytes), written by the sort
 * functions at 0x40AAD0/0x40AB80. Returns -1 if unsorted (still 0 from BSS). */
int td5_game_get_finish_position(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    return (int)s_results[slot].final_position;
}

/* Returns the companion_2 byte for a slot. Mirrors
 * gRaceSlotStateTable.slot[i].companion_state_2 (offset +2 in the 4-byte slot
 * record at original VA 0x004a8898). Used by Screen_RaceResults case 0 to
 * detect the "eliminated mid-cup" condition (companion_2 == 2).
 * [CONFIRMED @ 0x004224B6 RunRaceResultsScreen — reads gRaceSlotStateTable.slot[0].companion_state_2] */
int td5_game_get_slot_companion_2(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return (int)s_slot_state[slot].companion_2;
}

/* Returns best lap time (ticks) for slot 0 — used by name entry qualification.
 * Scans lap_split_times[0..8] for smallest nonzero value.
 * [CONFIRMED: ScreenPostRaceNameEntry bVar4==1 scans actor+0x34e..0x35f words (9 entries)] */
int32_t td5_game_get_best_lap_time(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0x2B818; /* sentinel */
    int32_t best = 0x2B818;
    for (int i = 0; i < 9; i++) {
        int32_t t = (int32_t)s_metrics[slot].lap_split_times[i];
        if (t > 0 && t < best) best = t;
    }
    return best;
}

/* Re-sorts s_results in place (called from Screen [24] case 0).
 * Mirrors the switch in RunRaceResultsScreen case 0.
 * [CONFIRMED @ 0x00422480 case 0]: calls SortRaceResults{By,Desc} by game type */
void td5_game_sort_results(void)
{
    if (td5_game_battle_mode_active()) {   /* [TRAFFIC BATTLE 2026-06-28] by WRECKS */
        sort_results_by_score_desc();
        net_dnf_to_back();   /* [round G GB item 1] */
        return;
    }
    switch (g_td5.game_type) {
    case TD5_GAMETYPE_CHAMPIONSHIP:
    case TD5_GAMETYPE_ULTIMATE:
        sort_results_by_score_desc();
        break;
    default:
        sort_results_by_time_asc();
        break;
    }
    net_dnf_to_back();   /* [round G GB item 1] */
}

#ifndef TD5RE_RELEASE
/* ----------------------------------------------------------------------------
 * Dev/test harness: fabricate a plausible *finished* race result so the
 * post-race frontend screens (RACE_RESULTS [24], NAME_ENTRY [25],
 * HIGH_SCORE [23], CUP_FAILED/WON) can be VIEWED via a StartScreen jump
 * without driving a full race. These screens normally read s_results /
 * s_metrics / s_slot_state, which are all zero on a fresh boot — so the
 * table/columns render blank or as "00:00.00 / 0KPH" and the screen "looks
 * weird" (user-reported 2026-06-07). This populates those statics for the 6
 * racing slots with realistic data (slot 0 = the player, a strong ~#1 time).
 *
 * Invoked only from the StartScreen path when TD5RE_INJECT_POSTRACE is set;
 * compiled out of the release build (mirrors the TD5RE_FORCE_REPLAY harness).
 * Calibration:
 *   - time in 30 Hz ticks: 1800 = 1:00.00 (frontend_format_score_time).
 *   - speed raw -> frontend_convert_speed: 547 ~= 180 KPH, 395 ~= 130 KPH.
 * -------------------------------------------------------------------------- */
void td5_game_inject_demo_results(void)
{
    const int     demo_racers = 6;        /* player + 5 opponents */
    const int32_t base_finish = 1800;     /* slot 0: 1:00.00 */
    const int32_t place_step  = 195;      /* +6.5s per finishing place */
    const int32_t top_raw     = 547;      /* ~180 KPH / ~112 MPH */
    const int32_t avg_raw     = 395;      /* ~130 KPH /  ~81 MPH */

    for (int i = 0; i < demo_racers && i < TD5_MAX_RACER_SLOTS; i++) {
        int32_t finish = base_finish + place_step * i;

        memset(&s_metrics[i], 0, sizeof(s_metrics[i]));
        s_metrics[i].post_finish_metric_base = finish;          /* != 0 => slot_is_finished */
        s_metrics[i].cumulative_timer        = finish;
        s_metrics[i].accumulated_score       = 5000 - 400 * i;  /* points (higher = better) */
        s_metrics[i].top_speed               = top_raw - 9 * i;
        s_metrics[i].average_speed_raw       = avg_raw - 7 * i;
        s_metrics[i].display_position        = (int16_t)i;
        for (int lap = 0; lap < 3; lap++)
            s_metrics[i].lap_split_times[lap] = (int16_t)(finish / 3);   /* ~3 even laps */

        memset(&s_results[i], 0, sizeof(s_results[i]));
        s_results[i].slot_flags       = 1;
        s_results[i].slot_index       = (uint8_t)i;
        s_results[i].final_position   = (int16_t)i;
        s_results[i].primary_metric   = finish;
        s_results[i].secondary_metric = s_metrics[i].accumulated_score;
        s_results[i].top_speed        = (int16_t)(top_raw - 9 * i);

        s_slot_state[i].state       = 2;   /* completed */
        s_slot_state[i].companion_1 = 1;   /* finished */
        s_slot_state[i].companion_2 = 1;   /* completed-ok (NOT 2 = DNF; keeps Screen_RaceResults
                                            * off the cup-fail early-route) */
        s_slot_state[i].reserved    = 0;

        s_race_order[i] = (uint8_t)i;
    }

    TD5_LOG_I(LOG_TAG,
              "inject_demo_results: fabricated finished race for %d slots "
              "(slot0 finish=%d ticks ~1:00, top~180kph) for post-race frontend preview",
              demo_racers, (int)base_finish);
}
#endif /* TD5RE_RELEASE */

/* ========================================================================
 * InitializeRaceSession (0x42AA10)
 *
 * 33-step synchronous race bootstrap. The loading screen is displayed
 * at step 1, then all heavy asset loading follows. No progress bar.
 * ======================================================================== */

/* [WHEEL OVERHAUL 2026-06-12] Roll a random procedural wheel style for every
 * slot (racers + traffic) from a SEPARATE xorshift stream seeded off the race
 * seed. Using a private stream (not the CRT rand() gameplay/AI consume) keeps
 * the faithful rand() sequence — and /diff-race parity — untouched, while
 * staying identical on every netplay machine (same race_seed) and reproducible
 * on replay. */
static void td5_game_assign_wheel_styles(uint32_t race_seed) {
    uint32_t s = race_seed ^ 0x9E3779B9u;   /* decorrelate from the gameplay seed */
    if (s == 0) s = 0xA5A5A5A5u;            /* xorshift fixed-point guard */
    for (int i = 0; i < TD5_MAX_TOTAL_ACTORS; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;   /* xorshift32 */
        td5_render_set_wheel_style(i, (int)(s & 0x7FFFFFFFu));  /* setter wraps to style count */
    }
}

/* [MP COP CHASE: RANDOM COP 2026-06-25] When the cop-chase config has RANDOM COP on,
 * the manual cop/suspect role screen was skipped: players chose any car, and the
 * cop(s) are drawn HERE, at race start, so nobody knows their role until the race
 * begins (the HUD "YOU ARE THE COP / SUSPECT" banner reveals it on the countdown).
 *
 * Determinism: seed a PRIVATE xorshift stream off the replicated session_seed (the
 * same trick as td5_game_assign_wheel_styles). This (a) does NOT consume the shared
 * CRT rand() sequence, so the faithful AI/traffic RNG is untouched, and (b) yields
 * the identical pick on every netplay peer and across a replay (which restores the
 * recorded seed). In local split-screen the seed is GetTickCount(), so the cop
 * genuinely varies race to race. Picks TD5RE_COPCHASE_RANDOM_COPS distinct human
 * slots (default 1, clamped to [1, humans-1] so there is always >=1 suspect) and
 * writes cop_slot_mask + cop_slot; cop behaviour, the car the cop drives (whatever
 * they picked), the per-pane reveal, and the minimap all read these. No-op unless
 * the human-cop random path is active. */
static void td5_game_assign_random_cop(uint32_t race_seed) {
    TD5_MpModeConfig *c = &g_td5.mp_mode_config;
    if (c->mode != TD5_MP_MODE_COP_CHASE ||
        c->cop_is_ai || !c->cop_random)
        return;

    /* [NET GAME MODES 2026-07-04] Over the net cops are drawn from the human
     * players (net slots 0..np-1); num_human_players is forced to 1 locally, so
     * use the net player count. Every peer seeds from the same replicated
     * race_seed + the same np, so the drawn cop mask is identical everywhere. */
    int nh = g_td5.network_active ? td5_net_get_player_count()
                                  : g_td5.num_human_players;
    /* [round F FA item 2] Over the net the human slots are the race roster,
     * which need not be 0..np-1 (a player who left keeps a hole). */
    int slots[TD5_MAX_HUMAN_PLAYERS];
    {
        int k, n = 0;
        if (g_td5.network_active) {
            for (k = 0; k < TD5_NET_MAX_PLAYERS && n < TD5_MAX_HUMAN_PLAYERS; k++)
                if (td5_net_is_slot_active(k)) slots[n++] = k;
            nh = n;
        }
        if (!g_td5.network_active || nh < 2) {
            if (nh < 2) nh = 2;
            if (nh > TD5_MAX_HUMAN_PLAYERS) nh = TD5_MAX_HUMAN_PLAYERS;
            for (k = 0; k < nh; k++) slots[k] = k;
        }
    }

    int want = 1;                                  /* one random cop by default */
    {
        const char *e = getenv("TD5RE_COPCHASE_RANDOM_COPS");
        if (e && e[0]) want = atoi(e);
    }
    if (want < 1)        want = 1;
    if (want > nh - 1)   want = nh - 1;            /* always leave >=1 suspect */

    uint32_t s = race_seed ^ 0xC0FFEE5Du;          /* decorrelate from gameplay + wheel streams */
    if (s == 0) s = 0xB7E15163u;                   /* xorshift fixed-point guard */

    /* Partial Fisher-Yates over the human slot list: shuffle the first `want`
     * positions and take them as the cops — distinct, ~uniform, deterministic. */
    int order[TD5_MAX_HUMAN_PLAYERS];
    for (int i = 0; i < nh; i++) order[i] = i;
    for (int i = 0; i < want; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;   /* xorshift32 */
        int j = i + (int)((s >> 1) % (uint32_t)(nh - i));
        int t = order[i]; order[i] = order[j]; order[j] = t;
    }
    int mask = 0, primary = -1;
    for (int i = 0; i < want; i++) {
        int sl = slots[order[i]];
        mask |= (1 << sl);
        if (primary < 0 || sl < primary) primary = sl;  /* lowest set bit */
    }
    c->cop_slot_mask = mask;
    c->cop_slot      = (primary >= 0) ? primary : 0;
    TD5_LOG_I(LOG_TAG,
              "InitRace: RANDOM COP assigned mask=0x%X primary=%d (%d cop(s) of %d humans, seed=0x%08X)",
              mask, c->cop_slot, want, nh, race_seed);
}

/* Public getter for the active per-race RNG seed (s_saved_race_seed). This is the
 * REPLICATED seed: set from the host-broadcast session_seed at race start (and
 * restored from the recorded value for replays), so it is bit-identical on every
 * netplay peer and across a replay. Sim-deterministic features that must agree
 * across machines (e.g. the AI random branch choice in td5_ai.c) seed a private,
 * sim-tick-only RNG stream from this value rather than the shared CRT rand() —
 * whose sequence is consumed at render rate and therefore diverges between peers
 * running at different frame rates. */
uint32_t td5_game_get_race_seed(void) { return s_saved_race_seed; }

/* ---- [GOD-SPLIT 2026-07-06] td5_game_init_race_session phases ----------
 * The ~2,650-line monolith below was split into the init_race_* phase
 * functions by PURE CODE MOTION (see STRUCTURE_ROADMAP.md 3): the body
 * text is verbatim, phases run in the exact original order, and every
 * seam was verified to carry ZERO function-scope locals (all inter-phase
 * state is global/static) - hence the uniform (void) signatures. The CK
 * checkpoint macro is hoisted from the old function body so every phase
 * still sees it. Verified bit-identical via the golden-trace suite. */
#define CK(n) TD5_LOG_I(LOG_TAG, "CK: %s", n)

static void init_race_modes_and_seed(void)
{
    CK("ck0_start");
    TD5_LOG_I(LOG_TAG, "InitializeRaceSession: begin");
    td5_rt_prewarm();   /* [round UA] RT pipeline compile overlaps the track load */

#ifndef TD5RE_RELEASE
    /* [CHAOS CO-OP 2026-09-29] TD5RE_CHAOS_FAKE_SEATS=4|6|8 fabricates a seat
     * table so the mode can be entered, rotated and traced with --AutoRace=1 and
     * no frontend. The mode is controllers-only by design (plan section 5), so
     * without this knob nobody who lacks N pads — and no automated run — can
     * reach it at all. Every fake seat is bound to device 0 (keyboard): the
     * input fold still runs, and the rotation/HUD/milestone path is what this
     * exercises. Companions: TD5RE_CHAOS_TRIGGER=0..4 (CHECKPOINT/HALF_LAP/LAP/
     * TIME/OFF) and TD5RE_CHAOS_PERIOD=10..60 for the TIME trigger.
     *
     * Runs at the very top of race init so that everything downstream — the slot
     * states (step 3), the actor spawn field, the input slot count (step 15) and
     * the viewport layout (step 17) — sees a 2-car / 2-pane split-screen race.
     * Compiled out of RELEASE. */
    {
        int fake_seats = td5_env_int("TD5RE_CHAOS_FAKE_SEATS", 0, 0, TD5_CHAOS_MAX_SEATS);
        if (td5_chaos_count_is_legal(fake_seats) && !g_td5.network_active) {
            TD5_ChaosConfig fc;
            int s;
            memset(&fc, 0, sizeof(fc));
            fc.trigger     = td5_env_int("TD5RE_CHAOS_TRIGGER", TD5_CHAOS_TRIGGER_CHECKPOINT,
                                         0, TD5_CHAOS_TRIGGER_COUNT - 1);
            fc.period_secs = td5_env_int("TD5RE_CHAOS_PERIOD", 25, 10, 60);
            fc.seat_count  = fake_seats;
            for (s = 0; s < fake_seats; s++) {
                fc.team_of_seat[s]   = s & 1;          /* alternating RED/BLUE */
                fc.row_of_seat[s]    = s / 2;          /* rows in order per team */
                fc.device_of_seat[s] = 0;              /* keyboard */
            }
            td5_chaos_commit_config(&fc);
            g_td5.mp_mode_config.mode = TD5_MP_MODE_CHAOS_COOP;
            g_td5.num_human_players   = 2;             /* two cars, two panes */
            g_td5.split_screen_mode   = 1;
            g_td5.num_ai_opponents    = 0;             /* the mode is a duel (plan 9) */
            TD5_LOG_I(LOG_TAG,
                      "[CHAOS] FAKE SEATS engaged: seats=%d trigger=%d period=%ds "
                      "(all on device 0; num_human_players=2, split=1, ai=0)",
                      fake_seats, (int)fc.trigger, (int)fc.period_secs);
        } else if (fake_seats > 0) {
            TD5_LOG_W(LOG_TAG,
                      "[CHAOS] TD5RE_CHAOS_FAKE_SEATS=%d ignored (need 4/6/8, local only)",
                      fake_seats);
        }
    }
#endif

    /* [TRAFFIC BATTLE checkpoints] Clear the deadline-chaser before any mode
     * setup; the battle block below re-arms it when the CHECKPOINTS win
     * condition is selected. (Done here, before the per-race resets, so the
     * battle block's arming isn't wiped.) */
    s_battle_chase_active = 0;
    s_battle_chase_span   = INT32_MIN;
    memset(s_battle_chase_caught, 0, sizeof(s_battle_chase_caught));
    s_battle_finish_ticks_left = -1;   /* [TRAFFIC BATTLE FINISH TIMER] disarm */

    /* [MP SHARED-NAV OWNER 2026-10-01] Release the frontend's shared-nav owner pin
     * for the race. The frontend pins it to the owner pad every frame so only the
     * MP-flow owner moves a shared menu cursor, but the frontend display loop stops
     * running once a race starts, so the pin would persist — and the in-race
     * change-camera button (td5_input.c's td5_fe_pad_nav_edge) reads that SAME
     * aggregate, which would leave every non-owner player unable to change camera.
     * Returning to the menus re-pins it on the next frontend frame. */
    td5_plat_input_set_nav_owner(-1);

    /* [LANE ASSIST 2026-06-28] Seed each local human's lane-assist enable from
     * their menu choice (SP: Game Options [Input] LaneAssist; MP: the per-player
     * Profile-screen toggle). Keyboard 'L' can still flip it per player in-race. */
    {
        int nh_la = g_td5.num_human_players;
        int pi;
        if (nh_la < 1) nh_la = 1;
        if (nh_la > TD5_MAX_HUMAN_PLAYERS) nh_la = TD5_MAX_HUMAN_PLAYERS;
        for (pi = 0; pi < nh_la; pi++)
            td5_laneassist_set_player(pi, td5_frontend_get_player_laneassist(pi));
    }

#ifndef TD5RE_RELEASE
    /* Dev smoke-test: TD5RE_FORCE_REPLAY=1 boots straight into View-Replay mode
     * (the in-memory record buffer is empty on a fresh boot, so the played-back
     * car stays idle) — lets the REPLAY banner, cinematic trackside camera, and
     * ESC-to-exit be observed without first driving and finishing a real race.
     * Compiled out of the release build. */
    if (!s_replay_mode && getenv("TD5RE_FORCE_REPLAY") != NULL) {
        td5_game_set_replay_mode(1);
        td5_input_set_replay_mode(1);
        td5_input_set_playback_active(1);
        TD5_LOG_W(LOG_TAG, "TD5RE_FORCE_REPLAY: forcing replay mode for this race");
    }
#endif

    /* [REPLAY RESULTS PRESERVE 2026-06-27] If this race-init is a View Replay
     * (s_replay_mode was set before race_requested), the real race results are
     * still live in s_results / s_metrics / s_slot_state right now — snapshot
     * them BEFORE the resets below wipe them, so the post-race / cup results
     * show the genuine outcome after the replay ends instead of the replay
     * playback's partial result. Skipped for normal race starts (s_replay_mode
     * is 0) and pause-RESTART (also a real race), so those stay byte-identical. */
    if (s_replay_mode && replay_keep_results_on()) {
        capture_replay_results_snapshot();
    }

    /* ---- Mode overrides from InitializeRaceSession @ 0x42AA10 ----
     *
     * Network session @ 0x42ABD5 [RE basis: research agent pass]:
     *   unconditionally forces drag-race mode with 4-lap circuit,
     *   clears special encounters, rebuilds slot states from dpu+0xBCC.
     * Split-screen 2-player:
     *   clears gSpecialEncounterEnabled + gTrafficActorsEnabled. */
    if (g_td5.network_active) {
        /* [S31] The original forced 4-lap DRAG mode for net sessions
         * (0x42ABD5) -- but drag mode also forces the MANUAL gearbox in the
         * input layer (bit 28), which silently disabled the brake-at-
         * standstill auto-REVERSE latch ("can't reverse in net races"). The
         * port runs REAL races over lockstep. Laps ride the host's DXPSTART
         * config.
         *
         * [POLICE rewrite 2026-06-19] Traffic + the cop chase USED to be forced
         * off here because they were the "rand()-consuming determinism
         * envelope". The rewrite makes both lockstep-deterministic: the spawner
         * uses a private race-seeded LCG (trf_dyn_rand, never CRT rand()), the
         * spawn anchor is the replicated front-most human, and every cop chase
         * decision is a pure function of replicated actor state (no RNG). So we
         * now RUN traffic + cops in net races, adopting the HOST's replicated
         * traffic volume + POLICE setting so spawn caps + cop cadence are
         * identical on every peer. Wanted mode (the Cop Chase game type) stays
         * off in net. */
        TD5_NetRaceConfig ncfg_l;
        g_td5.drag_race_enabled = 0;
        g_td5.wanted_mode_enabled = 0;
        if (td5_net_get_race_config(&ncfg_l)) {
            if (ncfg_l.lap_count > 0)
                g_td5.circuit_lap_count = ncfg_l.lap_count;
            g_td5.traffic_volume = ncfg_l.traffic_volume;
            if (g_td5.traffic_volume < 0) g_td5.traffic_volume = 0;
            if (g_td5.traffic_volume > TD5_TRAFFIC_VOLUME_COUNT - 1)
                g_td5.traffic_volume = TD5_TRAFFIC_VOLUME_COUNT - 1;
            g_td5.traffic_enabled = (g_td5.traffic_volume > 0) ? 1 : 0;
            g_td5.special_encounter_enabled = ncfg_l.cops ? 1 : 0;
            /* [RACE OPTIONS CONSOLIDATION 2026-07-21] Adopt the host's remaining
             * RACE OPTIONS into the live in-memory config so the sim (damage
             * model, collision) matches on every peer. NOT persisted — the
             * client's own td5re.ini must stay intact (mirrors traffic above).
             * td5_damage reads these g_td5.ini.* fields at race init; collision
             * is applied via the physics toggle (mode-forced ramming at
             * COP_CHASE / TRAFFIC_BATTLE below still wins). LANE ASSIST /
             * TUTORIAL / PLAYER NAME are local-only, not replicated.
             * [2026-09-29] The host's `dynamics` and `powerups` words are
             * ignored now: DYNAMICS is gone (arcade physics is the only model)
             * and the power-ups feature was deleted. Both stay in the wire
             * struct so the packet layout — and TD5_NET_PROTO_VERSION — do not
             * move. */
            g_td5.ini.car_damage_toughness = ncfg_l.car_toughness;
            g_td5.ini.car_damage_deform    = ncfg_l.car_deform;
            g_td5.ini.car_damage           = ncfg_l.car_damage ? 1 : 0;
            g_td5.ini.car_damage_bar       = ncfg_l.car_damage ? 1 : 0;
            g_td5.ini.collisions           = ncfg_l.collisions ? 1 : 0;
            g_td5.ini.checkpoint_timers    = ncfg_l.checkpoint_timers ? 1 : 0;
            td5_physics_set_collisions(g_td5.ini.collisions);
            /* [MP GAME MODES 2026-06-22] Adopt the host's replicated game mode +
             * per-mode options so every peer runs the identical mode. Behaviour
             * gating off this lands per work-package (TT/cup/cop-chase); here we
             * only propagate the replicated choice. */
            g_td5.mp_mode_config = ncfg_l.mode_config;
            /* [round F FA item 3] Every net player's name + car colour for the HUD
             * (positions list), from the DXPSTART copy: the same on every peer. */
            {
                int k;
                td5_hud_clear_player_identities();
                for (k = 0; k < TD5_NET_MAX_PLAYERS; k++) {
                    if (!td5_net_is_slot_active(k)) continue;
                    td5_hud_set_player_identity(k, td5_net_get_race_slot_name(k),
                                                td5_net_get_slot_display_rgb(k));
                    TD5_LOG_I(LOG_TAG, "NET NAMES: slot %d name='%s' rgb=%06X", k,
                              td5_net_get_race_slot_name(k),
                              (unsigned)td5_net_get_slot_display_rgb(k));
                }
            }
            /* [NET GAME MODES 2026-07-04] Net COP CHASE: cops are drawn from the
             * human players (an AI cop would need a slot beyond the net field, and
             * multiplayer cop chase is human-vs-human anyway). Force a random
             * HUMAN cop — assigned deterministically from the shared seed by
             * td5_game_assign_random_cop below — and arm wanted mode. Win
             * condition / head start / suspect speed / INFECT ride mode_config
             * (INFECT's cop-car swap is a deterministic per-slot pick from the
             * replicated seed — see td5_game_process_pending_infections). */
            if (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE) {
                g_td5.mp_mode_config.cop_is_ai  = 0;
                /* [round F FA item 2] The host may pick the roles (COP CHASE - ROLES
                 * over the net); its cop_slot_mask rides mode_config. Keep it when it
                 * names at least one cop and one suspect among the race roster (the
                 * roster rides the same DXPSTART), else draw the cop at random as
                 * before. Every peer runs this on the same replicated bytes. */
                if (!g_td5.mp_mode_config.cop_random) {
                    uint32_t roster = 0, m = (uint32_t)g_td5.mp_mode_config.cop_slot_mask;
                    int k, prim = -1;
                    for (k = 0; k < TD5_NET_MAX_PLAYERS; k++)
                        if (td5_net_is_slot_active(k)) roster |= 1u << k;
                    m &= roster;
                    if (m == 0 || (roster & ~m) == 0) {
                        TD5_LOG_W(LOG_TAG, "InitRace: net cop roles mask 0x%X invalid for roster 0x%X "
                                  "-> random cop", (unsigned)g_td5.mp_mode_config.cop_slot_mask,
                                  (unsigned)roster);
                        g_td5.mp_mode_config.cop_random = 1;
                    } else {
                        for (k = 0; k < TD5_NET_MAX_PLAYERS && prim < 0; k++)
                            if (m & (1u << k)) prim = k;
                        g_td5.mp_mode_config.cop_slot_mask = (int32_t)m;
                        g_td5.mp_mode_config.cop_slot      = prim;
                        TD5_LOG_I(LOG_TAG, "InitRace: net cop roles from the host: cops 0x%X "
                                  "suspects 0x%X", (unsigned)m, (unsigned)(roster & ~m));
                    }
                }
                g_td5.wanted_mode_enabled       = 1;
                g_td5.special_encounter_enabled = 0;   /* players are the cops */
                td5_game_reset_infect_state();
            }
            TD5_LOG_I(LOG_TAG,
                      "InitRace: network session — real race, traffic_vol=%d cops=%d "
                      "mp_mode=%d (replicated from host)",
                      g_td5.traffic_volume, g_td5.special_encounter_enabled,
                      g_td5.mp_mode_config.mode);
        } else {
            /* No replicated config yet — keep traffic/cops off (safe default). */
            g_td5.traffic_enabled = 0;
            g_td5.special_encounter_enabled = 0;
            TD5_LOG_W(LOG_TAG,
                      "InitRace: network session — no race config, traffic/cops off");
        }
    }
    if (g_td5.split_screen_mode > 0) {
        /* [PORT: N-way] The original disables traffic + special encounters in
         * ALL split-screen. The port KEEPS traffic in every split-screen race so
         * it's visible to every player (spawns at g_traffic_slot_base..+6). The
         * special-encounter COP rides traffic slot 9: that's a real traffic slot
         * in a <=6 field (kept), but a RACER slot in a >6 field (so disabled). */
        int field = g_td5.num_human_players + g_td5.num_ai_opponents;
        if (field > TD5_LEGACY_RACE_SLOTS) {
            g_td5.special_encounter_enabled = 0;
            TD5_LOG_I(LOG_TAG,
                      "InitRace: >6-racer split — traffic kept, special-encounter off (slot-9 layout)");
        } else {
            TD5_LOG_I(LOG_TAG,
                      "InitRace: <=6 split — traffic + special-encounter kept (PORT deviation)");
        }
    }

#ifndef TD5RE_RELEASE
    /* [MP GAME MODES test hook 2026-06-22] Force the MP game mode for solo
     * drive-testing without the local split-screen vote screen:
     *   TD5RE_MP_MODE_FORCE=1 cup, 2 traffic battle, 3 cop chase, 4 drag race
     *   (0 = race). Dev build only. Note: human-vs-human effects need >=2
     * human slots; in a solo race only slot 0 is human, so the force lets you
     * exercise the code path + logs even when the visible effect needs MP. */
    {
        const char *mf = getenv("TD5RE_MP_MODE_FORCE");
        if (mf && mf[0]) {
            int m = atoi(mf);
            if (m >= 0 && m < TD5_MP_MODE_COUNT) {
                g_td5.mp_mode_config.mode = m;
                TD5_LOG_I(LOG_TAG, "InitRace: MP mode FORCED to %d (TD5RE_MP_MODE_FORCE)", m);
            }
        }
    }
#endif

    /* [FIX 2026-06-24] Clear stale wanted mode when a LOCAL split-screen MP
     * session runs any non-cop-chase mode (Race / Time Trial / Cup). wanted_mode_
     * enabled is owned by the chosen MP game mode for local split-screen, but the
     * ONLY local writer below just turns it ON for cop chase — nothing turned it
     * back OFF. So Cop Chase -> lobby -> Cup kept the flag at 1, and the Cup race
     * re-ran the cop/suspect layout: player 1 stuck as the cop and the field
     * collapsed to 2 cars (td5_game_mp_cop_chase_field() returns 0 for a non-cop-
     * chase mode -> keep=2 -> slots 2..5 disabled at the wanted-mode block below),
     * leaving the other viewports with no car. Mirror the network reset at line
     * ~1611. Single-player Cop Chase (game_type 8) sets the flag via
     * ConfigureGameTypeFlags and runs with split_screen_mode==0, so it is
     * deliberately excluded here and unaffected. */
    if (g_td5.split_screen_mode > 0 && !g_td5.network_active &&
        g_td5.mp_mode_config.mode != TD5_MP_MODE_COP_CHASE) {
        if (g_td5.wanted_mode_enabled) {
            TD5_LOG_I(LOG_TAG,
                      "InitRace: local MP mode=%d (not cop chase) — clearing stale "
                      "wanted_mode_enabled (was 1)", g_td5.mp_mode_config.mode);
        }
        g_td5.wanted_mode_enabled = 0;
    }

    /* [MP DRAG LEAK FIX 2026-10-01] Same sibling-arm bug as the wanted-mode reset
     * above, for DRAG. Full rationale on the function (near td5_game_drag_mp_active). */
    td5_game_clear_stale_local_mp_drag();

    /* [MP GAME MODES: COP CHASE 2026-06-22] The MP cop-chase mode reuses the
     * wanted-mode machinery (a player-cop rams the other racers — the suspects —
     * to deplete their damage bar). Turn wanted mode on; the effective cop slot
     * comes from mp_mode_config.cop_slot (see td5_game_cop_chase_cop_slot). This is
     * the LOCAL split-screen arm; a netplay cop chase is armed in the net branch
     * above (cop roles from the host or drawn at random). */
    if (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active) {
        g_td5.wanted_mode_enabled = 1;
        td5_game_reset_infect_state();   /* [INFECT] clear converted/pending sets per race */
        /* NOTE: the AI cop is armed LATER (after td5_ai_init_traffic_actors, whose
         * cop_state_reset() in the dynamic-traffic seeding would otherwise WIPE the
         * arming — that bug made the AI cop revert to a regular racer and the cop
         * role fall back onto player 1). See the td5_ai_cop_chase_setup call after
         * step 14 below. */
        TD5_LOG_I(LOG_TAG, "InitRace: MP COP CHASE active — cop slot=%d ai=%d win=%d head_start=%d",
                  td5_game_cop_chase_cop_slot(), g_td5.mp_mode_config.cop_is_ai,
                  g_td5.mp_mode_config.cop_win_condition,
                  g_td5.mp_mode_config.suspect_head_start);
    }

    /* [TRAFFIC BATTLE 2026-06-28] Single-player entry: a release-safe knob lets a
     * solo race (humans + AI, no split-screen / net) launch the Traffic
     * Destruction mode without the MP lobby — the SP analogue of how the MP vote
     * screen selects it. (The dev-only TD5RE_MP_MODE_FORCE=4 above also reaches
     * this; this knob works in release too.) The AI opponents stay enabled (set
     * by the frontend's num_ai_opponents) so it is genuinely player-vs-AI. */
    if (!g_td5.network_active && g_td5.split_screen_mode == 0) {
        const char *be = getenv("TD5RE_BATTLE");
        if (be && (be[0] == '1' || be[0] == 'y' || be[0] == 'Y' ||
                   be[0] == 't' || be[0] == 'T')) {
            g_td5.mp_mode_config.mode = TD5_MP_MODE_TRAFFIC_BATTLE;
            /* [TRAFFIC BATTLE 2026-07-23] Power-ups removed from this mode — force
             * the density to 0 on the SP knob path (the MP vote path zeroes it in
             * mp_mode_config_apply_defaults). No item boxes / MAGNET. */
            g_td5.mp_mode_config.battle_powerup_density = 0;
            /* [TRAFFIC BATTLE EVASIVE 2026-07-23] Seed the EVASIVE TRAFFIC option
             * here (no MP config screen on this path). Default OFF; set
             * TD5RE_BATTLE_EVASIVE=1 to make traffic actively dodge the player. */
            g_td5.mp_mode_config.battle_evasive = td5_env_flag_off("TD5RE_BATTLE_EVASIVE");
            /* SP win-condition override (no MP config screen on this path):
             * TD5RE_BATTLE_WIN=1 -> CHECKPOINTS deadline chaser, 0 -> MOST WRECKS. */
            const char *we = getenv("TD5RE_BATTLE_WIN");
            g_td5.mp_mode_config.battle_win_condition =
                (we && (we[0] == '1' || we[0] == 'c' || we[0] == 'C'))
                ? TD5_BATTLE_WIN_CHECKPOINTS : TD5_BATTLE_WIN_MOST_WRECKS;
        }
    }

    /* [MODE INI RESTORE 2026-09-29] The battle / MP drag / SP drag blocks below
     * tune the traffic spawner by writing g_td5.ini.* directly (the INI struct
     * is also the session's live config), and nothing ever put the values back.
     * One drag race without traffic left traffic_dynamic = 0 for the rest of
     * the session: circuits (Newcastle) then silently lost ALL traffic
     * (step 4a needs Dynamic+OnCircuits) and Cop Chase fell back to the legacy
     * TRAFFIC.BUS path. Snapshot these knobs on a race no mode touched, and
     * put them back at the start of the race after one that did. */
    {
        static int s_mode_ini_saved = 0, s_mode_ini_dirty = 0;
        static int s_sv_dynamic, s_sv_period, s_sv_smin, s_sv_smax, s_sv_offset;
        if (s_mode_ini_dirty && s_mode_ini_saved) {
            g_td5.ini.traffic_dynamic       = s_sv_dynamic;
            g_td5.ini.traffic_dyn_period    = s_sv_period;
            g_td5.ini.traffic_dyn_spawn_min = s_sv_smin;
            g_td5.ini.traffic_dyn_spawn_max = s_sv_smax;
            /* [integ V 2026-11-09] put the offset back only if nothing changed it since the mode race
             * ran (a dev/selftest StartSpanOffset set after a drag race was wiped to 0). */
            if (g_td5.ini.start_span_offset == s_last_race_span_offset)
                g_td5.ini.start_span_offset = s_sv_offset;
            TD5_LOG_I(LOG_TAG, "InitRace: restored mode-tuned INI knobs (dynamic=%d period=%d spawn=%d..%d offset=%d)",
                      s_sv_dynamic, s_sv_period, s_sv_smin, s_sv_smax, s_sv_offset);
        } else {
            s_sv_dynamic = g_td5.ini.traffic_dynamic;
            s_sv_period  = g_td5.ini.traffic_dyn_period;
            s_sv_smin    = g_td5.ini.traffic_dyn_spawn_min;
            s_sv_smax    = g_td5.ini.traffic_dyn_spawn_max;
            s_sv_offset  = g_td5.ini.start_span_offset;
            s_mode_ini_saved = 1;
        }
        s_mode_ini_dirty = td5_game_battle_mode_active() || td5_game_drag_mp_active() ||
                           g_td5.drag_race_enabled;
    }

    /* [TRAFFIC BATTLE 2026-06-28] Battle setup (MP-selected OR synthesised SP).
     * Force a fixed-pace dynamic-traffic stream ON, cops/wanted OFF, collisions
     * ON, and a fixed traffic volume so the field is a steady supply of ram
     * targets. The match runs to the track END (laps / finish line) — no timer
     * (locked design decision). */
    if (td5_game_battle_mode_active()) {
        if (g_td5.mp_mode_config.battle_spawn_period <= 0) {
            int p = td5_env_int("TD5RE_BATTLE_SPAWN_PERIOD", 30, 5, 240);   /* ticks @30Hz between spawns */
            g_td5.mp_mode_config.battle_spawn_period = p;
        }
        g_td5.wanted_mode_enabled       = 0;     /* not cop chase            */
        g_td5.special_encounter_enabled = 0;     /* cops OFF                 */
        g_td5.drag_race_enabled         = 0;
        /* [TRAFFIC BATTLE 2026-07-23] FIX: launching Traffic Battle wrongly ran a
         * DRAG RACE. The MP flow never re-runs ConfigureGameTypeFlags, so a stale
         * game_type==9 (DRAG_RACE) from a prior selection / DefaultGameType leaks
         * through: drag-keyed paths (td5_asset.c drag-strip load, td5_game.c drag
         * placement) gate on g_td5.game_type==TD5_GAMETYPE_DRAG_RACE, not on
         * drag_race_enabled. Clearing drag_race_enabled above is not enough —
         * force game_type to SINGLE_RACE too (mirrors the Time-Trial synth). The
         * battle's own behaviour keys off td5_game_battle_mode_active() (the
         * replicated mode), so this is safe. */
        g_td5.game_type                 = TD5_GAMETYPE_SINGLE_RACE;
        g_td5.time_trial_enabled        = 0;
        g_td5.traffic_enabled           = 1;     /* traffic ON              */
        /* [TRAFFIC BATTLE 2026-06-28] NO rival racers — it is you (and any other
         * humans in split-screen) vs the traffic stream only (user: "there should
         * be no opponents in this mode"). Drop the AI opponents and, for a solo
         * race, synthesise the same single-racer field as Time Trial so slots
         * 1..5 are disabled. Network keeps the host's replicated field. */
        if (!g_td5.network_active) {
            g_td5.num_ai_opponents = 0;
            if (g_td5.split_screen_mode == 0)
                g_td5.solo_mode_synth = 1;
        }
        g_td5.ini.traffic_dynamic       = 1;     /* dynamic spawner ON      */
        g_td5.ini.traffic_dyn_period    = g_td5.mp_mode_config.battle_spawn_period;
        {
            int v = td5_env_int("TD5RE_BATTLE_TRAFFIC_VOLUME", 4, 1, 4);   /* 4 = VERY HIGH (full stream) */
            g_td5.traffic_volume = v;
        }
        td5_physics_set_collisions(1);           /* ramming needs collisions ON */
        /* [TRAFFIC BATTLE 2026-06-28] Spawn the racers part-way down the track
         * (default span 150) so the action starts right in the traffic instead of
         * on an empty start line. Respects an explicit dev StartSpanOffset (only
         * applied when it is 0). Consumed per-slot later in this function. */
        if (g_td5.ini.start_span_offset == 0) {
            int s0 = td5_env_int("TD5RE_BATTLE_START_SPAN", 150, 0, 30000);
            g_td5.ini.start_span_offset = s0;
        }
        /* [TRAFFIC BATTLE checkpoints] CHECKPOINTS win condition arms the
         * deadline chaser (anchored on the first race tick once spawn spans are
         * known). MOST WRECKS leaves it off and the race runs to the track end. */
        if (g_td5.mp_mode_config.battle_win_condition == TD5_BATTLE_WIN_CHECKPOINTS) {
            s_battle_chase_active = 1;
            s_battle_chase_span   = INT32_MIN;   /* anchored on first battle_chase_tick */
        }
        TD5_LOG_I(LOG_TAG, "InitRace: TRAFFIC BATTLE active — dynamic traffic ON "
                  "(period=%d vol=%d), cops OFF, oncoming traffic, spawn span=%d, win=%s; "
                  "winner = most WRECKS",
                  g_td5.ini.traffic_dyn_period, g_td5.traffic_volume,
                  g_td5.ini.start_span_offset,
                  s_battle_chase_active ? "CHECKPOINTS" : "MOST-WRECKS");
    }

    /* [DRAG RACE 2026-06-30] MP drag-race mode setup. Mirrors the battle block but
     * keeps standard race placement (race to the finish): drag strip on, NO AI
     * opponents, NO cops, and OPTIONAL oncoming traffic (drag_traffic). Unlike a
     * solo drag, split-screen keeps every human slot (no solo_mode_synth). The
     * distance preset (drag_length) + lane count (num_human_players +
     * drag_extra_lanes) are read straight from mp_mode_config by drag_length_level()
     * and td5_game_drag_field_size(); nothing extra to wire here. */
    if (td5_game_drag_mp_active()) {
        g_td5.drag_race_enabled         = 1;
        g_td5.wanted_mode_enabled       = 0;     /* not cop chase            */
        g_td5.special_encounter_enabled = 0;     /* cops OFF                 */
        g_td5.time_trial_enabled        = 0;
        /* [MP DRAG OPPONENTS 2026-09-29] LOCAL split-screen MP drag now honours
         * the AI OPPONENTS row: the field is humans + AI rivals + EXTRA LANES,
         * so a 2-player lobby can fill the strip with CPU cars. This used to
         * force num_ai_opponents to 0 ("NO rival AI"), which silently discarded
         * the row.
         *
         * The NET path is deliberately untouched: over the net the OTHER players
         * live in num_ai_opponents (np-1; num_human_players is forced to 1 at
         * td5_fe_mp_setup.c) and the host broadcasts num_opponents=0 for drag,
         * so that word does not mean "AI cars" there and must not be reused. Net
         * MP drag therefore still has no AI rivals. */
        if (g_td5.mp_mode_config.drag_traffic) {
            /* Oncoming-only traffic stream (no lane changes; spawns ~50 spans
             * ahead — see trf_force_oncoming + the drag spawn-ahead in td5_ai.c). */
            g_td5.traffic_enabled        = 1;
            g_td5.ini.traffic_dynamic    = 1;
            /* [DRAG TRAFFIC 2026-06-30] Denser stream (~30% faster cadence: a fresh
             * car every ~0.67s @30Hz vs the old 1s) so the 16-car field refills
             * quickly as oncoming cars blow past — "increase the volume of traffic". */
            g_td5.ini.traffic_dyn_period = 20;
            g_td5.traffic_volume         = 4;     /* full oncoming stream (engine max) */
            /* [DRAG TRAFFIC SPAWN DISTANCE 2026-08-19] Spawn FAR AHEAD.
             * The old 8..18 was written believing TD5RE_TRAFFIC_SPAWN_DIST (2x) made
             * it "~16..36 spans ahead" — but that is only true up to HIGH. Drag forces
             * volume 4 (Very-High), and trf_dyn_effective_spawn_window() pulls the
             * NEAR edge back to the raw base at that tier ("if (v >= 4) elo =
             * base_lo"), so the real window was 8..36: oncoming cars materialised
             * ~8 spans in front of the player. With drag closing speeds (player and
             * traffic approaching head-on) that is effectively on top of them —
             * reported as "traffic spawns too close after the first wave", and it
             * affected MP drag exactly as much as SP.
             * 50..80 scales to 100..160. The far edge MUST stay inside front_keep
             * (= traffic_dyn_despawn + eff_hi, floored at 228) or a freshly spawned
             * car is outside the keep-zone on its first tick and is retired at once --
             * spawn/despawn THRASH, which an 80..140 window produced (cars appearing
             * up to 332 spans out against a ~252 keep-zone). At 100..160 the far edge
             * is 160 against a 228 floor, a comfortable margin. At volume 4 the
             * near edge lands at 50 — far enough that oncoming cars appear in the
             * distance and close in, instead of popping into the player's face. */
            g_td5.ini.traffic_dyn_spawn_min = 50;
            g_td5.ini.traffic_dyn_spawn_max = 80;
            td5_physics_set_collisions(1);
        } else {
            g_td5.traffic_enabled        = 0;
            g_td5.ini.traffic_dynamic    = 0;
        }
        TD5_LOG_I(LOG_TAG, "InitRace: MP DRAG RACE active — no AI, traffic=%s, distance=%d, "
                  "extra_lanes=%d, field=%d lanes",
                  g_td5.mp_mode_config.drag_traffic ? "ONCOMING" : "off",
                  g_td5.mp_mode_config.drag_length, g_td5.mp_mode_config.drag_extra_lanes,
                  td5_game_drag_field_size());
    }

    /* [SP DRAG TRAFFIC 2026-08-19] Single-player drag-race traffic. The MP block
     * above turns mp_mode_config.drag_traffic into an oncoming stream; SP drag had
     * NO traffic path at all (g_td5.ini.drag_traffic was written from the INI and
     * read by nothing). The new TRAFFIC row on RACE OPTIONS feeds g_td5.ini.traffic,
     * so mirror the MP setup here off whichever of the two is armed, using the same
     * cadence/spawn window so the two drag modes look identical. Guarded on
     * drag_race_enabled && !mp so it can never touch a normal SP race or MP drag. */
    if (g_td5.drag_race_enabled && !td5_game_drag_mp_active()) {
        int sp_drag_traffic = (g_td5.ini.traffic > 0) || g_td5.ini.drag_traffic;
        if (sp_drag_traffic) {
            /* [SP DRAG TRAFFIC DENSITY 2026-08-19] Force volume 4, exactly as the MP
             * drag block above does. An earlier revision of this arm honoured the
             * TRAFFIC row's LEVEL (LOW/MED/HIGH) instead, which looked like a nicety
             * but was the cause of "much reduced frequency after the first wave":
             * volume drives BOTH the on-road cap (trf_dyn_cap: level 2 -> 4 cars,
             * level 4 -> 16) AND the spawn cadence (trf_dyn_spawn_period: level 2 ->
             * x1.0, level 4 -> x0.3). A mid level therefore gave a quarter of the cars
             * refilling at a third of the rate. The drag strip needs the relentless
             * oncoming stream, so TRAFFIC behaves as OFF/ON here — matching MP drag,
             * whose row is literally OFF/ON. Spawn window matches the MP block too,
             * so the two drag modes cannot drift apart. */
            g_td5.traffic_enabled           = 1;
            g_td5.ini.traffic_dynamic       = 1;
            g_td5.ini.traffic_dyn_period    = 20;   /* dense stream, as MP drag */
            g_td5.traffic_volume            = 4;    /* engine max, as MP drag */
            g_td5.ini.traffic_dyn_spawn_min = 50;
            g_td5.ini.traffic_dyn_spawn_max = 80;
            td5_physics_set_collisions(1);
        } else {
            g_td5.traffic_enabled     = 0;
            g_td5.ini.traffic_dynamic = 0;
        }
        TD5_LOG_I(LOG_TAG, "InitRace: SP DRAG RACE — traffic=%s (ini.traffic=%d "
                  "drag_traffic=%d), distance=%d, opponents=%d, field=%d lanes",
                  sp_drag_traffic ? "ONCOMING" : "off",
                  g_td5.ini.traffic, g_td5.ini.drag_traffic,
                  g_td5.ini.drag_length, g_td5.num_ai_opponents,
                  td5_game_drag_field_size());
    }

    /* Resolve g_special_encounter (port mirror of g_specialEncounterType
     * @ 0x004B0FA8). This is the runtime gate read by both the HUD timer
     * widget (RenderRaceHudOverlays @ 0x004391CC) and the per-actor timer
     * decrement (AdvancePendingFinishState @ 0x0040A2DC). Distinct from
     * g_td5.special_encounter_enabled, which is the encoded
     * gSpecialEncounterEnabled/Cops mirror used by AI/physics for spawn
     * gating.
     *
     * Original writers per InitializeRaceSession @ 0x0042AA10:
     *   0x0042ABE0  network active            -> 0
     *   0x0042AD06  wanted mode               -> 0
     *   0x0042AD7F  no schedule               -> 0
     *   0x0042ADAC  selectedGameType != 0     -> 0
     *   0x0042ADD3  attract demo              -> 0
     *   0x0042AE75  circuit track (LEVELINF)  -> 0
     *   else: keep DAT_00466004 (checkpoint-timers user toggle, default 1).
     *
     * Port equivalent: start from g_td5.checkpoint_timers_enabled and apply
     * the same zero conditions. */
    g_special_encounter = g_td5.checkpoint_timers_enabled ? 1 : 0;
    if (g_td5.network_active)        g_special_encounter = 0;
    if (g_td5.split_screen_mode > 0) g_special_encounter = 0;
    if (g_td5.wanted_mode_enabled)   g_special_encounter = 0;
    if (g_td5.game_type != 0)        g_special_encounter = 0;
    /* [round I IB3 item 1] The circuit test belongs AFTER LEVELINF.DAT is read (step 5 below): the original tests the
     * circuit flag at 0x0042AE75, right after loading it at 0x0042AE6B. Here g_track_is_circuit still held the PREVIOUS
     * race's track, so a TD6 point-to-point race after a circuit lost its checkpoint timer (armed 0). Applied below
     * once the flag is current. TD5RE_RACE_STATE_RESET=0 = the old early test. */
    if (!td5_env_int("TD5RE_RACE_STATE_RESET", 1, 0, 1) && g_track_is_circuit) g_special_encounter = 0;
    if (td5_roam_active())           g_special_encounter = 0;   /* roam: no timers, no checkpoints */
    TD5_LOG_I(LOG_TAG,
              "InitRace: g_special_encounter=%d (cp_timers=%d gt=%d circuit=%d "
              "net=%d split=%d wanted=%d cops/se_enabled=%d)",
              g_special_encounter,
              g_td5.checkpoint_timers_enabled, (int)g_td5.game_type,
              g_track_is_circuit, g_td5.network_active,
              g_td5.split_screen_mode, g_td5.wanted_mode_enabled,
              g_td5.special_encounter_enabled);

    /* ---- Step 0: Reseed CRT + fill race random seed table ---- */
    /* Original InitializeRaceSession @ 0x0042aa51-0x0042aa80:
     *   PUSH g_raceSessionRandomSeed; CALL srand          -- 0x42aa51
     *   ESI = 0x4aadbc; loop: rand() → [ESI]; ESI+=4      -- 0x42aa5f-0x42aa6f
     *   while ESI < 0x4aadec (12 entries = 0x30 bytes)
     *   rand()                                             -- 0x42aa73 (extra)
     *   EDX = EDX % 20; push EDX → sprintf "load%02d.tga" -- 0x42aa78-0x42aa80
     *
     * g_raceRandomSeedTable: 0x4aadbc..0x4aadec = 12 int32 entries.
     * The 13th rand() (the extra one after the loop) provides the loading
     * screen index via IDIV 20 — that rand() IS the display_loading_screen_tga
     * call's rand() in the port (which calls rand()%20 internally).
     *
     * Port's g_raceSessionRandomSeed equivalent: use timeGetTime() outside
     * trace mode (matches original's non-deterministic path); 0x1A2B3C4D
     * under race_trace_enabled (matches the Frida hook's seed_crt path).
     * [CONFIRMED @ 0x0042aa10 disassembly; InitializeRaceSession body]
     *
     * The 12 seed-table rand() calls advance CRT _holdrand state before the
     * loading screen rand() and any subsequent race-runtime rand() consumers
     * (BuildRaceResultsTable @ 0x40A8C0 uses rand() & 0x1F, etc.). */
    {
        /* Determinism: a recorded race captures its seed; replaying that race
         * RESTORES the captured seed so AI/traffic RNG reproduce the recorded
         * run. Mirrors InitializeRaceSession @0x42AA22-0x42AA4B (non-replay =
         * save g_savedRngSeed; replay = restore it). Without this the port
         * reseeded from GetTickCount() each race → replay = "not my race".
         * Trace mode keeps its fixed seed (crt_seed=0x1A2B3C4D, matching the
         * td5_quickrace.py Frida default) and is never a replay. */
        uint32_t session_seed;
        if (s_replay_mode) {
            session_seed = s_saved_race_seed;
            TD5_LOG_I(LOG_TAG, "InitRace step 0/19: REPLAY restoring saved seed=0x%08X",
                      session_seed);
        } else {
            TD5_NetRaceConfig ncfg;
            if (g_td5.network_active && td5_net_get_race_config(&ncfg)) {
                /* [S31] lockstep: every machine seeds from the host-broadcast
                 * value (takes precedence over the trace fixed seed). */
                session_seed = ncfg.rng_seed;
                TD5_LOG_I(LOG_TAG, "InitRace step 0/19: NET seed=0x%08X", session_seed);
            } else if (g_td5.ini.race_trace_enabled ||
                       g_td5.ini.selftest_deterministic) {
                /* [SELFTEST DETERMINISM] The selftest suite pins the same fixed
                 * seed as the trace path so traffic/AI RNG is reproducible
                 * run-to-run (invariant checks + auto-isolate rely on it),
                 * without needing race_trace_enabled's CSV overhead. */
                session_seed = (uint32_t)0x1A2B3C4D;
            } else {
                session_seed = (uint32_t)GetTickCount();
            }
#ifndef TD5RE_RELEASE
            /* [STALL HARNESS 2026-10-08] DEV-ONLY: pin the per-race seed from
             * the environment. The trace path above fixes it at 0x1A2B3C4D,
             * which makes "does this hold across race seeds" unmeasurable while
             * a trace is running -- exactly the question an AI pile-up has to
             * answer. Unset = no change; a netplay race still wins above. */
            {
                int ov = td5_env_int_opt("TD5RE_RACE_SEED", 0, 0x7FFFFFFF, -1);
                if (ov >= 0) {
                    session_seed = (uint32_t)ov;
                    TD5_LOG_I(LOG_TAG,
                              "InitRace step 0/19: TD5RE_RACE_SEED override seed=0x%08X",
                              session_seed);
                }
            }
#endif
            s_saved_race_seed = session_seed;   /* capture for a later View Replay */
        }
        srand(session_seed);
        /* Drain 12 entries to advance CRT state (port doesn't have the
         * DAT_004aadbc global table but must step _holdrand the same way) */
        for (int i = 0; i < 12; i++) {
            (void)rand();
        }
        TD5_LOG_I(LOG_TAG,
                  "InitRace step 0/19: CRT reseeded (seed=0x%08X) + 12 seed-table rands drained",
                  session_seed);

        /* [integ round Z] The first traffic fill runs inside td5_ai_init_race_actor_runtime
         * (step 11), BEFORE the grid placement publishes this race's start span (step 22); the
         * dynamic spawner's first pass centred its start-clear window on the LAST race's start
         * span (0 in a fresh launch), so the same selftest row placed its first traffic cars
         * elsewhere when it ran after another race. Every race now starts from 0 here.
         * TD5RE_START_SPAN_RACE_RESET=0 keeps the old carry-over (A/B). TD5RE-only (the
         * dynamic spawner is a port addition). */
        if (td5_env_flag_on("TD5RE_START_SPAN_RACE_RESET")) g_td5.track_start_span_index = 0;
        td5_ai_race_reset_police_state();   /* [integ round Z] no cop mark survives into the next race */
        TD5_LOG_I(LOG_TAG, "InitRace step 0/19: start span reset to 0 until the grid is placed "
                  "(TD5RE_START_SPAN_RACE_RESET=%d)", td5_env_flag_on("TD5RE_START_SPAN_RACE_RESET"));

        /* [WHEEL OVERHAUL] Per-race random wheel style per slot, from a private
         * stream off the same seed (does NOT touch the CRT rand() drained
         * above, so faithful AI/traffic RNG is unchanged). */
        td5_game_assign_wheel_styles(session_seed);

        /* [RANDOM COP 2026-06-25] Draw the cop-chase cop(s) from the SAME replicated
         * seed (private stream — does NOT touch the CRT rand() drained above), so the
         * pick is identical on every netplay peer / across a replay yet varies race to
         * race in local split-screen. No-op unless RANDOM COP is on. */
        td5_game_assign_random_cop(session_seed);
    }

    /* ---- Step 1: Display random loading screen TGA (rand()%20) ---- */
    /* The 13th rand() (after the 12 seed-table fills above) is the one
     * the original uses for the loading screen index via IDIV 20. This call
     * internally does rand()%20, which is that 13th rand() in the sequence.
     * [CONFIRMED @ 0x0042aa73-0x0042aa80: extra rand(); IDIV ECX(=0x14)] */
    display_loading_screen_tga();
    TD5_LOG_I(LOG_TAG, "InitRace step 1/19: loading screen displayed for track=%d",
              g_td5.track_index);
    CK("ck1_after_loading_screen");

    /* ---- Step 2: Reset game heap (0x430CB0, 24 MB pool) ---- */
    loadscreen_phase(2, "Resetting game heap");
    td5_plat_heap_reset();
    TD5_LOG_I(LOG_TAG, "InitRace step 2/19: heap reset complete");
    CK("ck2_after_heap_reset");

    /* [#10 race telemetry] Zero all per-racer summary metrics at the start of
     * every race so the post-race summary reflects only this race. Accumulated
     * each live sim tick by td5_physics_accumulate_metrics(). */
    td5_physics_reset_metrics();
}

static void init_race_slot_states(void)
{
    /* ---- Step 3: Configure race slot states (player/AI/disabled) ---- */
    loadscreen_phase(3, "Configuring race slots");
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_slot_state[i].state       = (i == 0) ? 1 : 0;  /* slot 0 = player */
        s_slot_state[i].companion_1 = 0;
        s_slot_state[i].companion_2 = 0;
        s_slot_state[i].reserved    = 0;
        s_slot_finish_place[i]      = 0;  /* per-viewport finish indicator reset */
    }
    /* If split-screen, slots 1..num_human_players-1 are also human players
     * [PORT ENHANCEMENT: N-way split, was just slot 1]. */
    if (g_td5.split_screen_mode > 0) {
        int humans = g_td5.num_human_players;
        if (humans > TD5_MAX_VIEWPORTS) humans = TD5_MAX_VIEWPORTS;
        for (int i = 1; i < humans && i < TD5_MAX_RACER_SLOTS; i++)
            s_slot_state[i].state = 1;
    }
    /* Time trial single-player: disable slot 1 (no ghost car yet) */
    if (g_td5.time_trial_enabled && g_td5.split_screen_mode == 0) {
        s_slot_state[1].state = 3;  /* disabled */
        TD5_LOG_I(LOG_TAG, "Time trial single-player: slot 1 disabled");
    }
    /* Solo synth (user-facing TT, see ConfigureGameTypeFlags case 7): force
     * slots 1..5 to state=3 (INACTIVE) so the player runs alone without
     * AI rear-ends. Mirrors the Frida hook's onLeave InitializeRaceSession
     * suppressor on the original side. The runtime AI/physics paths see
     * single race (game_type=0) so both sides take the same code path.
     *
     * SoloAISlot debug knob: slot 0 stays active (camera tracks slot 0),
     * but its initial route-selector parity is overridden to simulate
     * slot N's behavior (see td5_ai.c InitializeRaceActorRuntime). */
    if (g_td5.solo_mode_synth && g_td5.split_screen_mode == 0) {
        for (int i = 1; i < TD5_MAX_RACER_SLOTS; i++) {
            s_slot_state[i].state = 3;  /* inactive */
        }
        TD5_LOG_I(LOG_TAG,
                  "Solo synth: slots 1..5 INACTIVE, slot 0 simulates SoloAISlot=%d",
                  g_td5.ini.solo_ai_slot);
    }
    /* SoloRace debug (2026-05-30): force slots 1..5 inactive so the player
     * races alone and always finishes 1st — lets the victory star/position
     * overlay be tested without out-driving the AI. Unlike solo_mode_synth this
     * applies NO AI emulation to slot 0 (the human still drives normally). */
    if (g_td5.ini.solo_race && g_td5.split_screen_mode == 0) {
        for (int i = 1; i < TD5_MAX_RACER_SLOTS; i++) {
            s_slot_state[i].state = 3;  /* inactive */
        }
        TD5_LOG_I(LOG_TAG, "SoloRace: slots 1..5 INACTIVE (player races alone)");
    }

    /* Mark unused racer slots as disabled based on the current mode */
    {
        int racer_slot_count = g_td5.time_trial_enabled ? 2 : TD5_MAX_RACER_SLOTS;
        /* Single race / Quick Race (no special mode): honor the configured
         * humans+opponents count [PORT ENHANCEMENT — Quick Race player setup].
         * Slots 0..effective-humans-1 are already human (slot 0 always, slot 1
         * when split>0); the remaining active slots up to total are AI; slots
         * beyond total are disabled here. Guarded on num_human_players>=1 so an
         * un-configured launch (counts still 0) keeps the full 6-car grid.
         * Default (1 human + 5 AI = 6) disables nothing — legacy behavior. */
        if (!g_td5.time_trial_enabled && !g_td5.drag_race_enabled &&
            !g_td5.wanted_mode_enabled && g_td5.num_human_players >= 1) {
            int total = g_td5.num_human_players + g_td5.num_ai_opponents;
            if (total < 1) total = 1;
            if (total > TD5_MAX_RACER_SLOTS) total = TD5_MAX_RACER_SLOTS;
            racer_slot_count = total;
            TD5_LOG_I(LOG_TAG,
                      "InitRace: single-race racer count=%d (humans=%d opponents=%d)",
                      total, g_td5.num_human_players, g_td5.num_ai_opponents);
        }
        for (int i = racer_slot_count; i < TD5_MAX_RACER_SLOTS; i++) {
            s_slot_state[i].state = 3;  /* disabled */
        }
    }
    /* Drag race: slots uVar18..5 forced to state=3 (decoration).
     * [CONFIRMED @ InitializeRaceSession 0x0042ac8e + uVar18 init 0x0042ac66]
     * Original: uVar18 = (g_twoPlayerModeEnabled != 0) + 1 → SP drag spawns
     * only slot 0 active, slots 1..5 all decoration; 2P drag keeps slot 1
     * active (P2) and slots 2..5 decoration.
     *
     * [PORT ENHANCEMENT — diverges from original]
     * Keeping slot 1 at decoration_start=1 (faithful) leaves a fully-prepared
     * slot inert at span=1 (parked at the strip start), which is the bug the user
     * reported as "no car beside me, two stationary cars at the back." The port
     * instead derives decoration_start from the LANE COUNT, so every lane gets a
     * live car (slot 0 human, the rest AI in SP, P2 in 2P split).
     * [SP DRAG OPPONENTS 2026-08-19] For SP that lane count follows the OPPONENTS
     * row on RACE OPTIONS: field = 1 human + num_ai_opponents, so choosing the
     * opponent count IS choosing the lane count. Note the generic racer-count
     * block above explicitly EXCLUDES drag, so it does not also clamp the field. */
    if (g_td5.drag_race_enabled) {
        /* [DRAG DYNAMIC FIELD 2026-06-27] One active car per lane: the field
         * scales with humans+AI (td5_game_drag_field_size), and the track is
         * widened to the same count in td5_track_drag_apply_geometry. Slots
         * 0..field-1 keep their base-init state (slot 0 human, the rest AI, and
         * split-screen humans 1..N), slots field..MAX become decoration. The
         * per-slot asset loop below preps a car for every active slot. */
        int decoration_start = td5_game_drag_active_racers();
        if (decoration_start < 1) decoration_start = 1;
        if (decoration_start > TD5_MAX_RACER_SLOTS) decoration_start = TD5_MAX_RACER_SLOTS;
        for (int i = decoration_start; i < TD5_MAX_RACER_SLOTS; i++) {
            s_slot_state[i].state = 3;
        }
        /* [DRAG Phase 2] Fresh lane-change state so each car aims at its spawn
         * lane (lazy-init picks up the derived sub_lane on the first drag tick). */
        td5_input_drag_reset();
        TD5_LOG_I(LOG_TAG,
                  "Drag race: %d active racers (one per lane), slots %d..%d decoration (split=%d)",
                  decoration_start, decoration_start, TD5_MAX_RACER_SLOTS - 1,
                  g_td5.split_screen_mode);
    }
    /* Cop Chase (game_type 8): original sets g_racerCount=2 for all non-zero
     * game types [CONFIRMED @ InitializeRaceActorRuntime 0x00432E60:
     *   if (g_selectedGameType != 0) g_racerCount = 2].
     * Slots 2..5 are disabled [CONFIRMED @ InitializeRaceSession 0x0042AB91:
     *   if (TVar16 != 0) slots 2..5 set to state=3].
     * Only slot 0 (player) and slot 1 (cop AI) are active.
     * Slot 1 uses standard UpdateActorTrackBehavior (route following) to
     * pursue the player along the track — the "cop pursuit" is implicit in
     * the rubber-band / route system keeping slot 1 behind slot 0.
     *
     * The wanted-mode AI gate in UpdateRaceActors reads gWantedDamageStateTable
     * per slot [CONFIRMED @ 0x00436E1D]: blocks track-behavior only when
     * mode=ON AND damage_table[slot]==0. Original initialises the table to
     * 0x1000 per slot in InitializeWantedHudOverlays [CONFIRMED @ 0x0043D2FC:
     *   _gWantedDamageStateTable = 0x10001000].
     * Port uses ACTOR_ENCOUNTER_STATE (offset 0x384) in place of the separate
     * damage table — initialize it to 0x1000 so cops run from tick 1. */
    if (g_td5.wanted_mode_enabled) {
        /* MP cop chase keeps the human suspects + the AI-cop slot active; SP
         * wanted mode keeps the faithful slots 0-1. Slots 0..humans-1 are already
         * human (1) and the AI-cop slot (= num_human_players) is AI (0); only the
         * slots past the field get disabled. */
        /* [SP COP CHASE FIELD 2026-08-20] Field size (SP now follows OPPONENTS)
         * comes from the shared td5_game_cop_chase_field() so this and the AI's
         * mirror in td5_ai_init_race_state cannot drift apart. */
        int keep = td5_game_cop_chase_field();
        if (keep <= 0) keep = 2;   /* defensive: 1 player-cop + 1 AI suspect */
        for (int i = keep; i < TD5_MAX_RACER_SLOTS; i++) {
            s_slot_state[i].state = 3;  /* disabled */
        }
        TD5_LOG_I(LOG_TAG, "Cop Chase: active field=%d (1 cop + %d suspect(s)), slots %d..%d disabled",
                  keep, keep - 1, keep, TD5_MAX_RACER_SLOTS - 1);
    }
    /* Player-as-AI autopilot: mirrors original attract-mode at
     * InitializeRaceSession 0x0042ACCF, which writes
     *   slot[0].state = 1 - (g_attractModeDemoActive | g_benchmarkModeActive)
     * Dropping slot 0 to state=0 (AI) routes it through
     * td5_physics_update_ai at td5_physics.c:463 and makes td5_game skip
     * td5_input_update_player_control(0) at td5_game.c:1538/1559. */
    /* [PORT: N-way] player_is_ai puts EVERY local human slot on AI autopilot
     * (not just slot 0), so all split-screen cars drive themselves — handy for
     * testing the panes without N controllers. */
    if (g_td5.ini.player_is_ai) {
        int humans = g_td5.num_human_players;
        if (humans < 1) humans = 1;
        if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
        for (int i = 0; i < humans; i++) {
            if (s_slot_state[i].state == 1) s_slot_state[i].state = 0;
        }
        TD5_LOG_I(LOG_TAG,
                  "InitRace: player_is_ai=1 -> %d human slot(s) switched to AI autopilot",
                  humans);
    } else if (g_td5.ini.others_ai) {
        /* [PORT: N-way] AI-drive every local human slot EXCEPT slot 0, so the
         * user drives player 1 while the other split-screen panes self-drive.
         * Slot 0 keeps state==1 (human) and the slot-0 AI-dispatch paths key
         * off player_is_ai (not others_ai), so its input path stays live. */
        int humans = g_td5.num_human_players;
        if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
        for (int i = 1; i < humans; i++) {
            if (s_slot_state[i].state == 1) s_slot_state[i].state = 0;
        }
        TD5_LOG_I(LOG_TAG,
                  "InitRace: others_ai=1 -> human slots 1..%d on AI autopilot "
                  "(slot 0 = human)",
                  humans - 1);
    }
    /* [MP AI TEST PLAYERS 2026-06-25] The dev "add AI player" lobby tool fills
     * human-pool slots with simulated players. Each such slot occupies a real
     * split-screen viewport but is AI-driven, so flip exactly the masked slots to
     * state=0 (AI autopilot) — same mechanism as others_ai, but per-slot from the
     * frontend mask instead of a global INI knob. Slot 0 (the human at the wheel)
     * is never in the mask. Runs after player_is_ai/others_ai so it composes with
     * them; before the network override (which re-marks net slots human). */
    if (g_td5.mp_ai_player_mask) {
        int humans = g_td5.num_human_players, did = 0;
        if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
        for (int i = 0; i < humans; i++) {
            if (((g_td5.mp_ai_player_mask >> i) & 1u) && s_slot_state[i].state == 1) {
                s_slot_state[i].state = 0;  /* AI test-player */
                did++;
            }
        }
        TD5_LOG_I(LOG_TAG,
                  "InitRace: mp_ai_player_mask=0x%X -> %d simulated AI player slot(s)",
                  g_td5.mp_ai_player_mask, did);
    }
    /* [DEMO FIX #3 2026-06-15] Attract demo: the PLAYER car (slot 0) must be
     * AI-driven, exactly like the opponents — it's an attract demo, nobody is
     * holding the wheel. Mirrors the original InitializeRaceSession @0x0042ACCF
     *   slot[0].state = 1 - (g_attractModeDemoActive | g_benchmarkModeActive)
     * which drops slot 0 to state=0 (AI) whenever the attract demo is active.
     * Dropping slot 0 to state=0 routes it through td5_physics_update_ai +
     * td5_ai_tick (the opponent path) AND makes the in-race input dispatch skip
     * td5_input_update_player_control(0) — so the demo car drives itself.
     *
     * This is the SAME mechanism g_td5.ini.player_is_ai uses above; demo just
     * applies it to slot 0 unconditionally while the attract demo runs (no INI
     * knob needed — the menu sets s_demo_mode via td5_game_set_demo_mode). Demo
     * never plays back recorded input (that is View Replay / s_replay_mode), so
     * unlike the player_is_ai parity hack we do NOT also feed slot 0's input —
     * the AI fully owns the car.
     *
     * Gated by TD5RE_DEMO_FIX (cached, default ON): "0" reverts to the old
     * behaviour (slot 0 stays state=1 in demo → car sits as if a human with no
     * input were driving). Non-demo races never enter this block (s_demo_mode==0
     * unless the attract demo launched it), so normal play is byte-unchanged. */
    if (s_demo_mode) {
        static int s_demo_fix_init = 0;
        static int s_demo_fix_enabled = 1;
        if (!s_demo_fix_init) {
            s_demo_fix_enabled = td5_env_flag_on("TD5RE_DEMO_FIX");  /* default ON */
            s_demo_fix_init = 1;
            TD5_LOG_I(LOG_TAG, "Demo AI-drive (slot 0): %s",
                      s_demo_fix_enabled ? "enabled" : "disabled (slot 0 stays human)");
        }
        if (s_demo_fix_enabled && s_slot_state[0].state == 1) {
            s_slot_state[0].state = 0;   /* AI-drive the demo player car */
            TD5_LOG_I(LOG_TAG,
                      "InitRace: demo mode -> slot 0 switched to AI autopilot");
        }
    }
    /* [ITEM 2 2026-06-19] Network race: every roster-occupied slot is a HUMAN
     * player driven by the lockstep-exchanged input bits, not AI. The roster
     * (td5_net_is_slot_active) is replicated identically on every peer, so this
     * marks the SAME slots on all machines -> deterministic. (Marking only the
     * LOCAL slot would DESYNC: the host would mark slot 0 while a client marks
     * slot 1, handing the AI module a different slot set per machine.) Without
     * this, a joining client's own car (net slot >= 1) stayed state=0 and the
     * AI overwrote its controls every tick -- the "player is AI" the user saw.
     * Runs last so it overrides the grid-fill / disable passes above. */
    if (g_td5.network_active) {
        for (int i = 0; i < TD5_MAX_RACER_SLOTS && i < TD5_NET_MAX_PLAYERS; i++)
            if (td5_net_is_slot_active(i))
                s_slot_state[i].state = 1;
    }
    /* [FIX 2026-06-30 throttle/camera desync] Restore the original's SINGLE
     * human-control invariant for LOCAL split-screen. The original
     * (UpdateVehicleActor @0x00406650) gates both the throttle path
     * (player input -> actor+0x33E) and the human-vs-AI dynamics dispatch on ONE
     * per-actor control-source flag, re-established every race. The port split
     * that into TWO gates that can DESYNC across a cup/series: the per-slot input
     * update keys on s_slot_state[i].state==1 (td5_game.c:5717 countdown / 5985
     * racing), while the camera-change/poll path keys on the local human count
     * s_active_players (td5_input.c:747) — set from this same num_human_players at
     * step 15. The reported bug — a split-screen player on a SUBSEQUENT cup race
     * who can change the camera but cannot accelerate — is exactly this desync:
     * the slot is still a live local human (camera works) yet its state was left
     * != 1 by some stale input across the series, so td5_input_update_player_control
     * is skipped and throttle never reaches actor+0x33E.
     *
     * The network pass above already guarantees robustness by force-marking every
     * active roster slot human LAST; local split-screen had no equivalent. Mirror
     * it: re-assert state=1 for every live LOCAL HUMAN POSITION (i <
     * num_human_players — the SAME membership that drives the camera the player
     * just used), UNLESS the user explicitly put that slot on AI autopilot
     * (player_is_ai / others_ai co-op / the AI-test-player mask / attract demo).
     * Running LAST overrides any earlier mis-derivation; at race start no slot has
     * finished yet, so clearing a stale state==2 (finished in the previous series
     * race) is correct. By construction camera-works => slot in num_human_players
     * => state forced to 1 => throttle works, so the two gates can no longer
     * disagree for a genuine human. A WARN fires only when a slot is actually
     * repaired, capturing the exact stale trigger in race.log. */
    if (g_td5.split_screen_mode > 0 && !g_td5.network_active) {
        int rep_humans = g_td5.num_human_players;
        if (rep_humans > TD5_MAX_VIEWPORTS)   rep_humans = TD5_MAX_VIEWPORTS;
        if (rep_humans > TD5_MAX_RACER_SLOTS) rep_humans = TD5_MAX_RACER_SLOTS;
        for (int i = 0; i < rep_humans; i++) {
            if (g_td5.ini.player_is_ai)               continue; /* every human on AI autopilot */
            if (g_td5.ini.others_ai && i > 0)         continue; /* co-op AI (slot 0 stays human) */
            if ((g_td5.mp_ai_player_mask >> i) & 1u)  continue; /* simulated AI test player */
            if (s_demo_mode && i == 0)                continue; /* attract demo drives slot 0 */
            if (s_slot_state[i].state == 3)           continue; /* legitimately disabled (TT/drag decoration) */
            if (s_slot_state[i].state != 1) {
                TD5_LOG_W(LOG_TAG,
                          "InitRace: REPAIR live human slot %d state %d->1 "
                          "(split=%d humans=%d mask=0x%X others_ai=%d demo=%d) "
                          "-- throttle/camera gate desync guard",
                          i, s_slot_state[i].state, g_td5.split_screen_mode,
                          g_td5.num_human_players, g_td5.mp_ai_player_mask,
                          g_td5.ini.others_ai, s_demo_mode);
                s_slot_state[i].state = 1;
            }
        }
    }
    /* Propagate player/AI state to physics module for dynamics dispatch */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        td5_physics_set_race_slot_state(i, s_slot_state[i].state == 1 ? 1 : 0);
    }
    TD5_LOG_I(LOG_TAG,
              "InitRace step 3/19: race slots configured split=%d time_trial=%d traffic=%d",
              g_td5.split_screen_mode, g_td5.time_trial_enabled, g_td5.traffic_enabled);
    g_game_type = g_td5.game_type;
    g_split_screen_mode = g_td5.split_screen_mode;
    g_replay_mode = s_replay_mode;
    g_demo_mode   = s_demo_mode;
    s_replay_abort_pending = 0;   /* fresh per race */
    /* Racer count:
     *   Time trial: 1 (or 2 in split-screen)
     *   Cop Chase (wanted) / any non-zero game_type: 2
     *     [CONFIRMED @ InitializeRaceActorRuntime 0x00432E60:
     *      if (g_selectedGameType != 0) g_racerCount = 2]
     *   Normal race: 6 */
    if (g_td5.time_trial_enabled) {
        g_racer_count = (g_td5.split_screen_mode > 0) ? 2 : 1;
    } else if (g_td5.wanted_mode_enabled) {
        /* MP cop chase: human suspects + AI-cop slot. SP wanted: faithful 2. */
        int f = td5_game_cop_chase_field();
        g_racer_count = (f > 0) ? f : 2;  /* SP: slot 0 = player-cop + suspects */
    } else if (g_td5.num_human_players >= 1) {
        /* Single race / Quick Race: humans + opponents (<=6) [PORT ENHANCEMENT].
         * Default (1+5) yields 6 — legacy behavior. */
        int total = g_td5.num_human_players + g_td5.num_ai_opponents;
        if (total < 1) total = 1;
        if (total > TD5_MAX_RACER_SLOTS) total = TD5_MAX_RACER_SLOTS;
        g_racer_count = total;
    } else {
        g_racer_count = TD5_MAX_RACER_SLOTS;
    }
    /* SoloRace debug override: 1-racer race (player always 1st). */
    if (g_td5.ini.solo_race && g_td5.split_screen_mode == 0) {
        g_racer_count = 1;
        TD5_LOG_I(LOG_TAG, "SoloRace: g_racer_count=1 (opponents disabled)");
    }

    /* [PORT ENHANCEMENT] Racer/traffic slot boundary. Legacy <=6-racer races
     * keep the faithful slot-6 traffic base (so the slot-9 cop encounter and
     * traffic stay byte-faithful); a >6-racer split-screen field pushes traffic
     * to slot TD5_TRAFFIC_SLOT_BASE and runs with traffic/cops OFF (the cop
     * subsystem is hardwired to the 6+6 layout — out of scope for big fields). */
    g_traffic_slot_base = (g_racer_count > TD5_LEGACY_RACE_SLOTS)
                          ? TD5_TRAFFIC_SLOT_BASE : TD5_LEGACY_RACE_SLOTS;
    if (g_racer_count > TD5_LEGACY_RACE_SLOTS && g_td5.special_encounter_enabled) {
        /* [PORT: N-way] The slot-9 special-encounter COP is hardwired to the
         * legacy 6+6 layout; in a >6-racer field slot 9 is a normal racer, so
         * disable just the special encounter. REGULAR traffic is kept and stays
         * faithful — it spawns at g_traffic_slot_base (16) and behaves exactly
         * as the original (position-relative). */
        TD5_LOG_I(LOG_TAG,
                  "InitRace: >6-racer field (%d) -> special-encounter cop disabled "
                  "(slot-9 layout); regular traffic kept faithful", g_racer_count);
        g_td5.special_encounter_enabled = 0;
    }
}

/* [R14 GENPERF 2026-09-03] Auto-track generation on a WORKER THREAD under the
 * loading screen. The build takes 20-35 s and used to run synchronously inside
 * td5_asset_load_level, so the window sat "Not Responding" for the whole wait
 * and users read it as a crash. Now the main thread keeps the splash on screen,
 * pumps window messages and draws a progress bar fed by td5_trackgen_progress()
 * while the worker generates. What makes the split safe: the worker touches
 * only the generator's own state, the level files and the track registry, and
 * the main thread touches NONE of those until the join -- it only redraws the
 * already-uploaded splash texture. Logging is mutex-protected. */
typedef struct { int restart; int streamed; int ok; TD5_FpEnv fp; } AutoTrackGenJob;

static void autotrack_gen_thread(void *arg)
{
    AutoTrackGenJob *job = (AutoTrackGenJob *)arg;
    /* [R14 GENPERF] The generator's output must not depend on WHICH thread
     * builds it: the FP control state is per-thread and this port runs a
     * non-default one. Adopt the main thread's environment before touching
     * anything else -- see the contract in td5_platform.h. (This was raw
     * _controlfp_s until the td5_plat_fpenv pair landed; same two registers,
     * one owner.) */
    td5_plat_fpenv_apply(&job->fp);
    job->ok = td5_trackgen_prepare_race(job->restart, job->streamed);
}

static void autotrack_generate_under_splash(void)
{
    AutoTrackGenJob job;
    void *thread;
    int start_ms, frames = 0, done = 0;

    job.restart = s_race_reinit_is_restart;
    /* [SCENERY STREAMING] Decided HERE, not in the generator: this module sees
     * both the producer and the consumer, so it is the one place that may ask.
     * Streamed = geometry only now (~0.4 s), scenery on the worker once the
     * level has loaded. TD5RE_AUTOTRACK_STREAM=0 restores the whole build. */
    job.streamed = td5_tgstream_enabled();
    job.ok = 0;
    s_race_reinit_is_restart = 0;
    td5_plat_fpenv_capture(&job.fp);

    /* [STUDIO x R14 GENPERF] The AUTO TRACK STUDIO screen builds its route
     * preview on its own worker, walking the SAME generator statics (private
     * RNG, biome grid) a real build does. That join used to sit in
     * td5_asset_load_level, immediately before the synchronous regenerate;
     * generation now happens here instead, so the join moves with it -- and
     * it must happen on THIS thread BEFORE the generation worker starts, or
     * the two workers would race over those statics. Not optional (see the
     * threading contract in td5_trackgen_preview.h). */
    td5_tgprev_cancel_join();
    /* [SCENERY STREAMING] Same reason, one worker further out: the PREVIOUS
     * race's scenery stream may still be publishing into the table this load is
     * about to replace, and it reads the same generator statics the build below
     * overwrites. Join it here, before the generation worker starts, for the
     * same reason the preview join is here and not in td5_asset_load_level. */
    td5_tgstream_cancel_join();

    /* Same splash as step 1 (no extra rand() -- see s_loadscreen_index), and the
     * same status line the other phases use: this build is the longest single
     * phase of the load (20-35 s), so naming it is what stops it reading as a
     * hang. The bar is driven by the generator's own 0..100 progress below.
     * ensure/upload run unconditionally so the splash still shows with the
     * status line disabled (loadscreen_phase is a no-op in that case). */
    loadscreen_ensure_pixels();
    loadscreen_upload();
    loadscreen_phase(4, "Generating auto track");

    start_ms = td5_plat_time_ms();
    TD5_LOG_I(LOG_TAG, "Auto track: generating on a worker thread (restart=%d)", job.restart);
    thread = td5_env_flag_off("TD5RE_TG_SYNC") ? NULL : td5_plat_thread_create(autotrack_gen_thread, &job);
    if (!thread) {
        TD5_LOG_W(LOG_TAG, "Auto track: thread create failed -- generating synchronously");
        autotrack_gen_thread(&job);
        done = 1;
    }
    while (!done) {
        int pct = td5_trackgen_progress();

        loadscreen_draw_frame(pct, 1);
        frames++;
        if (pct >= 100 || td5_plat_time_ms() - start_ms > 600000) {
            /* progress 100 is set by the worker at the very end; join to be sure */
            done = 1;
        } else {
            td5_plat_sleep(16);
        }
    }
    if (thread) td5_plat_thread_join(thread);
    if (!job.ok)
        TD5_LOG_W(LOG_TAG, "Auto track: generation FAILED; reusing the previous build on disk");
    TD5_LOG_W(LOG_TAG, "Auto track: ready in %d ms (%d splash frames, restart=%d, fp mxcsr=%04x cw=%04x)",
              td5_plat_time_ms() - start_ms, frames, job.restart,
              job.fp.mxcsr, job.fp.x87cw);
}

static void init_race_level_and_assets(void)
{
    /* ---- Step 4: Load track runtime data ---- */
    /* [R14 GENPERF] AUTO-GENERATED: (re)build the level under the splash first.
     * [DRAG vs AUTO SLOT 2026-09-28] A drag race always loads the drag strip
     * (level030, td5_asset.c level_number chokepoint) but keeps the menu's
     * track_index, so with the AUTO-GENERATED track selected a drag race spent
     * the full generation for a level it never loads. Skip it under the SAME
     * condition that picks level030 (battle mode excluded there too). */
    int drag_strip = (g_td5.game_type == TD5_GAMETYPE_DRAG_RACE || td5_game_drag_mp_active())
                     && !td5_game_battle_mode_active();
    /* [roam SA] Only the AUTO TRACK is generated. A real place's geo slot is raced in the free-roam
     * city on its own host files ([GEO FREE ROAM F2-F]: never rebuilt); the strip geo BUILD that
     * generated level09x for it is deleted, so a geo slot reaching here outside a roam session (no menu
     * path does: the GEOSPATIAL entry arms a roam session) races track 0 instead. */
    if (td5_trackgen_is_geo_slot(g_td5.track_index) && !td5_roam_active()) {
        TD5_LOG_E(LOG_TAG, "InitRace: geo slot %d outside a roam session has no level; racing track 0",
                  g_td5.track_index);
        g_td5.track_index = 0;
    }
    if (td5_trackgen_is_auto_slot(g_td5.track_index) && !td5_roam_active()) {
        td5_trackgen_set_target_slot(g_td5.track_index);
        if (drag_strip)
            TD5_LOG_I(LOG_TAG, "Auto track: skipped, drag race loads the drag strip (track_index=%d)",
                      g_td5.track_index);
        else
            autotrack_generate_under_splash();
    }
    else
        s_race_reinit_is_restart = 0;
    /* NOTE: td5_asset_load_level sets g_td5.track_type from LEVELINF.DAT,
     * so g_track_is_circuit / g_track_type_mode must be derived after this call. */
    loadscreen_phase(5, "Loading track data");
    td5_asset_load_level(g_td5.track_index);
    /* [GEO FREE ROAM F2-A] the host level's LEVELINF must not turn roam into a circuit
     * (lap counter, lap logic, checkpoint timers): roam is point-to-point with no finish */
    if (td5_roam_active()) g_td5.track_type = TD5_TRACK_POINT_TO_POINT;
    g_track_is_circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    g_track_type_mode = g_track_is_circuit ? 1 : 0;
    /* [round I IB3 item 1] the checkpoint-timer gate's circuit test, now that the flag names THIS track
     * [CONFIRMED @ 0x0042AE75, after the LEVELINF load at 0x0042AE6B] */
    if (g_track_is_circuit && g_special_encounter && td5_env_int("TD5RE_RACE_STATE_RESET", 1, 0, 1)) {
        g_special_encounter = 0;
        TD5_LOG_I(LOG_TAG, "InitRace: circuit track -> g_special_encounter=0 (checkpoint timers off)");
    }
    /* [RT RESTART HANG FIX 2026-08-12] The models blob + mesh/texture caches were
     * just freed & re-parsed by td5_asset_load_level. On a SAME-TRACK restart there
     * is no device-loss and no HIGH<->LOW switch, so td5_rt_warmup_prepare/td5_rt_frame
     * (which only rebuild when s_track_chunk_count==0 / !s_scenery_fed) keep the STALE
     * race-1 track/scenery BLAS + an actor-mesh cache keyed on now-freed pointers ->
     * a freeze under RT HIGH that reads as "stuck on the loading splash" (dev ini
     * ships Reflections=1/ReflectionQuality=2, so this bites by default). Force a
     * clean teardown here so warmup rebuilds from the reloaded level in watchdog-safe
     * chunks on the loading screen. No-op when RT is unavailable / LOW. */
    td5_rt_level_unload();
    /* [task#14] Un-break all TD6 breakable props for the new race (lampposts/
     * bins re-stand). Load already zeroes these; this also covers a same-track
     * restart that reuses the already-loaded level. No-op on non-prop tracks. */
    td5_track_td6_props_reset_broken();
    TD5_LOG_I(LOG_TAG, "InitRace step 4/19: level runtime loaded track=%d is_circuit=%d", g_td5.track_index, g_track_is_circuit);
    CK("ck4_after_load_level");

    /* [FIX 2026-05-25 circuit-checkpoint-timer-decrement]: the circuit clear
     * at line 1157 reads g_track_is_circuit BEFORE td5_asset_load_level (just
     * above) sets it from LEVELINF.DAT. On the first race of a session
     * g_track_is_circuit is 0 (default); on subsequent races it carries the
     * previous race's value. Either way it can leak g_special_encounter=1 into
     * a circuit race, which makes (a) tick_pending_finish_timer decrement
     * s_metrics[].timer_ticks every sub-tick (it early-returns on
     * g_special_encounter==0) and (b) the bit-0x40 metric-digit HUD widget
     * draw the P2P countdown (gated on g_special_encounter!=0 at
     * td5_hud.c:2314). Result: a 3-digit countdown that "runs out of time"
     * on circuit races, despite the step-21 init seeding timer_ticks=0x7FFF.
     * Re-apply the circuit clear now that g_track_is_circuit reflects the
     * loaded track. */
    if (g_track_is_circuit && g_special_encounter != 0) {
        g_special_encounter = 0;
        TD5_LOG_I(LOG_TAG,
                  "InitRace: g_special_encounter cleared post-load (circuit track)");
    }

    /* ---- Step 4a: Per-level traffic gate from LEVELINF+0x30 ----
     * Faithful port of InitializeRaceSession @ 0x0042AE7A-0x0042AE80:
     *     if (g_trackEnvironmentConfig[0xc] == 0)   // int32 index 0xc = byte +0x30
     *         gTrafficActorsEnabled = 0;
     * LEVELINF+0x30 (int32): 1 = traffic allowed, 0 = no traffic.
     * Byte-verified across all 20 level archives (Moscow/001=0x01,
     * Newcastle/029=0x00, circuits 028/037=0x00, drag 030=0x00).
     * MUST run before step 5b below, which loads traffic vehicle meshes
     * predicated on traffic_enabled. */
    if (g_track_environment_config) {
        int32_t levelinf_traffic_flag = 0;
        memcpy(&levelinf_traffic_flag, g_track_environment_config + 0x30, sizeof(int32_t));
        TD5_LOG_I(LOG_TAG, "InitRace step 4a: LEVELINF traffic flag (+0x30) = %d", levelinf_traffic_flag);
        if (levelinf_traffic_flag == 0 && g_td5.traffic_enabled) {
            /* [dynamic-traffic OnCircuits] The dynamic spawner needs no
             * TRAFFIC.BUS and handles ring wrap, so circuits (and TD6
             * conversions, whose synthesized LEVELINF zeroes this flag) can
             * carry ambient traffic — keep the toggle's value and let step 5b
             * fall back to a default model row. Faithful behavior (clear)
             * with Dynamic=0 or OnCircuits=0. */
            if (g_td5.ini.traffic_dynamic && g_td5.ini.traffic_dyn_circuits) {
                TD5_LOG_I(LOG_TAG,
                          "InitRace step 4a: LEVELINF+0x30=0 on track=%d (is_circuit=%d) "
                          "— OVERRIDDEN by [Traffic] Dynamic+OnCircuits (traffic stays on)",
                          g_td5.track_index, g_track_is_circuit);
            } else {
                TD5_LOG_I(LOG_TAG,
                          "InitRace step 4a: LEVELINF+0x30=0 on track=%d (is_circuit=%d) — clearing traffic_enabled",
                          g_td5.track_index, g_track_is_circuit);
                g_td5.traffic_enabled = 0;
            }
        }
    }

    /* [round UB 2026-11-08] One line with every race option as THIS race runs it,
     * after the per-mode overrides above (drag, traffic battle, net, LEVELINF):
     * docs/RACE_OPTIONS_MATRIX.md reads "reaches the race" off this line and the
     * u5-* selftest rows assert it. collisions: the physics flag is inverted
     * (0 = on). */
    TD5_LOG_I(LOG_TAG,
              "RACE OPTIONS USED: gt=%d tt_synth=%d wanted=%d drag=%d mp_mode=%d net=%d track=%d rev=%d "
              "laps=%d traffic=%d vol=%d police=%d opponents=%d tier=%d collisions=%d cp_timers=%d circuit=%d",
              (int)g_td5.game_type, g_td5.solo_mode_synth, g_td5.wanted_mode_enabled,
              g_td5.drag_race_enabled, (int)g_td5.mp_mode_config.mode, g_td5.network_active,
              g_td5.track_index, g_td5.reverse_direction, g_td5.circuit_lap_count,
              g_td5.traffic_enabled, g_td5.traffic_volume, g_td5.special_encounter_enabled,
              g_td5.num_ai_opponents, g_td5.difficulty_tier,
              td5_physics_get_collisions_flag() == 0 ? 1 : 0, g_special_encounter,
              g_track_is_circuit);

    /* ---- Step 4b: Initialize per-track fog from LEVELINF.DAT ----
     * Original: 0x42AE56 reads fog_enable at +0x5C, fog RGB at +0x60..+0x62,
     * constructs color = (R<<16)|(G<<8)|B and passes to FUN_0040af10. */
    if (g_track_environment_config) {
        int32_t fog_enable;
        memcpy(&fog_enable, g_track_environment_config + 0x5C, sizeof(int32_t));
        if (fog_enable && g_td5.ini.fog_enabled) {
            uint8_t fog_r = g_track_environment_config[0x60];
            uint8_t fog_g = g_track_environment_config[0x61];
            uint8_t fog_b = g_track_environment_config[0x62];
            uint32_t fog_color = ((uint32_t)fog_r << 16) | ((uint32_t)fog_g << 8) | (uint32_t)fog_b;
            td5_render_configure_fog(fog_color, 1);
            TD5_LOG_I(LOG_TAG, "Fog enabled from LEVELINF: color=0x%06X (R=%02X G=%02X B=%02X)",
                      fog_color, fog_r, fog_g, fog_b);
        } else {
            td5_render_configure_fog(0x808080, 0);
            TD5_LOG_I(LOG_TAG, "Fog disabled (levelinf_flag=%d user_pref=%d)",
                      fog_enable, g_td5.ini.fog_enabled);
        }
    } else {
        td5_render_configure_fog(0x808080, 0);
        TD5_LOG_I(LOG_TAG, "Fog disabled (no LEVELINF data)");
    }

    /* ---- Step 4b: Initialize race sound resources ---- */
    td5_sound_init_race_resources();

    /* ---- Cop Chase: force every HUMAN cop into a POLICE car ----
     * [FIX 2026-05-30 cop-chase, generalized 2026-07-04 for RANDOM COP / multi-cop]
     * Faithful to the original car-select clamp for game_type 8:
     * CarSelectionScreenStateMachine @ 0x0040E0B3 restricts the player's EXT car
     * id to 0x21..0x24 = the 4 police cars (cop/sp5/sp6/sp7.zip = port
     * s_car_zip_paths indices 33..36 = Police Cerbera/Mustang/Charger/Camaro).
     *
     * A MANUALLY role-picked human cop already only had police cars available
     * at car-select time (mp_simul_set_pane_roster restricts the COP pane's
     * roster to 33-36/46-49 in td5_fe_race.c) — for that path this loop is a
     * no-op safety net. But RANDOM COP (td5_game_assign_random_cop, above)
     * skips the role screen entirely: every player picks from the FULL roster
     * and the cop is drawn AFTER car-select, at race init — so whichever human
     * ends up drawn may be sitting in any civilian car. This forces that slot's
     * car to a police car the same way the AI-cop (InitRaceSchedule) and
     * INFECT-conversion (td5_game_process_pending_infections) paths already
     * do. [multi-cop 2026-06-24] is_cop is mask-aware, so every human cop is
     * covered, not just the primary. Only slot 0 (via g_td5.car_index, and
     * only when !network_active) used to be patched here; other split-screen
     * slots and the net-play slot-0 path (which loads from ai_car_indices[0],
     * not car_index — see Step 5 below) kept their originally-selected car,
     * which is the reported bug this loop fixes. AI-driven cop slots are
     * skipped — InitRaceSchedule already gave them a police car at schedule
     * build time. Valid cop cars = TD5 police 33..36 OR ported TD6 cops
     * cp1..cp4 (46..49). */
    if (g_td5.wanted_mode_enabled) {
        int humans = g_td5.network_active ? td5_net_get_player_count()
                                           : g_td5.num_human_players;
        if (humans < 1) humans = 1;
        if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
        for (int s = 0; s < humans; s++) {
            if (!td5_game_cop_chase_is_cop(s)) {
                TD5_LOG_I(LOG_TAG,
                          "Cop Chase: slot %d is a suspect (cop slot=%d) — keeping chosen car",
                          s, td5_game_cop_chase_cop_slot());
                continue;
            }
            int *car_slot = (s == 0 && !g_td5.network_active) ? &g_td5.car_index
                                                                : &g_td5.ai_car_indices[s];
            /* [GEARBOX REWORK 2026-08-20] Was an inline range test; now the
             * shared query so physics and this loop cannot disagree. */
            int is_cop_car = td5_game_car_index_is_cop_car(*car_slot);
            if (!is_cop_car) {
                TD5_LOG_I(LOG_TAG,
                          "Cop Chase: forcing slot %d car %d -> 33 (Police Cerbera, cop.zip)",
                          s, *car_slot);
                *car_slot = 33;
            } else {
                TD5_LOG_I(LOG_TAG, "Cop Chase: slot %d already a police car (%d)",
                          s, *car_slot);
            }
        }
    }

    /* ---- Step 5: Load vehicle assets and sound banks for all active slots ---- */
    loadscreen_phase(6, "Loading cars and engine sounds");
    td5_physics_reset_carparam_cache();   /* [round Y YJ item 2] no carparam row survives from the last race */
    /* [round I IB2 item 1] ...and no car mesh: slots this race does not load must not keep the last race's mesh (its
     * envelope fed slots 2..5's wheel probes in a 2-car drag run after a 6-car race). The original starts every race
     * from a reset game heap [CONFIRMED @ 0x0042AA10: ResetGameHeap() before LoadRaceVehicleAssets @ 0x00443280] and
     * clears each actor record [CONFIRMED @ 0x0042F140: 0xE2 dwords per slot]; the port's per-slot tables outside the
     * actor record need the same. TD5RE_RACE_STATE_RESET=0 = the old carry-over. */
    if (td5_env_int("TD5RE_RACE_STATE_RESET", 1, 0, 1)) {
        td5_render_clear_vehicle_meshes();
        td5_render_race_state_reset();   /* [round I IB3 item 5] the roof probe's fade */
    }
    memset(s_roam_deferred, 0, sizeof s_roam_deferred);   /* [round G GC item 3] nothing parked from the last session */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state != 3) {
            /* [S31] Net race: slot 0 must come from the replicated schedule
             * too. g_td5.car_index is the LOCAL player's pick, but on a
             * client the local player is NOT slot 0 -- the host is. Using it
             * here loaded the client's own model AND carparam.dat for the
             * host's car ("client sees the same car twice"), and a carparam
             * mismatch is a physics desync, not just a visual one. */
            int car_for_slot = (i == 0 && !g_td5.network_active)
                                   ? g_td5.car_index
                                   : g_td5.ai_car_indices[i];
            /* Per-slot paint scheme: slot 0 = player's chosen colour, slots 1-5 =
             * AI variants. Committed in InitializeRaceSeriesSchedule. Without this
             * the loader always used carskin0 (the default colour). */
            int paint_for_slot = g_td5.ai_car_variants[i];
            /* [round G GC item 3] a free-roam session parks its opponents: past the first
             * TD5RE_ROAM_AI_SESSION_CARS (5) only the carparam loads now (the physics state is the same as a full
             * load), the mesh + skins load when a race asks for that many (td5_game_roam_load_deferred_cars) */
            s_roam_deferred[i] = 0;
            if (td5_roam_active() && i >= td5_roam_humans() + td5_roam_ai_session_cars()) {
                td5_asset_load_vehicle_ex(car_for_slot, i, paint_for_slot, TD5_VEH_LOAD_CARPARAM);
                td5_render_set_vehicle_mesh(i, NULL);
                s_roam_deferred[i] = 1;
                s_roam_deferred_car[i] = car_for_slot;
                s_roam_deferred_paint[i] = paint_for_slot;
                TD5_LOG_I(LOG_TAG, "roam: opponent slot %d car %d parked without its mesh + skins "
                          "(TD5RE_ROAM_AI_SESSION_CARS=%d): they load when a race needs it", i, car_for_slot,
                          td5_roam_ai_session_cars());
            } else
            td5_asset_load_vehicle(car_for_slot, i, paint_for_slot);

            /* The player's TD6 paint colour is baked into the BODY texels of the
             * skin at load time (td5_asset_load_vehicle_skin_painted, masked by
             * carmask.png) so glass/lights/chrome/tyres keep their own colours and
             * the wheels (separate hub page) stay untinted. No per-vertex tint is
             * applied here — that would re-tint the whole mesh, fixed parts and
             * wheels included. The photo booth loads the skin UNbaked (grey body)
             * so the menu can preview the paint live. */

            /* Load per-vehicle sound bank (Drive.wav, Rev.wav/Reverb.wav, Horn.wav).
             * [PORT: N-way] Every LOCAL human player's car uses the reverb engine
             * audio (is_reverb=1) so it gets the proper drive/rumble sound rather
             * than the AI fixed-idle whine (gated on !s_reverb_flag in
             * td5_sound). AI opponents (i >= num_human_players) stay non-reverb.
             * When a TD6 player-car override is active, source the bank from the
             * TD6 archive (donor wavs in re/assets/cars/<code>/) instead of the
             * menu car's TD5 zip. */
            const char *car_zip = (i == 0 && td5_asset_player_override_active())
                                      ? td5_asset_get_player_override_zip()
                                      : td5_asset_get_car_zip_path(car_for_slot);
            if (car_zip) {
                int is_human = (i < g_td5.num_human_players);
                /* The sound module tops out at TD5_SOUND_MAX_RACE_VEHICLES (6)
                 * while this loop runs to TD5_MAX_RACER_SLOTS (16, raised by
                 * the port for N-way split). Calling it for slot >= 6 returned
                 * 0 and logged an ERROR every race that actually fielded a 7th
                 * racer -- e.g. 2 local humans + 5 opponents, which is what the
                 * race-golden-split scenario surfaced.
                 *
                 * Skipping is not a behaviour change: the call already did
                 * nothing for those slots. The limitation IS real -- racers 6+
                 * get no engine/horn bank and stay silent -- so say it once
                 * rather than erroring per race, and rather than raising the
                 * sound cap, which is NOT a constant bump: s_reverb_flag[6],
                 * s_gear_state[6], td5_sound_set_gear_state's `>= 6` bound and
                 * a `v < 6` loop are all hardcoded, so widening the constant
                 * alone would overflow them. */
                /* Remember each racer's archive so the voice pool can reload a
                 * bank later without re-deriving the TD6-override logic. */
                strncpy(s_racer_car_zip[i], car_zip,
                        sizeof(s_racer_car_zip[0]) - 1);
                s_racer_car_zip[i][sizeof(s_racer_car_zip[0]) - 1] = '\0';
                /* Claims one of the engine voices. Returns 0 once the pool is
                 * full, which is normal for a >6-car field and no longer an
                 * error: td5_game_update_engine_voices() reassigns the pool to
                 * whichever cars are actually near a listener. */
                if (!td5_sound_load_vehicle_bank(car_zip, i, is_human ? 1 : 0)) {
                    static int s_voice_pool_noted = 0;
                    if (!s_voice_pool_noted) {
                        s_voice_pool_noted = 1;
                        TD5_LOG_I(LOG_TAG,
                                  "engine voice pool full at %d; remaining "
                                  "racers get voices by proximity",
                                  td5_sound_voice_pool_size());
                    }
                }

                /* [SELECTABLE HORNS] Swap in this local player's chosen horn,
                 * replacing the "Horn.wav" the bank load just put in slot
                 * i*3+2. Must run AFTER the bank load or it would be undone.
                 *
                 * Racer slot i is local player i for i < num_human_players:
                 * the MP setup commits player p's picks to racer slot p. That
                 * is the SLOT mapping, not the pane->camera mapping, which is
                 * a separate table -- do not substitute one for the other.
                 * The log line below names both so a wrong-horn report can be
                 * traced without a rebuild. */
                if (is_human && i < g_td5.num_human_players) {
                    const char *horn_id = td5_frontend_player_horn(i);
                    const TD5_HornEntry *h;
#ifndef TD5RE_RELEASE
                    /* TD5RE_HORN_FORCE=<catalogue id> overrides every local
                     * player's pick (dev builds only). AutoRace never visits the
                     * MP setup, so without this knob the harness can only ever
                     * exercise the car's own Horn.wav and the whole catalogue
                     * load path (td5:/td6:/meme: ids) is untestable without six
                     * pads to open a split-screen lobby with. */
                    const char *forced = getenv("TD5RE_HORN_FORCE");
                    if (forced && forced[0]) horn_id = forced;
#endif
                    h = td5_horns_find(horn_id, NULL, NULL);
                    if (h) {
                        if (td5_sound_override_horn(i, h->wav, h->zip)) {
                            TD5_LOG_I(LOG_TAG,
                                      "horn: racer slot=%d player=%d id=%s (%s)",
                                      i, i, h->id, h->label);
                        } else {
                            /* The override released the car's horn before it
                             * failed, so put the car's own back rather than
                             * leave this racer with a silent horn. */
                            td5_sound_override_horn(i, "Horn.wav", car_zip);
                            TD5_LOG_W(LOG_TAG,
                                      "horn: racer slot=%d player=%d id=%s failed, "
                                      "restored car horn from %s",
                                      i, i, h->id, car_zip);
                        }
                    }
                }
            }

            TD5_LOG_I(LOG_TAG, "InitRace step 5/19: vehicle asset loaded slot=%d car_index=%d",
                      i, car_for_slot);
        }
    }

    /* ---- Step 5b: Load traffic vehicle models (Phase 4 of LoadRaceVehicleAssets @ 0x00443280) ----
     * Populates actor slots 6..11 with traffic.zip/model%d.prr meshes.
     * Without this, td5_render_get_vehicle_mesh(slot>=6) returns NULL and
     * the render loop at td5_render.c:1647 silently skips every traffic
     * actor even though td5_ai + td5_physics are ticking them.
     *
     * Model selection now uses the original's two-level lookup chain via
     * td5_asset_resolve_traffic_model_index: per-track row in g_trafficVehicleVariantTable
     * selected via g_trafficVehicleSkinTable[g_trackPoolIndex]. Resolver returns -1
     * when the track's pool index >= 25, matching the original guard
     * @ 0x004435ad (`iVar15 < 0x19`) which gates a zero-sized traffic
     * allocation.
     *
     * Gate: traffic is the user-facing Traffic toggle (g_td5.traffic_enabled,
     * committed from the Quick Race / Multiplayer track-select row); network
     * races already force it off above; time-trial and drag-race don't spawn
     * traffic actors.
     *
     * [FIX 2026-06-04 S05] Two prior bugs are corrected here so the Traffic
     * toggle actually gates spawning in every mode the row is exposed:
     *   (1) The mesh slot was TD5_MAX_RACER_SLOTS+ti. That constant was 6 when
     *       this loop was written (commit 9a4c1c2) but the N-way work bumped it
     *       to 16, so meshes loaded into slots 16..21 — rejected by
     *       td5_asset_load_traffic_model's "slot >= 12" guard — leaving traffic
     *       INVISIBLE even in single-player. Traffic actors live at
     *       g_traffic_slot_base..+5 (6..11 for the legacy/<=6 field), so load
     *       the mesh into the SAME slot the actor (and renderer) use.
     *   (2) The gate required split_screen_mode == 0, so split-screen never
     *       loaded traffic meshes (yet td5_ai still spawned the actors — they
     *       were meshless/invisible). The port KEEPS traffic in <=6 splits (see
     *       the N-way deviation in step 3), so load it there too.
     *
     * [FIX 2026-06-23 big-field-traffic-invisible] Big (>6-racer) fields keep
     *       traffic at slot base 16 (g_traffic_slot_base..+15). The AI side
     *       already spawns + simulates those actors (td5_ai_init_traffic_actors,
     *       gated on g_active_actor_count > g_traffic_slot_base) so the player
     *       COLLIDES with them — but this loop used to gate on
     *       g_traffic_slot_base == TD5_LEGACY_RACE_SLOTS and skip the mesh load
     *       for big fields, so the traffic was collidable-but-INVISIBLE (the
     *       "8-opponent invisible cars" bug). That gate's premise — a 12-slot
     *       vehicle-mesh array — is stale: TD5_ACTOR_MAX_TOTAL_SLOTS is now 32
     *       and td5_asset_load_traffic_model accepts any slot < 32, deriving the
     *       skin page from (slot - g_traffic_slot_base). So load meshes for ANY
     *       field whose base spawns traffic — the gate is removed below.
     *
     * Reverse-direction flag (TRAFFIC.BUS entry flags bit 0) is applied in
     * td5_ai_init_traffic_actors / td5_ai_recycle_traffic_actor via +0x80000
     * heading offset [CONFIRMED @ 0x00435786, 0x00435C00]. */
    /* [DRAG RACE TRAFFIC 2026-06-30] The MP DRAG mode's TRAFFIC option needs these
     * meshes (the AI dynamic spawner already seeds + collides the actors — they were
     * just meshless/INVISIBLE because this loader excluded all drag).
     * [SP DRAG TRAFFIC 2026-08-19] The drag term is now GONE entirely, not just
     * widened to MP: SP drag has a TRAFFIC option too, and the old
     * "(!drag || drag_mp_active())" form reproduced exactly the invisible-traffic
     * bug for SP (actors spawned and collided, nothing rendered). g_td5.traffic_enabled
     * is the master gate and is only set when some traffic option is actually on —
     * including the SP drag arm in InitRace above — so no extra drag test is needed
     * or wanted here. */
    if (td5_roam_active() && (td5_roam_traffic_pool() > 0 || td5_roam_cops_pool() > 0)) {
        /* [GEO FREE ROAM F8] roam traffic: the car set into the pool slots; [F10] then the police model into the
         * cop slots after them (it also sets the cop mesh the traffic loader cleared) */
        loadscreen_phase(7, "Loading traffic");
        td5_roam_traffic_load_assets();
        td5_roam_cops_load_assets();
    } else if (g_td5.traffic_enabled
        && !g_td5.time_trial_enabled) {
        /* [POLICE rewrite 2026-06-19] Traffic now runs in net races, so load its
         * meshes here too (was gated !network_active when net had no traffic) —
         * otherwise net traffic/cops would be invisible.
         * [FIX 2026-06-23 big-field-traffic-invisible] No longer gated on
         * g_traffic_slot_base == TD5_LEGACY_RACE_SLOTS — see the step-5b header
         * comment above. The loop below uses g_traffic_slot_base as its base, so
         * it loads the right slots (6..21 legacy / 16..31 big field) either way. */
        int traffic_loaded = 0;
        loadscreen_phase(7, "Loading traffic and police cars");
        /* [POLICE rewrite 2026-06-19] The per-track POLICE car lives at a fixed
         * traffic-pool slot (TD5 = slot 3, the original cop-slot-9 model; TD6
         * city = slot 5, the city police car). Keep CIVILIAN traffic OFF that
         * slot so the only police-liveried cars on the road are actual cops
         * (which draw the police mesh via the cop override) — otherwise the
         * road fills with police-looking civilians and the player can't tell
         * which car will give chase. */
        int police_pool_slot =
            (td5_asset_td6_city_traffic_base(g_active_td6_level) >= 0) ? 5 : 3;
        for (int ti = 0; ti < TD5_MAX_TRAFFIC_SLOTS; ti++) {
            int traffic_slot  = g_traffic_slot_base + ti;  /* 6..21 legacy base / 16..31 big field */
            /* Only 6 distinct traffic car models exist per track; slots past the
             * 6th reuse them (model_slot wraps, matching the skin-page wrap in
             * td5_asset_load_traffic_model). */
            int model_slot    = ti % 6;
            if (model_slot == police_pool_slot)
                model_slot = 0;   /* civilians never use the police model */
            int traffic_model = td5_asset_resolve_traffic_model_index(
                g_td5.track_index, /*reverse=*/0, model_slot);
            if (traffic_model < 0 &&
                g_td5.ini.traffic_dynamic && g_td5.ini.traffic_dyn_circuits) {
                /* [dynamic-traffic OnCircuits] circuits / TD6 conversions have
                 * no row in the per-track traffic-model tables (pool_idx>=25
                 * in the original). Borrow track 0's (Moscow's) model set so
                 * the dynamic spawner has meshes to dress its actors with. */
                traffic_model = td5_asset_resolve_traffic_model_index(0, 0, model_slot);
                if (traffic_model >= 0)
                    TD5_LOG_I(LOG_TAG,
                              "InitRace step 5b: track_index=%d slot_in_pool=%d "
                              "using fallback traffic model %d (track-0 row)",
                              g_td5.track_index, ti, traffic_model);
            }
            /* [2026-06-12] TD6 CITY traffic: replace the borrowed track-0 cars
             * with the REAL imported per-city TD6 models (London/Paris/Rome/NY/
             * Hong Kong). Overrides whatever was resolved above for the 5 city
             * tracks; non-city TD6 (circuits) and native TD5 are unaffected. */
            {
                int td6_city_base = td5_asset_td6_city_traffic_base(g_active_td6_level);
                if (td6_city_base >= 0) {
                    traffic_model = td6_city_base + model_slot;
                    TD5_LOG_I(LOG_TAG,
                              "InitRace step 5b: TD6 city level=%d slot_in_pool=%d "
                              "-> real city traffic model %d",
                              g_active_td6_level, ti, traffic_model);
                }
            }
            if (traffic_model < 0) {
                TD5_LOG_I(LOG_TAG,
                          "InitRace step 5b: track_index=%d slot_in_pool=%d has no traffic model (pool_idx>=25 or unavailable)",
                          g_td5.track_index, ti);
                continue;
            }
            if (td5_asset_load_traffic_model(traffic_model, traffic_slot)) {
                /* Mirror orig LoadRaceVehicleAssets @ 0x00443280 traffic loop:
                 * copy slot-0 cardef into the traffic slot's cardef row. Without
                 * this, bind_default_vehicle_tuning falls through to the all-zero
                 * fallback for traffic, leaving CDEF_S(actor, 0x86) = 0 (no ground
                 * lift → traffic clips through the road) and cardef[0x0C] = 0
                 * (car_half_w wrong in process_traffic_route_advance). */
                td5_physics_seed_traffic_cardef_from_player(traffic_slot);
                traffic_loaded++;
            } else {
                TD5_LOG_W(LOG_TAG,
                          "InitRace step 5b: traffic slot %d (model %d) load failed",
                          traffic_slot, traffic_model);
            }
        }
        TD5_LOG_I(LOG_TAG,
                  "InitRace step 5b/19: traffic vehicle assets loaded (%d/%d slots, "
                  "track_index=%d traffic_base=%d %s)",
                  traffic_loaded, TD5_MAX_TRAFFIC_SLOTS, g_td5.track_index,
                  g_traffic_slot_base,
                  g_traffic_slot_base == TD5_LEGACY_RACE_SLOTS ? "legacy-field"
                                                               : "big-field");

        /* [POLICE rewrite 2026-06-19] Resolve + load each track's DEDICATED
         * police mesh so cops read as the right police car (not an ordinary
         * car). The original speeding cop was traffic slot 9 = traffic-pool
         * slot 3, so pool slot 3 is the game's per-track police model (e.g.
         * Moscow = model 12, the ГАИ van). A TD6 city uses that city's police
         * model (pool slot 5 = city_base+5, e.g. London lopol=36). Only when a
         * track has no dedicated police model (e.g. a circuit with no traffic
         * row) do we fall back to the London police car (36). Cosmetic, loaded
         * once on its own texture page; NULL -> cops draw their normal mesh. */
        {
            int td6_base  = td5_asset_td6_city_traffic_base(g_active_td6_level);
            int cop_model;
            if (td6_base >= 0) {
                cop_model = td6_base + 5;                /* TD6 city police */
            } else {
                cop_model = td5_asset_resolve_traffic_model_index(
                                g_td5.track_index, /*reverse=*/0, /*pool slot*/3);
                if (cop_model < 0) cop_model = 36;       /* fallback: London police */
            }
            td5_render_set_cop_mesh(td5_asset_load_cop_mesh(cop_model));
            TD5_LOG_I(LOG_TAG, "InitRace step 5b: cop mesh model=%d (td6_base=%d track=%d)",
                      cop_model, td6_base, g_td5.track_index);
        }
    } else {
        td5_render_set_cop_mesh(NULL);   /* no traffic -> no cops -> no cop mesh */
        TD5_LOG_I(LOG_TAG,
                  "InitRace step 5b/19: traffic disabled (traffic_enabled=%d time_trial=%d drag=%d net=%d split=%d traffic_base=%d)",
                  g_td5.traffic_enabled, g_td5.time_trial_enabled,
                  g_td5.drag_race_enabled, g_td5.network_active,
                  g_td5.split_screen_mode, g_traffic_slot_base);
    }
}

static void init_race_track_resources(void)
{
    /* ---- Step 6: Bind track strip runtime pointers ---- */
    /* (Internal to td5_asset_load_level -- strip data is patched in place) */
    TD5_LOG_I(LOG_TAG, "InitRace step 6/19: track strip runtime pointers bound");

    /* ---- Step 6b: Trackside (cinematic) replay-camera profiles ----
     * A View-Replay race runs the original's cinematic trackside cameras. Bind
     * this track's authored profile table (selected by world_x = the same pool
     * record the traffic/track loaders use, direction-aware) and count the valid
     * profiles. Mirrors orig InitializeRaceSession @0x42aa10: after
     * LoadTrackRuntimeData binds gTracksideCameraProfiles, it calls
     * InitializeTracksideCameraProfiles when g_inputPlaybackActive. Runs after
     * step 6 so the strip-span/vertex tables the profiles index are already
     * bound. No-op for a normal race. If the track/direction has no profile
     * table (e.g. reverse unavailable, or an unused pool slot), the count stays
     * 0 and the per-frame replay camera falls back to chase so the played-back
     * car is still visible (see td5_camera_update_transition_state). Benchmark
     * trackside cameras (orig also inits them) are left on chase — deferred. */
    if (s_replay_mode) {
        int world_x = td5_asset_track_pool_index(g_td5.track_index,
                                                  g_td5.reverse_direction);
        /* [DRAG REPLAY CAMS 2026-09-28] Drag's track_index 19 falls past the
         * schedule->pool table, so world_x came back 0, no profile bound, and
         * the replay fell back to the chase cam + finish orbit (odd low
         * "looking back from the car" angles). Bind the drag strip's own pool
         * (30, same record init_race_checkpoints forces), whose table is only
         * static trackside shots (behaviours 5/0). */
        if (g_td5.game_type == TD5_GAMETYPE_DRAG_RACE || td5_game_drag_mp_active() ||
            g_td5.drag_race_enabled)
            world_x = 30;
        g_trackType = g_track_is_circuit;   /* faithful: circuit forces orbit mode */
        /* [GEO FREE ROAM F2-A / F0b crash risk 3] roam has no span table: bind nothing */
        td5_camera_bind_trackside_profiles(td5_roam_active() ? 0 : world_x);
        InitializeTracksideCameraProfiles();   /* self-guards NULL -> count 0 */
        TD5_LOG_I(LOG_TAG,
                  "InitRace step 6b: replay trackside cameras track=%d reverse=%d "
                  "world_x=%d circuit=%d ready=%d",
                  g_td5.track_index, g_td5.reverse_direction, world_x,
                  g_track_is_circuit, td5_camera_replay_trackside_ready());
    }

    /* ---- Step 7: Parse MODELS.DAT from level ZIP ---- */
    /* (Loaded as part of td5_asset_load_level) */
    TD5_LOG_I(LOG_TAG, "InitRace step 7/19: MODELS.DAT parsed from level assets");

    /* ---- Step 8: Load track textures ---- */
    loadscreen_phase(8, "Loading track textures");
    td5_asset_load_track_textures(g_td5.track_index);
    /* Must run AFTER textures load so the per-page transparency table is
     * populated. Dims billboard meshes that use a type-3 (additive) page. */
    td5_track_dim_additive_billboard_meshes();
    /* [LIGHT2 P1] Give normal-less track meshes derived face normals so the
     * G-buffer covers roads/walls (sun-shadow backface skip, SSR). No-op in
     * Mode 0; baked vertex lighting is never touched. */
    td5_track_derive_missing_normals();
    /* [NATIVE BANNERS] Detect native-track double-sided sign panels (coincident
     * reverse-wound primitive pairs) so the banner one-sided cull applies to
     * their pages — stops Tokyo/Kyoto/etc. banners z-fighting/reading mirrored. */
    td5_track_scan_banner_pages();
    /* [LIGHT2] Register the track's street-lamp glow fixtures as light
     * sources (nearest few become real point lights per frame when dark). */
    td5_track_register_lamp_lights();
    TD5_LOG_I(LOG_TAG, "InitRace step 8/19: track textures loaded for track=%d",
              g_td5.track_index);

    /* ---- Step 9: Load sky mesh (SKY.PRR from STATIC.ZIP) ---- */
    /* (Loaded as part of td5_asset_load_track_textures static resource pass) */
    TD5_LOG_I(LOG_TAG, "InitRace step 9/19: sky mesh/static resources prepared");

    /* ---- Step 10: Initialize race vehicle runtime ---- */
    /* Initialize per-actor race metrics.
     * s_metrics[i].display_position stays 0 (from memset) — original's
     * equivalent field is only written by UpdateRaceOrder @ 0x0042F5B0
     * at sim_tick>=1, not at init. Only s_race_order[] seeds identity
     * (that's the original's g_raceOrderTable, which IS initialized to
     * 0..5 before first UpdateRaceOrder). */
    memset(s_metrics, 0, sizeof(s_metrics));
    s_countdown_physics_ticks = 0;   /* [integ round Z] the first countdown tick integrates, every race */
    TD5_LOG_I(LOG_TAG, "countdown: first tick integrates every race (TD5RE_COUNTDOWN_RESET_FIX=%d)",
              td5_env_flag_on("TD5RE_COUNTDOWN_RESET_FIX"));
    memset(s_arrest_time, 0, sizeof(s_arrest_time));   /* [MP COP CHASE results] clear arrest times */
    memset(s_wanted_rams, 0, sizeof(s_wanted_rams));   /* [round VC] rams per suspect */
    memset(s_chase_outcome, 0, sizeof(s_chase_outcome));
    td5_game_clear_slot_car_swaps();   /* [round F FB] no police-car swap carries into the next race */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_race_order[i] = (uint8_t)i;
    }
    TD5_LOG_I(LOG_TAG, "InitRace step 10/19: race metrics/runtime arrays reset");
}

static void init_race_spawn_actors(void)
{
    /* ---- Step 11: Allocate actors and init vehicle/AI runtime ---- */
    loadscreen_phase(9, "Spawning cars and AI drivers");
    {
        static uint8_t s_actor_memory[TD5_ACTOR_STRIDE * TD5_MAX_TOTAL_ACTORS];
        /* Racer/traffic slot budget [PORT ENHANCEMENT — original capped at 6
         * racers + 6 traffic = 12 actors]. Legacy modes keep that faithful
         * layout (traffic at the fixed slot-6 base, cop encounter at slot 9);
         * a >6-racer split-screen field uses up to TD5_MAX_RACER_SLOTS racers
         * with traffic/cops disabled (g_traffic_slot_base set in step 3).
         *   racer_count = cars positioned on the grid (slots 0..racer_count-1)
         *   spawn_count = total actor slots incl. traffic / faithful decoration */
        int racer_count;
        if (g_td5.time_trial_enabled) {
            racer_count = (g_td5.split_screen_mode > 0 ? 2 : 1);
        } else if (g_racer_count > TD5_LEGACY_RACE_SLOTS) {
            racer_count = g_racer_count;            /* big multiplayer field */
            if (racer_count > TD5_MAX_RACER_SLOTS) racer_count = TD5_MAX_RACER_SLOTS;
        } else {
            racer_count = TD5_LEGACY_RACE_SLOTS;    /* faithful up-to-6 grid */
            /* Quick Race dropped-opponents: position only the configured
             * humans+opponents; remaining legacy slots stay decoration. The
             * AI side (g_slot_state) and standings (s_slot_state) disable them. */
            if (!g_td5.drag_race_enabled && !g_td5.wanted_mode_enabled &&
                g_td5.num_human_players >= 1) {
                int total = g_td5.num_human_players + g_td5.num_ai_opponents;
                if (total < 1) total = 1;
                if (total > TD5_LEGACY_RACE_SLOTS) total = TD5_LEGACY_RACE_SLOTS;
                racer_count = total;
            }
        }
        int spawn_count;
        if (g_td5.time_trial_enabled) {
            spawn_count = racer_count;                  /* time trial: no traffic */
        } else if (g_td5.traffic_enabled) {
            /* Traffic spawns at g_traffic_slot_base..+6 (6 legacy / 16 big field).
             * In a big field the racer slots between racer_count and the base are
             * inert decoration (disabled like dropped opponents). */
            spawn_count = g_traffic_slot_base + TD5_MAX_TRAFFIC_SLOTS;
        } else if (g_racer_count > TD5_LEGACY_RACE_SLOTS) {
            spawn_count = racer_count;                  /* big field, no traffic */
        } else {
            spawn_count = TD5_LEGACY_RACE_SLOTS;        /* legacy 6-slot grid */
        }
        /* [GEO FREE ROAM F3-B] roam drives slot 0 alone: no decoration slots. With the
         * legacy 6-slot grid, slots 1..5 sat zeroed at the world origin and physics,
         * collision, render and the tile stream (their 9 tiles stayed resident) all
         * still walked them. One actor, like a time trial: they no longer exist. */
        if (td5_roam_active()) spawn_count = racer_count;
        /* [GEO FREE ROAM F8] ...plus the ambient traffic pool at the traffic slots (parked until the
         * roam spawner puts a car on the road); the racer slots between the field and the pool stay
         * empty racers (state 3, inert in contacts, render and lights) */
        if (td5_roam_active() && td5_roam_traffic_pool() > 0)
            spawn_count = g_traffic_slot_base + td5_roam_traffic_pool();
        /* [GEO FREE ROAM F10] ...plus the cop slots right after the traffic pool */
        if (td5_roam_active() && td5_roam_cops_pool() > 0)
            spawn_count = td5_roam_cops_base() + td5_roam_cops_pool();
        TD5_LOG_I(LOG_TAG,
                  "InitRace: %d racers / %d actors (traffic_base=%d humans=%d opp=%d)",
                  racer_count, spawn_count, g_traffic_slot_base,
                  g_td5.num_human_players, g_td5.num_ai_opponents);

        memset(s_actor_memory, 0, sizeof(s_actor_memory));
        g_actor_pool = s_actor_memory;
        g_actor_base = (char *)s_actor_memory;
        g_actor_table_base = s_actor_memory;
        g_td5.total_actor_count = spawn_count;
        td5_ai_bind_actor_table(s_actor_memory);

        /* Original order (0x42AFE2-0x42AFE7): vehicle + AI runtime init
         * BEFORE actor placement (step 22). */
        {   /* [round Y YJ item 2] the AI template for THIS race before the slots bind it (orig 0x00432E60) */
            const int early = td5_env_flag_on("TD5RE_AI_TEMPLATE_BEFORE_BIND");
            TD5_LOG_I(LOG_TAG, "ai_template_before_bind: TD5RE_AI_TEMPLATE_BEFORE_BIND=%d (1=AI slots bind the template "
                      "scaled for this race, 0=the one the last race left)", early);
            if (early) td5_ai_prepare_physics_template();
        }
        td5_physics_init_vehicle_runtime();

        /* Compute mesh-derived collision envelopes per slot (0x42F6D0).
         * Must run AFTER init_vehicle_runtime (which binds cardef) and
         * AFTER asset_load_vehicle (which registers mesh). */
        for (int s = 0; s < spawn_count; s++) {
            TD5_Actor *a = (TD5_Actor *)(s_actor_memory + (size_t)s * TD5_ACTOR_STRIDE);
            td5_physics_compute_suspension_envelope(a, s);
        }

        /* [DEMO FIX #3 2026-06-15] The AI module keeps its OWN slot-state table
         * (td5_ai.c g_slot_state[], separate from this file's s_slot_state[]) and
         * td5_ai_init_race_actor_runtime() decides slot 0's AI/human state by
         * reading g_td5.ini.player_is_ai DIRECTLY (td5_ai.c ~L1776) — it does NOT
         * know about s_demo_mode. So the demo slot-0->AI flip above (s_slot_state)
         * would route physics through td5_physics_update_ai but the AI BRAIN would
         * still treat slot 0 as "player" (g_slot_state[0]==1 -> case 0x01 skip) and
         * never write a steering/throttle command -> the demo car would just idle.
         *
         * The AI module reads player_is_ai ONLY here at init (per-tick AI reads the
         * cached g_slot_state[]; and the AI's track-behavior write runs AFTER the
         * input dispatch each tick, so it always wins for slot 0). So scope a
         * player_is_ai=1 override across JUST this init call, then restore it — the
         * AI sets g_slot_state[0]=0 and drives the demo car, while every other
         * per-tick reader of player_is_ai (input dispatch / finish-brake / carparam)
         * sees the real value. This keeps the AI side in sync WITHOUT editing
         * td5_ai.c (the proper one-line fix is to OR s_demo_mode into the L1776
         * test there — see report). Gated by the same TD5RE_DEMO_FIX (resolved into
         * s_slot_state[0]==0 above): if the demo fix is off, slot 0 stays state==1
         * here and this override no-ops. Non-demo races never enter it. */
        int demo_pia_saved = g_td5.ini.player_is_ai;
        int demo_pia_override = (s_demo_mode && s_slot_state[0].state == 0 &&
                                 !g_td5.ini.player_is_ai);
        if (demo_pia_override) {
            g_td5.ini.player_is_ai = 1;
            TD5_LOG_I(LOG_TAG,
                      "InitRace: demo -> player_is_ai=1 scoped to AI runtime init "
                      "(AI g_slot_state[0]=0 so the demo car self-drives)");
        }
        td5_ai_init_race_actor_runtime();
        if (demo_pia_override) {
            g_td5.ini.player_is_ai = demo_pia_saved;  /* restore real value */
        }

        /* ---- Step 11b: Position racer actors on grid ---- */
        /* Grid patterns from InitializeRaceSession (0x42B07B-0x42B225):
         *   Circuit (0x42B110): paired rows 6 spans apart
         *   Non-circuit (0x42B174): staggered 3 spans apart */
        /* Slots 0-5 are the faithful original grid; 6-15 continue the stagger
         * (PORT ENHANCEMENT for >6-car split-screen fields). int8_t range OK (>=-48). */
        static const int8_t s_circuit_span_offsets[TD5_MAX_RACER_SLOTS] = {
            -6, -6, -12, -12, -18, -18,
            -24, -24, -30, -30, -36, -36, -42, -42, -48, -48
        };
        /* Original (0x42B174): slot 2 placed first (closest to line),
         * slot 0 (player) placed third. Per-slot offsets (6-15 extend 3 apart): */
        static const int8_t s_staggered_span_offsets[TD5_MAX_RACER_SLOTS] = {
            -9, -6, -3, -12, -15, -18,
            -21, -24, -27, -30, -33, -36, -39, -42, -45, -48
        };
        /* Wanted-mode spawn (InitializeRaceSession @ 0x42B1C6..0x42B21E):
         *   slot 0: startSpan - 3,   lane 2
         *   slot 1: startSpan +0x19, lane 2
         *   slot 2: startSpan +0x32, lane 3
         *   slot 3: startSpan +0x4B, lane 3
         *   slot 4: startSpan +0x64, lane 2
         *   slot 5: startSpan +0x7D, lane 3
         * Port lane system supports only lanes 1-2; lane 3 is clamped to 2.
         * [RE basis: deep Ghidra pass at 0x42B1C6] */
        static const int8_t s_wanted_span_offsets[TD5_MAX_RACER_SLOTS] = {
            -3, 0x19, 0x32, 0x4B, 0x64, 0x7D
        };
        static const uint8_t s_wanted_lanes[TD5_MAX_RACER_SLOTS] = {
            2, 2, 2, 2, 2, 2  /* original: 2,2,3,3,2,3 — 3 clamped to 2 */
        };
        /* Drag-race spawn is handled as a special case below in the spawn
         * loop [CONFIRMED @ InitializeRaceSession]:
         *   Slot 0: InitializeActorTrackPose(0, 0x73=115, 1, 0) — hardcoded
         *   immediate at 0x0042b0f8.
         *   Slots 1..5: LAB_0042B228 calls InitializeActorTrackPose(i, 1,
         *   i-1, 0) — span=1 absolute, lanes=0..4 (decoration).
         * The circuit 2x3 grid tables below are NOT used for drag race. */
        static const uint8_t s_racer_lanes[TD5_MAX_RACER_SLOTS] = {
            1, 2, 1, 2, 1, 2,
            1, 2, 1, 2, 1, 2, 1, 2, 1, 2
        };

        /* Per-track start span: indexed by LEVEL NUMBER (1-based, from
         * td5_asset_level_number), NOT schedule slot.
         * Circuit: 16-bit at 0x46CBB0[level*24+4]; non-circuit: byte at 0x466F6F[level]. */
        static const uint16_t s_circuit_start_span[40] = {
            /*  0 */ 0,
            /*  1 */ 869,  826,  768,  623,  747,  609,  556,  715,
            /*  9 */ 585,  466,  901,  519,  651,  486,  660,  629,
            /* 17 */ 685,  606,  665,  583,
            /* 21 */ 544,  827,  738,  694,  106,   25,  119,
            /* 28 */  56,  116,  204,  204,  106,   25,  119,
            /* 35 */  56,  116,   47,   47,   35
        };
        static const uint8_t s_noncircuit_start_span[40] = {
            /*  0 */ 0,
            /*  1 */ 114, 134,  79, 119, 124, 136, 100, 125,
            /*  9 */ 140,  95, 125,  92, 111, 101, 119,  71,
            /* 17 */ 119, 147,  78, 120,
            /* 21 */ 111, 120, 120, 139,   0,   0,   0,
            /* 28 */   0,   0,   0,   0,   0,   0,   0,
            /* 35 */   0,   0,   0,   0,   0
        };

        const int8_t  *span_offsets;
        const uint8_t *active_lanes;
        int drag_mode_spawn = g_td5.drag_race_enabled ? 1 : 0;
        if (g_td5.wanted_mode_enabled) {
            span_offsets = s_wanted_span_offsets;
            active_lanes = s_wanted_lanes;
        } else if (drag_mode_spawn) {
            /* Drag race uses the circuit 2x3 grid (see comment above). */
            span_offsets = s_circuit_span_offsets;
            active_lanes = s_racer_lanes;
        } else if (g_track_is_circuit) {
            span_offsets = s_circuit_span_offsets;
            active_lanes = s_racer_lanes;
        } else {
            span_offsets = s_staggered_span_offsets;
            active_lanes = s_racer_lanes;
        }

        int track_span_count = td5_track_get_span_count();
        int level_num = td5_asset_level_number(g_td5.track_index);
        int start_span;
        if (level_num >= 1 && level_num <= 39) {
            start_span = g_track_is_circuit
                         ? (int)s_circuit_start_span[level_num]
                         : (int)s_noncircuit_start_span[level_num];
        } else {
            start_span = (track_span_count > 0) ? track_span_count : 1;
        }
        if (start_span <= 0)
            start_span = (track_span_count > 0) ? track_span_count : 1;

        /* [TD6 PER-TRACK START SPAN] Each migrated TD6 menu track has its own
         * grid / start-finish span (k_td6_menu_slots); the TD5 per-level tables
         * above don't apply. Use the registry value directly so every TD6 track
         * grids on its real start/finish straight and the circuit lap test
         * anchors there too. Faithful TD5 tracks return 0 and keep the table
         * value byte-identically. (The single-track --OverrideStartSpan ini knob
         * still serves the AutoRace dev path via the clamp fallback below.) */
        {
            int td6_ss = td5_asset_td6_start_span_for_level(level_num);
            if (td6_ss > 0)
                start_span = td6_ss;

            /* [REVERSE CIRCUIT START] In reverse the loaded geometry is STRIPB.DAT,
             * which is reverse-numbered (STRIPB span i ~= forward span
             * span_count - i; confirmed against both native TD5 and TD6 stripb).
             * At this point start_span holds a FORWARD-strip span: the TD6
             * registry value (td6_ss) for migrated TD6 circuits, or
             * s_circuit_start_span[level_num] for native TD5 circuits. So:
             *  - POINT-TO-POINT: using it directly already lands the grid at
             *    STRIPB[fwd_start] ~= the forward FINISH = the reverse start (the
             *    same proven mapping native TD5 P2P reverse relies on), and the
             *    P2P finish (s_td6_finish_span = fwd_finish) lands at the forward
             *    START = the reverse finish. Leave it unchanged (not a circuit).
             *  - CIRCUIT (TD6 *or* native TD5): map the forward start span into
             *    STRIPB numbering (ring - fwd_start) so the lap/start line and the
             *    grid sit on the start BANNER. Without this the reverse circuit
             *    still laps correctly but its start/finish line sits a different
             *    physical span away from the visible banner — and for native
             *    circuits (whose s_circuit_start_span is large, e.g. 106) the grid
             *    would spawn well into the track instead of on the start straight.
             *  Native TD5 circuits only reach here once gen_reverse_track.py has
             *  emitted their stripb.json reverse data: load_level clears
             *  g_td5.reverse_direction for any circuit still lacking reverse data,
             *  so this mirror never fires on a forward-only track. [2026-06-28]
             *  Use the MAIN-ROAD ring length (g_td5.track_span_ring_length =
             *  STRIP hdr[1]), NOT td5_track_get_span_count() which includes
             *  appended branch spans — the reverse-numbering relation
             *  (STRIPB span i ~= forward span ring-i) is defined over the main
             *  ring only, so mixing in branch spans skews the mapped span. */
            int rev_ring = g_td5.track_span_ring_length;
            if (g_td5.reverse_direction && g_track_is_circuit && rev_ring > 1) {
                int fwd_ss = start_span;
                int rev_ss = rev_ring - fwd_ss;
                if (rev_ss < 1) rev_ss = 1;
                if (rev_ss >= rev_ring) rev_ss = rev_ring - 1;
                TD5_LOG_I(LOG_TAG,
                          "reverse circuit start span: fwd=%d -> rev=%d (ring=%d total=%d td6=%d)",
                          fwd_ss, rev_ss, rev_ring, track_span_count, td6_ss);
                start_span = rev_ss;
            }
        }

        /* [CUSTOM TRACK] Honor the registry start span directly, INCLUDING 0
         * (the span-0 start/finish line of a custom circuit, which the td6_ss>0
         * gate above cannot express). Custom levels otherwise fall through to
         * the out-of-range clamp below (start_span defaulted to span_count). */
        if (td5_track_registry_has_level(level_num)) {
            int css = td5_track_registry_start_span_for_level(level_num);
            if (css >= 0 && css < track_span_count)
                start_span = css;
        }

        /* TD6 track migration / out-of-range robustness: the per-level
         * start-span tables are indexed by level number and only meaningful for
         * the 39 shipped TD5 tracks. An OverrideTrackZip'd TD6 track (or any
         * out-of-range level) can yield a start_span PAST the end of the actual
         * strip -> every racer clamps to the wrap point and spawns cramped on
         * top of each other (observed on the TD6 level007 proof). Clamp into the
         * strip mid-ring when that happens. This NEVER fires for faithful tracks
         * (their table value is always < span_count), so faithful spawn stays
         * byte-identical. */
        if (track_span_count > 0 && start_span >= track_span_count) {
            int safe;
            if (g_td5.ini.override_start_span > 0 &&
                g_td5.ini.override_start_span < track_span_count) {
                /* Explicit grid span for this TD6 track — point it at the real
                 * start/finish straight (widest, straightest section). */
                safe = g_td5.ini.override_start_span;
            } else {
                /* Fallback: opening straight. Mid-ring lands on a corner/runoff
                 * and the racers spawn on grass. */
                safe = (track_span_count > 48) ? 24
                       : (track_span_count > 1 ? track_span_count / 2 : 1);
            }
            TD5_LOG_W(LOG_TAG, "start_span %d >= span_count %d (out-of-range level) "
                      "-> grid span %d", start_span, track_span_count, safe);
            start_span = safe;
        }

        /* StartSpanOffset (td5re.ini [Game] or --StartSpanOffset=N): mirrors
         * the Frida hook on InitializeActorTrackPose (0x00434350) which does
         *   esp.add(8).writeS16((span + offset) & 0xFFFF)
         * That's 16-bit signed wraparound, matching the original's own
         * signed-short arithmetic in InitializeRaceSession @ 0x0042aa10:
         *   sVar12 = (short)g_trackStartSpanIndex + -0xF;  // signed short wrap
         *   InitializeActorTrackPose(..., sVar12, ...);
         * The previous port wrapped mod track_span_count which sanitized
         * behavior the original never had — causing ~270u z divergence on
         * negative offsets and ~5.7k y divergence on ring-overshoot offsets.
         *
         * Do NOT apply the offset to the base start_span here. The base stays
         * at its circuit/non-circuit table value and gets published to
         * g_trackStartSpanIndex unchanged (matches 0x0042b076 WRITE — the
         * original never mutates g_trackStartSpanIndex after the table load).
         * Per-slot application happens in the spawn loop below, sign-extended
         * to 16 bits exactly like the Frida writeS16 path. */
        /* [BUG 5b 2026-06-15] Replay StartSpanOffset restore. A replay records
         * only player INPUT; the spawn positions come from the dev StartSpanOffset
         * (g_td5.ini.start_span_offset), read fresh HERE at both record and
         * playback. If the live INI/CLI offset at playback differs from the one
         * the run was recorded under, the cars spawn at a different span and the
         * recorded input — which assumes the recorded spawn — plays back from the
         * wrong start, so the whole run diverges. The recorded value is captured
         * into the replay buffer at WriteOpen (and persisted in the v2 file
         * header); on playback use THAT value (not the live one) for the per-slot
         * spawn below, so playback reproduces the recorded grid. We resolve it into
         * a local (effective_start_span_offset) instead of mutating the global ini,
         * so a later non-replay race in this session still spawns from its own
         * configured offset. Gated by TD5RE_REPLAY_OFFSET_FIX (cached): "0" reverts
         * to using the live offset (old, diverging behaviour). */
        int effective_start_span_offset = g_td5.ini.start_span_offset;
        s_last_race_span_offset = g_td5.ini.start_span_offset;   /* [integ V] see the mode-knob restore */
        if (s_replay_mode) {
            static int s_replay_off_init = 0;
            static int s_replay_off_enabled = 1;
            if (!s_replay_off_init) {
                s_replay_off_enabled = td5_env_flag_on("TD5RE_REPLAY_OFFSET_FIX");  /* default ON */
                s_replay_off_init = 1;
                TD5_LOG_I(LOG_TAG, "Replay StartSpanOffset restore: %s",
                          s_replay_off_enabled ? "enabled" : "disabled (live offset)");
            }
            if (s_replay_off_enabled) {
                /* For the default in-memory View Replay the recorded buffer (and
                 * its captured offset) survives from the recording's WriteOpen, so
                 * it is already available. A disk-persisted replay does not load
                 * until InitRace step 12 (below, after the spawn loop), so pull it
                 * in now; the step-12 read_open reloads + resets the read cursor,
                 * so this early load is idempotent. */
                if (g_td5.ini.replay_persist_to_disk)
                    td5_input_read_open("replay.td5");
                int captured = (int)td5_input_replay_start_span_offset();
                if (captured != effective_start_span_offset) {
                    TD5_LOG_I(LOG_TAG,
                              "InitRace: replay start_span_offset live=%d -> recorded=%d",
                              effective_start_span_offset, captured);
                }
                effective_start_span_offset = captured;
            }
        }

        if (effective_start_span_offset != 0) {
            TD5_LOG_I(LOG_TAG,
                      "start_span_offset=%d will be applied per-slot (16-bit sign-extended)",
                      effective_start_span_offset);
        }

        /* [MP COP CHASE 2026-06-23] Cop chase spawns everyone TOGETHER on
         * the same span (the start line) on different lanes — the AI cop right
         * beside the suspects, no down-track stagger and no positional head start —
         * so the chase begins fair + simultaneous (per user request). */
        int mp_cop_mode = (td5_game_mp_cop_chase_field() > 0);

        /* Publish start_span as g_trackStartSpanIndex — consumed by the
         * circuit 4-case sector dispatch in advance_pending_finish_state
         * (verbatim port of CheckRaceCompletionState @ 0x00409E80). This
         * holds the unshifted base — matches original 0x0042b076. */
        g_td5.track_start_span_index = start_span;

        /* [TD6 P2P FINISH] Resolve this track's finish span once (0 for circuits
         * and faithful TD5 tracks). Consumed by advance_pending_finish_state's
         * P2P branch — the only finish trigger for checkpoint-less TD6 P2P
         * tracks. */
        s_td6_finish_span = td5_asset_td6_finish_span_for_level(level_num);

        /* [TD6 SYNTHESIZED CHECKPOINTS] Resolve this track's checkpoint spans
         * once. Gated on g_active_td6_level (NOT level_num) so faithful TD5
         * tracks that reuse a TD6 output-level number get none. Registered as
         * drive-throughs in advance_pending_finish_state (split + player HUD
         * ack), with no fail-timer and without gating the finish. */
        /* Synthesized checkpoints are FORWARD-strip spans (extracted from the
         * forward checkpoint-banner meshes). In reverse the player drives the
         * reverse-numbered STRIPB and the normalized span counts up 0..ring-1, so
         * MIRROR each forward span F to its STRIPB span (ring-1-F) and sort ascending
         * — then the same ascending-basis drive-through detection fires at the right
         * physical points, in reverse order. Non-gating (split times + minimap
         * markers); P2P reverse still finishes on s_td6_finish_span. */
        s_td6_cp_count = (g_active_td6_level > 0)
            ? td5_asset_td6_checkpoint_spans(g_active_td6_level, s_td6_cp_spans)
            : 0;
        if (s_td6_cp_count > 0 && g_td5.reverse_direction) {
            int ring = td5_track_get_ring_length();
            if (ring > 1) {
                int i, j;
                for (i = 0; i < s_td6_cp_count; i++) {
                    int rs = ring - 1 - s_td6_cp_spans[i];
                    if (rs < 0) rs = 0; else if (rs >= ring) rs = ring - 1;
                    s_td6_cp_spans[i] = rs;
                }
                for (i = 1; i < s_td6_cp_count; i++) {   /* insertion sort ascending */
                    int v = s_td6_cp_spans[i];
                    for (j = i - 1; j >= 0 && s_td6_cp_spans[j] > v; j--)
                        s_td6_cp_spans[j + 1] = s_td6_cp_spans[j];
                    s_td6_cp_spans[j + 1] = v;
                }
            }
        }
        /* [#reverse-finish 2026-06-18] In a REVERSE P2P race the player drives
         * STRIPB forward — the raw accumulator (+0x84) climbs from the grid up to
         * the far end — and the race FINISHES at the physical FORWARD START (the
         * reverse course ends where the forward course began). That is the mirror
         * of start_span (ring-1-start_span), NOT the forward finish span: the
         * forward finish mirrors to the reverse START and would end the race a few
         * dozen spans in. Mirror it so the finish (and its banner) line up with the
         * actual reverse end. */
        if (s_td6_finish_span > 0 && g_td5.reverse_direction) {
            int ring = td5_track_get_ring_length();
            if (ring > 1) {
                int fs = ring - 1 - start_span;
                if (fs < 1) fs = 1; else if (fs >= ring) fs = ring - 1;
                TD5_LOG_I(LOG_TAG,
                          "TD6 reverse finish span: start=%d fwd_finish=%d -> rev_finish=%d (ring=%d)",
                          start_span, s_td6_finish_span, fs, ring);
                s_td6_finish_span = fs;
            }
        }
        memset(s_td6_cp_index, 0, sizeof(s_td6_cp_index));
        if (s_td6_cp_count > 0) {
            TD5_LOG_I(LOG_TAG,
                      "TD6 checkpoints: level=%d count=%d first=%d last=%d",
                      g_active_td6_level, s_td6_cp_count, s_td6_cp_spans[0],
                      s_td6_cp_spans[s_td6_cp_count - 1]);
        }

        /* Drag race does NOT derive from start_span — it uses hardcoded
         * absolute span values (slot 0 = 115, slots 1..5 = 1) inside the
         * spawn loop below. Start_span stays at its per-mode default so
         * logs remain readable. */
        TD5_LOG_I(LOG_TAG, "Grid start: slot=%d level=%d circuit=%d start_span=%d span_count=%d",
                  g_td5.track_index, level_num, g_track_is_circuit, start_span, track_span_count);

        for (int slot = 0; slot < racer_count; ++slot) {
            uint8_t *actor = s_actor_memory + slot * TD5_ACTOR_STRIDE;
            /* [GEO FREE ROAM F2-A] no strip, no grid: the player goes to the spawn point
             * (span fields -1 are written AFTER td5_ai_init_race_actor_runtime above,
             * and AFTER td5_ai_invalidate_actor_track_state which writes 0). */
            if (td5_roam_active()) {
                if (slot < td5_roam_humans()) td5_roam_session_spawn(slot, actor);   /* [roam RA] every local human */
                continue;
            }
            int span_index;
            int world_x = 0;
            int world_y = 0;
            int world_z = 0;

            /* SoloAISlot data-swap: when set, make slot 0 spawn at slot N's
             * grid position + lane so we can test each slot's initial
             * conditions while keeping slot 0 as the camera target. Other
             * slots are state=3 so they don't drive anyway. */
            int effective_slot = slot;
            if (g_td5.solo_mode_synth && slot == 0 &&
                g_td5.split_screen_mode == 0)
            {
                int N = g_td5.ini.solo_ai_slot;
                if (N >= 0 && N < TD5_MAX_RACER_SLOTS) effective_slot = N;
            }
            int sub_lane = active_lanes[effective_slot];
            TD5_StripSpan *sp;

            if (track_span_count > 0) {
                /* Match original @ 0x0042aa10: plain signed-short arithmetic.
                 * sVar12 = (short)g_trackStartSpanIndex + <slot_offset>.
                 * Adds start_span_offset here (not to base) so the Frida hook
                 * semantics apply per-slot, exactly like writeS16() does.
                 * After summing in int32, sign-extend via (int16_t) cast —
                 * that IS the 16-bit wraparound the original/hook produce.
                 * NO remap: original FUN_00434350 stores CX directly at
                 * 0x00434377 with no bounds check; actor fields get the raw
                 * int16 value even if negative.
                 * [BUG 5b] effective_start_span_offset = the live offset normally,
                 * or the value captured when this replay was recorded (so playback
                 * spawns on the recorded grid). */
                /* MP cop chase spawns every car on the SAME span (lanes are
                 * spread instead, below); the AI cop starts right beside the
                 * suspects — no positional head start — so the chase is fair +
                 * simultaneous. Other modes keep the per-slot down-track
                 * stagger off start_span. */
                int raw;
                if (mp_cop_mode) {
                    raw = start_span + effective_start_span_offset;
                    /* The cop(s) start a few spans BEHIND the suspects (a gap to
                     * close); suspects line up together at start_span. [multi-cop
                     * 2026-06-24] is_cop is mask-aware so EVERY cop gets the head-start
                     * setback, not just the primary. */
                    if (td5_game_cop_chase_is_cop(slot))
                        raw -= g_td5.mp_mode_config.suspect_head_start;
                } else {
                    raw = start_span + span_offsets[effective_slot] + effective_start_span_offset;
                }
                span_index = (int)(int16_t)(raw & 0xFFFF);
            } else {
                span_index = 1;
            }
            /* Preserve raw int16 value for actor field writes — matches
             * original's MOV word ptr [EAX], CX @ 0x00434377.
             * span_index may be updated to 1 below (fallback for world
             * position) but actor_span stays as the signed 16-bit result. */
            int actor_span = span_index;

            /* Drag race spawn override [CONFIRMED @ 0x0042b0fb, 0x0042b228]:
             *   slot 0 → span=115, lane=1 (hardcoded immediate 0x73 at 0x42b0f8)
             *   slots 1..5 → span=1, lane=(slot-1) via LAB_0042B228 override.
             * Flip flag is 0 for all — no secondary 180° rotation [CONFIRMED
             * @ 0x0043450e: param_4 == 0 skips the flip branch].
             *
             * [PORT ENHANCEMENT — diverges from original]
             * Slot 1 spawns alongside slot 0 at the start line (span=115)
             * instead of the original's span=1 (decoration-park). Pairs with
             * the decoration_start=2 change above so the 2nd CarSelect car
             * (or P2 in split-screen) lines up next to the player on the
             * grid, matching how a drag race actually works. lane=2 keeps it
             * to the right of slot 0's lane=1; level030.zip provides 3+
             * lanes, so lane=2 is a valid drag-strip lane. */
            if (drag_mode_spawn) {
                /* [DRAG DYNAMIC FIELD 2026-06-27] Line every active car up at the
                 * start line (span 115), one per lane, spread left-to-right across
                 * the widened road. The track was widened to `field` lanes, so
                 * lane = slot maps each racer to its own lane (NFS-Underground
                 * grid). Decoration slots park back at the strip head. */
                int field  = td5_game_drag_field_size();   /* widened road width  */
                int active = td5_game_drag_active_racers(); /* cars that actually race */
                if (field < 2) field = 2;
                if (active < 1) active = 1;
                if (active > field) active = field;
                if (slot < active) {
                    span_index = 115;
                    /* Centre the racing cars in the widened road so the EXTRA LANES
                     * (field-active of them) split evenly to either side. */
                    sub_lane = slot + (field - active) / 2;
                } else {
                    span_index = 1;
                    sub_lane = (slot - active) % field;   /* parked decoration, spread */
                }
                actor_span = span_index;  /* drag hardcodes span; actor gets that value */
                TD5_LOG_I(LOG_TAG,
                          "Drag spawn override: slot=%d span=%d lane=%d (field=%d)",
                          slot, span_index, sub_lane, field);
            }

            /* [CUSTOM CIRCUIT GRID WRAP] A circuit with a low start_span (e.g. a
             * custom track starting at span 0) yields NEGATIVE spawn spans for the
             * backward grid offsets (start_span - 6/-12/-18...). Without wrapping,
             * each fails td5_track_get_span() and collapses to span 1 below,
             * STACKING the whole grid on one span (cars clip; the jammed AI can't
             * navigate). Wrap onto the ring instead. Faithful circuits use a high
             * start_span so span_index is already in range -> this is a no-op for
             * them (and never touches point-to-point or drag spawns). */
            if (g_track_is_circuit && !drag_mode_spawn && track_span_count > 0) {
                int ringw = (g_td5.track_span_ring_length > 0)
                            ? g_td5.track_span_ring_length : track_span_count;
                int wrapped = span_index % ringw;
                if (wrapped < 0) wrapped += ringw;
                if (wrapped != span_index) {
                    span_index = wrapped;
                    actor_span = wrapped;
                }
            }

            sp = td5_track_get_span(span_index);
            if (!sp) {
                span_index = 1;
                sp = td5_track_get_span(span_index);
            }
            if (!sp)
                continue;

            /* [TD6 GRID CENTERING — track-scoped] On the wide TD6 city strips the
             * paved road is only PART of the strip (sidewalks/verge are the outer
             * lanes), but the grid lanes (1,2) sit near the left rail, so the player
             * spawns off the road. Re-anchor the grid to the centre of the actual
             * ROAD BAND (the contiguous run of lanes sharing the centre lane's surface
             * class), keeping the relative lane spread. [#20] The earlier version used
             * the GEOMETRIC strip centre ((lc-1)/2), which only lands on the road when
             * the road is centred — false on e.g. London STRIPB span 20 (road at the
             * right cells) -> cars spawned on grass. The road band is road-aware and
             * works in both directions. No-op on narrow strips / faithful TD5. */
            if (g_active_td6_level > 0) {
                int lc = td5_track_span_lane_count_at(span_index);
                if (lc > 4) {
                    int band_lo = 0, band_hi = lc - 1;
                    td5_track_td6_road_band(span_index, lc, &band_lo, &band_hi);
                    sub_lane = (band_lo + band_hi) / 2 + (active_lanes[effective_slot] - 1);
                    if (sub_lane < band_lo) sub_lane = band_lo;
                    if (sub_lane > band_hi) sub_lane = band_hi;
                }
            }

            /* [MP COP CHASE — grid lanes] Cop chase cars all share the start
             * span, so spread the players ACROSS the lanes instead of
             * down-track. Each player gets a DISTINCT lane (the block is
             * centred on the drivable road); when there are more players than
             * lanes, reuse a lane modulo the lane count. Overrides the default
             * grid lane above (incl. the TD6 road-band case, which only sets
             * the band here). */
            if (mp_cop_mode) {
                int lc = td5_track_span_lane_count_at(span_index);
                int lane_lo = 0, lane_hi = (lc > 0 ? lc - 1 : 0);
                if (g_active_td6_level > 0 && lc > 4)
                    td5_track_td6_road_band(span_index, lc, &lane_lo, &lane_hi);
                int lanes = lane_hi - lane_lo + 1;
                if (lanes < 1) lanes = 1;
                /* Grid size: the suspects + the AI-cop slot (so the cop gets
                 * its own lane next to them). */
                int grid_n = td5_game_mp_cop_chase_field();
                if (grid_n < 1) grid_n = 1;
                if (grid_n <= lanes)
                    sub_lane = lane_lo + (lanes - grid_n) / 2 + effective_slot;  /* centred, distinct */
                else
                    sub_lane = lane_lo + (effective_slot % lanes);              /* reuse when out */
                if (sub_lane < lane_lo) sub_lane = lane_lo;
                if (sub_lane > lane_hi) sub_lane = lane_hi;
            }

            /* InitActorTrackSegmentPlacement @ 0x00445F10 seeds:
             *   param_1[0] = spawn_span (+0x80)
             *   param_1[2] = spawn_span (+0x84 — accumulated span counter)
             *   param_1[3] = spawn_span (+0x86 — high-water mark)
             * NormalizeActorTrackWrapState @ 0x00443FB0 then derives +0x82
             * from +0x84. Without seeding +0x84/+0x86 to spawn_span, the very
             * first backward boundary crossing in update_position_recursive
             * decrements +0x84 from 0 to -1, td5_track_normalize_actor_wrap
             * wraps -1 to ring_length-1 (~3999), and every P2P checkpoint
             * threshold compares true at once.
             *
             * Do NOT pre-seed +0x82 (span_normalized): the original
             * InitActorTrackSegmentPlacement writes +0x80/+0x84/+0x86 only
             * and leaves +0x82 at the zero-memset value until
             * NormalizeActorTrackWrapState derives it on the first sub-tick.
             * Setting it to spawn_span here made the AI's first cascade call
             * (during countdown sub-tick=0, before any physics-integrate or
             * wrap-normalize runs) compute target_span = span_norm+4 = 66
             * instead of the original's 0+4 = 4. That shifted the AI target
             * point ~14M world units east, producing target_angle=0xB38
             * (south-southwest) vs original 0x1D0 (north-northeast). The
             * resulting tiny delta (~10 vs ~1697) put the cascade in the
             * fine-sin band (~+1984) instead of the mid-band emergency snap
             * (+0x4000 = +16384), and the steering accumulator never
             * ratcheted up to the original's ~±20000 during countdown.
             * [Confirmed via tools/frida_pool10_004340C0.js + pool15_spline:
             *  original sim_tick=0 paused=1 first call has L=1697, span_idx=4.] */
            *(int16_t *)(actor + 0x080) = (int16_t)actor_span;
            *(int16_t *)(actor + 0x084) = (int16_t)actor_span;
            *(int16_t *)(actor + 0x086) = (int16_t)actor_span;
            /* Sub-lane clamp matching InitActorTrackSegmentPlacement @ 0x445F2A-32:
             *   if ((pbVar1[3] & 0xf) <= iVar7) { iVar7 = lane_nibble - 1;
             *     *(char *)(param_1 + 6) = (char)iVar7; }
             * Original writes the clamped value back into actor+0x8c so downstream
             * consumers (route-state lookups, lane-dependent rendering) see the
             * legal lane index. Port previously stored the raw value, leaving an
             * over-large lane id in the actor record on tracks where the spawn
             * table's lane (1, 2, 3) exceeds the actual span lane_count nibble.
             * [CONFIRMED @ 0x445F2A-32 disassembly pool14 session, pilot 0x00434350.] */
            if (!drag_mode_spawn && !mp_cop_mode)
                sub_lane = td5_track_grid_main_lane(span_index, sub_lane);   /* [ROUND 1021 A item 3] */
            {
                int lane_count = td5_track_span_lane_count_at(span_index);
                int clamped_sub_lane = sub_lane;
                if (lane_count > 0 && clamped_sub_lane >= lane_count)
                    clamped_sub_lane = lane_count - 1;
                if (clamped_sub_lane < 0)
                    clamped_sub_lane = 0;
                sub_lane = clamped_sub_lane;
            }
            actor[0x08C] = (uint8_t)sub_lane;
            TD5_LOG_I(LOG_TAG,
                      "Actor spawn span: slot=%d actor_span=%d world_span=%d sub_lane=%d",
                      slot, actor_span, span_index, sub_lane);

            if (!td5_track_get_span_lane_world(span_index, sub_lane, &world_x, &world_y, &world_z)) {
                /* Fallback: use span origin, shift to 24.8 FP to match the
                 * format returned by td5_track_get_span_lane_world. */
                world_x = sp->origin_x * 0x100;
                world_y = sp->origin_y * 0x100;
                world_z = sp->origin_z * 0x100;
            }

            /* Actor X/Z in 24.8 FP from lane vertex average.
             * td5_track_get_span_lane_world now returns 24.8 FP directly
             * (matching original FUN_00445f10 which returns origin*0x100 + sum*64).
             * Y: set to 0xC0000000 matching the original binary (0x405D70).
             * The physics reset below runs IntegratePose which should snap
             * Y to the ground surface via wheel contact averaging. */
            TD5_Actor *ta = (TD5_Actor *)actor;
            ta->world_pos.x = world_x;
            ta->world_pos.y = (int32_t)0xC0000000;
            ta->world_pos.z = world_z;

            ta->slot_index = (uint8_t)slot;
            /* Wheel emitter IDs (+0x371..+0x374): 0xFF = "no emitter acquired yet".
             * VFX acquisition check fires only when value == 0xFF; actors start
             * zeroed (memset above), so must be explicitly primed here. */
            memset(&ta->tire_track_emitter_FL, 0xFF, 4);
            /* track_contact_flag (+0x37B) intentionally NOT set here.
             * Original (0x434350) never touches it during init — it is a
             * per-frame wall-contact flag set by wall_response() and cleared
             * at the start of each physics tick. Starting at 0 is correct.
             * [CONFIRMED @ 0x405D70 / 0x434350 decompilation] */
            td5_track_compute_heading((TD5_Actor *)actor);

            /* [TD6 SPAWN HEADING FIX — track-scoped] TD6's in-span vertex layout
             * differs from TD5's, so the geometry yaw above lands ~90° off the
             * real travel direction: the human car faces sideways at the start
             * (e.g. London by the sidewalk) and AI cars trip the recovery gate
             * (spawn-yaw vs route-heading too large) and stall instead of
             * driving. Re-seed euler_accum.yaw from the synthesized LEFT.TRK
             * route heading (== travel direction) HERE — before
             * reset_actor_state below builds the rotation matrix — so the matrix
             * (hence render + initial motion) reflects the corrected heading.
             * Faithful TD5 tracks keep the geometry yaw byte-identically (the
             * "DO NOT post-process" note below still governs them).
             *
             * [NATIVE REVERSE CIRCUIT 2026-07-01] Reverse native CIRCUITS get the
             * SAME correction: the generated reverse strip's per-span vertex
             * layout yields a sheared/diagonal geometry yaw (verified: Newcastle
             * rev slot 0 span 512 geom 855 vs true travel ~772), so re-seed from
             * the reverse route-byte heading (LEFTB/RIGHTB.TRK), with the
             * centreline-tangent fallback. Forward faithful TD5 tracks are still
             * excluded and keep the byte-faithful geometry yaw.
             *
             * [NATIVE REVERSE P2P EXCLUSION 2026-07-22] Native P2P tracks in
             * reverse (Edinburgh, Moscow, etc.) use the ORIGINAL game's STRIPB.DAT
             * whose per-span vertex layout is identical to the forward strip — the
             * geometry yaw from td5_track_compute_heading is already correct.
             * Applying the correction to these tracks WAS harmful: if LEFTB.TRK
             * route bytes are zero at the spawn spans (e.g. Edinburgh spans 45-119
             * are all rb=0), the tangent-fallback fired and added +0x800 to the
             * already-correct geometry heading, rotating cars 180° to face
             * backward. [CONFIRMED Edinburgh level016 STRIPB spans 53-119 rb=0,
             * geom=0x000 (north/correct), tangent-fallback yielded 0x800 (south).]
             *
             * [2026-08-15] That +0x800 was a genuine bug and is now REMOVED (see
             * td5_ai.c td5_ai_correct_spawn_heading). Re-measured with the fix:
             * Edinburgh reverse spawns log geom_yaw=0 tangent_yaw=0 (dx=0
             * dz=5999, due north) — the fallback and the geometry now AGREE, and
             * including P2P reverse gives 5/5 AI launch either way. The exclusion
             * is therefore no longer needed to avoid the 180° flip; it is KEPT on
             * faithfulness grounds (the geometry yaw is already correct for these
             * tracks, so there is nothing to post-process — see the "DO NOT
             * post-process" note below). Only circuits (generated STRIPB) and TD6
             * tracks, whose vertex layout yields a wrong geometry yaw, need it. */
            /* [CUSTOM TRACKS] Deliberately NOT gated in — but not for the reason
             * the 2026-08-13 note here used to give. That note claimed extending
             * the gate to custom tracks stalled ALL AI (0/5 vs a 4/5 baseline)
             * because td5_trackgen's LEFT/RIGHT.TRK route bytes were "not in the
             * native heading encoding", and deferred a fix to
             * td5_trackgen.emit_routes. That diagnosis was WRONG; do not write
             * that emitter. [MEASURED 2026-08-15]
             *
             *   - emit_routes has no encoder of its own. td5_trackgen.py does
             *     `build_routes = _td6.build_routes`, i.e. the SAME encoder that
             *     produces the working TD6 tables.
             *   - Decoding the shipped left.trk.csv with this engine's own
             *     formula ((rb * 0x102C) >> 8) and comparing against the
             *     centreline tangent recomputed from strip.json gives a max
             *     error of 30 angle units (2.6 deg) on level041/045/046 and 8 on
             *     level044 — pure byte quantisation (0x102C/256 ~ 16 units per
             *     step) plus the +/-3-span averaging window.
             *   - A/B on slot 38 (level041, 5 opponents): 5/5 AI launch with the
             *     gate ON and 5/5 with it OFF, each completing 234 of the 239
             *     ring spans. Spawn deltas were 3..36 units, no 90/180 error.
             *
             * The old 0/5 almost certainly predates the look-ahead ring-wrap fix
             * on this branch (these strips are 239 ring spans vs 288 physical,
             * exactly that case). The gate stays OFF because it is unnecessary:
             * the generator emits a TD5-native vertex layout, so the geometry
             * yaw is already right. Turning it on is worth only 1 fewer
             * borderline recovery line. */
            if (g_active_td6_level > 0 || (g_td5.reverse_direction && g_track_is_circuit))
                td5_ai_correct_spawn_heading(slot);

            /* DO NOT post-process the geometry-derived yaw.
             *
             * Original InitializeActorTrackPose @ 0x00434350 writes
             * actor[+0x1F4] = ((angle_from_geometry + 0x800) << 8) ONCE at
             * 0x0043450a and never re-writes it; InitializeRaceSession
             * @ 0x0042AA10 has no further +0x1F4 writes after the pose call.
             * [CONFIRMED via Ghidra disassembly + decompilation, /fix
             *  research session 2026-05-10.]
             *
             * A previous port version called td5_ai_correct_spawn_heading()
             * here to overwrite the geometry yaw with route_bytes[span*3+1]'s
             * encoded heading. The motivation cited was "geometry heading is
             * ~1050 angle units off from route heading → recovery script
             * fires every tick → throttle=0". A Frida calls-trace pass on
             * branch fix-1778389787-4116 (PlayerIsAI=1, Moscow) showed the
             * ORIGINAL also writes geometry-derived yaw at sim_tick=1 entry
             * of UpdateAIVehicleDynamics and drives normally, so the gap
             * between geometry yaw and route_byte yaw is real but tolerated
             * by the original's recovery threshold. The override was masking
             * a different bug (recovery-gate over-triggering on the port);
             * with the gate now matching the original (D1/D2/D3 in commit
             * 47bd157), the override is no longer needed and was the
             * dominant cause of the tick-1 yaw_accum divergence
             * (3 of 6 slots had STEERING SIGN FLIP — see
             *  tools/frida_csv/fix-1778389787-4116/calls_trace_diff_summary.md).
             */

            td5_physics_reset_actor_state((TD5_Actor *)actor);

            /* Restore span_raw to the spawn span after reset.
             * reset_actor_state calls integrate_pose which calls
             * td5_track_update_actor_position — this may overwrite the
             * chassis track_state[0] via update_position_recursive if the
             * actor crossed a boundary.
             *
             * Previously we also zeroed [1]/[2]/[3] here (claiming the
             * original post-init state was 0). Wide /diff-race 2026-04-11
             * showed the original emits span_norm=span_accum=span_high=111
             * at sim_tick=1 for a Viper on Moscow — i.e. these fields are
             * seeded to spawn_span by InitActorTrackSegmentPlacement
             * (0x00445F10) and NEVER zeroed. Restore only span_raw and
             * leave the other three at the values placed above. */
            *(int16_t *)(actor + 0x080) = (int16_t)span_index; /* span_raw   */

            /* Seed RS_TRACK_PROGRESS + RS_TRACK_OFFSET_BIAS from actual spawn
             * position [CONFIRMED @ RefreshActorTrackProgressOffset 0x004342E0].
             * Called after span_raw and position are finalised so each racer
             * gets a different lateral offset seed, enabling diverging lateral
             * positions during peer avoidance. */
            td5_ai_seed_actor_track_progress_offset(slot);
            TD5_LOG_I(LOG_TAG, "Actor bias seed: slot=%d bias=%d progress=%d",
                      slot, td5_ai_get_route_state(slot)[9],
                      td5_ai_get_route_state(slot)[0x19]);


            TD5_LOG_I(LOG_TAG,
                      "Actor spawn: slot=%d span=%d pos=(%d,%d,%d) state=%d lane=%d",
                      slot, span_index,
                      ta->world_pos.x,
                      ta->world_pos.y,
                      ta->world_pos.z,
                      s_slot_state[slot].state,
                      sub_lane);
        }

        /* race_position (+0x383) stays 0 at init — original leaves it zero until
         * UpdateRaceOrder @ 0x0042F5B0 writes it at sim_tick>=1 [CONFIRMED via
         * research: only store to +0x383 is the indexed write in UpdateRaceOrder,
         * preceded by the 0xE2-dword memset in InitializeRaceVehicleRuntime]. */

        TD5_LOG_I(LOG_TAG, "InitRace step 11/19: actors spawned and runtime bound count=%d",
                  spawn_count);

        TD5_LOG_I(LOG_TAG, "Actors spawned: base=%p count=%d racers=%d",
                  (void *)s_actor_memory, g_td5.total_actor_count, racer_count);
    }
}

static void init_race_race_systems(void)
{
    /* ---- Step 12: Open input recording/playback ---- */
    loadscreen_phase(10, "Initializing input");
    if (s_replay_mode) {
        td5_input_read_open("replay.td5");
        td5_input_set_playback_active(1);
    } else {
        td5_input_write_open("replay.td5");
        td5_input_set_playback_active(0);
    }
    TD5_LOG_I(LOG_TAG, "InitRace step 12/19: input %s initialized",
              s_replay_mode ? "playback" : "recording");

    /* [GHOST REPLAY 2026-07-18] Arm the full ghost-state recorder/poser in
     * parallel with the legacy input path. On a NORMAL race we record every
     * actor's per-tick transform; on a View Replay we pose from that buffer and
     * disable the sim (see the sub-tick loop in td5_game_run_race_frame). The
     * actor count is already bound (step 11), and traffic actors get their
     * cardef/model pointers from td5_ai_init_traffic_actors() below regardless
     * of replay mode, so posed traffic still renders with a real model.
     * No-op when TD5RE_GHOST_REPLAY=0 (legacy input re-sim replay). */
    if (td5_roam_armed() || td5_roam_active()) {
        /* [roam F8b] the strip recorder never runs in roam (30 slots a tick: 135 MB at 9 min, 270 MB at the cap).
         * [round F FB item 1] the roam recorder writes the RACE only (from its GO, live slots only), and a View
         * Replay of a city race is a new session on the same route posed from it (td5_replay.h). */
        td5_replay_discard();
        if (s_replay_mode && td5_replay_roam_enabled()) td5_replay_roam_begin_playback();
        else if (!s_replay_mode)                        td5_replay_roam_begin_record();
    }
    else if (s_replay_mode) td5_replay_begin_playback();
    else               td5_replay_begin_record();

    /* [REPLAY FIX #18 2026-06-15] Replay correctness guard + diagnostic.
     * A View Replay must reproduce the just-driven race bit-for-bit. The two
     * deterministic anchors are restored above — the per-race RNG seed (step 0,
     * s_saved_race_seed) and the recorded StartSpanOffset (the spawn grid,
     * TD5RE_REPLAY_OFFSET_FIX). Re-assert here that playback is actually armed
     * and surface the restored anchors in one line so a divergent replay can be
     * triaged from the log ("seed/offset round-tripped?" vs "sim/camera RNG").
     *
     * KNOWN RESIDUAL DIVERGENCE (NOT fixable from td5_game.c — see report):
     *   1) td5_input.c: td5_input_reset_accumulators() does NOT clear
     *      s_steering_cmd[]/s_steer_ramp[], so a replay inherits the recorded
     *      race's END-of-run steering accumulator instead of starting clean —
     *      the first fraction of a second of steering diverges. Fix: also zero
     *      those two arrays per race in td5_input_reset_accumulators().
     *   2) The cinematic trackside camera (td5_camera.c g_tracksideTimer =
     *      rand()%10000) + audio/particle spawns (td5_sound.c/td5_vfx.c) draw the
     *      SHARED CRT rand() at RENDER rate, whose draw count differs between the
     *      recorded run and the replay (different fps) — so the camera cuts to
     *      different shots and the replay "looks different" even though the CAR
     *      path is faithful. The SIM path itself is rand()-clean (integer
     *      physics; AI uses a private per-slot stream off the replicated seed),
     *      so the car trajectory IS reproduced. Fix: seed the trackside camera
     *      timer from td5_game_get_race_seed() instead of the shared rand().
     * Gated by TD5RE_REPLAY_FIX (cached, default ON): "0" silences the guard
     * (no behavioural change either way — this block only logs + re-arms). */
    if (s_replay_mode) {
        static int s_replay_fix_init = 0;
        static int s_replay_fix_enabled = 1;
        if (!s_replay_fix_init) {
            s_replay_fix_enabled = td5_env_flag_on("TD5RE_REPLAY_FIX");  /* default ON */
            s_replay_fix_init = 1;
            TD5_LOG_I(LOG_TAG, "Replay correctness guard: %s",
                      s_replay_fix_enabled ? "enabled" : "disabled");
        }
        if (s_replay_fix_enabled) {
            /* Belt-and-suspenders: make sure the playback path is live even if a
             * caller flipped only the game-side flag. Without this the sim would
             * run the recording path and the played-back car would sit idle. */
            if (!td5_input_is_playback_active()) {
                td5_input_set_playback_active(1);
                TD5_LOG_W(LOG_TAG,
                          "Replay: playback was NOT armed at init -> forced ON");
            }
            TD5_LOG_I(LOG_TAG,
                      "Replay init: seed=0x%08X recorded_span_offset=%d "
                      "track=%d car=%d reverse=%d (deterministic anchors restored; "
                      "any remaining drift = input-accumulator/camera-RNG, see code note)",
                      s_saved_race_seed,
                      (int)td5_input_replay_start_span_offset(),
                      g_td5.track_index, g_td5.car_index,
                      g_td5.reverse_direction);
        }
    }

    CK("ck13_before_ambient");
    /* ---- Step 13: Load ambient sounds ---- */
    loadscreen_phase(11, "Loading ambient sounds");
    td5_sound_load_ambient();
    TD5_LOG_I(LOG_TAG, "InitRace step 13/19: ambient sounds loaded");
    CK("ck13_after_ambient");

    /* ---- Step 14: Initialize particles, smoke, tire tracks, weather ---- */
    loadscreen_phase(12, "Initializing effects and weather");
    td5_vfx_init();
    /* Tier 1 port — cache PoliceLt_red/blue + Police_red/blue atlas UVs
     * and reset marker phase counters. Mirrors orig
     * InitializeTrackedActorMarkerBillboards @ 0x0043c9e0 callsite inside
     * InitializeRaceSession (between LoadRaceAmbientSoundBuffers and
     * InitializeRaceParticleSystem). */
    td5_vfx_init_tracked_actor_marker_billboards();
    TD5_LOG_I(LOG_TAG, "InitRace step 14/19: VFX systems initialized");

    /* ---- Step 14a: Initialize weather overlay particles ----
     * Orig InitializeWeatherOverlayParticles @ 0x00446240, called from
     * InitializeRaceSession @ 0x0042b2ec — after the particle/tire/marker init
     * and immediately before the 2nd traffic fill @ 0x42b2f4 (this position).
     * The weather type is the int32 at LEVELINF.DAT +0x28: 0=rain, 1=snow,
     * 2(or >=2)=none [CONFIRMED @ 0x00446245 MOV EAX,[EAX+0x28] + branch logic
     * @ 0x00446240]. The raw on-disk encoding matches TD5_WeatherType exactly,
     * so it passes straight through. Snow is a cut feature (init seeds positions
     * but the render path is gated off — faithful). NULL config (e.g. TD6 ported
     * tracks with no LEVELINF) -> clear, no weather. */
    {
        TD5_WeatherType weather = TD5_WEATHER_CLEAR;
        if (td5_roam_active()) {
            /* [round F FB item 5] a free-roam session's weather is the WEATHER row, not the host level's LEVELINF */
            weather = (TD5_WeatherType)td5_roam_session_weather();
        } else if (g_track_environment_config) {
            int32_t wt;
            memcpy(&wt, g_track_environment_config + 0x28, sizeof(int32_t));
            weather = (TD5_WeatherType)wt;
        }
        g_td5.weather = weather;
        td5_vfx_init_weather(weather);
        TD5_LOG_I(LOG_TAG, "InitRace step 14a: weather init type=%d (0=rain,1=snow,2=none)",
                  (int)weather);
    }

    /* ---- Step 14b: SECOND traffic fill ----
     * The orig calls InitializeTrafficActorsFromQueue @ 0x00435940 TWICE
     * during race setup [CONFIRMED @ 0x0042aa10 InitializeRaceSession +
     * 0x00432e60 InitializeRaceActorRuntime — Ghidra function_callers]:
     *   1st: inside InitializeRaceActorRuntime (port: td5_ai_init_race_actor_
     *        runtime @ line 1637) — fills slots 6-11 from queue records 0-5
     *        and advances the queue cursor 6 records.
     *   2nd: directly in InitializeRaceSession, right after
     *        InitializeWeatherOverlayParticles and before
     *        ConfigureForceFeedbackControllers (this position) — re-fills the
     *        SAME slots from queue records 6-11, so the in-race starting
     *        traffic sits ~125 spans further down-track.
     * The port previously only did the 1st fill, leaving traffic at records
     * 0-5 (~125 spans too close to the player → "traffic spawns/encounters
     * happen earlier than the original"). The function self-gates on
     * g_racerCount <= 6, so a bare call is inert when traffic is disabled. */
    /* [R1028 Q 2026-10-13] Clear the police pull-over latch for EVERY race, not
     * just the ones that reach cop_state_reset() through the dynamic-traffic
     * seeding below. A latch left at 1 by a race that ended mid pull-over makes
     * the next race's human car steer normally and never accelerate. */
    td5_ai_race_reset_pullover_latches();
    td5_police_race_init();          /* [round H HH] pursuit / heat / roadblock state, per race */
    td5_ai_init_traffic_actors();

    /* [MP COP CHASE AI COP 2026-06-23] Arm the AI cop HERE — AFTER
     * td5_ai_init_traffic_actors(), whose dynamic-traffic seeding calls
     * cop_state_reset() and would wipe an earlier arming. Without this the AI cop
     * slot (= num_human_players) reverted to a regular AI racer, so the cop role
     * visibly fell back onto a human and the AI just drove as another player. */
    if (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE && !g_td5.network_active) {
        if (g_td5.mp_mode_config.cop_is_ai)
            td5_ai_cop_chase_setup(td5_game_cop_chase_cop_slot(), 1);
        /* [MP AI TEST PLAYERS 2026-06-25] Simulated AI players assigned the COP role
         * drive as cops too. Arm EVERY AI-driven slot whose cop_slot_mask bit is
         * set (not just the primary), so a multi-cop AI field all runs cop_drive. */
        if (g_td5.mp_ai_player_mask) {
            int humans = g_td5.num_human_players;
            if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
            for (int i = 0; i < humans; i++)
                if (((g_td5.mp_ai_player_mask >> i) & 1u) && td5_game_cop_chase_is_cop(i))
                    td5_ai_cop_chase_setup(i, 1);
        }
    }

    /* [CHAOS CO-OP 2026-09-29] Per-race rotation reset. Deliberately NOT next
     * to the other per-race resets at the top of init_race_modes_and_seed:
     * g_td5.track_type is only derived from the level at step 4, and the
     * milestone selector (circuit arcs vs point-to-point checkpoints) is a
     * function of it. Here the mode config, the track class and the racer field
     * are all final, and the race has not started yet. Inert when the mode is
     * not selected. */
    td5_chaos_race_begin();

    /* ---- Step 15: Configure force feedback + input mapping ---- */
    loadscreen_phase(13, "Initializing controllers");
    /* [PORT ENHANCEMENT] N-way split: one input slot per local human. Players
     * 2..N-1 default to joystick index = player (the per-player device picker
     * is a deferred frontend step). Players 0-1 keep their configured devices. */
    {
        /* [CHAOS CO-OP 2026-09-29] The mode DECOUPLES input slots from cars:
         * g_td5.num_human_players stays 2 (two cars, two panes) while the poll
         * must cover one slot per SEAT, so ask the mode for the slot count.
         * Everything else about split-screen is unchanged. */
        int chaos_slots = td5_chaos_input_slot_count();
        int humans = chaos_slots > 0
                     ? chaos_slots
                     : ((g_td5.split_screen_mode > 0) ? g_td5.num_human_players : 1);
        if (humans < 1) humans = 1;
        if (humans > TD5_MAX_HUMAN_PLAYERS) humans = TD5_MAX_HUMAN_PLAYERS;
        td5_input_set_active_players(humans);
        if (chaos_slots <= 0) {
            for (int p = 2; p < humans; p++) {
                if (td5_input_get_input_source(p) == 0)
                    td5_input_set_input_source(p, p);  /* default: joystick #p */
            }
        }
    }
    /* Resolve each player's input device (keyboard / joystick 1 / joystick 2)
     * from the INI override or Config.td5 and create the DirectInput devices +
     * push joystick bindings, BEFORE FF init (which binds slot 0's device). */
    td5_input_apply_device_selection();
    /* [CHAOS CO-OP 2026-09-29] Bind seat -> device AFTER the call above, never
     * before: td5_input_apply_device_selection() RE-RESOLVES every slot in
     * 0..active_players-1 from the INI override / Config.td5 and calls
     * td5_input_set_input_source() itself, so any seat binding written earlier
     * is clobbered. Running it first also does the useful half of the job (it
     * enumerates the devices and pushes each slot's saved joystick + per-action
     * binding rows); this pass then re-points each seat at its own device with
     * td5_input_apply_device_for_slot(), which binds the device AND pushes the
     * binding rows that follow THAT device (a bare td5_input_set_input_source()
     * swapped the device but left the slot's previous owner's binding rows).
     * Seats on the SAME physical device (the TD5RE_CHAOS_FAKE_SEATS case, all on
     * keyboard) are fine: source 0 just releases that slot's joystick. */
    {
        int seats = td5_chaos_seat_count(), s;
        for (s = 0; s < seats && s < TD5_MAX_HUMAN_PLAYERS; s++) {
            int dev = td5_chaos_device_of_seat(s);
            if (dev < 0) continue;
            td5_input_apply_device_for_slot(s, dev);
            TD5_LOG_I(LOG_TAG, "[CHAOS] seat=%d team=%d -> input slot %d device=%d",
                      s, td5_chaos_team_of_seat(s), s, dev);
        }
    }
    td5_input_ff_init();
    td5_input_reset_accumulators();
    td5_input_reset_buffers();
    TD5_LOG_I(LOG_TAG, "InitRace step 15/19: force feedback and input buffers initialized (players=%d)",
              g_td5.split_screen_mode > 0 ? 2 : 1);

    /* ---- Step 16: Start CD audio track ---- */
    loadscreen_phase(14, "Starting music");
    td5_sound_cd_play(g_td5.track_index % 10 + 1);
    TD5_LOG_I(LOG_TAG, "InitRace step 16/19: CD audio started track=%d",
              g_td5.track_index % 10 + 1);
}

static void init_race_viewports_and_hud(void)
{
    CK("ck17_before_viewport");
    /* ---- Step 17: Initialize 3D render state + viewport layout ---- */
    loadscreen_phase(15, "Initializing viewports");
    td5_render_reset_texture_cache();
    td5_game_init_viewport_layout();
    /* [PORT ENHANCEMENT] Each viewport follows its own local player slot
     * (viewport vp -> racer slot vp). Humans occupy slots 0..viewport_count-1
     * so every pane tracks a distinct human. Legacy 1/2-view behaviour kept
     * (vp0->slot0; vp1->slot1 when a 2nd actor exists). */
    for (int vp = 0; vp < TD5_MAX_VIEWPORTS; vp++) {
        int slot = (vp < g_td5.viewport_count && vp < g_td5.total_actor_count) ? vp : 0;
        /* [#6 MP POSITION SELECT 2026-06-15] If the local-MP position picker
         * assigned cells, viewport vp (= grid cell vp, row-major) shows the actor
         * of the player who chose that cell. The accessor returns -1 unless the
         * positions feature is active (knob on + committed + the local MP flow),
         * so AutoRace / the harness / non-positioned MP keep the identity map and
         * stay byte-unchanged. Frontend/render only — the deterministic sim and
         * net path are untouched (this just repoints which camera each pane uses). */
        if (vp < g_td5.viewport_count) {
            /* [#9 2026-06-15] Look up the actor by the pane's grid CELL, not the
             * raw viewport index: the position screen permutes panes across cells,
             * so viewport vp renders cell td5_game_get_pane_cell(vp), and that is
             * the cell whose chosen player must drive this pane's camera. With the
             * layout fix off / no permutation, get_pane_cell returns vp, so this is
             * byte-identical to the old identity map. */
            int mapped = td5_frontend_mp_view_actor_slot(
                             td5_game_get_pane_cell(g_td5.viewport_count, vp));
            if (mapped >= 0 && mapped < g_td5.total_actor_count)
                slot = mapped;
        }
        g_actorSlotForView[vp] = slot;
        g_actor_slot_map[vp]   = slot;
    }
    /* [S31 net] One local viewport that follows THIS machine's car: the slot
     * model keeps every net player as a racer slot, but each machine renders
     * a single full-screen view pinned to its own net slot (the client's car
     * is slot 1+, which the identity map above would never show). */
    if (g_td5.network_active) {
        int local = td5_net_local_slot();
        if (local < 0 || local >= g_td5.total_actor_count) local = 0;
        g_actorSlotForView[0] = local;
        g_actor_slot_map[0]   = local;
        TD5_LOG_I(LOG_TAG, "InitRace step 17: net view follows local slot %d", local);
    }
    TD5_LOG_I(LOG_TAG, "InitRace step 17/19: render state and viewport layout initialized views=%d",
              g_td5.viewport_count);
    /* [SPLIT-SCREEN DEVICE BLEED 2026-06-30] Now that devices (step 15) AND the
     * viewport->actor map (above) are set, dump the per-slot local input map and
     * warn if two human slots read the same physical controller — the signature
     * of one pad driving several panes' cameras. */
    td5_input_log_race_input_map();
    CK("ck17_after_viewport");

    /* ---- Step 18: Upload race texture pages to GPU ---- */
    loadscreen_phase(16, "Uploading race textures");
    td5_asset_load_race_texture_pages();
    td5_render_load_environs_textures(td5_asset_level_number(g_td5.track_index));
    TD5_LOG_I(LOG_TAG, "InitRace step 18/19: race texture pages + environs uploaded");

    /* ---- Step 19: Initialize HUD, pause menu overlay ---- */
    loadscreen_phase(17, "Initializing HUD");
    #define DBG_WRITE(msg) TD5_LOG_I(LOG_TAG, "Step19: %s", msg)
    DBG_WRITE("19a_before_overlay");
    /* race_mode arg mirrors orig InitializeRaceOverlayResources param_1:
     * 0 = replay/benchmark (suppressed HUD; the replay sub-path lights the
     * 0x80000000 REPLAY banner), 1 = normal race AND attract demo (full HUD).
     * [CONFIRMED orig caller @0x42B4xx: (g_inputPlaybackActive==0 && !benchmark)?1:0]
     * Demo is param_1=1 because the original clears g_inputPlaybackActive for
     * demo; the "DEMO MODE" text comes from DrawRaceStatusText, not this bitmask. */
    td5_hud_init_overlay_resources(
        (s_replay_mode || g_td5.benchmark_active) ? 0 : 1, 0);
    DBG_WRITE("19b_before_layout");
    td5_hud_init_layout();
    DBG_WRITE("19c_before_minimap");
    td5_hud_init_minimap_layout();
    DBG_WRITE("19d_before_font");
    td5_hud_init_font_atlas();
    DBG_WRITE("19e_before_pause");
    td5_hud_init_pause_menu(0);
    DBG_WRITE("19f_complete");
    #undef DBG_WRITE
    td5_camera_set_preset(0);
    TD5_LOG_I(LOG_TAG, "InitRace step 19/19: HUD and pause menu initialized");
    /* [round G GB item 1] A race RESTARTed after a drop starts with the dropped
     * slots already on the AI (the lockstep and its dropped mask carry over). */
    s_net_ai_slots = 0;
    s_net_fin_at_drop = 0;
    s_net_drop_seen = 0;
    if (g_td5.network_active)
        net_apply_slot_drivers(td5_net_dropped_mask(), "race init");

    /* ---- Load sky texture ---- */
    loadscreen_phase(18, "Preparing sky");
    {
        char sky_path[256];
        int level_num = td5_asset_level_number(g_td5.track_index);
        /* [reverse-sky 2026-06-16] Backwards races load the level's reverse-
         * direction sky (BACKSKY) instead of FORWSKY. Forward-only tracks ship
         * no BACKSKY, so probe for it and fall back to FORWSKY when absent —
         * td5_render_load_sky no-ops on a missing file (leaving no sky), which we
         * must avoid for a reverse race. */
        const char *sky_name = "FORWSKY";
        if (g_td5.reverse_direction) {
            char probe[256];
            snprintf(probe, sizeof(probe),
                     "re/assets/levels/level%03d/BACKSKY.png", level_num);
            FILE *bf = td5_mods_fopen(probe, "rb");   /* [round F FF] */
            if (bf) { fclose(bf); sky_name = "BACKSKY"; }
        }
        snprintf(sky_path, sizeof(sky_path),
                 "re/assets/levels/level%03d/%s.png", level_num, sky_name);
        /* [GEO FREE ROAM F2-F] roam on a geo host: the sky of the TIME OF DAY option in force */
        if (td5_roam_active()) td5_roam_host_sky_path(sky_path, sizeof(sky_path));
        td5_render_load_sky(sky_path);
    }
}

/* [round Y YD 2026-12-01] PORT DECISION: a native circuit raced in reverse (the
 * port's addition: the original never reverses a circuit, see the block in
 * init_race_checkpoints) has no reverse checkpoint record, so it used to take
 * the FORWARD record as is. A reversed circuit runs on STRIPB, whose span i is
 * forward span ring - i (the mapping the reverse start span already uses,
 * init_race_spawn_actors), so forward thresholds pointed at the mirrored
 * physical place. Map every in-ring threshold to ring - fwd and keep each
 * bonus with its place, then sort ascending, the order a reverse driver
 * meets them. Thresholds at or past the ring (the circuit records' template
 * entries, e.g. Cheddar 1511..3120 on a 683-span ring) never match a span in
 * either direction and are kept as they are, after the in-ring ones.
 * Consumers on a circuit: the minimap checkpoint connector quads (td5_hud.c);
 * the checkpoint TIMER stays off on every circuit (g_special_encounter, see
 * InitRace), so no time is awarded there in either direction.
 * TD5RE_REV_CIRCUIT_CP_MIRROR=0 restores the forward record unchanged. */
static void mirror_checkpoints_for_reverse_circuit(int tidx, int record_idx)
{
    const int ring = g_td5.track_span_ring_length;
    int n = (int)s_active_checkpoint.checkpoint_count;
    int i, j, mapped = 0;
    if (n > 5) n = 5;
    if (ring <= 1) {
        TD5_LOG_W(LOG_TAG, "Reverse circuit checkpoints: track=%d record=%d ring=%d, not mirrored",
                  tidx, record_idx, ring);
        return;
    }
    for (i = 0; i < n; i++) {
        int s = (int)s_active_checkpoint.checkpoints[i].span_threshold;
        if (s > 0 && s < ring) {
            s_active_checkpoint.checkpoints[i].span_threshold = (uint16_t)(ring - s);
            mapped++;
        }
    }
    /* Insertion sort on (in-ring first, then span): stable, n <= 5. */
    for (i = 1; i < n; i++) {
        const uint16_t ks = s_active_checkpoint.checkpoints[i].span_threshold;
        const uint16_t kb = s_active_checkpoint.checkpoints[i].time_bonus;
        const int kin = (ks > 0 && ks < ring);
        for (j = i - 1; j >= 0; j--) {
            const uint16_t ps = s_active_checkpoint.checkpoints[j].span_threshold;
            const int pin = (ps > 0 && ps < ring);
            if (pin == kin ? ps <= ks : pin) break;
            s_active_checkpoint.checkpoints[j + 1] = s_active_checkpoint.checkpoints[j];
        }
        s_active_checkpoint.checkpoints[j + 1].span_threshold = ks;
        s_active_checkpoint.checkpoints[j + 1].time_bonus     = kb;
    }
    TD5_LOG_I(LOG_TAG, "Reverse circuit checkpoints: track=%d fwd_record=%d mirrored %d of %d "
              "thresholds onto STRIPB (ring=%d, span -> ring - span)",
              tidx, record_idx, mapped, n, ring);
}

static void init_race_checkpoints(void)
{
    /* [GEO FREE ROAM F2-A] roam has no checkpoints, laps, timers or finish: zero every
     * record the later race logic keys on (F0b game finding 5: a stale record would
     * arm the P2P timer and DNF every slot on expiry) and disable the per-slot timer. */
    if (td5_roam_active()) {
        memset(&s_active_checkpoint, 0, sizeof(s_active_checkpoint));
        s_levelinf_checkpoint_config = 0;
        memset(s_levelinf_checkpoint_spans, 0, sizeof(s_levelinf_checkpoint_spans));
        s_levelinf_track_subvariant = 0;
        s_levelinf_span_count = 0;
        s_td6_cp_count = 0;
        s_td6_finish_span = 0;
        s_auto_cp_active = 0;
        g_special_encounter = 0;
        for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            TD5_Actor *ai = td5_game_get_actor(i);
            s_metrics[i].timer_ticks = 0x7FFF;
            if (ai) ai->pending_finish_timer = (uint16_t)0x7FFF;
        }
        TD5_LOG_I(LOG_TAG, "roam: checkpoints/laps/timers disabled (count=0, timers 0x7FFF)");
        return;
    }
    /* ---- Step 20: Load checkpoint timing from hardcoded table (0x46CBB0) ---- */
    {
        int tidx = g_td5.track_index;
        int record_idx = -1;
        int mirror_rev_circuit = 0;   /* [round Y YD] see the reverse block below */
        memset(&s_active_checkpoint, 0, sizeof(s_active_checkpoint));
        if (g_td5.game_type == TD5_GAMETYPE_DRAG_RACE || td5_game_drag_mp_active()) {
            /* Drag race: original LoadTrackRuntimeData(pool=30) reads the
             * checkpoint record pointer at 0x0046cfe4, which points to
             * 0x0046ce68 = {count=1, initial_time=30779, threshold=204,
             * bonus=0, ...}. The schedule→record map only covers UI slots
             * 0..18; drag's track_index=19 falls past the table, so it
             * needs an explicit branch. k_checkpoint_table[30] (and [29])
             * already mirror that exact row.
             * [CONFIRMED @ LoadTrackRuntimeData 0x0042FB90 +
             *  memory_read(0x0046ce68) {01 00 3B 78 CC 00 00 00 ...}]
             *
             * [MP DRAG TRACK FIX 2026-07-04] Same game_type-goes-stale gap as
             * td5_asset_level_number (the MP lobby never runs
             * ConfigureGameTypeFlags) — without the td5_game_drag_mp_active()
             * fallback, MP drag races fell to the tidx<19 bound check below
             * with tidx=19, always missing it, leaving record_idx=-1 and no
             * checkpoint/finish data for the whole race. */
            record_idx = 30;
            TD5_LOG_I(LOG_TAG, "Drag race: forcing checkpoint record_idx=30 (track_index=%d game_type=%d mp_drag=%d)",
                      tidx, (int)g_td5.game_type, td5_game_drag_mp_active());
        } else if (tidx >= 0 && tidx < (int)(sizeof(k_schedule_to_checkpoint_index) /
                                      sizeof(k_schedule_to_checkpoint_index[0]))) {
            record_idx = k_schedule_to_checkpoint_index[tidx];

            /* Reverse-direction races use a DIFFERENT checkpoint record. The
             * original derives the record via the reverse pool-count table
             * (gTrackPoolReverseSpanCountTable @0x466E3C) so reverse gets its
             * own span thresholds / initial_time / time bonuses — without this,
             * reverse compared the player's reverse-walker span against FORWARD
             * checkpoint spans, firing each checkpoint ~10-25 spans before the
             * painted banner and applying the wrong (too-short) timer.
             * [CONFIRMED via runtime dump of the original: reverse Sydney =
             *  record 18 {665,1081,1679,2250,2635} init=15419, vs forward
             *  record 13 {486,1057,1655,2071,2658} init=10299. 1081 == the
             *  stage-2 banner span.] Falls back to the forward record when the
             * track ships no reverse data (resolver returns -1).
             *
             * [round Y YD 2026-12-01] WHICH TRACKS HAVE REVERSE DATA. The
             * original offers reverse only where the per-schedule unlock byte
             * gNpcRacerCheatFlags (0x004A2C9C) is set, and it sets that byte only
             * for schedules whose g_npcRacerGroupTable[s*0xA4] byte is 0
             * [CONFIRMED @ AwardCupCompletionUnlocks 0x00421DA0 and the cheat loop
             * in RunFrontendDisplayLoop 0x00414B50; toggle gated @ 0x00427630].
             * Group 0 = the 12 point-to-point schedules (Moscow, Edinburgh,
             * Sydney, Blue Ridge, Honolulu, Tokyo, Keswick, SF, Bern, Kyoto,
             * Washington, Munich), whose pool rows 0..11 all have a reverse level
             * in 0x00466E3C (7..12, 18..22, 24); the reverse level's record is
             * g_perTrackCheckpointTableSourcePtrs[level] (0x0046CF6C) =
             * 0x0046CBB0 + (level-1)*24 [CONFIRMED, exe bytes: all 40 pointers].
             * Group 1 = the 7 circuits (Jarash, Newcastle, Maui, Courmayeur,
             * Cheddar, Montego, Bez): never reversed in the original; their pool
             * rows 12..18 read -1 at 0x00466E3C+row*4 [CONFIRMED, exe bytes].
             * So the fallback below only ever runs for a circuit the PORT lets
             * you reverse (STRIPB from gen_reverse_track.py). */
            if (g_td5.reverse_direction) {
                int rev_rec = td5_asset_resolve_checkpoint_record_index(tidx, 1);
                if (rev_rec >= 0) {
                    TD5_LOG_I(LOG_TAG,
                              "Reverse checkpoint record: track=%d fwd_record=%d -> rev_record=%d",
                              tidx, record_idx, rev_rec);
                    record_idx = rev_rec;
                } else if (g_track_is_circuit &&
                           td5_env_flag_on("TD5RE_REV_CIRCUIT_CP_MIRROR")) {
                    mirror_rev_circuit = 1;   /* applied after the copy below */
                } else {
                    TD5_LOG_W(LOG_TAG,
                              "Reverse requested but no reverse checkpoint record for track=%d; using forward record=%d",
                              tidx, record_idx);
                }
            }
        }
        if (record_idx >= 0 && record_idx < 40) {
            memcpy(&s_active_checkpoint, k_checkpoint_table[record_idx], 24);
            if (mirror_rev_circuit)
                mirror_checkpoints_for_reverse_circuit(tidx, record_idx);
            TD5_LOG_I(LOG_TAG, "Checkpoint record loaded: track=%d record=%d count=%d initial_time=%u",
                      tidx, record_idx, (int)s_active_checkpoint.checkpoint_count,
                      (unsigned)s_active_checkpoint.initial_time);
            for (int ci = 0; ci < (int)s_active_checkpoint.checkpoint_count && ci < 5; ci++) {
                TD5_LOG_I(LOG_TAG, "  checkpoint[%d]: span_threshold=%u time_bonus=%u",
                          ci,
                          (unsigned)s_active_checkpoint.checkpoints[ci].span_threshold,
                          (unsigned)s_active_checkpoint.checkpoints[ci].time_bonus);
            }

            /* [DRAG DYNAMIC LENGTH 2026-06-29] Place the finish for the chosen
             * LENGTH option. The drag strip is uniform; SHORT/MEDIUM/LONG move the
             * finish within the base strip, while EPIC has already PHYSICALLY
             * repeated the strip (td5_track_drag_apply_length) so the ring is now
             * ~2x — the finish lands deep in the second copy. base_ring backs out
             * the original (pre-repeat) length so the fractions stay stable. */
            if (g_td5.drag_race_enabled && s_active_checkpoint.checkpoint_count > 0) {
                int last        = (int)s_active_checkpoint.checkpoint_count - 1;
                int base_finish = (int)s_active_checkpoint.checkpoints[last].span_threshold;
                int start       = 115;   /* drag spawn span (see drag spawn override) */
                int ring        = g_td5.track_span_ring_length;
                int inserted    = td5_track_drag_finish_span();   /* >=0 if clean spans inserted */
                int new_finish;
                int cap         = (ring > 4) ? (ring - 2) : base_finish;
                if (inserted >= 0) {
                    /* EPIC: finish on the inserted clean road (the lengthener
                     * already placed it before the shifted wall). */
                    new_finish = inserted;
                } else {
                    /* SHORT/MEDIUM/LONG: move the finish within the existing strip. */
                    new_finish = td5_game_drag_length_finish_span(start, ring);
                }
                if (new_finish > cap) new_finish = cap;
                if (new_finish < start + 8) new_finish = start + 8;
                s_active_checkpoint.checkpoints[last].span_threshold = (uint16_t)new_finish;
                TD5_LOG_I(LOG_TAG,
                          "Drag length: finish span %d -> %d (start=%d ring=%d inserted=%d cap=%d)",
                          base_finish, new_finish, start, ring, inserted, cap);
                /* [DRAG END WALL 2026-07-23] Wall the strip off just past the
                 * finish so a finished car (e.g. the MP leader still on throttle
                 * while others race) can't roll forward through the stadium
                 * stands. bind_boundary_sentinels already pushed the down-track
                 * wall to the strip end for longer drags; pull it back in now
                 * that the finish is known. The wall lands where the stands end:
                 * the vanilla far cap for SHORT/MEDIUM, else finish + 30 (the
                 * stadium extension tiles ~30 spans past the finish). */
                td5_track_set_drag_end_wall(new_finish, 30);
            }
        } else {
            TD5_LOG_W(LOG_TAG, "Track index %d out of range, no checkpoint data", tidx);
        }
    }

    /* ---- Step 20b: Read remaining LEVELINF.DAT fields ----
     *
     * LEVELINF.DAT layout (100 bytes, loaded into g_track_environment_config):
     *
     *   +0x00 int32  circuit_flag         (0=P2P, 1=circuit)           [READ by td5_asset.c]
     *   +0x04 int32  smoke_enable         (0/1)                        [READ by td5_vfx.c]
     *   +0x08 int32  checkpoint_config    (checkpoint count, 0=disable) [READ below]
     *   +0x0C int32  checkpoint_span_0    (start/traffic span)          [READ below]
     *   +0x10 int32  checkpoint_span_1                                  [READ below]
     *   +0x14 int32  checkpoint_span_2                                  [READ below]
     *   +0x18 int32  checkpoint_span_3                                  [READ below]
     *   +0x1C int32  checkpoint_span_4                                  [READ below]
     *   +0x20 int32  checkpoint_span_5                                  [READ below]
     *   +0x24 int32  checkpoint_span_6    (usually zero)                [READ below]
     *   +0x28 int32  weather_type         (0=rain,1=snow,2=none)        [READ by td5_vfx.c]
     *   +0x2C int32  density_pair_count                                 [READ by td5_vfx.c]
     *   +0x30 int32  special_encounters   (1=enable, 0=disable)         [READ below]
     *   +0x34 ...    density_pairs        (int16 seg, int16 density)×N  [READ by td5_vfx.c]
     *   +0x54 int32  track_subvariant     (36=race, -1=cup)             [READ below]
     *   +0x58 int32  span_count           (ring length, redundant)      [READ below]
     *   +0x5C int32  fog_enable           (0/1)                         [READ in step 4a]
     *   +0x60 byte   fog_r                                              [READ in step 4a]
     *   +0x61 byte   fog_g                                              [READ in step 4a]
     *   +0x62 byte   fog_b                                              [READ in step 4a]
     *   +0x63 byte   padding              (always 0)
     */
    {
        s_levelinf_checkpoint_config = 0;
        memset(s_levelinf_checkpoint_spans, 0, sizeof(s_levelinf_checkpoint_spans));
        s_levelinf_track_subvariant = 0;
        s_levelinf_span_count = 0;

        if (g_track_environment_config) {
            /* +0x08: checkpoint system config (0 = disabled) — assembly at 0x40a04d */
            memcpy(&s_levelinf_checkpoint_config, g_track_environment_config + 0x08, sizeof(int32_t));
            TD5_LOG_I(LOG_TAG, "LEVELINF checkpoint config (+0x08) = %d", s_levelinf_checkpoint_config);

            if (s_levelinf_checkpoint_config == 0) {
                TD5_LOG_I(LOG_TAG, "LEVELINF checkpoint config is 0 — disabling checkpoint system");
                s_active_checkpoint.checkpoint_count = 0;
            }

            /* +0x0C..+0x24: checkpoint span indices (7 x int32) */
            for (int i = 0; i < 7; i++) {
                memcpy(&s_levelinf_checkpoint_spans[i],
                       g_track_environment_config + 0x0C + i * 4, sizeof(int32_t));
            }
            TD5_LOG_I(LOG_TAG, "LEVELINF checkpoint spans: %d %d %d %d %d %d %d",
                      s_levelinf_checkpoint_spans[0], s_levelinf_checkpoint_spans[1],
                      s_levelinf_checkpoint_spans[2], s_levelinf_checkpoint_spans[3],
                      s_levelinf_checkpoint_spans[4], s_levelinf_checkpoint_spans[5],
                      s_levelinf_checkpoint_spans[6]);

            /* +0x30 is the per-level TRAFFIC enable flag (not special
             * encounters, as the port previously assumed). It is consumed
             * in Step 4a above, which ports 0x0042AE7A–0x0042AE80. No
             * decompiled writer of gSpecialEncounterEnabled is gated on
             * +0x30 — the original uses g_specialEncounterType (set to 0
             * when LEVELINF+0x00==1 at 0x0042AE6C) for the circuit case,
             * not the enable flag. */

            /* +0x54: track subvariant (36=race, -1=cup) */
            memcpy(&s_levelinf_track_subvariant, g_track_environment_config + 0x54, sizeof(int32_t));
            /* +0x58: span count (ring length, redundant with STRIP.DAT) */
            memcpy(&s_levelinf_span_count, g_track_environment_config + 0x58, sizeof(int32_t));

            TD5_LOG_I(LOG_TAG, "LEVELINF +0x54 track_subvariant=%d +0x58 span_count=%d",
                      (int)s_levelinf_track_subvariant, (int)s_levelinf_span_count);

            /* Cross-check span count against STRIP.DAT */
            if (g_td5.track_span_ring_length != 0 &&
                g_td5.track_span_ring_length != s_levelinf_span_count) {
                TD5_LOG_I(LOG_TAG, "NOTE: LEVELINF span_count=%d vs STRIP.DAT ring_length=%d",
                          (int)s_levelinf_span_count, (int)g_td5.track_span_ring_length);
            }
        }
    }

    /* ================= LEVELINF checkpoint fallback (autotrack R2 item 21) ===
     * ROOT CAUSE of "the finish banner is placed but the race never ends" on a
     * generated / custom track.
     *
     * Step 20 above is the ONLY writer of s_active_checkpoint for a normal TD5
     * race, and it sources it from k_checkpoint_table via
     * k_schedule_to_checkpoint_index[track_index] -- a 19-entry table covering
     * the 19 SHIPPED schedule slots. The auto-generated track is schedule slot
     * 60 (TD5_CUSTOM_TRACK_SLOT_BASE 37 + TD5_CUSTOM_TRACK_MAX 24 - 1) and every
     * manifest-loaded custom track is >= 37, so `tidx < 19` fails, record_idx
     * stays -1, and the only trace is the warning "Track index 60 out of range,
     * no checkpoint data" -- after which checkpoint_count is 0.
     *
     * Everything downstream then behaves EXACTLY as if the track had no finish:
     *   - advance_pending_finish_state takes the P2P checkpoint path (this is a
     *     point-to-point track, so s_td6_finish_span is 0 and g_track_is_circuit
     *     is 0),
     *   - it passes the `s_levelinf_checkpoint_config == 0` early-out, because
     *     the generator DOES write a non-zero checkpoint count to LEVELINF +0x08,
     *   - then `m->checkpoint_index (0) < checkpoint_count (0)` is false, so no
     *     crossing is ever detected,
     *   - and `checkpoint_count > 0 && index >= count` is false, so the finish
     *     is never promoted.
     * The race runs forever. The banner placement was never the problem: the
     * generator puts the last LEVELINF checkpoint exactly on tg_finish_span and
     * the gantry on the same span, and both are correct. The break is that the
     * port read checkpoints from the hardcoded exe table ONLY and ignored the
     * ones the level's own LEVELINF.DAT carries.
     *
     * The original binary has no such gap because it never had a track outside
     * the table. The fix keeps the table authoritative for the 19 shipped tracks
     * (byte-identical: this block only runs when the table produced nothing) and
     * falls back to the level's own LEVELINF spans otherwise -- which is where a
     * generated or hand-built track has always declared them.
     *
     * Timing values have no LEVELINF home (the original stores them only in the
     * exe table), so they are invented here and knobbed. They matter only when
     * checkpoint timers are on; with timers off, initial_time is unused and the
     * finish comes purely from the crossing count. */
    if (s_active_checkpoint.checkpoint_count == 0 &&
        s_levelinf_checkpoint_config > 0 && g_active_td6_level <= 0) {
        int declared = s_levelinf_checkpoint_config;
        int n = declared;
        int src[5];
        int ci, valid = 0;
        if (declared > 7) declared = 7;
        /* CheckpointRecord holds 5; LEVELINF declares up to 7. Truncating to the
         * first 5 would drop the LAST checkpoint, which is the one on the finish
         * span -- the race would then end early, at what is really checkpoint 5
         * of 7. Keep the first four and the last instead, so the finish is always
         * the final entry. The generator only ever writes 2 or 4, so this path is
         * for hand-built LEVELINFs. */
        if (n > 5) {
            n = 5;
            for (ci = 0; ci < 4; ci++) src[ci] = s_levelinf_checkpoint_spans[ci];
            src[4] = s_levelinf_checkpoint_spans[declared - 1];
            TD5_LOG_W(LOG_TAG,
                      "LEVELINF declares %d checkpoints, record holds 5: keeping "
                      "the first 4 and the finish (span %d)",
                      declared, src[4]);
        } else {
            for (ci = 0; ci < n; ci++) src[ci] = s_levelinf_checkpoint_spans[ci];
        }
        for (ci = 0; ci < n; ci++) {
            if (src[ci] > 0) valid++;
        }
        if (valid == n && n > 0) {
            /* Packed 8.8: hi byte = whole seconds, lo 0x3B matches every shipped
             * record. Generous by default -- a generated track is 1800 spans and
             * nobody has pace notes for it, and a too-short timer turns the fix
             * into a different "the race ended by itself" bug. */
            int init_secs  = td5_env_int("TD5RE_AUTOTRACK_CP_TIME",  120, 10, 250);
            int bonus_secs = td5_env_int("TD5RE_AUTOTRACK_CP_BONUS",  45, 0,  250);
            memset(&s_active_checkpoint, 0, sizeof(s_active_checkpoint));
            s_active_checkpoint.checkpoint_count = (uint16_t)n;
            s_active_checkpoint.initial_time =
                (uint16_t)(((init_secs & 0xFF) << 8) | 0x3B);
            for (ci = 0; ci < n; ci++) {
                s_active_checkpoint.checkpoints[ci].span_threshold =
                    (uint16_t)src[ci];
                /* The LAST LEVELINF checkpoint IS the finish line on a
                 * point-to-point track (the generator places it on
                 * tg_finish_span and puts the gantry there), so it grants no
                 * time -- same convention as every shipped record, whose last
                 * entry has bonus 0. */
                s_active_checkpoint.checkpoints[ci].time_bonus =
                    (ci == n - 1) ? 0 : (uint16_t)((bonus_secs & 0xFF) << 8);
            }
            TD5_LOG_I(LOG_TAG,
                      "Checkpoint record from LEVELINF: track=%d count=%d "
                      "spans=%d,%d,%d,%d,%d initial=%ds bonus=%ds/cp",
                      g_td5.track_index, n,
                      s_levelinf_checkpoint_spans[0], s_levelinf_checkpoint_spans[1],
                      s_levelinf_checkpoint_spans[2], s_levelinf_checkpoint_spans[3],
                      s_levelinf_checkpoint_spans[4], init_secs, bonus_secs);
        } else {
            /* Declared N checkpoints but did not fill N spans: refusing to
             * synthesize is right -- a partial record would finish the race at
             * span 0. Loud, because this leaves the race unfinishable. */
            TD5_LOG_W(LOG_TAG,
                      "LEVELINF declares %d checkpoints but only %d have a span; "
                      "track=%d has NO finish condition",
                      s_levelinf_checkpoint_config, valid, g_td5.track_index);
        }
    }

    /* [round F FD] AUTO TRACK (and any registry point-to-point track) checkpoint timer. Such a track finishes on
     * its registry span (s_td6_finish_span > 0), and that finish branch of advance_pending_finish_state returns
     * before the LEVELINF checkpoint crossing, so the record built above never counted a checkpoint: with
     * CHECKPOINT TIMERS on, no time was ever added and every race ended at the initial 120 s (x1.1 at tier 1).
     * Give it what the TD6 tracks have: the intermediate LEVELINF checkpoints (all but the last, which is the
     * finish line) become drive-through spans (s_td6_cp_spans, registered on the same basis as the finish) and
     * the budget is sized from the road between them with the TD6 helper (cp_sized_budget: 120 ms per 1000
     * units, +30 s on the first stretch, each 10..212 s). The finish stays the record's last entry (bonus 0) so
     * the minimap keeps its marker. In reverse the forward spans are mirrored onto STRIPB like the TD6 ones.
     * The timer itself still obeys the option (g_special_encounter, Step 21): with CHECKPOINT TIMERS off the
     * spans only record splits. No timer on a circuit (stock rule). TD5RE_AUTOTRACK_CP_SIZED=0 = the old record
     * (no crossings counted). */
    s_auto_cp_active = 0;
    if (g_active_td6_level <= 0 && s_td6_finish_span > 0 && !g_track_is_circuit &&
        s_active_checkpoint.checkpoint_count >= 2 && td5_env_flag_on("TD5RE_AUTOTRACK_CP_SIZED")) {
        const int ring  = td5_track_get_ring_length();
        const int start = g_td5.track_start_span_index;
        int nrec = (int)s_active_checkpoint.checkpoint_count, sp[5], sized_secs[6], m = 0, i, j;
        if (nrec > 5) nrec = 5;
        for (i = 0; i < nrec - 1; i++) {            /* the last record entry is the finish line */
            int v = (int)s_active_checkpoint.checkpoints[i].span_threshold;
            if (g_td5.reverse_direction && ring > 1) v = ring - 1 - v;
            if (v > start && v < s_td6_finish_span && m < 4) sp[m++] = v;
        }
        for (i = 1; i < m; i++) {                   /* ascending: the order a driver meets them */
            int v = sp[i];
            for (j = i - 1; j >= 0 && sp[j] > v; j--) sp[j + 1] = sp[j];
            sp[j + 1] = v;
        }
        if (m > 0) {
            int init = cp_sized_budget(sp, m, s_td6_finish_span, "AUTO", sized_secs);
            memset(&s_active_checkpoint, 0, sizeof(s_active_checkpoint));
            s_active_checkpoint.checkpoint_count = (uint16_t)(m + 1);
            s_active_checkpoint.initial_time     = (uint16_t)(((init & 0xFF) << 8) | 0x3B);
            for (i = 0; i < m; i++) {
                s_active_checkpoint.checkpoints[i].span_threshold = (uint16_t)sp[i];
                s_active_checkpoint.checkpoints[i].time_bonus     = (uint16_t)((sized_secs[i + 1] & 0xFF) << 8);
                s_td6_cp_spans[i] = sp[i];
            }
            s_active_checkpoint.checkpoints[m].span_threshold = (uint16_t)s_td6_finish_span;
            s_active_checkpoint.checkpoints[m].time_bonus     = 0;
            s_td6_cp_count = m;
            s_auto_cp_active = 1;
            TD5_LOG_I(LOG_TAG, "AUTO checkpoint timer sized: track=%d rev=%d checkpoints %d,%d,%d,%d finish %d: "
                      "initial %d s, bonus %d,%d,%d,%d s (timer %s)", g_td5.track_index, g_td5.reverse_direction,
                      sp[0], m > 1 ? sp[1] : -1, m > 2 ? sp[2] : -1, m > 3 ? sp[3] : -1, s_td6_finish_span, init,
                      sized_secs[1], m > 1 ? sized_secs[2] : 0, m > 2 ? sized_secs[3] : 0,
                      m > 3 ? sized_secs[4] : 0, g_special_encounter ? "ON" : "off by the option or the mode");
        }
    }

    /* [#R3-7 2026-06-19] TD6 P2P checkpoint timer. TD6.exe shipped NONE for these
     * city tracks (RE-confirmed), so synthesize the TD5-format record from the
     * already-extracted TD6 checkpoint spans (s_td6_cp_spans) and force the gates
     * on. Placed AFTER the LEVELINF read (which zeroes the record when +0x08==0)
     * and BEFORE Step 21 (which seeds the timer). Values are tunable invented
     * defaults (packed hi-byte = whole seconds; lo 0x3B matches the originals). */
    int td6_cp_active = 0;
#ifndef TD5RE_RELEASE
    s_wait_all_ai = getenv("TD5RE_RACE_WAIT_ALL_AI") && getenv("TD5RE_RACE_WAIT_ALL_AI")[0] == '1';
    if (s_wait_all_ai) TD5_LOG_I(LOG_TAG, "TD5RE_RACE_WAIT_ALL_AI: the race ends when every AI car is done");
#endif
    memset(s_td6_cp_timed_out, 0, sizeof(s_td6_cp_timed_out));
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) { s_td6_cp_min_left[i] = -1; s_td6_cp_vmin[i] = 0x7FFF; }
    if (g_active_td6_level > 0 && s_td6_cp_count > 0 && td6_cp_timer_enabled() &&
        g_special_encounter == 0 && td6_cp_obey_option()) {
        /* [round Z ZF item 1] the option (or the mode) has the checkpoint timer off: no timer on
         * TD6 either, same as a stock track (no countdown digit, no time-out). */
        TD5_LOG_I(LOG_TAG, "TD6 checkpoint timer: off (cp_timers=%d gt=%d split=%d net=%d; "
                  "TD5RE_TD6_CP_OBEY_OPTION=0 = always on)", g_td5.checkpoint_timers_enabled,
                  (int)g_td5.game_type, g_td5.split_screen_mode, g_td5.network_active);
    } else if (g_active_td6_level > 0 && s_td6_cp_count > 0 && td6_cp_timer_enabled()) {
        int cp_secs    = td6_cp_time_secs();
        int bonus_secs = td6_cp_bonus_secs();
        int n = s_td6_cp_count; if (n > 5) n = 5;
        int sized_secs[6];
        int sized = td6_cp_sized();
        if (sized) {
            /* [round Z ZF item 1] stretch k = (grid -> banner 0), (banner i -> banner i+1), and the
             * last (banner n-1 -> finish). Banner i grants the stretch AFTER it. */
            const int fin  = (s_td6_finish_span > 0) ? s_td6_finish_span : td5_track_get_ring_length() - 1;
            cp_secs = cp_sized_budget(s_td6_cp_spans, n, fin, "TD6", sized_secs);
        }
        memset(&s_active_checkpoint, 0, sizeof(s_active_checkpoint));
        s_active_checkpoint.checkpoint_count = (uint16_t)n;
        s_active_checkpoint.initial_time     = (uint16_t)(((cp_secs & 0xFF) << 8) | 0x3B);
        /* [FIX checkpoint-timer 2026-06-23] On a TD6 P2P track the FINISH is a
         * SEPARATE span (s_td6_finish_span), so every synthesized banner is an
         * intermediate checkpoint that must grant time (the user reported "passing
         * a checkpoint on London doesn't add more time"). Only on a TD6 circuit
         * (no separate finish span) is the last cp the lap/finish line and so
         * bonus-less. Previously the last cp was always treated as the bonus-less
         * finish, which on London's separate-finish P2P silently dropped the 4th
         * banner's bonus even before the crossing-side bug below. */
        int last_cp_is_finish = (s_td6_finish_span <= 0);
        for (int ci = 0; ci < n; ci++) {
            int b = sized ? sized_secs[ci + 1] : bonus_secs;
            s_active_checkpoint.checkpoints[ci].span_threshold = (uint16_t)s_td6_cp_spans[ci];
            s_active_checkpoint.checkpoints[ci].time_bonus =
                (last_cp_is_finish && ci == n - 1)
                    ? 0
                    : (uint16_t)((b & 0xFF) << 8);
        }
        s_levelinf_checkpoint_config = 1;   /* enable the per-tick checkpoint watch (gate @ 6746) */
        g_special_encounter          = 1;   /* enable the timer decrement + the HUD digit */
        td6_cp_active = 1;
        TD5_LOG_I(LOG_TAG,
            "TD6 checkpoint timer synthesized: level=%d count=%d initial=%ds bonus=%s %d,%d,%d,%d,%d s "
            "(TD5RE_TD6_CP_SIZED=%d)", g_active_td6_level, n, cp_secs, sized ? "sized" : "flat",
            (int)(s_active_checkpoint.checkpoints[0].time_bonus >> 8),
            (int)(s_active_checkpoint.checkpoints[1].time_bonus >> 8),
            (int)(s_active_checkpoint.checkpoints[2].time_bonus >> 8),
            (int)(s_active_checkpoint.checkpoints[3].time_bonus >> 8),
            (int)(s_active_checkpoint.checkpoints[4].time_bonus >> 8), sized);
    }

    /* ---- Step 21: Adjust checkpoint timers by difficulty ---- */
    /* Original AdjustCheckpointTimersByDifficulty @ 0x0040A530 is called
     * per-slot from InitializeRaceVehicleRuntime @ 0x0042F140. The scaling
     * branch fires only for slot 0 (+0x375==0) so the table is mutated
     * exactly once; then actor+0x344 = *(ptr+2) executes for ALL slots
     * (scaling is not gated on player/AI). Port matches by calling
     * adjust_checkpoint_timers for every slot — the scaling itself is
     * idempotent because it reads from s_active_checkpoint.initial_time
     * which stays at the raw value. */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state == 3) continue;   /* disabled slot */
        if ((g_td5.checkpoint_timers_enabled || td6_cp_active) &&
            g_td5.track_type != TD5_TRACK_CIRCUIT) {
            adjust_checkpoint_timers(i);
        } else {
            s_metrics[i].timer_ticks = 0x7FFF;  /* disable: max timer */
        }
        /* Mirror m->timer_ticks to actor+0x344 immediately — original
         * AdjustCheckpointTimersByDifficulty @ 0x0040A530 writes directly
         * to actor+0x344 during init, not at end of first sub-tick. */
        {
            TD5_Actor *ai = td5_game_get_actor(i);
            if (ai) {
                ai->pending_finish_timer =
                    (cp_timer_unsigned() || s_metrics[i].timer_ticks > 0)
                        ? (uint16_t)s_metrics[i].timer_ticks
                        : 0;
            }
        }
    }
}

/* [GEO FREE ROAM F3] the stream's start gate draws the loading line through this */
static void roam_stream_loadscreen(const char *label)
{
    loadscreen_phase(9, label);
}

int td5_game_init_race_session(void) {
    td5_roam_stream_set_loadscreen(roam_stream_loadscreen);
    td5_roam_session_start();          /* GEO FREE ROAM: armed -> active + single-player overrides */
    init_race_modes_and_seed();
    td5_roam_apply_overrides();        /* the mode setup above may re-derive some of them */
    init_race_slot_states();
    init_race_level_and_assets();
    init_race_track_resources();
    init_race_spawn_actors();
    init_race_race_systems();
    init_race_viewports_and_hud();
    init_race_checkpoints();

    /* ---- Reset race state ---- */
    g_td5.race_end_fade_state = 0;
    s_race_end_radial_pulse_enabled = 0;  /* orig writes [0x4aaefc] @ 0x0042aaff */
    s_pause_exit_pending = 0;
    s_pause_restart_pending = 0;   /* [REWORK 2026-06-05/S15] clear stale RESTART latch */
    s_pause_endrace_confirm = 0;   /* [END RACE NOW 2026-06-30] clear stale force-finish confirm */
    s_pause_action_confirm = 0;    /* [PAUSE CONFIRM 2026-07-02] clear stale RESTART/QUIT/EXIT confirm */
    g_td5.paused = 1;              /* start paused for countdown */
    /* g_freezeHorizontalIntegration (xz_freeze) has 1 read / 0 writes in the original binary.
     * The port previously set a software flag here to gate XZ integration,
     * but the original leaves position integration active during pause and
     * relies on vel_x/vel_z staying 0 because dynamics is skipped. Dead
     * g_xz_freeze / td5_physics_set_xz_freeze kept around but no longer
     * driven — slated for cleanup. */
    s_pause_menu_active = 0;       /* clear stale pause menu from previous race */
    s_resume_countdown_ticks = 0;  /* [RESUME COUNTDOWN 2026-08-05] no stale 3-2-1 */
    s_net_pause_prev = 0;          /* [round F FA item 4] */
    s_resume_countdown_roam = 0;   /* [GEO FREE ROAM F6-B] */
    s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
    s_resume_countdown_state = 0;
    s_pause_local_slot = -1;       /* [PAUSED-BY 2026-08-05] no stale opener */
    /* [S27] Clear controller-disconnect state for the new race. */
    s_disconnect_pause_active  = 0;
    s_player_disconnected_mask = 0;
#ifndef TD5RE_RELEASE
    s_sim_loss_mask          = 0;
    s_sim_loss_race_start_ms = 0;
#endif
    s_prev_esc_state = 1;          /* suppress false ESC edge on first frame */
    s_prev_pause_act = 1;          /* suppress false PAUSE-action edge on first frame */
    s_prev_esc_frame = 1;          /* [BUG 5a] suppress false per-frame cinematic-ESC edge on first frame */
    s_replay_esc_exit = 0;         /* [BUG 5a] no pending cinematic-ESC exit at race start */
    g_td5.sim_tick_budget = 0.0f;
    g_td5.sim_time_accumulator = 0;
    g_td5.simulation_tick_counter = 0;
    g_td5.frame_prev_timestamp = td5_plat_time_ms();
    s_fade_accumulator = 0.0f;
    s_post_finish_cooldown = 0;
    s_race_end_timer_start = 0;
    s_victory_hold_start = 0;
    s_fade_ticks = 0;            /* [round Y YK] */
    s_victory_hold_ticks = -1;
    s_race_end_tick = 0;
    s_finish_position_display = 0;
    s_roam_finish_results = 0;     /* [round VE] */

    /* Reset results table */
    reset_results_table();

    /* [CAR DAMAGE 2026-06-28] Initialize per-actor health + clear deformation for
     * this race (ResetVehicleActorState does NOT touch the damage padding, so this
     * is the only initializer). Inert when [Game] CarDamage=0. Runs after actors
     * are spawned so td5_game_get_actor() returns valid pointers. */
    td5_damage_reset_race();

    /* Notify sound that race is starting */
    td5_sound_set_race_end(0);

    reset_race_countdown();
    td5_game_tickhash_race_begin();   /* [round Y YK] DEV per-tick state hash (TD5RE_TICK_HASH) */
    td5_script_race_begin();          /* [round F FF item 2] mod scripts: a fresh sandboxed state per mod */

    /* Seed camera position from the spawned player actor.
     * sim_time_accumulator starts at 0 so no sim ticks fire for the first
     * few frames — without this, g_cameraPos stays at (0,0,0) and the
     * renderer draws from the world origin (geometry invisible).
     * [FIX: camera at origin for first ~4 frames of race] */
    td5_camera_tick();
    TD5_LOG_I(LOG_TAG, "Camera seeded: pos=(%.1f, %.1f, %.1f)",
              g_cameraPos[0], g_cameraPos[1], g_cameraPos[2]);

    /* Seed prev_world_pos so the first sub-tick render interpolation pass
     * (before any sim tick has fired) lerps current->current = no jump. */
    td5_physics_seed_prev_world_pos();

    /* [CONFIRMED @ 0x00428D20 InitializeBenchmarkFrameRateCapture]:
     * orig InitializeRaceSession calls this once at race start to
     * reset the per-frame sample buffer.  Port mirrors the cadence;
     * the capture is a no-op when benchmark_active is 0 so non-
     * benchmark races pay zero cost. */
    if (g_td5.benchmark_active) {
        td5_benchmark_init_capture();
    }

    /* [GEO FREE ROAM F7] the opponents' cars are loaded: park them until a sprint asks (self-gated) */
    td5_roam_ai_session_init();
    td5_roam_traffic_session_init();   /* [GEO FREE ROAM F8] the traffic pool parked (self-gated) */
    td5_roam_cops_session_init();      /* [GEO FREE ROAM F10] the cop slots parked (self-gated) */

    TD5_LOG_I(LOG_TAG, "InitializeRaceSession: complete (%d actors)",
              g_td5.total_actor_count);

    /* [RT WARMUP 2026-08-08] Pre-warm ray tracing on the loading screen so the
     * first race frame never pays the full RT first-frame cost stack (scenery
     * feed + BLAS wave + pipeline compile) that TDR-froze the renderer on slower
     * GPUs (RTX 3070). No-op in LOW / when RT is unavailable. Runs here -- after
     * the sim/camera are seeded but before the countdown -- so it cannot perturb
     * the deterministic simulation, and the loading splash stays on screen. */
    rt_warmup_loading_pump();
    /* [round F FC item 5] Build the race's known draw PSOs now, on the loading screen, instead of on the first
     * race frames (a cold shader cache makes each one a stall). Every tier, RT or not. Render-only: no sim state.
     * TD5RE_PSO_PREWARM=0 = old. */
    {
        uint32_t t0 = td5_plat_time_ms();
        int built;
        td5_plat_fx_prewarm();   /* the FX shaders exist before their pipelines are built */
        built = td5_plat_pso_prewarm();
        TD5_LOG_I(LOG_TAG, "PSO prewarm: %d draw PSO(s) built on the loading screen in %u ms (mid-frame so far %u)",
                  built, (unsigned)(td5_plat_time_ms() - t0), td5_plat_pso_midframe_count());
        td5_plat_pso_mark();   /* what is built after this is built during the race */
    }
    /* [LOADSCREEN DETAIL] Last user of the cached splash pixels -- free them
     * here rather than at the end of each helper, so the ~20 phase frames and
     * the warmup pump all share one decode instead of one decode apiece. */
    loadscreen_release();

    /* [PORT 2026-06] Arm the first-race controller-tutorial overlay. Self-gated:
     * no-op unless enabled by config and the race is a normal local human race
     * (never network — would desync lockstep — nor cinematic/AI). While active it
     * holds the countdown (see the tick_race_countdown gates below). */
    td5_tutorial_begin_race();

    return 1;
}

/* ========================================================================
 * Race Trace Helper
 *
 * Snapshots frame / actor / view state and writes CSV rows via td5_trace.
 * Called at stage boundaries inside the race frame loop.
 * ======================================================================== */

static void td5_game_trace_stage_impl(const char *stage, unsigned int stage_bit,
                                      int ticks_this_frame)
{
    uint32_t frame = g_tick_counter;
    uint32_t sim_tick = (uint32_t)g_td5.simulation_tick_counter;

    /* Sim-tick cap — shuts the trace down AND requests a clean quit once the
     * target simulated window has been captured. Without the quit_requested
     * kick, the game keeps fast-forwarding after the trace file closes — the
     * sim loop and renderer keep going until the diff-race orchestrator's
     * CSV-stability poll fires, and with fast_forward=4 that's many extra
     * in-game seconds past the cap (the user sees the in-game timer overshoot
     * 15s and keep climbing to 1:21 etc.). Setting quit_requested makes
     * td5_game_run_race_frame exit on the next tick. */
    if (g_td5.ini.race_trace_max_sim_ticks > 0 &&
        (int)sim_tick > g_td5.ini.race_trace_max_sim_ticks) {
        static int s_trace_cap_logged = 0;
        if (!s_trace_cap_logged) {
            TD5_LOG_I(LOG_TAG,
                      "Race trace sim_tick cap reached (%d), requesting quit",
                      g_td5.ini.race_trace_max_sim_ticks);
            s_trace_cap_logged = 1;
        }
        td5_ai_line_stats_report("tick_cap");   /* [round Z ZC] DEV stats */
        td5_trace_shutdown();
        g_td5.quit_requested = 1;
        return;
    }

    /* MaxSpan cap: exit when slot 0's span_normalized reaches the threshold.
     * Used for per-slot AI benchmarking — see --SoloAISlot=N + --MaxSpan=N. */
    if (g_td5.ini.max_span > 0) {
        TD5_Actor *a0 = td5_game_get_actor(0);
        if (a0) {
            int16_t span_norm = *(int16_t *)((uint8_t *)a0 + 0x82);
            if (span_norm >= g_td5.ini.max_span) {
                static int s_max_span_logged = 0;
                if (!s_max_span_logged) {
                    TD5_LOG_I(LOG_TAG,
                              "MaxSpan cap reached (span_norm=%d >= %d), requesting quit",
                              (int)span_norm, g_td5.ini.max_span);
                    s_max_span_logged = 1;
                }
                td5_trace_shutdown();
                g_td5.quit_requested = 1;
                return;
            }
        }
    }

    if (!td5_trace_begin_frame(frame))
        return;

    /* Frame row -- one per stage call, no actor loop. */
    if (td5_trace_active(TD5_TRACE_MOD_FRAME, stage_bit)) {
        TD5_TraceFrameRow fr;
        fr.game_state           = (int)g_td5.game_state;
        fr.paused               = g_td5.paused;
        fr.pause_menu_active    = s_pause_menu_active;
        fr.fade_state           = g_td5.race_end_fade_state;
        fr.countdown_timer      = s_race_countdown_state;
        fr.sim_time_accumulator = g_td5.sim_time_accumulator;
        fr.sim_tick_budget      = g_td5.sim_tick_budget;
        fr.frame_dt             = g_td5.normalized_frame_dt;
        fr.instant_fps          = g_td5.instant_fps;
        fr.viewport_count       = g_td5.viewport_count;
        fr.split_screen_mode    = g_td5.split_screen_mode;
        fr.ticks_this_frame     = ticks_this_frame;
        td5_trace_emit_frame(frame, sim_tick, stage, &fr);
    }

    /* Per-actor rows. The actor loop only runs if at least one slot-bound
     * module is active for this stage — otherwise we skip the actor->bytes
     * casts entirely. */
    int any_slot_module =
        td5_trace_active(TD5_TRACE_MOD_POSE,     stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_MOTION,   stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_TRACK,    stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_CONTROLS, stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_PROGRESS, stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_ROTATION, stage_bit) ||
        td5_trace_active(TD5_TRACE_MOD_DRIVER,   stage_bit);

    if (any_slot_module) {
        for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            if (!td5_trace_selected_slot(i))
                continue;
            if (s_slot_state[i].state == 3)
                continue;  /* disabled */

            TD5_Actor *actor = td5_game_get_actor(i);
            if (!actor) continue;
            uint8_t *a = (uint8_t *)actor;

            if (td5_trace_active(TD5_TRACE_MOD_POSE, stage_bit)) {
                TD5_TracePoseRow r;
                r.slot       = i;
                r.world_x    = actor->world_pos.x;
                r.world_y    = actor->world_pos.y;
                r.world_z    = actor->world_pos.z;
                r.ang_roll   = actor->angular_velocity_roll;
                r.ang_yaw    = actor->angular_velocity_yaw;
                r.ang_pitch  = actor->angular_velocity_pitch;
                r.disp_roll  = actor->display_angles.roll;
                r.disp_yaw   = actor->display_angles.yaw;
                r.disp_pitch = actor->display_angles.pitch;
                td5_trace_emit_pose(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_MOTION, stage_bit)) {
                TD5_TraceMotionRow r;
                r.slot       = i;
                r.vel_x      = actor->linear_velocity_x;
                r.vel_y      = actor->linear_velocity_y;
                r.vel_z      = actor->linear_velocity_z;
                r.long_speed = actor->longitudinal_speed;
                r.lat_speed  = actor->lateral_speed;
                r.front_slip = actor->front_axle_slip_excess;
                r.rear_slip  = actor->rear_axle_slip_excess;
                td5_trace_emit_motion(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_TRACK, stage_bit)) {
                TD5_TraceTrackRow r;
                r.slot               = i;
                r.span_raw           = *(int16_t *)(a + 0x080);
                r.span_norm          = *(int16_t *)(a + 0x082);
                r.span_accum         = *(int16_t *)(a + 0x084);
                r.span_high          = *(int16_t *)(a + 0x086);
                r.track_contact_flag = actor->track_contact_flag;
                r.wheel_contact_mask = actor->damage_lockout;
                /* [A/B harness] distance to the nearer rail (track units) by
                 * projecting the car onto this span's left->right rail axis.
                 * <0 = off the rail span / geometry unavailable. Works for any
                 * AI mode (reads only the actor position + track geometry). */
                r.wall_clear = -1;
                {
                    int lx, lz, rx, rz;
                    /* [FORK KINDS 2026-09-06] Measure against the span the car is
                     * PHYSICALLY on. span_norm is the normalized main-ring index;
                     * on a branch corridor (span_raw >= ring) it names the main
                     * road beside the corridor, so the clearance came out as
                     * minus the corridor's bow and read as an off-road car. */
                    int phys = (int)r.span_raw;
                    if (phys < 0 || phys >= td5_track_get_span_count()) phys = (int)r.span_norm;
                    if (td5_track_get_span_route_frame(phys, &lx, &lz, &rx, &rz)) {
                        double axx = (double)(rx - lx), axz = (double)(rz - lz);
                        double len = sqrt(axx * axx + axz * axz);
                        if (len > 1.0) {
                            double cxx = (double)(actor->world_pos.x >> 8) - (double)lx;
                            double czz = (double)(actor->world_pos.z >> 8) - (double)lz;
                            double t = (cxx * axx + czz * axz) / len;   /* along axis */
                            double clr = (t < len - t) ? t : (len - t); /* to nearer rail */
                            r.wall_clear = (int32_t)clr;
                        }
                    }
                }
                td5_trace_emit_track(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_CONTROLS, stage_bit)) {
                TD5_TraceControlsRow r;
                r.slot         = i;
                r.slot_state   = s_slot_state[i].state;
                r.steering_cmd = actor->steering_command;
                r.engine_speed = actor->engine_speed_accum;
                r.current_gear = actor->current_gear;
                r.vehicle_mode = actor->vehicle_mode;
                td5_trace_emit_controls(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_ROTATION, stage_bit)) {
                TD5_TraceRotationRow r;
                r.slot          = i;
                r.ang_vel_roll  = actor->angular_velocity_roll;
                r.ang_vel_yaw   = actor->angular_velocity_yaw;
                r.ang_vel_pitch = actor->angular_velocity_pitch;
                r.euler_roll    = actor->euler_accum.roll;
                r.euler_yaw     = actor->euler_accum.yaw;
                r.euler_pitch   = actor->euler_accum.pitch;
                r.disp_roll     = actor->display_angles.roll;
                r.disp_yaw      = actor->display_angles.yaw;
                r.disp_pitch    = actor->display_angles.pitch;
                /* +0x37C is NEW airborne mask post-D2 fix; +0x37D is OLD/prev. */
                r.wcb           = actor->wheel_contact_bitmask;
                r.scf           = actor->surface_contact_flags;
                r.vmode         = actor->vehicle_mode;
                r.afc           = actor->airborne_frame_counter;
                r.world_y       = actor->world_pos.y;
                r.vel_y         = actor->linear_velocity_y;
                td5_trace_emit_rotation(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_DRIVER, stage_bit)) {
                /* Command outputs per slot (speed, steering, throttle, brake, slip).
                 * [round Z ZC] owned / target_speed / rec_state belonged to the
                 * retired DRIVER model and read 0; the columns stay for old tools. */
                TD5_TraceDriverRow r;
                r.slot         = i;
                r.ai_mode      = td5_ai_mode();
                r.owned        = 0;
                r.target_speed = 0;
                r.long_speed   = actor->longitudinal_speed;
                r.steering_cmd = actor->steering_command;
                r.throttle_cmd = actor->encounter_steering_cmd;
                r.brake_flag   = actor->brake_flag;
                r.rec_state    = 0;
                r.rear_slip    = actor->rear_axle_slip_excess;
                td5_trace_emit_driver(frame, sim_tick, stage, &r);
            }

            if (td5_trace_active(TD5_TRACE_MOD_PROGRESS, stage_bit)) {
                TD5_TraceProgressRow r;
                r.slot                     = i;
                r.race_position            = TD5_ACTOR_AT(a)->race_position;
                r.finish_time              = actor->finish_time;
                r.accum_distance           = actor->accumulated_distance;
                r.pending_finish_timer     = actor->pending_finish_timer;
                r.metric_checkpoint_index  = s_metrics[i].checkpoint_index;
                r.metric_checkpoint_mask   = s_metrics[i].checkpoint_bitmask;
                r.metric_normalized_span   = s_metrics[i].normalized_span;
                r.metric_timer_ticks       = s_metrics[i].timer_ticks;
                r.metric_display_position  = s_metrics[i].display_position;
                r.metric_speed_bonus       = s_metrics[i].speed_bonus;
                r.metric_top_speed         = s_metrics[i].top_speed;
                td5_trace_emit_progress(frame, sim_tick, stage, &r);
            }
        }
    }

    /* [round Y YB] Route-state rows for EVERY active slot (racers + traffic). */
    if (td5_trace_active(TD5_TRACE_MOD_AIROUTE, stage_bit)) {
        int total = td5_game_get_total_actor_count();
        if (total > TD5_MAX_TOTAL_ACTORS) total = TD5_MAX_TOTAL_ACTORS;
        for (int i = 0; i < total; i++) {
            TD5_Actor *actor;
            TD5_TraceAiRouteRow r;
            int32_t f[4];
            if (!td5_trace_selected_slot(i)) continue;
            if (i < g_traffic_slot_base && s_slot_state[i].state == 3) continue;   /* disabled racer */
            actor = td5_game_get_actor(i);
            if (!actor) continue;
            td5_ai_trace_route_fields(i, f);
            r.slot           = i;
            r.span_raw       = actor->track_span_raw;
            r.span_norm      = *(int16_t *)((uint8_t *)actor + 0x082);
            r.fwd_comp       = f[0];
            r.track_progress = f[1];
            r.offset_bias    = f[2];
            r.selector       = (int)f[3];
            r.world_x        = actor->world_pos.x;
            r.world_y        = actor->world_pos.y;
            r.world_z        = actor->world_pos.z;
            r.disp_yaw       = actor->display_angles.yaw;
            td5_trace_emit_airoute(frame, sim_tick, stage, &r);
        }
    }

    /* View rows */
    if (td5_trace_active(TD5_TRACE_MOD_VIEW, stage_bit)) {
        for (int vp = 0; vp < g_td5.viewport_count && vp < TD5_MAX_VIEWPORTS; vp++) {
            TD5_TraceViewRow r;
            r.view_index   = vp;
            r.actor_slot   = g_actorSlotForView[vp];
            r.cam_world_x  = g_camWorldPos[vp][0];
            r.cam_world_y  = g_camWorldPos[vp][1];
            r.cam_world_z  = g_camWorldPos[vp][2];
            td5_trace_emit_view(frame, sim_tick, stage, &r);
        }
    }

    /* Camera rows: the per-TICK solved pose (deterministic; see td5_trace.h) */
    if (td5_trace_active(TD5_TRACE_MOD_CAMERA, stage_bit)) {
        for (int vp = 0; vp < g_td5.viewport_count && vp < TD5_MAX_VIEWPORTS; vp++) {
            TD5_TraceCameraRow r;
            int eye[3], bm, cl;
            r.pose_valid     = td5_camera_get_tick_pose(vp, eye, &bm, &cl);
            r.view_index     = vp;
            r.actor_slot     = g_actorSlotForView[vp];
            r.build_mode     = bm;
            r.eye_car_locked = cl;
            r.preset_mode    = g_raceCameraPresetMode[vp];
            r.eye_x = eye[0]; r.eye_y = eye[1]; r.eye_z = eye[2];
            td5_trace_emit_camera(frame, sim_tick, stage, &r);
        }
    }

    /* Sound rows: sim-event-driven siren state per racer slot (deterministic;
     * frame-paced mixer pitch/volume deliberately excluded -- td5_trace.h) */
    if (td5_trace_active(TD5_TRACE_MOD_SOUND, stage_bit)) {
        int any = td5_sound_siren_is_enabled();
        for (int slot = 0; slot < 6; slot++) {
            TD5_TraceSoundRow r;
            r.slot      = slot;
            r.cop_siren = td5_sound_cop_siren_is_on(slot);
            r.any_siren = any;
            td5_trace_emit_sound(frame, sim_tick, stage, &r);
        }
    }
}

/* Map stage strings to bitmask + dispatch. Each call site below the FSM
 * uses the string + bit pair so the gate is computed once per stage. */
static void td5_game_trace_stage(const char *stage, int ticks_this_frame)
{
    /* Profiler hook: attribute the time since the previous stage to this stage
     * name (zone "post_physics" = the physics phase, etc.). ~zero cost when the
     * profiler is disabled. */
    td5_profile_mark(stage);

    unsigned int stage_bit = 0;
    if      (!strcmp(stage, "frame_begin"))   stage_bit = TD5_TRACE_STG_FRAME_BEGIN;
    else if (!strcmp(stage, "pre_physics"))   stage_bit = TD5_TRACE_STG_PRE_PHYSICS;
    else if (!strcmp(stage, "post_physics"))  stage_bit = TD5_TRACE_STG_POST_PHYSICS;
    else if (!strcmp(stage, "post_ai"))       stage_bit = TD5_TRACE_STG_POST_AI;
    else if (!strcmp(stage, "post_track"))    stage_bit = TD5_TRACE_STG_POST_TRACK;
    else if (!strcmp(stage, "post_camera"))   stage_bit = TD5_TRACE_STG_POST_CAMERA;
    else if (!strcmp(stage, "post_progress")) stage_bit = TD5_TRACE_STG_POST_PROGRESS;
    else if (!strcmp(stage, "frame_end"))     stage_bit = TD5_TRACE_STG_FRAME_END;
    else if (!strcmp(stage, "pause_menu"))    stage_bit = TD5_TRACE_STG_PAUSE_MENU;
    else if (!strcmp(stage, "countdown"))     stage_bit = TD5_TRACE_STG_COUNTDOWN;
    else                                      stage_bit = TD5_TRACE_STG_ALL;
    td5_game_trace_stage_impl(stage, stage_bit, ticks_this_frame);
}

/* ========================================================================
 * RunRaceFrame (0x42B580)
 *
 * Fixed-timestep simulation loop + render pipeline + audio tick.
 * Returns 0 = racing continues, 1 = race over (fade complete).
 * ======================================================================== */

/* ---- Photo-booth carpic capture (offline preview generation, dev only) ----
 * When --PhotoBoothCar is active, frame the car at two angles (a 3/4 view and a
 * pure side), grab each composited frame via the backend readback, write them as
 * raw PNGs into the car's asset dir, then quit so the generator does the next
 * car. re/tools/td6_photobooth.py crops by chroma + stacks the two into
 * carpic0..3.png. Angles/distance are env-tunable (TD5RE_PB_*) for dialing-in. */
extern int  stbi_write_png(const char *f, int w, int h, int comp, const void *data, int stride);

static float pb_env_f(const char *name, float def) {
    const char *v = getenv(name);
    return (v && v[0]) ? (float)atof(v) : def;
}
static void pb_write_frame(const char *code, char tag) {
    unsigned char *px; int w, h;
    if (!Backend_GetCapture(&px, &w, &h)) return;
    unsigned char *rgb = (unsigned char *)malloc((size_t)w * h * 3);
    if (!rgb) return;
    for (int i = 0; i < w * h; i++) {       /* BGRA -> RGB */
        rgb[i*3+0] = px[i*4+2];
        rgb[i*3+1] = px[i*4+1];
        rgb[i*3+2] = px[i*4+0];
    }
    char path[256];
    snprintf(path, sizeof(path), "re/assets/cars/%s/_pb_%c.png", code, tag);
    stbi_write_png(path, w, h, 3, rgb, w * 3);
    free(rgb);
    TD5_LOG_I(LOG_TAG, "photobooth: wrote %s (%dx%d)", path, w, h);
}
static void td5_photobooth_tick(void) {
    if (!td5_render_photobooth_active()) return;
    static char code[16] = {0};
    if (!code[0]) {
        const char *zip = td5_asset_get_player_override_zip();   /* "cars/<code>.zip" */
        if (!zip) return;
        const char *p = strrchr(zip, '/'); p = p ? p + 1 : zip;
        int n = 0; while (p[n] && p[n] != '.' && n < 15) { code[n] = p[n]; n++; }
        code[n] = '\0';
    }
    float dist = pb_env_f("TD5RE_PB_DIST", 1900.0f);

    /* Derive the car's world heading from its orientation matrix so the booth
     * angles are RELATIVE to where the nose actually points — the car spawns
     * with a few degrees of yaw, so a fixed absolute azimuth leaves the "side"
     * shot slightly off-perpendicular (you can see a sliver of the back). The
     * car's local forward (+Z) maps to world (m[2], m[8]); the azimuth that
     * places the camera directly in front of the nose is atan2(m[2], m[8])
     * (matches apply_inspection_camera's offset = (sin az, *, cos az)). */
    float front_az = 0.0f;
    {
        TD5_Actor *pa = td5_game_get_actor(0);
        if (pa) {
            const float *m = pa->rotation_matrix.m;
            front_az = atan2f(m[2], m[8]) * (180.0f / 3.14159265358979f);
        }
    }
    /* Offsets are measured from front_az (0 = dead-on nose):
     *   A = front-3/4 hero  (+45 -> front + one flank), EL 5 = ~mid-car height
     *       so the roof is nearly edge-on (user-approved framing).
     *   B = pure side       (+90 -> camera square to the door, level). */
    float azA = front_az + pb_env_f("TD5RE_PB_AOFS", 45.0f), elA = pb_env_f("TD5RE_PB_EL_A", 5.0f);
    float azB = front_az + pb_env_f("TD5RE_PB_BOFS", 90.0f), elB = pb_env_f("TD5RE_PB_EL_B", 0.0f);

    static int logged = 0;
    if (!logged) { logged = 1;
        TD5_LOG_I(LOG_TAG, "photobooth: front_az=%.1f -> azA=%.1f azB=%.1f", front_az, azA, azB);
    }

    /* [round TA 2026-11-08] POSE SWEEP: TD5RE_PB_SWEEP="aofs,el,dist;aofs,el,dist;..."
     * captures one frame per pose (re/assets/cars/<code>/_pb_sNN.png) in ONE launch,
     * then quits. Used by re/tools/td5_carpic_patmap.py to find the booth camera
     * that reproduces an ORIGINAL TD5 carpic photo, so the menu paint-pattern map
     * (carpicpat0.png) can be rendered through that camera. Offsets are relative
     * to front_az like TD5RE_PB_AOFS/BOFS. Dev tool only. */
    {
        static int sw_init = 0, sw_n = 0, sw_i = 0, sw_st = 0, sw_fc = 0;
        static float sw_pose[160][3];
        if (!sw_init) {
            sw_init = 1;
            const char *sp = getenv("TD5RE_PB_SWEEP");
            while (sp && *sp && sw_n < 160) {
                float a = 0, e = 0, d = 0;
                if (sscanf(sp, "%f,%f,%f", &a, &e, &d) == 3) {
                    sw_pose[sw_n][0] = a; sw_pose[sw_n][1] = e; sw_pose[sw_n][2] = d; sw_n++;
                }
                sp = strchr(sp, ';');
                if (sp) sp++;
            }
            if (sw_n) TD5_LOG_I(LOG_TAG, "photobooth: sweep of %d poses", sw_n);
        }
        if (sw_n) {
            sw_fc++;
            if (sw_st == 0) {          /* hold pose sw_i, then grab */
                td5_render_set_inspect_cam(1, front_az + sw_pose[sw_i][0], sw_pose[sw_i][1],
                                           sw_pose[sw_i][2], 0);
                if (sw_fc > (sw_i == 0 ? 50 : 12)) { Backend_RequestCapture(); sw_st = 1; }  /* readback lags a few presents */
            } else if (sw_st == 1) {   /* captured last present -> save, next pose */
                unsigned char *px; int w, h;
                if (!Backend_GetCapture(&px, &w, &h)) {
                    sw_st = 0; sw_fc = 0;   /* readback not ready: grab this pose again */
                    return;
                }
                {
                    unsigned char *rgb = (unsigned char *)malloc((size_t)w * h * 3);
                    if (rgb) {
                        for (int i = 0; i < w * h; i++) {
                            rgb[i*3+0] = px[i*4+2]; rgb[i*3+1] = px[i*4+1]; rgb[i*3+2] = px[i*4+0];
                        }
                        char path[256];
                        snprintf(path, sizeof(path), "re/assets/cars/%s/_pb_s%02d.png", code, sw_i);
                        stbi_write_png(path, w, h, 3, rgb, w * 3);
                        free(rgb);
                    }
                }
                sw_i++; sw_fc = 0;
                if (sw_i >= sw_n) {
                    TD5_LOG_I(LOG_TAG, "photobooth: sweep done for '%s' (%d poses), quitting", code, sw_n);
                    g_td5.quit_requested = 1;
                    sw_st = 2;
                } else {
                    sw_st = 0;
                }
            }
            return;
        }
    }

    static int st = 0, fc = 0;
    fc++;
    switch (st) {
    case 0:  /* hold angle A until the scene settles, then request a grab */
        td5_render_set_inspect_cam(1, azA, elA, dist, 0);
        if (fc > 50) { Backend_RequestCapture(); st = 1; }
        break;
    case 1:  /* angle A captured last present -> save it, switch to angle B */
        pb_write_frame(code, 'a');
        td5_render_set_inspect_cam(1, azB, elB, dist, 0);
        fc = 0; st = 2;
        break;
    case 2:  /* hold angle B, then grab */
        if (fc > 20) { Backend_RequestCapture(); st = 3; }
        break;
    case 3:  /* save B and quit */
        pb_write_frame(code, 'b');
        TD5_LOG_I(LOG_TAG, "photobooth: done for '%s', quitting", code);
        g_td5.quit_requested = 1;
        st = 4;
        break;
    default: break;
    }
}

/* ========================================================================
 * Network lockstep input sync (S10)
 *
 * Mirrors the original PollRaceSessionInput network branch (0x0042C470):
 * once per rendered frame, sample the local player's input, exchange it through
 * the deterministic lockstep barrier (host merges all slots + broadcasts; client
 * submits its slot + receives the merged frame), then write the host-merged
 * authoritative input for all racer slots back into the input store so every
 * substep this frame uses identical bits. The client also adopts the host's
 * authoritative frame dt and corrects this frame's sim-time accumulator to it,
 * so all machines advance the simulation by the same number of ticks. Only input
 * bitmasks + dt cross the wire, so the simulation stays bit-identical.
 *
 * Returns 1 if the barrier failed (timeout/disconnect): the local slot's ESCAPE
 * bit is set so the race falls through to its normal quit/fade path.
 * ======================================================================== */
static int s_net_pause_round;  /* [S31] merged NET_PAUSE present this round  */
static int s_net_pause_slot;   /* first REMOTE slot pausing (-1 = none/local) */

/* [round F FA item 4] TD5RE_NET_RESUME_COUNTDOWN (default 1): when a net pause ends,
 * every peer holds the field for the same 3-2-1 (TD5_RESUME_COUNTDOWN_TICKS sim
 * ticks, one lockstep round each) before GO. 0 = resume at once (old). */
static int net_resume_countdown_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_RESUME_COUNTDOWN", 1, 0, 1);
    return v;
}

/* [round F FA] Pause-menu race actions over the net (TD5RE_NET_RELIABLE): the
 * request rides this player's lockstep input until the host stamps it into a
 * merged round; EVERY peer applies it when it consumes that round, on the same
 * tick. While a request waits, this player's pause bit stays set so the field
 * stays frozen and no resume 3-2-1 starts in between. s_net_action_quit: the
 * requester picked QUIT TO MENU (it leaves to the menu, the others go to the
 * lobby). */
static int s_net_action_wait;
static int s_net_action_quit;

static int net_actions_reliable(void)
{
    return g_td5.network_active && td5_net_is_active() &&
           td5_env_flag_on("TD5RE_NET_RELIABLE");
}

/* Apply the action the round that just completed carries (identical on every peer). */
static void net_apply_round_action(void)
{
    uint32_t arg = 0;
    int act = td5_net_take_round_action(&arg);
    if (!act) return;
    if (s_pause_exit_pending || s_pause_lobby_pending || s_pause_restart_pending) return;
    s_net_action_wait = 0;
    s_pause_menu_active = 0;
    s_pause_endrace_confirm = 0;
    TD5_LOG_I(LOG_TAG, "NET ACTION: %s at sim tick %d",
              act == TD5_NET_ACTION_RESTART ? "RESTART" :
              act == TD5_NET_ACTION_LOBBY   ? "BACK TO LOBBY" : "END RACE",
              (int)g_td5.simulation_tick_counter);
    if (act == TD5_NET_ACTION_RESTART) {
        td5_net_update_race_seed(arg);
        s_pause_restart_pending = 1;
        td5_game_begin_fade_out(0);
    } else if (act == TD5_NET_ACTION_LOBBY) {
        TD5_Actor *pl = td5_game_local_player_actor();
        s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
        if (s_net_action_quit) s_pause_exit_pending = 1;   /* the quitter goes to the menu */
        else                   s_pause_lobby_pending = 1;
        td5_game_begin_fade_out(0);
    } else if (act == TD5_NET_ACTION_ENDRACE) {
        td5_game_force_finish_race();
    }
    s_net_action_quit = 0;
}

#ifndef TD5RE_RELEASE
/* [round F FA] DEV: TD5RE_NET_TEST_ACTION="slot:round:code" makes that net slot ask
 * for race action `code` (TD5_NET_ACTION_*) when its next input is for `round`. */
static void net_test_action_tick(int local)
{
    static int parsed = 0, ts = -1, tc = 0, done = 0;
    static unsigned tr = 0;
    if (!parsed) {
        const char *e = getenv("TD5RE_NET_TEST_ACTION");
        parsed = 1;
        if (e && sscanf(e, "%d:%u:%d", &ts, &tr, &tc) != 3) ts = -1;
    }
    if (done || ts != local || td5_net_current_round() < tr) return;
    done = 1;
    if (td5_net_request_race_action(tc)) {
        s_net_action_wait = 1;
        TD5_LOG_I(LOG_TAG, "TEST ACTION: slot %d asks for race action %d at round %u",
                  local, tc, (unsigned)td5_net_current_round());
    }
}
#endif

/* [round F FA item 4] Derive this round's pause state from the MERGED bits (the
 * same on every machine), log the transitions and arm the resume countdown when
 * the pause ends. A paused player who is dropped from the lockstep merges as 0,
 * so their pause ends there and the rest race on after the countdown. */
static void net_pause_update(const uint32_t *bits, int local)
{
    int i;
    s_net_pause_round = 0;
    s_net_pause_slot  = -1;
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) {
        if (bits[i] & (uint32_t)TD5_INPUT_NET_PAUSE) {
            if (!s_net_pause_round)
                TD5_LOG_D(LOG_TAG, "net pause held by slot %d", i);
            s_net_pause_round = 1;
            if (i != local && s_net_pause_slot < 0)
                s_net_pause_slot = i;
        }
    }
    if (s_net_pause_round != s_net_pause_prev) {
        int who = -1;
        for (i = 0; i < TD5_NET_MAX_PLAYERS && who < 0; i++)
            if (bits[i] & (uint32_t)TD5_INPUT_NET_PAUSE) who = i;
        if (s_net_pause_round) {
            TD5_LOG_I(LOG_TAG, "NET PAUSE: on at sim tick %d by slot %d",
                      (int)g_td5.simulation_tick_counter, who);
            /* a pause during the 3-2-1 restarts it when this pause ends */
            if (s_resume_countdown_ticks > 0 && !s_resume_countdown_roam) {
                s_resume_countdown_ticks = 0;
                s_resume_countdown_state = 0;
                set_countdown_indicator_state(0);
            }
        } else {
            int arm = net_resume_countdown_on() && s_post_finish_cooldown == 0 &&
                      s_race_countdown_state == 0 && g_cameraTransitionActive == 0;
            TD5_LOG_I(LOG_TAG, "NET PAUSE: off at sim tick %d%s", (int)g_td5.simulation_tick_counter,
                      arm ? " -> resume countdown" : "");
            if (arm) {
                s_resume_countdown_ticks     = TD5_RESUME_COUNTDOWN_TICKS;
                s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
                s_resume_countdown_state     = 0;
                s_resume_countdown_roam      = 0;
                td5_sound_set_sfx_muted(1);   /* GO (tick_resume_countdown) restores audio */
                td5_sound_set_paused(1);
            }
        }
        s_net_pause_prev = s_net_pause_round;
    }
}

/* HUD query: a REMOTE player is holding the race paused and no local menu is
 * covering the screen -> draw the "PAUSED BY <name>" overlay. */
int td5_game_net_remote_pause_slot(void)
{
    if (!g_td5.network_active || !s_net_pause_round || s_pause_menu_active)
        return -1;
    return s_net_pause_slot;
}

/* [S31] The actor whose finishing position the LOCAL player cares about:
 * slot 0 in local play, but the machine's own net slot in a network race
 * (on a client, actor 0 is the HOST -- capturing it showed the host's
 * position in the fade digit / "last position" after BACK TO LOBBY). */
static TD5_Actor *td5_game_local_player_actor(void)
{
    int slot = 0;
    if (g_td5.network_active) {
        slot = td5_net_local_slot();
        if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS)
            slot = 0;
    }
    return td5_game_get_actor(slot);
}

/* [#5 2026-06-19] Decouple render from the lockstep barrier. When ON (default),
 * the network input exchange runs once per 30 Hz SIM TICK (inside the fixed-step
 * loop) instead of once per RENDER FRAME, so render frames that drain no tick
 * skip the blocking peer-wait and free-run at the monitor refresh rate. The sim
 * stays a deterministic 30 Hz lockstep: each tick is one mutual round, so both
 * peers keep an identical round/tick count (the handshake itself matches them,
 * which is why the per-frame dt-correction is unneeded in this path). Set
 * TD5RE_NET_RENDER_DECOUPLE=0 to revert to the legacy once-per-frame exchange
 * (race capped at the lockstep round-trip rate). */
static int net_render_decouple_enabled(void) {
    static int init = 0, on = 1;
    if (!init) {
        /* [2026-06-19] Render-decouple via NON-BLOCKING per-tick lockstep
         * (td5_game_net_try_sync + td5_net_*_frame_nb): render free-runs at the
         * monitor rate and interpolates while the 30 Hz sim advances one tick per
         * completed round, so a 180 Hz client is no longer paced by a 60 Hz host.
         * DEFAULT ON — this is the standard netplay path now. It POLLS the peer
         * instead of stalling the render thread (the earlier blocking per-tick
         * attempt did, -> 15 fps). Set =0 ON BOTH PEERS to fall back to the legacy
         * blocking per-frame exchange (caps the client at the host's refresh) if a
         * desync ever turns up -- the two paths use different round cadences, so
         * both machines must run the same setting. */
        on = td5_env_flag_on("TD5RE_NET_RENDER_DECOUPLE");   /* default ON */
        init = 1;
        TD5_LOG_I(LOG_TAG, "Netplay render decouple: %s",
                  on ? "ON (exchange per sim tick, render free-runs)"
                     : "OFF (legacy once-per-frame exchange)");
    }
    return on;
}

#ifndef TD5RE_RELEASE
/* [round F FA] DEV: TD5RE_NET_TEST_INPUT=1 replaces this machine's net-slot
 * input with a fixed function of (lockstep round, slot), so a loopback run
 * repeats tick for tick whatever the timing, loss or jitter
 * (verify/net_loopback.py compares the tick hashes of every peer and run). */
static int net_test_input_on(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_NET_TEST_INPUT", 0, 0, 1);
        if (v) TD5_LOG_I(LOG_TAG, "net: TD5RE_NET_TEST_INPUT=1, scripted input by round");
    }
    return v;
}
static uint32_t net_test_input_bits(uint32_t round, int slot)
{
    uint32_t b = (uint32_t)TD5_INPUT_THROTTLE;
    uint32_t steer = (round + (uint32_t)slot * 37u) % 180u;
    if (steer < 30u)                      b |= (uint32_t)TD5_INPUT_STEER_LEFT;
    else if (steer >= 90u && steer < 120u) b |= (uint32_t)TD5_INPUT_STEER_RIGHT;
    if ((round + (uint32_t)slot * 11u) % 400u >= 380u) {
        b &= ~(uint32_t)TD5_INPUT_THROTTLE;
        b |= (uint32_t)TD5_INPUT_BRAKE;
    }
    /* [round F FA item 4] TD5RE_NET_TEST_PAUSE="slot:from:to[,...]" holds the pause
     * bit for those lockstep rounds (from inclusive, to exclusive) */
    {
        static int parsed = 0, n = 0;
        static int ps[4]; static uint32_t pf[4], pt[4];
        int k;
        if (!parsed) {
            const char *e = getenv("TD5RE_NET_TEST_PAUSE");
            parsed = 1;
            while (e && *e && n < 4) {
                unsigned f = 0, t = 0; int sl = -1;
                if (sscanf(e, "%d:%u:%u", &sl, &f, &t) == 3) { ps[n] = sl; pf[n] = f; pt[n] = t; n++; }
                e = strchr(e, ',');
                if (e) e++;
            }
        }
        for (k = 0; k < n; k++)
            if (ps[k] == slot && round >= pf[k] && round < pt[k])
                b |= (uint32_t)TD5_INPUT_NET_PAUSE;
    }
    return b;
}
#endif

/* apply_dt_correction: 1 = legacy once-per-frame call (the client adopts the
 * host's dt so its per-frame tick COUNT matches the host's). 0 = per-tick
 * decoupled call (one round == one tick, so the handshake already matches tick
 * counts and the accumulator fixup must be skipped). */
static int td5_game_net_sync_frame(int apply_dt_correction) {
    uint32_t bits[TD5_NET_MAX_PLAYERS];
    int local = td5_net_local_slot();
    int i, ok;
    float local_dt = g_td5.normalized_frame_dt;
    float dt = local_dt;   /* host: authoritative; client: receives host's dt */

    if (local < 0 || local >= TD5_NET_MAX_PLAYERS)
        local = 0;

    /* Sample local controller(s); the port writes the primary local player into
     * slot 0. Place that input at our assigned network slot for the exchange. */
    td5_input_poll_race_session();

    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        bits[i] = 0;
    bits[local] = td5_input_get_control_bits(0);
#ifndef TD5RE_RELEASE
    if (net_test_input_on())
        bits[local] = net_test_input_bits(td5_net_current_round(), local);
#endif

    /* [S31 PAUSE SYNC] Hold the NET_PAUSE bit while the local pause menu is
     * open. The sim freeze keys on the MERGED bit (any slot) so every machine
     * pauses and resumes on the same lockstep round -- a one-sided freeze
     * would diverge the tick counts permanently. */
    if (s_pause_menu_active)
        bits[local] |= (uint32_t)TD5_INPUT_NET_PAUSE;
    if (s_net_action_wait && td5_net_race_action_pending())   /* [round F FA] */
        bits[local] |= (uint32_t)TD5_INPUT_NET_PAUSE;
#ifndef TD5RE_RELEASE
    net_test_action_tick(local);
#endif

    /* [S31] Drain in-race ring messages: RACE_LEFT (0x17) = a peer quit the
     * race from their pause menu. Lockstep cannot continue without them, so
     * end ours through the same quit-to-menu fade. */
    {
        TD5_NetMsgType mtype;
        void *mdata;
        int msize;
        while (td5_net_receive(&mtype, &mdata, &msize)) {
            if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x19 && !s_pause_restart_pending) {
                /* [MP RESTART RE-ROLL 2026-07-04] Adopt the host's fresh
                 * restart seed (rides in bytes 4-7 of this same message)
                 * before re-init so our cop-chase/wheel-style draw matches
                 * every other peer's instead of replaying the old race. */
                if (msize >= 8) {
                    uint32_t new_seed;
                    memcpy(&new_seed, (const uint8_t *)mdata + 4, 4);
                    td5_net_update_race_seed(new_seed);
                }
                /* [S31] Host restarted the race: same fade + re-init here. */
                TD5_LOG_I(LOG_TAG, "net: host restarted the race -> re-init");
                s_pause_menu_active = 0;
                s_pause_restart_pending = 1;
                td5_game_begin_fade_out(0);
            } else if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x17 &&
                !s_pause_exit_pending && !s_pause_lobby_pending) {
                TD5_Actor *pl = td5_game_local_player_actor();
                TD5_LOG_I(LOG_TAG, "net: peer left the race -> back to lobby");
                s_pause_menu_active = 0;
                s_pause_lobby_pending = 1;   /* session stays alive */
                s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
                td5_game_begin_fade_out(0);
            } else if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x1A) {
                /* [END RACE NOW 2026-06-30] A peer force-finished the race. End
                 * ours the same way so all machines reach results together;
                 * lockstep keeps running until check_race_completion() builds the
                 * results (no leave-pending flag — this is a finish, not a quit). */
                TD5_LOG_I(LOG_TAG, "net: peer force-finished the race -> ending here too");
                s_pause_menu_active = 0;
                s_pause_endrace_confirm = 0;
                td5_game_force_finish_race();
            }
        }
    }

    /* [2026-06-19] A peer is leaving the race (back-to-lobby / quit / restart
     * pending -- set locally by our own pause menu, or just drained from a
     * peer's 0x17/0x19 above). Lockstep cannot continue, so SKIP the blocking
     * exchange and let the fade-out run. Without this the next barrier waits on
     * FRAMEs the departed peer will never send -> the client froze ~20s then
     * fell through to the MENU instead of the lobby. (The net worker also
     * SetEvents s_evt_frame_ack on 0x17/0x19 so a peer already blocked in the
     * wait wakes promptly enough to reach this drain.) */
    if (s_pause_lobby_pending || s_pause_exit_pending || s_pause_restart_pending)
        return 0;

    ok = td5_net_is_host() ? td5_net_handle_host_frame(bits, &dt)
                           : td5_net_handle_client_frame(bits, &dt);

    if (!ok) {
        bits[local] |= (uint32_t)TD5_INPUT_ESCAPE;
        td5_input_set_control_bits(local, bits[local]);
        TD5_LOG_W(LOG_TAG, "net lockstep failed (%s) -> quit to menu",
                  td5_net_is_connection_lost() ? "connection lost" : "timeout");
        /* [S31] Don't leave the player in a dead lockstep race (the old ESC
         * bit only opened the pause menu over a frozen sim): run the pause
         * QUIT TO MENU sequence directly -- fade out, release, back to the
         * frontend, where the lobby/browser screens already handle the
         * connection-lost cleanup. */
        if (!s_pause_exit_pending) {
            TD5_Actor *pl = td5_game_local_player_actor();
            s_pause_menu_active = 0;
            s_pause_exit_pending = 1;
            s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
            td5_game_begin_fade_out(0);
        }
        return 1;
    }

    /* Client adopts the host's dt; correct this frame's accumulator, which
     * update_frame_timing() already advanced by the LOCAL dt. uint32 wrap is
     * safe because the accumulator was just incremented by old_delta. */
    if (apply_dt_correction && !td5_net_is_host() && dt != local_dt) {
        uint32_t old_delta = td5_game_normalized_dt_to_accum(local_dt);
        uint32_t new_delta = td5_game_normalized_dt_to_accum(dt);
        g_td5.sim_time_accumulator += new_delta - old_delta;
        g_td5.normalized_frame_dt = dt;
    }

    /* Push host-merged authoritative input into every racer slot. */
    net_apply_slot_drivers(td5_net_dropped_mask(), "round");   /* [round G GB item 1] */
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        td5_input_set_control_bits(i, bits[i]);

    /* [S31 PAUSE SYNC] Derive this round's synced pause state from the merged
     * bits -- identical on every machine, so every machine freezes/resumes on
     * the same round. */
    net_pause_update(bits, local);   /* [round F FA item 4] */
    net_apply_round_action();        /* [round F FA] restart / lobby / end race */

    /* Mute engine/skid SFX on the machine that did NOT pause while a peer
     * holds the race frozen (the pauser's own menu handles its own mute). */
    {
        static int s_prev_net_pause;
        if (s_net_pause_round != s_prev_net_pause) {
            s_prev_net_pause = s_net_pause_round;
            if (!s_pause_menu_active)
                td5_sound_set_sfx_muted(s_net_pause_round);
        }
    }

    return 0;
}

/* [round G GB item 1] Who drives a net slot. A player dropped from the lockstep
 * (feature FA: dropped_mask, identical on every peer for the same round) hands
 * the car to the AI from that round on, and gets it back when they rejoin (the
 * host clears the bit at the takeover round). The three slot tables (this
 * module's s_slot_state, the AI's g_slot_state, the physics dispatch) flip
 * together, on every peer, at the same sim tick. A finished car stays finished.
 * TD5RE_NET_DROP_AI=0: the old behaviour (a dropped car gets no input and coasts). */

static int net_drop_ai_on(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_DROP_AI", 1, 0, 1);
    return v;
}

static void net_apply_slot_drivers(uint32_t dropped, const char *why)
{
    int i;
    if (!g_td5.network_active) return;
    if (!net_drop_ai_on()) {   /* no AI driver: only say when a dropped player is back */
        uint32_t back = s_net_drop_seen & ~dropped;
        for (i = 0; i < TD5_NET_MAX_PLAYERS && back; i++)
            if (back & (1u << i))
                TD5_LOG_I(LOG_TAG, "NET DRIVER: slot %d -> player at sim tick %d (%s; rejoin, no AI)",
                          i, (int)g_td5.simulation_tick_counter, why);
        s_net_drop_seen = dropped;
        return;
    }
    if (s_net_ai_slots && (g_td5.simulation_tick_counter % 150u) == 0u &&
        g_td5.race_end_fade_state == 0) {   /* the race's tail rounds differ per peer */
        for (i = 0; i < TD5_NET_MAX_PLAYERS && i < TD5_MAX_RACER_SLOTS; i++) {
            TD5_Actor *a = (s_net_ai_slots >> i) & 1u ? td5_game_get_actor(i) : NULL;
            if (a)
                TD5_LOG_I(LOG_TAG, "NET DRIVER: AI slot %d at sim tick %d span_high_water %d",
                          i, (int)g_td5.simulation_tick_counter, (int)a->track_span_high_water);
        }
    }
    for (i = 0; i < TD5_NET_MAX_PLAYERS && i < TD5_MAX_RACER_SLOTS; i++) {
        uint32_t bit = 1u << i;
        int want_ai = (dropped & bit) && td5_net_is_slot_active(i);
        int is_ai = (s_net_ai_slots & bit) != 0;
        int gs = s_slot_state[i].state;
        if (want_ai == is_ai || gs == 3) continue;
        if (want_ai) {
            int old_ai = td5_ai_set_slot_driver(i, 0);
            if (gs == 1) s_slot_state[i].state = 0;
            td5_physics_set_race_slot_state(i, 0);
            s_net_ai_slots |= bit;
            if (s_slot_state[i].companion_1) s_net_fin_at_drop |= bit;   /* a result from before the drop stays */
            {   /* name plate: "<name> (AI)" while the AI drives (presentation only) */
                char nm[48];
                const char *base = td5_net_get_race_slot_name(i);
                snprintf(nm, sizeof nm, TR("%s (AI)"), (base && base[0]) ? base : TR("A PLAYER"));
                td5_hud_set_player_identity(i, nm, td5_net_get_slot_display_rgb(i));
            }
            TD5_LOG_I(LOG_TAG, "NET DRIVER: slot %d -> AI at sim tick %d (%s; game state %d, ai state %d)",
                      i, (int)g_td5.simulation_tick_counter, why, gs, old_ai);
        } else {
            int old_ai = td5_ai_set_slot_driver(i, 1);
            if (gs == 0) s_slot_state[i].state = 1;
            td5_physics_set_race_slot_state(i, 1);
            s_net_ai_slots &= ~bit;
            s_net_fin_at_drop &= ~bit;
            td5_hud_set_player_identity(i, td5_net_get_race_slot_name(i), td5_net_get_slot_display_rgb(i));
            TD5_LOG_I(LOG_TAG, "NET DRIVER: slot %d -> player at sim tick %d (%s; game state %d, ai state %d)",
                      i, (int)g_td5.simulation_tick_counter, why, gs, old_ai);
        }
    }
}

/* 1 when net slot `slot` is driven by the AI after its player dropped (HUD / results). */
int td5_game_net_slot_is_ai(int slot)
{
    if (slot < 0 || slot >= 32) return 0;
    return g_td5.network_active && ((s_net_ai_slots >> slot) & 1u);
}

/* [round G GB item 1, Mariano 2026-12-06] A player who dropped and is not back
 * is DNF from the drop on: the AI keeps the car racing (so a rejoin is
 * possible), but the standings and the results rank it behind every other
 * racer and its result reads DNF. A finish from BEFORE the drop stays; a player
 * who rejoined gets their real result. TD5RE_NET_DROP_RESULT=1: the AI's
 * finish counts for the slot instead. Lockstep-safe: every input is replicated. */
static int net_drop_result_ai(void)
{
    static int v = -1;
    if (v < 0) v = td5_env_int("TD5RE_NET_DROP_RESULT", 0, 0, 1);
    return v;
}

static int net_slot_dnf(int slot)
{
    if (slot < 0 || slot >= 32 || !g_td5.network_active || net_drop_result_ai()) return 0;
    return ((s_net_ai_slots & ~s_net_fin_at_drop) >> slot) & 1u;
}

int td5_game_net_slot_dnf(int slot) { return net_slot_dnf(slot); }

/* Results: a DNF slot sits behind every other racer (stable for the rest). */
static void net_dnf_to_back(void)
{
    int n = active_racer_count(), i, k = 0, moved = 0;
    uint8_t keep[TD5_MAX_RACER_SLOTS], back[TD5_MAX_RACER_SLOTS];
    int nk = 0, nb = 0;
    if (!(s_net_ai_slots & ~s_net_fin_at_drop) || !g_td5.network_active || net_drop_result_ai()) return;
    for (i = 0; i < n; i++) {
        if (net_slot_dnf(s_race_order[i])) back[nb++] = s_race_order[i];
        else keep[nk++] = s_race_order[i];
    }
    for (i = 0; i < nk; i++) s_race_order[k++] = keep[i];
    for (i = 0; i < nb; i++) { s_race_order[k++] = back[i]; moved++; }
    for (i = 0; i < n; i++) s_results[s_race_order[i]].final_position = (int16_t)i;
    for (i = 0; i < n; i++)
        if (net_slot_dnf(s_race_order[i])) {
            s_slot_state[s_race_order[i]].companion_2 = 2;   /* DNF */
            TD5_LOG_I(LOG_TAG, "NET DNF: slot %d dropped and not back -> DNF, final position %d of %d",
                      s_race_order[i], i + 1, n);
        }
    (void)moved;
}

/* [#5 2026-06-19] Non-blocking per-tick lockstep for the DECOUPLED render path.
 * Unlike td5_game_net_sync_frame (which blocks the render thread on the peer),
 * this samples local input, exchanges ONE round non-blocking, and returns:
 *   1 = round complete (merged bits pushed to all slots; run the sim tick),
 *   0 = pending (no peer input yet -> render an interpolated frame, retry),
 *  -1 = failed (connection lost; quit-to-menu fade armed).
 * Render frames that get 0 free-run at monitor rate (g_subTickFraction holds at
 * 1.0, already clamped) while the 30 Hz sim waits for the next lockstep round. */
static int td5_game_net_try_sync(void) {
    uint32_t bits[TD5_NET_MAX_PLAYERS];
    int local = td5_net_local_slot();
    int i, r;
    float dt = g_td5.normalized_frame_dt;
    if (local < 0 || local >= TD5_NET_MAX_PLAYERS) local = 0;

    td5_input_poll_race_session();
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++) bits[i] = 0;
    bits[local] = td5_input_get_control_bits(0);
#ifndef TD5RE_RELEASE
    if (net_test_input_on())
        bits[local] = net_test_input_bits(td5_net_current_round(), local);
#endif
    if (s_pause_menu_active)
        bits[local] |= (uint32_t)TD5_INPUT_NET_PAUSE;
    if (s_net_action_wait && td5_net_race_action_pending())   /* [round F FA] */
        bits[local] |= (uint32_t)TD5_INPUT_NET_PAUSE;
#ifndef TD5RE_RELEASE
    net_test_action_tick(local);
#endif

    /* Drain in-race ring messages (peer back-to-lobby 0x17 / host restart 0x19),
     * same as td5_game_net_sync_frame. */
    {
        TD5_NetMsgType mtype;
        void *mdata;
        int msize;
        while (td5_net_receive(&mtype, &mdata, &msize)) {
            if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x19 && !s_pause_restart_pending) {
                /* [MP RESTART RE-ROLL 2026-07-04] See td5_game_net_sync_frame's
                 * matching branch for why -- adopt the host's fresh seed
                 * before re-init. */
                if (msize >= 8) {
                    uint32_t new_seed;
                    memcpy(&new_seed, (const uint8_t *)mdata + 4, 4);
                    td5_net_update_race_seed(new_seed);
                }
                s_pause_menu_active = 0;
                s_pause_restart_pending = 1;
                td5_game_begin_fade_out(0);
            } else if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x17 &&
                !s_pause_exit_pending && !s_pause_lobby_pending) {
                TD5_Actor *pl = td5_game_local_player_actor();
                s_pause_menu_active = 0;
                s_pause_lobby_pending = 1;
                s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
                td5_game_begin_fade_out(0);
            } else if (mtype == TD5_DXPDATA && mdata && msize >= 1 &&
                ((const uint8_t *)mdata)[0] == 0x1A) {
                /* [END RACE NOW 2026-06-30] Peer force-finished -> end ours too
                 * (results, not leave); lockstep continues to build results. */
                s_pause_menu_active = 0;
                s_pause_endrace_confirm = 0;
                td5_game_force_finish_race();
            }
        }
    }
    /* Race is exiting -> stop lockstepping, let the fade run (freeze fix). */
    if (s_pause_lobby_pending || s_pause_exit_pending || s_pause_restart_pending)
        return 1;

    r = td5_net_is_host() ? td5_net_host_frame_nb(bits, &dt)
                          : td5_net_client_frame_nb(bits, &dt);
    if (r == 0) {
        /* [round F FA] A round that waits long enough shows WAITING FOR
         * <name> (td5_hud_draw_net_wait_overlay); from then on ESC leaves the
         * race the same way a lost connection does. The pause menu cannot
         * open here: the sim tick that would read ESC never starts. */
        static int s_stall_esc_prev = 1;
        uint32_t who = 0;
        uint32_t stall = td5_net_stall_info(&who);
        int esc = td5_plat_input_key_pressed(0x01);
        if (stall >= (uint32_t)td5_net_wait_show_ms() && esc && !s_stall_esc_prev &&
            !s_pause_exit_pending) {
            TD5_Actor *pl = td5_game_local_player_actor();
            TD5_LOG_W(LOG_TAG, "net: player left a stalled race (waited %u ms on 0x%X) -> menu",
                      (unsigned)stall, (unsigned)who);
            s_pause_menu_active = 0;
            s_pause_exit_pending = 1;
            s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
            td5_game_begin_fade_out(0);
        }
        s_stall_esc_prev = esc;
        return 0;   /* round not ready -> render interpolated, retry next frame */
    }
    if (r < 0) {
        /* Lockstep failed -> run the quit-to-menu fade (clone of the blocking
         * path's failure handling). */
        if (!s_pause_exit_pending) {
            TD5_Actor *pl = td5_game_local_player_actor();
            s_pause_menu_active = 0;
            s_pause_exit_pending = 1;
            s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
            td5_game_begin_fade_out(0);
        }
        return -1;
    }

    /* Round complete: push host-merged authoritative input into every slot. */
    net_apply_slot_drivers(td5_net_dropped_mask(), "round");   /* [round G GB item 1] */
    if (td5_net_is_host()) {   /* [round G GB item 1] what a rejoin request is checked against */
        uint32_t fin = 0;
        for (i = 0; i < TD5_NET_MAX_PLAYERS && i < TD5_MAX_RACER_SLOTS; i++)
            if (s_slot_state[i].companion_1) fin |= 1u << i;
        td5_net_set_race_flags(s_post_finish_cooldown != 0 || g_td5.race_end_fade_state != 0, fin);
    }
    for (i = 0; i < TD5_NET_MAX_PLAYERS; i++)
        td5_input_set_control_bits(i, bits[i]);
    /* Derive this round's synced pause state from the merged bits. */
    net_pause_update(bits, local);   /* [round F FA item 4] */
    net_apply_round_action();        /* [round F FA] restart / lobby / end race */
    {   /* SFX mute on the machines that did not pause (as the blocking path) */
        static int s_prev_net_pause_nb;
        if (s_net_pause_round != s_prev_net_pause_nb) {
            s_prev_net_pause_nb = s_net_pause_round;
            if (!s_pause_menu_active && s_net_pause_round)
                td5_sound_set_sfx_muted(1);
        }
    }
    return 1;
}

/* ========================================================================
 * [S27 2026-06-05] Controller-disconnect pause + per-viewport reconnect modal
 *
 * SOURCE-PORT FEATURE. The original TD5 binary delegated all device handling to
 * M2DX/DXInput and never queried device presence, so there is no original
 * behaviour to reverse-engineer here — this is documented new code.
 *
 * Detection lives in the platform layer (td5_plat_input_joystick_is_lost): a
 * physically removed pad makes GetDeviceState fail persistently and that latches
 * a per-slot "lost" flag. Here, once per render frame, we map each active human
 * player to its device and, if a JOYSTICK player's device is gone, freeze the
 * race (g_td5.paused = 1) and remember the player so the HUD can modal that
 * player's pane. Keyboard players have no device to lose, so they are never
 * flagged (no modal). The race stays paused while ANY required player is missing
 * and resumes when the last one returns.
 * ======================================================================== */
int td5_game_device_disconnect_active(void) { return s_disconnect_pause_active; }
int td5_game_player_disconnected(int player)
{
    if (player < 0 || player >= 32) return 0;
    return (int)((s_player_disconnected_mask >> player) & 1u);
}

#ifndef TD5RE_RELEASE
/* DEV test hook (F9): toggle a simulated controller loss for one player so the
 * pause/modal/resume path can be exercised without a physical unplug. */
void td5_game_debug_toggle_sim_device_loss(int player)
{
    if (player < 0 || player >= TD5_MAX_HUMAN_PLAYERS) return;
    s_sim_loss_mask ^= (1u << player);
    TD5_LOG_W(LOG_TAG, "DEBUG F9: simulate device loss player %d -> %s",
              player, ((s_sim_loss_mask >> player) & 1u) ? "LOST" : "back");
}
#endif

/* Re-evaluate controller-disconnect state for the active human players and drive
 * the instant pause / resume. Called once per render frame at the top of
 * td5_game_run_race_frame (before the fixed-step sim loop). */
static void td5_game_update_device_disconnect(void)
{
    uint32_t mask = 0;
    int hp = g_td5.num_human_players;
    if (hp < 1) hp = 1;
    if (hp > TD5_MAX_HUMAN_PLAYERS) hp = TD5_MAX_HUMAN_PLAYERS;

#ifndef TD5RE_RELEASE
    /* Timed simulation knob ([Debug] SimulateJoyLoss). Drives s_sim_loss_mask
     * from WALL-CLOCK time (the sim clock freezes while paused, so a sim-tick
     * timer would never reach the auto-reconnect): lose the pad delay_ms after
     * race start, give it back hold_ms later. Lets a headless run capture the
     * whole pause->modal->resume cycle. */
    if (g_td5.ini.sim_joy_loss_player >= 0 &&
        g_td5.ini.sim_joy_loss_player < TD5_MAX_HUMAN_PLAYERS) {
        int sp = g_td5.ini.sim_joy_loss_player;
        if (s_sim_loss_race_start_ms == 0) s_sim_loss_race_start_ms = td5_plat_time_ms();
        uint32_t elapsed = td5_plat_time_ms() - s_sim_loss_race_start_ms;
        uint32_t on  = (uint32_t)g_td5.ini.sim_joy_loss_delay_ms;
        uint32_t off = on + (uint32_t)g_td5.ini.sim_joy_loss_hold_ms;
        if (elapsed >= on && elapsed < off) s_sim_loss_mask |=  (1u << sp);
        else                                s_sim_loss_mask &= ~(1u << sp);
    }
#endif

    for (int p = 0; p < hp; p++) {
        int lost = 0;
        /* Real disconnect: only a joystick player (input source > 0) can lose a
         * device. Keyboard players (source 0) are deliberately never flagged. */
        if (td5_input_get_input_source(p) > 0 && td5_plat_input_joystick_is_lost(p))
            lost = 1;
#ifndef TD5RE_RELEASE
        if (s_sim_loss_mask & (1u << p)) lost = 1;   /* DEV simulated loss */
#endif
        if (lost) mask |= (1u << p);
    }
    s_player_disconnected_mask = mask;

    int any = (mask != 0);
    if (any && !s_disconnect_pause_active) {
        s_disconnect_prev_paused  = g_td5.paused;   /* usually 0 mid-race, 1 in countdown */
        s_disconnect_pause_active = 1;
        g_td5.paused = 1;
        td5_sound_set_sfx_muted(1);                 /* silence engine/skid like a pause */
        TD5_LOG_W(LOG_TAG, "Controller disconnect: race paused (player mask=0x%X)", mask);
    } else if (any && s_disconnect_pause_active) {
        g_td5.paused = 1;                           /* re-assert so the sim stays frozen */
    } else if (!any && s_disconnect_pause_active) {
        s_disconnect_pause_active = 0;
        if (!s_pause_menu_active) {                 /* don't fight an open pause menu */
            g_td5.paused = s_disconnect_prev_paused;
            td5_sound_set_sfx_muted(0);
        }
        TD5_LOG_I(LOG_TAG, "Controller reconnect: race resumed");
    }
}

/* [Phase B render-transform] Per-pane CPU command lists. Each pane's expensive
 * world build (track walk / mesh transform / cull) records into its own list
 * (no shared GPU state — the texture-cache lookup is deferred to replay); the
 * main thread replays the lists in order onto the immediate context. */
static RCmdList *s_pane_cmd[TD5_MAX_VIEWPORTS];

static int rcmd_pool_ensure(int count)
{
    int i;
    if (count > TD5_MAX_VIEWPORTS) count = TD5_MAX_VIEWPORTS;
    for (i = 0; i < count; i++) {
        if (!s_pane_cmd[i]) {
            s_pane_cmd[i] = td5_rcmd_create();
            if (!s_pane_cmd[i]) return 0;
        }
    }
    return 1;
}

/* [round Y YI item 1] Threaded panes: the deferred screen-space passes (RT
 * feed + TLAS on pane 0, sun shadow, sky GI, dynamic lights, reflections, sun
 * disc) read this pane's depth as the opaque world left it, so they cannot be
 * recorded as draws. The worker records a callback at the point the serial path
 * runs them (after the opaque world, before the translucent flush); the main
 * thread runs it during replay with the pane's g_rs bound, so the passes read
 * this pane's camera, projection and zone sun. Before this hook the threaded
 * path ran none of them: panes got no headlights, street or tunnel lamps.
 * TD5RE_MT_PANE_LIGHTS=0 = the old behaviour (A/B). */
static int mt_pane_lights_on(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_MT_PANE_LIGHTS", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "ThreadedPanes deferred passes per pane: %s (TD5RE_MT_PANE_LIGHTS)",
                  v ? "ON (replay-time hook)" : "OFF (old: no lights / shadows / reflections)");
    }
    return v;
}

/* [round Y YI] selftest counters (yi1-mt-pane-lights): threaded frames, hook
 * runs, and hook runs that had dynamic lights to apply. */
static int s_ymt_frames, s_ymt_calls, s_ymt_lit;
void td5_game_mt_pane_stats(int *frames, int *calls, int *lit, int reset)
{
    if (frames) *frames = s_ymt_frames;
    if (calls)  *calls  = s_ymt_calls;
    if (lit)    *lit    = s_ymt_lit;
    if (reset)  s_ymt_frames = s_ymt_calls = s_ymt_lit = 0;
}

static void mt_pane_deferred_passes(int vp)
{
    if (vp < 0 || vp >= g_td5.viewport_count) return;
    if (td5_render_photobooth_active()) return;
    s_ymt_calls++;
    {
        int nl = 0;
        if (td5_light_enabled() && td5_light_list(&nl) && nl > 0) s_ymt_lit++;
    }
    td5_render_scratch_bind(vp);
    td5_rt_frame(vp, s_viewports[vp].x, s_viewports[vp].y,
                 s_viewports[vp].w, s_viewports[vp].h);
    td5_render_apply_shadow_pass(vp, s_viewports[vp].x, s_viewports[vp].y);
    td5_render_apply_gi_pass(s_viewports[vp].x, s_viewports[vp].y);
    td5_render_apply_light_pass(s_viewports[vp].x, s_viewports[vp].y);
    td5_render_apply_ssr_pass(s_viewports[vp].x, s_viewports[vp].y);
    td5_render_draw_sun_disc();
    /* Replay continues on the default instance (live texture-cache binds). */
    td5_render_scratch_unbind();
}

/* Build ONE pane's world into its command list. Camera+projection were baked
 * into g_rs[vp] by the serial Phase-1 pass (camera_apply touches the global
 * g_depthFovFactor). Records draws + state into s_pane_cmd[vp]; issues NO GPU
 * work and touches no shared GPU state, so this is safe to run on a worker. */
static void mt_build_pane_rcmd(int vp, void *unused)
{
    (void)unused;
    td5_render_scratch_bind(vp);              /* this thread's g_rs -> pool[vp] */
    td5_rcmd_reset(s_pane_cmd[vp]);
    td5_rcmd_begin(s_pane_cmd[vp]);

    td5_plat_render_set_viewport(s_viewports[vp].x, s_viewports[vp].y,
                                 s_viewports[vp].w, s_viewports[vp].h);
    td5_plat_render_set_clip_rect(s_viewports[vp].x, s_viewports[vp].y,
                                  s_viewports[vp].x + s_viewports[vp].w,
                                  s_viewports[vp].y + s_viewports[vp].h);

    td5_render_set_race_pass(TD5_RACE_PASS_SKY);
    td5_render_set_fog(0);
    td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
    td5_render_set_fog(1);

    td5_render_begin_world_pass();
    td5_render_actors_for_view(vp);
    if (mt_pane_lights_on())
        td5_rcmd_callback(mt_pane_deferred_passes, vp);   /* [round Y YI item 1] */
    td5_render_flush_translucent();
    td5_render_flush_projected_buckets();
    td5_render_flush_deferred_additive();

    td5_rcmd_end();
    td5_render_scratch_unbind();
}

/* ---- [GOD-SPLIT 2026-07-06] td5_game_run_race_frame phases -----------
 * Split from the ~1,800-line monolith by PURE CODE MOTION (see
 * STRUCTURE_ROADMAP.md 3). The only function-scope dataflow across
 * seams: net_lockstep/net_decoupled (parent -> sim loop/interpolate)
 * and ticks_this_frame (sim loop -> parent, for the diag log + the
 * frame_end trace row). frame_fade_step converts the fade block's four
 * early returns into a status code (0 = keep running the frame). The
 * fixed-timestep sim loop stays internally monolithic BY DESIGN - its
 * per-sub-tick locals and continue/break flow make interior splits a
 * behavior risk. Verified bit-identical via the golden-trace suite. */
/* [round VE] FREE ROAM race end = the normal race end. Mariano 2026-11-09: "when finishing a race use the
 * regular fade animation, the position (the star if it's first place), and use the regular menu for end of
 * race". Each human's place is captured as it crosses (the per-viewport finish digit, td5_hud.c); once every
 * human is through (td5_roam_race_end_ready) the roam field goes into the SAME results tables a normal race
 * fills (s_metrics / s_slot_state / s_race_order -> build_results_table), the local player's place drives
 * the centred digit, and td5_game_begin_fade_out runs its usual star gate. The fade ends with result 1 and
 * the FSM sends a finished roam race to the results screen (frontend_roam_postrace_begin) instead of the geo
 * selector. Racer slots outside the roam field are marked not raced (state 3) so the table lists only it. */
static void roam_check_completion(void)
{
    TD5_RoamFinalEntry fe[TD5_MAX_RACER_SLOTS];
    uint8_t in_field[TD5_MAX_RACER_SLOTS] = { 0 };
    TD5_Actor *pl;
    int n, r, i, h, k, place = 1;
    const int humans = td5_roam_race_humans();
    if (g_td5.race_end_fade_state != 0) return;
    for (h = 0; h < humans && h < TD5_MAX_RACER_SLOTS; h++) {
        if (s_slot_finish_place[h] == 0 && td5_roam_race_human_finished(h)) {
            const int rank = td5_roam_ai_human_rank(h);
            s_slot_finish_place[h] = rank > 0 ? rank : 1;
            TD5_LOG_I(LOG_TAG, "Viewport finish (roam): slot=%d place=%d", h, s_slot_finish_place[h]);
        }
    }
    if (!td5_roam_race_end_ready()) return;
    n = td5_roam_race_final_field(fe, TD5_MAX_RACER_SLOTS);
    if (n <= 0) return;
    for (r = 0; r < n; r++) {
        const int sl = fe[r].slot;
        ActorRaceMetric *m;
        TD5_Actor *a;
        if (sl < 0 || sl >= TD5_MAX_RACER_SLOTS) continue;
        in_field[sl] = 1;
        m = &s_metrics[sl];
        m->post_finish_metric_base = fe[r].ticks > 0 ? (int32_t)fe[r].ticks : 1;
        m->cumulative_timer = m->post_finish_metric_base;
        m->display_position = (int16_t)r;
        memset(m->lap_split_times, 0, sizeof m->lap_split_times);
        for (k = 0; k < fe[r].nlap && k < 9; k++)
            m->lap_split_times[k] = (int16_t)(fe[r].lap[k] > 32767 ? 32767 : fe[r].lap[k]);
        if (s_slot_state[sl].state == 3) s_slot_state[sl].state = 1;
        s_slot_state[sl].companion_1 = 1;
        s_slot_state[sl].companion_2 = fe[r].finished ? 1 : 0;   /* 1 = crossed the line (an estimate is not) */
        s_race_order[r] = (uint8_t)sl;
        a = td5_game_get_actor(sl);
        if (a) a->race_position = (uint8_t)r;
        if (sl == 0) place = r + 1;
        TD5_LOG_I(LOG_TAG, "Roam race end: %d. slot=%d %s ticks=%ld laps=%d", r + 1, sl,
                  fe[r].finished ? "finished" : "racing (estimated)", fe[r].ticks, fe[r].nlap);
    }
    for (i = 0, r = n; i < TD5_MAX_RACER_SLOTS; i++) {
        if (in_field[i]) continue;
        s_slot_state[i].state = 3;           /* not in the roam field: no row in the results */
        if (r < TD5_MAX_RACER_SLOTS) s_race_order[r++] = (uint8_t)i;
    }
    build_results_table();
    td5_roam_handoff_capture_rerun();        /* RACE AGAIN / SELECT NEW CAR run this route again */
    pl = td5_game_get_actor(0);
    s_finish_position_display = place;
    s_roam_finish_results = 1;
    TD5_LOG_I(LOG_TAG, "Roam race end: %d racer(s), player place %d (race_position %d), humans %d -> normal fade",
              n, place, pl ? (int)pl->race_position : -1, humans);
    td5_game_begin_fade_out(g_td5.split_screen_mode);
}

static void frame_check_completion_ex(uint32_t frame_accum);
static void frame_check_completion(void)
{
    frame_check_completion_ex(td5_game_normalized_dt_to_accum(g_td5.normalized_frame_dt));
}

static void frame_check_completion_ex(uint32_t frame_accum)
{
    /* ---- Race completion check (before sim loop) ----
     *
     * Original CheckRaceCompletionState @ 0x00409E80 is invoked once per frame
     * from the head of RunRaceFrame @ 0x0042B580 — it inlines the per-actor
     * checkpoint/circuit scan and then runs the aggregate finish check.
     * The port mirrors that cadence: advance_pending_finish_state runs once
     * per frame per active slot here, feeding the results of any finish
     * promotion into check_race_completion's aggregate scan below. */
    /* [GEO FREE ROAM F2-A] roam has no lap/checkpoint/finish detector of its own: free roam never
     * finishes. [round VE] A city RACE ends the normal way once every human is through its finish
     * (roam_check_completion: results tables, fade, place / star, then the results screen). */
    if (td5_roam_active()) {
        if (!s_replay_mode) roam_check_completion();   /* [round F FB] a replay keeps the real results */
        return;
    }
    if (g_td5.race_end_fade_state == 0) {
        int pf;
        /* [INFECT 2026-06-25] Convert suspects arrested during last frame's sim
         * loop into cops (random police car). Deferred here so the heavy per-slot
         * car-swap runs OUTSIDE the sim loop, and BEFORE check_race_completion so
         * the "all suspects infected -> cops win" end condition sees the new state
         * (and a final arrest converts rather than triggering a premature end). */
        if (!td5_game_infect_per_tick()) td5_game_process_pending_infections();
        for (pf = 0; pf < TD5_MAX_RACER_SLOTS; pf++) {
            if (s_slot_state[pf].state == 3) continue;  /* disabled */
            advance_pending_finish_state(pf, frame_accum);
            /* [MP per-viewport finish] Capture this slot's place the moment it
             * finishes (companion_1 0->1), for its viewport's own indicator. */
            /* [FIX timeout-DNF 2026-06-23] Don't capture a finishing place for a
             * slot that DNF'd on the P2P checkpoint timer (companion_2==2) — a
             * timeout is a loss, so its viewport shows no finishing-position digit
             * (matches the original routing a timeout to the FAILED screen rather
             * than a placed result, RE 0x00422480). A genuine finish sets
             * companion_2==1 and is unaffected. */
            if (s_slot_state[pf].companion_1 && s_slot_finish_place[pf] == 0 &&
                s_slot_state[pf].companion_2 != 2) {
                TD5_Actor *fa = td5_game_get_actor(pf);
                s_slot_finish_place[pf] = fa ? (int)fa->race_position + 1 : 1;
                TD5_LOG_I(LOG_TAG, "Viewport finish: slot=%d place=%d",
                          pf, s_slot_finish_place[pf]);
            }
        }

        int completion = check_race_completion(frame_accum);
        if (completion) {
            g_td5.race_end_fade_state = 1;

            /* Capture the finishing place ONCE for the centered victory digit.
             * Reading actor->race_position every frame in the draw path was racy
             * (update_race_order can re-sort mid-window), which blanked/changed
             * the number — [user 2026-05-30: "number sometimes is not present"]. */
            {
                TD5_Actor *pl = td5_game_local_player_actor();
                s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
                TD5_LOG_I(LOG_TAG,
                          "Finish capture: player race_position=%d -> display=%d "
                          "(active_racers=%d, g_racer_count=%d, traffic_base=%d)",
                          pl ? (int)pl->race_position : -1,
                          s_finish_position_display, active_racer_count(),
                          g_racer_count, g_traffic_slot_base);
            }

            /* Select fade direction based on viewport layout */
            td5_game_begin_fade_out(g_td5.split_screen_mode);
        }
    }
}

static int frame_fade_step(void)
{
    /* ---- Fade-out accumulation ---- */
    if (g_td5.race_end_fade_state > 0) {
        /* [round Y YK] per tick: the sim loop counts the fade (and the hold) in ticks; this only draws it and ends it */
        int per_tick = td5_game_race_end_per_tick();
        if (per_tick) {
            if (s_replay_mode && s_race_end_tick > 0 &&
                g_td5.simulation_tick_counter - (s_race_end_tick - 1u) > (uint32_t)TD5_REPLAY_END_TICKS)
                s_fade_ticks = TD5_FADE_TICKS;
            if (s_fade_ticks >= TD5_FADE_TICKS) {
                s_fade_accumulator = 255.0f;
            } else {
                float f = ((float)s_fade_ticks + g_subTickFraction) * (255.0f / (float)TD5_FADE_TICKS);
                s_fade_accumulator = f < 254.0f ? f : 254.0f;
            }
        }
        /* Replay timeout: force fade after 45 seconds */
        if (!per_tick && s_replay_mode && s_race_end_timer_start > 0) {
            uint32_t elapsed = td5_plat_time_ms() - s_race_end_timer_start;
            if (elapsed > 45000) {
                s_fade_accumulator = 255.0f;
            }
        }

        /* Victory hold: while the 1st-place star is playing, freeze the fade so
         * the race view (with the white star + centered finishing number) stays
         * up for TD5_VICTORY_HOLD_MS, THEN fade to results. Without this the
         * race exited in ~0.5s and the (now faithfully-slow 1/640) star never
         * got room to expand — it read as a fast dark flash and the number
         * blinked by. The directional wipe is already suppressed for the star
         * case (mutual-exclusion gate below), so the hold just delays the cut to
         * results. [user 2026-05-30: animation too fast / number missing.] */
        int victory_holding =
            (s_race_end_radial_pulse_enabled && s_victory_hold_start != 0 &&
             (td5_plat_time_ms() - s_victory_hold_start) < TD5_VICTORY_HOLD_MS);
        if (per_tick) victory_holding = 0;   /* [round Y YK] held in ticks by the sim loop */

        if (!victory_holding) {
            /* Accumulate fade — ~1s wipe at 60fps.
             * Clamp dt to 1/30 to prevent instant fade after pause frames
             * (pause menu exit produces a huge dt spike on the next frame). */
            float fade_dt_seconds = td5_game_normalized_dt_to_seconds(g_td5.normalized_frame_dt);
            /* Per-frame cap guards against the huge dt spike on pause-menu exit. Scale
             * the cap with the game-speed (fast-forward) multiplier so the black wipe
             * stays in sync with the sim at higher speeds instead of crawling at
             * real-time while everything else races (user 2026-05-30: black transition
             * didn't scale with game speed). At 1x the cap is unchanged (~1s wipe). */
            float fade_cap = 0.034f;
            if (g_td5.ini.trace_fast_forward > 1.0f) fade_cap *= g_td5.ini.trace_fast_forward;
            if (fade_dt_seconds > fade_cap) fade_dt_seconds = fade_cap;
            if (!per_tick) s_fade_accumulator += fade_dt_seconds * 255.0f;
            if (s_fade_accumulator >= 255.0f) {
                s_fade_accumulator = 255.0f;

                /* Fade complete: release all race resources and exit */
                td5_game_release_race_resources();

                if (s_pause_restart_pending) {
                    /* [REWORK 2026-06-05/S15] Pause-menu RESTART RACE: resources
                     * released above; signal the FSM to re-init the SAME race
                     * (same track/car/opponents/laps/direction from g_td5). */
                    TD5_LOG_I(LOG_TAG, "Fade complete (RESTART RACE) -> re-init same race");
                    s_pause_restart_pending = 0;
                    return 3;  /* 3 = restart same race (-> re-init, stay in RACE) */
                }
                if (s_pause_exit_pending) {
                    TD5_LOG_I(LOG_TAG, "Fade complete (ESC exit) -> main menu");
                    s_pause_exit_pending = 0;
                    s_pause_lobby_pending = 0;
                    return 2;  /* 2 = ESC quit (-> main menu) */
                }
                if (s_pause_lobby_pending) {
                    TD5_LOG_I(LOG_TAG, "Fade complete (BACK TO LOBBY) -> lobby");
                    s_pause_lobby_pending = 0;
                    return 4;  /* 4 = back to the net / local-MP lobby */
                }
                TD5_LOG_I(LOG_TAG, "Fade complete (race finish) -> results");
                return 1;  /* 1 = normal race finish (-> results screen) */
            }
        }
    }
    return 0;   /* not fading out — keep running the frame */
}

/* ========================================================================
 * SECTION: TICK HASH (round Y YK, DEV-ONLY)
 *
 * TD5RE_TICK_HASH=1 writes one line per SIM tick (countdown sub-ticks 'C' and race ticks 'R') to
 * TD5RE_TICK_HASH_FILE (default log/tickhash.csv): a 64-bit FNV-1a of every actor's sim bytes (the
 * whole TD5_Actor except render_pos, which the render pass re-lerps every frame, and the four heap
 * pointers), the race metrics + slot states, the CRT rand() state and the countdown timer. =2 also
 * writes one hash per actor slot. TD5RE_TICK_HASH_DUMP=<race>:<seq> writes the raw actor bytes of that
 * tick to <file>.dump<race>_<seq>.bin for a field-level diff (verify/tick_hash_diff.py dumpdiff).
 * Two runs of one exe with one config must give the same lines: the first line that differs is where
 * the run left the sim tick for wall-clock or frame-rate input.
 * ======================================================================== */
#ifndef TD5RE_RELEASE
static int      s_th_mode = -1;
static FILE    *s_th_fp;
static int      s_th_race = -1;
static uint32_t s_th_seq;
static uint64_t s_th_last;
static int      s_th_dump_race = -1;
static uint32_t s_th_dump_seq;
static char     s_th_path[260];
static char     s_th_row[64];

static uint64_t th_fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}

static uint64_t th_actor(const TD5_Actor *a)
{
    const uint8_t *b = (const uint8_t *)a;
    const size_t rp0 = offsetof(TD5_Actor, render_pos), rp1 = rp0 + sizeof a->render_pos;
    const size_t pt0 = offsetof(TD5_Actor, car_config_ptr), pt1 = offsetof(TD5_Actor, tuning_data_ptr) + sizeof(void *);
    const size_t te0 = offsetof(TD5_Actor, tire_track_emitter_FL), te1 = te0 + 4;
    uint64_t h = 1469598103934665603ull;
    h = th_fnv(h, b, rp0);
    h = th_fnv(h, b + rp1, pt0 - rp1);
    /* the tyre-track emitter ids: the RENDER pass hands them out (UpdateTireTrackEmitterDispatch has one caller,
     * RenderRaceActorForView @ 0x0040C120), the sim only resets them to 0xFF and never reads them */
    h = th_fnv(h, b + pt1, te0 - pt1);
    h = th_fnv(h, b + te1, sizeof(TD5_Actor) - te1);
    return h;
}

static void td5_game_tickhash_race_begin(void)
{
    const char *e;
    if (s_th_mode < 0) {
        s_th_mode = td5_env_int("TD5RE_TICK_HASH", 0, 0, 2);
        e = getenv("TD5RE_TICK_HASH_FILE");
        snprintf(s_th_path, sizeof s_th_path, "%s", (e && e[0]) ? e : "log/tickhash.csv");
        e = getenv("TD5RE_TICK_HASH_DUMP");
        if (e && e[0]) { int r = -1; unsigned q = 0; if (sscanf(e, "%d:%u", &r, &q) == 2) { s_th_dump_race = r; s_th_dump_seq = q; } }
        if (s_th_mode > 0) {
            s_th_fp = fopen(s_th_path, "w");
            if (s_th_fp) setvbuf(s_th_fp, NULL, _IOFBF, 1 << 20);
            TD5_LOG_I(LOG_TAG, "TICK HASH: TD5RE_TICK_HASH=%d -> %s%s", s_th_mode, s_th_path, s_th_fp ? "" : " (cannot open)");
        }
    }
    if (!s_th_fp) return;
    s_th_race++;
    s_th_seq = 0;
    s_th_last = 0;
    snprintf(s_th_row, sizeof s_th_row, "%s", td5_selftest_row_name());
    fprintf(s_th_fp, "# race %d row=%s track=%d car=%d game_type=%d roam=%d actors=%d seed=%08X rand=%08X\n", s_th_race,
            s_th_row, g_td5.track_index, g_td5.car_index, (int)g_td5.game_type, td5_roam_active(),
            td5_game_get_total_actor_count(), (unsigned)s_saved_race_seed, td5_rand_state());
}

static void td5_game_tickhash_race_end(void)
{
    if (!s_th_fp || s_th_race < 0 || s_th_seq == 0) return;
    fprintf(s_th_fp, "# end race %d row=%s ticks=%u final=%016llX\n", s_th_race, s_th_row, (unsigned)s_th_seq,
            (unsigned long long)s_th_last);
    fflush(s_th_fp);
    TD5_LOG_I(LOG_TAG, "TICK HASH race %d row=%s: %u sim ticks, final %016llX", s_th_race, s_th_row,
              (unsigned)s_th_seq, (unsigned long long)s_th_last);
    s_th_seq = 0;
}

static void td5_game_tickhash_tick(char phase)
{
    int n, i;
    uint64_t h = 1469598103934665603ull;
    uint64_t hs[TD5_MAX_TOTAL_ACTORS];
    uint32_t r;
    if (!s_th_fp || !g_actor_table_base) return;
    n = td5_game_get_total_actor_count();
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;
    for (i = 0; i < n; i++) {
        hs[i] = th_actor((const TD5_Actor *)(g_actor_table_base + (size_t)i * TD5_ACTOR_STRIDE));
        h = th_fnv(h, &hs[i], sizeof hs[i]);
    }
    h = th_fnv(h, s_metrics, sizeof s_metrics);
    h = th_fnv(h, s_slot_state, sizeof s_slot_state);
    r = td5_rand_state();   /* logged, NOT hashed: render-rate draws move it every frame; a sim draw shows in the state */
    h = th_fnv(h, &g_td5.simulation_tick_counter, sizeof g_td5.simulation_tick_counter);
    s_th_last = h;
    fprintf(s_th_fp, "%u,%u,%c,%X,%08X,%016llX", (unsigned)s_th_seq, (unsigned)g_td5.simulation_tick_counter, phase,
            (unsigned)g_cameraTransitionActive, (unsigned)r, (unsigned long long)h);
    if (s_th_mode >= 2)
        for (i = 0; i < n; i++) fprintf(s_th_fp, ",%016llX", (unsigned long long)hs[i]);
    fputc('\n', s_th_fp);
    if (s_th_race == s_th_dump_race && s_th_seq == s_th_dump_seq) {
        char dp[300];
        FILE *df;
        snprintf(dp, sizeof dp, "%s.dump%d_%u.bin", s_th_path, s_th_race, (unsigned)s_th_seq);
        df = fopen(dp, "wb");
        if (df) {
            const uint32_t stride = (uint32_t)TD5_ACTOR_STRIDE, cnt = (uint32_t)n;
            fwrite("TD5HASHDUMP", 1, 11, df);
            fwrite(&stride, 4, 1, df);
            fwrite(&cnt, 4, 1, df);
            fwrite(g_actor_table_base, TD5_ACTOR_STRIDE, (size_t)n, df);
            fclose(df);
            TD5_LOG_I(LOG_TAG, "TICK HASH: actor bytes of race %d seq %u -> %s", s_th_race, (unsigned)s_th_seq, dp);
        }
    }
    s_th_seq++;
}
#endif

/* [GEO FREE ROAM F6-B] the city-race flow (sprint setup / results keys, self-gated) and the 3-2-1 it asks for: the
 * resume-countdown freeze, roam flavour. [round Y YK] once per sim tick (TD5RE_ROAM_RACE_PER_TICK) or per frame. */
static void roam_race_flow_step(void)
{
    int cd_digit;
    td5_roam_race_frame();
    cd_digit = td5_roam_race_take_countdown();
    if (cd_digit > 0) {
        s_resume_countdown_per_digit = cd_digit;
        s_resume_countdown_ticks = cd_digit * 3;
        s_resume_countdown_state = 0;
        s_resume_countdown_roam = 1;
    }
}

static int frame_run_sim_loop(int net_lockstep, int net_decoupled)
{
    int i;
    /* ---- Fixed-timestep simulation loop ---- */
    /* Drain sim_time_accumulator in 0x10000 steps.
     * Normal play caps at 4 ticks/frame (spiral-of-death protection).
     * Trace fast-forward bypasses this cap so the diff-race skill can
     * actually run at multiple sim-ticks per render frame without the
     * injected accumulator piling up unused. */
    int ticks_this_frame = 0;
    s_pause_input_done = 0;  /* allow pause input once this frame */
    td5_roam_route_ui_frame();   /* [GEO FREE ROAM F5-A] route keys / map input; self-gated (no-op outside roam) */
    /* [round Y YK] TD5RE_ROAM_RACE_PER_TICK (default 1): the city-race flow (td5_roam_race_frame: the grid teleport, the
     * 3-2-1 request, the race state, the scripted sprint/circuit drives and the route handoff it runs) and the 3-2-1 take
     * run at the top of every SIM tick instead of once per rendered frame. Per frame, the tick the field was put on the
     * grid followed the frame rate: two runs of roam-circuit-mp4 split at sim tick 12 (every racer teleported one tick
     * apart) and took different branches (PASS 8695 ticks / FAIL 16030). 0 = once per frame, as before. */
    static int s_roam_race_tick = -1;
    if (s_roam_race_tick < 0) {
        s_roam_race_tick = td5_env_int("TD5RE_ROAM_RACE_PER_TICK", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "roam race flow: TD5RE_ROAM_RACE_PER_TICK=%d (1 = every sim tick, 0 = every frame)", s_roam_race_tick);
    }
    if (!s_roam_race_tick) roam_race_flow_step();

    /* [BUG 5a 2026-06-15] Per-frame ESC edge for the cinematic abort.
     * Detected here, OUTSIDE the fixed-step loop, so a brief ESC tap exits a
     * View Replay / attract demo even on frames that drain zero sim ticks (the
     * in-loop esc_edge below misses those entirely at >30 Hz render rates).
     * Arms the one-shot s_replay_esc_exit, which the cinematic-abort block ORs
     * into its trigger; the latch persists across no-tick frames until consumed.
     * Gated by TD5RE_REPLAY_EXIT (shared with the controller exit): "0" reverts
     * to in-loop-ESC-only. */
    {
        static int s_replay_esc_init = 0;
        static int s_replay_esc_enabled = 1;
        if (!s_replay_esc_init) {
            s_replay_esc_enabled = td5_env_flag_on("TD5RE_REPLAY_EXIT");  /* default ON */
            s_replay_esc_init = 1;
            TD5_LOG_I(LOG_TAG, "Replay per-frame ESC-exit: %s",
                      s_replay_esc_enabled ? "enabled" : "disabled (in-loop ESC only)");
        }
        /* [BUG 5a ROOT CAUSE 2026-06-15] Refresh the live keyboard buffer here.
         * td5_plat_input_key_pressed() reads s_keyboard[], which is ONLY filled
         * by td5_plat_input_poll() (its GetDeviceState call). During a cinematic
         * race the in-loop poll (td5_input_poll_race_session) takes the playback
         * branch and `goto`s past the keyboard read, polling ONLY joystick slots;
         * and at >30 Hz most frames drain zero sim ticks, so the in-loop poll
         * never runs at all. Result: s_keyboard[] stays frozen at whatever it held
         * when replay started, so BOTH this per-frame ESC edge AND the in-playback
         * ESC check (td5_input.c) read a stale key and the abort never fires —
         * THE reason "ESC still doesn't exit replay". Pump the platform input once
         * per frame (slot 0; the poll refreshes s_keyboard regardless of slot),
         * exactly like td5_frontend_display_loop does, so the live ESC is seen.
         * Only while cinematic so normal races are byte-unchanged. */
        if (s_replay_esc_enabled && td5_game_is_cinematic_race()) {
            TD5_InputState kb_refresh;
            td5_plat_input_poll(0, &kb_refresh);
        }
        int esc_frame_now = td5_plat_input_key_pressed(0x01);
        if (s_replay_esc_enabled && esc_frame_now && !s_prev_esc_frame &&
            td5_game_is_cinematic_race() && td5_plat_window_is_focused()) {
            /* [ATTRACT DEMO 2026-06-25] Only arm the cinematic ESC abort when the
             * window is focused: an attract demo must keep playing in the background
             * (and a stale/global ESC must not cut a self-running demo short). The
             * user can only intend to abort while looking at the window. */
            s_replay_esc_exit = 1;
            TD5_LOG_I(LOG_TAG, "Replay: per-frame ESC edge -> exit requested");
        }
        s_prev_esc_frame = esc_frame_now;
    }

    int max_ticks_per_frame =
        (g_td5.ini.trace_fast_forward > 1.0f)
            ? ((int)g_td5.ini.trace_fast_forward + 8)
            : 4;
    /* [round G GB item 1] A rejoining player replays the race's rounds as fast as
     * it can: while rounds are waiting, run ticks for up to TD5RE_NET_REJOIN_BUDGET_MS
     * (25) per rendered frame instead of the 30 Hz pace, sound off. The sim is the
     * same tick for tick (one completed round = one tick); only the pacing changes. */
    uint32_t rj_backlog = 0;
    int rj_catchup = 0;
    uint32_t rj_t0 = 0;
    static int s_rj_budget_ms = -1, s_rj_muted;
    if (net_lockstep && net_decoupled && td5_net_rejoin_status(&rj_backlog, NULL, NULL) && rj_backlog > 1) {
        if (s_rj_budget_ms < 0) s_rj_budget_ms = td5_env_int("TD5RE_NET_REJOIN_BUDGET_MS", 25, 5, 200);
        rj_catchup = 1;
        rj_t0 = td5_plat_time_ms();
        max_ticks_per_frame = 1 << 20;
        if (g_td5.sim_time_accumulator < 0x40000000u) g_td5.sim_time_accumulator = 0x40000000u;
        if (!s_rj_muted) { s_rj_muted = 1; td5_sound_set_sfx_muted(1); }
    } else if (s_rj_muted) {
        s_rj_muted = 0;
        td5_sound_set_sfx_muted(0);
    }

    {
        static uint32_t s_frame_diag_ctr = 0;
        if ((s_frame_diag_ctr++ % 60u) == 0u) {
            TD5_LOG_I(LOG_TAG, "race_frame: accum=0x%X paused=%d pause_menu=%d trans=%d",
                      g_td5.sim_time_accumulator, g_td5.paused,
                      s_pause_menu_active, g_cameraTransitionActive);
        }
    }

    td5_rand_set_phase(2);   /* [round Y YK] DEV rand audit: inside the sim loop */
    /* [round Y YK] the last frame's render lerp of render_pos X/Z must not reach a sim tick (td5_physics.c) */
    if (g_td5.sim_time_accumulator > 0xFFFF) td5_physics_restore_sim_render_pos();
    while (g_td5.sim_time_accumulator > 0xFFFF &&
           ticks_this_frame < max_ticks_per_frame &&
           !(rj_catchup && td5_plat_time_ms() - rj_t0 >= (uint32_t)s_rj_budget_ms)) {
        /* [round Y YK] race end per tick: the fade (and the victory hold before it) is counted in drained ticks, and no
         * tick runs once it is complete; frame_fade_step ends the race at the next frame. */
        if (g_td5.race_end_fade_state > 0 && td5_game_race_end_per_tick()) {
            if (s_fade_ticks >= TD5_FADE_TICKS) break;
            if (s_race_end_radial_pulse_enabled && s_victory_hold_ticks >= 0 &&
                s_victory_hold_ticks < TD5_VICTORY_HOLD_TICKS)
                s_victory_hold_ticks++;
            else
                s_fade_ticks++;
        }
        /* [GEO FREE ROAM F9b] World-origin rebase at the TOP of the sim tick: every stored world
         * position moves by a whole number of tiles before anything reads one. Self-gated (roam). */
        td5_roam_rebase_tick();
        td5_roam_route_graph_sim_tick();   /* [round Y YK] planner graph polled + swapped at sim ticks (self-gated: roam) */
        td5_roam_stream_sim_tick();        /* [round Y YK] the free-roam ROAD tiles loaded / dropped at sim ticks */
        if (s_roam_race_tick) roam_race_flow_step();   /* [round Y YK] the city-race flow at sim ticks */
        /* --- Input polling / lockstep exchange ---
         * Local-only play polls the controller every substep. Networked play:
         *  - decoupled (knob on): exchange ONE lockstep round HERE per sim tick,
         *    NON-BLOCKING. If the peer's input for this round hasn't arrived,
         *    td5_game_net_try_sync() returns 0 and we break -> this render frame
         *    free-runs and interpolates (g_subTickFraction holds at 1.0) instead
         *    of stalling, so a 180 Hz client is no longer paced by a 60 Hz host.
         *    The 30 Hz sim still advances exactly one tick per completed round
         *    (deterministic). Keeps flowing during a net pause (the accumulator
         *    advances regardless, so this loop still iterates).
         *  - legacy (knob off): input was sampled + exchanged once per frame above
         *    and the merged bits are held constant; re-polling would clobber them. */
        if (net_lockstep) {
            if (net_decoupled) {
                int nb = td5_game_net_try_sync();
                if (nb <= 0) break;   /* 0 = round pending (interpolate); -1 = failed (fade armed) */
            }
        } else if (!td5_camera_freecam_active()) {
            /* [FREE CAMERA 2026-08-04] While free-roam is active the sim is frozen
             * and the fly cam owns input — skip the race poll so it doesn't drain
             * the DI mouse *delta* (middle-click orbit) out from under the cam's
             * own once-per-render-frame poll. Keyboard/pad reads are absolute
             * state and unaffected; the fly cam's poll keeps s_keyboard fresh. */
            td5_input_poll_race_session();
        }

        /* --- Camera angle caching (per viewport) --- */
        /* Original (0x0042b84e) gates camera inside the pause-flag check.
         * Camera must tick during countdown but NOT during pause menu.
         *
         * Split camera into two phases to match RunRaceFrame (0x0042B580):
         *   - cache_angles runs HERE, before physics, snapshotting the
         *     previous-frame orientation so UpdateVehicleRelativeCamera /
         *     chase modes 1-2 can compute a shortest-path delta later.
         *   - update_chase_all runs AFTER physics (see post-physics calls
         *     below) so the orbit smoothing reads fresh post-integration
         *     actor angles/position instead of stale ones. Running it
         *     before physics caused visible chase-cam shake whenever the
         *     vehicle was accelerating (pre-physics yaw fed into the
         *     orbit angle integrator one tick behind the actual heading). */
        if (!s_pause_menu_active && !(net_lockstep && s_net_pause_round)) {
            td5_camera_cache_angles();
        }

        /* --- Pause menu (ESC toggles) --- */
        int esc_now = td5_plat_input_key_pressed(0x01);
        int esc_edge = (esc_now && !s_prev_esc_state);
        int pause_menu_was_active = s_pause_menu_active;
        s_prev_esc_state = esc_now;

        /* [PORT ENHANCEMENT 2026-06] The rebindable PAUSE action (keyboard key or
         * joystick button mapped in the control-config screen) opens/toggles the
         * pause menu, in addition to ESC. The original only had ESC; the PAUSE
         * action bit was being SET by the input layer but never consumed here, so
         * a mapped pause key did nothing. Read it from any human player's control
         * word. It only opens/continues — it never triggers the ESC exit-to-results
         * or the cinematic abort (those stay ESC-only). */
        int pause_act_now = 0;
        int pause_act_player = -1;   /* [PAUSED-BY 2026-08-05] which pad fired PAUSE */
        {
            int hp = g_td5.num_human_players;
            if (hp < 1) hp = 1;
            if (hp > TD5_MAX_HUMAN_PLAYERS) hp = TD5_MAX_HUMAN_PLAYERS;
            for (int pi = 0; pi < hp; pi++)
                if (td5_input_get_control_bits(pi) & TD5_INPUT_PAUSE) { pause_act_now = 1; pause_act_player = pi; break; }
        }
        int pause_act_edge = (pause_act_now && !s_prev_pause_act);
        s_prev_pause_act = pause_act_now;

        /* Replay/demo abort: ESC during a cinematic (View Replay / attract demo)
         * race does NOT open the pause menu — it ends the race immediately and
         * returns to where it was launched (results for replay, menu for demo).
         * [CONFIRMED orig PollRaceSessionInput @0x42C470: when g_inputPlaybackActive
         *  the pause/MuteAll block is skipped and the abort block ORs bit 30 →
         *  fade-out. The original used a simple ESC-to-exit, NOT a pause menu.] */
        /* [BUG 5a] s_replay_esc_exit is the per-frame ESC latch armed above the
         * loop; consume it here so a no-tick-frame ESC tap still aborts. */
        int replay_esc_edge = s_replay_esc_exit;
        s_replay_esc_exit = 0;
        if ((esc_edge || replay_esc_edge || td5_input_replay_exit_requested()) &&
            td5_game_is_cinematic_race() &&
            td5_plat_window_is_focused() &&   /* [ATTRACT DEMO] only abort when focused */
            !s_replay_abort_pending &&
            g_td5.race_end_fade_state == 0) {
            s_replay_abort_pending = 1;
            /* View Replay was launched from the results screen → return there
             * (s_pause_exit_pending left 0 → run-race-frame returns 1 = results).
             * Attract demo was launched from the main menu → return there
             * (s_pause_exit_pending = 1 → returns 2 = main menu). */
            if (s_demo_mode) s_pause_exit_pending = 1;
            TD5_LOG_I(LOG_TAG, "%s: ESC abort -> fade out (-> %s)",
                      s_demo_mode ? "Demo" : "Replay",
                      s_demo_mode ? "menu" : "results");
            td5_game_begin_fade_out(0);
        }
        /* [GHOST REPLAY END 2026-07-19] A ghost View Replay poses from a fixed
         * buffer, so it has no natural finish to stop it -- once playback runs
         * past the last recorded frame td5_replay_pose_tick just freezes on the
         * final pose. That is very visible for a recording cut short by END RACE
         * NOW (the car never crossed the line). When playback reaches the end of
         * the recording, end the replay the same way the ESC abort does (fade out
         * to results). Not for the attract demo (it loops its own recording) and
         * only for the ghost path (legacy input re-sim ends via its own buffer
         * running out + coast-to-finish). */
        if (!s_replay_abort_pending && g_td5.race_end_fade_state == 0 &&
            s_replay_mode && !s_demo_mode &&
            (td5_roam_active() ? td5_replay_roam_at_end()     /* [round F FB item 1] the city race's frames */
                               : (td5_replay_ghost_enabled() &&
                                  td5_replay_playback_at_end((uint32_t)g_td5.simulation_tick_counter)))) {
            s_replay_abort_pending = 1;
            TD5_LOG_I(LOG_TAG, "Replay: reached end of recording (%d frames) -> fade out to results",
                      td5_roam_active() ? td5_replay_roam_frames() : td5_replay_frame_count());
            td5_game_begin_fade_out(0);
        }
        /* [FREE CAMERA 2026-08-04] Esc (fresh keyboard) or Start (fresh pad read)
         * exits free-roam back to the pause menu. The race input poll is skipped
         * while flying, so pause_act's control bits are stale — read the pad
         * directly here instead. Reopen the menu inline (seeding nav + muting
         * audio exactly like the open path below) and consume the edge so the
         * open block doesn't re-toggle. Dev-only: freecam_active() is a hard 0 in
         * RELEASE, so this whole block folds away there. */
        if (td5_camera_freecam_active()) {
            static int s_prev_freecam_start = 0;
            uint32_t fnav = 0;
            int hp = g_td5.num_human_players;
            if (hp < 1) hp = 1;
            if (hp > TD5_MAX_HUMAN_PLAYERS) hp = TD5_MAX_HUMAN_PLAYERS;
            for (int pi = 0; pi < hp; pi++) fnav |= td5_plat_input_joystick_nav(pi);
            int start_now = (fnav & 0x40) ? 1 : 0;   /* Start/Menu, added to nav for this */
            if (esc_edge || (start_now && !s_prev_freecam_start)) {
                td5_camera_freecam_exit();
                s_pause_menu_active = 1;
                s_pause_menu_cursor = 3;   /* CONTINUE */
                /* Seed nav edge-state from held inputs so a held move key/stick
                 * can't auto-navigate the reopened menu on frame 1 (BUGFIX #15). */
                s_prev_up    = (td5_plat_input_key_pressed(0xC8) || (fnav & 0x04)) ? 1 : 0;
                s_prev_down  = (td5_plat_input_key_pressed(0xD0) || (fnav & 0x08)) ? 1 : 0;
                s_prev_left  = (td5_plat_input_key_pressed(0xCB) || (fnav & 0x01)) ? 1 : 0;
                s_prev_right = (td5_plat_input_key_pressed(0xCD) || (fnav & 0x02)) ? 1 : 0;
                s_prev_enter = (td5_plat_input_key_pressed(0x1C) || (fnav & 0x10)) ? 1 : 0;
                s_prev_jb    = (fnav & 0x20) ? 1 : 0;
                td5_sound_set_sfx_muted(1);
                td5_sound_cd_stop();
                td5_sound_set_paused(1);
                td5_input_ff_stop();
                TD5_LOG_I(LOG_TAG, "Free camera: exit -> pause menu reopened");
            }
            s_prev_freecam_start = start_now;
        }
        if ((esc_edge || pause_act_edge || td5_roam_route_ui_want_pause()) && !s_pause_menu_active && !td5_game_is_cinematic_race()) {
            s_pause_menu_active = 1;
            /* [PAUSED-BY INDICATOR 2026-08-05] Attribute the pause to the pad
             * that fired it; keyboard ESC (no pad bit) is pane 0. Surfaced only
             * in split-screen MP by td5_game_pause_local_slot(). */
            s_pause_local_slot = (pause_act_player >= 0) ? pause_act_player : 0;
            /* [RESUME COUNTDOWN 2026-08-05] Re-pausing during a resume 3-2-1
             * cancels it (the panel draws over the digit anyway). */
            if (s_resume_countdown_ticks > 0) {
                s_resume_countdown_ticks = 0;
                s_resume_countdown_state = 0;
                s_resume_countdown_roam = 0;   /* [GEO FREE ROAM F6-B] the sprint re-arms it on resume */
                s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
                set_countdown_indicator_state(0);
            }
            s_pause_menu_cursor = 3;  /* default to CONTINUE. [RADIO + END RACE
                                       * NOW 2026-06-30] A RADIO slider sits at
                                       * row 2 and END RACE NOW is an action row:
                                       * 0=VIEW 1=SOUND 2=RADIO 3=CONTINUE
                                       * 4=RESTART RACE 5=END RACE NOW
                                       * [6=BACK TO LOBBY MP-only] QUIT / EXIT.
                                       * ENTER then dismisses in one keypress. */
            /* [BUGFIX #15 2026-06-15] Consume the currently-held direction keys so
             * the menu's nav edge-detection treats them as ALREADY pressed. UP is
             * usually accelerate and DOWN is brake; without this seed, opening the
             * menu mid-throttle fired the up/down nav edge on the first menu frame
             * and bumped the cursor off CONTINUE. Latch s_prev_* = held state now
             * (same key/pad reads as the nav block below) so only a fresh
             * release-then-press moves the cursor. Keyboard + controller. */
            {
                uint32_t jnav_open = 0;
                int hp = g_td5.num_human_players;
                if (hp < 1) hp = 1;
                if (hp > TD5_MAX_HUMAN_PLAYERS) hp = TD5_MAX_HUMAN_PLAYERS;
                for (int pi = 0; pi < hp; pi++) jnav_open |= td5_plat_input_joystick_nav(pi);
                s_prev_up    = td5_plat_input_key_pressed(0xC8) || (jnav_open & 0x04);
                s_prev_down  = td5_plat_input_key_pressed(0xD0) || (jnav_open & 0x08);
                s_prev_left  = td5_plat_input_key_pressed(0xCB) || (jnav_open & 0x01);
                s_prev_right = td5_plat_input_key_pressed(0xCD) || (jnav_open & 0x02);
                s_prev_enter = td5_plat_input_key_pressed(0x1C) || (jnav_open & 0x10);
                s_prev_jb    = (jnav_open & 0x20) ? 1 : 0;
            }
            td5_sound_set_sfx_muted(1);  /* silence engine/skid SFX on pause
                                          * (mirrors DXSound::MuteAll @0x0042C470). */
            /* [REWORK 2026-06-05/S15] Silence the in-race music (CD audio) while
             * paused — user does not want pause music. Restored (replayed) on
             * resume to gameplay; left stopped on RESTART/QUIT/EXIT (RESTART's
             * init re-plays it, the others tear the race down). */
            td5_sound_cd_stop();
            td5_sound_set_paused(1);  /* [item 24] suspend ALL audio at once on pause (gated TD5RE_PAUSE_MUTE) */
            /* [FF stuck-motor fix 2026-06-15] The sim (and its FF update inside
             * PollRaceSessionInput) freezes while paused, so any motor asserted at
             * the moment of pause would stay latched — the reported "force feedback
             * doesn't stop on the pause menu". Zero all motors now; the per-frame FF
             * update naturally resumes them on CONTINUE. */
            td5_input_ff_stop();
            TD5_LOG_I(LOG_TAG, "Pause menu opened (cursor=CONTINUE row 3, SFX muted, music stopped, FF stopped)");
        }
        if (s_pause_menu_active) {
            /* Process pause menu input ONCE per frame (not per tick) to avoid
             * multiple edge triggers from the sim tick loop. */
            if (td5_roam_race_take_pause_close()) {   /* [GEO FREE ROAM F6-B] START RACE closes the menu (no menu input this frame) */
                s_pause_menu_active = 0;
                s_pause_input_done = 1;
            }
            if (!s_pause_input_done && !td5_roam_route_ui_map_open()) {   /* [F5-A] the route map owns the keys while up */
                s_pause_input_done = 1;

                /* Nav edge-detection state (s_prev_down/up/left/right/enter/jb)
                 * is file-static and SEEDED on menu-open with the held keys
                 * [BUGFIX #15], so held UP/DOWN can't auto-navigate on frame 1. */
                /* [PORT ENHANCEMENT 2026-06] Aggregate joystick nav from every human
                 * player's in-race device (dpad/left stick = move, A = confirm) so the
                 * pause menu is navigable with the pad, not just the keyboard. The
                 * frontend scan handles are released while the race owns the device,
                 * so this reads each player's exclusive device directly. */
                uint32_t jnav = 0;
                {
                    int hp = g_td5.num_human_players;
                    if (hp < 1) hp = 1;
                    if (hp > TD5_MAX_HUMAN_PLAYERS) hp = TD5_MAX_HUMAN_PLAYERS;
                    for (int pi = 0; pi < hp; pi++) jnav |= td5_plat_input_joystick_nav(pi);
                }
                int key_down  = td5_plat_input_key_pressed(0xD0) || (jnav & 0x08);
                int key_up    = td5_plat_input_key_pressed(0xC8) || (jnav & 0x04);
                int key_left  = td5_plat_input_key_pressed(0xCB) || (jnav & 0x01);
                int key_right = td5_plat_input_key_pressed(0xCD) || (jnav & 0x02);
                int key_enter = td5_plat_input_key_pressed(0x1C) || (jnav & 0x10); /* A = confirm */

                /* Navigation: [REWORK 2026-06-05/S15] 6 selectable rows
                 * (VIEW / SOUND / CONTINUE / RESTART RACE / QUIT TO MENU / EXIT GAME).
                 * Original had 5 rows (RunAudioOptionsOverlay @ 0x0043BF70). */
                /* [MP 2026-06-13] BACK TO LOBBY only exists in a
                 * multiplayer/network session — it's removed from the single-
                 * player pause menu (see td5_hud_init_pause_menu). Wrap navigation
                 * over the live row count so QUIT TO MENU / EXIT GAME stay
                 * reachable and there's no gap. */
                /* [RADIO 2026-06-30] +1 row over the original (RADIO slider @
                 * row 2). */
                /* [END RACE NOW GATING 2026-07-02] END RACE NOW is now local-MP
                 * only (num_human_players>1) instead of always-present — see
                 * td5_hud_init_pause_menu for the matching row-skip. Row indices
                 * below are computed dynamically so cursor comparisons stay
                 * correct across all 3 combinations (SP / network-only MP /
                 * local split-screen MP). */
                int local_mp = (g_td5.num_human_players > 1);        /* local split-screen MP */
                int mp_any   = (g_td5.network_active || local_mp);   /* any MP (net or local) */
                /* [END RACE NOW DEV-ALWAYS 2026-07-20] DEV builds expose END RACE
                 * NOW in EVERY race (single-player too) so a race can be cut short
                 * to reach replays + end-of-race routines quickly. RELEASE keeps it
                 * gated to local split-screen MP. Must match the identical gate in
                 * td5_hud_init_pause_menu. */
#ifdef TD5RE_RELEASE
                int endrace_present = local_mp;
                int freecam_present = 0;   /* [FREE CAMERA] dev-only */
#else
                int endrace_present = 1;
                int freecam_present = 1;
#endif
                /* [GEO FREE ROAM F2-A] roam never finishes: no END RACE NOW (it would force a
                 * results table out of span-less progress); the only way out is LEAVE FREE ROAM.
                 * Must match the gate in td5_hud_init_pause_menu. */
                if (td5_roam_active()) endrace_present = 0;
                /* [FREE CAMERA 2026-08-04] FREE CAMERA sits directly under
                 * CONTINUE (dev builds only) — see the matching string-table
                 * order + skip in td5_hud_init_pause_menu. It's an action row,
                 * so the slider gate (cursor < 3) is unaffected; every action
                 * row below it shifts down by fc. */
                int fc = freecam_present ? 1 : 0;
                int row_continue = 3;
                int row_freecam  = freecam_present ? 4 : -1;          /* -1 = row not present */
                int row_restart  = 4 + fc;
                int row_endrace  = endrace_present ? (5 + fc) : -1;   /* -1 = row not present */
                int row_lobby    = mp_any ? (5 + fc + (endrace_present ? 1 : 0)) : -1;
                int row_quit     = 5 + fc + (endrace_present ? 1 : 0) + (mp_any ? 1 : 0);
                int row_exit     = row_quit + 1;
                int pause_rows   = row_exit + 1;
                /* Freeze cursor movement while a confirmation prompt (END RACE NOW
                 * or the local-MP RESTART/QUIT/EXIT confirm) is up so the highlight
                 * can't drift off the row mid-confirm. */
                if (!s_pause_endrace_confirm && !s_pause_action_confirm) {
                    if (key_down  && !s_prev_down)  s_pause_menu_cursor = (s_pause_menu_cursor + 1) % pause_rows;
                    if (key_up    && !s_prev_up)    s_pause_menu_cursor = (s_pause_menu_cursor + pause_rows - 1) % pause_rows;
                }

                /* Left/right adjusts sliders for rows 0-2.
                 * [CONFIRMED @ 0x0043C211] CONTINUOUS while held — (&DAT_004B135C)[cursor] ± 0.02f, clamp [0,1].
                 * Row 0 "VIEW"  (DAT_004B135C) → [0x00466EA8] view distance, no audio call [0x0043C379]
                 * Row 1 "MUSIC" (DAT_004B1360) → DXSound::CDSetVolume(frac*0xFFFF)        [0x0043C390]
                 * Row 2 "SOUND" (DAT_004B1364) → DXSound::SetVolume  (frac*0xFFFF) master [0x0043C3A8] */
                /* Diagnostic: log every frame when L/R is held during pause,
                 * so we can confirm input reaches this code path. */
                if (key_left || key_right) {
                    static int s_pause_input_seq = 0;
                    if ((s_pause_input_seq++ & 0x07) == 0) {  /* throttle 1-in-8 */
                        TD5_LOG_I(LOG_TAG,
                                  "PAUSE input: cursor=%d L=%d R=%d (slider gate cursor<2: %s)",
                                  s_pause_menu_cursor, key_left, key_right,
                                  s_pause_menu_cursor < 2 ? "PASS" : "BLOCKED");
                    }
                }
                /* [RADIO 2026-06-30] Three slider rows now: 0=VIEW, 1=SOUND,
                 * 2=RADIO (internet-radio volume). */
                if (s_pause_menu_cursor < 3) {
                    int delta = key_right ? +1 : (key_left ? -1 : 0);
                    if (delta) {
                        if (s_pause_menu_cursor == 0) {
                            float v = td5_save_get_view_distance() + (float)delta * 0.02f;
                            td5_save_set_view_distance(v);
                            TD5_LOG_I(LOG_TAG, "Pause slider VIEW: %.2f", td5_save_get_view_distance());
                        } else if (s_pause_menu_cursor == 1) {  /* SOUND (SFX master volume) */
                            int v = td5_save_get_sfx_volume() + delta * 2;
                            td5_save_set_sfx_volume(v);
                            td5_sound_set_sfx_volume(td5_save_get_sfx_volume());
                            s_pause_options_dirty = 1;  /* persist to td5re.ini on close [PART B] */
                            TD5_LOG_I(LOG_TAG, "Pause slider SOUND: %d", td5_save_get_sfx_volume());
                        } else {  /* cursor 2 = RADIO (internet-radio volume) */
                            int v = g_td5.ini.radio_volume + delta * 2;
                            if (v < 0)   v = 0;
                            if (v > 100) v = 100;
                            g_td5.ini.radio_volume = v;
                            td5_sound_set_radio_volume(v);  /* live-apply to the radio */
                            s_pause_options_dirty = 1;      /* persist to td5re.ini on close */
                            TD5_LOG_I(LOG_TAG, "Pause slider RADIO: %d", v);
                        }
                    }
                }

                /* Confirm (Enter). Rows: 3=CONTINUE 4=RESTART RACE
                 *   [5=END RACE NOW, local-MP only] [BACK TO LOBBY, MP only]
                 *   QUIT TO MENU / EXIT GAME. Row indices are the row_* locals
                 *   computed above (dynamic — see [END RACE NOW GATING
                 *   2026-07-02]). */
                if (key_enter && !s_prev_enter) {
                    if (s_pause_endrace_confirm) {
                        /* [END RACE NOW 2026-06-30] Second ENTER on the
                         * confirmation = YES. Force-finish the race for everyone,
                         * ranked by current track progress (no DNFs). In a net
                         * race, broadcast RACE_FORCE_FINISH (0x1A) so every machine
                         * ends + builds results together. Any player may trigger
                         * this (unlike host-only RESTART) — it just ends the race
                         * like QUIT/LOBBY do, so there is no one-sided re-init to
                         * reconcile. */
                        s_pause_endrace_confirm = 0;
                        s_pause_menu_active = 0;
                        if (net_actions_reliable()) {
                            /* [round F FA] in the lockstep: every machine ends the race
                             * on the same tick (net_apply_round_action) */
                            if (td5_net_request_race_action(TD5_NET_ACTION_ENDRACE))
                                s_net_action_wait = 1;
                        } else {
                        if (g_td5.network_active && td5_net_is_active()) {
                            uint8_t ff_msg[8] = {0x1A, 0, 0, 0, 0, 0, 0, 0};
                            td5_net_send(TD5_DXPDATA, ff_msg, 8);
                        }
                        td5_game_force_finish_race();
                        }
                        TD5_LOG_I(LOG_TAG, "Pause menu: END RACE NOW confirmed -> force-finishing race");
                    } else if (s_pause_action_confirm) {
                        /* [PAUSE CONFIRM 2026-07-02] Second ENTER on the
                         * RESTART/QUIT/EXIT confirmation = YES. Run the actual
                         * action body (shared with the no-confirm-needed path). */
                        int confirmed = s_pause_action_confirm;
                        s_pause_action_confirm = 0;
                        TD5_LOG_I(LOG_TAG, "Pause menu: action %d confirmed (split-screen MP)", confirmed);
                        td5_game_pause_execute_action(confirmed);
                    } else if (s_pause_menu_cursor == row_continue) {
                        /* CONTINUE — close the menu, resume the race. */
                        s_pause_menu_active = 0;
                    } else if (row_freecam >= 0 && s_pause_menu_cursor == row_freecam) {
                        /* [FREE CAMERA 2026-08-04] Close the pause menu but KEEP
                         * the sim paused (don't clear g_td5.paused), and hand
                         * pane 0's camera to the free-roam fly cam. Start/Esc
                         * later exits back to this menu (see the interception at
                         * the top of the pause-toggle block). Dev builds only —
                         * row_freecam is -1 in RELEASE so this is unreachable. */
                        s_pause_menu_active = 0;
                        td5_camera_freecam_enter();
                        TD5_LOG_I(LOG_TAG, "Pause menu: FREE CAMERA selected -> free-roam (sim stays paused)");
                    } else if (row_endrace >= 0 && s_pause_menu_cursor == row_endrace) {
                        /* [END RACE NOW 2026-06-30][GATED 2026-07-02] Arm the
                         * confirmation prompt (don't end yet). A second ENTER
                         * confirms; B/ESC cancels. Only reachable when
                         * row_endrace>=0, i.e. local split-screen MP
                         * (num_human_players>1) -- see the row-index locals above. */
                        s_pause_endrace_confirm = 1;
                        TD5_LOG_I(LOG_TAG, "Pause menu: END RACE NOW selected -> confirm prompt");
                    } else if (s_pause_menu_cursor == row_restart) {
                        /* RESTART RACE. [PAUSE CONFIRM 2026-07-02] In local
                         * split-screen MP, arm a Y/N confirm first (restarting is
                         * shared — a stray press shouldn't silently reset everyone
                         * else's race). Single-player and network-only (1 local
                         * human) keep the original immediate behavior. */
                        if (local_mp) {
                            s_pause_action_confirm = 1;
                            TD5_LOG_I(LOG_TAG, "Pause menu: RESTART RACE selected -> confirm prompt (split-screen MP)");
                        } else {
                            td5_game_pause_execute_action(1);
                        }
                    } else if (row_lobby >= 0 && s_pause_menu_cursor == row_lobby) {
                        /* BACK TO LOBBY [S31] -- only reachable when row_lobby>=0
                         * (any MP session). [PAUSE CONFIRM 2026-07-02] Same
                         * local-split-screen-MP confirm gating as RESTART RACE /
                         * QUIT TO MENU / EXIT GAME above -- it ends the shared
                         * race for every pad on the screen just like those do.
                         * Network-only (1 local human) keeps the original
                         * immediate behavior. */
                        if (local_mp) {
                            s_pause_action_confirm = 4;
                            TD5_LOG_I(LOG_TAG, "Pause menu: BACK TO LOBBY selected -> confirm prompt (split-screen MP)");
                        } else {
                            td5_game_pause_execute_action(4);
                        }
                    } else if (s_pause_menu_cursor == row_quit) {
                        /* QUIT TO MENU. [PAUSE CONFIRM 2026-07-02] Same
                         * local-split-screen-MP confirm gating as RESTART RACE
                         * above. */
                        if (local_mp) {
                            s_pause_action_confirm = 2;
                            TD5_LOG_I(LOG_TAG, "Pause menu: QUIT TO MENU selected -> confirm prompt (split-screen MP)");
                        } else {
                            td5_game_pause_execute_action(2);
                        }
                    } else if (s_pause_menu_cursor == row_exit) {
                        /* EXIT GAME. [PAUSE CONFIRM 2026-07-02] Same
                         * local-split-screen-MP confirm gating as RESTART RACE
                         * above. */
                        if (local_mp) {
                            s_pause_action_confirm = 3;
                            TD5_LOG_I(LOG_TAG, "Pause menu: EXIT GAME selected -> confirm prompt (split-screen MP)");
                        } else {
                            td5_game_pause_execute_action(3);
                        }
                    }
                }

                /* Joystick B = back = continue (close the menu), mirroring the
                 * frontend B=back convention. [PORT ENHANCEMENT 2026-06]
                 * [END RACE NOW 2026-06-30][PAUSE CONFIRM 2026-07-02] When
                 * either confirmation prompt is up, B cancels it (returns to the
                 * menu) instead of closing the menu — matching the "B = NO"
                 * footer. */
                {
                    int jb = (jnav & 0x20) ? 1 : 0;
                    if (jb && !s_prev_jb) {
                        if (s_pause_endrace_confirm)     s_pause_endrace_confirm = 0;
                        else if (s_pause_action_confirm) s_pause_action_confirm = 0;
                        else                              s_pause_menu_active = 0;
                    }
                    s_prev_jb = jb;
                }

                s_prev_down = key_down; s_prev_up = key_up;
                s_prev_left = key_left; s_prev_right = key_right;
                s_prev_enter = key_enter;
            }

            /* ESC again = continue; the PAUSE action also toggles the menu shut.
             * [END RACE NOW 2026-06-30][PAUSE CONFIRM 2026-07-02] When either
             * confirmation prompt is up, ESC cancels it (keeps the menu open)
             * instead of closing the menu — matching the "ESC = NO" footer. */
            if ((esc_edge || pause_act_edge) && pause_menu_was_active) {
                if (s_pause_endrace_confirm)     s_pause_endrace_confirm = 0;
                else if (s_pause_action_confirm) s_pause_action_confirm = 0;
                else                              s_pause_menu_active = 0;
            }

            /* Update graphical overlay (SELBOX + sliders). Rows: 0=VIEW,
             * 1=SOUND, 2=RADIO. The 3rd overlay arg carries the radio fraction
             * (it was the legacy MUSIC slot, repurposed). */
            float view_frac  = td5_save_get_view_distance();
            float radio_frac = (float)g_td5.ini.radio_volume / 100.0f;
            float sfx_frac   = (float)td5_save_get_sfx_volume()   / 100.0f;
            td5_hud_update_pause_overlay(s_pause_menu_cursor, view_frac, radio_frac, sfx_frac);

            /* SFX audio gating while paused (mirrors the original's MuteAll on
             * entry + per-row preview + UnMuteAll on exit):
             *   - menu open  → engine/skid SFX stay muted EXCEPT on the SOUND row
             *     ([REWORK 2026-06-05/S15] now cursor 1, was cursor 2 before the
             *     MUSIC row was removed), where un-muting lets the volume slider
             *     preview audibly. [CONFIRMED @ 0x0043BF70: ModifyOveride(1,...)]
             *   - menu just closed this frame → restore all SFX, and if we are
             *     resuming gameplay (CONTINUE / ESC / pad-B — NOT restart, quit-to-
             *     menu, or exit-game) replay the in-race music that pause-enter
             *     stopped. RESTART's race re-init re-plays it; the two exit paths
             *     leave it stopped so it doesn't bleed past the race. */
            if (s_pause_menu_active) {
                td5_sound_set_sfx_muted(s_pause_menu_cursor == 1 ? 0 : 1);
                /* [RADIO 2026-06-30] Preview the radio while the cursor sits on
                 * the RADIO row (2) so the volume slider is audible; otherwise the
                 * radio stays muted on the pause menu (mirrors the SFX preview on
                 * the SOUND row). */
                td5_plat_radio_set_playing(s_pause_menu_cursor == 2 ? 1 : 0);
            } else if (pause_menu_was_active && td5_camera_freecam_active()) {
                /* [FREE CAMERA 2026-08-04] Menu closed INTO free-roam: keep the
                 * race silent while flying (no engine/skid SFX, no music). The
                 * sim is frozen anyway; audio resumes when free-roam exits back
                 * to the menu and the user hits CONTINUE. */
                td5_sound_set_sfx_muted(1);
                td5_sound_set_paused(1);
                td5_plat_radio_set_playing(0);
            } else if (pause_menu_was_active) {
                /* [RESUME COUNTDOWN 2026-08-05] Local split-screen MP: on a
                 * genuine resume (CONTINUE / ESC / pad-B — not exit/restart/quit,
                 * which set the *_pending flags below), hold the field frozen and
                 * SILENT for a brief 3-2-1 shown in every pane, then restore audio
                 * + music and unfreeze at GO (tick_resume_countdown). Net races
                 * keep their own lockstep pause sync, and a live start-countdown
                 * must not be clobbered, so both are excluded. */
                /* [W6 item 2 2026-09-29] END RACE NOW closes the menu WITHOUT
                 * setting any of the *_pending flags (it force-finishes in place
                 * and lets check_race_completion fade to results), so it used to
                 * read as a genuine resume and armed the 3-2-1 — the user saw a
                 * countdown on a race that was already over. s_post_finish_cooldown
                 * is non-zero from td5_game_force_finish_race() by the time we get
                 * here, so it is the exact "the race is ending" discriminator.
                 * Kept OUT of resume_gameplay itself: the music/SFX restore below
                 * must still run on this path (that is W6 item 1). */
                int resume_gameplay =
                    (!s_pause_exit_pending && !s_pause_restart_pending && !g_td5.quit_requested);
                int arm_resume_cd = (resume_gameplay && s_post_finish_cooldown == 0 &&
                                     g_td5.num_human_players > 1 && !g_td5.network_active &&
                                     s_race_countdown_state == 0 && g_cameraTransitionActive == 0);
                if (arm_resume_cd) {
                    /* Keep it as silent + frozen as the open pause menu was; the
                     * countdown's GO re-enables SFX, un-pauses audio and restarts
                     * the in-race music (same calls the immediate-resume path below
                     * makes now). */
                    s_resume_countdown_ticks = TD5_RESUME_COUNTDOWN_TICKS;
                    s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
                    s_resume_countdown_state = 0;
                    td5_sound_set_sfx_muted(1);
                    td5_sound_set_paused(1);
                    TD5_LOG_I(LOG_TAG, "Resume countdown armed (%d ticks, %d/digit; audio held until GO)",
                              TD5_RESUME_COUNTDOWN_TICKS, TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT);
                } else {
                    td5_sound_set_sfx_muted(0);
                    td5_sound_set_paused(0);  /* [item 24] resume audio + restore music volume */
                    /* [W6 item 2 2026-09-29] Don't re-start the in-race music when
                     * the menu closed because END RACE NOW force-finished the race
                     * (s_post_finish_cooldown != 0) — the results fade is one tick
                     * away, so the track would blip on and straight back off. The
                     * un-mute above still runs so the menus get their audio back. */
                    if (resume_gameplay && s_post_finish_cooldown == 0) {
                        td5_sound_cd_play(g_td5.track_index % 10 + 1);  /* same call as InitRace step 16 */
                        TD5_LOG_I(LOG_TAG, "Pause resumed -> music restarted (track=%d)",
                                  g_td5.track_index % 10 + 1);
                    }
                }
                /* Pause menu just closed: re-anchor the chase-camera smoothing
                 * so the first resumed frame doesn't glide across the gap (esp.
                 * pausing right at the start, when the countdown spring is mid-
                 * settle). Render-only; cannot affect the sim. */
                td5_camera_snap_smoothing();
            }

            /* If the pause menu just closed (Continue / ESC) and a volume slider
             * changed, flush it to td5re.ini. The Exit path persists inline
             * above before its fade. [PART B 2026-06-02] */
            if (pause_menu_was_active && !s_pause_menu_active && s_pause_options_dirty) {
                g_td5.ini.sfx_volume   = td5_save_get_sfx_volume();
                g_td5.ini.music_volume = td5_save_get_music_volume();
                td5_ini_persist_options();
                s_pause_options_dirty = 0;
            }

            /* [S31 PAUSE SYNC] Net race: the sim freeze keys on the MERGED
             * pause bit so both machines stop on the same lockstep round.
             * Until the locally-opened menu's bit round-trips (~1 frame) the
             * sim keeps ticking under the menu -- identically everywhere. */
            if (!net_lockstep || s_net_pause_round) {
                g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
                ticks_this_frame++;
                td5_game_trace_stage("pause_menu", ticks_this_frame);
                continue;
            }
        } else if (net_lockstep && s_net_pause_round) {
            /* A REMOTE player paused: freeze the same rounds without a local
             * menu; the HUD draws the PAUSED BY overlay. */
            g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
            ticks_this_frame++;
            td5_game_trace_stage("pause_menu", ticks_this_frame);
            continue;
        }

        /* [S27] Controller-disconnect freeze: a required player's pad is gone.
         * Drain a tick exactly like the pause menu (skip physics + AI entirely)
         * so the whole field stops dead until the pad returns — distinct from the
         * start-countdown freeze below, which still ticks AI/engine-RPM. The
         * per-viewport reconnect modal is drawn in the HUD render path. The input
         * poll at the top of the loop keeps running so reconnect is detected. */
        if (s_disconnect_pause_active) {
            g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
            ticks_this_frame++;
            td5_game_trace_stage("pause_menu", ticks_this_frame);
            continue;
        }

        /* [FREE CAMERA 2026-08-04] Free-roam closes the pause menu but the sim
         * must STAY frozen — the menu's own freeze keys on s_pause_menu_active
         * (cleared on enter), so without this the field would resume moving
         * under the fly cam. Drain a tick exactly like the pause-menu / disconnect
         * freeze above (skip physics + AI). Input keeps being polled at the top
         * of the loop, so the Start/Esc exit still fires. Dev-only: active() is a
         * hard 0 in RELEASE. */
        if (td5_camera_freecam_active()) {
            g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
            ticks_this_frame++;
            td5_game_trace_stage("pause_menu", ticks_this_frame);
            continue;
        }

        /* [RESUME COUNTDOWN 2026-08-05] Split-screen MP: after the pause menu
         * closes, hold the field fully frozen (skip physics + AI, like the
         * disconnect/freecam freezes above) for a brief 3-2-1 shown in every
         * pane, then GO. Drives the same per-pane HUD digit as the race-start
         * countdown; g_td5.paused stays 0 so this never enters the start-
         * countdown sub-tick below. */
        if (s_resume_countdown_ticks > 0) {
            /* [GEO FREE ROAM F6-B] a roam sprint's 3-2-1 follows a teleport to the grid: keep the
             * chase camera solving (the car is held) so it settles behind the car instead of
             * showing the pre-teleport view until GO. Roam flavour only. */
            if (s_resume_countdown_roam) td5_camera_solve_tick_all();
            tick_resume_countdown();
            g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
            ticks_this_frame++;
            td5_game_trace_stage("pause_menu", ticks_this_frame);
            continue;
        }

        if (g_td5.paused) {
            /* Sub-tick body ordering matches RunRaceFrame @ 0x0042B580:
             *   UpdateRaceActors (reads OLD g_gamePaused)  @ 0x42B7C7
             *   ResolveVehicleContacts (unconditional)     @ 0x42BA0C
             *   UpdateRaceCameraTransitionTimer (LATE)     @ 0x42BA3A
             *   g_simTimeAccumulator -= 0x10000            @ 0x42BA94
             *   if (gate == 0) g_simulationTickCounter++   @ 0x42BAA1
             *
             * The countdown decrement runs AFTER physics so physics on the
             * gate-clearing sub-tick uses the OLD paused=1, while the counter
             * increment below sees the NEW paused=0 and ticks up. This makes
             * the port's sim_tick=1 row match the original's sim_tick=1 row:
             * a paused-physics snapshot (vel=0).
             *
             * Poll input during countdown so player can rev the engine.
             * Physics runs with g_game_paused=1, which only updates
             * engine RPM (no vehicle movement). */
            td5_physics_set_paused(1);
            for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
                /* state==1 = player. Also run for slot 0 under PlayerIsAI=1
                 * to mirror the orig's Frida-hook scoping at
                 * td5_quickrace_hook.js:381 — slot[0].state=0 is scoped to
                 * UpdateRaceActors body ONLY; UpdatePlayerVehicleControlState
                 * fires BEFORE that with state[0]=1. Without this hybrid step,
                 * slot 0's throttle_state / encounter_steering_cmd are never
                 * written by the "no input" path (ts=1, enc_steer=0) before
                 * the AI tick. Then when AI early-returns (script blocking,
                 * e.g. Blueridge heading-misalignment recovery), the snapshot
                 * still carries the injected sub_tick=0 values instead of the
                 * orig's UpdatePlayerVehicleControlState outputs. */
                if (s_slot_state[i].state == 1 ||
                    (i == 0 && g_td5.ini.player_is_ai))
                    td5_input_update_player_control(i);
            }
            /* Zero steering_command at the START of each paused sub-tick.
             * Frida-traced 2026-05-15 on 0x004340C0: every paused-tick AI
             * call has actor->steering_command = 0 on entry, despite the
             * function unconditionally writing to +0x30C. The original must
             * zero steering_command between paused sub-ticks (likely inside
             * UpdateRaceActors @ 0x00436A70 or via a paused-branch helper).
             *
             * Resetting BEFORE AI (rather than after) preserves the AI-
             * written value at the end-of-sub-tick snapshot, matching the
             * orig snapshot which captures the AI-write each paused sub-tick
             * (typically saturated cascade value 0x4000=16384). Pre-AI zero
             * still prevents 121-tick cascade accumulation.
             *
             * Round 1 commit e6622f2 placed this clear post-AI; Agent F + E
             * Round 2 independently identified the placement was wrong — the
             * snapshot was capturing the cleared value (port=0) instead of
             * the AI's computed value, producing universal "port=0 vs orig=
             * non-zero" divergence on all 6 slots across all scenarios. */
            for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
                if (s_slot_state[i].state == 3) continue;
                TD5_Actor *cd_actor = td5_game_get_actor(i);
                if (cd_actor)
                    cd_actor->steering_command = 0;
            }

            /* AI runs during countdown — matches RunRaceFrame @ 0x42B580
             * which calls UpdateRaceActors → UpdateActorTrackBehavior
             * (0x00434FE0) unconditionally per sub-tick. UpdateActorTrackBehavior
             * does NOT check g_gamePaused — the AI cascade writes
             * steering_command (+0x30C) every paused sub-tick. */
            /* [round Z ZE item 1] per-car order on the countdown ticks too (traffic integrates
             * every countdown tick, so a later traffic car reads an earlier one's new pose) */
            const int cd_interleave = !td5_roam_active() && actor_order_faithful();
            if (!td5_roam_active() && !cd_interleave) td5_ai_tick();   /* roam: no AI (F0b td5_ai.c:2189 gate) */

            /* Physics during countdown: run on first + last 3 paused
             * sub-ticks; skip the middle ~117 sub-ticks.
             *
             * RE basis: UpdateVehicleActor @ 0x00406650 + IntegrateVehiclePoseAndContacts
             * @ 0x00405E80 are CALLED unconditionally during pause in the
             * original — the paused branch (0x00406881) only skips the
             * dynamics dispatch (404030 / 404EC0 / 403D90). The
             * IntegrateVehiclePoseAndContacts chain (LAB_0040690B) runs
             * regardless and applies gravity + ground-snap + suspension
             * response every paused sub-tick.
             *
             * State-replay snapshot (2026-05-15) shows orig actor[1]
             * sub_tick=0..120 keeps wheel_contact_bitmask=0,
             * surface_type_chassis=0, wheel_load_accum_*=0,
             * linear_velocity_y=0, world_pos_y unchanged.
             * This is the integrator converging to steady-state for a
             * stationary car welded to the ground: ground-snap
             * recomputes lvy to (avg_ground - prev_y) - g which equals
             * -g while stationary, then the suspension response zeroes
             * out the per-wheel state.
             *
             * Port's td5_physics_tick chain does NOT converge to this
             * zero state in one tick — it produces wcb=6,
             * surface_type_chassis=1, wheel_load_accum_FL=1900, lvy=64
             * after the first paused sub-tick. Running it for all 121
             * paused sub-ticks accumulates those deltas into the
             * sub_tick=1 snapshot (244 labeled divergences).
             *
             * Mitigation strategy: run physics on the FIRST paused
             * sub-tick to perform the initial ground-snap from the
             * spawn pose, then SKIP physics on the middle ~117 paused
             * sub-ticks (the car isn't moving so the integrator has no
             * useful work — except producing port-vs-orig drift), then
             * run physics on the LAST 3 paused sub-ticks so the
             * transition into racing tick 1 sees a freshly-integrated
             * pose.
             *
             * Result on Honolulu PlayerIsAI=1 baseline:
             *   sub_tick=0: 390 → 383 (-7)
             *   sub_tick=1: 244 → 179 (-27%)
             *   racing tick 1: 636 → 636 (=0)
             *   total racing 1..15 aggregate: 9873 → 9859 (-14)
             *
             * The residual ~179 divergences at sub_tick=1 are downstream
             * of port-physics-vs-orig-physics (e.g. actor[2]
             * wheel_load_accum=-1172 = orig sub_tick=0 stale value,
             * vs orig sub_tick=1 = 876 from orig's converging
             * suspension chain). Fixing those requires editing
             * td5_physics.c, which is out of scope for this single-file
             * gate fix. */
            {
                /* [integ round Z] s_countdown_physics_ticks is reset at race init (step 10). The old
                 * in-place reset fired only when simulation_tick_counter CHANGED to 0, but it is still 0
                 * from the previous race's own countdown, so from the second race of a launch on the
                 * first countdown tick never integrated: a selftest row ran differently alone and after
                 * another race. TD5RE_COUNTDOWN_RESET_FIX=0 keeps the old reset (A/B). */
                static uint32_t s_countdown_last_sim_tick = (uint32_t)-1;
                if (!td5_env_flag_on("TD5RE_COUNTDOWN_RESET_FIX") &&
                    s_countdown_last_sim_tick != g_td5.simulation_tick_counter &&
                    g_td5.simulation_tick_counter == 0u)
                {
                    s_countdown_physics_ticks = 0;
                }
                s_countdown_last_sim_tick = g_td5.simulation_tick_counter;

                int is_last_paused =
                    (g_cameraTransitionActive > 0 &&
                     g_cameraTransitionActive <= 3 * TD5_COUNTDOWN_DECR);

                if (s_countdown_physics_ticks < 1 || is_last_paused) {
                    if (cd_interleave) actor_tick_interleaved(0, 0);
                    else td5_physics_tick();
                    if (s_countdown_physics_ticks < 1)
                        s_countdown_physics_ticks++;
                } else if (cd_interleave) {
                    actor_tick_interleaved(1, 0);   /* engine step (racers) + traffic step, per slot */
                } else {
                    /* Mirror the engine-RPM portion of orig's paused branch
                     * (UpdateVehicleActor @ 0x00406881-0x00406908). The full
                     * td5_physics_tick() is skipped on these middle ~117
                     * paused sub-ticks (see comment block above), but the
                     * engine smoother + paused housekeeping (prev_race_pos
                     * copy, scf clear, AI engine pin, scf-from-cardef-on-
                     * high-RPM gate) MUST run every paused sub-tick to match
                     * orig's RPM convergence from 400 → ~1200 by sub_tick=1.
                     *
                     * Skipping these closed the engine_speed_accum cluster:
                     * 42 fields across 7 scenarios at sub_tick=1 (port=400 or
                     * 800 vs orig=1193-1200 per AI slot, smaller delta on
                     * player slots).
                     *
                     * IntegrateVehiclePoseAndContacts is INTENTIONALLY still
                     * skipped — the port's integrator does not converge to
                     * orig's zero state during stationary countdown, which
                     * is the reason this gate exists. */
                    td5_physics_run_paused_engine_step();
                    /* [FIX 2026-05-26 traffic-countdown-stall] Traffic (6..11)
                     * MUST integrate every countdown sub-tick — orig runs
                     * UpdateTrafficActorMotion unconditionally so traffic
                     * accelerates during the countdown and enters the race at
                     * speed. The engine step above is racer-only; this runs the
                     * traffic friction+pose on the skipped middle sub-ticks.
                     * Without it traffic starts the race from rest and the
                     * steering controller deadlocks (Moscow stuck/spin). */
                    td5_physics_run_paused_traffic_step();
                }
            }

            /* (steering_command reset moved to BEFORE td5_ai_tick() above,
             * so the end-of-sub-tick snapshot captures the AI write rather
             * than the cleared zero. Pre-AI zero still prevents 121-tick
             * cascade accumulation.) */

            /* Run update_race_order during countdown sub-ticks too.
             * Original UpdateRaceActors @ 0x00436A70 calls UpdateRaceOrder
             * unconditionally each sub-tick. Without this, port's
             * g_raceOrderTable stays at identity [0..5] until tick=1,
             * while the original's countdown walker may have established
             * a staggered span_high_water permutation that's preserved
             * across ticks. Per UpdateVehicleActor's paused branch
             * (0x00406888), prev_race_position = race_position is copied
             * each paused sub-tick, so by tick=1 entry, prev_race_position
             * reflects the post-sort race_position from the last
             * countdown sub-tick. */
            update_race_order();
            for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
                if (s_slot_state[i].state == 3) continue;
                TD5_Actor *pa = td5_game_get_actor(i);
                if (pa)
                    pa->prev_race_position = pa->race_position;
            }
            /* [2026-06-08 procedural FX] Advance VFX (particle position/size/
             * lifetime + tire-track aging) during the COUNTDOWN too. The normal
             * call lives only in the unpaused branch below, so smoke spawned by
             * revving on the line otherwise sat frozen at its spawn pose/size —
             * the "frozen disc behind the car at the start". This is the COSMETIC
             * particle update only (no rand(), no actor-sim writes — rand() is
             * confined to the spawners), so it cannot desync the lockstep sim. */
            td5_vfx_tick();
            /* Chase camera runs AFTER physics — matches RunRaceFrame
             * (0x0042B580). Countdown still updates the camera so the
             * fly-in/idle-orbit animates while the grid counts down. */
            td5_camera_solve_tick_all();
            /* Countdown decrement runs LATE in the sub-tick, matching
             * UpdateRaceCameraTransitionTimer at 0x42BA3A. On the sub-tick
             * where the timer reaches 0, this flips g_td5.paused 1→0; the
             * counter gate below then sees paused=0 and increments.
             *
             * [PORT 2026-06] While the first-race tutorial overlay is up, DO NOT
             * tick the countdown — freezing g_td5.paused at 1 holds the grid
             * until the player dismisses the overlay (td5_tutorial.c). */
            /* [SCENERY STREAMING] ...and hold it the same way while the road
             * ahead of the grid has no scenery yet, so the race does not start
             * looking at the untextured fallback ribbon. Bounded, unlike the
             * tutorial hold beside it, because a wedged worker has nobody to
             * press a button (see td5_tgstream_hold). */
            if (!td5_tutorial_is_active() && !td5_tgstream_hold())
                tick_race_countdown();
            g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
            ticks_this_frame++;
            /* Trace BEFORE counter++: Frida emits post_progress on
             * UpdateRaceCameraTransitionTimer.onEnter @ 0x42BA3A, which
             * fires BEFORE the counter bump at 0x42BAA1. Matching that
             * order means the post_progress row for the clearing sub-tick
             * carries counter=0 (paused physics snapshot, sim_tick=0),
             * and counter=1 first appears on the NEXT sub-tick — which
             * has already run non-paused physics once. That's how the
             * original binary's sim_tick=1 post_progress row has
             * non-zero AI velocities. Previously the port bumped the
             * counter on the clearing sub-tick BEFORE emitting, so its
             * sim_tick=1 post_progress captured the paused-physics state
             * instead. [RE basis: 0x42B7C7 UpdateRaceActors →
             * 0x42BA0C ResolveVehicleContacts → 0x42BA3A
             * UpdateRaceCameraTransitionTimer onEnter (trace emit) →
             * 0x42BAA1 counter++] */
            td5_game_trace_stage(g_td5.paused ? "countdown" : "post_progress",
                                 ticks_this_frame);
            if (!g_td5.paused) {
                g_td5.simulation_tick_counter++;
                TD5_LOG_I(LOG_TAG, "Race countdown cleared on sub-tick — counter now 1, next sub-tick runs unpaused physics");
            }
            /* --- Per-actor wrap normalization (countdown sub-tick) ---
             * Original RunRaceFrame @ 0x0042B580 runs the
             * NormalizeActorTrackWrapState loop at the END of EVERY
             * sub-tick (the gRaceCameraTransitionGate gate only suppresses
             * the simulation_tick_counter increment, not the wrap pass).
             * On the very first sub-tick (countdown sub-tick=0), this
             * derives actor+0x82 (span_normalized) from actor+0x84
             * (span_accum) for the first time — seeded by
             * td5_track_init_actor_segment_placement during spawn.
             *
             * Without this call in the paused branch, the next sub-tick
             * (sim_tick=1, unpaused) reads +0x82 = 0 in its post_physics
             * emit, causing the AI cascade to use target span 4 for every
             * slot, saturating steering output at +16384 for all six
             * (vs original full -23904..+40672 range).
             * [Confirmed via diff_race Edinburgh PlayerIsAI=1: port
             *  emitted span_norm=0 for all 6 slots at sim_tick=1; original
             *  emits 62, 65, 68, 59, 56, 53.]
             *
             * [BUGFIX 2026-05-26 traffic-stale-span-norm] Loop bound was
             * TD5_MAX_RACER_SLOTS (6) — only racers got their +0x82
             * (span_normalized) synced per sub-tick. Orig RunRaceFrame
             * @ 0x0042B580 bounds the loop at g_racerCount (= 12 with
             * traffic) so traffic slots 6-11 also normalize. Without it,
             * traffic span_normalized stayed frozen at its spawn value
             * while span_raw advanced → render span-cull (td5_render.c
             * uses +0x82) dropped the car bodies (only shadows rendered)
             * and minimap plotted stale/off-road positions. */
            {
                int norm_count = td5_roam_active() ? 0 : td5_game_get_total_actor_count();   /* roam: span -1 stays -1 */
                for (i = 0; i < norm_count; i++) {
                    TD5_Actor *lap_actor;
                    /* s_slot_state only covers racer slots 0..5; traffic
                     * slots 6-11 are never state==3 during normal play. */
                    /* [TRAFFIC NORM 2026-09-29] Bound the disabled-racer skip at
                     * g_traffic_slot_base, not TD5_MAX_RACER_SLOTS (16): in a
                     * 6-racer field slots 6..15 are TRAFFIC but their racer
                     * s_slot_state is 3, so they were skipped and their +0x82
                     * froze at the spawn span. Traffic then read route headings
                     * from the wrong span, armed heading recovery and braked
                     * into the walls (worst at forks). */
                    if (i < g_traffic_slot_base && s_slot_state[i].state == 3)
                        continue; /* disabled */
                    lap_actor = td5_game_get_actor(i);
                    if (lap_actor) {
                        td5_track_normalize_actor_wrap(lap_actor);
                    }
                }
            }
            td5_game_tickhash_tick('C');   /* [round Y YK] DEV per-tick state hash */
            continue;
        }
        td5_physics_set_paused(0);

        /* [round Y YK] race end per tick: the finish check (CheckRaceCompletionState @ 0x00409E80 runs once per
         * RunRaceFrame with the frame's accumulator) runs here at the head of every race tick with one tick of
         * delta, so the tick a finish is seen on no longer depends on how many ticks a frame drained. */
        /* [round F FA item 2] INFECT conversions at a sim tick: the arrest happens
         * inside a tick, so converting at the next tick (not at the next rendered
         * frame) lands on the same tick on every netplay peer. frame_check_completion_ex
         * runs them too; this covers TD5RE_RACE_END_PER_TICK=0. */
#ifndef TD5RE_RELEASE
        td5_game_test_arrest_tick();   /* [round F FA] DEV: TD5RE_TEST_ARREST (before the
                                        * conversion below, like a ram from the last tick) */
#endif
        if (td5_game_infect_per_tick()) td5_game_process_pending_infections();
        if (td5_game_race_end_per_tick()) frame_check_completion_ex(TD5_TICK_ACCUMULATOR_ONE);

        /* Continue ticking the countdown timer through the post-paused level==0
         * window so the "1" indicator stays visible for the full ~40 sub-ticks
         * then hides cleanly at timer==0. Mirrors orig's per-frame call to
         * UpdateRaceCameraTransitionTimer @ 0x0040A490 which is invoked
         * regardless of paused state. */
        if (g_cameraTransitionActive > 0 && !td5_tutorial_is_active() &&
            !td5_tgstream_hold()) {
            tick_race_countdown();
        }

        /* Input record/playback is handled inside td5_input_poll_race_session(). */

        /* --- Per-slot player control update ---
         * state==1 = active player. Also run for slot 0 under PlayerIsAI=1
         * to mirror the orig's Frida-hook scoping at td5_quickrace_hook.js:381
         * (slot[0].state=0 is scoped to UpdateRaceActors body only).
         * See paused-branch comment above for full rationale. */
        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            if (s_slot_state[i].state == 1 ||
                (i == 0 && g_td5.ini.player_is_ai)) {
                td5_input_update_player_control(i);
            }
        }

        /* --- Core simulation: AI, physics, contacts ---
         * AI must run BEFORE physics: original UpdateRaceActors @ 0x00436A70
         * interleaves ComputeAIRubberBandThrottle → UpdateActorTrackBehavior
         * → UpdateVehicleActor per slot. The port approximates by ordering
         * AI then physics each tick, so encounter_steering_cmd (+0x33E) is
         * written before td5_physics_update_ai @ 0x00404EC0 reads it
         * (throttle gate > 0x20 at 0x404EF4). */
        /* Trace-stage labels match the Frida reference:
         *   pre_physics = UpdateRaceActors.onEnter      @ 0x42B7C7
         *   post_physics = ResolveVehicleContacts.onEnter @ 0x42BA0C
         *     (after per-actor dynamics, before inter-actor contact resolve)
         *   post_ai = ResolveVehicleContacts.onLeave    @ 0x42BA0C
         *     (after dynamics + contact resolve, the first point the
         *      original binary's per-tick post-physics state is stable)
         *
         * Port's td5_physics_tick already runs per-actor dynamics followed
         * by inter-actor contact resolution in one call — there is no
         * split point to emit a distinct post_physics. For now post_physics
         * and post_ai emit at the same point (after td5_physics_tick),
         * both carrying the same actor state; the comparator keys by
         * (sim_tick, stage, kind, id) so having both labels means /diff-race
         * with either --stage post_ai or --stage post_physics lines up
         * with the reference.
         *
         * Previously port emitted "post_ai" BEFORE physics, which made
         * /diff-race --stage post_ai (or the default post_progress via
         * upstream propagation) show all AI slots with vel=0 at sim_tick=1
         * while the reference had the full post-tick state. */
        td5_game_trace_stage("pre_physics", ticks_this_frame);
        /* [GHOST REPLAY 2026-07-18] On a View Replay with ghost recording on,
         * pose every actor straight from the recorded buffer and SKIP the whole
         * sim (AI, race-end brake, physics, metrics, arcade). Traffic is posed
         * and made visible manually from its recorded per-tick alpha -- never
         * spawned by the spawn logic -- so opponents AND traffic reproduce the
         * driven race exactly and cannot deviate. Otherwise run the normal sim
         * (this is also the legacy TD5RE_GHOST_REPLAY=0 input re-sim path). */
        if (td5_roam_active() ? td5_replay_roam_playing()
                              : (td5_game_is_replay_active() && td5_replay_ghost_enabled())) {
            /* [round F FB item 1] a city-race replay poses AFTER td5_roam_race_tick (below): here only the
             * check that last tick's posed actors came through this tick's rebase intact */
            if (td5_roam_active()) td5_replay_roam_audit_tick();
            else td5_replay_pose_tick((uint32_t)g_td5.simulation_tick_counter);
        } else {
        /* [GEO FREE ROAM F2-A] one human racer, no AI/traffic/rubber band/cops: gating the
         * whole tick also removes the phantom-peer search (every slot is span -1, dist 0) */
        /* [round Z ZE item 1] TD5RE_ACTOR_ORDER_FAITHFUL=1 (default): the original's per-car
         * order, AI(i) then physics(i) for each slot, V2V once after [UpdateRaceActors
         * 0x00436A70; ResolveVehicleContacts 0x0042BA0C], so a later car's AI reads an earlier
         * car's position from THIS tick. =0: all AI, then all physics (the old port order).
         * Free roam keeps the split order (TD5RE-only; its AI is td5_roam_*). */
        if (!td5_roam_active() && actor_order_faithful()) {
            actor_tick_interleaved(0, 1);
        } else {
        if (!td5_roam_active()) td5_ai_tick();
        else {
            td5_roam_ai_tick();    /* [GEO FREE ROAM F7] the opponents' route driver (no-op without a race) */
            td5_roam_traffic_tick();   /* [GEO FREE ROAM F8] ambient traffic: spawn ring + lane follower */
            td5_roam_cops_tick();      /* [GEO FREE ROAM F10] police: patrol, notice, pursuit, bust */
        }

        /* [S26 2026-06-05] Race-end auto-brake for the HUMAN player(s). Once the
         * finish line triggers the end transition (race_end_fade_state > 0), the
         * human loses control and the car brakes itself to a stop. The normal
         * per-slot input update (td5_input_update_player_control, gated on
         * s_slot_state.state==1) STOPS for a slot the moment it finishes, so the
         * brake must be forced here instead — AFTER td5_ai_tick (so a finished
         * slot that gets AI-coasted is overridden) and BEFORE td5_physics_tick
         * (so the brake is integrated THIS tick). Human slots only: an AI-driven
         * slot 0 (attract mode) and AI co-op slots keep driving. */
        /* [MP per-viewport finish 2026-06-13] Brake a human slot to a stop
         * EITHER when the whole race is ending (global fade) OR the moment THAT
         * player personally finishes — so a finished split-screen player coasts
         * to a halt in their own pane while the others keep racing. A finished
         * slot's state flips to 2, so td5_input_update_player_control already
         * stopped feeding it input (it coasts); forcing the brake here brings it
         * to rest instead of drifting on momentum. */
        for (int fb = 0; fb < TD5_MAX_RACER_SLOTS; fb++) race_end_brake_slot(fb);

        td5_physics_tick();
        }   /* end split order */

        /* [#10 race telemetry] Accumulate per-racer summary metrics for this
         * LIVE race sim tick (top/avg speed, collisions, air time, drifts).
         * Placed here — after the live td5_physics_tick(), inside the
         * deterministic sub-tick loop and PAST the countdown/pause `continue`
         * guards above — so it runs exactly once per genuine race tick from
         * replicated state only (lockstep- and replay-deterministic). The
         * countdown-boundary td5_physics_tick() call does NOT accumulate (cars
         * are stationary during the count-in). Cheap; runs regardless of the
         * summary-screen knob so the data is always available for A/B. */
        td5_physics_accumulate_metrics();
        }   /* end normal-sim block (skipped when ghost-replay poses instead) */

        td5_game_trace_stage("post_physics", ticks_this_frame);
        td5_game_trace_stage("post_ai", ticks_this_frame);

        /* Wanted mode: decay target-tracker marker per sub-tick
         * (DecayTrackedActorMarkerIntensity @ 0x43D7E0) */
        if (g_td5.wanted_mode_enabled) {
            tick_wanted_target_tracker();
        }

        td5_game_trace_stage("post_track", ticks_this_frame);

        /* --- VFX tick (tire tracks, particle lifetimes) --- */
        td5_vfx_tick();

        /* --- Weather density zoning (per active view) ---
         * Orig UpdateAmbientParticleDensityForSegment @ 0x004464B0, called in
         * RunRaceFrame's sim phase right after the general particle update
         * (UpdateRaceParticleEffects), once per view, unrolled @ 0x0042ba3c /
         * 0x0042ba5e. Walks the LEVELINF density-pair table keyed on the actor's
         * current span (+0x80) and ramps the active raindrop count +/-1 per
         * sub-tick toward the per-span target, so rain fades in/out as the
         * player drives through rain zones. Inside the per-sub-tick loop to
         * match the original's cadence. */
        {
            int wview = g_td5.viewport_count > 0 ? g_td5.viewport_count : 1;
            if (wview > TD5_MAX_VIEWPORTS) wview = TD5_MAX_VIEWPORTS;   /* [round F FB item 5] rain in every pane (was 2) */
            for (int wv = 0; wv < wview; wv++) {
                TD5_Actor *wa = td5_game_get_actor(g_actorSlotForView[wv]);
                if (wa) td5_vfx_update_ambient_density(wa, wv);   /* [round F FB item 5] roam: the session's WEATHER */
            }
        }

        /* --- Per-actor tire-track emitter dispatch moved to render path ---
         * Original: UpdateTireTrackEmitterDispatch @ 0x43FAE0 has a SINGLE
         * caller — RenderRaceActorForView @ 0x0040C120 (LAB_0040c7ba). Sim
         * tick only runs UpdateTireTrackPool() (per-slot intensity decay),
         * NOT the per-actor emit step. Dispatch now happens in
         * td5_render_actors_for_view, gated per view, so smoke spawns into
         * the correct per-view particle bank.
         * [CONFIRMED @ 0x40C120 + 0x43FAE0 function_callers]. */

        /* --- Update race order (bubble sort by span position) --- */
        if (!td5_roam_active())    /* roam: one racer, nothing to order (all spans -1 tie) */
            update_race_order();
        else {
            td5_roam_race_tick();  /* [GEO FREE ROAM F6-B] sprint progress on the route polyline */
            td5_replay_roam_pose_tick();   /* [round F FB item 1] a city-race replay: frame k of the race (self-gated) */
            td5_replay_ghost_pose_tick();  /* [round F FB item 2] the time-trial ghost (self-gated; render-only slot) */
        }

        /* --- Per-viewport camera update (post-physics) ---
         * Must run AFTER physics + AI + track + update_race_order,
         * matching UpdateChaseCamera near the tail of RunRaceFrame's
         * sim-tick loop (0x0042B580). See cache_angles call earlier
         * in this loop for the full rationale. */
        td5_camera_solve_tick_all();
        td5_game_trace_stage("post_camera", ticks_this_frame);

        /* --- Per-actor wrap normalization ---
         * [BUGFIX 2026-05-26 traffic-stale-span-norm] Bound at active actor
         * count (12 with traffic), not TD5_MAX_RACER_SLOTS (6). Orig
         * RunRaceFrame @ 0x0042B580 normalizes slots 0..g_racerCount-1 every
         * sub-tick. Capping at 6 left traffic span_normalized frozen → render
         * span-cull dropped car bodies (shadow-only) + off-road minimap dots. */
        {
            int norm_count = td5_roam_active() ? 0 : td5_game_get_total_actor_count();   /* roam: span -1 stays -1 */
            for (i = 0; i < norm_count; i++) {
                TD5_Actor *lap_actor;
                /* s_slot_state only covers racer slots 0..5; traffic
                 * slots 6-11 are never state==3 during normal play. */
                /* [TRAFFIC NORM 2026-09-29] See the countdown loop above: skip
                 * only disabled RACER slots, never traffic slots 6..15. */
                if (i < g_traffic_slot_base && s_slot_state[i].state == 3)
                    continue; /* disabled */
                lap_actor = td5_game_get_actor(i);
                if (lap_actor) {
                    /* Track owns span normalization only. Race progression stays here. */
                    td5_track_normalize_actor_wrap(lap_actor);
                }
            }
        }

        /* [GHOST REPLAY 2026-07-18] Snapshot every actor's finalized transform
         * for this LIVE sub-tick, keyed on simulation_tick_counter (pre-
         * increment, so the record and pose indices line up). Gated on the
         * recorder being armed -> only a normal (non-replay) race with ghost
         * recording enabled records; the pose branch above never reaches here
         * as a recorder. */
        if (td5_replay_is_recording())
            td5_replay_record_tick((uint32_t)g_td5.simulation_tick_counter);
        td5_replay_roam_record_tick();   /* [round F FB item 1] the city race (self-gated: roam, RACING / FINISHED) */

        /* --- Per-actor race progression (sub-tick cadence) ---
         *
         * Original (0x00406650 UpdateVehicleActor) calls
         *   AccumulateVehicleSpeedBonusScore (0x0040A3D0) — per-tick, gated on Ultimate
         *   AdvancePendingFinishState        (0x0040A2B0) — per-tick, decrements +0x344
         *   DecayUltimateVariantTimer        (0x0040A440) — per-tick from contact paths
         * from inside UpdateRaceActors (which itself runs from the sub-tick loop of
         * RunRaceFrame). Only the checkpoint-scan & finish-state promotion
         * (CheckRaceCompletionState @ 0x00409E80) runs once per frame — see the
         * pre-sub-tick call site in td5_game_run_race_frame for that.
         *
         * accumulate_speed_bonus contains a (simulation_tick_counter & 3) == 0
         * gate that models the original's per-sub-tick throttle at 0x00409E24;
         * this gate stays valid because the counter still advances per sub-tick. */
        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            if (s_slot_state[i].state == 3) continue; /* disabled */
            /* Race timer: matches UpdateVehicleActor @ 0x00406650 +0x34c
             * increment — once per sub-tick, gated on actor+0x328 (finish).
             * Sub-tick loop only runs with paused=0, so the countdown gate
             * is implicit (the countdown path has its own `continue`). */
            if (s_metrics[i].post_finish_metric_base == 0) {
                s_metrics[i].cumulative_timer++;
            }
            if (!td5_roam_active())    /* roam: no checkpoint timer */
                tick_pending_finish_timer(i);
            accumulate_speed_bonus(i);
            decay_ultimate_timer(i);
            sync_actor_race_metrics(i);
        }

        /* --- Per-non-paused-tick world animation advances ---
         * [FPS-DECOUPLE 2026-06-07] Sky rotation, tracked-marker (billboard
         * strobe, 0x43CDC0) phase and fog fade run once per non-paused sim tick — matching
         * the original's "per non-paused tick" cadence (AdvanceGlobalSkyRotation
         * @0x43D7C0). They were previously called from the per-viewport render
         * loop, which advanced them per rendered frame *and* per viewport, so the
         * sky spun ~2x too fast at 60 fps single-screen and worse at higher
         * refresh / in split-screen. On the fixed 30 Hz tick they are frame-rate-
         * and viewport-count-independent. */
        if (!g_td5.paused) {
            td5_render_advance_sky_rotation();
            td5_vfx_advance_tracked_marker_phases();
            td5_render_per_tick_fog_fade();
            /* [TRAFFIC BATTLE checkpoints] Advance the deadline chaser once per
             * fixed sim tick (frame-rate-independent + lockstep-safe). No-op
             * unless the CHECKPOINTS win condition armed it. */
            battle_chase_tick();
            /* [TRAFFIC BATTLE FINISH TIMER] Advance the first-finisher countdown
             * on the same fixed-tick cadence (lockstep-safe). No-op until a racer
             * finishes / outside battle mode. */
            battle_finish_timer_tick();
            /* [CHAOS CO-OP 2026-09-29] Poll each team's milestone and run the
             * swap countdown on the SAME fixed 30 Hz cadence, for the same
             * reason: the checkpoint-crossing site lives under
             * advance_pending_finish_state, which runs per RENDERED frame.
             * No-op outside CHAOS CO-OP. */
            td5_chaos_tick();
            /* [round F FF item 2] MOD SCRIPTING: race events + timers at the sim cadence,
             * after the per-car update and race order. No-op without a live script. */
            td5_script_tick();
        }

        /* --- Consume one tick --- */
        g_td5.sim_time_accumulator -= TD5_TICK_ACCUMULATOR_ONE;
        ticks_this_frame++;
        /* post_progress emits with pre-increment counter — matches Frida's
         * UpdateRaceCameraTransitionTimer.onEnter @ 0x42BA3A, which fires
         * BEFORE the counter bump at 0x42BAA1. */
        td5_game_trace_stage("post_progress", ticks_this_frame);
        g_td5.simulation_tick_counter++;
        td5_game_tickhash_tick('R');   /* [round Y YK] DEV per-tick state hash */
        td5_selftest_sim_tick();       /* [round Y YK] the suite's race samples + tick-budget end, per tick */
    }
    if (rj_catchup && g_td5.sim_time_accumulator > 0x1FFFFu)
        g_td5.sim_time_accumulator = 0x10000u;   /* the replay's pacing must not leak into live play */
    td5_rand_set_phase(1);   /* [round Y YK] DEV rand audit: back to the race frame outside the sim tick */
    return ticks_this_frame;
}

static void frame_interpolate(int net_lockstep, int ticks_this_frame)
{
#ifndef TD5RE_RELEASE
    /* [FREE CAMERA PROBE] Dev diagnostic for "does the car move while flying".
     * Logs slot 0's authoritative sim pose (world_pos), the velocity the body
     * mesh is extrapolated by, the interpolated render_pos every non-mesh
     * consumer reads, and the fraction driving both. Off unless
     * TD5RE_FREECAM_PROBE=1, so a normal fly-around costs one branch. */
    if (td5_camera_freecam_active() && td5_env_flag_off("TD5RE_FREECAM_PROBE")) {
        TD5_Actor *pa = td5_game_get_actor(0);
        if (pa) {
            TD5_LOG_I(LOG_TAG,
                      "FREECAM-PROBE tick=%u ticks=%d frac=%.4f accum=0x%X "
                      "world=(%d,%d,%d) vel=(%d,%d,%d) render=(%.3f,%.3f,%.3f)",
                      (unsigned)g_td5.simulation_tick_counter, ticks_this_frame,
                      g_subTickFraction, g_td5.sim_time_accumulator,
                      pa->world_pos.x, pa->world_pos.y, pa->world_pos.z,
                      pa->linear_velocity_x, pa->linear_velocity_y, pa->linear_velocity_z,
                      (double)pa->render_pos.x, (double)pa->render_pos.y,
                      (double)pa->render_pos.z);
        }
    }
#endif
    /* Compute sub-tick interpolation fraction for camera/VFX rendering.
     * Original (0x0042b709): fraction is NOT recomputed when paused.
     * [S31] A net-synced REMOTE pause freezes it too -- otherwise the
     * non-pausing machine's body extrapolation + camera kept gliding on a
     * frozen sim ("pause screen on the other computer isn't fully frozen").
     * [RESUME COUNTDOWN 2026-08-05] The split-screen resume 3-2-1 freezes the
     * field via its own sub-tick `continue`, but the menu is already closed
     * (s_pause_menu_active==0) so without this guard the body-mesh velocity
     * extrapolation + camera keep gliding under the countdown -- exactly the
     * "not completely frozen" glide. Hold the fraction here until GO.
     * [FREE CAMERA FREEZE 2026-10-02] Same glide, same cause: free-roam clears
     * s_pause_menu_active (so the pause panel goes away) which RELEASED this
     * guard, even though the sim loop keeps the tick frozen. Measured on Moscow
     * with the car frozen at speed: world_pos and simulation_tick_counter were
     * rock-constant over 1484 render frames, but g_subTickFraction swept
     * 0.00..1.00 every ~4 frames, so the body mesh (drawn as world_pos +
     * linear_velocity * frac) and actor->render_pos (lerped prev->cur, where
     * prev_world_pos is a full tick stale because its snapshot lives inside the
     * skipped physics tick) both slid one whole tick of travel and snapped back,
     * forever -- "the car keeps moving while the free cam is on". Holding the
     * fraction freezes the DRAWN pose for every actor at once (the interpolation
     * pass loops all slots), so the field and traffic stop dead too. The fly cam
     * is unaffected: it is driven from td5_camera_apply_view() in the render
     * path off its own wall clock, not from here. */
    if (!s_pause_menu_active && !(net_lockstep && s_net_pause_round) &&
        s_resume_countdown_ticks == 0 && !td5_camera_freecam_active()) {
        g_subTickFraction = (float)g_td5.sim_time_accumulator / (float)TD5_TICK_ACCUMULATOR_ONE;
        if (g_subTickFraction < 0.0f) g_subTickFraction = 0.0f;
        if (g_subTickFraction > 1.0f) g_subTickFraction = 1.0f;
        TD5_LOG_D(LOG_TAG, "subTickFraction=%.4f accum=0x%X ticks=%d",
                  g_subTickFraction, g_td5.sim_time_accumulator, ticks_this_frame);

        /* Sub-tick render-position interpolation: lerp every actor's
         * prev_world_pos -> world_pos by g_subTickFraction and write into
         * actor->render_pos. The body-mesh draw at td5_render.c:1786 uses
         * its own velocity-extrapolation (faithful to original 0x40C164),
         * but the camera, HUD, shadows, smoke, and audio all read
         * actor->render_pos -- without this pass they stay snapped at the
         * last sim-tick position while the body mesh slides forward,
         * producing the rubber-band wobble at render rates above 30 Hz. */
        td5_physics_apply_render_interpolation(g_subTickFraction);

        /* Re-finalize chase camera position with the freshly computed
         * subtick fraction. Without this call, at render rates above the
         * 30 Hz sim tick rate (i.e. any frame where the fixed-tick loop
         * ran 0 times), g_camWorldPos is stale from the previous tick
         * while the car-mesh render extrapolates world_pos by vel*subtick
         * each frame — producing sawtooth shake that scales with speed.
         * td5_camera_finalize_all() re-writes g_camWorldPos using the
         * latest orbit state + actor pose + current subtick, matching
         * td5_render.c:1530-1537. */
        td5_camera_finalize_all();
    }
}

static void frame_render(void)
{
    /* [VOICE POOL] Reassign engine voices toward the nearest cars. Throttled:
     * a steal can reload a car's WAVs from its zip, so evaluating every tick
     * would risk a mid-race hitch for no audible benefit. No-op for fields that
     * fit the 6-voice pool, i.e. every stock race. */
    {
        static int s_voice_eval_tick = 0;
        if (++s_voice_eval_tick >= 30) {
            s_voice_eval_tick = 0;
            td5_game_update_engine_voices();
        }
    }

    /* ---- Rendering pipeline ---- */

    /* Begin scene */
    td5_render_begin_scene();

    /* [PAUSE RENDER CACHE 2026-09-29] While the pause menu is up the sim is
     * frozen, so every paused frame re-renders a world that is pixel-identical
     * to the one before it -- track walk, actors, RT dispatches, deferred
     * shadow/GI/SSR passes, VFX, HUD, all to produce the same image. Instead:
     * snapshot the first paused frame's world+HUD into a backend texture and
     * blit it back on every later paused frame, then draw only the menu (which
     * DOES change -- selection, sliders, confirm prompts) on top.
     *
     * Two knobs move together here:
     *   - the snapshot, which removes the world cost;
     *   - an idle frame cap, because without it the saved time just goes into
     *     presenting MORE identical frames. 30 Hz is ample for a static menu.
     * Both are pure presentation: the sim is already frozen, nothing below this
     * point writes actor/physics/RNG state, so determinism is untouched.
     *
     * NOTE the ownership split -- this is the RENDER side only. The pause FSM
     * itself (resume countdown, audio) lives further up in this file and is
     * deliberately not touched here.
     *
     * The `goto` skips ~450 lines of world rendering without re-indenting them;
     * the alternative (wrapping the whole viewport pipeline in an if) would
     * reflow the entire function for a one-bit decision. */
    int pause_cached = 0;
    if (!s_pause_menu_active) {
        td5_plat_scene_snapshot_invalidate();   /* resumed: the frozen frame is stale */
        td5_plat_set_idle_frame_cap(0);
    } else if (!pause_render_cache_enabled()) {
        td5_plat_set_idle_frame_cap(0);         /* knob OFF: byte-identical to before */
    } else {
        /* The pause menu's VIEW row edits draw distance and that IS visible in
         * the world, so a frozen snapshot would swallow the player's own slider
         * (it used to update live). Re-render the frame the value changes on.
         * Checked here rather than in the pause input handler so this stays
         * entirely inside the render path -- the pause FSM is W6's file. VIEW is
         * the only pause row with a world-visible effect; SOUND/RADIO are audio
         * and the rest are navigation. */
        static float s_snap_view = -1.0f;
        float view_now = td5_save_get_view_distance();
        if (view_now != s_snap_view) {
            td5_plat_scene_snapshot_invalidate();
            s_snap_view = view_now;
        }
        td5_plat_set_idle_frame_cap(TD5_PAUSE_FRAME_CAP);
        pause_cached = td5_plat_scene_snapshot_blit();
    }
    if (pause_cached) {
        /* The blit already reset viewport+scissor to full screen; restore the
         * render state the HUD/menu draws below expect (the world pass normally
         * leaves it this way after its last viewport). */
        td5_plat_render_set_viewport(0, 0, g_td5.render_width, g_td5.render_height);
        td5_plat_render_set_clip_rect(0, 0, g_td5.render_width, g_td5.render_height);
        td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
        td5_render_set_fog(0);
        td5_profile_mark("pause_blit");   /* [perf probe] cached-frame repaint */
        goto pause_overlays;
    }

    /* Clear backbuffer once before any viewport renders.
     * Moved out of td5_render_actors_for_view so the split-screen P2 pass
     * does not wipe P1's already-rendered half.
     * [RE: RunRaceFrame 0x42B580 — single BeginScene/EndScene pair, one clear] */
    /* Photo booth clears to chroma BLUE88 (0,0,88) so the menu can color-key the
     * car out of the captured preview; normal race uses the sky-blue clear. */
    td5_plat_render_clear(td5_render_photobooth_active() ? 0xFF000058u : 0xFF4080C0u);

    /* [DYNAMIC LIGHTS] Rebuild the world-space dynamic-light registry once per
     * frame (before any viewport's lighting pass; lights are shared across all
     * split-screen panes). Headlights move with each car. No-op when the
     * lighting system or the headlight emitter is disabled. */
    td5_light_begin_frame();
    /* [LIGHT2 P0] Enable + clear the normal/material G-buffer for this frame
     * (Mode>=1); z-writing world draws populate it and the per-pane light pass
     * applies proper N.L. No-op (off) in Mode 0. */
    td5_render_lighting2_frame_begin();
    /* [AUTO LIGHTS] Decide whether the environment is poorly lit, PER ACTOR SLOT
     * (each car's own track-zone brightness). In AUTO mode (default), non-clear
     * weather / dark tracks get the full headlight treatment: the beams turn on
     * AND the scene is dimmed so they read strongly — the look approved
     * manually, applied automatically. Bright daylight stays untouched. The
     * manual [Lighting] DarkMode always forces it on for every slot.
     * [2026-07-04 SPLIT-SCREEN FIX] Previously this was a single decision fed
     * from slot 0's zone only, so every OTHER player's headlights (and one
     * player's own state, once slot 0 exited a tunnel) followed player 1's
     * position — a player driving in a tunnel could have their headlights
     * killed by a sibling viewport clearing its own dark zone, and the shared
     * hysteresis latch then never re-armed for that player's later tunnels.
     * Now every active actor slot gets its own verdict from
     * td5_render_env_is_dark_for_slot(slot) (per-slot ambient/direct capture +
     * per-slot hysteresis latch in td5_render_mesh.c). */
    {
        int manual_dark = g_td5.ini.light_dark_mode || td5_roam_night_active();   /* [F4f] roam night dims the scene */
        int auto_on = td5_light_auto();
        int total_actors = td5_game_get_total_actor_count();
        if (total_actors > TD5_ACTOR_MAX_TOTAL_SLOTS) total_actors = TD5_ACTOR_MAX_TOTAL_SLOTS;
        for (int s = 0; s < total_actors; s++) {
            int dark_s = auto_on ? (td5_render_env_is_dark_for_slot(s) || manual_dark) : manual_dark;
            td5_light_set_env_dark_for_slot(s, dark_s);
        }
        /* Slot-0 verdict also drives the non-per-viewport fallback (frontend
         * car previews / photo booth, which never enter the viewport loop
         * below) and street lamps (already slot-0-referenced by design — see
         * td5_light_emit_street_lamps). Per-viewport race rendering overrides
         * td5_render_set_dark_mode with each pane's OWN local player just
         * before that pane renders (see the viewport loop below). */
        int env_dark0 = auto_on ? (td5_render_env_is_dark_for_slot(0) || manual_dark) : manual_dark;
        td5_render_set_dark_mode(env_dark0);
        td5_light_set_env_dark(env_dark0);
    }
    if (!td5_render_photobooth_active())
        td5_light_emit_vehicle_headlights();
    /* [GEO FREE ROAM F4c] the signal cycle's session clock and the resident street lanterns as the lamp
     * registry (inert outside a roam session). */
    td5_roam_furn_frame();
    /* [LIGHT2] Street lamps: promote the nearest registered lamp fixtures to
     * real point lights (env-dark gated, same verdict as auto headlights). */
    if (!td5_render_photobooth_active())
        td5_light_emit_street_lamps();

    /* [S01 2026-06-04] Live window resize: if the render dimensions changed
     * (drag-resize / maximize, applied in the platform layer's WM_SIZE handler),
     * recompute the per-viewport rectangles so the camera projection, scissor
     * and HUD layout follow the new client size. Cheap per-frame compare; the
     * relayout only runs on an actual change. */
    {
        static int s_last_vp_w = 0, s_last_vp_h = 0;
        if (g_td5.render_width != s_last_vp_w || g_td5.render_height != s_last_vp_h) {
            td5_game_init_viewport_layout();              /* 3D viewport rects + projection input */
            td5_hud_init_layout();              /* HUD/minimap layout (reads viewport_count) */
            s_last_vp_w = g_td5.render_width;
            s_last_vp_h = g_td5.render_height;
        }
    }

#ifndef TD5RE_RELEASE
    /* [PICK] Arm the dev free-cam geometry picker for this frame (captures the
     * cursor; no-op unless the free camera is flying). The per-mesh collection
     * runs inside the render walk; the resolve/highlight is in the serial path
     * below. Freecam is always single-pane, so it never takes the threaded
     * path. */
    td5_pick_begin_frame();
#endif

    /* [Phase B Stage 2b] Decide whether to record panes on worker threads.
     * Gated: dev-only [Render] ThreadedPanes, >2 panes, a live worker pool, the
     * per-pane g_rs + deferred-context pools available, AND past a 2-frame warmup
     * (so the first race frames populate the lazy set-once atlas/mesh caches on
     * the main thread before any worker reads them). Otherwise: serial path. */
    int mt_threaded = 0;
    {
        static int s_mt_warm = 0;
        static int s_mt_diag = 0;
        int n = g_td5.viewport_count;
        if (g_td5.ini.threaded_panes && n > 2 && td5_jobs_worker_count() > 0) {
            if (s_mt_warm >= 2) {
                int rs_ok = td5_render_scratch_pool_ensure(n);
                int cl_ok = rcmd_pool_ensure(n);
                if (rs_ok && cl_ok) mt_threaded = 1;
                if (!s_mt_diag) {
                    TD5_LOG_I("render", "ThreadedPanes gate: tp=%d n=%d workers=%d warm=%d rs_pool=%d cl_pool=%d -> %s",
                              g_td5.ini.threaded_panes, n, td5_jobs_worker_count(), s_mt_warm,
                              rs_ok, cl_ok, mt_threaded ? "THREADED" : "SERIAL");
                    s_mt_diag = 1;
                }
            } else {
                s_mt_warm++;
            }
        } else {
            s_mt_warm = 0;
            if (!s_mt_diag && g_td5.viewport_count > 0) {
                TD5_LOG_W("render", "ThreadedPanes gate(off): tp=%d n=%d workers=%d",
                          g_td5.ini.threaded_panes, n, td5_jobs_worker_count());
                s_mt_diag = 1;
            }
        }
    }

    if (mt_threaded) {
        int n = g_td5.viewport_count;
        static int s_mt_logged = 0;
        if (!s_mt_logged) {
            TD5_LOG_I("render", "ThreadedPanes ENGAGED: %d panes recorded on %d workers",
                      n, td5_jobs_worker_count());
            s_mt_logged = 1;
        }

        /* Phase 1 (serial, main): per-pane camera + projection, baked into each
         * pane's g_rs instance. Serial because camera_apply_view writes the
         * camera-global g_depthFovFactor (read while baking the frustum). */
        for (int vp = 0; vp < n; vp++) {
            td5_render_scratch_bind(vp);
            td5_camera_apply_view(vp);
            td5_render_bake_camera();   /* store view vp's camera into g_rs[vp] this frame */
            td5_render_configure_projection(s_viewports[vp].w, s_viewports[vp].h);
        }
        td5_render_scratch_unbind();
        /* From here, render uses each pane's baked camera (don't re-read the shared
         * camera-module "current", which now holds only the last pane's view). */
        td5_render_set_camera_prebaked(1);
        (void)mt_pane_lights_on();   /* [round Y YI] read the knob on the main thread, before the workers */
        s_ymt_frames++;

        /* Phase 2 — BUILD each pane's world into its CPU command list, one
         * pane per job (TD5_MT_PARALLEL_BUILD is defined at the top of this
         * file; the #else serial loop is the fallback when it is not). */
#ifdef TD5_MT_PARALLEL_BUILD
        td5_jobs_parallel_for(n, mt_build_pane_rcmd, NULL);
#else
        for (int vp = 0; vp < n; vp++)
            mt_build_pane_rcmd(vp, NULL);
#endif

        /* Phase 3 — REPLAY each pane's command list in order on the immediate
         * context (live GPU). g_rs back to the default instance for the live
         * texture-cache/bind path; geometry is self-contained in each list. */
        td5_render_scratch_unbind();
        for (int vp = 0; vp < n; vp++)
            td5_rcmd_replay(s_pane_cmd[vp]);

        /* Phase 4 (serial, main): VFX + HUD per pane on the immediate context,
         * with g_rs bound to the pane instance so VFX reads its camera/projection
         * and refills/flushes its (now-drained) translucent buckets. */
        for (int vp = 0; vp < n; vp++) {
            td5_render_scratch_bind(vp);
            td5_plat_render_set_viewport(s_viewports[vp].x, s_viewports[vp].y,
                                         s_viewports[vp].w, s_viewports[vp].h);
            td5_plat_render_set_clip_rect(s_viewports[vp].x, s_viewports[vp].y,
                                          s_viewports[vp].x + s_viewports[vp].w,
                                          s_viewports[vp].y + s_viewports[vp].h);
            td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
            td5_render_set_fog(1);

            if (g_td5.ini.debug_collisions) {
                TD5_Actor *wire_actor = td5_game_get_actor(g_actorSlotForView[vp]);
                if (wire_actor) {
                    int wire_span = *(int16_t *)((uint8_t *)wire_actor + 0x80);
                    td5_render_debug_lines_reset();
                    td5_track_debug_emit_collision_lines(wire_span, 40);
                    td5_render_debug_lines_flush();
                }
            }

            /* [task#14] Visible TD6 breakable-prop boxes — solid scene geometry,
             * drawn after track + actors, before the translucent VFX. */
            if (!td5_render_photobooth_active())
                render_td6_props(td5_game_get_actor(g_actorSlotForView[vp]));

            if (!td5_render_photobooth_active()) {
                td5_vfx_render_tire_tracks();
                {
                    TD5_Actor *wa = td5_game_get_actor(g_actorSlotForView[vp]);
                    if (wa) td5_vfx_render_ambient_streaks(wa, g_td5.sim_tick_budget, vp);
                }
                td5_vfx_draw_particles(vp);
            }
            td5_render_flush_translucent();
            td5_render_flush_projected_buckets();

            td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
            td5_render_set_fog(0);
            if (!td5_render_photobooth_active())
                td5_hud_draw_status_text(vp, vp);
        }
        td5_render_scratch_unbind();
        td5_render_set_camera_prebaked(0);   /* restore normal per-frame camera refresh */
    } else
    /* For each viewport: camera setup, sky, track, actors, vfx, hud */
    for (int vp = 0; vp < g_td5.viewport_count; vp++) {
        /* Set viewport rectangle + scissor.
         * Viewport maps NDC to screen-space; scissor prevents geometry from
         * one half bleeding into the other. ScissorEnable=TRUE is set globally
         * in the D3D11 rasterizer state so RSSetScissorRects is always active.
         * [RE: SetProjectedClipRect per view @ InitializeRaceViewportLayout 0x42C2B0] */
        td5_plat_render_set_viewport(
            s_viewports[vp].x, s_viewports[vp].y,
            s_viewports[vp].w, s_viewports[vp].h);
        td5_plat_render_set_clip_rect(
            s_viewports[vp].x, s_viewports[vp].y,
            s_viewports[vp].x + s_viewports[vp].w,
            s_viewports[vp].y + s_viewports[vp].h);

        /* Camera transition state */
        {
            static int s_cam_debug_logged = 0;
            TD5_Actor *actor = td5_game_get_actor(g_actorSlotForView[vp]);

            if (!actor && g_actor_table_base) {
                int slot = g_actorSlotForView[vp];
                int total = td5_game_get_total_actor_count();

                if (slot >= 0 && slot < total) {
                    actor = (TD5_Actor *)(g_actor_table_base + (size_t)slot * TD5_ACTOR_STRIDE);
                }
            }

            if (!s_cam_debug_logged) {
                TD5_LOG_I(LOG_TAG,
                          "Camera first frame: actor=%p base=%p count=%d slot=%d",
                          (void *)actor,
                          (void *)g_actor_table_base,
                          td5_game_get_total_actor_count(),
                          g_actorSlotForView[vp]);
                s_cam_debug_logged = 1;
            }
        }
        td5_camera_apply_view(vp);

        /* [AUTO LIGHTS / 2026-07-04 SPLIT-SCREEN FIX] This pane's OWN local
         * player's dark verdict — split-screen panes can be in different
         * lighting at once (one player in a tunnel, one on open road), so the
         * scene-dim floor must be re-applied per viewport right before its
         * world/actor draws (td5_render_compute_vertex_lighting reads
         * td5_render_set_dark_mode's flag per mesh as it renders this pane).
         * Manual DarkMode is uniform for every pane; only the auto per-slot
         * verdict varies. */
        if (td5_light_auto()) {
            td5_render_set_dark_mode(
                td5_render_env_is_dark_for_slot(g_actorSlotForView[vp]) || g_td5.ini.light_dark_mode || td5_roam_night_active());
        }

        /* Configure projection for this viewport */
        td5_render_configure_projection(s_viewports[vp].w, s_viewports[vp].h);

        /* ---- Pass 0: SKY ---- */
        td5_render_set_race_pass(TD5_RACE_PASS_SKY);
        td5_render_set_fog(0);  /* fog off for sky */
        /* Sky rotation / billboard strobe / tracked-marker phase advance moved
         * into the fixed-step sim loop (30 Hz, once per non-paused tick, once
         * per frame regardless of viewport count) — see the
         * "Per-non-paused-tick world animation advances" block above. */

        /* ---- Pass 1: OPAQUE (world + track + actors) ---- */
        td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
        td5_render_set_fog(1);  /* fog on for world geometry */

        /* Enable deferred additive capture. Type-3 (streetlight / glow)
         * batches emitted during this pass are copied into a side buffer
         * instead of being drawn immediately, so they can be composited
         * on top of all opaque geometry (including alpha-keyed trees)
         * after the world pass finishes. */
        td5_render_begin_world_pass();
        td5_profile_mark("v_setup");   /* [perf probe] camera+projection+pass setup */

        /* Render race actors for this view */
        td5_render_actors_for_view(vp);  /* emits v_track (sky+terrain) internally */
        td5_profile_mark("v_actors");  /* [perf probe] per-view actor (car) draws */

        /* Debug: collision-wireframe overlay (F12 / [Debug] Collisions /
         * --DebugCollisions). Drawn after opaque terrain + actors so the depth
         * buffer occludes hidden rails, and before translucent VFX. Centered on
         * the raw current span (+0x80) of the actor this viewport follows. */
        if (g_td5.ini.debug_collisions) {
            TD5_Actor *wire_actor = td5_game_get_actor(g_actorSlotForView[vp]);
            if (wire_actor) {
                int wire_span = *(int16_t *)((uint8_t *)wire_actor + 0x80);
                td5_render_debug_lines_reset();
                td5_track_debug_emit_collision_lines(wire_span, 40);
                /* [task#14] mark nearby TD6 breakable props (magenta poles) so
                 * their invisible collision volumes are visible for testing. */
                td5_track_debug_emit_prop_markers(
                    (float)wire_actor->world_pos.x * (1.0f / 256.0f),
                    (float)wire_actor->world_pos.y * (1.0f / 256.0f),
                    (float)wire_actor->world_pos.z * (1.0f / 256.0f),
                    40000.0f);
                td5_render_debug_lines_flush();
            }
        }

        /* [GEO FREE ROAM F5-A] on-road route guidance (ribbon + chevrons + pin beacons) through the
         * same debug-line batch; pane 0 only, self-gated (no-op outside roam / without a route). */
        if ((vp == 0 || td5_roam_humans() > 1) && td5_roam_active()) {   /* [roam RA] every pane of a split-screen race */
            td5_render_debug_lines_reset();
            td5_roam_route_ui_draw_world(vp);
            td5_render_debug_lines_flush();
            td5_roam_race_draw_world(vp); /* [HF] START / FINISH gantries; self-gated */
            td5_roam_barriers_draw(vp);   /* [F6-A] route barriers: translucent panels + chevrons; self-gated */
        }

#ifndef TD5RE_RELEASE
        /* [PICK] Resolve the hovered mesh, draw the highlight box, handle the
         * copy click. Own debug-line batch; runs on viewport 0 only (the free
         * camera is single-pane). No-op unless the free camera is flying. */
        if (vp == 0)
            td5_pick_finish_frame();
#endif

        /* [task#14] Visible TD6 breakable-prop boxes — solid scene geometry,
         * after track + actors, before translucent VFX (single-view path). */
        if (!td5_render_photobooth_active())
            render_td6_props(td5_game_get_actor(g_actorSlotForView[vp]));

        /* [RT lighting] Feed world-space geometry + build the TLAS (once, vp 0)
         * and upload this pane's camera view, BEFORE the deferred passes. When
         * TD5RE_RT_DEBUGVIEW is set it dispatches the primary-ray debug view over
         * the pane. No-op unless DXR is available. */
        if (!td5_render_photobooth_active())
            td5_rt_frame(vp, s_viewports[vp].x, s_viewports[vp].y,
                         s_viewports[vp].w, s_viewports[vp].h);

        /* [LIGHT2 P2] Sun-shadow pass FIRST (multiplicative darkening of the
         * opaque world), then the additive light pass — this order keeps
         * headlight pools from being darkened by the shadow term. */
        if (!td5_render_photobooth_active())
            td5_render_apply_shadow_pass(vp, s_viewports[vp].x, s_viewports[vp].y);

        /* [RT2 P4] Sky-visibility GI: multiplicative, right after the sun-shadow
         * composite and BEFORE the additive lights (so headlight pools aren't
         * GI-darkened). HIGH-only. */
        if (!td5_render_photobooth_active())
            td5_render_apply_gi_pass(s_viewports[vp].x, s_viewports[vp].y);

        /* [DEFERRED LIGHTS] Screen-space dynamic-light pass: now that the opaque
         * world (track + actors + props) has filled the depth buffer for this
         * pane, add the headlight/light contribution per pixel before the
         * translucent VFX + HUD. */
        if (!td5_render_photobooth_active())
            td5_render_apply_light_pass(s_viewports[vp].x, s_viewports[vp].y);

        /* [LIGHT2 P3] Screen-space reflections LAST of the deferred passes so
         * they mirror the lit + shadowed scene (car paint, glass, wet roads). */
        if (!td5_render_photobooth_active())
            td5_render_apply_ssr_pass(s_viewports[vp].x, s_viewports[vp].y);

        /* [RT2 P1] Sun disc: after the opaque world has filled the depth buffer
         * (so buildings/terrain occlude it) and after the deferred passes (so it
         * sits over the final lit sky), before translucent VFX + HUD. No-op
         * unless SUNNY. */
        if (!td5_render_photobooth_active())
            td5_render_draw_sun_disc();

        /* VFX: tire tracks, particles.
         * [LOW-END PERF 2026-09-12] PERFORMANCE "PARTICLES & WEATHER" toggle
         * (g_td5.ini.vfx_enabled, [Display] VFX): 0 skips the whole per-view VFX
         * draw block — tire tracks, rain streaks, particle pools — which is fill-
         * heavy on an iGPU. Default 1 = today. */
        if (!td5_render_photobooth_active() && g_td5.ini.vfx_enabled) {
            td5_vfx_render_tire_tracks();
            /* Weather rain streaks — orig RenderAmbientParticleStreaks @ 0x00446560,
             * called per view in RunRaceFrame's draw phase AFTER the actors + tire
             * tracks and BEFORE the general particle draw (order @ 0x0042be9a:
             * RenderRaceActorsForView -> RenderTireTrackPool -> RenderAmbient-
             * ParticleStreaks -> DrawRaceParticleEffects). Only rain renders (snow
             * gated off, faithful). sim_budget = port's normalized per-frame sim
             * budget (frame_dt*30), the analog of orig (int)g_simTickBudget. */
            {
                TD5_Actor *wa = td5_game_get_actor(g_actorSlotForView[vp]);
                if (wa) td5_vfx_render_ambient_streaks(wa, g_td5.sim_tick_budget, vp);
            }
            td5_vfx_draw_particles(vp);
        }
        td5_profile_mark("v_vfx");     /* [perf probe] per-view tire/streak/particle draws */
        td5_render_flush_translucent();
        td5_render_flush_projected_buckets();

        /* Now that all opaque world geometry has depth-written, composite
         * the deferred additive lights on top. Fog stays on — lights
         * follow the same fog the world does. */
        td5_render_flush_deferred_additive();
        td5_profile_mark("v_flush");   /* [perf probe] translucent/projected/additive flushes */

        /* ---- Pass 3: ALPHA (overlay effects) ---- */
        td5_render_set_race_pass(TD5_RACE_PASS_ALPHA);

        /* ---- Pass 1 again: HUD overlays ---- */
        td5_render_set_race_pass(TD5_RACE_PASS_OPAQUE);
        td5_render_set_fog(0);  /* fog off for HUD */

        /* HUD overlay for this viewport */
        if (!td5_render_photobooth_active())
            td5_hud_draw_status_text(vp, vp);
        td5_profile_mark("v_hud");     /* [perf probe] per-view HUD status text */
        /* NOTE: minimap is drawn from td5_hud_render_overlays (below).
         * A duplicated call here used to be a no-op (set_clip_rect was a stub),
         * but once 65a4fea wired hardware scissor, it left the minimap rect
         * active across the speedo/tach/digit/countdown draws that follow in
         * render_overlays — clipping every HUD element on non-circuit tracks. */
    }

    /* Reset viewport and scissor to full-screen before HUD overlays.
     * After the per-viewport loop the last viewport's clip rect is still active;
     * HUD elements (speedo, divider, minimap) must render over the full screen.
     * [RE: post-render SetProjectedClipRect(fullscreen) @ RunRaceFrame 0x42B580] */
    {
        int fw = g_td5.render_width;
        int fh = g_td5.render_height;
        td5_plat_render_set_viewport(0, 0, fw, fh);
        td5_plat_render_set_clip_rect(0, 0, fw, fh);
    }

    /* Full-screen HUD overlay (speedometer, lap counter, etc.) */
    if (!td5_render_photobooth_active())
        td5_hud_render_overlays(g_td5.normalized_frame_dt);

    /* [PORT 2026-06-08] Per-viewport player identity: coloured frame in each
     * player's accent colour + a name plate under the car. Self-gated (only when
     * the MP frontend set identities and the race is split). */
    td5_hud_draw_player_id_overlays();

    /* [PORT 2026-06-08] Per-viewport player identity: coloured frame in each
     * player's accent colour + a name plate under the car. Self-gated (only when
     * the MP frontend set identities and the race is split). */
    td5_hud_draw_player_id_overlays();

    /* [TRAFFIC BATTLE 2026-06-28] Per-viewport "WRECKS N" tally. Self-gated:
     * no-op unless the Traffic Destruction battle mode is active. */
    td5_hud_draw_battle_wrecks();
    /* [CAR BROKE DOWN 2026-07-10] Centred "PRESS TO CONTINUE" prompt on any human
     * pane whose car is knocked out. Self-gated (no-op when nothing is broken
     * down / CarDamage off). */
    td5_hud_draw_brokedown_prompt();
    /* [CAR DAMAGE 2026-06-29 split-screen fix] Per-viewport car-health bar
     * (top-left of each pane). Drawn HERE in the full-screen overlay pass -- NOT
     * in the per-pane status-text loop above -- so the screen-space bar quads map
     * into every split-screen pane instead of being clipped to one offset
     * viewport. Self-gated (no-op when the DAMAGE BAR toggle is off). */
    td5_hud_draw_damage_bars();
    /* [LANE ASSIST 2026-06-28] Per-viewport "LANE ASSIST" indicator (on/off +
     * steering-direction arrow). Self-gated: no-op unless the optional aid is
     * enabled for the pane's player. */
    td5_hud_draw_laneassist_indicator();
    if (!s_replay_mode) {           /* [round F FB] a replay hides the HUD, the city race's panels too */
        td5_roam_route_ui_draw_hud();   /* [GEO FREE ROAM F5-A] route key hints + status; self-gated */
        td5_roam_race_draw_hud();       /* [GEO FREE ROAM F6-B] sprint timer / checkpoints / results; self-gated */
        td5_roam_cops_draw_hud();       /* [GEO FREE ROAM F10] pursuit panel, bust meter, toasts; self-gated */
    }
    td5_police_draw_hud();          /* [round H HH] the same panel in the normal races, per pane; self-gated */

    /* [S27] Controller-disconnect modal: a semi-transparent "reconnect" panel
     * over each disconnected player's split-screen viewport. Self-gated (no-op
     * unless a controller is currently missing). Drawn on top of the HUD. */
    td5_hud_draw_disconnect_overlays();
    td5_hud_draw_net_pause_overlay();
    td5_hud_draw_net_wait_overlay();   /* [round F FA] stalled round / dropped player */
    td5_hud_draw_net_standings();      /* [round F FA item 3] names + colours */

    /* [PAUSE RENDER CACHE 2026-09-29] This is the last frame before the pause
     * menu goes up (or the first frame of a pause) -- bake the queued HUD glyphs
     * into the image and snapshot it, so every FOLLOWING paused frame can skip
     * everything above. Flushing here is safe: td5_hud_flush_text() drains a
     * queue, and the pause overlay below refills it for the unconditional flush
     * at the bottom of this function. The snapshot deliberately does NOT include
     * the menu -- that part still redraws each frame. */
pause_overlays:
    if (s_pause_menu_active && !pause_cached) {
        td5_hud_flush_text();
        td5_plat_scene_snapshot_capture();
    }

    /* [PORT 2026-06] First-race controller-tutorial overlay. update() polls for
     * a dismiss press (releasing the countdown next tick); draw() renders the
     * dim + controller diagram. Both self-gate to no-ops unless the overlay was
     * armed at race init. Drawn over the HUD but under the pause menu. */
    td5_tutorial_update();
    td5_tutorial_draw();

    /* Pause overlay drawn LAST among the in-race overlays so the menu (BLACKBOX
     * panel + selbox + sliders + text) sits on top of everything else — the HUD,
     * the per-viewport coloured player-identity borders/name plates, and the
     * disconnect modal — instead of those bleeding over the menu. (The race-end
     * fade below is the leaving-transition wipe and intentionally stays on top.) */
    if (s_pause_menu_active && td5_roam_route_ui_map_open()) {
        td5_roam_route_ui_draw_overlay();   /* [GEO FREE ROAM F5-A] the route map replaces the pause panel */
    } else if (s_pause_menu_active) {
        td5_hud_draw_pause_overlay();
        /* [PAUSED-BY INDICATOR 2026-08-05] "PLAYER N PAUSED" above the shared
         * split-screen pause panel. Self-gated (local >1-human only). */
        td5_hud_draw_pause_paused_by();
        /* [END RACE NOW 2026-06-30] Force-finish YES/NO confirmation, drawn on
         * top of the pause panel. Self-gated: no-op unless the prompt is armed. */
        td5_hud_draw_endrace_confirm();
        /* [PAUSE CONFIRM 2026-07-02] RESTART/QUIT/EXIT YES/NO confirmation
         * (local split-screen MP only). Self-gated: no-op unless armed. */
        td5_hud_draw_pause_action_confirm();
    }

    /* [TRANSITION-TRANSPARENCY FIX 2026-07-04] Flush all queued HUD glyph text
     * (speedo/lap/position digits, minimap labels, per-viewport player-ID name
     * plates, damage-bar numbers, lane-assist text, etc. queued by the calls
     * above) BEFORE the race-end fade draws, not after. td5_hud_flush_text()
     * routes queued glyphs through TD5_PRESET_TRANSLUCENT_LINEAR_HUD
     * (z_enable=0, alpha-blended) -- with no depth test, whatever it draws
     * LAST wins the pixel regardless of what's already on screen. The fade's
     * black bars are fully-opaque (TD5_PRESET_OPAQUE_LINEAR, alpha=255) and
     * really do reach 100% coverage, but flushing the queued text AFTER them
     * (the previous order) re-stamped every one of those HUD widgets back on
     * top of the black -- reading as "the transition doesn't fully cover the
     * screen" even though the fade geometry itself was correct. Split-screen
     * showed this far more visibly because it queues a full HUD widget set
     * per pane, all bleeding through at once, vs. a single easy-to-miss
     * instance in single-player. [user 2026-07-04: "end race now transition
     * animation end is semi-transparent (at least on multiplayer split
     * screen)"] Moving the flush here (unchanged relative to the pause
     * overlay above it) makes the fade the true last thing painted. */
    td5_hud_flush_text();

    /* Race end fade: directional wipe overlay (black bars closing in).
     * [CONFIRMED @ 0x0042b791/0x0042b797 RunRaceFrame] The directional fade and
     * the 1st-place victory star pulse are MUTUALLY EXCLUSIVE: orig CMPs
     * g_raceEndRadialPulseEnabled (0x4aaefc) and the JNZ jumps over the entire
     * directional-fade (SetClipBounds) block when the pulse is enabled. So a
     * 1st-place finish shows the star wipe ONLY; any other finish shows the
     * directional fade ONLY. The port previously drew BOTH -> "star + fade at
     * the same time" on a win. */
    if (g_td5.race_end_fade_state > 0 && !s_race_end_radial_pulse_enabled) {
        td5_hud_draw_race_fade(s_fade_accumulator, g_td5.fade_direction);
    }

    /* Finishing-position digit is now drawn INSIDE td5_hud_render_overlays (in the
     * centered render state, alongside the star pulse). Drawing it here picked up
     * a leftover viewport/clip offset and landed it off-centre. The captured place
     * is exposed via td5_game_get_finish_position() below. */
}

static void frame_audio_tick(void)
{
    int i;
    /* ---- Audio tick ---- */

    /* Feed camera position into the sound system as listener position.
     * g_camWorldPos is in 24.8 fixed-point, which is the same coordinate
     * space td5_sound expects (matching actor world_pos). NOTE: the camera
     * solve only fills viewports 0-1; the mixer's per-car volume uses the human
     * players' CAR positions directly (td5_sound_update_audio_mix) so panes 2+
     * being unset here no longer silences their cars. */
    for (int vp = 0; vp < g_td5.viewport_count && vp < TD5_MAX_VIEWPORTS; vp++) {
        td5_sound_set_listener_pos(vp,
            g_camWorldPos[vp][0],
            g_camWorldPos[vp][1],
            g_camWorldPos[vp][2]);
    }

    /* Feed per-vehicle gear state into the sound system (engine/horn vol LUT).
     * The tyre screech is NOT plumbed from here: the original 0x440B00 D1 block
     * reads the slip-excess (+0x31C/+0x320) directly off the actor, so the port's
     * mixer reads it directly too -- no skid-intensity feed. */
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state == 3) continue;
        TD5_Actor *actor_snd = td5_game_get_actor(i);
        if (!actor_snd) continue;

        /* Engaged gear -- gates the +0x400 engine-volume boost and indexes
         * s_horn_vol_by_gear[0..5] in td5_sound.c.
         *
         * [FIX 2026-07-29] This used to read an int32 at +0x224, which lands
         * mid-`wheel_display_angles[4][4]` (an int16 array spanning
         * 0x210-0x22F) and is not a gear field at all. There is NO +0x224
         * actor access anywhere in the original decompilation, and the audio
         * mixer (UpdateVehicleAudioMix @ 0x00440b00) reads no gear field --
         * this feed is a port addition, so the offset was invented. The result
         * was garbage that the consumer's [0,5] clamp mostly forced to 0,
         * pinning horn volume to the first table entry. Wrong on i686 too. */
        td5_sound_set_gear_state(i, (int)actor_snd->current_gear);
    }

    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state != 3) {
            td5_sound_update_vehicle_looping_state(i);
        }
    }
    /* [S7 2026-07-10 event inversion] td5_sound_update_vehicle_looping_state()
     * (the loop above) sets this request instead of calling
     * td5_game_advance_sky_rotation() directly -- apply it here, once per
     * frame, same relative order as the original per-actor call site (nothing
     * reads s_wanted_target_tracker in between). */
    if (td5_sound_take_sky_rotation_advance_request())
        td5_game_advance_sky_rotation();
    /* [POLICE rewrite] Drive the cop-chase siren from the nearest actively-
     * chasing traffic cop (gated by the POLICE option), distance-attenuated to
     * the local camera. Cosmetic / post-sim — no netplay effect. Silenced while
     * the pause menu is up (the sim is frozen — no siren on pause). */
    /* [COP-CHASE SIREN COUNTDOWN GATE 2026-08-19] Silent through the pre-race
     * countdown too, for the same reason as the cop-chase horn siren in
     * td5_sound_update_vehicle_looping_state(): the strobe-light phase only
     * advances on non-paused sim ticks, so a siren heard on the grid has no
     * lights to go with it. td5_ai_tick() DOES run during the countdown, so a
     * cop can already be in COP_CHASING before the green light. */
    if (s_pause_menu_active || td5_game_is_countdown_active())
        td5_sound_stop_tracked_vehicle_audio();
    else
        td5_sound_update_police_siren();
    td5_sound_update_audio_mix();
    /* [CONFIRMED @ 0x00440B00]: ambient weather (rain) sound runs each
     * frame after the vehicle audio mix, gated by weather particle density. */
    td5_sound_update_ambient();
    td5_sound_tick();
}

int td5_game_run_race_frame(void) {
    td5_rand_set_phase(1);   /* [round Y YK] DEV rand audit: a race frame */
    td5_photobooth_tick();   /* sets the booth camera before this frame renders */
    /* ---- Update frame timing ---- */
    td5_game_update_frame_timing();

    /* ---- Network lockstep input sync (S10) ----
     * With a network session active, sample + exchange input ONCE per frame
     * here and hold the host-merged authoritative bits constant across every
     * substep below (mirrors the original's once-per-frame network poll).
     * Non-network play keeps polling once per substep, inside the loop. */
    int net_lockstep = (g_td5.network_active && td5_net_is_active());
    /* [#5 2026-06-19] Decoupled (default): exchange per SIM TICK inside the
     * fixed-step loop below so render free-runs at monitor rate. Legacy (knob
     * off): exchange ONCE here and hold the merged bits constant across this
     * frame's substeps (mirrors the original's once-per-frame network poll). */
    int net_decoupled = net_lockstep && net_render_decouple_enabled();
    if (net_lockstep && !net_decoupled)
        td5_game_net_sync_frame(1);

    td5_profile_begin_frame();   /* race-frame profiler timeline (zones via trace_stage + render/present below) */
    /* [round UA] TD5RE_FRAMESTATS=N: frame-time percentiles, dev measurement. */
    if (td5_profile_race_frame()) g_td5.quit_requested = 1;
    td5_game_trace_stage("frame_begin", 0);

    /* [S27] Controller-disconnect check (once per frame, before the sim loop).
     * Pauses instantly the frame a required player's pad drops; resumes when it
     * returns. Sets g_td5.paused so the fixed-step loop freezes below. */
    td5_game_update_device_disconnect();


    if (!td5_game_race_end_per_tick()) frame_check_completion();   /* [round Y YK] else once per race tick */

    {
        int fade_r = frame_fade_step();
        if (fade_r) return fade_r;
    }

    int ticks_this_frame = frame_run_sim_loop(net_lockstep, net_decoupled);

    frame_interpolate(net_lockstep, ticks_this_frame);

    if ((g_td5.simulation_tick_counter % 60u) == 0u) {
        TD5_LOG_D(LOG_TAG,
                  "Race frame timing: norm_dt=%.3f fps=%.2f ticks_this_frame=%d paused=%d pause_menu=%d countdown_indicator=%d countdown_timer=0x%X fade=%d",
                  g_td5.normalized_frame_dt,
                  g_td5.instant_fps,
                  ticks_this_frame,
                  g_td5.paused,
                  s_pause_menu_active,
                  s_race_countdown_state,
                  g_cameraTransitionActive,
                  g_td5.race_end_fade_state);
        {
            TD5_Actor *actor0 = td5_game_get_actor(0);
            if (actor0) {
                TD5_LOG_D(LOG_TAG,
                          "Race actor0: pos=(%d,%d,%d) speed=%d gear=%d",
                          actor0->linear_velocity_x,
                          actor0->linear_velocity_y,
                          actor0->linear_velocity_z,
                          actor0->display_angles.roll,
                          (int)actor0->current_gear);
            }
        }
    }

    /* ---- Per-tick fog fade now runs inside the fixed-step sim loop (see the
     *      "Per-non-paused-tick world animation advances" block) so it advances
     *      at 30 Hz instead of per rendered frame. ---- */

    frame_render();

    frame_audio_tick();

    /* End scene and present */
    td5_render_end_scene();
    td5_profile_mark("render");      /* all draw submission since post_progress */
    td5_plat_present(1);
    td5_profile_mark("present");     /* present + GPU drain + vsync wait */

    td5_game_trace_stage("frame_end", ticks_this_frame);
    td5_profile_end_frame();

    return 0;  /* race continues */
}

static void set_countdown_indicator_state(int value)
{
    /* [PORT: N-way split 2026-06-08] Drive the countdown (3-2-1) indicator on
     * EVERY active viewport, not just the legacy 2. With >2 split-screen panes
     * the extra panes otherwise kept the stale per-actor digit the fly-in set
     * once (UpdateCameraTransitionHudIndicator = race_position+2); for a car in
     * 8th+ place that value (>=10) indexes past the 5x2 NUMBERS atlas and drew a
     * blank/garbage "blue square" on the 9th pane. Setting all panes here makes
     * the synchronized countdown overwrite it every level. */
    int view_count = g_td5.viewport_count;

    if (view_count < 1) {
        view_count = 1;
    }
    if (view_count > TD5_MAX_VIEWPORTS) {
        view_count = TD5_MAX_VIEWPORTS;
    }

    for (int i = 0; i < view_count; i++) {
        td5_hud_set_indicator_state(i, value);
    }
}

static void reset_race_countdown(void)
{
    /* Original timer init: 0xA000 (160 ticks total, 40 per level).
     * Levels 4,3 → indicator 5,4 → blank atlas cells (not visible in original).
     * Only levels 2,1,0 → digits 3,2,1 are actually shown. */
    g_cameraTransitionActive = TD5_COUNTDOWN_INIT;
    s_race_countdown_ticks   = 0;
    s_race_countdown_state   = 0;   /* hide indicator until level 2 is reached */
    set_countdown_indicator_state(0);
    /* [GEO FREE ROAM F2-A] no countdown in roam: the car is live from the first tick */
    if (td5_roam_active()) {
        g_cameraTransitionActive = 0;
        g_td5.paused = 0;
        TD5_LOG_I(LOG_TAG, "roam: countdown skipped (timer=0, unpaused)");
        return;
    }
    TD5_LOG_I(LOG_TAG, "Race countdown reset: timer=0x%X", g_cameraTransitionActive);
}

/* [RESUME COUNTDOWN 2026-08-05] PORT-ONLY. Called once per drained sim tick
 * while a split-screen MP resume 3-2-1 is up (armed on a genuine pause resume).
 * Pushes the current digit to every pane via the shared countdown indicator and
 * decrements; when the last tick elapses it hides the digit and lets the caller
 * stop freezing the field (s_resume_countdown_ticks reaches 0). g_td5.paused is
 * left untouched (0 mid-race) so the race-start countdown path is never entered. */
static void tick_resume_countdown(void)
{
    int t = s_resume_countdown_ticks;   /* > 0 guaranteed by the caller's guard */
    /* PER_DIGIT ticks each for 3, 2, 1 (e.g. 45..31->3, 30..16->2, 15..1->1). */
    int digit = (t > 2 * s_resume_countdown_per_digit) ? 3
              : (t >     s_resume_countdown_per_digit) ? 2
              : 1;
    if (digit != s_resume_countdown_state) {
        s_resume_countdown_state = digit;
        set_countdown_indicator_state(digit);
        TD5_LOG_I(LOG_TAG, "Resume countdown: %d (ticks=%d)", digit, t);
    }
    s_resume_countdown_ticks = t - 1;
    if (s_resume_countdown_ticks == 0) {
        set_countdown_indicator_state(0);
        s_resume_countdown_state = 0;
        if (s_resume_countdown_roam) {
            /* [GEO FREE ROAM F6-B] a roam sprint's start: audio was never held */
            s_resume_countdown_roam = 0;
            s_resume_countdown_per_digit = TD5_RESUME_COUNTDOWN_TICKS_PER_DIGIT;
            TD5_LOG_I(LOG_TAG, "Resume countdown: GO (roam sprint)");
            return;
        }
        /* GO: bring audio + music back exactly like the immediate-resume path
         * (the arm site deferred these so the 3-2-1 plays over a silent field). */
        td5_sound_set_sfx_muted(0);
        td5_sound_set_paused(0);
        td5_sound_cd_play(g_td5.track_index % 10 + 1);
        TD5_LOG_I(LOG_TAG, "Resume countdown: GO (field + audio unfrozen)");
    }
}

/* [PAUSED-BY INDICATOR 2026-08-05] The 0-based player slot that opened the
 * active local pause menu, or -1 when there is nothing meaningful to show
 * (no menu, single human, or a network race — those use the net PAUSED BY
 * overlay). The HUD renders "PLAYER N PAUSED" above the shared pause panel. */
int td5_game_pause_local_slot(void)
{
    if (!s_pause_menu_active) return -1;
    if (g_td5.network_active)  return -1;
    if (g_td5.num_human_players <= 1) return -1;
    return s_pause_local_slot;
}

/* [CONFIRMED @ 0x0040a490 UpdateRaceCameraTransitionTimer; L5 promotion
 *  sweep audit 2026-05-18] -- ARCH-DIVERGENCE, same-shape state machine
 *  with three intentional port-side deltas.
 *
 *  Orig structure (37 lines decompiled at 0x0040a490):
 *    1) if timer == 0: SetRaceHudIndicatorState(0,0); SetRaceHudIndicatorState(1,0); return
 *    2) elif timer < 0x101: timer = 0;
 *                           ResetRaceCameraSelectionState(replay_or_playback ? 1 : 0)
 *    3) else: timer -= 0x100
 *    4) level = timer / 0x2800; indicator = level + 1
 *    5) SetRaceHudIndicatorState(0, indicator); SetRaceHudIndicatorState(1, indicator)
 *    6) if level == 0: g_gamePaused = 0; gRaceCameraTransitionGate = 0
 *
 *  Port deltas (this function):
 *    A) [RESOLVED 2026-05-18 Phase 2] Step (2)'s
 *       ResetRaceCameraSelectionState call IS wired at the timer-zero
 *       crossing below (clear when playback/replay, else restore) --
 *       [CONFIRMED @ 0x0040A4B4].
 *    B) Step (6)'s paused-flip happens at timer==0 in the port instead of
 *       level==0 in orig. User-observed in-game behaviour (2026-05-17)
 *       confirmed the orig's car-hold extends across the level==0 window
 *       (~40 sub-ticks) and the actual race-start moment is timer==0.
 *       Either the Ghidra disasm shows a g_gamePaused write at level==0
 *       that is gated by an unmodeled inner check, or the visible
 *       race-start is gated elsewhere. Port chooses to match the
 *       user-visible timer==0 moment. Recent commit 630d797 had matched
 *       orig literally at level==0; the v3 fix in this file restored
 *       timer==0 to match observation.
 *    C) Port maps level >= 3 (indicator >= 4) to indicator=0. Orig calls
 *       SetRaceHudIndicatorState with raw indicator value 4 or 5; those
 *       atlas cells are blank in the original asset and render garbage
 *       in the port if not suppressed. Port-only workaround for an asset
 *       difference, not a logic divergence.
 *    D) Port has indicator-change gate (only update when next != cur);
 *       orig calls SetRaceHudIndicatorState every tick. Set is
 *       idempotent so this is a no-op behaviourally; saves redundant
 *       HUD work.
 *    E) gRaceCameraTransitionGate at 0x0048306C is collapsed into the
 *       port's single g_td5.paused / g_game_paused. Both flags are set
 *       to 0 at the same race-start moment; readers in the port
 *       reference g_game_paused. Behaviour-equivalent. */
static void tick_race_countdown(void)
{
    int level, next_indicator;
    static int s_level0_logged = 0;  /* log-once gate for level==0 transition */

    /* Only the timer gate matters here. Orig UpdateRaceCameraTransitionTimer
     * @ 0x0040A490 is called every frame regardless of paused — its
     * entry-guard returns when timer == 0 and the function continues
     * decrementing during the level==0 window (paused already 0). The port
     * must mirror this so the "1" digit stays visible for the full level==0
     * window (~40 sub-ticks) and only hides when timer fully reaches 0.
     * Caller must arrange to invoke this from both paused and racing
     * branches until timer expires. */
    if (g_cameraTransitionActive <= 0) {
        return;
    }

    /* Mirror UpdateRaceCameraTransitionTimer @ 0x0040A490:
     *   if (timer < 0x101) { timer = 0; ResetRaceCameraSelectionState(...); }
     *   else                 timer -= 0x100;
     *   level = timer / 0x2800;  indicator = level + 1;
     *   if (level == 0) g_gamePaused = 0;
     *
     * Orig flips pause when LEVEL transitions to 0 (timer < 0x2800), i.e. the
     * first sub-tick where the visible indicator shows "1" — NOT when the timer
     * fully reaches 0. The previous port logic flipped pause at timer==0,
     * delaying the race start by ~40 sub-ticks (one full "level"). */
    if (g_cameraTransitionActive <= TD5_COUNTDOWN_DECR) {
        g_cameraTransitionActive = 0;
        /* [CONFIRMED @ 0x0040A4B4 UpdateRaceCameraTransitionTimer; Phase 2
         *  follow-up 2026-05-18] Orig reloads camera preset state at the
         *  timer < 0x101 crossing, taking the "clear" branch when input
         *  playback OR replay mode is active, else the "restore" branch.
         *  Today the camera preset is not re-saved during countdown so
         *  the restore is a no-op, but the structural call is added for
         *  parity. Fires once at the timer-zero crossing inside this
         *  branch (caller's countdown_active>0 guard prevents re-entry). */
        {
            int clear_or_restore = (td5_input_is_playback_active() ||
                                    s_replay_mode) ? 1 : 0;
            ResetRaceCameraSelectionState(clear_or_restore);
        }
    } else {
        g_cameraTransitionActive -= TD5_COUNTDOWN_DECR;
    }

    level = g_cameraTransitionActive / TD5_COUNTDOWN_LEVEL_DIV;
    /* Only levels 2,1,0 map to visible digits 3,2,1.
     * Levels 4,3 (indicator 5,4) correspond to blank atlas cells in the original
     * — don't show them to avoid rendering garbage sprites. */
    next_indicator = (level <= 2) ? (level + 1) : 0;
    if (next_indicator != s_race_countdown_state) {
        s_race_countdown_state = next_indicator;
        set_countdown_indicator_state(next_indicator);
        TD5_LOG_I(LOG_TAG, "Race countdown: level=%d indicator=%d timer=0x%X",
                  level, next_indicator, g_cameraTransitionActive);
    }

    /* level==0 marks the "1" digit appearing. User-observed behavior in
     * the original (2026-05-17): race does NOT start here — the car
     * stays held until "1" disappears (timer==0). Earlier audit (630d797)
     * read orig as flipping g_gamePaused at level==0 but the in-game
     * race-start moment perceived by the user is timer==0, so the paused
     * flip must happen there. Either the Ghidra disasm was misread or
     * orig has a separate inner gate that holds the car during the
     * level==0 window even though g_gamePaused == 0; either way, matching
     * the user-visible behavior means flipping here at timer==0. */
    if (level == 0 && s_level0_logged == 0) {
        s_level0_logged = 1;
        TD5_LOG_I(LOG_TAG,
                  "Race countdown: level==0 (\"1\" indicator visible) timer=0x%X",
                  g_cameraTransitionActive);
    }

    /* Hide indicator + flip paused at timer==0. Mirrors orig's entry-
     * guard at 0x0040A490 plus the perceived race-start moment. */
    if (g_cameraTransitionActive == 0 && s_race_countdown_state != 0) {
        set_countdown_indicator_state(0);
        s_race_countdown_state = 0;
        g_td5.paused = 0;
        s_level0_logged = 0;
        TD5_LOG_I(LOG_TAG, "Race countdown: GO at timer==0 (paused→0, indicator hidden)");
    }
}

/* ========================================================================
 * Release race resources
 *
 * Called when fade-out completes. Releases sound, input, render resources.
 * ======================================================================== */

void td5_game_release_race_resources(void) {
    TD5_LOG_I(LOG_TAG, "Releasing race resources");
    td5_game_tickhash_race_end();     /* [round Y YK] DEV per-tick state hash: the race's final line */
    td5_script_race_end();            /* [round F FF item 2] close the race's script states */
    td5_rand_audit_dump("race end");  /* [round Y YK] DEV rand audit (TD5RE_RAND_AUDIT=1) */
    td5_rand_set_phase(0);

    /* [S31] Net race over (finish, quit, or abort): drop the lockstep latch
     * so the next lobby visit doesn't read a stale rendezvous and relaunch.
     * A synced RESTART keeps it -- the machines resume the same lockstep
     * stream in the re-initialized race. */
    if (g_td5.network_active && !s_pause_restart_pending)
        td5_net_race_done();

    /* Stop and release all race sound channels */
    td5_sound_release_race_channels();
    td5_sound_set_race_end(1);

    /* [W6 item 1 2026-09-29] NO SOUND IN THE MENUS AFTER LEAVING A RACE.
     * Leaving a race from the pause menu (END RACE NOW / QUIT TO MENU / EXIT,
     * and the free-cam path) tears the race down while the pause suspend is
     * still asserted: td5_plat_audio_set_muted(1) + a ducked music backend.
     * Nothing on the way out ever lifted it, so every frontend screen after
     * that race was silent. td5_sound_init_race_resources() clears the state
     * for the NEXT race, which is why it looked like "only the menus lost
     * sound" — and why the edge-triggered set_paused(0) alone is not enough:
     * by then s_sound_paused has been reset to 0 while the platform mute is
     * still latched. So: lift the suspend (edge), then force the platform
     * un-mute unconditionally, then re-apply the saved music level.
     *
     * Ordering matters — set_paused(0) must run BEFORE set_volume, because
     * td5_music_set_volume() only remembers the level while ducked
     * (td5_music.c: `if (s_paused) return;`). */
    td5_sound_set_paused(0);                        /* un-duck music + un-mute SFX (edge) */
    td5_sound_set_sfx_muted(0);                     /* force the platform mute off (no edge) */
    td5_sound_set_music_volume(g_td5.ini.music_volume);
    TD5_LOG_I(LOG_TAG, "Race teardown: audio un-suspended for the frontend (music vol=%d)",
              g_td5.ini.music_volume);

    /* [W6 item 1 2026-09-29] A resume countdown armed right before the race
     * ended would otherwise survive into the teardown and, with it, the frozen
     * + silenced field it implies. Race init clears these too; clearing here as
     * well means no path can carry a stale 3-2-1 out of a race. */
    s_resume_countdown_ticks = 0;
    s_resume_countdown_state = 0;

    /* Stop force feedback and reset input config */
    td5_input_ff_stop();
    td5_input_ff_shutdown();

    /* Close input recording/playback */
    if (s_replay_mode) {
        td5_input_read_close();
    } else {
        td5_input_write_close();
    }
    td5_input_set_playback_active(0);

    /* Release render resources */
    td5_render_reset_texture_cache();

    /* Post-process: fix up any actors whose display position was unset */
    for (int i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_metrics[i].display_position < 0 ||
            s_metrics[i].display_position >= TD5_MAX_RACER_SLOTS) {
            s_metrics[i].display_position = (int16_t)i;
        }
    }
}

/* Post-finish dwell before the victory star/fade/results fire.
 * The ORIGINAL uses 0x3FFFFF: g_raceEndControl accrues a fixed 30 ticks/sec
 * (16.16 fp, verified @ 0x0040a230 + frame increment @ 0x0042b5d1) and the
 * gate is `0x3FFFFF < g_raceEndControl` = 64 ticks / 30 Hz = 2.13s.
 * Per user request (2026-05-30) the port triggers the victory animation AT the
 * finish line instead of 2s later — a deliberate snappier-than-original choice.
 * 0 = expire on the first post-latch frame (~1 frame, effectively instant).
 * Raise toward 0x3FFFFF (4194303) to restore the original 2.13s dwell. */
#define TD5_RACE_END_DWELL  0u

/* ========================================================================
 * Race Completion Detection
 *
 * Two-phase architecture matching CheckRaceCompletionState (0x409e80):
 *   Phase 1: Per-actor finish detection (when s_post_finish_cooldown == 0)
 *   Phase 2: Cooldown accumulator; when > TD5_RACE_END_DWELL, build results
 * ======================================================================== */

/* [MP COP CHASE win conditions 2026-06-22] Count active (non-disabled) suspects
 * and how many are busted (damage bar depleted). */
static int mp_cop_chase_count_suspects(int *busted_out) {
    int cop = td5_game_cop_chase_cop_slot();
    int active = 0, busted = 0, s;
    if (cop < 0) { if (busted_out) *busted_out = 0; return 0; }
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        if (!td5_game_cop_chase_is_suspect(s)) continue;
        if (s_slot_state[s].state == 3) continue;        /* disabled slot */
        active++;
        if (g_wanted_damage_state[s] <= 0) busted++;      /* arrested */
    }
    if (busted_out) *busted_out = busted;
    return active;
}

/* ========================================================================
 * [MP COP CHASE INFECT 2026-06-25] Arrested-suspect -> cop conversion.
 *
 * When the INFECT toggle is on, a suspect that gets arrested is converted into
 * a COP instead of being permanently parked: its car is swapped to a randomly
 * chosen police car (mesh + carparam reloaded for that slot via the per-slot
 * loader td5_asset_load_vehicle, RE-grounded by LoadRaceVehicleAssets @
 * 0x00443280) and the slot is flagged a cop. Eliminated players thus keep
 * playing as cops; the round ends once every suspect has been infected.
 *
 * s_infected_mask  - racer slots already converted; consulted by
 *                    td5_game_cop_chase_is_cop so a converted suspect counts as
 *                    a cop in BOTH the human-cop (mask) and AI-cop (single-slot)
 *                    paths, regardless of cop_is_ai.
 * s_infect_pending - work queue: the arrest path sets a bit; the heavy car-swap
 *                    runs once per frame in td5_game_process_pending_infections
 *                    at a point where asset I/O is safe (never in the collision
 *                    handler). Both reset per race in the cop-chase init block.
 * ======================================================================== */
static uint32_t s_infected_mask  = 0;
static uint32_t s_infect_pending = 0;

/* Random police-car roster indices into s_car_zip_paths: 33=cop.zip (Police
 * Cerbera), 34=sp5 (Mustang), 35=sp6 (Charger), 36=sp7 (Camaro) — the 4
 * canonical TD5 police cars, all present as extracted assets. */
static const int k_infect_cop_cars[4] = { 33, 34, 35, 36 };

void td5_game_reset_infect_state(void) { s_infected_mask = 0; s_infect_pending = 0; }

/* [round F FA item 2] TD5RE_INFECT_PER_TICK (default 1): INFECT conversions run at
 * the head of a sim tick. 0 = once per rendered frame, as before (not lockstep-safe). */
int td5_game_infect_per_tick(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_INFECT_PER_TICK", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "INFECT conversions: %s (TD5RE_INFECT_PER_TICK=%d)",
                  v ? "at a sim tick" : "once per frame", v);
    }
    return v;
}

#ifndef TD5RE_RELEASE
/* [round F FA] DEV: TD5RE_TEST_ARREST="<race tick>:<slot>[,<tick>:<slot>...]" arrests
 * that suspect at that race tick through the real ram path (td5_ai_wanted_cop_hit,
 * credited to the primary cop), so a scripted-input netplay test exercises arrests,
 * INFECT and the COPS / SUSPECTS results. Sim-affecting: every peer must set the
 * same value (it is part of the join knob hash). */
void td5_game_test_arrest_tick(void)
{
    static int parsed = 0, n = 0;
    static uint32_t at[8];
    static int slot[8];
    int i;
    if (!parsed) {
        const char *e = getenv("TD5RE_TEST_ARREST");
        parsed = 1;
        while (e && *e && n < 8) {
            unsigned t = 0; int sl = -1;
            if (sscanf(e, "%u:%d", &t, &sl) == 2) { at[n] = t; slot[n] = sl; n++; }
            e = strchr(e, ',');
            if (e) e++;
        }
        if (n) TD5_LOG_I(LOG_TAG, "TEST ARREST: %d scripted arrest(s) (TD5RE_TEST_ARREST)", n);
    }
    if (!n || !g_td5.wanted_mode_enabled) return;
    for (i = 0; i < n; i++) {
        int cop = td5_game_cop_chase_cop_slot(), k;
        if ((uint32_t)g_td5.simulation_tick_counter != at[i] || cop < 0) continue;
        if (!td5_game_cop_chase_is_suspect(slot[i])) {
            TD5_LOG_W(LOG_TAG, "TEST ARREST: slot %d is not a suspect at tick %u", slot[i], (unsigned)at[i]);
            continue;
        }
        for (k = 0; k < 8; k++)
            if (td5_ai_wanted_cop_hit(cop, slot[i], 30000)) break;
        TD5_LOG_I(LOG_TAG, "TEST ARREST: tick %u slot %d by cop %d (%d hits)",
                  (unsigned)at[i], slot[i], cop, k + 1);
    }
}
#endif

/* 1 when INFECT mode is active for this cop chase (local or net). */
int td5_game_cop_chase_infect_enabled(void) {
    return g_td5.wanted_mode_enabled
        && g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE
        && g_td5.mp_mode_config.cop_infect_enabled != 0;
}

/* Queue an arrested suspect for conversion into a cop. Called from the arrest
 * path (td5_ai_wanted_cop_hit); a no-op when INFECT is off or the slot is
 * already a cop. The heavy car-swap is deferred to the per-frame processor. */
void td5_game_infect_request(int suspect_slot) {
    if (suspect_slot < 0 || suspect_slot >= TD5_MAX_RACER_SLOTS) return;
    if (!td5_game_cop_chase_infect_enabled()) return;
    if ((s_infected_mask >> suspect_slot) & 1u) return;   /* already a cop */
    s_infect_pending |= (1u << suspect_slot);
    TD5_LOG_I(LOG_TAG, "INFECT: slot=%d queued for cop conversion", suspect_slot);
}

/* Process queued infections once per frame at a safe point (outside the sim
 * loop). For each pending slot: swap its car to a random police car (mesh +
 * carparam reloaded), flag it a cop (s_infected_mask -> is_cop true), restore
 * full health, and — for AI-driven slots — arm the cop AI driver. Human-driven
 * infected cops keep manual control; they're cops via the mask + their freshly
 * loaded police car (the render path draws the loaded vehicle, not the generic
 * cop overlay, for any cop_chase_is_cop slot). */
void td5_game_process_pending_infections(void) {
    if (!s_infect_pending) return;
    if (!td5_game_cop_chase_infect_enabled()) { s_infect_pending = 0; return; }
    int humans = g_td5.num_human_players;
    if (humans < 0) humans = 0;
    if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;
    for (int s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        if (!((s_infect_pending >> s) & 1u)) continue;
        s_infect_pending &= ~(1u << s);
        if ((s_infected_mask >> s) & 1u) continue;        /* already converted */

        /* Swap this slot's vehicle to a police car (mesh + physics). Pick it
         * DETERMINISTICALLY from the replicated race seed + slot so every netplay
         * peer converts the slot to the SAME cop car — CRT rand() is consumed at
         * render rate and diverges between peers (a permanent carparam desync). */
        uint32_t ih = td5_game_get_race_seed() ^ (0x9E3779B9u * (uint32_t)(s + 1));
        ih ^= ih >> 15; ih *= 0x2C1B3C6Du; ih ^= ih >> 13;
        int pick = k_infect_cop_cars[ih % 4u];
        td5_asset_load_vehicle(pick, s, 0);
        td5_game_note_slot_car_swap(s, pick);   /* [round F FB] the results name the police car */

        /* Flag as a cop and give it a fresh, healthy car. */
        s_infected_mask |= (1u << s);
        g_wanted_damage_state[s] = 0x1000;

        /* AI-driven slot -> arm the cop driver; a human slot keeps manual control
         * (its cop identity comes from s_infected_mask, not the AI cop driver).
         * Over the net every net slot (0..np-1) is a remote human, so use the net
         * player count — num_human_players is forced to 1 locally. */
        int is_human = g_td5.network_active
                           ? td5_net_is_slot_active(s)   /* [round F FA] the race roster */
                           : ((s < humans) && !(g_td5.mp_ai_player_mask & (1u << s)));
        if (td5_roam_active()) {
            /* [round F FB item 3] the city: the roam route driver chases in COP MODE (the strip cop AI follows spans) */
            td5_roam_ai_set_held(s, 0);
            if (!is_human) td5_roam_ai_set_cop(s, 1);
            td5_sound_cop_siren_set(s, 1);
        } else if (!is_human)
            td5_ai_cop_chase_setup(s, 1);

        TD5_LOG_I(LOG_TAG, "INFECT: slot=%d converted to cop (car=%d, driver=%s)",
                  s, pick, is_human ? "human" : "AI");
    }
}

/* [round F FB item 3] COP CHASE in the city (plan docs/plans/ROUND_F_FB_copchase_city.md). A city race starts
 * inside a running free-roam session, long after race init, so the mode is switched on at that moment: wanted
 * mode on (the same V2V arrest hook, roles, INFECT and CHASE RESULTS as the strip chase), the lobby's MP mode
 * for split screen (`mp` = 1: roles from mp_mode_config) or the single-player rule (slot 0 is the cop), and every
 * per-race chase counter reset as InitRace does. Human cops get a police car (the INFECT swap, picked from the
 * race seed so it is the same every run). `on` = 0 switches it off again (race end / abandon / session end). */
void td5_game_roam_cop_chase(int on, int mp)
{
    int s;
    if (!on) {
        if (g_td5.wanted_mode_enabled) TD5_LOG_I(LOG_TAG, "city cop chase: off");
        g_td5.wanted_mode_enabled = 0;
        g_td5.mp_mode_config.mode = TD5_MP_MODE_RACE;
        td5_game_reset_infect_state();
        return;
    }
    g_td5.wanted_mode_enabled = 1;
    g_td5.special_encounter_enabled = 0;
    g_td5.mp_mode_config.mode = mp ? TD5_MP_MODE_COP_CHASE : TD5_MP_MODE_RACE;
    td5_game_reset_infect_state();
    td5_ai_reset_wanted_state();
    td5_game_clear_slot_car_swaps();
    memset(s_arrest_time, 0, sizeof(s_arrest_time));
    memset(s_wanted_rams, 0, sizeof(s_wanted_rams));
    memset(s_chase_outcome, 0, sizeof(s_chase_outcome));
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) {
        g_wanted_damage_state[s] = 0x1000;
        s_metrics[s].wanted_kills = 0;
        s_metrics[s].accumulated_score = 0;
    }
    for (s = 0; s < td5_roam_humans() && s < TD5_MAX_RACER_SLOTS; s++) {
        uint32_t ih;
        int pick;
        if (!td5_game_cop_chase_is_cop(s)) continue;
        if (td5_game_car_index_is_cop_car(td5_game_get_slot_car_index(s))) continue;   /* already a police car */
        ih = td5_game_get_race_seed() ^ (0x9E3779B9u * (uint32_t)(s + 1));
        ih ^= ih >> 15; ih *= 0x2C1B3C6Du; ih ^= ih >> 13;
        pick = k_infect_cop_cars[ih % 4u];
        td5_asset_load_vehicle(pick, s, 0);
        td5_game_note_slot_car_swap(s, pick);   /* [round F FB] the results name the police car */
        TD5_LOG_I(LOG_TAG, "city cop chase: human cop slot %d drives police car %d", s, pick);
    }
    td5_sound_cop_chase_sirens_on();
    TD5_LOG_I(LOG_TAG, "city cop chase: on (%s): cop slot %d, mask 0x%X, AI cop %d, INFECT %d",
              mp ? "split screen, the lobby's roles" : "single player, the player is the cop",
              td5_game_cop_chase_cop_slot(), (unsigned)g_td5.mp_mode_config.cop_slot_mask,
              mp ? g_td5.mp_mode_config.cop_is_ai : 0, td5_game_cop_chase_infect_enabled());
}

/* Returns 1 when the cop-chase win condition ends the race early. BUST_ALL: cop
 * wins once every suspect is arrested. SUDDEN_DEATH: cop wins on the first
 * arrest. MOST_BUSTS: no early end — the race runs to its natural finish and the
 * arrest tally decides. */
static int mp_cop_chase_resolved(void) {
    int active, busted = 0, wc;
    if (g_td5.mp_mode_config.mode != TD5_MP_MODE_COP_CHASE) return 0;
    if (!g_td5.wanted_mode_enabled) return 0;
    active = mp_cop_chase_count_suspects(&busted);
    /* [INFECT 2026-06-25] When INFECT mode has converted every suspect into a cop,
     * no suspects remain — the cops win. Checked BEFORE the active<=0 guard below
     * (which otherwise treats "no suspects" as "not a cop chase" and never ends
     * the round, since cops don't cross the finish line). Gated on at least one
     * conversion so a mis-configured 0-suspect setup can't false-trigger. */
    if (td5_game_cop_chase_infect_enabled() && active == 0 && s_infected_mask != 0) {
        TD5_LOG_I(LOG_TAG, "Cop chase INFECT: all suspects converted to cops -> race end");
        return 1;
    }
    if (active <= 0) return 0;
    /* [MP COP CHASE results 2026-06-25] Every suspect arrested -> nobody left to
     * chase, so end the race NOW regardless of win condition (user request: "when
     * police arrest all suspects it should go right to the results"). This also
     * subsumes the old BUST_ALL `busted >= active` check below. */
    if (busted >= active) {
        TD5_LOG_I(LOG_TAG, "Cop chase: all %d suspects arrested -> race end", active);
        return 1;
    }
    wc = g_td5.mp_mode_config.cop_win_condition;
    if (wc == TD5_COP_WIN_SUDDEN_DEATH && busted >= 1) {
        TD5_LOG_I(LOG_TAG, "Cop chase: SUDDEN DEATH — first arrest, cop wins");
        return 1;
    }
    return 0;
}

/* [round F FA item 2] TD5RE_NET_ALL_HUMANS_FINISH (default 1): see check_race_completion. */
static int net_all_humans_finish(void)
{
    static int v = -1;
    if (v < 0) {
        v = td5_env_int("TD5RE_NET_ALL_HUMANS_FINISH", 1, 0, 1);
        TD5_LOG_I(LOG_TAG, "net race end: %s (TD5RE_NET_ALL_HUMANS_FINISH=%d)",
                  v ? "every net player (roster) must finish or be out" : "slot 0 only (old)", v);
    }
    return v;
}

static int check_race_completion(uint32_t sim_delta) {
    int i;

    /* Phase 2: Post-finish cooldown (near-instant per TD5_RACE_END_DWELL).
     * [CAR DAMAGE 2026-06-28] When the finish-orbit is enabled, hold here for a
     * few seconds instead of ending instantly, so the chase camera can orbit the
     * player's (stationary, finished) car to show off the accumulated damage
     * before results. NOT during a replay (which reuses this path). Faithful
     * near-instant dwell when CarDamage is off. */
    if (s_post_finish_cooldown != 0) {
        uint32_t dwell = TD5_RACE_END_DWELL;
        if (td5_damage_finish_orbit_enabled() && (!s_replay_mode || !replay_keep_results_on()))
            dwell = (uint32_t)td5_damage_finish_orbit_hold_ms();
        s_post_finish_cooldown += sim_delta;
        if (s_post_finish_cooldown > dwell) {
            /* Dwell expired: build results and signal completion */
            s_post_finish_cooldown = 0;
            /* [REPLAY RESULTS PRESERVE 2026-06-27] A View Replay reaches this
             * completion path too (just like the original @0x42B5ED-0x42B626),
             * but it is NOT a real race — it must not rebuild the results table
             * or award cup points. Doing so overwrote the real standings with the
             * replay's partial outcome and made the replay "count as a new race".
             * The genuine results were snapshotted at replay-init and are restored
             * when the replay ends; here we only drive the fade/finish. */
            if (!s_replay_mode || !replay_keep_results_on()) {
                TD5_LOG_I(LOG_TAG, "Race completion: building results (dwell=%u)", dwell);
                build_results_table();
                td5_game_mp_cup_award();   /* [MP CUP] tally this race's points */
            } else {
                TD5_LOG_I(LOG_TAG, "Replay completion: skip results rebuild + cup award (real results preserved)");
            }
            return 1;
        }
        return 0;
    }

    /* [MP COP CHASE] Win condition can end the race early (bust-all / sudden
     * death). Mirrors the all-finished latch: start the post-finish dwell, then
     * phase 2 builds the results next tick. */
    if (mp_cop_chase_resolved()) {
        s_post_finish_cooldown = 1;
        s_race_end_timer_start = td5_plat_time_ms();
        s_race_end_tick = g_td5.simulation_tick_counter + 1u;   /* [round Y YK] */
        TD5_LOG_I(LOG_TAG, "Cop chase: win condition met -> race end");
        return 0;
    }

    /* Phase 1: Check if all required actors have finished */
    int all_finished = 1;

    /* [round Z ZE item 2] with 0x004AAF6C set the exe ends the race when slots 0 AND 1 have
     * finished [CONFIRMED @ 0x0040A1AB..0x0040A1C9], so a 2-car drag waits for the opponent and
     * the results show its real time instead of a pace estimate. */
    if (g_td5.time_trial_enabled ||
        (finish_time_1000_on() && two_car_flag() && active_racer_count() == 2 &&
         !g_td5.network_active)) {
        /* Time trial: only require slots 0 and 1 (human players) */
        for (i = 0; i < 2; i++) {
            if (s_slot_state[i].state != 3 &&
                s_metrics[i].post_finish_metric_base == 0) {
                all_finished = 0;
                break;
            }
        }
    } else {
        /* Normal race: the race ends when every HUMAN player has finished;
         * unfinished AI no longer block once all humans are done.
         *
         * [MP per-viewport finish 2026-06-13] Previously this ended the race as
         * soon as SLOT 0 finished (the `i != 0 && slot-0 done -> continue`
         * exception treated every other slot — including other human players —
         * as non-blocking). In split-screen MP that ended the race for everyone
         * the instant player 1 crossed the line. Now each human must finish; in
         * single-player (humans==1) this reduces to "slot 0 done", unchanged. */
        int humans = g_td5.num_human_players;
        if (humans < 1) humans = 1;
        if (humans > TD5_MAX_RACER_SLOTS) humans = TD5_MAX_RACER_SLOTS;

        /* [CUP TRACK SELECT 2026-06-25] AI-driven "players" (the ADD AI PLAYER dev
         * tool fills human-pool slots with bots; bit set in mp_ai_player_mask)
         * are NOT real humans, so they must not hold up the finish — the race ends
         * the moment every REAL human has crossed the line. mp_ai_player_mask is 0
         * in real human sessions, so this leaves normal split-screen/net MP and
         * single-player unchanged. */
        /* [MP COP CHASE results 2026-06-25] An ARRESTED suspect (damage bar
         * drained to 0) can never cross the finish line, so it must not hold up
         * the "all alive players reached the end" completion. Treat it as done in
         * both scans below. The race then ends once every cop + every un-arrested
         * suspect has finished (the all-suspects-arrested case ends even sooner
         * via mp_cop_chase_resolved above). */
        const int cop_chase = (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE)
                              && g_td5.wanted_mode_enabled;
        /* [round F FA item 2] In a NETWORK race num_human_players is forced to 1, so
         * only slot 0 counted as human: the race ended for everyone when the HOST
         * finished or (cop chase) was arrested, with the other players still driving.
         * The humans of a net race are the race roster (replicated in DXPSTART); a
         * slot dropped from the lockstep (feature 1) counts as done so it cannot hold
         * the race forever. Same on every peer: roster and drops are lockstep state.
         * TD5RE_NET_ALL_HUMANS_FINISH=0 = old (slot 0 only). */
        const int net_roster = g_td5.network_active && net_all_humans_finish();
        const uint32_t net_dropped = net_roster ? td5_net_dropped_mask() : 0u;
        if (net_roster) humans = TD5_MAX_RACER_SLOTS;

        int all_humans_done = 1;
        for (i = 0; i < humans; i++) {
            if (s_slot_state[i].state == 3) continue;             /* disabled */
            if (net_roster && (i >= TD5_NET_MAX_PLAYERS || !td5_net_is_slot_active(i))) continue;
            if (net_dropped & (1u << i)) continue;                /* dropped from the lockstep */
            if (g_td5.mp_ai_player_mask & (1u << i)) continue;    /* AI-driven, not a real human */
            if (cop_chase && td5_game_cop_chase_is_suspect(i) &&
                g_wanted_damage_state[i] <= 0) continue;          /* arrested -> done */
            /* [CAR BROKE DOWN 2026-07-10] A knocked-out HUMAN no longer auto-
             * completes. The old rule ("wrecked -> done") is what made a broken-
             * down player LOSE — the race ended around them. Now the race WAITS:
             * the player must press recovery (the "PRESS TO CONTINUE" prompt) to
             * force-recover and finish. AI/traffic knockouts still count as done
             * in the slot loop below (they can't press to continue). */
            if (s_slot_state[i].companion_1 == 0) { all_humans_done = 0; break; }
        }

        for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
            if (s_slot_state[i].state == 3) continue;  /* disabled */
            if (cop_chase && td5_game_cop_chase_is_suspect(i) &&
                g_wanted_damage_state[i] <= 0) continue;          /* arrested -> done */
            int is_human = (i < humans) &&
                           !(g_td5.mp_ai_player_mask & (1u << i));
            if (net_roster)
                is_human = (i < TD5_NET_MAX_PLAYERS) && td5_net_is_slot_active(i) &&
                           !(net_dropped & (1u << i));
            if (net_dropped & (1u << i)) continue;   /* dropped player: done */
            /* [CAR BROKE DOWN 2026-07-10] A knocked-out NON-human (AI/traffic) is
             * treated as done (it can't recover). A knocked-out HUMAN is NOT — it
             * blocks completion so the race waits for the CONTINUE press. */
            if (!is_human && td5_damage_slot_knocked_out(i)) continue;
            if (s_slot_state[i].companion_1 == 0) {     /* not finished */
                /* Unfinished AI (incl. AI-driven players) don't hold up the
                 * results once all real humans are done. */
                if (!is_human && all_humans_done && !s_wait_all_ai) continue;
                all_finished = 0;
                break;
            }
        }
    }

    if (all_finished) {
        /* Latch the cooldown accumulator to begin phase 2 */
        s_post_finish_cooldown = 1;
        s_race_end_timer_start = td5_plat_time_ms();
        s_race_end_tick = g_td5.simulation_tick_counter + 1u;   /* [round Y YK] */
        TD5_LOG_I(LOG_TAG,
                  "Race completion triggered: slot0=%d slot1=%d slot2=%d slot3=%d slot4=%d slot5=%d",
                  s_slot_state[0].companion_1,
                  s_slot_state[1].companion_1,
                  s_slot_state[2].companion_1,
                  s_slot_state[3].companion_1,
                  s_slot_state[4].companion_1,
                  s_slot_state[5].companion_1);
    }

    return 0;
}

/* ========================================================================
 * Per-sub-tick P2P timer countdown + timeout failure (0x40A2B0)
 *
 * Mirrors AdvancePendingFinishState @ 0x0040A2B0. The original packs a 16-bit
 * time bank at actor+0x344 as CONCAT11(hi, lo):
 *
 *   lo -= 2                              (sub-fractional counter, 0..56)
 *   if (lo < 0)  lo += 0x39, hi -= 1     (borrow 1 unit from the upper byte)
 *   if (hi < 0)  seed post-finish metrics and promote slot state to 2
 *
 * The decrement is gated on g_specialEncounterType != 0 (P2P modes only) and
 * on actor+0x328 (finish_time) still being zero. When hi underflows the
 * original sets:
 *   actor+0x328 = actor+0x34c        (post_finish_metric_base from stored field)
 *   actor+0x334 = clamp(actor+0x314 >> 8, min 1)
 *   actor+0x336 = (track_sub_progress * 0x5dc) / actor+0x334
 * and promotes state '\x01' -> '\x02' with companion_1 = '\x01', companion_2 = '\x02'.
 *
 * In the port, m->timer_ticks is a flat int16 representing the combined
 * HI*0x39 + LO bank, updated here with the same wraparound semantics so that
 * HUD/result code can keep treating it as a scalar. Timeout promotes slot
 * state to 2 (completed, but marked as a failure via post_finish_metric_base
 * fallback to cumulative_timer for sort fallback). This is the missing
 * race-fail-on-timeout path for P2P.
 * ======================================================================== */

/* [round Y YA item 2] The finish denominator + sub-tick the original seeds at every
 * finish (circuit 0x00409F4C-0x00409F91, P2P 0x0040A0E9-0x0040A137, timeout
 * 0x0040A355-0x0040A38F):
 *   actor+0x334 = max(1, longitudinal_speed(+0x314) / 256)   (CDQ/AND 0xFF/SAR 8)
 *   actor+0x336 = (int16)((gActorTrackSubProgress[slot] * 0x5DC) / actor+0x334)
 * 32-bit IMUL/IDIV. UpdateRaceOrder @ 0x0042F639 reads +0x336 as the tie-break. */
static void seed_finish_subtick(TD5_Actor *actor, int slot)
{
    int32_t ls = actor->longitudinal_speed;
    int32_t denom = (ls + (int32_t)((uint32_t)(ls >> 31) & 0xFFu)) >> 8;
    if (denom < 1) denom = 1;
    int32_t sub = td5_ai_get_track_sub_progress(slot);
    actor->finish_time_aux     = (int16_t)denom;
    int32_t d16 = (int32_t)(int16_t)denom;   /* the exe divides by the int16 it stored (MOVSX) */
    if (d16 == 0) d16 = 1;                    /* only past 16M speed; the exe would #DE */
    actor->finish_time_subtick = (int16_t)((int32_t)((uint32_t)sub * 0x5DCu) / d16);
    TD5_LOG_I(LOG_TAG, "finish_subtick: slot=%d sub_progress=%d denom=%d subtick=%d (orig 0x0040A11C)",
              slot, (int)sub, (int)d16, (int)actor->finish_time_subtick);
}

static void tick_pending_finish_timer(int slot) {
    ActorRaceMetric *m = &s_metrics[slot];

    /* [CONFIRMED @ 0x0040A2B0 AdvancePendingFinishState; Phase 2 follow-up
     *  2026-05-18] All five gates from orig now mirrored verbatim:
     *   gRaceSlotStateTable.slot[uVar1].state == '\x01'   (racing)
     *   && gRaceCameraTransitionGate == 0                 (countdown done)
     *   && g_replayModeFlag == 0                          (not replaying)
     *   && *(int *)(param_1 + 0x328) == 0                 (finish_time unset)
     *   && g_specialEncounterType != 0                    (P2P MODE ONLY)
     *
     * Port mirror of g_specialEncounterType is g_special_encounter
     * (resolved per-race in td5_game_init_race_session). Previously this
     * gate read g_td5.special_encounter_enabled, which is wired to the
     * COPS toggle in the frontend (td5_frontend.c:2681) and is therefore
     * the wrong global — when cops were OFF the timer never decremented
     * and the race never finished via the timer path.
     *
     * The gRaceCameraTransitionGate gate is mirrored via g_cameraTransitionActive
     * (collapsed-state convention, see tick_race_countdown delta E). The
     * sub-tick loop's outer paused=0 already prevents this function from
     * firing during the countdown window, but the explicit gate matches
     * orig structure for parity. The timer_ticks <= 0 early return was
     * removed — orig writes back the CONCAT11 value unconditionally inside
     * the finish_time==0 branch; the underflow lo=0x39 / hi-stays-0 path
     * is idempotent on an already-promoted slot (companion_1 gate above
     * catches it first).
     * [CONFIRMED @ 0x0040A2DC: if (g_specialEncounterType != 0 && ...).] */
    if (g_special_encounter == 0) return;  /* non-P2P -> no decrement */
    if (s_active_checkpoint.checkpoint_count == 0) return;
    /* state==1 gate per orig 0x0040A2DC. Port debug knob PlayerIsAI=1 forces
     * slot 0 to state==0 (mirrors orig attract-mode AI write at 0x0042ACCF)
     * but we still want the P2P checkpoint timer to tick down — otherwise
     * the HUD shows a frozen value forever and the race never finishes via
     * the timer-expiry path. Accept state==0 only for slot 0 under PlayerIsAI;
     * all other slots must be state==1 (racing). */
    if (s_slot_state[slot].state != 1) {
        if (!(slot == 0 && g_td5.ini.player_is_ai && s_slot_state[slot].state == 0)) {
            return;
        }
    }
    if (g_cameraTransitionActive != 0) return;          /* gRaceCameraTransitionGate */
    if (g_replay_mode != 0) return;                     /* g_replayModeFlag */
    if (s_slot_state[slot].companion_1 != 0) return;  /* already finished */
    if (m->post_finish_metric_base != 0) return;       /* already scored */

    /* Diagnostic: log slot 0's timer once a second so we can confirm decrement
     * cadence + observe the run-up to underflow. Removeable once timer behavior
     * is verified across tracks. */
    if (slot == 0) {
        static int s_log_div = 0;
        if ((++s_log_div % 30) == 0) {
            TD5_LOG_I(LOG_TAG,
                      "tick_pending_finish: slot=0 timer_ticks=%d cp_count=%d cp_idx=%d",
                      (int)m->timer_ticks,
                      (int)s_active_checkpoint.checkpoint_count,
                      (int)m->checkpoint_index);
        }
    }

    /* Faithful port of original AdvancePendingFinishState @ 0x0040A2DC:
     *   uVar6 = uVar5 - 2; if (uVar6 < 0) { uVar6 = uVar5 + 0x39; uVar2--; }
     *   *(ushort*)(actor+0x344) = CONCAT11(uVar2, uVar6);
     *
     * uVar5 = lo byte, uVar2 = hi byte. The wrap uVar5 + 0x39 (57) means
     * lo cycles 0..58 even / 1..59 odd → 30 sub-ticks per hi-decrement →
     * hi-byte = SECONDS at 30 Hz. The previous flat `-= 2` decremented
     * timer_ticks correctly in raw count but made the displayed hi-byte
     * tick at ~0.23/sec instead of 1/sec. */
    {
        uint16_t t = (uint16_t)m->timer_ticks;
        int hi = (int)((t >> 8) & 0xFF);
        int lo = (int)(t & 0xFF);
        int new_lo = lo - 2;
        if (new_lo < 0) {
            new_lo = lo + 0x39;
            if (hi == 0) {
                /* Hi-byte underflow → race-finish path below. */
                m->timer_ticks = 0;
            } else {
                hi -= 1;
                m->timer_ticks = (int16_t)(((uint16_t)hi << 8) | (uint8_t)new_lo);
            }
        } else {
            m->timer_ticks = (int16_t)(((uint16_t)hi << 8) | (uint8_t)new_lo);
        }
    }

    /* [round Y YH] The original reads +0x344 as an UNSIGNED ushort (hi byte = seconds
     * 0..255) and expires only on the hi-byte underflow [CONFIRMED @ 0x0040A2B0]. The
     * signed `<= 0` here expired any timer of 128 s or more on the spot. The underflow
     * path above stores 0, so expiry == unsigned zero. TD5RE_CP_TIMER_UNSIGNED=0 = old. */
    if (cp_timer_unsigned() ? ((uint16_t)m->timer_ticks == 0) : (m->timer_ticks <= 0)) {
        /* Timer expired - race-fail-on-timeout. Equivalent to the original's
         * state promotion at 0x0040A34F: post-finish metrics seeded and slot
         * flipped into state 2. Fall back to cumulative_timer when
         * post_finish_metric_base is unset so results sort consistently. */
        m->timer_ticks = 0;
        if (m->post_finish_metric_base == 0) {
            m->post_finish_metric_base = (m->cumulative_timer != 0)
                ? m->cumulative_timer
                : 1;  /* nonzero sentinel = "finished" for aggregator */
            /* [round Y YA item 2] +0x334/+0x336 as AdvancePendingFinishState
             * seeds them [CONFIRMED @ 0x0040A355-0x0040A38F]. */
            if (td5_ai_track_sub_progress_enabled()) {
                TD5_Actor *fa = td5_game_get_actor(slot);
                if (fa) seed_finish_subtick(fa, slot);
            }
        }
        s_slot_state[slot].companion_1 = 1;
        s_slot_state[slot].companion_2 = 2;
        s_slot_state[slot].state = 2;
        if (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) s_td6_cp_timed_out[slot] = 1;   /* [round Z ZF] */
        TD5_LOG_I(LOG_TAG,
                  "Actor finish: slot=%d mode=p2p-timeout timer=0 cumulative=%d cp=%d",
                  slot, m->cumulative_timer, (int)m->checkpoint_index);
    }
}

/* ========================================================================
 * Advance pending finish state per actor (0x40A2B0 / 0x409E80 per-actor body)
 *
 * Per-frame update for each actor: check circuit sectors or P2P checkpoints.
 * Called once per frame (not per sub-tick) — matches the original's
 * CheckRaceCompletionState cadence at the head of RunRaceFrame.
 * ======================================================================== */

static void advance_pending_finish_state(int slot, uint32_t sim_delta) {
    (void)sim_delta;   /* unused in this body (round I IB item 11: -Wunused-parameter) */
    ActorRaceMetric *m = &s_metrics[slot];
    TD5_Actor *actor = td5_game_get_actor(slot);

    /* Original reads actor+0x82 directly per-tick but does NOT sync it into
     * the metric struct — metric normalized_span stays 0 until checkpoint. */
    int16_t actor_span = actor ? actor->track_span_normalized : 0;

    /* Already finished */
    if (s_slot_state[slot].companion_1 != 0) return;

    /* [TD6 SYNTHESIZED CHECKPOINTS] Register a drive-through when this actor
     * reaches the next synthesized checkpoint span (derived from the in-track
     * ring/banner meshes — TD6.exe has no checkpoint-trigger data). Records a
     * split and, for the player, a brief HUD acknowledgement. Deliberately
     * runs BEFORE the circuit/P2P branches and does NOT end the race: P2P
     * finish stays s_td6_finish_span, circuit stays lap-based, and there is no
     * beat-the-clock fail-timer. s_td6_cp_count is 0 on every faithful TD5
     * track, so this is a no-op there. */
    /* [S18] For P2P TD6 tracks (s_td6_finish_span > 0) the checkpoint spans
     * ascend monotonically toward the finish, so gate them on the RAW
     * accumulated span (+0x84) for the same reason as the finish gate below:
     * a reverse at the start wraps the normalized span (+0x82) to ~ring_length-1
     * and would otherwise FALSELY register every checkpoint at once (observed:
     * "cp=1/5 span=2353" the moment the car reversed past span 0). The raw
     * accumulator equals the normalized span for forward driving (so forward
     * behaviour is unchanged) and stays negative on reverse. Circuit TD6 tracks
     * (s_td6_finish_span == 0) keep the normalized span — laps wrap there and
     * the normalized value is the correct lap-relative position. */
    int td6_cp_basis = (int)actor_span;
    /* Forward P2P gates on the RAW accumulator (+0x84) to dodge the reverse-at-start
     * normalized-span wrap. In REVERSE the player drives STRIPB forward so the
     * normalized span (+0x82) counts up monotonically and is the right basis (the raw
     * accumulator stays negative when driving the reverse direction). */
    if (s_td6_finish_span > 0 && actor && !g_td5.reverse_direction)
        td6_cp_basis = (int)*(int16_t *)((uint8_t *)actor + 0x84);
    if (s_td6_cp_count > 0 &&
        s_td6_cp_index[slot] < s_td6_cp_count &&
        td6_cp_basis >= s_td6_cp_spans[s_td6_cp_index[slot]]) {
        int idx = s_td6_cp_index[slot];
        if (idx < 9)
            m->lap_split_times[idx] = (int16_t)m->cumulative_timer;
        /* [FIX checkpoint-timer 2026-06-23] Add the per-checkpoint time bonus to
         * the P2P countdown bank. The byte-faithful P2P bonus path (~line 7110,
         * RE basis 0x00409E80: per-actor timer += signed16 record bonus) is
         * SKIPPED for TD6 P2P tracks because the s_td6_finish_span>0 branch in the
         * P2P section returns early before reaching it — so London's checkpoint
         * timer only ever counted DOWN and never gained time at a banner. Apply
         * the bonus seeded into s_active_checkpoint at race init here, where the
         * synthesized crossing is registered. timer_ticks is packed hi-byte=whole
         * seconds and time_bonus was seeded as (secs<<8), so a plain add mirrors
         * the original's `timer += bonus`. Gated on g_special_encounter so it only
         * fires when the TD6 checkpoint timer is actually enabled+seeded. */
        if (g_special_encounter != 0 &&
            idx < (int)s_active_checkpoint.checkpoint_count) {
            int16_t bonus = (int16_t)s_active_checkpoint.checkpoints[idx].time_bonus;
            {   /* [round Z ZF item 1] time left on reaching the banner */
                int left = (int)(((uint16_t)m->timer_ticks >> 8) & 0xFF);
                int vleft = td6_cp_virtual_left(m, idx);
                if (s_td6_cp_min_left[slot] < 0 || left < s_td6_cp_min_left[slot])
                    s_td6_cp_min_left[slot] = (int16_t)left;
                if (vleft < s_td6_cp_vmin[slot]) s_td6_cp_vmin[slot] = (int16_t)vleft;
                TD5_LOG_I(LOG_TAG, "TD6 checkpoint margin: slot=%d cp=%d left=%ds virtual=%ds", slot, idx + 1,
                          left, vleft);
            }
            if (bonus != 0) {
                /* [round Y YH] timer_ticks is the original's UNSIGNED packed ushort (secs<<8 | sub,
                 * 0..255 s). The synthesized 90 s initial scales to 108 s at difficulty tier 0
                 * (12/10), so a car at the first banner held 108 + 36 s; that read as negative
                 * under the old signed expiry and ended its race on the spot (Rome: slot 0 at
                 * sim tick 116; London reverse: five AI at their first banner). Add unsigned and
                 * saturate at 255 s 59 sub-ticks so the 16-bit value can never wrap.
                 * TD5RE_TD6_CP_SAT=0 restores the plain wrapping add. */
                uint32_t sum = (uint32_t)(uint16_t)m->timer_ticks + (uint32_t)(uint16_t)bonus;
                if (td6_cp_sat_enabled() && sum > 0xFF3Bu) {
                    TD5_LOG_I(LOG_TAG, "TD6 checkpoint bonus saturated: slot=%d cp=%d %u -> 0xFF3B",
                              slot, idx, (unsigned)sum);
                    sum = 0xFF3Bu;
                }
                m->timer_ticks = (int16_t)(uint16_t)sum;
                TD5_LOG_I(LOG_TAG,
                          "TD6 checkpoint bonus: slot=%d cp=%d +%ds (packed=%d) -> timer_ticks=%d",
                          slot, idx, (int)(bonus >> 8), (int)bonus, (int)m->timer_ticks);
            }
        }
        s_td6_cp_index[slot] = (uint8_t)(idx + 1);
        TD5_LOG_I(LOG_TAG,
                  "TD6 checkpoint: slot=%d cp=%d/%d span=%d timer=%d",
                  slot, idx + 1, s_td6_cp_count, td6_cp_basis,
                  m->cumulative_timer);
        /* [REMOVED 2026-06-05] previously poked the HUD's on-screen
         * "CHECKPOINT n/N" flash here (td5_hud_set_td6_checkpoint_flash) for
         * slot 0 — the user did not want that indicator. Split-time recording
         * above is retained. */
    }

    /* Race timer increment is driven per sub-tick in td5_game_run_race_frame
     * (see the per-slot block after sync_actor_race_metrics). Originally the
     * write at UpdateVehicleActor +0x34c runs once per sub-tick gated on the
     * countdown-cleared gate and actor+0x328==0, so it must not fire here
     * (this path runs once per render frame, which made the HUD timer accrue
     * countdown ticks and run at render-rate instead of the 30 Hz sim rate). */

    /* Circuit branch — faithful port of CheckRaceCompletionState circuit
     * body @ 0x00409E80 (condition gTrackIsCircuit!=0 && g_selectedGameType==0),
     * sector dispatch at LAB_0040A014, finish-state seeding at 0x00409FC0.
     *
     * Actor offsets (read via psVar5 = (short*)&actor[0x336]):
     *   psVar5[-0x15a] (+0x082) int16  track_span_normalized   — progress index (iVar13)
     *   psVar5[-0x11]  (+0x314) int32  longitudinal_speed       — finish denom source
     *   psVar5[-0x07]  (+0x328) int32  finish_time              — zero while racing
     *   psVar5[-0x01]  (+0x334) int16  finish_time_aux          — finish denominator
     *   psVar5[ 0x00]  (+0x336) int16  finish_time_subtick      — sector bitmask 0/1/3/7/0xF,
     *                                                              overwritten on finish
     *   psVar5[ 0x0b]  (+0x34C) int16  timing_frame_counter     — current race tick counter
     *   psVar5[ 0x0c]  (+0x34E) int16[9] checkpoint_split_times — per-lap delta array
     *   psVar5[ 0x24]  (+0x37E) uint8  checkpoint_count         — lap counter (byte)
     *
     * Globals:
     *   g_trackStartSpanIndex (g_td5.track_start_span_index)  — start-line anchor
     *   g_trackTotalSpanCount (g_td5.track_span_ring_length)  — ring length
     *   gCircuitLapCount      (g_td5.circuit_lap_count)       — laps to finish
     */
    /* [round Z ZE item 2] the exe takes this branch only with 0x004AAF6C clear
     * [CONFIRMED @ 0x00409E9E]: with the drag flag set a circuit uses the checkpoint path. */
    if (g_td5.track_type == TD5_TRACK_CIRCUIT && !(finish_time_1000_on() && two_car_flag())) {
        int32_t track_start = g_td5.track_start_span_index;
        int32_t total_spans = g_td5.track_span_ring_length;

        if (!actor || total_spans <= 0) {
            return;
        }

        /* ---------------------------------------------------------------
         * Split-time delta loop @ 0x00409E98 — runs unconditionally
         * before any lap/sector logic, every tick, every unfinished actor.
         *
         *   splits[lap]  = timing_frame_counter;        // seed current
         *   for (i = 0; i < lap; i++) {
         *       splits[lap] -= splits[i];               // subtract priors
         *   }
         *
         * At steady state: splits[lap] holds the DELTA ticks of the
         * currently-running lap (cumulative - sum of completed-lap deltas).
         * When the lap increments below, the slot freezes with its final
         * delta and splits[lap+1] takes over. Port's ActorRaceMetric
         * mirrors actor+0x34E as lap_split_times[9] (9 shorts = 18 bytes).
         * --------------------------------------------------------------- */
        {
            int lap = (int)m->checkpoint_index;
            if (lap >= 0 && lap < 9) {
                m->lap_split_times[lap] = (int16_t)m->cumulative_timer;
                for (int i = 0; i < lap; i++) {
                    m->lap_split_times[lap] -= m->lap_split_times[i];
                }
            }
        }

        /* ---------------------------------------------------------------
         * Start-line / lap-complete test @ 0x00409F78.
         * The original reads *psVar5 as a full int16 from actor+0x336 and
         * compares to 0xF literally. Port's uint8_t checkpoint_bitmask is
         * value-equivalent (never exceeds 0xF). Note: lap increment and
         * bitmask reset BOTH happen before the finish gate — that is, the
         * lap counter is already advanced when we check for finish.
         * --------------------------------------------------------------- */
        /* [TD6 LAP/FINISH FIX — track-scoped, OverrideTrackZip-gated]
         * The native gate requires the 4-sector checkpoint bitmask (==0x0F) to
         * latch before a start-line crossing counts a lap. But checkpoints are
         * a point-to-point feature (not meaningful on a circuit), AND the sector
         * boundary formula assumes track_start < ring/2 — on a substituted TD6
         * ring the start/finish straight (g_trackStartSpanIndex = OverrideStart
         * Span, e.g. 312 of 450) sits past the midpoint, so the sector bits
         * never latch and no lap/finish ever fires. For override tracks, count a
         * lap the simple circuit way: arm at the ring point opposite the start/
         * finish, then complete when the car returns to the start/finish span.
         * checkpoint_bitmask is reused as a 1-bit armed latch (the sector
         * dispatch is skipped for override below). The lap ticks exactly at the
         * visual start/finish straight where the grid spawns; faithful tracks
         * keep the byte-faithful sector-gated path unchanged. */
        /* [NATIVE REVERSE CIRCUIT 2026-06-28] A native TD5 circuit driven in
         * reverse loads STRIPB and mirrors its start span to (ring - fwd_start)
         * (see "reverse circuit start span" above). For tracks whose forward
         * start sits in the first half (e.g. Cheddar fwd=106), the mirrored
         * reverse start lands PAST the ring midpoint (577 of 683) — the exact
         * condition under which the 4-sector bitmask gate below never latches
         * (the sector boundary formula assumes track_start < ring/2), so no lap
         * ever counts and the race never finishes. Use the same position-
         * independent circuit lap logic as the TD6 path (arm opposite, complete
         * at start). Forward faithful circuits (start < ring/2) keep the
         * byte-faithful sector-gated path unchanged. */
        int use_simple_circuit_lap =
            (g_active_td6_level > 0) ||
            (g_td5.reverse_direction && g_track_is_circuit);
        int lap_crossed;
        if (use_simple_circuit_lap) {
            int32_t opp = (track_start + total_spans / 2) % total_spans;
            int32_t d_start = (int32_t)actor_span - track_start;
            if (d_start < 0) d_start = -d_start;
            if (d_start > total_spans - d_start) d_start = total_spans - d_start;
            int32_t d_opp = (int32_t)actor_span - opp;
            if (d_opp < 0) d_opp = -d_opp;
            if (d_opp > total_spans - d_opp) d_opp = total_spans - d_opp;
            if (d_opp <= 10) m->checkpoint_bitmask = 1;   /* arm at far side */
            /* [NATIVE REVERSE CIRCUIT 2026-06-29] Align the lap/finish with the
             * actual start/finish line (the banner sits at track_start). The
             * symmetric ±10 window latches when the car merely ENTERS the window
             * — up to 10 spans BEFORE the line — so the lap ticked early and out
             * of step with the banner. For reverse native circuits, complete only
             * once the car has REACHED/crossed track_start going forward (small
             * "spans past start"), keeping a 10-span catch window for fast cars
             * that skip the exact span. TD6 keeps the symmetric window. */
            if (g_td5.reverse_direction && g_active_td6_level == 0) {
                int32_t past = ((int32_t)actor_span - track_start) % total_spans;
                if (past < 0) past += total_spans;
                lap_crossed = (m->checkpoint_bitmask == 1 && past <= 10);
            } else {
                lap_crossed = (m->checkpoint_bitmask == 1 && d_start <= 10);
            }
        } else {
            lap_crossed = ((int32_t)actor_span >= (track_start - 1) &&
                           (int32_t)actor_span <= (track_start + 1) &&
                           m->checkpoint_bitmask == 0x0F);
        }
        if (lap_crossed) {
            /* lap++; bitmask = 0. DO NOT write split here — the delta loop
             * above has already captured it into lap_split_times[lap]. */
            m->checkpoint_index++;
            m->checkpoint_bitmask = 0;
            m->normalized_span = actor_span;

            TD5_LOG_I(LOG_TAG,
                      "Circuit lap complete: slot=%d lap=%d span=%d",
                      slot, m->checkpoint_index, (int)actor_span);

            if ((uint8_t)m->checkpoint_index == (uint8_t)g_td5.circuit_lap_count) {
                /* Finish state seeding @ 0x00409FC0.
                 * Gated on actor+0x328 == 0 (finish_time still zero).
                 *
                 *   actor+0x328  = (uint)(ushort) actor+0x34C     // finish_time
                 *   iVar        = (longitudinal_speed + sign) >> 8
                 *   actor+0x334 = max(iVar, 1)                     // finish denom
                 *   actor+0x336 = (track_sub_progress * 0x5DC) / finish_denom
                 *   slot.companion_state_1 = 1
                 *   slot.state             = 2
                 *   slot.companion_state_2 = 2
                 *
                 * track_sub_progress = gActorTrackSubProgress @ 0x004afc3c,
                 * mirrored since round Y YA item 2 as RS[0x37] (writer
                 * RenderTrackSegmentNearActor @ 0x00433CE0, td5_ai.c). */
                if (m->post_finish_metric_base == 0) {
                    m->post_finish_metric_base = m->cumulative_timer;

                    /* finish_denom: clamp(longitudinal_speed>>8, min 1).
                     * Original signed-right-shift with sign correction
                     * matches arithmetic divide-by-256. */
                    int32_t ls = (actor->longitudinal_speed + ((actor->longitudinal_speed >> 31) & 0xFFu));
                    int32_t denom = ls >> 8;
                    if (denom < 1) denom = 1;

                    /* gActorTrackSubProgress @ 0x004afc3c: per-slot int32, stride 0x11C.
                     * Sub-span fractional progress 0..255, used for sub-tick tie-breaking.
                     * [CONFIRMED @ 0x00409F76] formula: actor+0x336 = (sub_prog * 0x5DC) / denom
                     *
                     * The port approximates this by projecting the actor's world XZ position
                     * onto the current span's longitudinal axis (from the span's left vertex
                     * to the left vertex of the next span, clamped to 0..255).
                     * This faithfully captures the spatial meaning of sub-span progress
                     * at finish-line crossing. [INFERRED from UpdateTrafficRoutePlan read:
                     * span*0x100 + gActorTrackSubProgress = composite track progress.] */
                    int32_t sub_prog = 0;
                    if (td5_ai_track_sub_progress_enabled()) {
                        /* [round Y YA item 2] The exe reads gActorTrackSubProgress
                         * itself: MOV EAX,[EBX] with EBX walking 0x004AFC3C by
                         * 0x11C [CONFIRMED @ 0x00409EB8 / 0x00409F76]. No clamp. */
                        sub_prog = td5_ai_get_track_sub_progress(slot);
                    } else {
                        int span_i = (int)actor->track_span_raw;
                        TD5_StripSpan *sp_cur  = td5_track_get_span(span_i);
                        TD5_StripSpan *sp_next = td5_track_get_span(span_i + 1);
                        if (sp_cur && sp_next) {
                            TD5_StripVertex *vl0 = td5_track_get_vertex((int)sp_cur->left_vertex_index);
                            TD5_StripVertex *vl1 = td5_track_get_vertex((int)sp_next->left_vertex_index);
                            if (vl0 && vl1) {
                                /* Span longitudinal axis vector (in strip-local 16-bit units) */
                                int32_t ax = (int32_t)vl1->x - (int32_t)vl0->x;
                                int32_t az = (int32_t)vl1->z - (int32_t)vl0->z;
                                int64_t len2 = (int64_t)ax * ax + (int64_t)az * az;
                                if (len2 > 0) {
                                    /* Actor position relative to span origin (strip-local units) */
                                    int32_t rx = (actor->world_pos.x >> 8) - (int32_t)sp_cur->origin_x - (int32_t)vl0->x;
                                    int32_t rz = (actor->world_pos.z >> 8) - (int32_t)sp_cur->origin_z - (int32_t)vl0->z;
                                    /* Dot product / length² gives fractional progress 0..1,
                                     * scaled to 0..255 to match gActorTrackSubProgress range. */
                                    int64_t dot = (int64_t)rx * ax + (int64_t)rz * az;
                                    int32_t prog256 = (int32_t)((dot * 256) / len2);
                                    if (prog256 < 0)   prog256 = 0;
                                    if (prog256 > 255) prog256 = 255;
                                    sub_prog = prog256;
                                }
                            }
                        }
                    }

                    /* Mirror into actor so UpdateRaceOrder / results-screen
                     * consumers see the same values the original wrote. */
                    actor->finish_time         = m->cumulative_timer;
                    actor->finish_time_aux     = (int16_t)denom;
                    actor->finish_time_subtick = (int16_t)((int32_t)((uint32_t)sub_prog * 0x5DCu) / denom);
                    TD5_LOG_I(LOG_TAG, "finish_subtick: slot=%d sub_progress=%d denom=%d subtick=%d (orig 0x00409F76%s)",
                              slot, (int)sub_prog, (int)denom, (int)actor->finish_time_subtick,
                              td5_ai_track_sub_progress_enabled() ? "" : ", knob 0: projection");
                }
                s_slot_state[slot].companion_1 = 1;
                /* [CONFIRMED @ 0x00409FCC] Original: param_1[1]='\x01' (companion_2=1),
                 * NOT 2. P2P branch at 0x0040A180 also writes '\x01'. Circuit was
                 * incorrectly setting companion_2=2. */
                s_slot_state[slot].companion_2 = 1;
                s_slot_state[slot].state = 2;

                TD5_LOG_I(LOG_TAG,
                          "Actor finish: slot=%d mode=circuit lap=%d timer=%d span=%d",
                          slot, m->checkpoint_index, m->cumulative_timer,
                          (int)actor_span);
            }
        }

        /* ---------------------------------------------------------------
         * 4-case sector bitmask dispatch @ LAB_0040A014.
         *   remaining = total - 2*start
         *   boundary  = 2*start + 1         (sector 0)
         *   step      = remaining / 5       (integer, signed)
         *   boundary_n = boundary + n*step  (n = 0..3)
         * Each sector promotes the mask only if the previous sector
         * latched (0→1, 1→3, 3→7, 7→0xF). This enforces one-direction
         * travel — a spun-out car moving backward cannot skip sectors to
         * reach 0xF and illegitimately trip the start-line lap increment.
         * --------------------------------------------------------------- */
        if (g_active_td6_level == 0) {  /* native sector anti-cut gate;
            * ALL TD6 tracks (g_active_td6_level>0) — whether OverrideTrackZip OR a
            * MENU-SELECTED slot (e.g. Egypt DefaultTrack=31) — use the simple armed
            * start-line crossing above and must NOT run this, because it reuses
            * checkpoint_bitmask as the 1-bit armed latch. [#20 EGYPT LAP FIX] The old
            * gate (override_track_zip==0) was TRUE for menu-selected TD6 circuits, so
            * this sector dispatch ran and set bitmask=0x01 at the first sector near the
            * start, which the TD6 lap logic misread as "armed at far side" -> false lap
            * at span ~19 -> race ended after a few spans. Keying on g_active_td6_level
            * matches the lap-logic condition at the top of this block. */
            int32_t remaining = total_spans - track_start * 2;
            int32_t boundary  = track_start * 2 + 1;
            int32_t step      = remaining / 5;   /* matches orig; signed div */

            for (int sector = 0; sector < 4; sector++) {
                if ((int32_t)actor_span >= (boundary - 2) &&
                    (int32_t)actor_span <= boundary) {
                    switch (sector) {
                    case 0:
                        if (m->checkpoint_bitmask == 0x00)
                            m->checkpoint_bitmask = 0x01;
                        break;
                    case 1:
                        if (m->checkpoint_bitmask == 0x01)
                            m->checkpoint_bitmask = 0x03;
                        break;
                    case 2:
                        if (m->checkpoint_bitmask == 0x03)
                            m->checkpoint_bitmask = 0x07;
                        break;
                    case 3:
                        if (m->checkpoint_bitmask == 0x07)
                            m->checkpoint_bitmask = 0x0F;
                        break;
                    }
                }
                boundary += step;
            }
        }
    } else {
        /* [TD6 P2P FINISH — track-scoped] Migrated TD6 point-to-point tracks
         * ship no checkpoint data (synth LEVELINF +0x08 == 0), so the native
         * checkpoint-finish below never fires and the race could not end. End
         * the race for these tracks when the player reaches the registered
         * finish span (near the end of the strip). Faithful TD5 P2P tracks have
         * s_td6_finish_span == 0 and fall through to the byte-faithful
         * checkpoint path unchanged. */
        if (s_td6_finish_span > 0) {
            /* [S18 FIX — reverse-at-start retirement] Gate the finish on the RAW
             * accumulated span (+0x84, span_accumulated), NOT the wrapped
             * normalized span (+0x82 = actor_span).
             *
             * On a TD6 P2P track the grid sits near span 0 (Rome/London
             * start_span=20, slot-0 spawns ~span 11). A small reverse off the
             * line decrements the raw accumulator below 0; NormalizeActorTrackWrap
             * State (@0x00443FB0) then wraps a negative raw to ring_length-1
             * (Rome: -1 -> 2353), and that high value spuriously satisfied
             * `actor_span >= finish_span` (2348) and ENDED the race after ~2 s of
             * reverse (the user-reported "reversing at the start kicks me off the
             * race entirely"; confirmed in log: "span=2353 finish=2348 timer=107").
             *
             * The raw accumulator is monotonic forward progress: it only reaches
             * finish_span by actually driving there and goes NEGATIVE on reverse,
             * so it never trips on a backward wrap. For a legitimate forward
             * finish raw == normalized (both < ring_length on a no-branch synth
             * P2P ring), so this is byte-identical for the normal finish and only
             * differs on the backward-wrap case. */
            int32_t raw_acc = actor
                ? (int32_t)*(int16_t *)((uint8_t *)actor + 0x84)
                : (int32_t)actor_span;
            /* [R3 item 18 instrumentation] Watch the finish gate for slot 0 so a
             * drive can PROVE the mechanism: raw_acc (+0x84) must climb to
             * s_td6_finish_span for a P2P finish. If the finish span is placed on a
             * corridor tail beyond the main ring, raw_acc plateaus at ~ring_len on a
             * main-line drive and never reaches it -- the race never ends. Throttled
             * to once a second. Remove once autotrack finish is confirmed stable. */
            if (slot == 0) {
                static int s_r3_finish_div = 0;
                if ((++s_r3_finish_div % 30) == 0) {
                    TD5_LOG_I(LOG_TAG,
                              "R3-finish watch: slot=0 raw_acc=%d norm_span=%d "
                              "finish=%d ring=%d",
                              (int)raw_acc, (int)actor_span, s_td6_finish_span,
                              td5_track_get_ring_length());
                }
            }
            if (s_slot_state[slot].companion_1 == 0 &&
                raw_acc >= s_td6_finish_span) {
                m->post_finish_metric_base = m->cumulative_timer;
                s_slot_state[slot].companion_1 = 1;
                s_slot_state[slot].companion_2 = 1;
                s_slot_state[slot].state = 2;
                TD5_LOG_I(LOG_TAG,
                          "Actor finish: slot=%d mode=td6-p2p raw=%d norm=%d finish=%d timer=%d",
                          slot, (int)raw_acc, (int)actor_span, s_td6_finish_span,
                          m->cumulative_timer);
                if (g_special_encounter != 0 && s_td6_cp_count > 0 && slot < TD5_MAX_RACER_SLOTS) {
                    /* [round Z ZF item 1] virtual time left at the line */
                    int vleft = td6_cp_virtual_left(m, s_td6_cp_index[slot]);
                    if (vleft < s_td6_cp_vmin[slot]) s_td6_cp_vmin[slot] = (int16_t)vleft;
                    TD5_LOG_I(LOG_TAG, "TD6 checkpoint margin: slot=%d finish virtual=%ds race=%ds", slot, vleft,
                              m->cumulative_timer / 30);
                }
            }
            return;   /* TD6 P2P: this is the only finish path (no checkpoints) */
        }

        /* Point-to-point / time trial: checkpoint crossing (0x409E80 P2P branch)
         * Original comparison: (int)(uint)(uint16_t)threshold <= (int)(int16_t)span
         *
         * LEVELINF +0x08 gate (asm 0x0040A047):
         *   MOV EAX,[g_trackEnvironmentConfig + 8]; TEST EAX,EAX; JZ 0x0040A1F7
         * When LEVELINF +0x08 is zero the original short-circuits the entire
         * P2P per-actor loop. Port mirrors this two ways:
         *   1. Asset load zeroes s_active_checkpoint.checkpoint_count when
         *      +0x08 == 0 (td5_game.c:1204), so the block below is a no-op.
         *   2. Explicit early-out here as a belt-and-braces guard against any
         *      path that leaves checkpoint_count stale while +0x08 is 0. */
        if (s_levelinf_checkpoint_config == 0) {
            if (slot == 0) {
                static int s_log_div = 0;
                if ((++s_log_div % 120) == 0) {
                    TD5_LOG_I(LOG_TAG,
                              "P2P checkpoint skipped: LEVELINF +0x08 == 0 (no checkpoints on track)");
                }
            }
            return;
        }
        if (m->checkpoint_index < s_active_checkpoint.checkpoint_count) {
            int cp = m->checkpoint_index;
            int threshold = (int)(unsigned int)s_active_checkpoint.checkpoints[cp].span_threshold;
            int span_val  = (int)actor_span;
            if (slot == 0) {
                static int s_log_div = 0;
                if ((++s_log_div % 60) == 0) {
                    TD5_LOG_I(LOG_TAG,
                              "P2P checkpoint watch: slot=0 cp=%d span=%d threshold=%d bonus=%d remaining_cps=%d",
                              cp, span_val, threshold,
                              (int)(int16_t)s_active_checkpoint.checkpoints[cp].time_bonus,
                              (int)s_active_checkpoint.checkpoint_count - cp);
                }
            }
            if (span_val >= threshold) {
                /* Crossed checkpoint: add time bonus */
                m->timer_ticks +=
                    (int16_t)s_active_checkpoint.checkpoints[cp].time_bonus;
                m->checkpoint_index++;
                m->normalized_span = actor_span;
                TD5_LOG_I(LOG_TAG,
                          "Checkpoint crossed: slot=%d cp=%d span=%d threshold=%d bonus=%d timer=%d",
                          slot, cp, span_val, threshold,
                          (int)(int16_t)s_active_checkpoint.checkpoints[cp].time_bonus,
                          m->cumulative_timer);

                /* Store split time — raw timing_frame_counter at crossing [CONFIRMED @ 0x00409E98] */
                if (cp < 9) {
                    m->lap_split_times[cp] = (int16_t)m->cumulative_timer;
                }
            }
        }

#ifndef TD5RE_RELEASE
        /* [QUICK RACE DEBUG 2026-07-21] "END AT CHKPT N": on a point-to-point track,
         * force-finish the whole race the moment the PLAYER (slot 0) reaches
         * checkpoint N (dev-only Quick Race RACE OPTIONS row; force_finish is
         * idempotent so calling it each tick past N is safe). */
        if (slot == 0 && g_td5.ini.dbg_end_checkpoint > 0 && !g_track_is_circuit &&
            m->checkpoint_index >= g_td5.ini.dbg_end_checkpoint) {
            td5_game_force_finish_race();
        }
#endif

        /* Check if all checkpoints passed (skip if checkpoint data not loaded) */
        if (s_active_checkpoint.checkpoint_count > 0 &&
            m->checkpoint_index >= s_active_checkpoint.checkpoint_count) {
            /* [round Y YA item 2] Gated on finish_time (+0x328) == 0 like the exe
             * [CONFIRMED @ 0x0040A0E2]: seed +0x334/+0x336 from gActorTrackSub-
             * Progress (0x0040A11C reads [EDI], EDI = 0x004AFC3C + slot*0x11C). */
            int first_finish = (m->post_finish_metric_base == 0);
            if (first_finish && actor &&
                td5_ai_track_sub_progress_enabled()) {
                seed_finish_subtick(actor, slot);
            }
            m->post_finish_metric_base = m->cumulative_timer;
            /* [round Z ZE item 2] The exe rescales the finish time when 0x004AAF6C is set
             * [CONFIRMED @ 0x0040A13B: MOV EAX,[0x004AAF6C]; TEST; JZ]:
             *   +0x328 = +0x328 * 1000 - (int)(+0x336 * 1000) / 256   (CDQ/AND 0xFF/SAR 8)
             * 0x004AAF6C is the DRAG flag (ConfigureGameTypeFlags 0x00410E6C, frontend type 7 =
             * Drag Race; InitializeRaceSession 0x0042AD79, the drag strip as the track), so only a
             * drag finish is in these units: 1/30000 s, which the drag results show as mm:ss.mmm
             * [0x00422248]. The port keeps post_finish_metric_base in ticks (order, results sort,
             * cup totals and the HUD all read ticks) and stores the exe's value beside it for the
             * results screen. The old line here added (span*1500/avg)*1000 - avg*1000/256 into
             * speed_bonus: a garbled copy of this rescale, read by nothing a player sees. */
            if (first_finish && actor && finish_time_1000_on() && two_car_flag()) {
                int32_t x = (int32_t)actor->finish_time_subtick * 1000;
                m->finish_time_1000 = m->cumulative_timer * 1000
                                    - ((x + (int32_t)((uint32_t)(x >> 31) & 0xFFu)) >> 8);
                TD5_LOG_I(LOG_TAG, "finish_time_1000: slot=%d ticks=%d subtick=%d value=%d (orig 0x0040A13B)",
                          slot, (int)m->cumulative_timer, (int)actor->finish_time_subtick,
                          (int)m->finish_time_1000);
            }
            s_slot_state[slot].companion_1 = 1;
            s_slot_state[slot].companion_2 = 1;
            s_slot_state[slot].state = 2;
            TD5_LOG_I(LOG_TAG,
                      "Actor finish: slot=%d mode=checkpoint checkpoints=%d timer=%d span=%d",
                      slot, m->checkpoint_index, m->cumulative_timer, (int)actor_span);
        }
    }
}

static void sync_actor_race_metrics(int slot)
{
    TD5_Actor *actor = td5_game_get_actor(slot);
    ActorRaceMetric *m = &s_metrics[slot];

    if (!actor) {
        return;
    }

    actor->finish_time = m->post_finish_metric_base;
    actor->pending_finish_timer = (cp_timer_unsigned() || m->timer_ticks > 0) ? (uint16_t)m->timer_ticks : 0;
    actor->timing_frame_counter = (int16_t)m->cumulative_timer;
    for (int i = 0; i < 9; i++)
        actor->checkpoint_split_times[i] = m->lap_split_times[i];
}

/* ========================================================================
 * Accumulate speed bonus (0x40A3D0)
 * ======================================================================== */

static void accumulate_speed_bonus(int slot) {
    /* [FIX 2026-05-24 OVERSIGHT: dead-fields; orig 0x0040A3D0 AccumulateVehicleSpeedBonusScore]
     *
     * Previous implementation read m->forward_speed / m->skid_factor /
     * m->contact_count which are NEVER WRITTEN anywhere in the codebase
     * (grep-confirmed: only declared in struct + read here). Effective no-op.
     *
     * Rewrite per orig 0x0040A3D0 to read directly from actor fields:
     *   gate: finish_time==0, surface_contact_flags==0, lateral_speed>0,
     *         (sim_tick_counter & 3) == 0
     *   bonus = (lateral_speed >> 15) - (race_position >> 1)
     *   clamp 0 if surface_type_chassis > 15 OR bonus < 0
     *   slot-0 only: bonus = 0 if track_span_normalized < track_span_high_water
     *   accumulate into actor->clean_driving_score (+0x2C8).
     */
    TD5_Actor *actor = td5_game_get_actor(slot);
    ActorRaceMetric *m = &s_metrics[slot];

    if (!actor) return;
    /* [FIX 2026-05-31 cop-chase] No passive speed/clean-driving bonus in cop
     * chase. In the original the clean-driving score is gated on the actor-9
     * special encounter, which is DISABLED in wanted mode (gSpecialEncounter
     * Enabled=0), so cop-chase POINTS = the RAM/BUST score ONLY — you do NOT
     * earn points just for driving. User-confirmed against the original; the
     * port previously accumulated this every tick into accumulated_score (the
     * field the cop-chase POINTS HUD reads), making POINTS tick up while
     * merely driving. Ram points (td5_game_add_wanted_score) still accrue. */
    if (g_td5.wanted_mode_enabled) return;
    if (s_slot_state[slot].companion_1 != 0) return;       /* finished */
    if (actor->finish_time != 0) return;                    /* finished (mirrors orig actor+0x328 gate) */
    if (actor->surface_contact_flags != 0) return;          /* in contact / airborne flag set */
    if (actor->lateral_speed <= 0) return;
    if ((g_td5.simulation_tick_counter & 3) != 0) return;

    int bonus = (actor->lateral_speed >> 15) - ((int)actor->race_position >> 1);
    if (actor->surface_type_chassis > 15 || bonus < 0) bonus = 0;

    /* Slot-0 only: no bonus if behind high-water mark (orig per-slot gate). */
    if (slot == 0 && actor->track_span_normalized < actor->track_span_high_water) {
        bonus = 0;
    }

    actor->clean_driving_score += bonus;
    /* Keep per-slot mirror so HUD/serialization paths that already read
     * m->accumulated_score continue to function. */
    m->accumulated_score += bonus;
}

/* ========================================================================
 * Decay ultimate variant timer (0x40A440)
 * ======================================================================== */

static void decay_ultimate_timer(int slot) {
    ActorRaceMetric *m = &s_metrics[slot];

    if (s_slot_state[slot].companion_1 != 0) return;
    if (g_td5.race_rule_variant != 4) return;   /* Ultimate mode only */

    m->accumulated_score -= 1;
    if (m->accumulated_score < 0) m->accumulated_score = 0;
}

/* ========================================================================
 * Adjust checkpoint timers by difficulty (0x40A530)
 *
 * Applied once per human player during InitializeRaceSession.
 *   Easy   (tier 0): +20% time (multiply by 12/10)
 *   Normal (tier 1): +10% time (multiply by 11/10)
 *   Hard   (tier 2): no adjustment (baseline)
 *
 * [L5 promotion sweep audit 2026-05-18 — byte-equivalent]
 *   Decompile of AdjustCheckpointTimersByDifficulty @ 0x0040A530 verified
 *   line-by-line against this routine. The two scaling branches (tier=0
 *   ×12/10, tier=1 ×11/10) and the unconditional actor field clears
 *   (+0x344=table[+2], +0x37E=0, +0x328=0, +0x34C=0) all reproduce here
 *   with semantic-equivalent writes into the port's ActorRaceMetric.
 *
 * [ARCH-DIVERGENCE — per-slot ActorRaceMetric vs in-place table mutation]
 *   Original mutates g_raceCheckpointTablePtr[+2] AND the per-checkpoint
 *   time_bonus entries IN PLACE, then re-reads on subsequent slot calls.
 *   The port stores the scaled values into s_active_checkpoint (per-race)
 *   plus per-slot s_metrics[]. To preserve idempotency the port gates the
 *   scaling on slot==0 (mirroring orig's +0x375==0 / "is human player"
 *   discriminator). Value identity across all six racer slots is
 *   preserved — only the storage layout differs.
 * ======================================================================== */

static void adjust_checkpoint_timers(int slot) {
    ActorRaceMetric *m = &s_metrics[slot];
    int numerator = 10, denominator = 10;

    /* Original AdjustCheckpointTimersByDifficulty @ 0x0040A530:
     *   1. If +0x375 == 0 (slot 0): scale *(ptr+2) and each checkpoint
     *      bonus in place by difficulty tier.
     *   2. Then unconditionally: actor+0x344 = *(ptr+2), and clear +0x37E,
     *      +0x328, +0x34C on the actor.
     * The in-place table mutation is why scaling happens at most once:
     * subsequent slot-0 (re-entry) or non-slot-0 calls re-read the already
     * scaled table and produce identical values. */

    int is_slot_zero = (slot == 0);

    /* Step 1 — scale table in place, gated on slot 0.
     * Original AdjustCheckpointTimersByDifficulty @ 0x0040A530 reads
     * gRaceDifficultyTier (@ 0x00463210, .data-initialized to 2 = Hard),
     * NOT the user-selected difficulty. The port mirrors this via
     * g_td5.difficulty_tier (initialized to 2 in td5re.c). Previously
     * the port read g_td5.difficulty (user-selected, default Normal=1),
     * which caused an unintended 1.1× scale on the Hard-tier default
     * binary state. [CONFIRMED @ 0x0040A55A reads gRaceDifficultyTier,
     * 0x0040A57F scales *12/10, 0x0040A5AF scales *11/10.] */
    if (is_slot_zero) {
        switch (g_td5.difficulty_tier) {
        case 0: numerator = 12; break;  /* tier 0 (Easy AI):   +20% */
        case 1: numerator = 11; break;  /* tier 1 (Normal AI): +10% */
        case 2:
        default:
            numerator = 10; break;       /* tier 2 (Hard AI):  no change */
        }
        TD5_LOG_I(LOG_TAG,
                  "adjust_checkpoint_timers: tier=%d scale=%d/10 initial_time=%d -> scaled=%d",
                  g_td5.difficulty_tier, numerator,
                  (int)s_active_checkpoint.initial_time,
                  (int)((int)s_active_checkpoint.initial_time * numerator / denominator));
        if (numerator != denominator) {
            s_active_checkpoint.initial_time =
                (uint16_t)((int)s_active_checkpoint.initial_time *
                           numerator / denominator);
            for (int i = 0; i < (int)s_active_checkpoint.checkpoint_count && i < 5; i++) {
                s_active_checkpoint.checkpoints[i].time_bonus =
                    (uint16_t)((int)s_active_checkpoint.checkpoints[i].time_bonus *
                               numerator / denominator);
            }
        }
    }

    /* Step 2 — seed actor+0x344 (= m->timer_ticks) + clear timers.
     * s_active_checkpoint.initial_time is now the already-scaled value,
     * so every slot reads the same final value as the original. */
    m->timer_ticks = (int16_t)s_active_checkpoint.initial_time;
    m->checkpoint_index = 0;
    m->post_finish_metric_base = 0;
    m->cumulative_timer = 0;
}

/* ========================================================================
 * Build race results table (0x40A8C0)
 *
 * Populates s_results from s_metrics, then sorts by the appropriate
 * metric for the current game type.
 * ======================================================================== */

static void build_results_table(void) {
    int i;
    int battle = td5_game_battle_mode_active();   /* [TRAFFIC BATTLE 2026-06-28] */

    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        ActorRaceMetric *m = &s_metrics[i];
        RaceResultEntry *r = &s_results[i];
        TD5_Actor *actor_i = td5_game_get_actor(i);

        r->slot_flags = (s_slot_state[i].state != 3) ? 1 : 0;
        r->slot_index = (uint8_t)i;

        /* If AI didn't actually finish, synthesize a finish time */
        if (m->post_finish_metric_base == 0 && s_slot_state[i].state != 3) {
            /* [round Y YK] BuildRaceResultsTable @ 0x0040A8C0 draws rand() & 0x1F here. The CRT sequence is also drawn
             * per rendered frame (engine pitch, particles, the trackside camera), so the draw, and the estimated finish
             * of a car still racing, changed from run to run. TD5RE_RESULTS_EST_SEEDED (default 1): the same & 0x1F of
             * an MSVC-rule LCG step seeded from this race's seed and the slot; 0 = the shared rand(). */
            static int s_est_seeded = -1;
            int jitter;
            if (s_est_seeded < 0) {
                s_est_seeded = td5_env_int("TD5RE_RESULTS_EST_SEEDED", 1, 0, 1);
                TD5_LOG_I(LOG_TAG, "results estimate: TD5RE_RESULTS_EST_SEEDED=%d (1 = drawn from the race seed, 0 = rand())",
                          s_est_seeded);
            }
            if (s_est_seeded) {
                uint32_t h = (s_saved_race_seed ^ (0x9E3779B9u * (uint32_t)(i + 1))) * 0x343FDu + 0x269EC3u;
                jitter = (int)((h >> 16) & 0x7FFFu) & 0x1F;
            } else {
                jitter = rand() & 0x1F;
            }
            int estimated = jitter + m->cumulative_timer + 100;
            m->post_finish_metric_base = estimated;
        }

        r->primary_metric   += m->post_finish_metric_base;
        r->secondary_metric += m->accumulated_score;
        /* [FIX 2026-05-25 hud-metrics; orig 0x0040AA0F BuildResultsTable]
         *   Orig reads peak_speed/avg_speed/wanted_kills from the ACTOR
         *   (psVar7[0x155]=actor+0x330, psVar7[0x156]=actor+0x332,
         *   psVar7[0x17f]=actor+0x384). Port's s_metrics mirrors are dead
         *   fields (zero writers). Read directly from actor to match. */
        if (actor_i) {
            r->wanted_kills = (uint8_t)(actor_i->special_encounter_state & 0xFF);
            r->speed_bonus  += actor_i->average_speed_metric;
            if (actor_i->peak_speed > r->top_speed)
                r->top_speed = actor_i->peak_speed;
        } else {
            r->wanted_kills = (uint8_t)m->wanted_kills;
            r->speed_bonus += m->speed_bonus;
            if (m->top_speed > r->top_speed)
                r->top_speed = (int16_t)m->top_speed;
        }

        /* Award position points based on game type */
        int pos = s_race_order[i];
        if (battle) {
            /* [TRAFFIC BATTLE 2026-06-28] Placement is ignored — the ONLY metric
             * that matters is WRECKS (wanted_kills). Drive the descending sort
             * off secondary_metric (which sort_results_by_score_desc ranks) so we
             * can reuse that routine: override it to the wreck count and skip the
             * championship / ultimate position points entirely. */
            r->secondary_metric = (int32_t)r->wanted_kills;
        } else if (td5_game_finish_place_hidden()) {
            /* [round VC 2026-11-09] SP cop chase has no finishing place, so no
             * placing points either: they turned the HUD's ram POINTS into
             * "POINTS 155" for a 140-point chase on the last frames (the results
             * table now shows the ram score alone, td5_game_get_wanted_score). */
        } else if (g_td5.race_rule_variant == 0 && pos < TD5_MAX_RACER_SLOTS) {
            /* Championship: {15, 12, 10, 5, 4, 3} */
            r->secondary_metric += s_championship_points[pos];
        } else if (g_td5.race_rule_variant == 4 && pos < TD5_MAX_RACER_SLOTS) {
            /* Ultimate: {1000, 500, 250, 0, 0, 0} */
            r->secondary_metric += s_ultimate_points[pos];
        }
    }

    cop_chase_capture_outcomes();   /* [round VC] freeze BUSTED / ESCAPED per suspect */

    /* Sort results by the appropriate metric for the game type */
    if (battle) {
        /* [TRAFFIC BATTLE 2026-06-28] Winner = most WRECKS (secondary_metric was
         * set to the wreck count above). Reuse the descending-score sort. */
        sort_results_by_score_desc();
        return;
    }
    switch (g_td5.game_type) {
    case TD5_GAMETYPE_CHAMPIONSHIP:
    case TD5_GAMETYPE_ULTIMATE:
        sort_results_by_score_desc();
        break;
    case TD5_GAMETYPE_ERA:
    case TD5_GAMETYPE_CHALLENGE:
    case TD5_GAMETYPE_PITBULL:
    case TD5_GAMETYPE_MASTERS:
    default:
        sort_results_by_time_asc();
        break;
    }
}

/* ========================================================================
 * Reset results table (0x40A880)
 *
 * [CONFIRMED @ 0x0040a880 ResetRaceResultsTable; L5 promotion sweep audit
 *  2026-05-18] -- ARCH-DIVERGENCE, behaviour-equivalent.
 *
 * Orig per-entry zero with byte[1]=entry_idx priming, then entry[0].byte[0]=1.
 * Port memsets to zero then sets entry[0].slot_flags=1. The orig's per-entry
 * slot_index priming is overwritten by build_results_table() (line ~3674)
 * before any reader observes the table, so the zero-instead-of-index init
 * is byte-equivalent for all observable port state. See header L5 audit
 * block (line ~107) for full rationale.
 * ======================================================================== */

static void reset_results_table(void) {
    memset(s_results, 0, sizeof(s_results));
    s_results[0].slot_flags = 1;  /* mark entry 0 as active */
}

/* ========================================================================
 * [REPLAY RESULTS PRESERVE 2026-06-27] Snapshot / restore the full
 * race-results display state across a View Replay.
 *
 * capture: called at the top of init_race_session when a replay is starting,
 *   while the real race's results are still live (before the per-race resets
 *   wipe them).
 * restore: called from the race FSM when a replay ends, so whichever screen
 *   shows the results (SP race results, MP post-race / cup standings) reads the
 *   genuine race outcome rather than the replay playback's partial result.
 *
 * The captured set covers everything the results/standings accessors read:
 *   s_results[]            -> get_result_primary/secondary/top/finish_position
 *   s_metrics[]            -> slot_is_finished (post_finish_metric_base) +
 *                             primary/secondary/avg/top fallbacks
 *   s_slot_state[]         -> get_slot_companion_2 (eliminated-mid-cup)
 *   s_race_order[]         -> get_race_order (finishing order)
 *   s_slot_finish_place[]  -> slot_finish_place (per-viewport indicator)
 *   s_arrest_time[]        -> cop-chase arrest times
 *   s_finish_position_display -> centered victory digit
 * ======================================================================== */
static void capture_replay_results_snapshot(void) {
    memcpy(s_saved_results,           s_results,           sizeof(s_results));
    memcpy(s_saved_metrics,           s_metrics,           sizeof(s_metrics));
    memcpy(s_saved_slot_state,        s_slot_state,        sizeof(s_slot_state));
    memcpy(s_saved_race_order,        s_race_order,        sizeof(s_race_order));
    memcpy(s_saved_slot_finish_place, s_slot_finish_place, sizeof(s_slot_finish_place));
    memcpy(s_saved_arrest_time,       s_arrest_time,       sizeof(s_arrest_time));
    memcpy(s_saved_wanted_rams,       s_wanted_rams,       sizeof(s_wanted_rams));
    memcpy(s_saved_chase_outcome,     s_chase_outcome,     sizeof(s_chase_outcome));
    s_saved_finish_position_display = s_finish_position_display;
    /* [REPLAY RESULTS STATS 2026-07-27] g_race_metrics[] + the live actor summary
     * fields the results accessors fall back to (see td5_game_get_result_avg_speed,
     * _highest_position, _top_speed, _wanted_kills). */
    memcpy(s_saved_race_metrics, g_race_metrics, sizeof(s_saved_race_metrics));
    {
        int si;
        for (si = 0; si < TD5_MAX_RACER_SLOTS; si++) {
            TD5_Actor *a = td5_game_get_actor(si);
            if (a) {
                s_saved_peak_speed[si]       = a->peak_speed;
                s_saved_avg_speed_metric[si] = a->average_speed_metric;
                s_saved_grip_reduction[si]   = a->grip_reduction;
                s_saved_special_enc[si]      = a->special_encounter_state;
                s_saved_actor_meta_valid[si] = 1;
            } else {
                s_saved_actor_meta_valid[si] = 0;
            }
        }
    }
    s_replay_results_saved = 1;
    TD5_LOG_I(LOG_TAG, "Replay start: captured real race results "
              "(slot0 finished=%d primary=%d, order0=%d)",
              td5_game_slot_is_finished(0), (int)td5_game_get_result_primary(0),
              (int)s_race_order[0]);
}

static void restore_replay_results_snapshot(void) {
    if (!s_replay_results_saved) return;
    memcpy(s_results,           s_saved_results,           sizeof(s_results));
    memcpy(s_metrics,           s_saved_metrics,           sizeof(s_metrics));
    memcpy(s_slot_state,        s_saved_slot_state,        sizeof(s_slot_state));
    memcpy(s_race_order,        s_saved_race_order,        sizeof(s_race_order));
    memcpy(s_slot_finish_place, s_saved_slot_finish_place, sizeof(s_slot_finish_place));
    memcpy(s_arrest_time,       s_saved_arrest_time,       sizeof(s_arrest_time));
    memcpy(s_wanted_rams,       s_saved_wanted_rams,       sizeof(s_wanted_rams));
    memcpy(s_chase_outcome,     s_saved_chase_outcome,     sizeof(s_chase_outcome));
    s_finish_position_display = s_saved_finish_position_display;
    /* [REPLAY RESULTS STATS 2026-07-27] Restore g_race_metrics[] + the live actor
     * summary fields so the COLLISIONS/AIR TIME/AVG SPEED/HIGHEST POSITION columns
     * (and the top-speed/arrests fallbacks) show the real race, not the replay. */
    memcpy(g_race_metrics, s_saved_race_metrics, sizeof(g_race_metrics));
    {
        int si;
        for (si = 0; si < TD5_MAX_RACER_SLOTS; si++) {
            TD5_Actor *a;
            if (!s_saved_actor_meta_valid[si]) continue;
            a = td5_game_get_actor(si);
            if (a) {
                a->peak_speed              = s_saved_peak_speed[si];
                a->average_speed_metric    = s_saved_avg_speed_metric[si];
                a->grip_reduction          = s_saved_grip_reduction[si];
                a->special_encounter_state = s_saved_special_enc[si];
            }
        }
    }
    s_replay_results_saved = 0;
    TD5_LOG_I(LOG_TAG, "Replay end: restored real race results "
              "(slot0 finished=%d primary=%d, order0=%d)",
              td5_game_slot_is_finished(0), (int)td5_game_get_result_primary(0),
              (int)s_race_order[0]);
}

/* Number of actual race participants = the contiguous prefix of racer slots
 * that are NOT disabled (state != 3).
 *
 * [FIX 2026-06-05 finish-position-15-16] The original ranks only its fixed
 * racer field — UpdateRaceOrder @0x0042F5B0 writes the position byte (+0x831b)
 * for the first 6 entries only [CONFIRMED @0x0042F6C0 CMP EAX,0x6] and gates
 * the sort on the participation flag +0x82c0==0 [CONFIRMED @0x0042F5D9]. The
 * port grew to 16 racer slots (N-way split) but kept the sort/rank loops at
 * TD5_MAX_RACER_SLOTS, so inactive decoration slots (a 2-car Quick Race leaves
 * slots 2..5 spawned-but-disabled, and 6..15 never spawn) got display_position
 * 0..15 too. Worse, build_results_table synthesizes a finish time ONLY for
 * active slots (td5_game.c:5380), so the disabled slots keep primary_metric==0
 * and sort_results_by_time_asc floats them to the FRONT of the SHARED
 * s_race_order; update_race_order's post-finish `continue` skips then freeze
 * that order into display_position, pushing the player to index 14 -> "15".
 *
 * The port's analogue of the original participation gate is s_slot_state.state
 * != 3 (every mode parks its dropped/decoration slots there: Quick Race
 * dropped opponents 1500-1502, cop-chase 1547-1552, drag 1521-1525, time-trial
 * 1448-1451). Those disabled slots are always the TAIL, so the active racers
 * occupy s_race_order[0 .. count). Bounding all sorts + position writes to this
 * count ranks only real participants (rank 0..N-1) and never lets an inactive
 * slot receive a standings position. */
static int active_racer_count(void) {
    int base = g_traffic_slot_base;            /* racer/traffic boundary */
    if (base < 1) base = 1;
    if (base > TD5_MAX_RACER_SLOTS) base = TD5_MAX_RACER_SLOTS;
    int n = 0;
    for (int i = 0; i < base; i++) {
        if (s_slot_state[i].state != 3) n++;   /* 3 == disabled/decoration */
    }
    if (n < 1) n = 1;                           /* slot 0 always participates */
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    return n;
}

/* [DRAG DYNAMIC FIELD 2026-06-27] How many cars — and therefore how many track
 * lanes — a dynamic drag race uses. Scales with the configured field
 * (humans + AI opponents), clamped to [2, max]. This is the SINGLE source of
 * truth: the track lane-widener (td5_track_drag_apply_geometry) and the drag
 * slot/decoration + spawn logic all read THIS, so the road width and the number
 * of racers can never disagree. NFS-Underground-style: a lane per car.
 * Knobs:
 *   TD5RE_DRAG_DYNAMIC=0   disable widening -> faithful 2-car drag
 *   TD5RE_DRAG_LANES=N     force the field to exactly N (clamped [2,8])
 *   TD5RE_DRAG_LANE_MAX=N  cap the auto field (default 8) */
int td5_game_drag_field_size(void)
{
    const char *dyn = getenv("TD5RE_DRAG_DYNAMIC");
    if (dyn && dyn[0] == '0')
        return 2;                          /* faithful 2-car field */

    int maxlanes = td5_env_int("TD5RE_DRAG_LANE_MAX", 8, 2, 8);  /* ceiling: int8 sub_lane + int16 vtx headroom */

    int n;
    const char *force = getenv("TD5RE_DRAG_LANES");
    if (force && force[0])
        n = atoi(force);                   /* dev override first */
    else if (td5_game_drag_mp_active())
        /* MP DRAG: one lane per human player PLUS the EXTRA LANES option. Over
         * the net every player is a separate machine folded into
         * num_ai_opponents (num_human_players is forced to 1), so the human
         * count is num_human_players + num_ai_opponents on every peer.
         * [MP DRAG OPPONENTS 2026-09-29] On LOCAL split-screen the same word
         * really is the AI rival count, so it adds lanes there too — which makes
         * both cases the same sum. */
        n = g_td5.num_human_players + g_td5.num_ai_opponents
            + g_td5.mp_mode_config.drag_extra_lanes;
    else
        n = g_td5.num_human_players + g_td5.num_ai_opponents;

    if (n < 2) n = 2;                      /* always at least you + 1 rival */
    if (n > maxlanes) n = maxlanes;
    return n;
}

/* [DRAG RACE MP 2026-06-30] How many drag cars actually RACE — decoupled from how
 * many LANES the road is widened to (td5_game_drag_field_size). SP drag = one car
 * per lane (player + AI). MP drag has NO AI opponents — only the human players race
 * and the EXTRA LANES are empty extra road — so the active car count is the human
 * count, NOT the (wider) lane count. Using the lane count here is exactly what put
 * CPU cars in the extra lanes. */
int td5_game_drag_active_racers(void)
{
    int n;
    if (td5_game_drag_mp_active())
        /* Humans + AI rivals; the EXTRA LANES stay empty road. Over the net the
         * other players are folded into num_ai_opponents (num_human_players==1)
         * and net drag has no AI, so the same sum is the true racer count on
         * every peer. [MP DRAG OPPONENTS 2026-09-29] On LOCAL split-screen
         * num_ai_opponents is the AI rival count from the AI OPPONENTS row, so
         * those cars race — previously this returned humans only, which is what
         * left the row's CPU cars off the line. */
        n = g_td5.num_human_players + g_td5.num_ai_opponents;
    else
        n = td5_game_drag_field_size();    /* SP: a car (player/AI) per lane */
    if (n < 1) n = 1;
    if (n > TD5_MAX_RACER_SLOTS) n = TD5_MAX_RACER_SLOTS;
    return n;
}

/* [DRAG LENGTH 2026-06-29] The chosen drag LENGTH level: 0=SHORT 1=MEDIUM
 * 2=LONG 3=EPIC. From the menu option (g_td5.ini.drag_length); env
 * TD5RE_DRAG_LENGTH_LEVEL overrides for testing. */
static int drag_length_level(void)
{
    const char *e = getenv("TD5RE_DRAG_LENGTH_LEVEL");
    int v;
    if (e && e[0])
        v = atoi(e);                                     /* dev override first */
    else if (td5_game_drag_mp_active())
        v = g_td5.mp_mode_config.drag_length;            /* MP DISTANCE option */
    else
        v = g_td5.ini.drag_length;                       /* SP menu / INI      */
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    return v;
}

/* [DRAG HS 2026-09-12] Public accessor for the chosen drag LENGTH level (0=SHORT
 * 1=MEDIUM 2=LONG 3=EPIC). Used by the SP post-race high-score flow to key the
 * drag record table by length. */
int td5_game_drag_length_level(void)
{
    return drag_length_level();
}

/* [DRAG DISTANCE 2x 2026-06-30] Clean straight spans to INSERT mid-strip so the
 * drivable strip physically extends beyond its ~300-span data. SHORT is unchanged;
 * MEDIUM/LONG/EPIC are 100% LONGER than their original race distance, which overruns
 * the strip, so we insert clean straight spans at ins (~150, mid racing-straight)
 * to reach the doubled finish. The inserted road is painted by the procedural strip
 * ribbon and enclosed by the stadium tiling (td5_render.c); the route/boundary shift
 * to follow (td5_track.c). The finish lands at ins+extra-4 == start + doubled_dist. */
int td5_game_drag_length_repeats(void)
{
    int ring  = g_td5.track_span_ring_length;
    int start = 115;                         /* drag spawn span (see spawn override) */
    int avail, ins, base_dist, want_dist, extra;
    if (ring < 16) ring = 300;
    avail = ring - start;
    if (avail < 8) avail = 8;
    ins = 150;                               /* MUST match td5_track_drag_apply_length */
    if (ins >= ring - 8) ins = ring / 3;
    if (ins < 8)         ins = 8;
    switch (drag_length_level()) {
        case 1: base_dist = (avail * 48) / 100;  break;    /* MEDIUM */
        case 2: base_dist = (avail * 85) / 100;  break;    /* LONG */
        case 3: base_dist = (ring - 22) - start; break;    /* EPIC */
        default: return 0;                                  /* SHORT — unchanged */
    }
    want_dist = base_dist * 2;                              /* 100% longer */
    extra = want_dist - (ins - start - 4);                 /* finish = ins+extra-4 = start+want_dist */
    if (extra < 4) return 0;
    extra = (extra / 4) * 4;                                /* whole 4-span blocks */
    return extra;
}

/* The finish-line span for the chosen LENGTH option. With NO insertion (SHORT, or if
 * the insertion bailed) it returns the ORIGINAL preset finish; MEDIUM/LONG/EPIC
 * normally finish on the inserted road (td5_track_drag_finish_span, doubled). These
 * are the un-doubled fallbacks. base_ring = the strip ring length; caller clamps to
 * ring-2. */
int td5_game_drag_length_finish_span(int start, int base_ring)
{
    int avail = base_ring - start;                  /* drivable straight ahead of spawn */
    if (avail < 8) avail = 8;
    switch (drag_length_level()) {
        case 0:  return start + (avail * 30) / 100;          /* SHORT  ~170 */
        case 1:  return start + (avail * 48) / 100;          /* MEDIUM (fallback) */
        case 2:  return start + (avail * 85) / 100;          /* LONG   (fallback) */
        case 3:  return base_ring - 22;                      /* EPIC   (fallback) */
        default: return start + (avail * 48) / 100;
    }
}

/* ========================================================================
 * Sort results by primary metric ascending (fastest wins)
 * Bubble sort on s_race_order, matching SortRaceResultsByPrimaryMetricAsc
 * (0x40AAD0). Used for game types 2-5 (Era, Challenge, Pitbull, Masters).
 * ======================================================================== */

static void sort_results_by_time_asc(void) {
    /* Rank only the active racers (s_race_order[0..n) — see active_racer_count).
     * Disabled slots have primary_metric==0 and would otherwise float to the
     * front of the shared order table. */
    int n = active_racer_count();
    int swapped;
    do {
        swapped = 0;
        for (int i = 0; i < n - 1; i++) {
            int a = s_race_order[i];
            int b = s_race_order[i + 1];
            /* Compare: primary_metric * 100 / 30 ascending (lower = better) */
            int32_t val_a = s_results[a].primary_metric * 100 / 30;
            int32_t val_b = s_results[b].primary_metric * 100 / 30;
            if (val_a > val_b) {
                s_race_order[i]     = (uint8_t)b;
                s_race_order[i + 1] = (uint8_t)a;
                swapped = 1;
            }
        }
    } while (swapped);

    /* Write final positions (active racers only) */
    for (int i = 0; i < n; i++) {
        s_results[s_race_order[i]].final_position = (int16_t)i;
    }
}

/* ========================================================================
 * Sort results by secondary metric descending (most points wins)
 * Bubble sort matching SortRaceResultsBySecondaryMetricDesc (0x40AB80).
 * Used for game types 1, 6 (Championship, Ultimate).
 * ======================================================================== */

static void sort_results_by_score_desc(void) {
    /* Rank only the active racers (see active_racer_count). */
    int n = active_racer_count();
    int swapped;
    do {
        swapped = 0;
        for (int i = 0; i < n - 1; i++) {
            int a = s_race_order[i];
            int b = s_race_order[i + 1];
            if (s_results[a].secondary_metric < s_results[b].secondary_metric) {
                s_race_order[i]     = (uint8_t)b;
                s_race_order[i + 1] = (uint8_t)a;
                swapped = 1;
            }
        }
    } while (swapped);

    /* Write final positions (active racers only) */
    for (int i = 0; i < n; i++) {
        s_results[s_race_order[i]].final_position = (int16_t)i;
    }
}

/* ========================================================================
 * Update race order (0x42F5B0)
 *
 * Bubble sort s_race_order by normalized span position (forward progress).
 * Called every sim tick inside RunRaceFrame.
 * ======================================================================== */

/* ========================================================================
 * [round Z ZE item 1] Per-car update order (UpdateRaceActors 0x00436A70)
 *
 * The original, for one sim tick [RunRaceFrame 0x0042B580 sim loop]:
 *   UpdatePlayerVehicleControlState (human slots)            0x0042B7AD
 *   UpdateRaceActors                                         0x0042B7C7
 *     ComputeAIRubberBandThrottle                            0x00436A70 head
 *     route chain for EVERY actor 0..count-1 (selector, forward component,
 *       span progress, RenderTrackSegmentNearActor, UpdateActorTrackBounds,
 *       ClassifyTrackOffsetClamp, surface/contact zeroing, boundary writes)
 *     racers 0..min(6,count)-1, per slot:
 *       state 0: UpdateActorTrackBehavior (AI)               0x00436F0F
 *       state 2: brake cluster
 *       state != 3: UpdateVehicleActor                       0x00436F23
 *         = dynamics, IntegrateVehiclePoseAndContacts 0x00405E80 (which calls
 *           UpdateActorTrackPosition 0x004440F0), then the three wall-contact
 *           passes with UpdateVehiclePoseFromPhysicsState 0x004063A0
 *     traffic 6..count-1, per slot: UpdateTrafficRoutePlan + UpdateTrafficActorMotion
 *       (slot 9 encounter: UpdateActorTrackBehavior + UpdateVehicleActor)
 *     UpdateSpecialTrafficEncounter
 *   ResolveVehicleContacts (V2V, once)                       0x0042BA0C
 *   UpdateTireTrackPool, UpdateRaceOrder, chase camera, particles, ...
 * So car i+1's AI sees car i AFTER its dynamics, track position and wall contacts
 * of this tick, but BEFORE this tick's V2V.
 *
 * Port hooks between the two phases and where each sits here:
 *   td5_ai_tick head (rubber band, dynamic traffic spawn, progress watch) +
 *     route chain                              -> td5_ai_tick_begin, before the loop
 *   td5_physics_tick head (prev-pos snapshot, MP/hard catch-up, slipstream)
 *                                              -> td5_physics_tick_begin, before the loop
 *                                                 (all pure reads of state the loop has
 *                                                 not touched yet); the prev-pos snapshot
 *                                                 is retaken per slot right before it
 *                                                 integrates (a traffic recycle in its
 *                                                 own AI moves it first, as before)
 *   human race-end brake                       -> per slot, between its AI and physics
 *   special encounter + police + orphan sweep  -> td5_ai_tick_end, after the traffic
 *                                                 loop (UpdateSpecialTrafficEncounter's
 *                                                 place); a car they move gets its
 *                                                 prev-pos shifted by the same delta
 *   FF signals, V2V, ghost window, stuck recovery, AI wedge, battle anti-reverse
 *                                              -> td5_physics_tick_end, after everything
 *   metrics, ghost replay, roam                -> unchanged (outside / split order)
 * paused_split = 1: the middle countdown ticks (engine step + traffic step only, no
 * snapshot, no V2V, exactly as the split path runs them).
 * ======================================================================== */
/* [round Z ZE item 2] Port mirror of 0x004AAF6C. Ghidra names it g_selectedGameType, but it is
 * written 1 only by ConfigureGameTypeFlags case 7 [0x00410E6C] (frontend type 7 = DRAG RACE in the
 * original: RaceTypeCategoryMenuStateMachine 0x004168B0, button 4 -> 7, button 3 (Time Trials) -> 9)
 * and by InitializeRaceSession when the schedule index is < 0 [0x0042AD79], the drag strip
 * (level030); it is cleared for every other type [0x00410CC0] and by the menus [0x004154DC,
 * 0x004168F9, 0x0041AE88], and restored from a cup save [0x004113A6]. The port's drag sets
 * drag_race_enabled; time_trial_enabled is td5_save.c's copy of the saved byte. */
static int two_car_flag(void)
{
    return g_td5.drag_race_enabled || g_td5.time_trial_enabled;
}

static int finish_time_1000_on(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_FINISH_TIME_1000");
        TD5_LOG_I(LOG_TAG, "finish time: TD5RE_FINISH_TIME_1000=%d (drag: exe's 1/30000 s value + "
                  "2-car end and tie-break [0x0040A13B 0x0040A1AB 0x0042F62D])", s);
    }
    return s;
}

int32_t td5_game_get_finish_time_1000(int slot)
{
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    return s_metrics[slot].finish_time_1000;
}

static int actor_order_faithful(void)
{
    static int s = -1;
    if (s < 0) {
        s = td5_env_flag_on("TD5RE_ACTOR_ORDER_FAITHFUL");
        TD5_LOG_I(LOG_TAG, "actor order: TD5RE_ACTOR_ORDER_FAITHFUL=%d (%s)", s,
                  s ? "per car: AI(i) then physics(i), V2V after [0x00436A70]"
                    : "all AI, then all physics (old port order)");
    }
    return s;
}

/* [round I IA item 8] read-only: the per-car update order the races run (the ze1-order selftest rows judge it) */
int td5_game_actor_order_faithful(void) { return actor_order_faithful(); }

/* [S26 2026-06-05 / MP per-viewport finish 2026-06-13] Race-end auto-brake for one HUMAN
 * slot: once the finish line triggers the end transition, or that player finishes, the
 * car brakes itself to a stop. Runs after that slot's AI (a finished slot that gets
 * AI-coasted is overridden) and before its physics (the brake integrates this tick). */
static void race_end_brake_slot(int fb)
{
    int hp = g_td5.num_human_players;
    if (hp < 1) hp = 1;
    if (hp > TD5_MAX_RACER_SLOTS) hp = TD5_MAX_RACER_SLOTS;
    if (fb < 0 || fb >= hp) return;
    /* [DEMO FIX #3] An AI-driven slot 0 keeps driving and is never force-braked:
     * player_is_ai (debug) OR the attract demo. Mirrors the original, where
     * slot[0].state = 1-(demo|benchmark) makes the demo car AI. */
    if (fb == 0 && (g_td5.ini.player_is_ai || s_demo_mode)) return;  /* attract slot keeps driving */
    if (fb > 0 && g_td5.ini.others_ai)     return;  /* AI-driven co-op slots */
    if (g_td5.race_end_fade_state == 0 &&
        s_slot_state[fb].companion_1 == 0) return;  /* still racing */
    TD5_Actor *fa = td5_game_get_actor(fb);
    if (!fa) return;
    fa->steering_command       = 0;   /* steering centred */
    fa->encounter_steering_cmd = 0;   /* throttle off */
    fa->brake_flag             = 1;   /* brake on (byte boolean) */
    fa->handbrake_flag         = 0;   /* handbrake off */
}

static void actor_tick_interleaved(int paused_split, int race_end_brake)
{
    td5_ai_tick_begin();
    int ptotal = paused_split ? td5_game_get_total_actor_count() : td5_physics_tick_begin();
    if (ptotal > TD5_MAX_TOTAL_ACTORS) ptotal = TD5_MAX_TOTAL_ACTORS;
    int n = ptotal;
    int racers = td5_ai_tick_racer_count();
    int tend   = td5_ai_tick_traffic_end();
    if (racers > n) n = racers;
    if (tend > n)   n = tend;
    if (n > TD5_MAX_TOTAL_ACTORS) n = TD5_MAX_TOTAL_ACTORS;

    for (int slot = 0; slot < n; slot++) {
        td5_ai_tick_slot(slot);
        if (race_end_brake) race_end_brake_slot(slot);
        if (slot < ptotal) {
            if (paused_split) {
                td5_physics_paused_slot(slot);
            } else {
                td5_physics_snapshot_prev_world_pos_slot(slot);
                td5_physics_tick_slot(slot);
            }
        }
    }

    /* The tail hooks (encounter, police) may place cars: keep a placement out of the
     * render lerp, as it was when they ran before the snapshot. */
    TD5_Vec3_Fixed before[TD5_MAX_TOTAL_ACTORS];
    int nb = (!paused_split && ptotal > 0) ? ptotal : 0;
    for (int slot = 0; slot < nb; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        if (a) before[slot] = a->world_pos;
    }
    td5_ai_tick_end();
    for (int slot = 0; slot < nb; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        if (!a) continue;
        if (a->world_pos.x != before[slot].x || a->world_pos.y != before[slot].y ||
            a->world_pos.z != before[slot].z)
            td5_physics_shift_prev_world_pos(slot, a->world_pos.x - before[slot].x,
                                             a->world_pos.y - before[slot].y,
                                             a->world_pos.z - before[slot].z);
    }
    if (!paused_split && ptotal > 0) td5_physics_tick_end();
}

static void update_race_order(void) {
    /* UpdateRaceOrder @ 0x0042F5B0 — original sorts g_raceOrderTable[6]
     * by actor+0x86 (track_span_high_water) DESCENDING, not by +0x82.
     * Rank ONLY active racers: the original's rank loop bound was the fixed
     * 6-racer field [CONFIRMED @0x0042F6C0]; the port's faithful analogue is
     * active_racer_count() (disabled slots are state==3 in the tail). Bounding
     * here keeps inactive decoration slots out of the standings — the cause of
     * the "15/16" finish display in a 2-car race. */
    int n = active_racer_count();
    int swapped;
    do {
        swapped = 0;
        for (int i = 0; i < n - 1; i++) {
            int a = s_race_order[i];
            int b = s_race_order[i + 1];

            /* [round G GB item 1] a dropped player who is not back (DNF) ranks
             * behind every other racer, finished or not */
            if (s_net_ai_slots) {
                int da = net_slot_dnf(a), db = net_slot_dnf(b);
                if (da != db) {
                    if (da) {
                        s_race_order[i]     = (uint8_t)b;
                        s_race_order[i + 1] = (uint8_t)a;
                        swapped = 1;
                    }
                    continue;
                }
            }
            /* Skip already-finished actors in span comparison */
            if (s_metrics[a].post_finish_metric_base != 0) continue;
            if (s_metrics[b].post_finish_metric_base != 0) continue;

            TD5_Actor *actor_a = td5_game_get_actor(a);
            TD5_Actor *actor_b = td5_game_get_actor(b);
            /* Disabled slots (state 3 — SoloRace / solo-synth opponents) sort to
             * the BACK so they never outrank an active racer in the standings. */
            int32_t span_a = (s_slot_state[a].state == 3) ? INT32_MIN
                             : (actor_a ? (int32_t)actor_a->track_span_high_water : 0);
            int32_t span_b = (s_slot_state[b].state == 3) ? INT32_MIN
                             : (actor_b ? (int32_t)actor_b->track_span_high_water : 0);

            /* Decide whether b ranks ahead of a (swap so the further-along car
             * gets the lower index / better position). */
            int swap_ab;
            if (g_td5.track_type == TD5_TRACK_CIRCUIT) {
                /* [BUG fix 2026-06-24 — "finished 2nd despite winning" on circuits]
                 * track_span_high_water (actor+0x86) is an int16_t cumulative span
                 * counter. The original UpdateRaceOrder @0x0042F5B0 sorts DESC by a
                 * lap-aware cumulative value [CONFIRMED @0x0042F5E3/0x00443FB0], but
                 * on a multi-lap circuit the port's int16 high-water can lose its
                 * cross-lap monotonicity (sign-wrap past 32767, or under-counted
                 * span crosses), letting an AI on the SAME or a LOWER lap outrank the
                 * leader — the player crossed the line first yet was written
                 * race_position 1 ("2nd"). Rank by the INDEPENDENT lap counter
                 * (checkpoint_index, advanced by the finish-line detector, NOT the
                 * walker accumulator) FIRST, then by high-water within a lap (where a
                 * single lap can never overflow int16). For non-overflowing fields
                 * this is IDENTICAL to the old high-water-only order — high-water is
                 * monotonic with lap — so working races are unchanged. */
                int32_t lap_a = (s_slot_state[a].state == 3) ? INT32_MIN
                                : (int32_t)s_metrics[a].checkpoint_index;
                int32_t lap_b = (s_slot_state[b].state == 3) ? INT32_MIN
                                : (int32_t)s_metrics[b].checkpoint_index;
                if (lap_a != lap_b) {
                    swap_ab = (lap_a < lap_b);
                    static int s_lap_rank_logged = 0;
                    if (!s_lap_rank_logged) {
                        s_lap_rank_logged = 1;
                        TD5_LOG_I(LOG_TAG,
                                  "update_race_order: circuit lap-aware rank active "
                                  "(slot %d lap=%d hw=%d vs slot %d lap=%d hw=%d)",
                                  a, (int)lap_a, (int)span_a,
                                  b, (int)lap_b, (int)span_b);
                    }
                } else {
                    swap_ab = (span_a < span_b);   /* same lap: within-lap progress */
                }
            } else {
                /* P2P: higher span_high = further ahead = better (lower index). */
                swap_ab = (span_a < span_b);
            }

            if (swap_ab) {
                s_race_order[i]     = (uint8_t)b;
                s_race_order[i + 1] = (uint8_t)a;
                swapped = 1;
            }
        }
    } while (swapped);

    /* Write display positions (active racers only — rank 0..n-1) */
    for (int i = 0; i < n; i++) {
        s_metrics[s_race_order[i]].display_position = (int16_t)i;
    }

    /* Time trial tiebreaker: if both slots 0 and 1 finished, compare by
     * finish_time * 256 - post_finish_metric for ms-level precision */
    /* [round Z ZE item 2] the exe gates this on 0x004AAF6C [CONFIRMED @ 0x0042F62D], the drag
     * flag; the port's drag sets drag_race_enabled, and its field may be wider than the
     * original's 2 cars, so the 2-car tie-break runs for a 2-car drag field only. */
    if ((g_td5.time_trial_enabled ||
         (finish_time_1000_on() && two_car_flag() && active_racer_count() == 2)) &&
        s_metrics[0].post_finish_metric_base != 0 &&
        s_metrics[1].post_finish_metric_base != 0) {
        int32_t t0 = s_metrics[0].post_finish_metric_base;
        int32_t t1 = s_metrics[1].post_finish_metric_base;
        int slot0_first = (t0 <= t1);
        if (td5_ai_track_sub_progress_enabled()) {
            /* [round Y YA item 2] UpdateRaceOrder @ 0x0042F639-0x0042F666:
             *   key = (finish_time << 8) - (int16)finish_time_subtick, compared
             *   UNSIGNED, JAE -> slot 1 first: slot 0 wins only on a strictly
             *   smaller key (a dead heat goes to slot 1). */
            TD5_Actor *f0 = td5_game_get_actor(0), *f1 = td5_game_get_actor(1);
            if (f0 && f1) {
                uint32_t k0 = ((uint32_t)t0 << 8) - (uint32_t)(int32_t)f0->finish_time_subtick;
                uint32_t k1 = ((uint32_t)t1 << 8) - (uint32_t)(int32_t)f1->finish_time_subtick;
                slot0_first = (k0 < k1);
                TD5_LOG_I(LOG_TAG, "finish_tiebreak: t0=%d sub0=%d k0=%u | t1=%d sub1=%d k1=%u -> slot %d first",
                          (int)t0, (int)f0->finish_time_subtick, (unsigned)k0, (int)t1,
                          (int)f1->finish_time_subtick, (unsigned)k1, slot0_first ? 0 : 1);
            }
        }
        if (slot0_first) {
            s_metrics[0].display_position = 0;
            s_metrics[1].display_position = 1;
        } else {
            s_metrics[0].display_position = 1;
            s_metrics[1].display_position = 0;
        }
    }

    for (int i = 0; i < n; i++) {
        TD5_Actor *actor = td5_game_get_actor(i);
        if (!actor) {
            continue;
        }
        actor->prev_race_position = actor->race_position;
        actor->race_position = (uint8_t)s_metrics[i].display_position;
    }
}

/* ========================================================================
 * [END RACE NOW 2026-06-30] Pause-menu force-finish
 *
 * Ends the race immediately, classifying every still-racing car by its CURRENT
 * track-progress rank (no DNFs). For split-screen / MP situations where one
 * player is stuck and can never reach the finish, blocking the
 * all-humans-finished completion latch in check_race_completion().
 *
 * It reuses the normal finish path rather than inventing a new results route:
 *   1. Pre-seed each unfinished active car's synthesized finish metric
 *      (post_finish_metric_base) from its live display_position — the HUD
 *      position rank update_race_order() writes by track progress every tick.
 *      build_results_table() only synthesizes a time when this is 0 and the
 *      results sort (sort_results_by_time_asc) ranks by primary_metric, which
 *      derives from this field; so seeding it by progress makes the results
 *      reproduce the current on-track order regardless of game type. The seed is
 *      offset past the largest REAL finish metric so cars that already crossed
 *      the line keep their true times and stay ahead. Setting it non-zero also
 *      makes update_race_order() freeze their order from here on (it skips
 *      already-"finished" actors), so a resumed tick can't reshuffle them.
 *   2. Latch the post-finish cooldown exactly as the all-finished /
 *      cop-chase-resolved paths do, so check_race_completion() builds results +
 *      awards cup points and the FSM fades to the results screen next tick.
 *
 * Port-only feature — the original had no force-finish. The net-synced trigger
 * (RACE_FORCE_FINISH 0x1A) is sent by the pause dispatch so every machine ends
 * together; each machine seeds from its own last-synced lockstep state. If the
 * 0x1A arrives a round or two apart the standings can differ by a hair on close
 * calls — acceptable for an "abort the race" action, and the same fire-and-handle
 * shape the shipped RACE_LEFT (0x17) / RACE_RESTART (0x19) paths already use.
 * ======================================================================== */
static void td5_game_force_finish_race(void)
{
    int i;

    if (s_post_finish_cooldown != 0) return;   /* race already ending — ignore re-trigger */

    int32_t max_real = 0;
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state == 3) continue;                 /* disabled/decoration */
        if (s_metrics[i].post_finish_metric_base > max_real)
            max_real = s_metrics[i].post_finish_metric_base;
    }
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        if (s_slot_state[i].state == 3) continue;
        if (s_metrics[i].post_finish_metric_base == 0) {          /* hasn't crossed the line */
            /* Worse (larger) than any real finish time, ordered by live progress
             * rank so the still-racing cars rank by current track position. */
            s_metrics[i].post_finish_metric_base =
                max_real + 1 + (int32_t)s_metrics[i].display_position;
        }
    }

    s_post_finish_cooldown = 1;
    s_race_end_timer_start = td5_plat_time_ms();
    s_race_end_tick = g_td5.simulation_tick_counter + 1u;   /* [round Y YK] */
    TD5_LOG_I(LOG_TAG,
              "Force-finish (END RACE NOW): ending race; %d active car(s) ranked by current progress",
              active_racer_count());
}

/* [END RACE NOW 2026-06-30] Whether the force-finish confirmation prompt is up
 * (read by the HUD overlay to draw the YES/NO modal). */
int td5_game_pause_endrace_confirm_active(void)
{
    return s_pause_endrace_confirm;
}

/* [PAUSE CONFIRM 2026-07-02] Which pause-menu RESTART/QUIT/EXIT/LOBBY
 * confirmation (if any) is up: 0=none 1=RESTART RACE 2=QUIT TO MENU
 * 3=EXIT GAME 4=BACK TO LOBBY. Read by the HUD overlay to draw the matching
 * "ACTION?" YES/NO modal. */
int td5_game_pause_action_confirm(void)
{
    return s_pause_action_confirm;
}

/* [PAUSE CONFIRM 2026-07-02] Executes the pause-menu RESTART RACE / QUIT TO
 * MENU / EXIT GAME / BACK TO LOBBY action body. Called either immediately
 * (single-player, or MP without local split-screen — the original
 * unconfirmed behavior) or after the player answers YES to the "ACTION?"
 * prompt armed for local split-screen MP (num_human_players>1), where these
 * actions end the shared race for every pad on the screen.
 * which: 1=RESTART RACE 2=QUIT TO MENU 3=EXIT GAME 4=BACK TO LOBBY. */
static void td5_game_pause_execute_action(int which)
{
    if (which == 1) {
        /* RESTART RACE — re-run the SAME race (track/car/opponents/laps/
         * direction unchanged). Fade out, then the fade-complete handler
         * returns 3 and the FSM re-inits the race session. The dirty-volume
         * flush on menu-close (close-path) persists any SOUND slider change;
         * the race re-init re-plays the music.
         * [S31] Ignored in a net race unless we're the host: a one-sided
         * re-init can't be reconciled with the other machines' lockstep
         * state. */
        if (g_td5.network_active && td5_net_is_active()) {
            /* [S31] Net race: host-only and SYNCED. Broadcast RACE_RESTART
             * (0x19) so every machine runs the same fade + re-init; the
             * lockstep latch survives the restart (release_race_resources
             * keeps it while restart_pending) and InitRace re-seeds from the
             * archived DXPSTART config, so all machines rebuild the identical
             * race and resume the same exchange.
             * [MP RESTART RE-ROLL 2026-07-04] The archived rng_seed used to
             * ride along UNCHANGED, so every RNG-seeded pick (cop-chase cop,
             * wheel styles, traffic pattern) came out IDENTICAL on every
             * restart -- e.g. the same player was always drawn as the cop.
             * Local MP never had this problem because ITS restart path
             * reseeds from GetTickCount(); mirror that here by drawing a
             * fresh seed, adopting it locally (td5_net_update_race_seed), and
             * riding it in bytes 4-7 of this same broadcast so every client
             * adopts the identical new seed before its own re-init. */
            if (td5_net_is_host() && net_actions_reliable()) {
                /* [round F FA] in the lockstep: the host stamps RESTART + a new seed into a
                 * merged round, every machine restarts on that tick (net_apply_round_action) */
                s_pause_menu_active = 0;
                if (td5_net_request_race_action(TD5_NET_ACTION_RESTART)) s_net_action_wait = 1;
                TD5_LOG_I(LOG_TAG, "Pause menu: net RESTART (host) requested in the lockstep");
            } else if (td5_net_is_host()) {
                uint32_t new_seed = (uint32_t)td5_plat_time_ms() ^ ((uint32_t)rand() << 16);
                uint8_t rs_msg[8] = {0x19, 0, 0, 0, 0, 0, 0, 0};
                memcpy(rs_msg + 4, &new_seed, 4);
                td5_net_update_race_seed(new_seed);
                td5_net_send(TD5_DXPDATA, rs_msg, 8);
                s_pause_menu_active = 0;
                s_pause_restart_pending = 1;
                TD5_LOG_I(LOG_TAG, "Pause menu: net RESTART (host), new seed=0x%08X, fading out",
                          new_seed);
                td5_game_begin_fade_out(0);
            } else {
                TD5_LOG_I(LOG_TAG, "Pause menu: RESTART is host-only in net races");
            }
        } else {
            s_pause_menu_active = 0;
            s_pause_restart_pending = 1;
            TD5_LOG_I(LOG_TAG, "Pause menu: RESTART RACE selected, starting fade-out");
            td5_game_begin_fade_out(0);
        }
    } else if (which == 2 && net_actions_reliable()) {
        /* [round F FA] QUIT TO MENU in a net race: the others go back to the lobby on the
         * tick the request comes back in a merged round; this machine goes to the menu */
        s_pause_menu_active = 0;
        s_net_action_quit = 1;
        if (td5_net_request_race_action(TD5_NET_ACTION_LOBBY)) s_net_action_wait = 1;
        TD5_LOG_I(LOG_TAG, "Pause menu: QUIT TO MENU requested in the lockstep");
    } else if (which == 4 && net_actions_reliable()) {
        /* [round F FA] BACK TO LOBBY in a net race: in the lockstep, same tick everywhere */
        s_pause_menu_active = 0;
        s_net_action_quit = 0;
        if (td5_net_request_race_action(TD5_NET_ACTION_LOBBY)) s_net_action_wait = 1;
        TD5_LOG_I(LOG_TAG, "Pause menu: BACK TO LOBBY requested in the lockstep");
    } else if (which == 2) {
        /* QUIT TO MENU — leave the race, return to the frontend. */
        s_pause_menu_active = 0;
        s_pause_exit_pending = 1;
        /* PART A (user 2026-06-02): capture the player's CURRENT race position
         * so the centered finishing-position digit (td5_hud_draw_finish_position,
         * drawn during the fade whenever td5_game_get_victory_position() > 0)
         * shows "where I was before exiting". The finish path captures this at
         * completion (see check_race_completion), but the pause-Exit path began
         * the fade without it, so the digit was 0 and nothing drew. Mirror the
         * finish capture here. */
        {
            TD5_Actor *pl = td5_game_local_player_actor();
            s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
        }
        /* Flush any pending pause-slider volume change before the fade tears
         * down the race (close-path persist only runs on the continue path).
         * [PART B 2026-06-02] */
        if (s_pause_options_dirty) {
            g_td5.ini.sfx_volume   = td5_save_get_sfx_volume();
            g_td5.ini.music_volume = td5_save_get_music_volume();
            td5_ini_persist_options();
            s_pause_options_dirty = 0;
        }
        /* [S31] Tell the peers we are leaving the race so they end theirs too
         * (lockstep cannot continue without us) instead of stalling out their
         * input barrier. */
        if (g_td5.network_active && td5_net_is_active()) {
            uint8_t left_msg[8] = {0x17, 0, 0, 0, 0, 0, 0, 0};
            td5_net_send(TD5_DXPDATA, left_msg, 8);
        }
        TD5_LOG_I(LOG_TAG, "Pause menu: Quit-to-menu selected, starting fade-out (pos=%d)",
                  s_finish_position_display);
        /* Trigger fade-out; resources released when fade completes.
         * Original (0x43C317): calls BeginRaceFadeOutTransition(0). */
        td5_game_begin_fade_out(0);
    } else if (which == 3) {
        /* EXIT GAME — clean application shutdown (distinct from QUIT TO
         * MENU). Sets the same quit latch the frontend Quit button uses
         * (g_td5.quit_requested); the main loop tears the app down on its
         * next iteration. Persist any pending volume change first so it
         * survives the exit. */
        s_pause_menu_active = 0;
        if (s_pause_options_dirty) {
            g_td5.ini.sfx_volume   = td5_save_get_sfx_volume();
            g_td5.ini.music_volume = td5_save_get_music_volume();
            td5_ini_persist_options();
            s_pause_options_dirty = 0;
        }
        TD5_LOG_I(LOG_TAG, "Pause menu: EXIT GAME selected -> requesting clean shutdown");
        g_td5.quit_requested = 1;
    } else if (which == 4) {
        /* BACK TO LOBBY [S31] -- end the race and return to the lobby it
         * came from: network lobby (LAN/direct-IP) or local-MP lobby. Only
         * reachable in an MP session (row_lobby>=0 guard at the call site).
         * Net: tell the peers; lockstep cannot continue without us, so their
         * race ends through the same fade and they land back in the lobby
         * too (session stays alive). */
        s_pause_menu_active = 0;
        s_pause_lobby_pending = 1;
        {
            TD5_Actor *pl = td5_game_local_player_actor();
            s_finish_position_display = pl ? (int)pl->race_position + 1 : 1;
        }
        if (s_pause_options_dirty) {
            g_td5.ini.sfx_volume   = td5_save_get_sfx_volume();
            g_td5.ini.music_volume = td5_save_get_music_volume();
            td5_ini_persist_options();
            s_pause_options_dirty = 0;
        }
        if (g_td5.network_active && td5_net_is_active()) {
            uint8_t left_msg[8] = {0x17, 0, 0, 0, 0, 0, 0, 0};
            td5_net_send(TD5_DXPDATA, left_msg, 8);
        }
        TD5_LOG_I(LOG_TAG, "Pause menu: BACK TO LOBBY, starting fade-out");
        td5_game_begin_fade_out(0);
    }
}

/* ========================================================================
 * Race Flow
 * ======================================================================== */

int td5_game_check_race_completion(void) {
    return check_race_completion(td5_game_normalized_dt_to_accum(g_td5.normalized_frame_dt));
}

/* ========================================================================
 * BeginRaceFadeOutTransition (0x42CC20)
 *
 * Sets fade state and selects direction based on viewport layout.
 *   Single player: alternates horizontal/vertical (s_fade_direction_alternator)
 *   Horizontal split: always direction 0 (horizontal)
 *   Vertical split:   always direction 1 (vertical)
 *
 * [CONFIRMED @ 0x0042cc20 BeginRaceFadeOutTransition; L5 promotion sweep
 *  audit 2026-05-18] -- ARCH-DIVERGENCE, behaviour-equivalent.
 *
 * Orig structure (165 bytes):
 *   - Radial-pulse gate (param_1 == 1 && g_humanPlayerCount == 1 && actor
 *     field +0x383 == 0 && !network && game_type == 0 && !drag):
 *     calls ResetHudRadialPulseOverlay; sets g_raceEndRadialPulseEnabled=1.
 *   - Always sets g_raceEndFadeState = 1.
 *   - Direction dispatch on g_raceViewportLayoutMode:
 *       0 (single):   alternator ^= 1 with `& 0x80000001` sign repair
 *       1 (horiz):    direction = 0
 *       2 (vert):     direction = 1
 *
 * Port collapses the dual-axis dispatch into a single `param` axis. All
 * call sites in td5_game.c pass g_td5.split_screen_mode. The radial-pulse
 * gate is now WIRED (Tier 4 port 2026-05-24): td5_hud_reset_radial_pulse()
 * is invoked when single-player non-network non-drag matches orig's gate.
 * The render path was already live (td5_render.c:6202 + td5_hud.c:2514).
 * The alternator complex bit-twiddle is replaced with `^= 1` -- both
 * converge to alternating 0/1 across calls, byte-equivalent in
 * observable state. Port additionally zeroes s_fade_accumulator which
 * the orig does not -- orig relies on the accumulator already being at
 * its baseline; the port adds the explicit reset defensively. No
 * behaviour change in steady-state replay.
 * ======================================================================== */

void td5_game_begin_fade_out(int param) {
    g_td5.race_end_fade_state = 1;
    s_fade_accumulator = 0.0f;
    s_fade_ticks = 0;            /* [round Y YK] the fade in sim ticks */

    /* [#3 2026-06-20] Kill the race-start countdown the instant ANY exit fade
     * begins (quit / back-to-lobby / finish / restart all route through here).
     * g_cameraTransitionActive is only ever re-armed to 0xA000 by the next
     * race's reset_race_countdown(); it is NEVER cleared on exit, so if the
     * player leaves a race WHILE the 3/2/1 fly-in is still counting down (timer
     * still > 0), the digit kept rendering over the fade-out and bled into the
     * results / menu — the "old countdown when exiting a race" residual. Forcing
     * it to 0 here (HIDDEN, not armed) makes the countdown vanish immediately;
     * the RESTART path re-arms it cleanly when the same race re-inits. */
    g_cameraTransitionActive = 0;
    s_race_countdown_ticks   = 0;
    s_race_countdown_state   = 0;
    set_countdown_indicator_state(0);

    /* [CONFIRMED @ 0x0042cc30..0x0042cc73 BeginRaceFadeOutTransition; Tier 4
     * port 2026-05-24, REGR-FIX 2026-05-25] Radial-pulse gate. Orig checks:
     *   param_1 == 1 && g_humanPlayerCount == 1 && actor+0x383 == 0 &&
     *   !network && selectedGameType == 0 && !drag
     *
     * actor+0x383 is race_position (0 = 1st place). The orig pulse is the
     * VICTORY burst, fired only when the player finishes 1st in a normal
     * single-player single-race (no split-screen, no network, no drag, no
     * cop chase). Without this check the pulse fired on every single-player
     * race exit (including losing and pause-menu Exit), producing a
     * "star fade" that played simultaneously with the normal black wipe.
     *
     * Port mapping: split_screen_mode==0 covers the (param_1==1 &&
     * g_humanPlayerCount==1) orig gate -- both call sites in
     * td5_game_run_race_frame pass either 0 (pause-exit) or
     * g_td5.split_screen_mode. We additionally require slot-0 race_position
     * == 0 so the pulse only triggers on a 1st-place finish, matching
     * orig's actor+0x383 check. */
    /* [DRAG STAR 2026-09-12] An SP drag WIN now earns the victory star too, the
     * same 1st-place burst every other single-player mode gets (previously drag
     * was excluded outright, so a drag win had no celebration). Restricted to
     * single-player drag: MP/net drag (td5_game_drag_mp_active) has no single
     * local winner and keeps the plain fade. Runtime game_type stays 9 for drag
     * (unlike TT which coerces to SINGLE_RACE), so this is a dedicated arm. */
    int sp_single_race = (g_td5.game_type == TD5_GAMETYPE_SINGLE_RACE &&
                          !g_td5.drag_race_enabled);
    int sp_drag = (g_td5.drag_race_enabled && !td5_game_drag_mp_active());
    if (param == 0 &&
        !g_td5.network_active &&
        (sp_single_race || sp_drag)) {
        TD5_Actor *player = td5_game_get_actor(0);
        int rp = player ? (int)player->race_position : -1;
        /* Never fire the victory star during a cinematic (View Replay / attract
         * demo) race — the original suppresses all normal HUD elements there
         * (replay bitmask = 0x80000000 only). This also keeps the ESC-abort path
         * from triggering a star when the played-back car happens to lead. */
        /* BACK TO LOBBY is a quit, not a win — never fire the victory star on
         * it (the star sets s_race_end_radial_pulse_enabled, which SUPPRESSES
         * the normal full-screen fade). Excluding it here makes BACK TO LOBBY
         * play the same plain black wipe across ALL viewports as QUIT TO MENU.
         * [MP back-to-lobby transition 2026-06-13] */
        /* [FIX timeout-DNF 2026-06-23] A P2P checkpoint-timer expiry is a LOSS, not
         * a win, even if the player was still leading on track when time ran out
         * (race_position==0). The original suppresses the victory star here because
         * a timeout leaves race_position != 0 (the 0x0042CC20 gate has no dedicated
         * DNF flag — RE-confirmed). The port keeps the leader at race_position 0 on
         * timeout, so gate explicitly on the DNF marker the timeout path sets
         * (tick_pending_finish_timer: companion_2 = 2; a real finish sets it to 1). */
        int local_dnf = (s_slot_state[0].companion_2 == 2);
        /* [RESTART STAR FIX 2026-09-12] RESTART RACE from the pause menu also
         * routes through begin_fade_out(0). It is NOT a win — the same race is
         * about to re-init — so the victory star must be suppressed on it just
         * like QUIT (s_pause_exit_pending) and BACK TO LOBBY (s_pause_lobby_pending).
         * Without this, a solo mode where the player is always race_position 0
         * (Time Trial — solo_mode_synth, so no opponents) fired the star during
         * the restart fade instead of the normal race-start countdown animation.
         * The restart path sets s_pause_restart_pending before the fade. */
        int star_fired = (player && player->race_position == 0 && !local_dnf &&
                          !s_pause_exit_pending && !s_pause_lobby_pending &&
                          !s_pause_restart_pending &&
                          !td5_game_is_cinematic_race());
        /* DIAG (race-finish-transition /fix): make the star-gate decision observable. */
        TD5_LOG_I(LOG_TAG,
                  "STAR-GATE: param=%d net=%d gt=%d drag=%d race_position=%d pause_exit=%d restart=%d dnf=%d -> star=%s",
                  param, (int)g_td5.network_active, (int)g_td5.game_type,
                  (int)g_td5.drag_race_enabled, rp, (int)s_pause_exit_pending,
                  (int)s_pause_restart_pending, local_dnf, star_fired ? "FIRED" : "skipped");
        if (star_fired) {
            td5_hud_reset_radial_pulse();
            /* [CONFIRMED @ 0x0042cc74] orig sets g_raceEndRadialPulseEnabled=1
             * right after ResetHudRadialPulseOverlay -> suppresses the
             * directional fade for this race (star wipe ONLY). */
            s_race_end_radial_pulse_enabled = 1;
            /* Arm the victory hold so the star animation + finishing number get
             * TD5_VICTORY_HOLD_MS of screen time before the cut to results. */
            s_victory_hold_start = td5_plat_time_ms();
            s_victory_hold_ticks = 0;   /* [round Y YK] */
            TD5_LOG_I(LOG_TAG, "Victory hold armed: pos=%d hold=%ums",
                      s_finish_position_display, TD5_VICTORY_HOLD_MS);
        }
    } else {
        TD5_LOG_I(LOG_TAG,
                  "STAR-GATE: outer gate failed (param=%d net=%d gt=%d drag=%d) -> star skipped",
                  param, (int)g_td5.network_active, (int)g_td5.game_type,
                  (int)g_td5.drag_race_enabled);
    }

    switch (param) {
    case 0:  /* single player */
        g_td5.fade_direction = s_fade_direction_alternator;
        s_fade_direction_alternator ^= 1;  /* toggle for next race */
        break;
    case 1:  /* horizontal split */
        g_td5.fade_direction = 0;
        break;
    case 2:  /* vertical split */
        g_td5.fade_direction = 1;
        break;
    default:
        g_td5.fade_direction = 0;
        break;
    }

    TD5_LOG_I(LOG_TAG, "Fade out begin: param=%d direction=%d", param, g_td5.fade_direction);
}

static const char *td5_game_state_name(TD5_GameState state)
{
    switch (state) {
    case TD5_GAMESTATE_INTRO: return "INTRO";
    case TD5_GAMESTATE_MENU: return "MENU";
    case TD5_GAMESTATE_RACE: return "RACE";
    case TD5_GAMESTATE_BENCHMARK: return "BENCHMARK";
    default: return "UNKNOWN";
    }
}

/* ========================================================================
 * IsLocalRaceParticipantSlot (0x42CBE0)
 *
 * [CONFIRMED @ 0x0042cbe0 IsLocalRaceParticipantSlot; L5 promotion sweep
 *  audit 2026-05-18] -- Byte-faithful port. Three-branch dispatch matches
 *  orig exactly:
 *    if dpu[0xc08] != 0      -> dpu[0xbcc + slot*4]   (network participant flag)
 *    elif viewport_mode != 0 -> slot < 2              (split-screen pair)
 *    else                    -> slot == 0             (single-player owns slot 0)
 *  td5_net_is_slot_active() reads the same dpu+0xBCC slot vector as orig.
 * ======================================================================== */

int td5_game_is_local_participant(int slot) {
    if (g_td5.network_active) return td5_net_is_slot_active(slot); /* dpu_exref[0xBCC + slot*4] */
    if (g_td5.split_screen_mode > 0) return (slot < 2);
    return (slot == 0);
}

/* ========================================================================
 * Frame Timing (from RunRaceFrame 0x42B580, timing block)
 *
 * g_frameEndTimestamp = td5_plat_time_ms()
 * frameDeltaMs = end - prev
 * g_instantFPS = 1000.0 / frameDeltaMs
 * g_normalizedFrameDt = frameDeltaSeconds * 30.0f
 * g_simTickBudget = g_normalizedFrameDt (clamped to 4.0 max)
 * g_simTimeAccumulator += g_normalizedFrameDt * 0x10000
 * ======================================================================== */

static uint32_t td5_game_normalized_dt_to_accum(float dt_normalized)
{
    if (dt_normalized <= 0.0f) {
        return 0;
    }
    return (uint32_t)(dt_normalized * (float)TD5_TICK_ACCUMULATOR_ONE);
}

static float td5_game_normalized_dt_to_seconds(float dt_normalized)
{
    return dt_normalized * (1.0f / 30.0f);
}

/* Always-on FPS overlay readouts. Updated by td5_game_update_fps_overlay(),
 * which is called from the main loop EVERY frame (all states) — unlike
 * td5_game_update_frame_timing(), which only runs in the race frame. */
float g_td5_display_fps = 0.0f;
int   g_td5_peak_frame_ms = 0;

void td5_game_update_fps_overlay(void) {
    /* Sampling (EMA fps + worst-frame) runs EVERY frame for accuracy, but the
     * on-screen values are PUBLISHED at 4 Hz (every 250 ms). [S12 follow-up
     * 2026-06-05] Previously g_td5_display_fps was written every frame (digits
     * flickered) and g_td5_peak_frame_ms refreshed at 1 Hz — now both refresh at
     * a uniform, readable 4 Hz. The 1 s diagnostic log keeps its own cadence. */
    static uint32_t s_prev = 0;          /* prev frame timestamp                  */
    static uint32_t s_pub_start = 0;     /* start of the current 250 ms publish window */
    static uint32_t s_pub_max = 0;       /* worst frame-ms within the publish window   */
    static uint32_t s_log_start = 0;     /* start of the 1 s diagnostic-log window      */
    static uint32_t s_log_max = 0;       /* worst frame-ms within the log window         */
    static float    s_disp = 0.0f;       /* EMA-smoothed fps                       */
    uint32_t now = td5_plat_time_ms();
    if (s_prev == 0) { s_prev = now; s_pub_start = now; s_log_start = now; return; }
    uint32_t delta = now - s_prev;
    s_prev = now;
    if (delta < 1)    delta = 1;
    if (delta > 1000) delta = 1000;

    float fps = 1000.0f / (float)delta;
    if (s_disp <= 0.0f) s_disp = fps;
    s_disp += (fps - s_disp) * 0.1f;                 /* EMA for a stable readout */
    if (delta > s_pub_max) s_pub_max = delta;        /* worst frame this 250ms window */
    if (delta > s_log_max) s_log_max = delta;        /* worst frame this 1s window    */

    /* Publish the on-screen FPS/MS 4x per second (every 250 ms). */
    if (now - s_pub_start >= 250) {
        g_td5_display_fps   = s_disp;
        g_td5_peak_frame_ms = (int)s_pub_max;        /* worst frame over the last ~250ms */
        s_pub_max = 0;
        s_pub_start = now;
    }

    /* 1 s diagnostic log to engine.log — independent of the 4 Hz display cadence. */
    if (now - s_log_start >= 1000) {
        TD5_LOG_W("plat", "FPS: %.0f  peak_frame=%ums", (double)s_disp, s_log_max);
        s_log_max = 0;
        s_log_start = now;
    }
}

void td5_game_update_frame_timing(void) {
    uint32_t now = td5_plat_time_ms();
    uint32_t delta_ms = now - g_td5.frame_prev_timestamp;
    float frame_dt_seconds;
    float frame_dt_normalized;

    /* Clamp minimum to avoid division by zero (and max to 100ms = 10fps) */
    if (delta_ms < 1) delta_ms = 1;
    if (delta_ms > 100) delta_ms = 100;

    /* Instant FPS */
    g_td5.instant_fps = 1000.0f / (float)delta_ms;

    /* Normalized frame delta time: 1.0 = one 30 Hz simulation tick. */
    frame_dt_seconds = (float)delta_ms / 1000.0f;
#ifndef TD5RE_RELEASE
    {
        /* [F8c] DEV: TD5RE_FIXED_FRAME_US pins every frame's delta (e.g. 16667 = the 60 Hz vsync
         * pacing) so the sim ticks per frame no longer follow the wall clock: a run with the
         * monitors asleep (vsync presents at ~257 ms) or with --VSync=0 replays the paced one. */
        static int s_fixed_us = -1;
        if (s_fixed_us < 0) s_fixed_us = td5_env_int("TD5RE_FIXED_FRAME_US", 0, 0, 100000);
        if (s_fixed_us > 0) frame_dt_seconds = (float)s_fixed_us / 1000000.0f;
    }
#endif
    frame_dt_normalized = frame_dt_seconds * 30.0f;

    /* TraceFastForward is a speed multiplier — 1.0 = real-time (default),
     * 2.0 = 2x, 0.5 = half-speed, N = Nx — implemented by scaling the
     * normalized frame dt that feeds the sim accumulator. <=0 is treated as
     * 1.0 (legacy "off" sentinel). Applied unconditionally so it works for
     * casual play, not just race-trace capture. */
    if (g_td5.ini.trace_fast_forward > 0.0f) {
        frame_dt_normalized *= g_td5.ini.trace_fast_forward;
    }
    g_td5.normalized_frame_dt = frame_dt_normalized;

    /* Per-frame simulation budget in normalized tick units. The spiral cap
     * scales with the multiplier so 4x doesn't get crushed back to 4
     * ticks/frame. */
    g_td5.sim_tick_budget = frame_dt_normalized;
    {
        float budget_cap = TD5_MAX_SIM_BUDGET;
        if (g_td5.ini.trace_fast_forward > 1.0f) {
            budget_cap *= g_td5.ini.trace_fast_forward;
        }
        if (g_td5.sim_tick_budget > budget_cap) {
            g_td5.sim_tick_budget = budget_cap;
        }
    }

    /* Convert normalized frame time to the 16.16 tick accumulator. */
    g_td5.sim_time_accumulator += td5_game_normalized_dt_to_accum(frame_dt_normalized);

    /* Benchmark mode: force constant sim budget for deterministic timing */
    if (g_td5.benchmark_active) {
        g_td5.sim_tick_budget = 3.0f;
    }

    g_td5.frame_end_timestamp = now;
    g_td5.frame_prev_timestamp = now;

    /* [CONFIRMED @ 0x00428D40 RecordBenchmarkFrameRateSample]: orig
     * pushes one delta sample per frame into g_benchmarkSampleBuffer
     * while benchmark mode is active.  Port records the microsecond
     * delta into td5_benchmark.c's ring; td5_benchmark_write_report
     * consumes it when the FSM transitions to GAMESTATE_BENCHMARK. */
    if (g_td5.benchmark_active) {
        td5_benchmark_record_sample(delta_ms * 1000u);
    }
}

float td5_game_get_fps(void) {
    return g_td5.instant_fps;
}

float td5_game_get_frame_dt(void) {
    return g_td5.normalized_frame_dt;
}

/* 1-based finishing place captured at the finish line, for the centered victory
 * digit drawn by td5_hud_render_overlays. 0 = no finish this race yet.
 * (Distinct from td5_game_get_finish_position(slot), which reads the results
 * table's 0-based final_position and is only valid after results are built.) */
int td5_game_get_victory_position(void) {
    /* [Bug A fix 2026-06-21] The centered finishing-place digit
     * (td5_hud_draw_finish_position) is a VICTORY flourish rendered from the PNG
     * NUMBERS atlas. It must appear only on a genuine race finish — NOT during a
     * pause-menu-initiated exit fade (Quit to menu / Back to lobby / Restart),
     * all of which also stamp s_finish_position_display and raise
     * race_end_fade_state. Those paths made the big bitmap digit pop up during
     * the quit transition ("old number of position with the PNG atlas"); the
     * player's place still shows via the top-left TTF position label during the
     * fade. Returning 0 here suppresses ONLY the centered digit's race-end-fade
     * fallback in td5_hud_render_overlays (the per-slot genuine-finish path keys
     * off s_slot_finish_place, which a quit never sets). */
    if (s_pause_exit_pending || s_pause_lobby_pending || s_pause_restart_pending)
        return 0;
    if (td5_game_finish_place_hidden()) return 0;   /* [round VC] SP cop chase: no place */
    /* [FIX timeout-DNF 2026-06-23] A P2P checkpoint-timer expiry (companion_2==2)
     * is a LOSS, not a finish — suppress the centered finishing-place digit. The
     * original routes a timeout to the FAILED results screen with no position
     * (RE 0x00422480); the port keeps the leader at race_position 0, so key off
     * the DNF marker instead. The per-viewport genuine-finish path
     * (s_slot_finish_place) is gated on the same flag at its capture site, so MP
     * timed-out viewports are covered too. */
    {
        int ls = 0;
        if (g_td5.network_active) {
            ls = td5_net_local_slot();
            if (ls < 0 || ls >= TD5_MAX_RACER_SLOTS) ls = 0;
        }
        if (s_slot_state[ls].companion_2 == 2)
            return 0;
    }
    return s_finish_position_display;
}

/* ========================================================================
 * Viewport Layout (0x42C2B0)
 *
 * 3 modes derived from render_width / render_height:
 *   Mode 0 (single):     1 viewport, full screen
 *   Mode 1 (horiz split): 2 viewports, top/bottom halves
 *   Mode 2 (vert split):  2 viewports, left/right halves
 * ======================================================================== */

/* Resolve the split-screen pane grid for `views` panes. Honours the committed
 * Multiplayer Options layout pick (g_td5.split_grid_cols/rows, resolved in
 * frontend_init_race_schedule from the player count + chosen layout); falls
 * back to the automatic ladder when no grid was committed (AutoRace harness /
 * legacy launch paths leave cols/rows 0). This is the SINGLE source of truth
 * for the grid — the 3D viewport rects (td5_game_init_viewport_layout), the HUD
 * per-pane layout (td5_hud_init_layout), and the divider lines
 * (hud_draw_split_dividers) all call it so they can never disagree on
 * orientation (the 3-player LEFT/RIGHT-vs-UP/DOWN mismatch fixed 2026-06-07). */
void td5_game_resolve_split_grid(int views, int *cols, int *rows) {
    int c = g_td5.split_grid_cols;
    int r = g_td5.split_grid_rows;
    if (views < 1) views = 1;
    if (c < 1 || r < 1 || c * r < views) {
        if (views == 2) {
            if (g_td5.split_screen_mode == 2) { c = 2; r = 1; }  /* left | right */
            else                              { c = 1; r = 2; }  /* top / bottom */
        } else if (views == 3) {
            c = 1; r = 3;                       /* 3 horizontal strips (legacy) */
        } else {
            c = (views <= 4) ? 2 : 3;           /* 4=2x2, 5-6=3x2, 7-9=3x3 */
            r = (views + c - 1) / c;
        }
    }
    if (cols) *cols = c;
    if (rows) *rows = r;
}

/* Pane rect (pixels) for view v of a views-pane split across a w x h target.
 * Row-major over the shared split grid; views<=1 = the full target. Single
 * source for the 3D viewport rects, the HUD pane layout and the divider
 * lines so they cannot disagree (integer pane sizes: the right/bottom
 * remainder pixels are outside every pane, matching the 3D viewports). */
void td5_game_get_pane_rect(int views, int v, int w, int h,
                            int *x, int *y, int *pw, int *ph)
{
    if (views <= 1) { *x = 0; *y = 0; *pw = w; *ph = h; return; }
    int cols, rows;
    td5_game_resolve_split_grid(views, &cols, &rows);
    int cw = w / cols;
    int ch = h / rows;
    *x  = (v % cols) * cw;
    *y  = (v / cols) * ch;
    *pw = cw;
    *ph = ch;
}

void td5_game_init_viewport_layout(void) {
    int w = g_td5.render_width;
    int h = g_td5.render_height;

    /* [PORT ENHANCEMENT] N-way split. Viewport count = number of local human
     * players (each human gets its own pane). split_screen_mode==0 -> single
     * fullscreen view. The pane grid (cols x rows) comes from the committed
     * Multiplayer Options layout pick via td5_game_resolve_split_grid (e.g. 3
     * players default to LEFT/RIGHT = 3x1), falling back to an automatic ladder.
     * The original was hard-capped at 2 viewports (RunRaceFrame 0x42B580) — this
     * deliberately deviates. */
    /* Pane count = local humans + AI spectator panes (dev/profiling). The N
     * spectator panes follow AI-driven slots 1..N (set up in InitRace's
     * actor_slot_map); only the humans read input. num_spectate_screens is 0 in
     * every faithful flow, so this is identical to num_human_players there. */
    int views = g_td5.num_human_players + g_td5.num_spectate_screens;
    int cols, rows;
    if (views < 1) views = 1;
    if (views > TD5_MAX_VIEWPORTS) views = TD5_MAX_VIEWPORTS;
    if (g_td5.split_screen_mode == 0) views = 1;

    g_td5.viewport_count = views;

    /* Reset the cell map to identity (vp -> cell vp) up front; the positioned
     * branch below overwrites it. This keeps the queries well-defined even on
     * the single-view / fallback paths. */
    s_view_cell_count = views;
    for (int vp = 0; vp < TD5_MAX_VIEWPORTS; vp++) s_view_cell[vp] = vp;

    if (views <= 1) {
        s_viewports[0].x = 0; s_viewports[0].y = 0;
        s_viewports[0].w = w; s_viewports[0].h = h;
        TD5_LOG_I(LOG_TAG, "Viewport layout: single %dx%d", w, h);
        return;
    }

    /* Grid resolved by the shared helper so the HUD agrees on cols x rows. */
    td5_game_resolve_split_grid(views, &cols, &rows);

    /* [#9 SPLIT-LAYOUT FIX] Build the viewport -> cell map from the position
     * screen's permutation. For each grid cell in row-major order ask the
     * frontend which actor (if any) the player parked there; every OCCUPIED
     * cell becomes the next viewport's home cell, so panes land in the cells the
     * players chose and the cell(s) nobody chose are left free for the HUD
     * map/standings filler. mp_view_actor_slot() returns -1 for every cell when
     * the feature is inactive (knob off, nothing committed, or not the local MP
     * flow) — in that case the loop below contributes nothing and we keep the
     * identity map seeded above, so AutoRace / the harness / non-positioned MP
     * stay byte-identical (panes fill cells 0..N-1, empty cells are the tail). */
    if (td5_split_layout_fix_on()) {
        int total = cols * rows;
        if (total > TD5_MAX_VIEWPORTS) total = TD5_MAX_VIEWPORTS;
        int assigned = 0;
        for (int cell = 0; cell < total && assigned < views; cell++) {
            int actor = td5_frontend_mp_view_actor_slot(cell);
            if (actor >= 0) s_view_cell[assigned++] = cell;
        }
        /* Only adopt the permutation if it accounts for every viewport; a
         * partial map (e.g. fewer committed cells than panes, or spectator panes
         * with no picker entry) would otherwise leave some panes without a cell.
         * In that case fall back to the identity map (already seeded). */
        if (assigned == views) {
            TD5_LOG_I(LOG_TAG, "Viewport layout: positioned cell map [%d %d %d %d %d %d %d %d %d]",
                      s_view_cell[0], s_view_cell[1], s_view_cell[2], s_view_cell[3],
                      s_view_cell[4], s_view_cell[5], s_view_cell[6], s_view_cell[7],
                      s_view_cell[8]);
        } else {
            for (int vp = 0; vp < TD5_MAX_VIEWPORTS; vp++) s_view_cell[vp] = vp;
        }
    }

    /* Lay out each pane at ITS cell (row-major over cols x rows), not at vp.
     * With the identity map this is the legacy "panes fill cells 0..N-1". */
    for (int vp = 0; vp < views; vp++) {
        td5_game_get_pane_rect(views, s_view_cell[vp], w, h,
                               &s_viewports[vp].x, &s_viewports[vp].y,
                               &s_viewports[vp].w, &s_viewports[vp].h);
    }

    TD5_LOG_I(LOG_TAG, "Viewport layout: mode=%d humans=%d spectate=%d count=%d grid=%dx%d %dx%d",
              g_td5.split_screen_mode, g_td5.num_human_players, g_td5.num_spectate_screens,
              g_td5.viewport_count, cols, rows, w, h);
}

/* [#9] Grid cell (0..cols*rows-1, row-major) that viewport v is laid out in.
 * Single source for the HUD: a cell IS a viewport iff some v maps to it, so the
 * HUD draws the map/standings filler only in cells this never returns. Returns v
 * unchanged for out-of-range v or when the layout fix is off (identity map). */
int td5_game_get_pane_cell(int views, int v) {
    (void)views;
    if (v < 0 || v >= TD5_MAX_VIEWPORTS) return v;
    if (v >= s_view_cell_count) return v;
    return s_view_cell[v];
}

/* [MP audio 2026-06-24] Stereo pan (DirectSound DSBPAN domain: -10000 = full
 * left .. 0 = centre .. +10000 = full right) for viewport `vp`, derived from
 * the screen COLUMN of its pane in the resolved split grid. This lets the audio
 * mixer place each local player's car sound in the speaker matching their
 * on-screen quadrant: in a 4-pane 2x2 game the left-column players (top-left,
 * bottom-left) get their engine on the LEFT and the right-column players on the
 * RIGHT, so every player — not just player 1 — can pick out their own car.
 *
 * col 0 -> -TD5_VIEW_PAN_MAX, col (cols-1) -> +TD5_VIEW_PAN_MAX, interior
 * columns proportional (a 3-wide grid's middle column stays centred). Returns 0
 * for the single view and for purely horizontal splits (cols == 1: top/middle/
 * bottom strips cannot be separated by stereo pan). Honours the position-screen
 * cell permutation via td5_game_get_pane_cell, so it agrees with where the pane
 * actually renders. Same single-source-of-truth contract as get_pane_rect — call
 * only in-race (after td5_game_init_viewport_layout). */
#define TD5_VIEW_PAN_MAX 9000   /* outer columns: strong L/R, not fully hard-panned */
int td5_game_get_view_pan(int vp) {
    int views = g_td5.viewport_count;
    if (views <= 1 || vp < 0) return 0;
    int cols, rows;
    td5_game_resolve_split_grid(views, &cols, &rows);
    if (cols <= 1) return 0;                 /* vertical-only split: no L/R cue */
    int col = td5_game_get_pane_cell(views, vp) % cols;
    /* Integer map: (2*col - (cols-1)) / (cols-1) spans exactly [-1, +1]. */
    return (2 * col - (cols - 1)) * TD5_VIEW_PAN_MAX / (cols - 1);
}

/* [#9] 1 iff grid cell `cell` is occupied by a player viewport (so the HUD must
 * NOT draw an empty-cell map/standings there); 0 iff the cell is free. The HUD
 * should iterate all cols*rows cells and fill only the cells where this is 0,
 * instead of assuming the empties are the contiguous tail (views..cols*rows-1) —
 * which is wrong once the position screen permutes which cell each pane uses. */
int td5_game_split_cell_is_viewport(int views, int cell) {
    int n = (views < s_view_cell_count) ? views : s_view_cell_count;
    if (n > TD5_MAX_VIEWPORTS) n = TD5_MAX_VIEWPORTS;
    for (int v = 0; v < n; v++)
        if (s_view_cell[v] == cell) return 1;
    return 0;
}

/* ========================================================================
 * Intro / Legal Screens
 * ======================================================================== */

void td5_game_play_intro_movie(void) {
    /* Original: PlayIntroMovie (0x43C440)
     * Plays Movie/intro.tgq via EA TGQ engine.
     * Source port: try MP4 first (transcoded from TGQ), then AVI, then WMV.
     * TGQ is not supported by Media Foundation -- it will be rejected early
     * with a log message telling the user to transcode. */
    if (td5_fmv_is_supported()) {
        if (!td5_fmv_play("Movie/intro.mp4") &&
            !td5_fmv_play("Movie/intro.avi") &&
            !td5_fmv_play("Movie/intro.wmv")) {
            /* None of the transcoded formats found. Try the original TGQ
             * path -- td5_fmv_play will log the "transcode to MP4" hint. */
            td5_fmv_play("Movie/intro.tgq");
        }
    }
}

void td5_game_show_legal_screens(void) {
    /* Original: ShowLegalScreens (0x42C8E0)
     * Loads legal1.tga, legal2.tga from LEGALS.ZIP and displays each for ~5s.
     * Source port: delegates to td5_fmv module which loads pre-extracted TGAs. */
    td5_fmv_show_legal_screens();
}

/* ========================================================================
 * Display Loading Screen TGA
 *
 * Selects a random loading image from LOADING.ZIP (load00.tga..load19.tga)
 * and displays it as a static screen while race session init completes.
 *
 * Image index = rand() % 20 (seeded from session seed chain).
 * ======================================================================== */

/* Frames to hold the pre-race splash (see the loop below): ~0.6s at 16ms/frame.
 * Also covers the D3D12 first-frame upload-residency gap that blacked out a
 * single one-shot present. */
#define FE_LOADSCREEN_FRAMES 36

/* [RT WARMUP 2026-08-08] The random splash index chosen at the step-1 loading
 * screen, cached so the end-of-InitRace RT warmup pump can redraw the SAME image
 * WITHOUT calling rand() again (a second rand() here would consume the seed chain
 * and desync golden traces). */
static int s_loadscreen_index = 0;

/* [SPLASH PAGE FIX 2026-08-09] Dedicated GPU texture page for the pre-race
 * loading splash (a car splash-art image). It MUST NOT be page 0: page 0 is a
 * real level texture (tex_000) and the track fallback page
 * (TRACK_FALLBACK_TEXTURE_PAGE, td5_track.c). The RT warmup pump re-uploads the
 * splash AFTER the real level textures load (rt_warmup_loading_pump runs at the
 * end of InitRace, after td5_asset_load_race_texture_pages) and never restored
 * page 0 -- so under RT HIGH every track primitive that samples page 0 showed
 * the leftover car splash-art in the middle of the track. Mirror the FMV
 * scratch-page pattern (FMV_SCRATCH_TEXTURE_PAGE 599) and keep page 0 clean.
 * 598 is free: below the level ceiling (800) and the car (800+), static/HUD
 * atlas (832+), frontend (900+) and
 * sky/fallback (1020/1021) ranges, adjacent to the FMV scratch. */

/* ------------------------------------------------------------------------
 * [LOADSCREEN DETAIL 2026-09-08] Per-phase status line
 *
 * InitRace runs 19 numbered phases (the "InitRace step N/19" logs) and used to
 * present NOTHING between step 1 and the RT warmup at the very end: the splash
 * sat frozen for the whole load, with no indication of what was happening and a
 * window that did not answer messages. loadscreen_phase() now draws ONE frame
 * per phase -- splash + progress bar + the name of the subsystem about to load
 * -- and pumps window messages. The auto-track build (step 4a) keeps its own
 * 0..100 percentage and reuses the same scaffolding instead of duplicating it.
 *
 * TD5RE_LOADSCREEN_DETAIL=0 restores the silent single-splash behaviour.
 * ------------------------------------------------------------------------ */
/* Bar denominator. This is the count of ANNOUNCED phases, deliberately its own
 * monotonic ordinal rather than the "InitRace step N/19" log numbering: several
 * of those steps are log-only no-ops (their work happens in step 4 or 8), and
 * naming them would put a label on screen for a phase that does nothing. */
#define LOADSCREEN_PHASE_TOTAL 19

/* Splash pixels cached for the whole load. Deliberately plain malloc and NOT
 * td5_game_heap_alloc: step 2 calls td5_plat_heap_reset(), which would pull the
 * buffer out from under every later phase frame. */
static void  *s_ls_pixels;
static int    s_ls_w, s_ls_h;
static int    s_ls_step;                /* 0 = no phase announced yet */
static char   s_ls_label[64];
static int    s_ls_screen_w, s_ls_screen_h;

static int loadscreen_detail_on(void)
{
    static int cached = -1;
    if (cached < 0) cached = td5_env_flag_on("TD5RE_LOADSCREEN_DETAIL");
    return cached;
}

/* Load (once) the splash step 1 chose into s_ls_pixels. No rand() here --
 * s_loadscreen_index is reused, so re-reading it never consumes the seed chain
 * (golden traces depend on that; see the note on s_loadscreen_index). */
static void loadscreen_ensure_pixels(void)
{
    char png_path[128];
    if (s_ls_screen_w <= 0 || s_ls_screen_h <= 0)
        td5_plat_get_render_size(&s_ls_screen_w, &s_ls_screen_h);
    if (s_ls_pixels) return;
    snprintf(png_path, sizeof(png_path), "re/assets/loading/load%02d.png", s_loadscreen_index);
    if (!td5_asset_load_png_to_buffer(png_path, TD5_COLORKEY_NONE, &s_ls_pixels, &s_ls_w, &s_ls_h)) {
        TD5_LOG_W(LOG_TAG, "Loading screen %s not found", png_path);
        s_ls_pixels = NULL;
    }
}

/* (Re)upload the splash to its scratch page. Called once per phase rather than
 * once per frame: the level/race texture-page loads that run between phases can
 * evict the scratch page, but a per-frame re-upload would push tens of MB
 * through the 36-frame dwell and the RT warmup pump for no benefit. */
static void loadscreen_upload(void)
{
    if (s_ls_pixels)
        td5_plat_render_upload_texture(LOADSCREEN_SCRATCH_TEXTURE_PAGE, s_ls_pixels, s_ls_w, s_ls_h, 2);
}

static void loadscreen_release(void)
{
    if (s_ls_pixels) free(s_ls_pixels);
    s_ls_pixels = NULL;
    s_ls_w = s_ls_h = 0;
    s_ls_step = 0;
    s_ls_label[0] = '\0';
}

/* Draw one line of status text with the menu TTF. td5_font is malloc-backed and
 * lazily initialises on first use, so it works here whether or not the frontend
 * ever ran (AutoRace boots straight into a race) and survives the step-2 heap
 * reset. Mirrors fe_draw_text's TTF path without dragging in the frontend's
 * statics -- the HUD text queue is unusable this early (its glyph table is
 * allocated from the game heap at step 19). */
static void loadscreen_draw_text(float x, float baseline, float cap_px,
                                 const char *text, uint32_t color)
{
    float pen = x;
    int i;

    if (!text || !text[0] || !td5_font_ready()) return;

    for (i = 0; text[i]; i++) {                 /* pass 1: rasterise into the atlas */
        td5_glyph g;
        td5_font_get((unsigned char)text[i], cap_px, &g);
    }
    td5_font_flush_uploads();                   /* one GPU upload for any new glyphs */

    td5_plat_render_set_preset(TD5_PRESET_TRANSLUCENT_LINEAR);
    for (i = 0; text[i]; i++) {                 /* pass 2: draw (cache hits) */
        td5_glyph g;
        td5_font_get((unsigned char)text[i], cap_px, &g);
        if (g.valid && g.w > 0.0f) {
            TD5_D3DVertex q[4];
            uint16_t qi[6] = {0,1,2, 0,2,3};
            float gx = pen + g.xoff, gy = baseline + g.yoff;
            int v;
            memset(q, 0, sizeof(q));
            q[0].screen_x = gx;       q[0].screen_y = gy;       q[0].tex_u = g.u0; q[0].tex_v = g.v0;
            q[1].screen_x = gx + g.w; q[1].screen_y = gy;       q[1].tex_u = g.u1; q[1].tex_v = g.v0;
            q[2].screen_x = gx + g.w; q[2].screen_y = gy + g.h; q[2].tex_u = g.u1; q[2].tex_v = g.v1;
            q[3].screen_x = gx;       q[3].screen_y = gy + g.h; q[3].tex_u = g.u0; q[3].tex_v = g.v1;
            for (v = 0; v < 4; v++) { q[v].depth_z = 0.0f; q[v].rhw = 1.0f; q[v].diffuse = color; }
            td5_plat_render_bind_texture(g.page);
            td5_plat_render_draw_tris(q, 4, qi, 6);
        }
        pen += g.advance;
    }
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
}

/* One loading frame: splash, progress bar, status line. pct < 0 derives the bar
 * from the phase number; the auto-track build passes its own 0..100. pump = 1
 * also drains window messages so the window answers during a long load.
 *
 * rt_warmup rides the RT BLAS warmup inside this frame (0 = none, 1 = record one
 * bounded chunk, 2 = also create the pipeline objects first, 3 = build the TLAS
 * and trace one tiny ray grid once the BLAS wave is drained). Those calls MUST
 * sit between begin_scene and end_scene, which is the only reason the warmup
 * pump goes through here instead of owning its own copy of the scaffolding. */
static void loadscreen_draw_frame_ex(int pct, int pump, int rt_warmup)
{
    TD5_D3DVertex quad[4], bar[4];
    uint16_t indices[6] = {0,1,2, 0,2,3};
    float sw, sh, bx0, bx1, by0, by1, bxp;
    int i;

    if (s_ls_screen_w <= 0 || s_ls_screen_h <= 0)
        td5_plat_get_render_size(&s_ls_screen_w, &s_ls_screen_h);
    sw = (float)s_ls_screen_w;
    sh = (float)s_ls_screen_h;

    if (pct < 0)
        pct = (s_ls_step <= 0) ? 0 : (s_ls_step * 100) / LOADSCREEN_PHASE_TOTAL;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    for (i = 0; i < 4; i++) {
        quad[i].depth_z = 0.0f; quad[i].rhw = 1.0f;
        quad[i].diffuse = 0xFFFFFFFFu; quad[i].specular = 0;
        bar[i] = quad[i];
    }
    quad[0].screen_x = 0.0f; quad[0].screen_y = 0.0f; quad[0].tex_u = 0.0f; quad[0].tex_v = 0.0f;
    quad[1].screen_x = sw;   quad[1].screen_y = 0.0f; quad[1].tex_u = 1.0f; quad[1].tex_v = 0.0f;
    quad[2].screen_x = sw;   quad[2].screen_y = sh;   quad[2].tex_u = 1.0f; quad[2].tex_v = 1.0f;
    quad[3].screen_x = 0.0f; quad[3].screen_y = sh;   quad[3].tex_u = 0.0f; quad[3].tex_v = 1.0f;

    bx0 = sw * 0.20f; bx1 = sw * 0.80f;
    by0 = sh * 0.92f; by1 = by0 + sh * 0.012f;
    bxp = bx0 + (bx1 - bx0) * (float)pct / 100.0f;

    td5_plat_render_clear(0x00000000);
    td5_plat_render_begin_scene();
    td5_plat_render_set_viewport(0, 0, s_ls_screen_w, s_ls_screen_h);
    if (s_ls_pixels) {
        td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
        td5_plat_render_bind_texture(LOADSCREEN_SCRATCH_TEXTURE_PAGE);
        td5_plat_render_draw_tris(quad, 4, indices, 6);
    }
    /* Progress bar: dim track + bright fill, drawn with the 1x1 white page. */
    td5_plat_render_set_preset(TD5_PRESET_OPAQUE_LINEAR);
    td5_plat_render_bind_texture(899);   /* SHARED_PAGE_WHITE (td5_frontend_internal.h) */
    bar[0].screen_x = bx0; bar[0].screen_y = by0; bar[1].screen_x = bx1; bar[1].screen_y = by0;
    bar[2].screen_x = bx1; bar[2].screen_y = by1; bar[3].screen_x = bx0; bar[3].screen_y = by1;
    for (i = 0; i < 4; i++) bar[i].diffuse = 0xFF303030u;
    td5_plat_render_draw_tris(bar, 4, indices, 6);
    bar[1].screen_x = bxp; bar[2].screen_x = bxp;
    for (i = 0; i < 4; i++) bar[i].diffuse = 0xFFE0C060u;
    td5_plat_render_draw_tris(bar, 4, indices, 6);

    if (loadscreen_detail_on() && s_ls_label[0]) {
        float cap_px = sh * 0.020f;
        if (cap_px < 11.0f) cap_px = 11.0f;
        /* Baseline sits just above the bar, left-aligned with it. The bar is the
         * "how far along" signal, so the line carries only the phase name. */
        loadscreen_draw_text(bx0, by0 - sh * 0.014f, cap_px, s_ls_label, 0xFFF0F0F0u);
    }
    {
        /* [round UB 2026-11-08] A RANDOM car / track names what it rolled, above
         * the phase line ("RANDOM: KESWICK, ENGLAND / HOT DOG"). Empty otherwise. */
        const char *pick = td5_frontend_random_pick_label();
        if (pick && pick[0]) {
            float cap_px = sh * 0.026f;
            if (cap_px < 13.0f) cap_px = 13.0f;
            loadscreen_draw_text(bx0, by0 - sh * 0.050f, cap_px, pick, 0xFFFFCC33u);
        }
    }

    if (rt_warmup == 3)
        (void)td5_rt_warmup_trace();   /* [round Y YI item 3] TLAS + first TraceRay */
    else {
        if (rt_warmup >= 2)
            td5_plat_rt_warmup_begin();
        if (rt_warmup >= 1)
            td5_plat_rt_warmup_step();
    }

    td5_plat_render_end_scene();
    td5_plat_present(0);   /* per-frame fence throttles queued BLAS work */
    if (pump) td5_plat_pump_messages();
}

static void loadscreen_draw_frame(int pct, int pump)
{
    loadscreen_draw_frame_ex(pct, pump, 0);
}

/* Announce the phase that is ABOUT to run and present one frame for it. */
static void loadscreen_phase(int step, const char *label)
{
    if (!loadscreen_detail_on()) return;
    s_ls_step = step;
    snprintf(s_ls_label, sizeof(s_ls_label), "%s", label ? label : "");
    loadscreen_ensure_pixels();
    loadscreen_upload();
    loadscreen_draw_frame(-1, 1);
}

static void display_loading_screen_tga(void) {
    int index = rand() % 20;
    s_loadscreen_index = index;

    loadscreen_release();       /* drop the previous race's cache before reloading */
    s_ls_step = 1;
    snprintf(s_ls_label, sizeof(s_ls_label), "%s", "Loading screen");

    TD5_LOG_I(LOG_TAG, "Loading screen: re/assets/loading/load%02d.png", index);
    loadscreen_ensure_pixels();
    if (!s_ls_pixels) return;
    loadscreen_upload();

    /* [D3D12 2026-07-31] Present the splash across MULTIPLE frames, not once.
     * The D3D12 backend uploads page 0 and samples it in the same present, but
     * the upload copy isn't GPU-resident on that first frame -> the one-shot
     * present sampled BLACK and the splash never showed (R10). Re-drawing it
     * over ~0.6s both guarantees residency (frame 2+ samples the real texels)
     * AND gives the splash a visible dwell, matching the original which held
     * the image for the duration of the (here near-instant) track load. */
    for (int loop = 0; loop < FE_LOADSCREEN_FRAMES; loop++) {
        loadscreen_draw_frame(-1, 0);
        td5_plat_sleep(16);
    }
}

/* ========================================================================
 * RT loading-screen warmup pump  [RT WARMUP 2026-08-08]
 *
 * Front-loads every first-race-frame ray-tracing cost onto the loading screen so
 * the first race frame is cheap. Without this, race frame 1 stacked: the ~1600
 * MODELS.DAT scenery mesh feed (deferred to frame 1 in td5_rt_frame), the whole
 * BLAS build wave, the composite/denoise PSO creates, and the first-DispatchRays
 * driver compile -- which blew the 2s GPU TDR watchdog on slower cards (RTX 3070:
 * one non-RT frame, then a frozen renderer while audio kept playing).
 *
 * td5_rt_warmup_prepare() performs the deferred scenery feed now (MODELS is parsed
 * by end of InitRace) and returns whether RT HIGH is active. We then pump loading
 * frames, each recording ONE bounded BLAS chunk (watchdog-safe) via
 * td5_plat_rt_warmup_step(), plus a one-time pipeline+residency prep on frame 0,
 * until the wrapper reports nothing pending. The loading splash is redrawn each
 * frame so the pump reads as normal loading, not a freeze. No-op in LOW / when RT
 * is unavailable -- byte-identical to before there. Runs after the sim is set up
 * but before the countdown, so it cannot perturb the deterministic sim.
 * ======================================================================== */
#define RT_WARMUP_MAX_FRAMES 600   /* safety cap; typical drain is ~10-20 chunks */

static void rt_warmup_loading_pump(void) {
    int guard, start_ms, pending;

    TD5_LOG_I(LOG_TAG, "RT warmup: gate available=%d quality_high=%d lighting_enabled=%d",
              td5_rt_available(), td5_rt_quality_high(), g_td5.ini.lighting_enabled);
    /* Do the deferred full-scene feed + decide if there's anything to warm. */
    if (!td5_rt_warmup_prepare()) return;   /* LOW / RT unavailable -> nothing to do */

    /* Reuse the SAME splash image as step 1 (no extra rand() -- see comment on
     * s_loadscreen_index). A missing PNG is non-fatal: still warm up, blank. */
    loadscreen_ensure_pixels();
    loadscreen_upload();
    s_ls_step = LOADSCREEN_PHASE_TOTAL;
    snprintf(s_ls_label, sizeof(s_ls_label), "%s", "Warming up ray tracing");

    TD5_LOG_I(LOG_TAG, "RT warmup: draining BLAS wave on loading screen (pending=%d)",
              td5_plat_rt_warmup_pending());
    start_ms = td5_plat_time_ms();

    for (guard = 0; guard < RT_WARMUP_MAX_FRAMES; guard++) {
        /* The splash/bar/status draw plus its present is the frame the warmup
         * work rides inside; the RT calls must run between begin_scene and
         * end_scene, so they are injected through loadscreen_draw_frame's
         * pre-present hook rather than duplicating the scaffolding here. */
        loadscreen_draw_frame_ex(-1, 1, (guard == 0) ? 2 : 1);   /* 2 = also _begin() */

        pending = td5_plat_rt_warmup_pending();
        if (pending <= 0)
            break;
    }

    /* [round Y YI item 3] The BLAS wave alone left the first race frame paying for
     * the TLAS (buffer allocation for both double-buffered parities + the build)
     * and the first TraceRay (traversal, hit / miss shader first execution): the
     * residency dispatch in warmup_begin runs rgen_smoke, which traces nothing.
     * Two more loading frames, one TLAS parity each, each with an 8x8 trace. */
    if (td5_rt_warmup_trace_enabled() && td5_plat_rt_warmup_pending() <= 0) {
        int t0 = td5_plat_time_ms();
        loadscreen_draw_frame_ex(-1, 1, 3);
        loadscreen_draw_frame_ex(-1, 1, 3);
        TD5_LOG_I(LOG_TAG, "RT warmup: TLAS + first trace warmed on 2 loading frames, %d ms",
                  td5_plat_time_ms() - t0);
    }

    TD5_LOG_I(LOG_TAG, "RT warmup: done in %d frame(s), %d ms (pending=%d)",
              guard + 1, td5_plat_time_ms() - start_ms, td5_plat_rt_warmup_pending());
}

/* ========================================================================
 * Utilities
 * ======================================================================== */

/** StoreRoundedVector3Ints (0x42CCD0)
 *  Converts 3 floats to rounded integers via the original __ftol behavior. */
void td5_game_store_rounded_vec3(const float *in, int32_t *out) {
    for (int i = 0; i < 3; i++) {
        out[i] = (int32_t)(in[i] + (in[i] >= 0.0f ? 0.5f : -0.5f));
    }
}

/* ========================================================================
 * Game Logic Helpers (migrated from td5re_stubs.c)
 * ======================================================================== */

int td5_game_get_player_slot(int viewport) {
    /* [PORT: N-way] was capped at viewports 0/1, so views 2..N used slot 0's
     * span as their actor-cull-window centre + camera-target — their own car
     * was culled (invisible) whenever it drifted >±64 spans from slot 0 (e.g.
     * after a recovery). Honour every viewport now. */
    if (viewport < 0 || viewport >= TD5_MAX_VIEWPORTS) return 0;
    return g_actorSlotForView[viewport];
}
int td5_game_is_split_screen(void) {
    return g_split_screen_mode != 0;
}

int td5_game_get_slot_state(int slot) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 3;  /* disabled */
    return (int)s_slot_state[slot].state;
}

/* [round F FF item 2] MOD SCRIPTING seam (td5_race_state.h). */
uint32_t td5_game_script_race_seed(void) { return (uint32_t)s_saved_race_seed; }

void td5_game_script_add_time(int slot, int ticks)
{
    ActorRaceMetric *m;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    m = &s_metrics[slot];
    if (m->timer_ticks == 0x7FFF) return;           /* timers off for this race */
    {
        int v = (int)m->timer_ticks + ticks;
        if (v < 1) v = 1;
        if (v > 0x7FFE) v = 0x7FFE;
        m->timer_ticks = (int16_t)v;
    }
}

void td5_game_script_end_race(void) { td5_game_force_finish_race(); }
/* [NO-OPPONENT SLOTS 2026-09-12] Single authority for "this racer slot holds
 * NO racer" (empty grid slot): a racer-range slot (< g_traffic_slot_base) whose
 * lifecycle state is 3 (no player, no AI). Every per-slot subsystem that must
 * leave an empty opponent slot inert — render (already gated), the dynamic
 * headlight emitter (td5_light) and the V2V collision broadphase
 * (td5_physics_collision) — routes its skip through THIS predicate instead of
 * re-deriving `slot < base && state==3` inline, so the notion of "empty slot"
 * has one definition.
 *
 * Why it is needed even though the car mesh already skips these slots:
 * td5_physics_init_vehicle_runtime -> bind_default_vehicle_tuning binds a
 * NON-null fallback car_definition_ptr (with a collision radius) to EVERY actor
 * slot, empty ones included, so the `!car_definition_ptr` guards in the collision
 * broadphase do NOT reject them — an empty opponent slot was a live collider and
 * a live headlight emitter. Traffic/scenery slots (>= g_traffic_slot_base) are
 * never racer-empty by this test (they carry their own parked/decoration gates)
 * and return 0. No-op for any live racer (state != 3), so golden traces on a
 * full field are unaffected. */
int td5_game_slot_is_empty_racer(int slot) {
    /* [A/B + revert knob] TD5RE_NOOPP_INERT=0 restores the pre-fix behaviour
     * (empty slots treated as live everywhere) so the leak can be reproduced and
     * measured against the fix in one binary. Default ON (empty slots inert).
     * Cached: this predicate runs per-slot in the physics broadphase. */
    static int s_inert = -1;
    if (s_inert < 0) {
        const char *e = getenv("TD5RE_NOOPP_INERT");
        s_inert = (e && e[0] == '0') ? 0 : 1;
    }
    if (!s_inert) return 0;
    if (slot < 0 || slot >= g_traffic_slot_base) return 0;
    return td5_game_get_slot_state(slot) == 3;
}
/* [CONFIRMED @ 0x40A4C9, 0x0042B27E, 0x0042BF1A]: original ORs g_inputPlaybackActive
 * (0x466E9C) and g_replayModeFlag (0x4AAF64) at every call site. */
int td5_game_is_replay_active(void) {
    return td5_input_is_playback_active() || s_replay_mode;
}

/* DA-M1 audit 2026-05-22: frontend View-Replay button only flipped
 * td5_input_set_replay_mode + td5_input_set_playback_active (both inside
 * td5_input.c's state). The game-side s_replay_mode static was never set,
 * so td5_game_init_race_session @ line 1902 hit the WriteOpen branch and
 * memset the recording buffer to zero — playback then returned 0 input
 * forever, making the race appear to restart blank. Closes
 * todo-view-replay-restarts-race-2026-05-19. */
void td5_game_set_replay_mode(int v) {
    s_replay_mode = v ? 1 : 0;
}

/* Attract-demo flag (orig g_replayModeFlag). Independent of replay; drives the
 * "DEMO MODE" status text. Sets both the static (synced at race init) and the
 * live global the HUD reads. */
void td5_game_set_demo_mode(int v) {
    s_demo_mode = v ? 1 : 0;
    g_demo_mode = s_demo_mode;
}

/* True when EITHER View Replay (input playback) OR attract demo is active.
 * Benchmark is handled separately by its own flag. */
int td5_game_is_cinematic_race(void) {
    return td5_input_is_playback_active() || s_replay_mode || s_demo_mode;
}
/* [CONFIRMED @ 0x00443240 GetTrafficVehicleVariantType]: two-table lookup;
 * returns 2 if model==0xe(14), 1 otherwise, 0 if gate fails or index==4. */
int td5_game_get_traffic_variant(int traffic_index) {
    if (!g_td5.traffic_enabled) return 0;
    if (traffic_index < 0 || traffic_index >= 6 || traffic_index == 4) return 0;
    int model = td5_asset_resolve_traffic_model_index(g_td5.track_index, 0, traffic_index);
    if (model < 0) return 0;
    return (model == 0xe) ? 2 : 1;
}
/* Slot 1 is the active pursuing cop in wanted mode (slots 2-5 are inactive).
 * [INFERRED from slot-state init @ 0x42ABF8 + spawn layout @ 0x42B1C6] */
/* Mirrors orig g_wantedTargetSlotIndex @ 0x004bf51c — .data-init = 0,
 * zero writers across the binary (6 readers verified Ghidra 2026-05-20).
 * Orig's tracked-vehicle audio fires when slot_iter == 0, so the siren
 * source is the player's actor (slot 0). The port previously returned 1,
 * routing the siren onto an opponent AI. */
/* ========================================================================
 * MP CUP (2026-06-22) — self-contained best-of-X series for the "Cup" game
 * mode. Independent of the SP championship (s_cup_schedules / s_race_within_
 * series) to avoid entangling that state machine. Drives a track list, per-
 * position points, optional teams, and routes to the winners/podium screen.
 * ======================================================================== */
static int s_mpcup_active     = 0;
static int s_mpcup_race_count = 0;
static int s_mpcup_current    = 0;   /* 0-based index of the race in progress */
static int s_mpcup_awarded    = 0;   /* points already tallied for this race  */
static int s_mpcup_team_mode  = 0;
static int s_mpcup_tracks[TD5_CUP_MAX_RACES];
static int s_mpcup_points[TD5_MAX_RACER_SLOTS];
static int s_mpcup_team[TD5_MAX_RACER_SLOTS];
/* [CUP TEAM SELECT 2026-06-25] Per-AI-opponent difficulty (0..2) the host set on
 * CHOOSE YOUR TEAM, snapshot at cup_begin so it stays constant across the series.
 * -1 => inherit the global difficulty (human slots, or AI never overridden). */
static int s_mpcup_ai_difficulty[TD5_MAX_RACER_SLOTS];

/* Points by finishing position (0-based). Matches the original cup ladder
 * {15,12,10,5,4,3} @ 0x00463a18. */
static const int k_mpcup_points[6] = { 15, 12, 10, 5, 4, 3 };

static void mpcup_build_track_list(void) {
    int i, n = g_td5.mp_mode_config.cup_race_count, have_cfg = 0;
    if (n < 1) n = 3;
    if (n > TD5_CUP_MAX_RACES) n = TD5_CUP_MAX_RACES;
    s_mpcup_race_count = n;
    for (i = 0; i < n; i++)
        if (g_td5.mp_mode_config.cup_track_indices[i] > 0) { have_cfg = 1; break; }
    for (i = 0; i < n; i++) {
        /* Host-configured list when present, else a rotation from the picked
         * track. The configured list (now set by the cup track-picker) is
         * honored as-is across the full unlocked range incl. migrated TD6 tracks
         * (0..36); the rotation fallback stays on the native racing range
         * (0..18, skipping the drag strip). */
        int t = have_cfg ? g_td5.mp_mode_config.cup_track_indices[i]
                         : (g_td5.track_index + i);
        if (t < 0) t = 0;
        if (have_cfg) { if (t > 36) t = 0; }   /* explicit pick: keep as chosen */
        else          { t %= 19; }             /* rotation: native range only   */
        s_mpcup_tracks[i] = t;
    }
}

void td5_game_mp_cup_begin(void) {
    int i;
    if (g_td5.mp_mode_config.mode != TD5_MP_MODE_CUP) { s_mpcup_active = 0; return; }
    mpcup_build_track_list();
    s_mpcup_current   = 0;
    s_mpcup_awarded   = 0;
    s_mpcup_team_mode = g_td5.mp_mode_config.cup_team_mode;
    for (i = 0; i < TD5_MAX_RACER_SLOTS; i++) {
        s_mpcup_points[i] = 0;
        /* [CUP TEAM SELECT 2026-06-25] Teams + per-opponent difficulty come from
         * the CHOOSE YOUR TEAM screen via the authoritative per-racer-slot arrays.
         * (The legacy team_of_slot[6] only covered net-player slots, and cup_begin
         * runs before the human/AI split is committed, so it cannot resolve AI
         * slots itself.) */
        s_mpcup_team[i]          = g_td5.mp_mode_config.cup_team_of_slot[i];
        s_mpcup_ai_difficulty[i] = g_td5.mp_mode_config.cup_ai_difficulty[i];
    }
    s_mpcup_active = 1;
    TD5_LOG_I(LOG_TAG, "MP CUP begin: races=%d team_mode=%d track[0]=%d",
              s_mpcup_race_count, s_mpcup_team_mode, s_mpcup_tracks[0]);
}

int  td5_game_mp_cup_active(void)     { return s_mpcup_active; }
int  td5_game_mp_cup_current(void)    { return s_mpcup_current; }
int  td5_game_mp_cup_race_count(void) { return s_mpcup_race_count; }
int  td5_game_mp_cup_team_mode(void)  { return s_mpcup_team_mode; }
int  td5_game_mp_cup_has_next(void) {
    return s_mpcup_active && (s_mpcup_current + 1 < s_mpcup_race_count);
}
int  td5_game_mp_cup_points(int slot) {
    return (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) ? s_mpcup_points[slot] : 0;
}
/* [MP CUP RESULTS 2026-06-25] Points EARNED for the race that just finished (this
 * race only), computed the SAME way td5_game_mp_cup_award() tallies them (finish
 * position into k_mpcup_points, DNF -> last). The cumulative cup total is
 * td5_game_mp_cup_points(); the cup results table's POINTS column shows
 * "<this race> (<running total>)". */
int  td5_game_mp_cup_race_points(int slot) {
    int pos;
    if (!s_mpcup_active) return 0;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 0;
    if (s_slot_state[slot].state == 3) return 0;   /* inactive slot */
    pos = td5_game_get_finish_position(slot);       /* 0-based; -1 if DNF */
    if (pos < 0 || pos >= 6) pos = 5;               /* DNF -> last place */
    return k_mpcup_points[pos];
}
int  td5_game_mp_cup_team(int slot) {
    return (slot >= 0 && slot < TD5_MAX_RACER_SLOTS) ? s_mpcup_team[slot] : 0;
}
/* [CUP TEAM SELECT 2026-06-25] Per-AI-opponent difficulty tier (0..2) the host
 * set on CHOOSE YOUR TEAM, or -1 to inherit the global difficulty. Consumed by
 * the in-race SmartAI per-car skill derivation (td5_ai_smart_race_init). */
int  td5_game_mp_cup_ai_difficulty(int slot) {
    if (!s_mpcup_active) return -1;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    return s_mpcup_ai_difficulty[slot];
}
int  td5_game_mp_cup_track(void) {
    if (!s_mpcup_active) return -1;
    if (s_mpcup_current < 0 || s_mpcup_current >= s_mpcup_race_count) return -1;
    return s_mpcup_tracks[s_mpcup_current];
}

/* Tally points by finishing position for the race that just completed. */
void td5_game_mp_cup_award(void) {
    int slot;
    if (!s_mpcup_active || s_mpcup_awarded) return;
    for (slot = 0; slot < TD5_MAX_RACER_SLOTS; slot++) {
        int pos;
        if (s_slot_state[slot].state == 3) continue;   /* inactive slot */
        pos = td5_game_get_finish_position(slot);       /* 0-based; -1 if DNF */
        if (pos < 0 || pos >= 6) pos = 5;               /* DNF -> last place */
        s_mpcup_points[slot] += k_mpcup_points[pos];
        /* [MP CUP RESULTS 2026-06-25] Log per-slot award so the cup results
         * POINTS column ("<this race> (<total>)") can be verified from race.log
         * without a screenshot. */
        TD5_LOG_I(LOG_TAG, "MP CUP slot %d pos=%d +%d pts -> total %d",
                  slot, pos, k_mpcup_points[pos], s_mpcup_points[slot]);
    }
    s_mpcup_awarded = 1;
    TD5_LOG_I(LOG_TAG, "MP CUP race %d/%d points tallied",
              s_mpcup_current + 1, s_mpcup_race_count);
}

void td5_game_mp_cup_advance(void) {
    if (!s_mpcup_active) return;
    if (s_mpcup_current + 1 < s_mpcup_race_count) {
        s_mpcup_current++;
        s_mpcup_awarded = 0;
        TD5_LOG_I(LOG_TAG, "MP CUP advance -> race %d/%d track=%d",
                  s_mpcup_current + 1, s_mpcup_race_count, td5_game_mp_cup_track());
    }
}

/* [NET GAME MODES 2026-07-04] Force the current cup race index (client adopts the
 * host's broadcast value). Clearing s_mpcup_awarded marks the adopted race as not
 * yet tallied so td5_game_mp_cup_award() runs once for it at race end. */
void td5_game_mp_cup_set_current(int idx) {
    if (!s_mpcup_active) return;
    if (idx < 0) idx = 0;
    if (idx >= s_mpcup_race_count) idx = s_mpcup_race_count - 1;
    if (idx != s_mpcup_current) {
        s_mpcup_current = idx;
        s_mpcup_awarded = 0;
        TD5_LOG_I(LOG_TAG, "MP CUP set current -> race %d/%d (net adopt) track=%d",
                  s_mpcup_current + 1, s_mpcup_race_count, td5_game_mp_cup_track());
    }
}

int td5_game_mp_cup_race_finished(void) { return s_mpcup_active && s_mpcup_awarded; }

void td5_game_mp_cup_end(void) { s_mpcup_active = 0; }

/* [MP GAME MODES: TRAFFIC FAIRNESS 2026-06-22] In local split-screen MP the
 * traffic stream is shared across viewports. To keep it fair ("everyone sees the
 * same cars at the same time"), a player's collision must NOT permanently wreck
 * background traffic — a totaled car would become a static obstacle for every
 * viewport even though only one player caused it. With this on, plain traffic
 * takes the hit (free-slide) and then recovers to its deterministic lane; cops
 * and pursued racers are unaffected. Knob TD5RE_MP_TRAFFIC_FAIR=0 disables.
 * Off in single-player (byte-faithful). */
int td5_game_mp_traffic_fair(void) {
    static int knob = -1;
    if (knob < 0) {
        knob = td5_env_flag_on("TD5RE_MP_TRAFFIC_FAIR");   /* default ON */
    }
    return knob && g_td5.split_screen_mode > 0 && g_td5.num_human_players >= 2;
}

/* [TRAFFIC BATTLE 2026-06-28] 1 when the active race is the Traffic Destruction
 * battle mode. The mode is selected on the MP mode-vote screen (split-screen /
 * net) or synthesised for single-player vs AI in td5_game_init_race_session. */
int td5_game_battle_mode_active(void) {
    return g_td5.mp_mode_config.mode == TD5_MP_MODE_TRAFFIC_BATTLE;
}

/* [TRAFFIC BATTLE 2026-06-28, moved here 2026-09-29] Score traffic destruction.
 * A racer (humans + AI, slot < g_traffic_slot_base) that rams a TRAFFIC car
 * (slot >= base) hard enough to cross the NPC-fatal threshold scores one WRECK.
 * Deduped on the victim's broken-down state so each destroyed traffic car counts
 * exactly once: the collision resolver marks the victim broken-down right after
 * this call, so subsequent overlaps see it already broken and don't re-score; a
 * recycled traffic slot clears the flag and can be scored afresh.
 *
 * Lived in td5_arcade.c until the power-ups module was deleted (2026-09-29). It
 * was never a power-up behaviour — it gates on td5_game_battle_mode_active() —
 * so it moved to the module that owns battle mode + the wanted-kill tally. The
 * whole test is a pure function of replicated state (slot indices, impact_mag,
 * broken-down flag) + the process-wide npc_fatal_mag knob, so wreck counts stay
 * bit-identical across lockstep peers. */
void td5_game_battle_note_ram(int aggressor, int victim, int impact_mag) {
    if (!td5_game_battle_mode_active()) return;
    if (aggressor < 0 || aggressor >= g_traffic_slot_base) return;  /* aggressor = racer */
    if (victim   <  g_traffic_slot_base) return;                    /* victim = traffic  */
    if (impact_mag < td5_physics_npc_fatal_mag()) return;           /* fatal hit only    */
    if (td5_ai_actor_is_broken_down(victim)) return;                /* already scored    */
    td5_game_add_wanted_kill(aggressor);
    TD5_LOG_I(LOG_TAG, "battle: slot=%d WRECKED traffic slot=%d (impact=%d) -> wrecks=%d",
              aggressor, victim, impact_mag, td5_game_get_wanted_kills(aggressor));
}

/* [DRAG RACE 2026-06-30] Active when the MP lobby selected the DRAG RACE mode.
 * Mutually exclusive with battle (distinct mode value). Gates the drag-mode
 * gameplay setup (drag_race_enabled on, no AI, optional oncoming traffic) and the
 * option reads in drag_length_level / td5_game_drag_field_size / trf_force_oncoming. */
int td5_game_drag_mp_active(void) {
    return g_td5.mp_mode_config.mode == TD5_MP_MODE_DRAG_RACE;
}

/* ========================================================================
 * [MP DRAG LEAK FIX 2026-10-01] Clear drag state left over from a previous
 * LOCAL split-screen race. Called at the top of race init; also exercised
 * directly by the selftest (mp-drag-leak step).
 *
 * The local-MP drag block in init is a pure SETTER (g_td5.drag_race_enabled = 1)
 * and the only clears lived inside the NET branch and the TRAFFIC BATTLE branch,
 * so a local split-screen DRAG race left the flag at 1 for the rest of the
 * process. Every drag-only override is DERIVED per-tick from that one flag, which
 * is why a single drag race poisoned three things at once:
 *   - drag mode itself  (td5_asset.c drag-strip load + drag placement key off
 *                        game_type == TD5_GAMETYPE_DRAG_RACE)
 *   - MANUAL gearbox    (td5_input.c: want_manual |= g_td5.drag_race_enabled,
 *                        control bit 28 forced every frame)
 *   - LANE ASSIST on    (td5_laneassist.c: la_is_drag runs the aid even when the
 *                        player's own enable is 0)
 * plus the SP-drag traffic block (gated on drag_race_enabled && !drag_mp_active),
 * which hijacked a normal race's traffic settings.
 *
 * Clearing the flag restores all of them at once: none of those paths keeps a
 * clobbered copy of the user's preference, they all re-derive from the flag.
 * game_type goes back to SINGLE_RACE for the same reason the battle block does
 * it — the MP flow never re-runs ConfigureGameTypeFlags, so a stale 9 leaks
 * through on its own.
 *
 * SP is deliberately excluded (split_screen_mode == 0): there every race-type
 * menu entry calls ConfigureGameTypeFlags, whose common reset already clears
 * this. Net is excluded too (it clears both flags on its own path).
 * ======================================================================== */
void td5_game_clear_stale_local_mp_drag(void) {
    if (g_td5.split_screen_mode <= 0 || g_td5.network_active) return;
    if (g_td5.mp_mode_config.mode == TD5_MP_MODE_DRAG_RACE) return;   /* genuinely drag */

    if (g_td5.drag_race_enabled || g_td5.game_type == TD5_GAMETYPE_DRAG_RACE) {
        TD5_LOG_I(LOG_TAG,
                  "InitRace: local MP mode=%d (not drag) — clearing stale drag state "
                  "(drag_race_enabled=%d game_type=%d) [restores AUTO gearbox + lane-assist choice]",
                  g_td5.mp_mode_config.mode, g_td5.drag_race_enabled, (int)g_td5.game_type);
    }
    g_td5.drag_race_enabled = 0;
    if (g_td5.game_type == TD5_GAMETYPE_DRAG_RACE)
        g_td5.game_type = TD5_GAMETYPE_SINGLE_RACE;
}

/* ========================================================================
 * [TRAFFIC BATTLE 2026-06-28] CHECKPOINTS win-condition "chaser"
 *
 * A deadline that creeps forward up the track at a fixed pace. Any racer whose
 * forward progress falls behind it is "caught" — eliminated (marked finished
 * where it stands so it stops scoring and the race-completion latch counts it).
 * This makes the mode a balance of crashing for points vs. keeping moving: stop
 * to farm wrecks too long and the deadline runs you down. Self-contained (does
 * NOT use the SP-only P2P checkpoint timer, which split-screen forces off), so
 * it works identically in solo and split-screen. The winner is still whoever
 * wrecked the most (results sort by WRECKS).
 * ======================================================================== */
static int chase_lead_spans(void) {
    int v = td5_env_int("TD5RE_BATTLE_CHASE_LEAD", 120, 0, 100000);   /* spans the deadline starts behind */
    return v;
}
static int32_t chase_pace_q8(void) {
    int sps = td5_env_int("TD5RE_BATTLE_CHASE_SPS", 12, 1, 200);  /* deadline speed, spans per second */
    return (int32_t)(((int64_t)sps * 256) / 30);   /* 24.8 spans per 30Hz tick */
}
/* Cumulative forward progress (spans) of a racer slot — laps folded in so it is
 * monotonic on both point-to-point and circuit tracks. */
static int32_t battle_racer_progress(int slot, int ring) {
    TD5_Actor *a = td5_game_get_actor(slot);
    if (!a) return 0;
    int lap = td5_game_get_player_lap(slot);
    if (lap < 0) lap = 0;
    int span = a->track_span_normalized;
    if (span < 0) span = 0;
    return (int32_t)((int64_t)lap * ring + span);
}

static void battle_chase_tick(void) {
    if (!s_battle_chase_active) return;
    int ring = td5_track_get_span_count();
    if (ring < 1) ring = 1;
    int base = g_traffic_slot_base;
    if (base < 1) base = 1;
    if (base > TD5_MAX_RACER_SLOTS) base = TD5_MAX_RACER_SLOTS;

    /* Anchor the deadline behind the field on the first tick (spawn spans are
     * now committed). */
    if (s_battle_chase_span == INT32_MIN) {
        int32_t minprog = INT32_MAX;
        for (int i = 0; i < base; i++) {
            if (s_slot_state[i].state == 3) continue;
            int32_t p = battle_racer_progress(i, ring);
            if (p < minprog) minprog = p;
        }
        if (minprog == INT32_MAX) minprog = 0;
        s_battle_chase_span = (int32_t)(((int64_t)(minprog - chase_lead_spans())) << 8);
    }

    s_battle_chase_span += chase_pace_q8();
    int32_t deadline = s_battle_chase_span >> 8;

    for (int i = 0; i < base; i++) {
        if (s_slot_state[i].state == 3) continue;            /* inactive slot   */
        if (s_battle_chase_caught[i]) continue;              /* already caught  */
        if (s_metrics[i].post_finish_metric_base != 0) continue; /* already done */
        if (battle_racer_progress(i, ring) >= deadline) continue;
        /* Caught: eliminate where it stands so the completion latch counts it
         * and it stops being scored (the wreck sweep skips finished racers). */
        s_battle_chase_caught[i] = 1;
        int32_t t = s_metrics[i].cumulative_timer;
        s_metrics[i].post_finish_metric_base = (t > 0) ? t : 1;
        if (s_slot_finish_place[i] == 0) {
            int placed = 0;
            for (int j = 0; j < base; j++)
                if (s_metrics[j].post_finish_metric_base != 0) placed++;
            s_slot_finish_place[i] = placed;   /* includes self -> 1-based */
        }
        TD5_Actor *a = td5_game_get_actor(i);
        if (a) a->finish_time = s_metrics[i].post_finish_metric_base;
        TD5_LOG_I(LOG_TAG, "battle_chase: slot=%d caught by deadline (deadline_span=%d)", i, deadline);
    }
}

/* 1 while the CHECKPOINTS deadline chaser is active (HUD reads this). */
int td5_game_battle_chase_active(void) { return s_battle_chase_active; }

/* Spans a racer is currently AHEAD of the deadline (negative once caught). Large
 * sentinel when the chaser is inactive / not yet anchored. The HUD shows this so
 * each player can see the deadline creeping up. */
int td5_game_battle_chase_gap(int slot) {
    if (!s_battle_chase_active || s_battle_chase_span == INT32_MIN) return 99999;
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return 99999;
    int ring = td5_track_get_span_count();
    if (ring < 1) ring = 1;
    return battle_racer_progress(slot, ring) - (s_battle_chase_span >> 8);
}

/* ========================================================================
 * [TRAFFIC BATTLE FINISH TIMER 2026-08-05] First-finisher countdown.
 *
 * The moment any racer completes the race, arm a fixed countdown; when it elapses,
 * force every still-racing slot finished so the normal race-completion latch fires
 * and the battle ends (winner = most wrecks). Works in solo and split-screen, any
 * battle win condition. Sim-tick driven (lockstep-safe). Complements the CHECKPOINTS
 * chaser, which anchors on the SLOWEST car; this one triggers off the FASTEST.
 * ======================================================================== */
static int battle_finish_secs(void) {
    return td5_env_int("TD5RE_BATTLE_FINISH_SECS", 60, 0, 3600);   /* 0 = disabled */
}

static void battle_finish_timer_tick(void) {
    int base, i, secs;
    if (!td5_game_battle_mode_active()) return;
    secs = battle_finish_secs();
    if (secs <= 0) return;                         /* knob-disabled */
    if (s_battle_finish_ticks_left == 0) return;   /* already fired this race */

    base = g_traffic_slot_base;
    if (base < 1) base = 1;
    if (base > TD5_MAX_RACER_SLOTS) base = TD5_MAX_RACER_SLOTS;

    /* Arm on the first finisher. */
    if (s_battle_finish_ticks_left < 0) {
        for (i = 0; i < base; i++) {
            if (s_slot_state[i].state == 3) continue;
            if (s_metrics[i].post_finish_metric_base != 0) {   /* someone home */
                s_battle_finish_ticks_left = secs * 30;        /* 30 Hz sim */
                TD5_LOG_I(LOG_TAG,
                          "battle_finish_timer: armed %ds (first racer finished)", secs);
                return;
            }
        }
        return;
    }

    if (--s_battle_finish_ticks_left > 0) return;

    /* Deadline reached: force every still-racing slot finished so the completion
     * latch counts it (mirrors the chaser's finish-marking + the finish flag the
     * latch actually reads). */
    TD5_LOG_I(LOG_TAG, "battle_finish_timer: countdown elapsed — ending battle");
    for (i = 0; i < base; i++) {
        int32_t t;
        if (s_slot_state[i].state == 3) continue;
        if (s_metrics[i].post_finish_metric_base != 0) continue;   /* already done */
        t = s_metrics[i].cumulative_timer;
        s_metrics[i].post_finish_metric_base = (t > 0) ? t : 1;
        s_slot_state[i].companion_1 = 1;                           /* completion latch reads this */
        if (s_slot_finish_place[i] == 0) {
            int placed = 0, j;
            for (j = 0; j < base; j++)
                if (s_metrics[j].post_finish_metric_base != 0) placed++;
            s_slot_finish_place[i] = placed;                       /* includes self -> 1-based */
        }
        {
            TD5_Actor *a = td5_game_get_actor(i);
            if (a) a->finish_time = s_metrics[i].post_finish_metric_base;
        }
    }
}

/* Whole seconds left on the first-finisher countdown, or -1 when unarmed/disabled
 * (HUD reads this to show the "race ends in" clock). */
int td5_game_battle_finish_secs_left(void) {
    if (s_battle_finish_ticks_left <= 0) return -1;
    return (s_battle_finish_ticks_left + 29) / 30;   /* ceil to whole seconds */
}

/* [MP GAME MODES: COP CHASE 2026-06-22] Effective cop slot for cop-chase /
 * wanted mode. Single-player wanted (game_type 8) keeps the player (slot 0) as
 * the cop ramming AI suspects; MP cop chase uses the host-configured cop_slot
 * and makes every OTHER racer a suspect. Returns -1 when not a cop chase.
 * (Returning 0 for SP keeps every existing call byte-identical.) */
int td5_game_cop_chase_cop_slot(void) {
    if (!g_td5.wanted_mode_enabled) return -1;
    if (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE) {
        /* [AI COP 2026-06-23] When the cop is an AI, it occupies the first
         * NON-human slot so every human stays a suspect driving their own car.
         * (Previously the cop_slot default 0 made player 1 the AI cop — the
         * "selected a viper but plays as a cop" report.) frontend_init_race_
         * schedule forces >=1 AI opponent in this mode so the slot exists. The
         * human-cop path keeps the role-screen-picked slot. */
        if (g_td5.mp_mode_config.cop_is_ai) {
            int s = g_td5.num_human_players;
            if (s < 0) s = 0;
            if (s >= TD5_MAX_RACER_SLOTS) s = TD5_MAX_RACER_SLOTS - 1;
            return s;
        }
        int s = g_td5.mp_mode_config.cop_slot;
        if (s < 0 || s >= TD5_MAX_RACER_SLOTS) s = 0;   /* must be a racer slot */
        return s;
    }
    return 0;
}

/* [MP COP CHASE 2026-06-23] Active racer count for an MP cop chase: the human
 * suspects + one AI-cop slot when the cop is an AI. Returns 0 for everything
 * else (SP wanted mode, non-cop-chase) so callers fall back to the faithful
 * 2-slot wanted field. The faithful "slots 2..5 inactive" wanted-mode rule (one
 * player-cop + one AI suspect) does not fit MP cop chase, which needs N human
 * suspects plus an AI cop — without this the AI cop slot was disabled and the
 * cop role fell back onto player 1. */
int td5_game_mp_cop_chase_field(void) {
    int f;
    if (!g_td5.wanted_mode_enabled) return 0;
    if (g_td5.mp_mode_config.mode != TD5_MP_MODE_COP_CHASE)
        return 0;
    /* [NET COP CHASE FIELD 2026-08-20] Net cop chase used to fall through the
     * old `|| network_active` bail and return 0, which collapsed the active
     * field to the faithful 2 (slot activation at td5_game.c:2801, racer count
     * at :2982) -- so a 3+ player net cop chase only ever activated TWO cars.
     * Over the net every racer is a human net player (num_human_players is
     * forced to 1 locally) and cops are drawn from them (net forces
     * cop_is_ai=0), so the active field is exactly the replicated net player
     * count -- identical on every peer, so slot activation stays in lockstep. */
    if (g_td5.network_active) {
        f = td5_net_get_player_count();
    } else {
        f = g_td5.num_human_players + (g_td5.mp_mode_config.cop_is_ai ? 1 : 0);
    }
    if (f < 2) f = 2;
    if (f > TD5_MAX_RACER_SLOTS) f = TD5_MAX_RACER_SLOTS;
    return f;
}

/* [SP COP CHASE FIELD 2026-08-20, PORT ENHANCEMENT] Single source of truth for
 * the cop-chase racer field, so the game-side s_slot_state and the AI-side
 * g_slot_state can never disagree about how many racers exist.
 *
 * MP cop chase is unchanged (td5_game_mp_cop_chase_field: humans + AI cop).
 *
 * SP cop chase was a HARDCODED 2-car field — 1 player-cop + 1 AI suspect —
 * faithful to the original [CONFIRMED @ InitializeRaceActorRuntime 0x00432E60:
 * if (g_selectedGameType != 0) g_racerCount = 2; slots 2..5 disabled @
 * InitializeRaceSession 0x0042AB91]. User request: let the chase have a real
 * field, so the suspect count now follows the same OPPONENTS row /
 * DefaultOpponents that a normal race uses.
 *
 * Bounds: at least 1 suspect (a chase needs something to chase, and
 * OPPONENTS=0 would otherwise leave the cop alone on the track), and the field
 * is capped at the legacy 6-slot layout. That cap is load-bearing, not
 * cosmetic: g_traffic_slot_base only stays 6 while g_racer_count <= 6, and a
 * >6-racer field pushes traffic to slot 16 and force-disables traffic/cops
 * because the cop subsystem is hardwired to the 6+6 layout (see the
 * g_traffic_slot_base assignment in InitRace). OPPONENTS=5 therefore yields a
 * full 6-car chase, which is also the original's maximum grid. */
int td5_game_cop_chase_field(void) {
    if (!g_td5.wanted_mode_enabled) return 0;
    int mp = td5_game_mp_cop_chase_field();
    if (mp > 0) return mp;                       /* MP cop chase: untouched */
    int suspects = g_td5.num_ai_opponents;
    if (suspects < 1) suspects = 1;              /* always at least one suspect */
    if (suspects > TD5_LEGACY_RACE_SLOTS - 1)
        suspects = TD5_LEGACY_RACE_SLOTS - 1;    /* keep the 6+6 layout intact */
    return 1 + suspects;                         /* + the player-cop */
}

/* [MP COP CHASE multi-cop 2026-06-24] True when `slot` is a COP in the active cop
 * chase. SP wanted + AI cop keep the single-cop slot; MP human cop chase reads
 * cop_slot_mask so 2+ split-screen players can all be cops. Returns 0 outside an
 * active cop chase (wanted mode off) — matches cop_chase_cop_slot()'s -1 gate. */
int td5_game_cop_chase_is_cop(int slot) {
    int primary = td5_game_cop_chase_cop_slot();
    if (primary < 0) return 0;                       /* no active cop chase */
    /* [TRAFFIC GATE DRIFT 2026-08-20] Bound by the RUNTIME racer/traffic
     * boundary, not TD5_MAX_RACER_SLOTS. Same drift class as the traffic-wheel
     * gate fix in td5_render_mesh.c: that constant was 6 when these gates were
     * written, but the N-way work bumped it to 16 while g_traffic_slot_base
     * stays 6 for a legacy <=6-racer field — so traffic slots 6..15 aliased
     * into every racer-sized array and passed as cop-chase racers. */
    if (slot < 0 || slot >= g_traffic_slot_base) return 0;
    /* [INFECT 2026-06-25] A converted (arrested-then-infected) suspect is a cop in
     * EVERY cop-chase variant, regardless of the AI-cop / human-cop branch below. */
    if ((s_infected_mask >> slot) & 1u) return 1;
    if (g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE &&
        !g_td5.mp_mode_config.cop_is_ai) {   /* net + local: mask-driven human cop(s) */
        /* Human cop chase: any slot whose mask bit is set is a cop. A 0 mask
         * (e.g. role screen skipped) falls back to the single primary slot. */
        int mask = g_td5.mp_mode_config.cop_slot_mask;
        if (mask != 0) return (mask >> slot) & 1;
    }
    return slot == primary;                          /* SP / AI cop / no mask */
}

/* True when `slot` is a racer SUSPECT (a non-cop racer) in a cop chase. */
int td5_game_cop_chase_is_suspect(int slot) {
    if (td5_game_cop_chase_cop_slot() < 0) return 0;  /* no active cop chase */
    /* [TRAFFIC GATE DRIFT 2026-08-20] ROOT CAUSE of "ramming traffic shows the
     * chase indicator": this returns !is_cop(slot), so with the stale
     * TD5_MAX_RACER_SLOTS (16) bound every TRAFFIC actor in slots 6..15 read as
     * a SUSPECT. The V2V hook (td5_physics_collision.c) passes raw actor
     * slot_index values, so ramming a civilian car ran the whole wanted chain:
     * hit-tick stamp -> chase arrow + WANTED banner, damage-bar drain, and even
     * arrest points. Traffic must never be a cop-chase racer. */
    if (slot < 0 || slot >= g_traffic_slot_base) return 0;
    return !td5_game_cop_chase_is_cop(slot);          /* every non-cop racer */
}

/* [GEARBOX REWORK 2026-08-20] CANONICAL "is this a police car" test — by roster
 * IDENTITY, not by cop ROLE: the TD5 police at 33-36 and the TD6 police cp1..cp4
 * at 46-49. Neither range is player-selectable; both belong to Cop Chase.
 *
 * This is the ONLY definition of those ranges. Before this there were three
 * independent copies: the Cop Chase car-forcing loop below, frontend_car_is_cop()
 * in td5_frontend.c, and (nearly) the physics top-gear fix. All three now route
 * here — leaf modules via td5_race_state.h, the frontend via td5_game.h.
 *
 * The 46-49 pair is also named TD6_COP_FIRST/TD6_COP_LAST in
 * td5_frontend_internal.h because TD6_COP_LAST caps the Cop Chase roster
 * pickers. Those macros are frontend-private so this function cannot use them;
 * instead td5_frontend.c carries a _Static_assert pinning them to 46/49, so
 * editing either side without the other fails the build rather than silently
 * disagreeing. Keep that assert in step if these bounds ever change. */
int td5_game_car_index_is_cop_car(int car_index) {
    return (car_index >= 33 && car_index <= 36) ||
           (car_index >= 46 && car_index <= 49);
}

/* [GEARBOX REWORK 2026-08-20] Roster car index actually driven by `slot`.
 * Mirrors the selection rule used throughout the race-setup path: slot 0 uses
 * the player's pick unless this is a net race (where every slot, including 0,
 * comes from the per-slot AI/roster array). Returns -1 for an out-of-range slot
 * so callers can tell "unknown" from a real index. */
int td5_game_get_slot_car_index(int slot) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    if (slot == 0 && !g_td5.network_active) return g_td5.car_index;
    return g_td5.ai_car_indices[slot];
}

/* [round F FB] The car a slot really DROVE this race: a mid-race swap to a police car (INFECT, the city cop chase's
 * police car for a human cop) is recorded here, so the results tables and logs name the police car instead of the
 * car picked in the menu. Names only: td5_game_get_slot_car_index (the menu / roster car) is unchanged for every
 * sim reader. Cleared at race init and at a city chase start. */
static int s_slot_driven_car[TD5_MAX_RACER_SLOTS];   /* 0 = no swap, else car index + 1 */
void td5_game_note_slot_car_swap(int slot, int car_index) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return;
    s_slot_driven_car[slot] = car_index >= 0 ? car_index + 1 : 0;
}
void td5_game_clear_slot_car_swaps(void) { memset(s_slot_driven_car, 0, sizeof s_slot_driven_car); }
int td5_game_get_slot_driven_car(int slot) {
    if (slot < 0 || slot >= TD5_MAX_RACER_SLOTS) return -1;
    if (s_slot_driven_car[slot] > 0) return s_slot_driven_car[slot] - 1;
    return td5_game_get_slot_car_index(slot);
}

/* [MP COP CHASE results 2026-06-25] True when a cop chase is running — the gate
 * for the dedicated COPS/SUSPECTS results layout and the "CHASE RESULTS" title.
 * [NET GAME MODES 2026-07-04] Now also true over the net (roles, names, colours
 * and arrest stats are all replicated / net-aware), so a network cop chase gets
 * the same cop/suspect results table. SP wanted mode keeps the normal table. */
int td5_game_mp_cop_chase_active(void) {
    return g_td5.wanted_mode_enabled
        && g_td5.mp_mode_config.mode == TD5_MP_MODE_COP_CHASE;
}

int td5_game_get_cop_actor_index(void) {
    return g_td5.wanted_mode_enabled ? td5_game_cop_chase_cop_slot() : -1;
}
/* [CONFIRMED]: g_wantedModeEnabled @ 0x4AAF68 set at InitializeRaceSession */
int td5_game_is_wanted_mode(void) { return g_td5.wanted_mode_enabled; }
/* [COP-CHASE SIREN 2026-06-21] Expose pause-menu state to the audio layer so the
 * cop-chase horn-siren refresh can be suspended while paused, letting it re-arm
 * cleanly on resume (see td5_sound_update_vehicle_looping_state). */
int td5_game_is_pause_menu_active(void) { return s_pause_menu_active; }
/* [GEO FREE ROAM F6-B] sim ticks left in the resume / roam-sprint 3-2-1 freeze (0 = none) */
int td5_game_resume_countdown_ticks(void) { return s_resume_countdown_ticks; }

/* [round G GC item 3] Load the mesh + skins of the parked roam opponents in slots < upto_slot that the session left
 * without them, then their mesh-derived collision envelope (td5_physics_compute_suspension_envelope, the same call
 * the spawn ran: it found no mesh then and left the slot on its cardef box). The cars are parked (state 3) until
 * the race places them, so no sim tick saw the difference. Returns the number of cars loaded. */
int td5_game_roam_load_deferred_cars(int upto_slot)
{
    int s, n = 0;
    uint32_t t0 = td5_plat_time_ms();
    if (!td5_roam_active() || !g_actor_table_base) return 0;
    if (upto_slot > TD5_MAX_RACER_SLOTS) upto_slot = TD5_MAX_RACER_SLOTS;
    for (s = 0; s < upto_slot; s++) {
        TD5_Actor *a;
        if (!s_roam_deferred[s]) continue;
        s_roam_deferred[s] = 0;
        if (!td5_asset_load_vehicle_ex(s_roam_deferred_car[s], s, s_roam_deferred_paint[s], TD5_VEH_LOAD_VISUALS)) {
            TD5_LOG_W(LOG_TAG, "roam: opponent slot %d car %d: mesh + skins failed to load", s, s_roam_deferred_car[s]);
            continue;
        }
        a = (TD5_Actor *)(g_actor_table_base + (size_t)s * TD5_ACTOR_STRIDE);
        td5_physics_compute_suspension_envelope(a, s);
        n++;
    }
    if (n > 0)
        TD5_LOG_I(LOG_TAG, "roam: %d parked opponent car(s) loaded for the race in %u ms", n,
                  (unsigned)(td5_plat_time_ms() - t0));
    return n;
}

int td5_game_roam_deferred_cars(void)
{
    int s, n = 0;
    for (s = 0; s < TD5_MAX_RACER_SLOTS; s++) n += s_roam_deferred[s];
    return n;
}

/* [GEO FREE ROAM F7] The roam racer field: slot 0 (the player) plus `n_ai` AI racers in slots
 * 1..n_ai. A roam session loads its opponents' cars at race init (td5_roam_apply_overrides asks for
 * them) and then PARKS them: every racer slot past the field is disabled (state 3) and the actor
 * count stops at the field, so physics, contacts, render, the tile stream and every other loop
 * stop at slot 0 until a sprint asks for opponents. No-op outside a roam session. Returns the field
 * size actually set (capped by the slots the session loaded). */
int td5_game_roam_set_racer_field(int n_ai)
{
    /* [roam RA] the local humans keep slots 0..humans-1 (state 1, or 0 for a simulated test player:
     * InitRace step for mp_ai_player_mask); the opponents follow them */
    const int humans = td5_roam_humans();
    int i, loaded = g_racer_count;
    if (!td5_roam_active() || !g_actor_table_base) return 0;
    if (loaded > TD5_ROAM_FIELD_MAX) loaded = TD5_ROAM_FIELD_MAX;   /* [round F FB item 4] 6 -> 10 */
    if (n_ai < 0) n_ai = 0;
    if (n_ai > loaded - humans) n_ai = loaded - humans;
    if (n_ai < 0) n_ai = 0;
    for (i = humans; i < TD5_MAX_RACER_SLOTS; i++) {
        s_slot_state[i].state = (uint8_t)(i < humans + n_ai ? 0 : 3);
        s_slot_state[i].companion_1 = 0;
        s_slot_state[i].companion_2 = 0;
        if (i < TD5_ROAM_FIELD_MAX) td5_physics_set_race_slot_state(i, 0);
    }
    g_td5.total_actor_count = humans + n_ai;
    /* [GEO FREE ROAM F8] the ambient traffic pool sits past the racer slots: keep it in the field */
    if (td5_roam_traffic_field_total() > g_td5.total_actor_count)
        g_td5.total_actor_count = td5_roam_traffic_field_total();
    /* [GEO FREE ROAM F10] ...and the cop slots after it */
    if (td5_roam_cops_field_total() > g_td5.total_actor_count)
        g_td5.total_actor_count = td5_roam_cops_field_total();
    TD5_LOG_I(LOG_TAG, "roam: racer field = %d human(s) + %d AI (actors %d, cars loaded for %d)", humans, n_ai,
              g_td5.total_actor_count, loaded);
    return humans + n_ai;
}
/* [COP-CHASE 2026-06-21] 1 during the pre-race countdown (camera-transition timer
 * still running, cars held); 0 once the race is running. Lets the wanted-objective
 * banner hold solid through the countdown instead of burning its display timer. */
int td5_game_is_countdown_active(void) { return g_cameraTransitionActive != 0; }
/* [CONFIRMED @ 0x0043D7C0 AdvanceGlobalSkyRotation]: increments
 * g_wantedTargetTrackerActive (0x004BF500) by 0x400 when not paused. */
void td5_game_advance_sky_rotation(void) {
    if (!s_pause_menu_active) {
        s_wanted_target_tracker += 0x400;
    }
}

/* [CONFIRMED @ 0x004BF500 g_wantedTargetTrackerActive read site in
 * RenderTrackedActorMarker 0x0043cde0] — exposes the marker intensity to
 * the render path. Decays at 0x200/sub-tick and clamps to [0, 0x1000]
 * inside tick_wanted_target_tracker (see td5_game.c:484). */
int32_t td5_game_get_wanted_target_tracker(void) {
    return s_wanted_target_tracker;
}

/* [CONFIRMED @ 0x004bf51c g_wantedTargetSlotIndex] — slot index of the
 * tracked actor used by the cop-chase marker render gate. Orig .data-
 * init = 0 (player slot); no binary writers. */
int td5_game_get_wanted_target_slot(void) {
    /* [MP COP CHASE] The "target slot" is the COP — the racer that must NOT be
     * damaged (td5_ai_wanted_cop_hit gate) and who earns the ram/bust points.
     * SP returns 0 (player-cop), identical to before. */
    int cop = td5_game_cop_chase_cop_slot();
    return cop < 0 ? 0 : cop;
}

void *td5_game_heap_alloc(size_t size) {
    return calloc(1, size);
}

/* ============================================================
 * Engine voice pool assignment (PORT-ONLY)
 *
 * The mixer has 6 engine voices (3 channels each) before the ambient slot
 * range begins, but the port raised TD5_MAX_RACER_SLOTS to 16. Rather than
 * re-laying out the whole slot table (16 x 3 = 48 exceeds even the 44-slot
 * BASE range), the voices go to the cars that matter: every local human, then
 * the nearest remaining racers.
 *
 * Cost control: reassigning a voice may reload that car's WAVs, so this runs on
 * a throttle and steals at most ONE voice per evaluation. Swapping between two
 * cars of the same model is free (td5_sound_voice_holds_car).
 *
 * No-op when the field fits the pool, which is every stock 6-car race — so it
 * cannot perturb the existing scenarios or the `sound` trace golden.
 * ============================================================ */
void td5_game_update_engine_voices(void)
{
    int pool  = td5_sound_voice_pool_size();
    int count = g_racer_count;
    if (count > TD5_MAX_RACER_SLOTS) count = TD5_MAX_RACER_SLOTS;
    if (count <= pool) return;            /* identity assignment already holds */

    int  want[TD5_MAX_RACER_SLOTS];
    int  want_n = 0;
    long long best[TD5_MAX_RACER_SLOTS];
    int  humans = g_td5.num_human_players;
    if (humans > count) humans = count;

    /* Local humans always hold a voice. */
    for (int i = 0; i < humans && want_n < pool; i++) want[want_n++] = i;

    /* Everyone else ranked by squared distance to the NEAREST listener, so a
     * car close to either pane in split screen counts as close. */
    for (int i = 0; i < count; i++) {
        best[i] = -1;
        if (i < humans) continue;
        TD5_Actor *a = td5_game_get_actor(i);
        if (!a || s_slot_state[i].state == 3) continue;
        long long nearest = -1;
        for (int v = 0; v < TD5_MAX_VIEWPORTS; v++) {
            long long dx = (long long)a->world_pos.x - (long long)g_camWorldPos[v][0];
            long long dz = (long long)a->world_pos.z - (long long)g_camWorldPos[v][2];
            long long d2 = dx * dx + dz * dz;
            if (nearest < 0 || d2 < nearest) nearest = d2;
        }
        best[i] = nearest;
    }

    /* Repeated min-scan for the remaining budget: pool is 6, so this is cheaper
     * and far clearer than a real sort. */
    while (want_n < pool) {
        int pick = -1;
        for (int i = humans; i < count; i++) {
            if (best[i] < 0) continue;
            if (pick < 0 || best[i] < best[pick]) pick = i;
        }
        if (pick < 0) break;
        want[want_n++] = pick;
        best[pick] = -1;
    }

    /* A wanted racer without a voice takes one from a voiced racer that is NOT
     * wanted. One steal per call bounds the worst case to a single zip read. */
    for (int w = 0; w < want_n; w++) {
        int racer = want[w];
        if (td5_sound_racer_has_voice(racer)) continue;

        int victim = -1;
        for (int i = 0; i < count && victim < 0; i++) {
            if (!td5_sound_racer_has_voice(i)) continue;
            int wanted = 0;
            for (int k = 0; k < want_n; k++) if (want[k] == i) { wanted = 1; break; }
            if (!wanted) victim = i;
        }
        if (victim < 0) return;                  /* every voice is already wanted */

        int same_car = td5_sound_voice_holds_car(victim, s_racer_car_zip[racer]);
        td5_sound_release_racer_voice(victim);
        if (s_racer_car_zip[racer][0]) {
            td5_sound_load_vehicle_bank(s_racer_car_zip[racer], racer,
                                        (racer < g_td5.num_human_players) ? 1 : 0);
        }
        TD5_LOG_I(LOG_TAG, "engine voice: racer %d -> racer %d%s",
                  victim, racer, same_car ? " (same car, no reload)" : "");
        return;                                  /* one steal per evaluation */
    }
}

/* ============================================================
 * [CITATION-SWEEP 2026-05-21] Phase 1 audit-header refresh
 *
 * The following L3 Ghidra functions are ported (or folded) into
 * this file but were missed by build_confidence_map.py's
 * 2026-05-18 citation scan due to snake_case rename or
 * multi-line comment wraps. Listed here so the next confidence-
 * map run promotes them L3 -> L4 (cited without precision
 * keywords). Per-function audits remain a separate Phase 4 task.
 *
 * Source: re/analysis/l3_triage_2026-05-21.csv +
 *         re/analysis/phase1_manifest_assignment.csv
 *
 *   0x00428D20  InitializeBenchmarkFrameRateCapture  [PORTED 2026-05-24 Tier 5]
 *     Orig (Ghidra-verified 0x00428D20): one-shot HeapAllocTracked(1000000) into
 *     g_benchmarkSampleBuffer + zeroes g_benchmarkSampleCount. Port mirror:
 *     td5_benchmark_init_capture() in td5_benchmark.c; wired from
 *     td5_game_init_race_session under the benchmark_active gate.
 *   0x00428D60  FormatBenchmarkReportText  (density-match, verify in Phase 4)
 *   0x0042D950  ApplyMeshRenderBasisFromWorldPosition  (density-match, verify in Phase 4)
 */

/* ============================================================
 * [PORTED 2026-05-24 Tier 5 — benchmark report parity] (was [ARCH-DIVERGENCE])
 *
 * Three orig functions newly ported into td5_benchmark.c.  Sample
 * capture is now byte-faithful (u32 ring of frame deltas).  Report
 * output remains ARCH-DIVERGENT in *format* (plain text instead of
 * 640x480 24bpp TGA composed by DDraw glyph blits + DXDraw::PrintTGA
 * + DXDecimal -- the source-port surface stack has no equivalent),
 * but the report content (sample count, min/max/avg FPS, per-sample
 * dt) carries the same data orig wrote into the TGA.
 *
 *   0x00428D40  RecordBenchmarkFrameRateSample   -> td5_benchmark_record_sample
 *                                                   (wired from td5_game_update_frame_timing)
 *   0x00428D60  FormatBenchmarkReportText        -> folded into td5_benchmark_write_report
 *                                                   (orig's only caller was the TGA writer)
 *   0x00428D80  WriteBenchmarkResultsTgaReport   -> td5_benchmark_write_report
 *                                                   (wired from RACE->BENCHMARK transition)
 */
