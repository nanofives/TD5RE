/* td5_replay.h -- full ghost-state "View Replay" recorder (PORT-ONLY).
 *
 * WHY THIS EXISTS
 * ---------------
 * The legacy "View Replay" re-SIMULATES the race: it records only the two
 * player-input control DWORDs per frame (td5_input.c) and, on playback,
 * restores the per-race RNG seed and re-feeds those inputs, hoping the whole
 * sim (physics + AI branch picks + dynamic traffic spawn) re-runs identically.
 * In practice it drifts -- floating-point accumulation over thousands of ticks,
 * traffic spawn cadence coupled to exact tick/cooldown reproduction, and any
 * stray shared-rand()/frame-rate coupling make the replay "not the race I just
 * drove" (opponents and traffic diverge).
 *
 * WHAT THIS DOES INSTEAD
 * ----------------------
 * Record the ACTUAL per-tick transform of EVERY actor (player, AI opponents,
 * AND traffic) into a memory buffer during the real race. On "View Replay",
 * DISABLE the sim (AI, physics, dynamic-traffic spawn) entirely and POSE each
 * actor straight from the recorded buffer. Traffic is not spawned by logic --
 * its exact per-tick visibility (alpha) is recorded and re-applied manually.
 * Because nothing is re-simulated, the replay cannot deviate.
 *
 * Memory-only (matches the original M2DX, which never persisted replays). The
 * buffer survives between the recorded race ending and the "View Replay" race
 * starting exactly like the legacy input buffer does (both are process-lifetime
 * statics); no disk file is written.
 *
 * Gated by TD5RE_GHOST_REPLAY (cached, default ON). "0" disables the recorder
 * and the pose path, falling back to the legacy input re-sim replay.
 *
 * LIFECYCLE (driven from td5_game.c InitRace + the sub-tick loop):
 *   normal race init  -> td5_replay_begin_record()
 *   each live sub-tick -> td5_replay_record_tick(sim_tick)   (end of tick)
 *   View Replay init   -> td5_replay_begin_playback()
 *   each live sub-tick -> td5_replay_pose_tick(sim_tick)     (in place of sim)
 */
#ifndef TD5_REPLAY_H
#define TD5_REPLAY_H

#include <stddef.h>
#include <stdint.h>

/* 1 when the ghost recorder/pose path is enabled (TD5RE_GHOST_REPLAY != "0").
 * Cached + logged once on first read. The tick loop uses this to choose
 * pose-from-buffer vs run-the-sim on a replay. */
int  td5_replay_ghost_enabled(void);

/* Start a fresh recording for the race about to run. Clears any previous
 * buffer and captures the actor count. No-op when ghost replay is disabled. */
void td5_replay_begin_record(void);

/* [roam F8b] stop recording and free the buffer (a race that offers no View Replay: free roam). */
void td5_replay_discard(void);

/* Switch to playback for a "View Replay" race. Keeps the buffer recorded by the
 * preceding race. No-op when ghost replay is disabled or nothing was recorded. */
void td5_replay_begin_playback(void);

/* Snapshot every actor's transform for `sim_tick` into the buffer. Called once
 * per LIVE sub-tick at end of tick, only while recording. */
void td5_replay_record_tick(uint32_t sim_tick);

/* Pose every actor from the recorded snapshot for `sim_tick` (clamped to the
 * last recorded tick if the replay runs longer than the recording). Called once
 * per LIVE sub-tick in place of the AI/physics sim, only while playing back. */
void td5_replay_pose_tick(uint32_t sim_tick);

/* 1 while a recording is in progress (recorder armed and not yet capped). */
int  td5_replay_is_recording(void);

/* Number of live sub-tick frames captured in the current buffer. */
int  td5_replay_frame_count(void);

/* [roam F8b] bytes the record buffer holds right now (capacity, not frames used). It grows by doubling
 * (all actor slots every tick: ~4.4 KB a tick with roam's 30 slots), so a long session's private bytes
 * step up with it; the roam traffic soak takes it out of its leak verdict. */
size_t td5_replay_buffer_bytes(void);

/* 1 once `sim_tick` has reached/passed the last recorded frame, i.e. the replay
 * has played back everything that was captured. pose_tick clamps (freezes) on
 * the final pose past this point, so the caller uses this to END the replay
 * (fade out to results) instead of sitting frozen -- important for recordings
 * cut short by END RACE NOW, which never reach a natural finish. Always 0 when
 * nothing was recorded. */
int  td5_replay_playback_at_end(uint32_t sim_tick);

/* [REPLAY WRECK SMOKE 2026-07-22] Recorded per-actor wreck/damage state for the
 * frame posed on the current tick, so the render loop can reproduce the wreck
 * plume + tiered damage smoke that the (skipped) sim would normally drive.
 * Both return 0 outside a ghost replay / for an out-of-range slot. */
int  td5_replay_actor_broken(int slot);       /* 1 = broken-down that frame */
int  td5_replay_actor_smoke_tier(int slot);   /* 0..3 damage smoke tier      */

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_replay_world_shift(int32_t sx, int32_t sz);

/* ===================================================================================================
 * [round F FB item 1] VIEW REPLAY of a FREE-ROAM race (TD5RE-only; plan docs/plans/ROUND_F_FB_replays.md).
 *
 * A separate recorder for a roam session: frames are written only while the city race is RACING or
 * FINISHED, indexed by ticks since GO (a new GO starts a new recording), each frame keeps the world
 * origin it was taken in (rebase-safe: posing adds rec_origin - cur_origin) and only the slots on the
 * road (racers always, traffic / cops with alpha > 0: up to 40 slots). Storage is a chain of chunks.
 * Playback is a new session on the same route (td5_roam_handoff_rearm): the race flow runs as usual and,
 * from its GO on, every actor is posed from frame k after td5_roam_race_tick. Roam traffic / cops take
 * alpha, parked, light bar and siren from the posed frame. Knob TD5RE_ROAM_REPLAY (default 1).
 * =================================================================================================== */
int  td5_replay_roam_enabled(void);          /* TD5RE_ROAM_REPLAY != 0 (cached, logged once) */
void td5_replay_roam_begin_record(void);     /* roam race init (not a replay): clears, arms; frames start at GO */
void td5_replay_roam_begin_playback(void);   /* roam race init of a View Replay: keeps the frames */
void td5_replay_roam_session_end(void);      /* the roam session ended: recording / playback off, frames kept */
void td5_replay_roam_record_tick(void);      /* end of every live sim tick (after td5_roam_race_tick) */
void td5_replay_roam_pose_tick(void);        /* playback: every live sim tick after td5_roam_race_tick */
int  td5_replay_roam_playing(void);          /* 1 while a roam replay session runs */
int  td5_replay_roam_posing(void);           /* 1 once playback has posed its first frame (the race's GO) */
int  td5_replay_roam_available(void);        /* 1 when a finished recording can be played (menus) */
int  td5_replay_roam_at_end(void);           /* playback past the last frame (or the race never started) */
int  td5_replay_roam_frames(void);           /* frames recorded */
/* posed-frame answers for the roam traffic / cop slots; -1 = not playing (ask the live state) */
int  td5_replay_roam_alpha(int slot);        /* 0 = not on the road this frame */
int  td5_replay_roam_glow(int slot);         /* the cop light bar intensity, 0 = off */
int  td5_replay_roam_siren(int slot);        /* 1 = pursuing (siren) */
/* Street replay camera for view `view` following `slot`: 1 = a trackside shot (eye world-fixed, look-at
 * the car), eye / target 24.8 WORLD; 0 = use the chase camera. Knob TD5RE_ROAM_REPLAY_CAM: 0 chase only, 1 side shot (round F FB), 2 TV corners + kerbs (round G GE, default). */
int  td5_replay_roam_camera(int view, int slot, int eye[3], int target[3]);
int  td5_replay_roam_camera_take_cut(int view);   /* 1 once when the shot changed: no glide from the last pose */
/* [round G GE] PLACE-frame 24.8 position of `slot` in recorded frame k (the TV camera reads the path ahead); 0 = absent */
int  td5_replay_roam_place_pos(int k, int slot, int64_t p[3]);

typedef struct {
    int    frames;              /* frames recorded (ticks since GO)                         */
    int    played;              /* frames posed in the current / last playback              */
    size_t bytes;               /* bytes held (frame table + snapshot chunks)               */
    long   snaps;               /* slot snapshots stored                                    */
    int    max_slots;           /* most slots stored in one frame                           */
    int    rec_rebases;         /* origin changes inside the recording                      */
    int    play_rebases;        /* origin changes seen while posing                         */
    uint32_t rec_hash;          /* FNV of every racer's PLACE-frame position, every frame   */
    uint32_t play_hash;         /* the same over the posed actors (after the tick)          */
    long   play_mismatch;       /* audited frames whose place-frame positions differed       */
    long   audited;             /* posed frames audited (the tick after each pose)          */
    uint32_t audit_rec_hash;    /* the recorded hashes of the audited frames (= play_hash)  */
    long   cam_shots;           /* trackside shots cut to                                   */
    long   siren_frames;        /* recorded frames with a pursuing cop on the road          */
    int    traffic_max;         /* most traffic + cop slots on the road in one frame        */
    long   tile_missing;        /* posed ticks with slot 0 over a road tile not resident    */
    long   glow_answers;        /* playback: light-bar answers > 0 given (the renderer asks) */
    long   siren_answers;       /* playback: siren answers > 0 given (the sound mixer asks)  */
    int    go_serial;           /* the race GO the recording belongs to                     */
} TD5_ReplayRoamStats;
void td5_replay_roam_stats(TD5_ReplayRoamStats *out);
/* the posed actors' place-frame hash for the frame just posed: called after the tick (td5_game.c) */
void td5_replay_roam_audit_tick(void);

/* ===================================================================================================
 * [round F FB item 2] TIME TRIAL GHOST (TD5RE-only; plan docs/plans/ROUND_F_FB_time_trial.md).
 *
 * The best run of a time-trial route is slot 0's frames of the roam recorder above, saved as
 * routes/tt/<id>.ghost (place frame + the world origin per frame, so it is rebase-safe). The next run
 * shows it every race tick (frame k = ticks since GO) through ONE parked roam traffic slot (a time trial
 * has no traffic). That actor gets the ghost pose only inside the actor render pass and is restored right
 * after it, so no sim pass (collision, slipstream, AI sight, ...) can ever see it; td5_roam_traffic_parked
 * / _alpha keep answering "parked, invisible" for every other reader, and the two render sites (car mesh +
 * shadow) ask td5_replay_ghost_render_alpha and draw it translucent with the player's car mesh.
 * Knob TD5RE_ROAM_TT_GHOST (default 1).
 * =================================================================================================== */
#define TD5_GHOST_ALPHA 128
int  td5_replay_tt_ghost_enabled(void);                 /* TD5RE_ROAM_TT_GHOST */
int  td5_replay_ghost_save(const char *path);        /* slot 0 of the current recording -> file; frames written, 0 = none */
int  td5_replay_ghost_load(const char *path);        /* file -> memory; frames, 0 = none / bad file */
void td5_replay_ghost_clear(void);
void td5_replay_ghost_pose_tick(void);               /* after td5_roam_race_tick (td5_game.c), self-gated */
int  td5_replay_ghost_render_alpha(int slot);        /* -1 = not the ghost slot; else the alpha to draw it with */
int  td5_replay_ghost_slot(void);                    /* the slot the ghost is posed in this frame, -1 = none */
/* The borrowed actor holds the ghost pose ONLY between these two (td5_render_actors_for_view), so no sim pass can
 * read it: during the sim ticks it is the parked car it was. */
void td5_replay_ghost_render_begin(void);
void td5_replay_ghost_render_end(void);
int  td5_replay_ghost_reserved(int slot);            /* 1 inside the render pass for the ghost's slot */
typedef struct {
    int    loaded;            /* frames in memory */
    int    posed;             /* frames posed this run */
    int    slot;              /* the borrowed slot, -1 none */
    long   same;              /* posed frames whose place position = the player's this run */
    double max_gap_m;         /* largest ghost-player distance this run (metres) */
    long   skipped;           /* ticks with no parked slot to draw it in (no pose) */
    long   reborrows;         /* [round G GE] times traffic took the borrowed slot and another parked one was borrowed */
} TD5_ReplayGhostStats;
void td5_replay_ghost_stats(TD5_ReplayGhostStats *out);

#endif /* TD5_REPLAY_H */
