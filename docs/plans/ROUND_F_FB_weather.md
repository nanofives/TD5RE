# Round F FB feature 5: WEATHER in the city (rain, wet roads) (TD5RE-only)

## Goal
A free-roam session can run in RAIN: rain falling in every pane, wet roads (the existing wet-road sheen in raster
and ray-traced lighting), less grip on the road for every car, the AI, traffic and cops driving for it, and rain
audio. Chosen in the roam setup. The wet state is ONE flag every reader asks, the ray tracer's roam feed included.

## What exists today (master @ 86b0798e + FB features 1-4)
- **The weather value.** `g_td5.weather` (`TD5_WeatherType`: RAIN 0, SNOW 1, CLEAR 2) is set once per race init
  from the host level's LEVELINF +0x28 (td5_game.c InitRace step 14a, `td5_vfx_init_weather`). A free-roam session
  inherits its host level's value: CLEAR today (`weather init type=2` in every roam row).
- **Its readers.** td5_vfx.c (128 rain particles per view, `td5_vfx_get_weather_type`), td5_sound.c (the rain
  ambient through that accessor), td5_render.c ~3524 (fog on for any weather but CLEAR), td5_render_mesh.c ~739
  (the wet-road sheen: `td5_light2_wet_roads() && weather != CLEAR`, 0.35 raster, `TD5RE_RT_WETROAD_STRENGTH` 0.06
  under RT) and ~903 (rain forces headlights under a dark sky), td5_physics.c `phys_snow_grip_boost` (SNOW only).
- **Ray tracing.** td5_rt.c already classes the roam road pages WETROAD when RT is on (`TD5RE_RT_ROAM_MATERIALS`,
  rt ~1310). The WETROAD material is matte; its sheen comes from the shader wet boost, which gets the same `wet`
  value td5_render_mesh.c computes. So the RT feed already reads the flag through that one value: td5_rt.c and the
  DXR wrapper are NOT touched by this feature.
- **Grip.** The original has no weather term in grip (rain tracks drive like dry ones). The port's only weather
  grip term is the SNOW boost. Roam AI corner speed is `sqrt(a_lat * R)` (`TD5RE_ROAM_AI_ALAT` 5.5 m/s2, braking
  5.5); roam traffic uses `TD5RE_ROAM_TRAFFIC_ALAT` 2.8 / brake 3.0; the cops have their own pursuit profile.
- **Rain splashes** on the ground were dropped on purpose (td5_vfx.c ~1498, 2026-06-03): not brought back.

## Design
1. **One flag.** New `int td5_weather_roads_wet(void)` next to `td5_vfx_get_weather_type` (td5_vfx.c, declared in
   td5_vfx.h): 1 when `g_td5.weather == TD5_WEATHER_RAIN` and the session asks for wet roads (roam: the WEATHER row;
   strip: unchanged rule, see 5). td5_render_mesh.c's `wet` term, the grip term, the roam AI / traffic / cops speed
   profiles and the selftest all call it; nothing else tests `g_td5.weather` for wetness. The RT path keeps getting
   the wet value from td5_render_mesh.c as today.
2. **Setting it in roam.** The roam overrides (`td5_roam_apply_overrides`, run at session start and again after the
   mode setup) set `g_td5.weather` from the session's WEATHER choice before InitRace step 14a reads LEVELINF; step
   14a keeps the LEVELINF value outside roam and takes the roam choice inside it. CLEAR stays the default, so a
   session that does not pick RAIN is byte-identical to today.
3. **The option.** WEATHER row (CLEAR / RAIN) on the FREE ROAM setup screen (`TD5_RoamFreePrefs`, td5_fe_geo.c),
   so the whole session (free drive and its races) is wet or dry; the SPRINT / CIRCUIT screen shows it read-only
   ("WEATHER: RAIN (FREE ROAM)"). A race does not switch weather mid-session: the vfx buffers, fog and lights are
   set up at race init, and RACE AGAIN / VIEW REPLAY keep the session's weather. Quick Race's city entry follows
   the RACE OPTIONS weather if one exists there, else CLEAR (to check). Knob `TD5RE_ROAM_WEATHER` (0 clear, 1 rain)
   for rows and testing.
4. **Wet grip (PORT-ONLY).** In `phys_surface_grip`, after the snow boost: on wet roads, full-grip surfaces keep
   `TD5RE_RAIN_GRIP` percent (default 85) of their grip; slippery surfaces (already < 0x100) keep the same share.
   Integer math on the q8 value, so it stays tick-exact. Free roam only at first (`td5_roam_active()`); strip rain
   tracks stay byte-faithful unless Mariano wants them wet too (decision below).
5. **The drivers.** Roam AI `a_lat` and `a_brake`, roam traffic `a_lat` / `a_brake` and the cops' pursuit
   profile scale by the same grip share while `td5_weather_roads_wet()`, read at race / session start (one
   multiply where each profile is built), so the field brakes earlier and corners slower instead of sliding off.
6. **What the player sees and hears.** Rain particles in every split-screen pane (`td5_vfx_init_weather(RAIN)`
   already sizes per view), the rain ambient (td5_sound.c, unchanged), the wet sheen on the roam road ribbons
   (raster 0.35, RT 0.06), fog: the roam fog (`rr_first_draw_fog`, grey 0x5A5E66) wins over the host level's,
   so rain only darkens it (`TD5RE_ROAM_RAIN_FOG_RGB`, a darker grey). Headlights: the existing dark-sky rule.
7. **Replays.** The recorder stores nothing new: weather is per session, and a replay plays in the session that
   recorded it. The TT ghost file stays weather-blind; the TT best stays per route (a wet best can be beaten dry;
   to decide: a separate best per weather would change the route id).

## Knobs
`TD5RE_ROAM_WEATHER` (0/1, default 0 = the setup's choice), `TD5RE_RAIN_GRIP` (50..100, 85; 100 = wet looks only),
`TD5RE_ROAM_RAIN_FOG_RGB`.

## What could break
Sim determinism (grip change: integer only, rows 3x with tick hashes; the rain particles use the render-rate
random sequence, not the sim's, to confirm); the AI / traffic / cops finish and stuck verdicts with less grip;
frame time with 128 particles per pane in 4-pane split screen; the strip rain tracks (Paris etc.) must stay
byte-identical (a strip rain row's hash before and after); the RT wet sheen strength on roam road pages.

## Test rows
`f-fb-rain-free` (free-roam drive in rain: particles active in the pane, `td5_weather_roads_wet()` 1, the wet term
reaching the road draws, frame time against the dry row), `f-fb-rain-race` (the smoke AI sprint in rain: every
racer finishes, none stuck, the player's time slower than dry by the grip share's order, 3x tick hashes),
`f-fb-rain-off` (`TD5RE_RAIN_GRIP=100`: the race's tick hash equals the dry row's: looks only), `f-fb-rain-split`
(2 panes, rain in both), plus a strip rain-track row's hash unchanged, and the v12 / replay / tt / cc / roam smoke
rows once. One RT row (allowed again) at minimum graphics + RT on, to see the sheen on roam road pages in a frame
dump.

## Decisions for Mariano
1. Rain grip on the strip's rain tracks too, or the city only (default: city only, strip byte-faithful).
2. TT best times: one per route (default) or one per route and weather.
3. Snow in the city as well (the SNOW grip and particles exist), or rain only (default: rain only).

## Out of scope
Changing weather during a session; puddles, splashes, wipers, wet tyre spray; netplay; td5_rt.c / DXR changes.

## As built (2026-12-04)
- Defaults until Mariano answers: rain grip in the city only, one best per route AND weather, rain only.
- The flag: `td5_weather_roads_wet()` (td5_vfx.c) = weather not CLEAR, the rule the wet-road sheen always used, so
  strip rain / snow tracks draw as before. `td5_weather_grip_pct()` = `TD5RE_RAIN_GRIP` (85) in a free-roam session
  in RAIN, else 100. td5_render_mesh.c's wet term, physics grip, roam AI / traffic / cops profiles, the best-time
  keys and the roam fog read these two; td5_rt.c and the DXR wrapper are untouched.
- The session: `td5_roam_session_weather()` (td5_roam_mode.c) from the FREE ROAM WEATHER row
  (`TD5_RoamFreePrefs.weather`) or `TD5RE_ROAM_WEATHER`; the roam overrides and InitRace step 14a take it instead of
  the host level's LEVELINF (CLEAR, so a DRY session is byte-identical to before).
- The option: WEATHER (DRY / RAIN) on the FREE ROAM setup panel (slot 3, TERRAIN HEIGHT moved to slot 4). The city
  race panel (SPRINT / CIRCUIT) has no free slot (7 of 7 used): its title reads "RACE IN THE CITY: RAIN" instead.
  The geo map's city race starts a session with the same FREE ROAM preference.
- Rain drops: the LEVELINF density zones are keyed by track span and the city has none: a RAIN session targets
  `TD5RE_ROAM_RAIN_DENSITY` (96 of 128) drops per pane through the same +1-per-tick ramp; the vfx keeps buffers for
  2 panes only (the original's limit), so panes 3+ of a split screen get no drops.
- Grip: integer `g * pct / 100` after the snow boost in `phys_surface_grip`. AI, traffic and cops multiply their
  `a_lat` / `a_brake` by the same share when their knobs are read (race start / session start).
- Best times: `routes/<name>.rain.best`, and the time trial id mixes a weather byte when wet (dry ids unchanged).
- Rows: f-fb-rain-free (roam 1), f-fb-rain-race (roam 6), f-fb-rain-off (roam 6, grip forced 100: its tick hash
  equals roam-sprint-ai-smoke's), f-fb-rain-split (roam 18): `wx_check` adds wet every tick, session weather RAIN,
  drops live in pane 0 (and pane 1 with 2 humans), the grip share as asked. f-fb-voice-steal (strip, 1 + 9 AI,
  police on, 100 s): mid-race engine-voice steals counted, live audio buffers never above the race start's, the
  sirens switched on at the start stay on through every steal.
