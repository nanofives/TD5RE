/**
 * td5_sound.h -- Sound playback, vehicle audio, ambient, CD
 *
 * Two-tier architecture:
 *   DXSound (M2DX.dll): 44 base + 44 duplicate buffer slots, WAV streaming, CD
 *   TD5 Sound Manager: per-vehicle banks, spatial audio, Doppler, RPM-to-pitch
 *
 * Original functions (EXE-side):
 *   0x440A30  UpdateVehicleLoopingAudioState
 *   0x440AB0  StartTrackedVehicleAudio
 *   0x440AE0  StopTrackedVehicleAudio
 *   0x440B00  UpdateVehicleAudioMix
 *   0x441A80  LoadVehicleSoundBank
 *   0x441C60  LoadRaceAmbientSoundBuffers
 *   0x441D50  ReleaseRaceSoundChannels
 *   0x441D90  PlayVehicleSoundAtPosition
 *   0x414640  LoadFrontendSoundEffects
 *
 * DXSound API (M2DX.dll):
 *   DXSound::Environment, Create, Destroy
 *   DXSound::Load, Remove, Play, Stop, Modify, ModifyAll
 *   DXSound::CDPlay, CDStop, CDSetVolume
 *   DXSound::StreamPlay, StreamStop
 */

#ifndef TD5_SOUND_H
#define TD5_SOUND_H

#include "td5_types.h"

/* ========================================================================
 * Constants
 * ======================================================================== */

#define TD5_SOUND_MAX_BASE_SLOTS        44
#define TD5_SOUND_MAX_DUP_SLOTS         44
#define TD5_SOUND_TOTAL_SLOTS           88
#define TD5_SOUND_DUP_OFFSET            44  /* duplicate range starts here */

#define TD5_SOUND_MAX_RACE_VEHICLES     6
#define TD5_SOUND_CHANNELS_PER_VEHICLE  3   /* Drive, Rev/Reverb, Horn */
#define TD5_SOUND_VEHICLE_SLOT_END      18  /* 6 * 3 */

#define TD5_SOUND_AMBIENT_SLOT_BASE     18  /* 0x12 */
#define TD5_SOUND_AMBIENT_COUNT         19  /* slots 18-36 */
#define TD5_SOUND_TRAFFIC_SLOT_BASE     37  /* 0x25 */

#define TD5_SOUND_FRONTEND_SFX_COUNT    10

#define TD5_SOUND_FREQ_22050            0x5622  /* 22050 Hz native sample rate */
#define TD5_SOUND_SIREN_FADE_FULL       0x1000
#define TD5_SOUND_ENGINE_STOPPED        99

/* Horn volume table gear indices */
#define TD5_SOUND_HORN_VOL_DEFAULT      10
#define TD5_SOUND_HORN_VOL_GEAR1        90
#define TD5_SOUND_HORN_VOL_GEAR2        80
#define TD5_SOUND_HORN_VOL_GEAR3        60
#define TD5_SOUND_HORN_VOL_GEAR4        40
#define TD5_SOUND_HORN_VOL_GEAR5        20

/* Audio distance scale factor (world-to-audio-units, ~0.001817) */
#define TD5_SOUND_DISTANCE_SCALE        0.001817f

/* Doppler constants (from float globals at 0x45d5f4..0x45d798) */
#define TD5_SOUND_DOPPLER_EPSILON       1.0f        /* 0x45d5f4 */
#define TD5_SOUND_DOPPLER_VEL_SCALE     4.0f        /* 0x45d650 */
#define TD5_SOUND_DOPPLER_VEL_OFFSET    4096.0f     /* 0x45d604 */
#define TD5_SOUND_DOPPLER_ZERO          0.0f        /* 0x45d624 */
#define TD5_SOUND_DOPPLER_MAX           2.0f        /* 0x45d6d8 */
#define TD5_SOUND_DOPPLER_PITCH_SCALE   0.074074f   /* 0x45d798 */
#define TD5_SOUND_DOPPLER_PITCH_BASE    1.0f        /* 0x45d794 */
#define TD5_SOUND_REPLAY_DIST_SCALE     0.5f        /* 0x45d5d0 */

/* Siren base frequency */
#define TD5_SOUND_SIREN_FREQ            0x5622

/* ========================================================================
 * Module API
 * ======================================================================== */

int  td5_sound_init(void);
void td5_sound_shutdown(void);
void td5_sound_tick(void);

/* --- Race sound lifecycle --- */
int  td5_sound_init_race_resources(void);
void td5_sound_release_race_channels(void);

/* --- Vehicle audio --- */
void td5_sound_update_vehicle_looping_state(int actor_index);
/* [S7 2026-07-10 event inversion] Read-and-clear: caller applies the
 * sky-rotation-tracker advance once per frame instead of td5_sound.c
 * calling td5_game_advance_sky_rotation() directly (see td5_race_state.h). */
int  td5_sound_take_sky_rotation_advance_request(void);
void td5_sound_start_tracked_vehicle_audio(int actor_index);
void td5_sound_stop_tracked_vehicle_audio(void);
/* [POLICE rewrite] Per-frame: drive the distance-attenuated siren from the
 * nearest actively-chasing traffic cop (gated by the POLICE option). */
void td5_sound_update_police_siren(void);
int  td5_sound_siren_voice_count(void);   /* [roam G3] live multi-voice siren voices (0 = legacy/none) */
int  td5_sound_toggle_siren(void);      /* cop-chase siren on/off toggle (port enh.) */
int  td5_sound_siren_is_enabled(void);  /* query siren toggle state (any cop on) */
int  td5_sound_toggle_cop_siren(int slot); /* per-cop siren toggle (local MP cop chase) */
int  td5_sound_cop_siren_is_on(int slot);
void td5_sound_dup_stats(long *frames, long *shared_pair_frames);   /* [round I IB item 3] mix frames / base+dup slot pairs on ONE voice, process totals */
long td5_sound_bank_reloads(void);   /* [round F FB] engine-voice banks loaded mid-race (voice steals), process total */  /* query ONE cop's siren state (arrest gate) */
/* [round F FB item 3] a city cop chase starts after race init: every cop slot's siren on now (AI cops too) */
void td5_sound_cop_chase_sirens_on(void);
void td5_sound_cop_siren_set(int slot, int on);
/* [REGULAR-CAR HORN — PORT ENHANCEMENT] Honk a regular car's Horn.wav (slot
 * i*3+2). The original never played a per-car horn (bit 0x200000 was siren +
 * cheat only — RE @ 0x00440a30/0x00441a80); this triggers the port's existing
 * (previously dead) horn-playback block. Call on a horn-key press edge from a
 * non-cop car. actor_index is the race-vehicle slot 0..5. */
void td5_sound_play_horn(int actor_index);
/* [SELECTABLE HORNS — PORT ENHANCEMENT] Swap just the horn slot of a vehicle
 * bank so a racer sounds a horn its car archive does not ship (see td5_horns.h).
 * `vehicle_index` is the race-vehicle slot 0..5; `wav`/`zip` are an asset entry
 * name and its companion archive path. MUST be called after the bank load for
 * that vehicle. Returns 1 when the override took, 0 when it was rejected or the
 * sound failed to load (the racer then keeps its car's own horn). */
int  td5_sound_override_horn(int vehicle_index, const char *wav, const char *zip);
/* Play a horn sample in the frontend, for the horn picker. Rate-limited to one
 * sample per TD5RE_HORN_PREVIEW_MS (default 1000) and cut to a single shared
 * slot, so two previews can neither overlap nor be spammed. Returns 1 if the
 * sample started, 0 if it was swallowed by the limiter or failed to load --
 * callers still commit the selection either way. */
int  td5_sound_preview_horn(const char *wav, const char *zip);
/* Cut any in-flight preview and release its buffer. Call when leaving the
 * picker, changing screen, or starting a race. Safe to call when idle. */
void td5_sound_stop_horn_preview(void);
void td5_sound_update_audio_mix(void);
/* Engine voice pool (PORT-ONLY). The mixer owns only
 * TD5_SOUND_MAX_RACE_VEHICLES * TD5_SOUND_CHANNELS_PER_VEHICLE slots before the
 * ambient range begins, so a >6-car field cannot give every racer its own
 * channels. These let the caller decide WHICH racers hold the pool. */
int  td5_sound_racer_has_voice(int racer);
int  td5_sound_voice_pool_size(void);
void td5_sound_release_racer_voice(int racer);
int  td5_sound_voice_holds_car(int racer, const char *car_zip);
/* `vehicle_index` is a RACER slot; claims/reuses a voice. Returns 0 (quietly)
 * when the pool is full — that racer stays silent. */
int  td5_sound_load_vehicle_bank(const char *car_dir, int vehicle_index, int is_reverb_vehicle);

/* --- Ambient --- */
int  td5_sound_load_ambient(void);
void td5_sound_update_ambient(void);

/* --- Positional one-shots --- */
void td5_sound_play_at_position(int base_slot, int volume, int pitch,
                                const int32_t *pos, int num_variants);

/* --- Frontend SFX --- */
int  td5_sound_load_frontend_sfx(void);
void td5_sound_play_frontend_sfx(int sfx_id);

/* --- CD audio --- */
void td5_sound_cd_play(int track);
void td5_sound_cd_stop(void);
void td5_sound_cd_set_volume(int volume);

/* --- Master volume --- */
void td5_sound_set_sfx_volume(int volume);
void td5_sound_set_music_volume(int volume);
void td5_sound_set_radio_volume(int volume);   /* internet-radio output volume 0-100 */

/* --- State accessors (fed by camera / physics / game modules) --- */
void td5_sound_set_listener_pos(int viewport, int32_t x, int32_t y, int32_t z);
void td5_sound_set_skid_intensity(int viewport, int intensity);
void td5_sound_set_gear_state(int vehicle, int gear);
void td5_sound_set_race_end(int ended);
void td5_sound_set_sfx_muted(int muted);
void td5_sound_set_paused(int paused);

/* [GEO FREE ROAM F9b] World-origin rebase: the roam world frame moved by (-sx, -sz) world units,
 * so every stored WORLD position gets (sx, sz) added (24.8 values FP_SCALE(sx)). Called only by
 * td5_roam_rebase.c at the top of a sim tick; never on a strip race. */
void td5_sound_world_shift(int32_t sx, int32_t sz);

#endif /* TD5_SOUND_H */
