/**
 * td5_types.h -- Shared types for TD5RE source port
 *
 * Consolidates all common data types, fixed-point math, actor struct,
 * enums, and constants from the reverse-engineered headers in re/include/.
 *
 * This header has ZERO platform dependencies -- only C11 standard library.
 */

#ifndef TD5_TYPES_H
#define TD5_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>  /* memcpy: the on-disk mesh link accessors below */

/* ========================================================================
 * Fixed-Point Math
 * ======================================================================== */

/** 24.8 fixed-point shift */
#define TD5_FP_SHIFT            8
#define TD5_FP_ONE              (1 << TD5_FP_SHIFT)       /* 256 */
#define TD5_FP_HALF             (1 << (TD5_FP_SHIFT - 1)) /* 128 */

/** Convert int to 24.8 fixed-point */
#define TD5_INT_TO_FP(x)       ((int32_t)(x) << TD5_FP_SHIFT)

/** Convert 24.8 fixed-point to int (truncating) */
#define TD5_FP_TO_INT(x)       ((int32_t)(x) >> TD5_FP_SHIFT)

/** Convert 24.8 fixed-point to float */
#define TD5_FP_TO_FLOAT(x)     ((float)(x) * (1.0f / 256.0f))

/** Convert float to 24.8 fixed-point */
#define TD5_FLOAT_TO_FP(x)     ((int32_t)((x) * 256.0f))

/** Fixed-point multiply: (a * b) >> 8 */
#define TD5_FP_MUL(a, b)       (((int32_t)(a) * (int32_t)(b)) >> TD5_FP_SHIFT)

/** Fixed-point multiply with rounding: (a * b + 128) >> 8 */
#define TD5_FP_MUL_R(a, b)     (((int32_t)(a) * (int32_t)(b) + TD5_FP_HALF) >> TD5_FP_SHIFT)

/** Fixed-point divide: (a << 8) / b */
#define TD5_FP_DIV(a, b)       (((int32_t)(a) << TD5_FP_SHIFT) / (int32_t)(b))

/* ========================================================================
 * Angle Constants (12-bit, 0-4095 = 0-360 degrees)
 * ======================================================================== */

#define TD5_ANGLE_SHIFT         8           /* accumulator >> 8 = 12-bit display */
#define TD5_ANGLE_FULL          0x1000      /* 4096 = full circle */
#define TD5_ANGLE_HALF          0x0800      /* 180 degrees */
#define TD5_ANGLE_QUARTER       0x0400      /* 90 degrees */
#define TD5_ANGLE_MASK          0x0FFF      /* 12-bit mask */

/* ========================================================================
 * Simulation Constants
 * ======================================================================== */

#define TD5_TICK_ACCUMULATOR_ONE  0x10000   /* one full simulation tick */
#define TD5_MAX_SIM_BUDGET        4.0f     /* max ticks per frame (spiral-of-death cap) */

/** Gravity constants per difficulty */
#define TD5_GRAVITY_EASY        0x05DC      /* 1500 */
#define TD5_GRAVITY_NORMAL      0x076C      /* 1900 */
#define TD5_GRAVITY_HARD        0x0800      /* 2048 */

/** Engine constants */
#define TD5_ENGINE_IDLE_RPM     400
#define TD5_ENGINE_MAX_SLEW_UP  400
#define TD5_ENGINE_MAX_SLEW_DN  200

/* ========================================================================
 * Actor / Race Constants
 * ======================================================================== */

/* [x64 Stage 2] TD5_ACTOR_STRIDE moved to re/include/td5_actor_struct.h, where
 * it is defined AFTER the struct as sizeof(TD5_Actor) so runtime striding
 * tracks the real layout. It cannot live here: TD5_Actor is not in scope, and a
 * frozen 0x388 silently under-strides the pool once the actor grows on x86_64.
 * Include td5_actor_struct.h (after this header) if you need it. */

/* ------------------------------------------------------------------------
 * TD5RE multi-player extension (PORT-ONLY — deliberately NON-faithful).
 * The original binary is hard-capped at 6 racers and 2 viewports
 * (RunRaceFrame @0x42B580 has two hand-written passes; IsLocalRaceParticipantSlot
 * @0x42CBE0 returns slot<2; the mode->count table @0x42C2B0 maxes at 2). None of
 * this is parameterised in the original, so the port deviates freely: up to 9
 * local human players in split-screen and up to 16 total racer slots (humans+AI).
 * Traffic actors follow the racers, so the racer/traffic boundary is now
 * TD5_TRAFFIC_SLOT_BASE (== TD5_MAX_RACER_SLOTS), NOT a hardcoded 6.
 * ------------------------------------------------------------------------ */
#define TD5_MAX_HUMAN_PLAYERS       9       /* up to 9 local split-screen humans */
#define TD5_MAX_RACER_SLOTS         16      /* humans + AI = total racers */
#define TD5_MAX_AI_OPPONENTS        (TD5_MAX_RACER_SLOTS - 1)  /* 15 */
#define TD5_MAX_TRAFFIC_SLOTS       64      /* PORT: raised 6->16->32->64 — dynamic per-player cap (each racer anchors up to 16; pool = ceiling of ~4 fully-separated 16-car bubbles); extra cars reuse the 6 per-track models. MUST match TD5_ACTOR_MAX_TOTAL_SLOTS math in re/include/td5_actor_struct.h */
#define TD5_MAX_TOTAL_ACTORS        (TD5_MAX_RACER_SLOTS + TD5_MAX_TRAFFIC_SLOTS)  /* 32 */
#define TD5_TRAFFIC_SLOT_BASE       TD5_MAX_RACER_SLOTS  /* first traffic slot (was hardcoded 6) */
#define TD5_MAX_VIEWPORTS           9       /* up to 9 split-screen viewports (3x3 grid) */
#define TD5_LEGACY_RACE_SLOTS       6       /* original max racers; legacy/faithful modes keep this grid */

/* [PLAYER NAME LENGTH 2026-09-29] Port-only display-name budget for the PORT's
 * own identity plumbing (MP setup names, the TD5_Profile store, HUD pane
 * labels). 30 usable chars + NUL; the ORIGINAL 15-char fields
 * (TD5_NpcEntry.name below, the high-score tables) are deliberately NOT
 * widened — those are on-disk binary layouts verified against the binary.
 * Profiles persist as INI text (Profile<N>Name = ...), so widening the
 * in-memory field reads every existing <=15-char profile unchanged. */
#define TD5_PLAYER_NAME_MAX         30      /* usable chars, excl. NUL */
#define TD5_PLAYER_NAME_BUF         (TD5_PLAYER_NAME_MAX + 1)

/* Runtime racer/traffic boundary (port-only). == TD5_LEGACY_RACE_SLOTS (6) for
 * legacy <=6-racer races so traffic + the slot-9 cop encounter stay byte-faithful;
 * == TD5_TRAFFIC_SLOT_BASE for >6-racer split-screen fields (traffic/cops forced
 * off there). Set in InitRace once g_racer_count is known. */
extern int g_traffic_slot_base;

#define TD5_GEAR_REVERSE            0
#define TD5_GEAR_NEUTRAL            1
#define TD5_GEAR_FIRST              2

/** Grip clamp ranges */
#define TD5_PLAYER_GRIP_MIN         0x38    /* 56 */
#define TD5_PLAYER_GRIP_MAX         0x50    /* 80 */
#define TD5_AI_GRIP_MIN             0x70    /* 112 */
#define TD5_AI_GRIP_MAX             0xA0    /* 160 */

/** Steering limits */
#define TD5_STEER_MAX               0x18000
#define TD5_YAW_TORQUE_MAX          0x0578

/* ========================================================================
 * Rendering Constants
 * ======================================================================== */

#define TD5_MAX_TRANSLUCENT_BATCHES 510
#define TD5_DEPTH_SORT_BUCKETS      4096
#define TD5_MESH_VERTEX_STRIDE      0x2C    /* 44 bytes */
#define TD5_LIGHTING_MIN            0x40
#define TD5_LIGHTING_MAX            0xFF
#define TD5_UV_SCALE                0.984375f
#define TD5_UV_OFFSET               0.0078125f

/* ========================================================================
 * Track Constants
 * ======================================================================== */

#define TD5_STRIP_SPAN_STRIDE       24      /* bytes per span record */
#define TD5_STRIP_VERTEX_STRIDE     6       /* 3 x int16 per vertex */
#define TD5_STRIP_HEADER_DWORDS     5
#define TD5_MAX_TEXTURE_CACHE_SLOTS 600
#define TD5_TRACK_TEXTURE_DIM       64

/* ========================================================================
 * Save System Constants
 * ======================================================================== */

#define TD5_CONFIG_FILE_SIZE        5351
#define TD5_CUPDATA_FILE_SIZE       12966
#define TD5_CONFIG_XOR_KEY          "Outta Mah Face !! "
#define TD5_CUPDATA_XOR_KEY         "Steve Snake says : No Cheating! "

/* TD5RE divergent CupData overlay (port-only).
 * Original CupData.td5 saves 14 actors via flat memcpy at buf+0x100; each
 * actor stores raw pointers at +0x1B0/+0x1B8/+0x1BC (himodel, tuning,
 * physics) that dangle if .data relocates between save and load. The
 * port appends an overlay after the original 12966-byte payload that
 * persists the 6 racer-slot car_index values, letting the loader
 * re-resolve pointers via the asset registry.
 *
 * Overlay layout at file offset 12966 (= 0x32A6):
 *   +0x00  char  magic[8]   = "TD5RE_v1"
 *   +0x08  int32 car_index[6]   (slot 0 = player, slots 1..5 = AI)
 * Total overlay size: 32 bytes. Extended file size: 12998 bytes.
 *
 * Loader detects format by file size: 12966 = original (legacy), 12998 =
 * extended. Both pass through the same CRC-32 check (CRC domain follows
 * the actual buffer size). */
#define TD5_CUPDATA_OVERLAY_OFFSET  TD5_CUPDATA_FILE_SIZE   /* 0x32A6 */
#define TD5_CUPDATA_OVERLAY_MAGIC   "TD5RE_v1"
#define TD5_CUPDATA_OVERLAY_MAGIC_LEN 8
#define TD5_CUPDATA_OVERLAY_NUM_SLOTS 6
#define TD5_CUPDATA_OVERLAY_SIZE    (TD5_CUPDATA_OVERLAY_MAGIC_LEN + \
                                     TD5_CUPDATA_OVERLAY_NUM_SLOTS * 4)
#define TD5_CUPDATA_EXT_FILE_SIZE   (TD5_CUPDATA_FILE_SIZE + \
                                     TD5_CUPDATA_OVERLAY_SIZE)

/* ========================================================================
 * Network Constants
 * ======================================================================== */

#define TD5_NET_FRAME_MSG_SIZE      0x80    /* 128 bytes per DXPFRAME */
#define TD5_NET_MAX_PLAYERS         6
#define TD5_NET_RING_BUFFER_SIZE    16

_Static_assert(TD5_FP_ONE == 256, "TD5_FP_ONE must remain 24.8 fixed-point one");
_Static_assert(TD5_ANGLE_FULL == 0x1000, "TD5 angle space must remain 12-bit");
_Static_assert(TD5_TICK_ACCUMULATOR_ONE == 0x10000, "TD5 tick accumulator must remain 0x10000");
_Static_assert(TD5_MAX_TOTAL_ACTORS == (TD5_MAX_RACER_SLOTS + TD5_MAX_TRAFFIC_SLOTS),
               "TD5 actor slot constants drifted");

/* ========================================================================
 * Enumerations
 * ======================================================================== */

/** Main game state machine */
typedef enum TD5_GameState {
    TD5_GAMESTATE_INTRO     = 0,
    TD5_GAMESTATE_MENU      = 1,
    TD5_GAMESTATE_RACE      = 2,
    TD5_GAMESTATE_BENCHMARK = 3
} TD5_GameState;

/** Selected game mode */
typedef enum TD5_GameType {
    TD5_GAMETYPE_SINGLE_RACE  = 0,
    TD5_GAMETYPE_CHAMPIONSHIP = 1,
    TD5_GAMETYPE_ERA          = 2,
    TD5_GAMETYPE_CHALLENGE    = 3,
    TD5_GAMETYPE_PITBULL      = 4,
    TD5_GAMETYPE_MASTERS      = 5,
    TD5_GAMETYPE_ULTIMATE     = 6,
    TD5_GAMETYPE_TIME_TRIAL   = 7,
    TD5_GAMETYPE_COP_CHASE    = 8,
    TD5_GAMETYPE_DRAG_RACE    = 9
} TD5_GameType;

/** Weather type */
typedef enum TD5_WeatherType {
    TD5_WEATHER_RAIN  = 0,
    TD5_WEATHER_SNOW  = 1,
    TD5_WEATHER_CLEAR = 2
} TD5_WeatherType;

/** Track layout type */
typedef enum TD5_TrackType {
    TD5_TRACK_CIRCUIT        = 0,
    TD5_TRACK_POINT_TO_POINT = 1
} TD5_TrackType;

/** Difficulty tier */
typedef enum TD5_Difficulty {
    TD5_DIFFICULTY_EASY   = 0,
    TD5_DIFFICULTY_NORMAL = 1,
    TD5_DIFFICULTY_HARD   = 2
} TD5_Difficulty;

/** Vehicle physics mode */
typedef enum TD5_VehicleMode {
    TD5_VMODE_NORMAL   = 0,
    TD5_VMODE_SCRIPTED = 1
} TD5_VehicleMode;

/** Drivetrain type */
typedef enum TD5_DrivetrainType {
    TD5_DRIVE_FWD = 1,
    TD5_DRIVE_RWD = 2,
    TD5_DRIVE_AWD = 3
} TD5_DrivetrainType;

/** Surface type */
typedef enum TD5_SurfaceType {
    TD5_SURFACE_DEFAULT     = 0,
    TD5_SURFACE_DRY_ASPHALT = 1,
    TD5_SURFACE_WET_ASPHALT = 2,
    TD5_SURFACE_DIRT        = 3,
    TD5_SURFACE_GRAVEL      = 4
} TD5_SurfaceType;

/** Span type in STRIP.DAT */
typedef enum TD5_SpanType {
    TD5_SPAN_INVALID        = 0,
    TD5_SPAN_QUAD_A         = 1,
    TD5_SPAN_QUAD_B         = 2,
    TD5_SPAN_TRANSITION_A   = 3,
    TD5_SPAN_TRANSITION_B   = 4,
    TD5_SPAN_QUAD_C         = 5,
    TD5_SPAN_REVERSED_A     = 6,
    TD5_SPAN_REVERSED_B     = 7,
    TD5_SPAN_JUNCTION_FWD   = 8,
    TD5_SPAN_SENTINEL_START = 9,
    TD5_SPAN_SENTINEL_END   = 10,
    TD5_SPAN_JUNCTION_BWD   = 11
} TD5_SpanType;

/** Input bitmask flags */
typedef enum TD5_InputBits {
    TD5_INPUT_STEER_LEFT    = 0x00000001,  /* bit  0 */
    TD5_INPUT_STEER_RIGHT   = 0x00000002,  /* bit  1 */
    TD5_INPUT_THROTTLE      = 0x00000200,  /* bit  9 */
    TD5_INPUT_BRAKE         = 0x00000400,  /* bit 10 */
    TD5_INPUT_RECOVER       = 0x00000800,  /* bit 11 — [CAR BROKE DOWN 2026-07-10]
                                            * PORT-ONLY manual car-recovery request
                                            * (keyboard R / joystick SELECT). Routed
                                            * through control_bits like NET_PAUSE so
                                            * the reposition fires on the SAME lockstep
                                            * round on every peer (net-deterministic);
                                            * the sim edge-detects the merged bit. Free
                                            * bit — no original counterpart. */
    TD5_INPUT_HANDBRAKE     = 0x00100000,  /* bit 20 — original default: Q */
    TD5_INPUT_HORN          = 0x00200000,  /* bit 21 — original default: RCtrl */
    TD5_INPUT_STUNNED       = 0x00200000,  /* same bit triggers state 0x0F */
    TD5_INPUT_GEAR_UP       = 0x00400000,  /* bit 22 — original default: A */
    TD5_INPUT_GEAR_DOWN     = 0x00800000,  /* bit 23 — original default: Z */
    TD5_INPUT_CAMERA_CHANGE = 0x01000000,  /* bit 24 — original default: T */
    TD5_INPUT_REAR_VIEW     = 0x02000000,  /* bit 25 — original default: X */
    TD5_INPUT_NET_PAUSE     = 0x04000000,  /* bit 26 — [S31] net pause latch: held
                                            * while the local pause menu is open in
                                            * a net race; the MERGED bit freezes the
                                            * sim on every machine the same lockstep
                                            * round (no physics consumer reads it) */
    TD5_INPUT_ANALOG_Y_FLAG = 0x08000000,
    TD5_INPUT_PAUSE         = 0x20000000,  /* bit 29 — hardcoded: P */
    TD5_INPUT_ESCAPE        = 0x40000000,  /* bit 30 — hardcoded: Escape */
    TD5_INPUT_ANALOG_X_FLAG = 0x80000000u
} TD5_InputBits;

/** Network message types (DXPTYPE) */
typedef enum TD5_NetMsgType {
    TD5_DXPFRAME            = 0,
    TD5_DXPDATA             = 1,
    TD5_DXPCHAT             = 2,
    TD5_DXPDATA_TARGETED    = 3,
    TD5_DXPSTART            = 4,
    TD5_DXPACK_REQUEST      = 5,
    TD5_DXPACK_REPLY        = 6,
    TD5_DXPSTART_CONFIRM    = 7,
    TD5_DXPROSTER           = 8,
    TD5_DXPDISCONNECT       = 9,
    TD5_DXPRESYNCREQ        = 10,
    TD5_DXPRESYNC           = 11,
    TD5_DXPRESYNCACK        = 12,
    TD5_DXPHEARTBEAT        = 13,  /* [round F FA, proto v3] lockstep liveness + host wait mask */
    TD5_DXPHIST             = 14,  /* [round G GB, proto v8] host -> rejoiner: merged rounds */
    TD5_DXPHISTREQ          = 15   /* [round G GB, proto v8] rejoiner -> host: send rounds from N */
} TD5_NetMsgType;

/** Render state presets */
typedef enum TD5_RenderPreset {
    TD5_PRESET_OPAQUE_ANISO       = 0,  /* Opaque track geometry */
    TD5_PRESET_TRANSLUCENT_LINEAR = 1,  /* Translucent, linear filter */
    TD5_PRESET_TRANSLUCENT_ANISO  = 2,  /* Translucent, aniso filter */
    TD5_PRESET_OPAQUE_LINEAR      = 3,  /* Opaque, linear filter */
    TD5_PRESET_TRANSLUCENT_POINT  = 4,  /* Translucent, point (nearest-neighbour) filter */
    TD5_PRESET_ADDITIVE           = 5,  /* Additive (ONE/ONE) — type-3 tpages: lights, glows */
    TD5_PRESET_SHADOW             = 6,  /* Shadow: translucent, z_test=1, z_write=0, point filter */
    TD5_PRESET_SKY                = 7,  /* Sky dome: opaque, z_test=0, z_write=0, linear filter */
    TD5_PRESET_TRANSLUCENT_LINEAR_HUD = 8, /* HUD: LINEAR filter, alpha_ref=1 to match orig M2DX ALPHAREF=0 */
    TD5_PRESET_ADDITIVE_OVERLAY   = 9,  /* Additive (ONE/ONE), z_test OFF — 2D screen-space additive glow (victory-star pulse HUD). For depth-tested WORLD smoke use TD5_PRESET_ADDITIVE_WORLD. */
    TD5_PRESET_ADDITIVE_GLOW      = 10, /* Additive (ONE/ONE), z_test on, NO alpha test — cop-light strobe marker: lets LINEAR-filtered edges blend into a soft/diffused glow instead of hard alpha-clipped rectangles (orig RenderTrackedActorMarker submit path sets no alpha test) */
    TD5_PRESET_ADDITIVE_WORLD     = 11, /* Additive (ONE/ONE), z_test=LEQUAL z_write=0 — world-space particle smoke that IS occluded by opaque geometry. Orig draws smoke in FlushQueuedTranslucentPrimitives @0x431340 with the OPAQUE preset's z-state still active (ZENABLE on, ZFUNC=LESSEQUAL). Depth gets the -64 NEAR_DEPTH_OFFSET folded in by td5_render_submit_translucent_world so it ties with coplanar opaque geometry. */
    TD5_PRESET_TRANSLUCENT_POINT_ZTEST = 12, /* Same as TD5_PRESET_TRANSLUCENT_POINT (SRCALPHA/INVSRCALPHA, point filter, alpha_ref=1) but z_test=LEQUAL z_write=0 — depth-tested translucent billboard. Used by vehicle brake lights so a nearer car body occludes a farther car's brake light, matching the original's deferred z-tested tail-light flush (RenderVehicleTaillightQuads @0x4011C0 -> FlushQueuedTranslucentPrimitives @0x431340, ZENABLE on, ZFUNC=LESSEQUAL @0x40B070). No polygon_offset (NOT a ground decal). */
    TD5_PRESET_VEHICLE_FADE       = 13, /* [dynamic-traffic] Fading car body: SRCALPHA/INVSRCALPHA blend, LINEAR filter, MODULATEALPHA, z_test=LEQUAL with z_write ON (keeps self-occlusion sane while a whole mesh is semi-transparent), alpha_ref=1 (a fade alpha below 0x80 must NOT be alpha-tested away like TRANSLUCENT_ANISO's 0x80 cutoff would). The original has no per-actor fade (hard span cull only @ 0x0040C2FD); this preset exists solely for the port's GTA-style traffic fade in/out. */
    TD5_PRESET_FOLIAGE_CUTOUT     = 14, /* [foliage occlusion 2026-08-17] Billboard tree/foliage cutout drawn as ALPHA-TESTED OPAQUE with z-write ON, so it correctly occludes (and is occluded by) world geometry -- houses BEHIND a tree no longer paint over it. Blend OFF (no see-through canopy, no order dependence), z_enable/z_write ON, alpha_test ON, alpha_ref 0x80 (the discriminator the backend foliage-AA gate keys on, shared with TRANSLUCENT_ANISO), MODULATEALPHA, LINEAR filter. Replaces the earlier TRANSLUCENT_ANISO billboard promotion whose z-write-OFF alpha blend broke depth ordering. Edge cleanliness (dither merge + alpha-weighted RGB, no black fringe) is handled shader-side in SampleFoliageAA; gated by TD5RE_FOLIAGE_AA. */
    TD5_PRESET_WORLD_CUTOUT       = 15  /* [R15 items 10/11 2026-09-06] NON-billboard type-1 world cutout: a city railing, fence or sign built as ordinary quad geometry. Identical to OPAQUE_LINEAR except alpha_ref 0x01 -> 0x80. MEASURED CAUSE: OPAQUE_LINEAR keeps every LINEAR-interpolated texel whose alpha >= 1/255, and the balustrade page (k_furn_fence_idx, page 46) has a MEDIAN BALUSTER OF 2 TEXELS with 97% of runs <= 3 -- so a one-texel bilinear dilation lifts its coverage from 43% to 69%, the see-through gaps close, and the railing renders as a near-solid panel that OCCLUDES the road and the wall behind it. That is the reported "guardrail clipping over the main road as well as this building"; a validated per-quad SAT pass proved there is NO geometric interpenetration. Testing at 0x80 keeps a 2-texel bar 2 texels wide. Side effect BY DESIGN: 0x80 + (blend OFF, z-write ON) is exactly the backend's foliage-AA discriminator, so these draws also pick up SampleFoliageAA -- which the wrapper comment at d3d12_backend.c already names "foliage/FENCE/sign cutout draws" as its intended set; world fences simply never reached it because they carried alpha_ref 0x01. Gated by TD5RE_R15_WORLD_CUTOUT. */
} TD5_RenderPreset;

/** Mesh primitive dispatch opcodes */
typedef enum TD5_MeshDispatch {
    TD5_DISPATCH_TRISTRIP        = 0,
    TD5_DISPATCH_TRISTRIP_ALT    = 1,
    TD5_DISPATCH_PROJECTED_TRI   = 2,
    TD5_DISPATCH_PROJECTED_QUAD  = 3,
    TD5_DISPATCH_BILLBOARD       = 4,
    TD5_DISPATCH_TRISTRIP_DIRECT = 5,
    TD5_DISPATCH_QUAD_DIRECT     = 6
} TD5_MeshDispatch;

/** Frontend screen indices */
typedef enum TD5_ScreenIndex {
    TD5_SCREEN_LOCALIZATION_INIT   = 0,
    /* Slot 1 REPURPOSED 2026-07-03: dev UI GUIDE style-guide/widget gallery
     * (Screen_UiGuide). Was the original's glyph-positioner dev tool
     * (@0x415030), obsolete since the port renders text via TTF/vector. */
    TD5_SCREEN_UI_GUIDE            = 1,
    TD5_SCREEN_ATTRACT_MODE        = 2,
    /* Slots 3/4 RETIRED 2026-07-03 (screens removed — zero nav edges in the
     * shipped game; boot legals show via td5_fmv_show_legal_screens). Values
     * kept so screen numbering (StartScreen, logs, docs) stays stable;
     * td5_frontend_set_screen redirects them to MAIN_MENU. */
    TD5_SCREEN_LANGUAGE_SELECT     = 3,   /* RETIRED — do not use */
    TD5_SCREEN_LEGAL_COPYRIGHT     = 4,   /* RETIRED — do not use */
    TD5_SCREEN_MAIN_MENU           = 5,
    TD5_SCREEN_RACE_TYPE_MENU      = 6,
    TD5_SCREEN_QUICK_RACE          = 7,
    TD5_SCREEN_CONNECTION_BROWSER  = 8,
    TD5_SCREEN_SESSION_PICKER      = 9,
    TD5_SCREEN_CREATE_SESSION      = 10,
    TD5_SCREEN_NETWORK_LOBBY       = 11,
    TD5_SCREEN_OPTIONS_HUB         = 12,
    TD5_SCREEN_GAME_OPTIONS        = 13,
    TD5_SCREEN_CONTROL_OPTIONS     = 14,
    TD5_SCREEN_SOUND_OPTIONS       = 15,
    TD5_SCREEN_DISPLAY_OPTIONS     = 16,
    TD5_SCREEN_TWO_PLAYER_OPTIONS  = 17,
    TD5_SCREEN_CONTROLLER_BINDING  = 18,
    TD5_SCREEN_MUSIC_TEST          = 19,
    TD5_SCREEN_CAR_SELECTION       = 20,
    TD5_SCREEN_TRACK_SELECTION     = 21,
    TD5_SCREEN_EXTRAS_GALLERY      = 22,
    TD5_SCREEN_HIGH_SCORE          = 23,
    TD5_SCREEN_RACE_RESULTS        = 24,
    TD5_SCREEN_NAME_ENTRY          = 25,
    TD5_SCREEN_CUP_FAILED          = 26,
    TD5_SCREEN_CUP_WON             = 27,
    TD5_SCREEN_STARTUP_INIT        = 28,
    TD5_SCREEN_SESSION_LOCKED      = 29,
    /* [PORT ENHANCEMENT 2026-06] local-multiplayer press-to-join lobby. */
    TD5_SCREEN_MP_LOBBY            = 30,
    /* [S10 net-play UX 2026-06-04] online connection screens. */
    TD5_SCREEN_LAN_MENU           = 31,  /* LAN GAME: host / discover */
    TD5_SCREEN_DIRECT_CONNECT     = 32,  /* DIRECT IP: host / join (IP entry) */
    TD5_SCREEN_NET_NICKNAME       = 33,  /* nickname entry (first net-play visit) */
    /* [MP POSITION SELECT 2026-06-15] local-MP split-screen cell picker (#8):
     * inserted between the name/colour setup (phase 0) and the car grid (phase 1)
     * of the simultaneous car-select flow. Each player picks which split-screen
     * pane they occupy; see Screen_MpPosition. */
    TD5_SCREEN_MP_POSITION        = 34,
    /* [MP GAME MODES 2026-06-22] new multiplayer mode-select pipeline, inserted
     * after the viewport picker (34) and before car selection (20). The host
     * votes/locks a mode (35), everyone configures its options (36); the cup
     * winners/podium (37) shows after the final race of a cup series. */
    TD5_SCREEN_MP_MODE_VOTE       = 35,  /* Screen_MpModeVote   — pick the game mode */
    TD5_SCREEN_MP_MODE_CONFIG     = 36,  /* Screen_MpModeConfig — per-mode options */
    TD5_SCREEN_CUP_WINNERS        = 37,  /* Screen_CupWinners   — final cup standings */
    TD5_SCREEN_MP_COP_ROLES       = 38,  /* Screen_MpCopRoles   — pick cop / suspect  */
    TD5_SCREEN_MP_TEAM_SELECT     = 39,  /* Screen_MpTeamSelect — pick cup team        */
    /* [MP POST-RACE MENU 2026-06-25] Local split-screen post-race menu, buttons-left
     * + description-right (copies the race-type menu format). Two layouts auto-picked
     * at entry: a standard 6-button menu (RACE AGAIN / VIEW REPLAY / BACK TO LOBBY /
     * CAR / GAMEMODE / MAIN MENU) and a cup-between-races 4-button menu (NEXT RACE /
     * VIEW RESULTS / VIEW REPLAY / LEAVE CUP). Shown after MP results in place of the
     * SP high-score flow. Port-only feature. */
    TD5_SCREEN_MP_POST_RACE       = 40,  /* Screen_MpPostRace */
    /* [CHANGELOG 2026-06-25] Scrollable version + changelog screen, reached from
     * a button beside EXIT on the main menu. Port-only; present in dev + release. */
    TD5_SCREEN_CHANGELOG          = 41,  /* Screen_Changelog */
    /* [PENDING TO TEST 2026-06-25] Dev/QA checklist of features awaiting manual
     * testing. Items toggle done (checkmark + strikethrough); an in-game overlay
     * lists everything still untested; the /end routine prunes done items. */
    TD5_SCREEN_PENDING_TEST       = 42,  /* Screen_PendingTest */
    /* [CUP TRACK SELECT 2026-06-25] A fork of the track-select screen (21) for
     * single-player cups: walks the player through choosing one track per race
     * in the cup, one at a time. Shares the Screen_TrackSelection body (also
     * registered at this slot) and runs in multi-pick mode when active. Port-only
     * enhancement — the original always auto-assigned the fixed cup schedule
     * (RE: g_cupDataXorKey @0x00464084, indexed by g_raceWithinSeriesIndex). */
    TD5_SCREEN_CUP_TRACK_SELECT   = 43,  /* Screen_TrackSelection (cup multi-pick) */
    /* [RACE OPTIONS 2026-07-04] Dedicated screen consolidating every per-race
     * option (opponents/traffic/police/difficulty/dynamics + checkpoint timers/
     * power-ups/car toughness/deformation). Opened by the RACE OPTIONS button on
     * track-select; reuses the track-select backdrop. Port-only. */
    TD5_SCREEN_RACE_OPTIONS       = 44,  /* Screen_RaceOptions */
    /* [UI GUIDE 2026-07-03] Companion dev gallery for the MP-specific widgets
     * (two-line buttons, shared confirm modal, HOST pill, accents + vote
     * rings). Reached from UI GUIDE's [1] MP TOOLS row. Port-only dev tool.
     * (Moved 44→45 in the 2026-07-05 bulk merge — 44 went to RACE OPTIONS.) */
    TD5_SCREEN_MP_GUIDE           = 45,  /* Screen_MpGuide (td5_fe_devscreens.c) */
    /* [I18N 2026-07-21] UI-language selector under the OPTIONS hub (English /
     * Spanish es-AR). Port-only — the retired slot 3 (original Language.dll
     * picker) stays retired; this is a fresh screen driving td5_i18n.c. */
    TD5_SCREEN_LANGUAGE_OPTIONS   = 46,  /* Screen_LanguageOptions (td5_fe_menu.c) */
    /* [SELECT CUP PROMOTION 2026-07-27] The cup-tier chooser was an internal
     * sub-state (s_inner_state 6..10) of the RACE TYPE menu (6) — a visually
     * distinct screen that shared screen number 6, so the dev screen-ID badge
     * could not tell them apart. Promoted to its own screen number, sharing the
     * Screen_RaceTypeCategory body the way 43 shares Screen_TrackSelection.
     * APPEND-ONLY: values 0..46 must never be renumbered (StartScreen / logs /
     * inputscripts / docs reference them); new screens go here at 47+. */
    TD5_SCREEN_SELECT_CUP         = 47,  /* Screen_RaceTypeCategory (cup sub-menu) */
    /* [SUB-SCREEN PROMOTION 2026-07-27] Distinct sub-screens that were internal
     * phases/layouts of another screen, promoted to their own numbers so the dev
     * badge / titles / StartScreen treat them as first-class. They SHARE their
     * parent's handler + behaviour (see frontend_effective_screen): 48/49 share
     * Screen_CarSelection (MP setup phase 0 / phase 1), 50 shares Screen_MpPostRace
     * (cup-between layout). APPEND-ONLY — never renumber 0..47. */
    TD5_SCREEN_MP_PROFILE_SELECT  = 48,  /* Screen_CarSelection, MP phase 0 (name/colour setup) */
    TD5_SCREEN_MP_CAR_GRID        = 49,  /* Screen_CarSelection, MP phase 1 (simultaneous grid) */
    TD5_SCREEN_MP_CUP_INTERMISSION = 50, /* Screen_MpPostRace, cup-between "what next" layout */
    TD5_SCREEN_LIGHTING_OPTIONS   = 51,  /* [RT2 P8] Screen_LightingOptions (td5_fe_menu.c) */
    /* [AUTOTRACK R2 item 25] Screen_AutoTrackOptions (td5_fe_race.c) — the
     * TD5RE_AUTOTRACK_* generator knobs, reachable only from track-select while
     * the AUTO-GENERATED slot is the current pick. */
    TD5_SCREEN_AUTOTRACK_OPTIONS  = 52,
    /* [LOW-END PERF 2026-09-12] Screen_PerformanceOptions (td5_fe_menu.c) — the
     * low-end performance toggles + LOW-END PRESET, reached from GRAPHICS OPTIONS
     * via the "PERFORMANCE ->" nav row. */
    TD5_SCREEN_PERFORMANCE_OPTIONS = 53,
    /* [PERF PRESETS 2026-09-29] Screen_PerformanceCustom (td5_fe_menu.c) — the
     * per-knob list that USED to be screen 53. Screen 53 is now the short
     * preset page (AUTO-SELECT / QUALITY / LIGHTING / CUSTOM ->) and this is
     * where its "CUSTOM ->" row lands. */
    TD5_SCREEN_PERFORMANCE_CUSTOM  = 54,
    /* [CHAOS CO-OP 2026-09-29] Screen_ChaosTeams (td5_fe_chaos.c) — seat/role
     * claim board for TD5_MP_MODE_CHAOS_COOP, after MP MODE CONFIG. */
    TD5_SCREEN_CHAOS_TEAMS         = 55,
    /* [GEO GENERATOR 2026-10-07] Screen_GeoGenerator (td5_fe_geo.c) — the OSM
     * map + route builder, entered from SELECT TRACK's "GEOSPATIAL TRACK
     * GENERATOR" row. APPEND-ONLY, like every entry above it: these numbers
     * are referenced by --StartScreen, the logs, the inputscripts and the
     * docs, so a renumber silently redirects all of them. */
    TD5_SCREEN_GEO_GENERATOR       = 56,
    /* [roam QA 2026-10-23] Screen_RoamSetup (td5_fe_geo.c) — the FREE ROAM setup: the geo map in
     * ROAM mode (START pin, TIME OF DAY, TRAFFIC, COPS, TERRAIN HEIGHT, CONFIRM), opened by the
     * track selectors' FREE ROAM entry. Behaves as GEO_GENERATOR (frontend_effective_screen). */
    TD5_SCREEN_ROAM_SETUP          = 57,
    /* [round F FF] Screen_ModsOptions (td5_fe_mods.c): the MODS list (OPTIONS > MODS). */
    TD5_SCREEN_MODS                = 58,
    TD5_SCREEN_COUNT               = 59
} TD5_ScreenIndex;

/* ========================================================================
 * Multiplayer game modes  [MP GAME MODES 2026-06-22]
 * ======================================================================== */

#define TD5_CUP_MAX_RACES 12   /* max tracks in a cup series (matches original
                                * cup schedule length; sentinel-terminated) */

/** Selectable multiplayer game mode (the new mode-vote screen). Maps onto the
 *  existing game_type / ConfigureGameTypeFlags flags at race init rather than
 *  overloading the 0..9 game-type enum. */
typedef enum TD5_MpGameMode {
    TD5_MP_MODE_RACE           = 0,  /* regular race (existing behaviour)            */
    TD5_MP_MODE_CUP            = 1,  /* best-of-X series, points, optional teams     */
    /* [TRAFFIC BATTLE 2026-06-28] Demolition-derby mode: a fixed-pace dynamic
     * ONCOMING traffic stream pours onto the track and every racer scores by
     * DESTROYING traffic cars (no rival racers, no cops). Placement is ignored —
     * the winner is whoever wrecked the most (results sort by WRECKS). Two win
     * conditions (battle_win_condition): MOST WRECKS (run to the track end) or
     * CHECKPOINTS (a deadline that catches up, so you must keep crashing AND keep
     * moving). Listed below CUP. Works in MP split-screen and solo-vs-traffic.
     * PORT-ONLY. */
    TD5_MP_MODE_TRAFFIC_BATTLE = 2,
    TD5_MP_MODE_COP_CHASE      = 3,  /* one designated cop chases the suspects       */
    /* [DRAG RACE 2026-06-30] Lane-change drag strip (level030 stadium), no AI
     * opponents, no track selector (always the drag strip). Options: oncoming
     * TRAFFIC on/off, DISTANCE preset (SHORT/MEDIUM/LONG/EPIC), EXTRA LANES on top
     * of the per-player lanes. Win = race to the finish (standard placement). */
    TD5_MP_MODE_DRAG_RACE      = 4,
    /* [CHAOS CO-OP 2026-09-29] One car per team, many drivers: 4/6/8 LOCAL
     * humans split into 2 teams; every human holds ONE control axis of their
     * team's car and the roles rotate inside the team on track milestones.
     * Local only (never offered while network_active). PORT-ONLY.
     * Plan: docs/plans/CHAOS_COOP_MODE_PLAN.md; module td5_chaos.c. */
    TD5_MP_MODE_CHAOS_COOP     = 5,
    TD5_MP_MODE_COUNT          = 6
} TD5_MpGameMode;

/* [CHAOS CO-OP 2026-09-29] Seat/role vocabulary (td5_chaos.h owns the logic).
 * A SEAT is one human + one controller. Team t (0 = RED, 1 = BLUE) drives racer
 * slot t. A role is a property of the ROW a seat occupies in its team; rotation
 * shifts every seat down one row (row team_size-1 wraps to row 0). */
#define TD5_CHAOS_MAX_SEATS 8
#define TD5_CHAOS_TEAMS     2

typedef enum TD5_ChaosRole {
    TD5_CHAOS_ROLE_NONE     = 0,
    TD5_CHAOS_ROLE_STEER    = 1,  /* both steering directions (team of 2)      */
    TD5_CHAOS_ROLE_LEFT     = 2,  /* left half of the steering axis only        */
    TD5_CHAOS_ROLE_RIGHT    = 3,  /* right half of the steering axis only       */
    TD5_CHAOS_ROLE_PEDALS   = 4,  /* throttle + brake + handbrake (teams of 2-3)*/
    TD5_CHAOS_ROLE_THROTTLE = 5,  /* throttle half of the pedal axis only       */
    TD5_CHAOS_ROLE_BRAKE    = 6   /* brake half of the pedal axis + handbrake   */
} TD5_ChaosRole;

/* What arms a role rotation (then a 3 s countdown runs before the swap). */
typedef enum TD5_ChaosTrigger {
    TD5_CHAOS_TRIGGER_CHECKPOINT = 0, /* P2P: real checkpoint; circuit: quarter lap */
    TD5_CHAOS_TRIGGER_HALF_LAP   = 1, /* P2P: every other checkpoint; circuit: half lap */
    TD5_CHAOS_TRIGGER_LAP        = 2, /* circuit lap crossing                       */
    TD5_CHAOS_TRIGGER_TIME       = 3, /* every chaos_period_secs (only one valid on drag) */
    TD5_CHAOS_TRIGGER_OFF        = 4,
    TD5_CHAOS_TRIGGER_COUNT      = 5
} TD5_ChaosTrigger;

/** Traffic-battle win condition (battle_win_condition). */
typedef enum TD5_BattleWinCondition {
    TD5_BATTLE_WIN_MOST_WRECKS = 0, /* run to track end; most wrecks wins          */
    TD5_BATTLE_WIN_CHECKPOINTS = 1  /* a catch-up deadline eliminates stoppers      */
} TD5_BattleWinCondition;

/** Cop-chase win/lose rule (mode-config screen). */
typedef enum TD5_CopWinCondition {
    TD5_COP_WIN_BUST_ALL     = 0, /* cop wins iff every suspect busted before finish */
    TD5_COP_WIN_MOST_BUSTS   = 1, /* race to finish/timer; most busts decides        */
    TD5_COP_WIN_SUDDEN_DEATH = 2  /* cop wins on first bust; else suspects win        */
} TD5_CopWinCondition;

/** How the cop slot is chosen. */
typedef enum TD5_CopPickMode {
    TD5_COP_PICK_HOST_ASSIGN = 0,
    TD5_COP_PICK_VOLUNTEER   = 1,
    TD5_COP_PICK_RANDOM      = 2
} TD5_CopPickMode;

/** Per-session MP mode configuration. Edited on the mode-config screen by the
 *  host and replicated host->clients in the DXPSTART payload so every peer boots
 *  the same mode + options (lockstep has no state correction — any per-machine
 *  difference here is a guaranteed desync). All fields int32_t for a stable wire
 *  layout. */
typedef struct TD5_MpModeConfig {
    int32_t mode;                 /* TD5_MpGameMode */

    /* --- Cup --- */
    int32_t cup_race_count;                       /* races in the series (best of X) */
    int32_t cup_track_indices[TD5_CUP_MAX_RACES]; /* host-picked track list          */
    int32_t cup_team_mode;                        /* 0 = free-for-all, 1 = teams     */
    int32_t cup_team_count;                       /* number of teams (2..4, team mode)*/
    int32_t team_of_slot[TD5_NET_MAX_PLAYERS];    /* team id per slot (team mode)     */
    int32_t cup_points_scheme;                    /* 0 = classic {15,12,10,5,4,3}     */

    /* --- Cop chase --- */
    int32_t cop_slot;             /* PRIMARY cop slot (lowest set bit of cop_slot_mask
                                   * for human cops; the AI-cop slot when cop_is_ai).
                                   * Kept for single-value readers (marker target,
                                   * head-start reference).                          */
    int32_t cop_pick_mode;        /* TD5_CopPickMode                                */
    int32_t cop_is_ai;            /* 1 = AI drives the cop car                      */
    int32_t cop_ai_difficulty;    /* 0..2 speed/aggression tier for the AI cop      */
    int32_t cop_win_condition;    /* TD5_CopWinCondition                            */
    int32_t suspect_head_start;   /* spans the suspects spawn ahead of the cop      */
    int32_t suspect_debuff_pct;   /* top-speed % applied to suspects (e.g. 70)      */
    /* [MP COP CHASE multi-cop 2026-06-24] Appended at the end (stable wire layout):
     * bit s set = racer slot s is a (human) cop, so 2+ split-screen players can all
     * be cops vs the remaining suspects. 0 => fall back to the single cop_slot.
     * Only consulted on the human-cop path (cop_is_ai == 0); the AI cop keeps the
     * single-slot model. cop_slot stays the lowest set bit (primary). */
    int32_t cop_slot_mask;
    /* [CUP TRACK SELECT 2026-06-25] Number of AI opponents in a cup race. The AI
     * cars earn championship points alongside the humans (td5_game_mp_cup_award
     * tallies every active slot). Appended at the end for a stable wire layout.
     * 0 => humans only. */
    int32_t cup_ai_opponents;
    /* [CUP TEAM SELECT 2026-06-25] Per-racer-slot team for cup team mode, the
     * AUTHORITATIVE source consumed by td5_game_mp_cup_begin (the legacy
     * team_of_slot[6] only covers net-player slots, and cup_begin runs before the
     * human/AI count is committed so it cannot tell humans from AI). Populated on
     * the CHOOSE YOUR TEAM screen for EVERY racer slot: humans mirror their own
     * pick here, the host force-assigns the AI opponents. Appended for a stable
     * wire layout. */
    int32_t cup_team_of_slot[TD5_MAX_RACER_SLOTS];
    /* [CUP TEAM SELECT 2026-06-25] Per-AI-opponent difficulty tier (0=easy,
     * 1=normal, 2=hard) the host sets with the per-opponent skill slider on the
     * CHOOSE YOUR TEAM screen. -1 => inherit the global difficulty. Indexed by
     * racer slot; only AI slots carry a value (human slots stay -1). Drives the
     * in-race SmartAI per-car skill (td5_ai_smart_race_init). Appended for a
     * stable wire layout. */
    int32_t cup_ai_difficulty[TD5_MAX_RACER_SLOTS];
    /* [MP COP CHASE INFECT 2026-06-25] 1 = INFECT mode: when a suspect is
     * ARRESTED it is converted into a COP — its car swapped to a randomly chosen
     * police car (mesh + physics reloaded for that slot) — instead of being
     * permanently parked, so eliminated players keep playing as cops. The round
     * ends once every suspect has been infected. 0 = classic arrest (park). Only
     * consulted for the LOCAL cop-chase path (mode==COP_CHASE && !network).
     * Appended for a stable wire layout. */
    int32_t cop_infect_enabled;
    /* [MP COP CHASE: RANDOM COP 2026-06-25] 1 => skip the manual cop/suspect role
     * screen entirely; the cop(s) are drawn at RANDOM at race start (see
     * td5_game_assign_random_cop). Players pick any car normally and only discover
     * their role when the race begins (the HUD "YOU ARE THE COP / SUSPECT" banner).
     * Only consulted on the human-cop path (cop_is_ai==0, local split-screen).
     * Appended for a stable wire layout. */
    int32_t cop_random;
    /* [TRAFFIC BATTLE 2026-06-28] Dynamic-traffic spawn cadence (ticks @30Hz)
     * forced on for the battle stream. Lower = a denser, faster-refilling target
     * stream. Seeded from TD5RE_BATTLE_SPAWN_PERIOD; replicated host->clients so
     * every peer pours traffic at the identical pace (lockstep). Appended for a
     * stable wire layout. */
    int32_t battle_spawn_period;
    /* [TRAFFIC BATTLE 2026-06-28] Item-box density tier for the battle (0=sparse,
     * 1=normal, 2=dense, 3=mega) — feeds the arcade power-up spacing so a battle
     * is awash with pickups. Replicated for lockstep. Appended for a stable wire
     * layout. */
    int32_t battle_powerup_density;
    /* [TRAFFIC BATTLE 2026-06-28] Win condition: TD5_BattleWinCondition. 0 = MOST
     * WRECKS (run to the track end), 1 = CHECKPOINTS (a deadline that creeps up
     * the track and eliminates any racer it passes — you have to keep crashing
     * but also keep moving). Replicated for lockstep. Appended for a stable wire
     * layout. */
    int32_t battle_win_condition;
    /* [DRAG RACE 2026-06-30] Drag-mode options (mode == TD5_MP_MODE_DRAG_RACE).
     * drag_traffic:     0 = none, 1 = oncoming traffic stream.
     * drag_length:      distance preset 0=SHORT 1=MEDIUM 2=LONG 3=EPIC (feeds
     *                   drag_length_level / td5_game_drag_length_finish_span).
     * drag_extra_lanes: extra road lanes ON TOP of the per-player lanes (the drag
     *                   field is num_human_players + drag_extra_lanes, clamped).
     * Appended at the END for a stable wire layout (lockstep replication). */
    int32_t drag_traffic;
    int32_t drag_length;
    int32_t drag_extra_lanes;
    /* [TRAFFIC BATTLE EVASIVE 2026-07-23] Difficulty option (mode ==
     * TD5_MP_MODE_TRAFFIC_BATTLE). 0 = OFF (traffic drives its normal lines),
     * 1 = ON (traffic actively steers AWAY from the nearest racer so it dodges
     * the player, making it harder to ram). Replicated host->clients for
     * lockstep. Appended at the END for a stable wire layout. */
    int32_t battle_evasive;
    /* [CHAOS CO-OP 2026-09-29] NOTE: the chaos seat table deliberately does NOT
     * live here. This struct is embedded in TD5_NetRaceConfig, a fixed-size wire
     * format (_Static_assert in td5_net.h), and CHAOS CO-OP is local-only, so its
     * config is TD5_ChaosConfig, owned by td5_chaos.c (td5_chaos_commit_config). */
} TD5_MpModeConfig;

/* ========================================================================
 * Vector / Matrix Types
 * ======================================================================== */

/** 3-component vector, 24.8 fixed-point */
typedef struct TD5_Vec3i {
    int32_t x, y, z;
} TD5_Vec3i;

/** 3-component float vector */
typedef struct TD5_Vec3f {
    float x, y, z;
} TD5_Vec3f;

/** 3-component int16 vector (compact directional data) */
typedef struct TD5_Vec3s {
    int16_t x, y, z;
} TD5_Vec3s;

/** 3x3 rotation matrix, row-major float */
typedef struct TD5_Mat3x3 {
    float m[9];
} TD5_Mat3x3;

/** 3x4 render transform (3x3 rotation + translation) */
typedef struct TD5_Mat3x4 {
    float m[12]; /* [0..8] = 3x3 rotation, [9..11] = translation */
} TD5_Mat3x4;

/* ========================================================================
 * Track Data Structures
 * ======================================================================== */

/** STRIP.DAT span record (24 bytes) */
#pragma pack(push, 1)
typedef struct TD5_StripSpan {
    uint8_t  span_type;             /* +0x00 */
    uint8_t  surface_attribute;     /* +0x01 */
    uint8_t  pad_02[2];            /* +0x02 */
    uint16_t left_vertex_index;     /* +0x04 */
    uint16_t right_vertex_index;    /* +0x06 */
    int16_t  link_next;             /* +0x08: forward link / junction */
    int16_t  link_prev;             /* +0x0A: backward link */
    int32_t  origin_x;              /* +0x0C */
    int32_t  origin_y;              /* +0x10 */
    int32_t  origin_z;              /* +0x14 */
} TD5_StripSpan;
#pragma pack(pop)
/* On-disk STRIP.DAT layout: cast in place from the archive buffer
 * (td5_ai_traffic.c). Size is a file-format contract, not an implementation
 * detail. */
_Static_assert(sizeof(TD5_StripSpan) == 24, "TD5_StripSpan must stay 24 bytes (STRIP.DAT record)");

/** STRIP.DAT vertex (6 bytes: 3 x int16) */
#pragma pack(push, 1)
typedef struct TD5_StripVertex {
    int16_t x, y, z;
} TD5_StripVertex;
#pragma pack(pop)
_Static_assert(sizeof(TD5_StripVertex) == 6, "TD5_StripVertex must stay 6 bytes (STRIP.DAT record)");

/** Track probe state (16 bytes, per-wheel or per-body-corner) */
typedef struct TD5_TrackProbe {
    int16_t  span_index;
    int16_t  span_normalized;
    int16_t  span_accumulated;
    int16_t  span_high_water;
    int16_t  contact_vertex_a;
    int16_t  contact_vertex_b;
    int8_t   sub_lane_index;
    uint8_t  _pad_0d;
    int16_t  _pad_0e;
} TD5_TrackProbe;

/* ========================================================================
 * Mesh Resource Structures (PRR format)
 * ======================================================================== */

/* Size of the PRR mesh header ON DISK. A FROZEN LITERAL -- it is a file-format
 * contract and must NOT be written as sizeof(TD5_MeshHeader). The two are equal
 * on i686, which is exactly the trap: on x86_64 the runtime struct below grows
 * (its three pointers widen) while the on-disk record does not. Every size
 * check against file data uses this; only genuinely-runtime sizing uses sizeof.
 * The authority on the on-disk layout is re/tools/mesh_tool.py. */
#define TD5_MESH_DISK_SIZE  0x38u

/** Mesh resource header -- RUNTIME form (on disk: TD5_MESH_DISK_SIZE bytes).
 *
 * [x64 Stage 2] The last three fields used to be `uint32_t *_offset`, holding a
 * file offset when read and an absolute pointer after td5_track_prepare_mesh_
 * resource rebased them IN PLACE. That truncation is the 64-bit-hostile part,
 * and it is the class the compiler cannot see: stuffing a pointer into a
 * uint32_t is valid C on x86_64 and fails silently above 4 GB.
 *
 * They are now real pointers AND renamed. The rename is the load-bearing half:
 * retyping alone catches nothing, because `(T *)(uintptr_t)field` compiles
 * identically whether `field` is an integer or a pointer. Renaming turns every
 * one of the ~30 read sites into a hard error, so the compiler hands over the
 * worklist instead of it being found by debugging wrong geometry.
 *
 * ON i686 THE LAYOUT IS UNCHANGED: reserved_28 becomes runtime_flags at the
 * same +0x28, and three 4-byte pointers still sit at 0x2C/0x30/0x34. So this
 * is inert on the current build -- which is what lets the golden traces prove
 * it. On x86_64 the struct grows and in-place casts over file data must go
 * through an explicit conversion instead (the remaining part of increment 2).
 */
typedef struct TD5_MeshHeader {
    int16_t  render_type;
    int16_t  texture_page_id;
    int32_t  command_count;
    int32_t  total_vertex_count;
    float    bounding_radius;
    float    bounding_center_x;
    float    bounding_center_y;
    float    bounding_center_z;
    float    origin_x;
    float    origin_y;
    float    origin_z;
    /* Was `reserved_28`, unused on disk -- now carries runtime-only bits. This
     * is where the DERIVED-normals flag lives, so that it is no longer smuggled
     * in bit 0 of a pointer (a trick that only worked because the pointer was
     * an integer, and that every non-tag-aware reader silently mis-saw). */
    uint32_t runtime_flags;
    struct TD5_PrimitiveCmd *commands;   /* was commands_offset  @ +0x2C */
    struct TD5_MeshVertex   *vertices;   /* was vertices_offset  @ +0x30 */
    struct TD5_VertexNormal *normals;    /* was normals_offset   @ +0x34 */
} TD5_MeshHeader;

/* runtime_flags bits */
#define TD5_MESH_NORMALS_DERIVED  0x1u   /* `normals` was synthesised by
                                          * td5_track_derive_missing_normals and
                                          * is owned by s_derived_norms, NOT by
                                          * the models blob. */
#define TD5_MESH_VCOL_ALBEDO      0x2u   /* [round H HC] the vertex `lighting`
                                          * words are an authored ARGB albedo /
                                          * tint (free-roam scenery: shop fascias,
                                          * awnings, props on the white page), not
                                          * baked shading: the RT flat base keeps
                                          * them (td5_render_compute_vertex_lighting). */

/* The on-disk contract, asserted only where the runtime struct still mirrors it
 * byte-for-byte. On x86_64 the runtime struct legitimately diverges; the disk
 * side is pinned by TD5_MESH_DISK_SIZE instead. */
#if UINTPTR_MAX == 0xFFFFFFFFu
_Static_assert(sizeof(TD5_MeshHeader) == TD5_MESH_DISK_SIZE,
               "TD5_MeshHeader must still mirror the PRR on-disk header on 32-bit");
_Static_assert(offsetof(TD5_MeshHeader, commands) == 0x2C, "TD5_MeshHeader.commands drifted");
_Static_assert(offsetof(TD5_MeshHeader, vertices) == 0x30, "TD5_MeshHeader.vertices drifted");
_Static_assert(offsetof(TD5_MeshHeader, normals)  == 0x34, "TD5_MeshHeader.normals drifted");
#endif
_Static_assert(offsetof(TD5_MeshHeader, runtime_flags) == 0x28,
               "runtime_flags must stay where reserved_28 was");

/* Byte offsets of the three link fields IN THE ON-DISK RECORD. Fixed by the
 * file format, independent of the runtime struct. */
#define TD5_MESH_DISK_OFF_COMMANDS  0x2Cu
#define TD5_MESH_DISK_OFF_VERTICES  0x30u
#define TD5_MESH_DISK_OFF_NORMALS   0x34u

/* Read one on-disk link word from a mesh record that was cast in place over
 * file data.
 *
 * Why this exists: before the retype, the rebase read the offset straight out
 * of `mesh->commands_offset` -- the same storage it then overwrote with the
 * pointer. That works only while the runtime struct and the disk record have
 * identical layout, i.e. only on i686. Reading the RAW RECORD by byte offset is
 * correct on both, and keeps the truncation confined to parse time.
 *
 * memcpy rather than a cast: the record is at an arbitrary offset inside the
 * models blob, so it is not guaranteed to be 4-byte aligned. */
static inline uint32_t td5_mesh_disk_link(const void *record, unsigned field_off)
{
    uint32_t v;
    memcpy(&v, (const uint8_t *)record + field_off, sizeof v);
    return v;
}

/* Write one on-disk link word. Used by emitters that BUILD a PRR record (the
 * TD6 transcoder) -- they must lay down file offsets at the on-disk positions,
 * not assign through the runtime pointer fields, because the record they are
 * writing is later converted by td5_track_mesh_from_disk, which reads them as
 * offsets. */
static inline void td5_mesh_disk_set_link(void *record, unsigned field_off,
                                          uint32_t value)
{
    memcpy((uint8_t *)record + field_off, &value, sizeof value);
}

/* [x64 Stage 2] RUNTIME span display list -- "a count, then that many meshes".
 *
 * On disk (and in the MODELS.DAT blob) a display-list block is a uint32_t[]:
 * element 0 is the count, then one word per mesh holding a byte offset that
 * relocation rewrites IN PLACE into a truncated pointer. That truncation is
 * the 64-bit-hostile part -- on x86_64 a TD5_MeshHeader* does not fit in a
 * uint32_t, and storing one there is valid C that fails SILENTLY above 4 GB.
 * The compiler cannot find that class of bug, which is why the drag golden
 * (td5_selftest.c, "race-golden-drag") exists to guard this path.
 *
 * The blob keeps its uint32_t layout -- it genuinely cannot change, because
 * td5_track_parser.c's MODELS.DAT format autodetection uses "first DWORD in
 * [1,256]" as the DEFINITION of a valid block. Truncation is therefore
 * confined to parse time, and everything downstream uses this struct.
 *
 * The block type is deliberately a real INTERFACE, not an implementation
 * detail. An earlier attempt used a side table keyed by (display-list, slot)
 * and had to be abandoned: td5_render.c synthesizes a one-entry block on the
 * STACK for the drag finish gantry, which has no such identity, so that design
 * could not represent it and would have silently rendered nothing there.
 *
 * IDENTITY IS LOAD-BEARING. td5_render_mesh.c dedups submitted blocks by
 * POINTER (s_submitted[], the munich-gantry-double-submit fix), and the drag
 * tiling loops re-invoke the renderer on the SAME block as an immutable
 * template while mutating a global z-offset. Blocks handed out by the getters
 * must be stable cached objects -- never freshly built temporaries. */
typedef struct TD5_SpanDisplayList {
    uint32_t          count;    /* number of entries in meshes[] */
    TD5_MeshHeader  **meshes;   /* count real pointers; entries may be NULL */
} TD5_SpanDisplayList;

/** Primitive command (16 bytes) */
typedef struct TD5_PrimitiveCmd {
    int16_t  dispatch_type;
    int16_t  texture_page_id;
    int32_t  reserved_04;
    uint16_t triangle_count;
    uint16_t quad_count;
    uint32_t vertex_data_ptr;
} TD5_PrimitiveCmd;
/* Same dual role as TD5_MeshHeader: vertex_data_ptr is a file offset on disk
 * and an absolute pointer at runtime (written by td5_render_mesh.c/td5_track.c). */
_Static_assert(sizeof(TD5_PrimitiveCmd) == 16, "TD5_PrimitiveCmd must stay 16 bytes (PRR on-disk record)");
_Static_assert(offsetof(TD5_PrimitiveCmd, vertex_data_ptr) == 0x0C, "TD5_PrimitiveCmd.vertex_data_ptr drifted");

/** Mesh vertex (44 bytes, 0x2C stride) */
typedef struct TD5_MeshVertex {
    float    pos_x, pos_y, pos_z;           /* model-space */
    float    view_x, view_y, view_z;        /* view-space (runtime) */
    uint32_t lighting;                       /* intensity byte in low 8 bits */
    float    tex_u, tex_v;                   /* primary UV */
    float    proj_u, proj_v;                /* secondary/projection UV */
} TD5_MeshVertex;

/* Runtime-only twin of TD5_PrimitiveCmd, carrying a REAL vertex pointer.
 *
 * [x64 Stage 3] TD5_PrimitiveCmd is a 16-byte on-disk PRR record, so its
 * `vertex_data_ptr` is a uint32_t. At runtime the renderer resolves that field
 * to an actual vertex address and used to stuff it BACK into the same 32-bit
 * slot -- which truncates on x86_64 and faults the moment a handler
 * dereferences it (observed in clip_and_submit_polygon, RAX = a low-4GB value
 * with the 0x2C TD5_MeshVertex stride).
 *
 * Splitting the runtime form out keeps the disk record frozen while giving the
 * dispatch handlers a pointer of the right width. The resolution logic in
 * prepare_mesh is UNCHANGED -- this type only changes how the already-resolved
 * pointer is carried across the call, so it is inert on i686. */
typedef struct TD5_PrimitiveCmdRT {
    int16_t          dispatch_type;
    int16_t          texture_page_id;
    uint16_t         triangle_count;
    uint16_t         quad_count;
    struct TD5_MeshVertex *vertices;   /* resolved; NULL => use base_verts */
} TD5_PrimitiveCmdRT;

/** Vertex normal (16 bytes) */
typedef struct TD5_VertexNormal {
    float    nx, ny, nz;
    int32_t  visible_flag;
} TD5_VertexNormal;

/* ========================================================================
 * Vehicle Tuning Data
 * ======================================================================== */

/** Vehicle tuning parameter block (pointed to by actor+0x1BC) */
typedef struct TD5_VehicleTuning {
    uint8_t  _pad_00[0x20];
    int32_t  inertia;               /* +0x20 */
    int32_t  suspension_half_travel;/* +0x24 */
    int16_t  front_weight;          /* +0x28 */
    int16_t  rear_weight;           /* +0x2A */
    int16_t  total_weight;          /* +0x2C */
    int16_t  gear_ratios[8];        /* +0x2E: gear 0 (reverse) through gear 7 */
    int16_t  torque_curve[16];      /* +0x3E: sampled every 512 RPM units */
    int16_t  upshift_rpm[8];        /* +0x5E: per-gear upshift threshold */
    int16_t  downshift_rpm[8];      /* +0x6E: per-gear downshift threshold */
    int16_t  spring_rate;           /* +0x7E: suspension stiffness */
    int16_t  damping_rate;          /* +0x80: velocity damping */
    int16_t  damping_rate2;         /* +0x82: position-proportional damping */
    int16_t  travel_limit;          /* +0x84: max deflection */
    int16_t  contact_force_k;       /* +0x86: contact force multiplier */
    int16_t  steering_sensitivity;  /* +0x88 */
    int16_t  high_speed_drag;       /* +0x8A */
    int16_t  low_speed_drag;        /* +0x8C */
    int16_t  brake_front;           /* +0x8E */
    int16_t  brake_rear;            /* +0x90 */
    int16_t  engine_redline;        /* +0x92 */
    int16_t  speed_limiter;         /* +0x94 */
    uint8_t  drivetrain_type;       /* +0x96: 1=FWD, 2=RWD, 3=AWD */
    uint8_t  _pad_97;
    int16_t  brake_balance;         /* +0x98 */
    int16_t  rear_grip_modifier;    /* +0x9A: handbrake grip scale */
    int16_t  tire_slip_threshold;   /* +0x9C */
    uint8_t  _pad_9e[4];
    int16_t  suspension_rest_height;/* +0xA2 */
    uint8_t  _pad_a4[4];
    int16_t  traffic_stiffness;     /* +0xA8: traffic suspension override */
} TD5_VehicleTuning;

/* ========================================================================
 * Actor Struct (0x388 bytes)
 *
 * Full layout defined in re/include/td5_actor_struct.h.
 * This is a forward declaration for module APIs. The complete struct
 * is too large to duplicate here; modules that need field-level access
 * should include td5_actor_struct.h from re/include/.
 * ======================================================================== */

typedef struct TD5_Actor TD5_Actor;

/* ========================================================================
 * Save Data Structures
 * ======================================================================== */

/** Game options block (7 dwords, from Config.td5 offset 0x04) */
typedef struct TD5_GameOptions {
    int32_t circuit_laps;           /* 0-3 -> 2/4/6/8 laps */
    int32_t checkpoint_timers;      /* 0=Off, 1=On */
    int32_t traffic;                /* 0=Off, 1=On */
    int32_t cops;                   /* 0=Off, 1=On */
    int32_t difficulty;             /* 0=Easy, 1=Normal, 2=Hard */
    int32_t dynamics;               /* 0=Arcade, 1=Simulation */
    int32_t collisions_3d;          /* 0=Off, 1=On */
} TD5_GameOptions;

/** NPC high-score entry (32 bytes)
 *  Field layout verified against binary defaults at 0x4643B8. */
#pragma pack(push, 1)
typedef struct TD5_NpcEntry {
    char     name[16];              /* player name up to 15 chars (null at +0x0F) [CONFIRMED @ 0x4140A8] */
    int32_t  score;                 /* race time in game ticks (30fps) for types 0/1/4, points for type 2 */
    int32_t  car_id;                /* car identifier (low byte used for name lookup) */
    int32_t  avg_speed;             /* average speed in raw internal units */
    int32_t  top_speed;             /* top speed in raw internal units */
} TD5_NpcEntry;
#pragma pack(pop)

/** NPC high-score group (164 bytes) — one per track, 26 total.
 *  Header byte selects score column type:
 *    0 = "TIME"  (MM:SS.cc)     1 = "LAP" (MM:SS.cc)
 *    2 = "PTS"   (integer)      4 = "TIME" (MM:SS.mmm) */
typedef struct TD5_NpcGroup {
    int32_t      header;
    TD5_NpcEntry entries[5];
} TD5_NpcGroup;

/* ========================================================================
 * Network Protocol Structures
 * ======================================================================== */

/** DXPFRAME message (128 bytes on wire) */
typedef struct TD5_NetFrame {
    uint32_t msg_type;              /* always 0 */
    uint32_t control_bits[6];       /* per-slot input bitmask */
    float    frame_delta_time;      /* host's normalized dt */
    uint32_t sync_sequence;         /* [proto v3] the lockstep ROUND this frame is for, both directions */
    /* [round F FA, proto v3] host->all: slots the host has dropped from the lockstep as of this round
     * (their bits are 0 from here on, on every peer). client->host: 0. */
    uint32_t dropped_mask;
    uint32_t flags;                 /* [proto v3] TD5_NETFRAME_F_* */
    /* [round F FA, proto v7] pause-menu race action (TD5_NET_ACTION_*): client->host =
     * this player's pending request; host->all = the action EVERY peer applies at this
     * round (restart / back to lobby / end race), with action_arg = the new race seed
     * for a restart. Rides the lockstep, so it is re-sent until delivered. */
    uint32_t action;
    uint32_t action_arg;
    /* [round G GB, proto v8] host->all: slots catching up to rejoin the race (HUD only). */
    uint32_t rejoin_mask;
    /* [round G GB, proto v8] client->host: this player's inputs for rounds in_first ..
     * in_first + in_count - 1 (input delay: an input sampled at round R is for round
     * R + delay, so up to delay + 1 rounds are unconfirmed and ride every re-send).
     * sync_sequence stays the round whose broadcast the client waits for. */
    uint32_t in_first;
    uint32_t in_count;
    uint32_t in_bits[8];
    uint8_t  _reserved[32];
} TD5_NetFrame;
#define TD5_NETFRAME_IN_MAX    8u   /* in_bits capacity: input delay <= 7 */
#define TD5_NETFRAME_F_RESEND  0x1u /* this datagram is a retransmission (stats only) */

/** DXPROSTER message (56 bytes on wire) */
typedef struct TD5_NetRoster {
    uint32_t msg_type;              /* always 8 */
    uint32_t player_ids[6];
    uint32_t active_flags[6];
    uint32_t host_id;
} TD5_NetRoster;

/* WIRE CONTRACT -- both structs are cast in place from received packet buffers
 * (td5_net.c) and sent by sizeof(). Every member is fixed-width with no
 * pointers, so the layouts are identical on 32- and 64-bit builds; these
 * asserts keep it that way, since neither struct is inside a pack(1) region
 * and the property is currently unenforced. A member added here silently
 * changes the protocol. */
_Static_assert(sizeof(TD5_NetFrame)  == 128, "TD5_NetFrame is a wire format -- size must not change");
_Static_assert(sizeof(TD5_NetRoster) == 56,  "TD5_NetRoster is a wire format -- size must not change");

/* ========================================================================
 * Utility: Integer square root (for tire slip circle)
 * ======================================================================== */

static inline int32_t td5_isqrt(int32_t x) {
    if (x <= 0) return 0;
    int32_t r = 0, b = 0x40000000;
    while (b > 0) {
        if (x >= r + b) {
            x -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
        b >>= 2;
    }
    return r;
}

/* ========================================================================
 * CRC-32 (standard polynomial, used by save system)
 * ======================================================================== */

/** Compute CRC-32 over a buffer. Init=0xFFFFFFFF, final XOR=0xFFFFFFFF. */
uint32_t td5_crc32(const uint8_t *data, size_t len);

/* ========================================================================
 * 12-bit angle helpers (full circle = 0x1000)
 * ======================================================================== */

/** Map a raw 12-bit angle/difference into the signed range [-0x800, +0x7FF]
 *  (the classic TD5 centre-shift unwrap ((x - 0x800) & 0xFFF) - 0x800; note
 *  x == 0x800 maps to -0x800, matching the original register dance). */
static inline int32_t td5_angle12_signed(int32_t x)
{
    return ((x - 0x800) & 0xFFF) - 0x800;
}

/** Signed shortest-path delta between two 12-bit angles (a - b), with the
 *  16-bit truncation every original call site performs first. */
static inline int32_t td5_angle12_delta(int32_t a, int32_t b)
{
    return td5_angle12_signed((int32_t)(uint16_t)((uint16_t)a - (uint16_t)b));
}

#endif /* TD5_TYPES_H */
