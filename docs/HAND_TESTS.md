# Hand tests

What only a person can judge: looks, feel, sound, two machines, a real pad. Everything a selftest row, audit or hash
already proves is NOT here (see the pending list's `auto` rows and docs/plans/ROUND_H_HD_triage.tsv).

**How to run.** From the game folder: `hand_test.bat list` shows every entry with its minutes; `hand_test.bat <n>`
boots entry n straight into its situation (windowed, intro skipped, no menu walking); `hand_test.bat <n> --show`
prints the plain `td5re.exe` command it runs. Close the window when done (the logs flush on a clean exit). Audio and
your graphics settings stay as in your td5re.ini unless the entry is about graphics.

**CORE: 24 entries, about 30 minutes (one sitting). OPTIONAL: 21 entries, about 37 minutes.** The entries are grouped so each group reuses what is already built:
the auto-track seeds build once each (the first launch of a seed takes a few seconds more), then Moscow, the other
shipped tracks, the city, netplay. Round F / G pending rows each entry covers are listed at the end (they are marked
`covered` in the pending list).

**Adding entries (later rounds).** Add a `### ` entry in this exact form to the section it belongs to, in CORE only if the CORE total stays at 30 minutes or less:

    ### <short name>   (about N min)
    Launch: <one command from the game folder: td5re.exe --flags, optionally preceded by set TD5RE_X=1 &&>
    Do: <at most 3 short steps>
    Expect: <one sentence, something visible in under a minute>
    If wrong: <the knob that restores the old behaviour>

A plain `td5re.exe` Launch line runs with `hand_test.bat <n>` as written. To give it a proof frame and keep the
numbers right, add it to hand_test.py (`entry(..., **raw("<the Launch line>", <proof s>))` and its place in ORDER):
`hand_test.bat list` flags any entry whose number and the launcher disagree.

# CORE (about 30 min, entries 1-24)

## Auto track, seed 99991 (built once, reused by the next five)

### STAGE gantry and the checkpoint timer   (about 1 min)
Launch: hand_test.bat 1
Do: watch (the AI drives your car); the race starts at span 876 with checkpoint timers on.
Expect: about 10 s in, a STAGE 2 gantry spans the road at span 906 and the big timer number at the top jumps up by about 60 as you pass under it.
If wrong: TD5RE_AUTOTRACK_STAGE_BANNERS=0 (no gantry), TD5RE_AUTOTRACK_CP_SIZED=0 (old flat budget)

### Pavement across from a set piece is dressed again   (about 1 min)
Launch: hand_test.bat 2
Do: watch (the AI drives your car); about 4 s after GO the car runs toward the STAGE 2 gantry.
Expect: just before the gantry the pavement on your LEFT has a railing and people walking on it (a set piece stands behind the buildings on your right).
If wrong: TD5RE_TG_SETPIECE_SIDE_FIX=0 (the old mirrored reservation: that left pavement is bare)

### Roundabout with a monument island   (about 1 min)
Launch: hand_test.bat 3
Do: watch; your car (alone, no rivals) enters the 25 m town ring at span 977.
Expect: a round grass island with the obelisk in the middle, the ring road all round it with side arms, and no scenery standing on the ring road or inside the island.
If wrong: TD5RE_TG_ROUNDABOUTS=0

### No black gap where the roundabout splits off   (about 1 min)
Launch: hand_test.bat 4
Do: watch; about 5 s in the road splits round a grass island with a monument, the ring going off to the right.
Expect: the ground right of the road at the split is solid up to the kerb; no black wedge under the raised kerb on the right.
If wrong: TD5RE_TG_RA_MOUTH_GROUND=0 (the wedge comes back)

### Shortcut across a detour   (about 1 min)
Launch: hand_test.bat 5
Do: watch; every AI car (yours too) takes the shortcut at the fork at span 1372.
Expect: a blue sign and a gap in the rail at the mouth, then a one-lane dirt road with grass on both sides and no pavement, ground filled inside the bend (no pale holes), rejoining the main road at span 1429.
If wrong: TD5RE_TG_SHORTCUTS=0 (no shortcuts); TD5RE_TG_SHORTCUT_PAVED=1 (paved verge)

## Auto track, seed 2001 (built once, reused by the next two), then seed 2004

### Divided stretch   (about 1 min)
Launch: hand_test.bat 6
Do: watch; from span 1383 to 1432 the road splits into two carriageways.
Expect: the oncoming carriageway runs apart behind a median with its own scenery beyond it, traffic on it comes towards you, and both mouths are open (no wall closing either end).
If wrong: TD5RE_TG_DIVIDED=0

### Road-through arch   (about 1 min)
Launch: hand_test.bat 7
Do: watch; the road narrows from 6 to 4 lanes and runs through an arch at span 1630.
Expect: the arch's piers stand outside the road edges, the cars pass under it without touching, and the lanes narrow and widen again smoothly.
If wrong: TD5RE_TG_ARCH=0

### A generator-built set piece   (about 1 min)
Launch: hand_test.bat 8
Do: watch; on seed 2004 (built once, a few seconds) a lighthouse stands on the right of the coast road at span 1081.
Expect: look ahead on the right, past the left bend: the white lighthouse stands whole on its own ground about 8 m off the road, nothing cut through it, no floating parts.
If wrong: TD5RE_TG_SETPIECES=0

## Moscow (wreck, rain, AI)

### Push a wreck   (about 1 min)
Launch: hand_test.bat 9
Do: after the countdown your one rival is knocked out 15 m ahead of you; drive into it and keep pushing.
Expect: the wreck slides ahead of you, heavier than a car, and stays on the road (no launch, no sinking).
If wrong: TD5RE_WRECK_PUSHABLE=0

### Rain grip on Moscow   (about 2 min)
Launch: hand_test.bat 10
Do: race the first two corners hard against 5 AI.
Expect: the car slides a bit more in corners and under braking than in the dry, still easy to hold, and the AI eases off in the corners too.
If wrong: TD5RE_RAIN_GRIP=100 TD5RE_RAIN_AI_PACE=100

### AI brakes for your stopped car   (about 2 min)
Launch: hand_test.bat 11
Do: drive past a few AI cars for about 40 s. Stop in the middle of your lane on a straight. Wait 20 s.
Expect: the cars that come up behind you slow down and steer round you; none hits you at speed.
If wrong: TD5RE_AI_YIELD_STOPPED=0

## Shipped tracks

### Car body at LIGHTING HIGH   (about 1 min)
Launch: hand_test.bat 12
Do: watch the car in the sun for 20 s, then run entry 13 and compare.
Expect: the paint looks the same as at MEDIUM, with only a little darkening low on the sides and under bridges.
If wrong: TD5RE_RT_GI_FACE=0

### Car body at LIGHTING MEDIUM (the reference for 12)   (about 1 min)
Launch: hand_test.bat 13
Do: watch the car for 20 s.
Expect: the reference look for entry 12.
If wrong: (reference only)

### Lighting benchmark aims at your monitor   (about 1 min)
Launch: hand_test.bat 14
Do: let it drive two short Moscow runs (MEDIUM, then HIGH); it lands on OPTIONS > PERFORMANCE; close the window.
Expect: under the rows, LIGHTING MEASURED: <tier> FOR N FPS, with N = your monitor's refresh rate (60, 144, ...); your td5re.ini is put back afterwards.
If wrong: TD5RE_RT_BENCH_TARGET_FPS=60

## City (free roam on La Plata)

### Free roam at HIGH: radius and car shadows   (about 2 min)
Launch: hand_test.bat 15
Do: drive around Plaza Moreno for a minute, past traffic.
Expect: look under each car: one dark soft shadow, no lighter patch around it; and no stutter while you drive.
If wrong: TD5RE_RT_ROAM_RADIUS_AUTO=0 (fixed radius); TD5RE_ROAM_RT_CAR_SHADOW=0 (old shadows)

### Free roam steps the lighting down with a notice   (about 1 min)
Launch: hand_test.bat 16
Do: drive a few seconds (the frame-rate target is forced out of reach).
Expect: look at the notice line at the top of the screen: LIGHTING LOWERED TO MEDIUM TO KEEP THE FRAME RATE once, then RAY TRACING TURNED OFF TO KEEP THE FRAME RATE once.
If wrong: TD5RE_RT_ROAM_AUTO_TIER=0

### Free roam with ray tracing: painted parts keep their colour   (about 1 min)
Launch: hand_test.bat 17
Do: look ahead across the junction (Diagonal 74 / Calle 55, LIGHTING MEDIUM); then drive to the stadium (Estadio Juan Carmelo Zerillo, Avenida 60 and 118) if you like.
Expect: the shop awning across the junction is yellow, not white (the stadium stands are blue and red).
If wrong: TD5RE_RT_VCOL_ALBEDO=0 gives the old white look for comparison

### Park set piece in a park   (about 1 min)
Launch: hand_test.bat 18
Do: look across the lawn ahead (Calle 50 / Avenida 25, tile 15,46); the launcher switches to the close chase camera.
Expect: the Moscow piece (a red-roofed brick tower and a long grey wall) stands clean on the open lawn, no dark ground patch, no loose wall.
If wrong: TD5RE_ROAM_SETPIECES=0

### City race with 9 opponents   (about 1 min)
Launch: hand_test.bat 19
Do: watch the grid before the start (a bot drives your car).
Expect: all 9 opponents stand on the grid, each with its own paint, none missing or grey.
If wrong: TD5RE_ROAM_AI_MAX=5

### TV replay of a city race   (about 2 min)
Launch: hand_test.bat 20
Do: the race runs at 6x (a bot drives), then VIEW REPLAY starts by itself; watch it.
Expect: street cameras at corners and kerbs, about 5 m up, pan to follow your car and cut when it gets far or goes behind a building; no camera inside a building or under the ground.
If wrong: TD5RE_ROAM_REPLAY_CAM=1 (old side shots)

### Time trial ghost with traffic   (about 1 min)
Launch: hand_test.bat 21
Do: watch (a bot drives; the record it races was set by the same bot).
Expect: a half see-through copy of your car runs just ahead of you, through the traffic without touching anything, with no shadow and no minimap dot.
If wrong: TD5RE_ROAM_TT_GHOST=0

## Netplay

### Dropped player: the AI takes the car   (about 2 min)
Launch: hand_test.bat 22
Do: drive in window 1 (the host); at 14 s the launcher kills window 2 (Peer1).
Expect: window 1 shows WAITING FOR PEER1, CONNECTION PROBLEM, DROPPED IN 9 S counting down to 0, then the race goes on and Peer1's car drives by itself.
If wrong: TD5RE_NET_DROP_AI=0

### Rejoin and take the car back   (about 2 min)
Launch: hand_test.bat 23
Do: drive in window 1; at 11 s the launcher kills Peer1 (the host drops it after 3 s here), at 15 s starts it again; click its window and drive once it counts down.
Expect: Peer1 catches up behind an overlay, counts 3-2-1 with the AI still driving, then obeys your keys, and both windows show the cars in the same places.
If wrong: TD5RE_NET_REJOIN=0

### Mod download on join   (about 1 min)
Launch: hand_test.bat 24
Do: window 1 hosts with example_car_pack; in window 2 answer YES to the download.
Expect: window 2 shows the download progress, then the lobby, and the race starts in both windows.
If wrong: TD5RE_NET_MOD_SHARE=0

# OPTIONAL (when you have time: about 34 min, entries 25-42)

No sure moment from the launch, longer than 2 minutes, a second PC, or a second look at something the core already shows.

## Shipped tracks

### Blue Ridge, SMART line on   (about 1 min)
Launch: hand_test.bat 25
Do: watch; the grid is at span 290, before the stretch where the field used to pile up (the SMART line now runs here too).
Expect: the six cars run through spans 310-330 on one clean line without a pile-up or a car stuck on the inside.
If wrong: TD5RE_AI_SMART_LINE_EXCLUDE=0,3,9r,35,35r (Blue Ridge off again, as in round G)

### Honolulu, SMART line on   (about 1 min)
Launch: hand_test.bat 26
Do: watch the first bends (the AI drives your car too).
Expect: the cars keep one clean line through the bends, none scraping the walls or bunching up.
If wrong: TD5RE_AI_SMART_LINE_TRACKS=shiplist

### AI racing line on Pelton   (about 2 min)
Launch: hand_test.bat 27
Do: watch the race from the start until the leader finishes.
Expect: the six cars go round Pelton without crawling through the corners or spinning, and the leader finishes in about a minute.
If wrong: TD5RE_AI_SMART_LINE_EXCLUDE=0,3,9r,26,34,35,35r (the line off on Pelton and Rome, as before round H)

### AI cars get off walls (London)   (about 3 min)
Launch: hand_test.bat 28
Do: watch the race for 3 minutes (your car drives itself); when a car ahead hits a wall, keep looking at it.
Expect: a car that stops against a wall steers away from it within about a second (it reverses first when it hit nose-in) and drives on; none sits on a wall for more than about 5 seconds.
If wrong: TD5RE_AI_WALL_RELEASE=0 (wall part), TD5RE_AI_LANE_AIM=0 (aim through forks and rejoins).

### Car shadow size, RT off   (about 1 min)
Launch: hand_test.bat 29
Do: watch the cars on cloudy Edinburgh.
Expect: each car's shadow is a soft dark patch no bigger than the car itself.
If wrong: TD5RE_SHADOW_CONTACT_SPREAD=175

## City (free roam on La Plata)

### Free roam at LOW: the old shadow   (about 1 min)
Launch: hand_test.bat 30
Do: drive past a few cars.
Expect: look under your car: the dark soft blob is back, no bigger than the car, and the car does not look like it floats.
If wrong: TD5RE_SHADOW_CONTACT_SPREAD=175

### Rain in the city   (about 1 min)
Launch: hand_test.bat 31
Do: drive a block.
Expect: it reads as rain (dark sky, grey haze near you, dense streaks, headlights on) and the car slides a bit more than in the dry.
If wrong: TD5RE_ROAM_WEATHER=0

### Free roam: a traffic car stuck nose to nose fades away   (about 2 min)
Launch: hand_test.bat 32
Do: drive until a traffic car comes toward you on a narrow street; put your car in its lane, nose to nose, and stop.
Expect: the traffic car stops short of you, and after about 10 seconds it fades away (before: it stood there 2 minutes).
If wrong: TD5RE_ROAM_TRAFFIC_STANDOFF_S=0 (the old 120 s hold)

## Netplay

### Two PCs on the LAN   (about 3 min)
Launch: hand_test.bat 33
Do: on the host PC `hand_test.bat 33 host`; on the other PC `hand_test.bat 33 join <host IP>`; mid-race close the joiner's game, start it again with the same command.
Expect: the joiner reaches the lobby, the race starts on both, the AI drives the car while it is gone, and the rejoin gives it back.
If wrong: TD5RE_NET_REJOIN=0

## Graphics and sound (round I IB)

### Split screen: one engine voice per pane   (about 2 min)
Launch: hand_test.bat 34
Do: turn the volume up and listen for 30 s (two panes, the AI drives both cars, 4 AI opponents).
Expect: steady engine notes for the cars around you, no choppy or fluttering engine loop (before: the two panes fought over one voice per car).
If wrong: TD5RE_SOUND_DUP_CLONE=0

### Menus at RENDER SCALE 50   (about 1 min)
Launch: hand_test.bat 35
Do: look at the main menu, open OPTIONS and go back.
Expect: the whole menu fits the window as at 100, a little softer (before: a 2x-zoomed top-left corner with the right side cut off).
If wrong: none (RENDER SCALE 100 in GRAPHICS OPTIONS avoids it); a 640-wide target still lacks the black left panel and draws a white cursor, also at 100

### Road far ahead with anisotropic filtering   (about 1 min)
Launch: hand_test.bat 36
Do: watch the cobbles of Red Square far ahead while the AI drives; then run `set TD5RE_ANISO=0 && hand_test.bat 36` and compare.
Expect: with the default the far cobbles look calm and even; with TD5RE_ANISO=0 they sparkle and crawl.
If wrong: TD5RE_ANISO=0

### FULLSCREEN fills the monitor   (about 1 min)
Launch: hand_test.bat 37
Do: wait for the menu; press Alt+Tab away and back; close it from the menu (EXIT).
Expect: the menu covers the whole monitor with no border at the chosen 1280x720, scaled up (before: a borderless window that stayed where the old window was).
If wrong: TD5RE_FULLSCREEN_COVER=0 (the old in-place popup); WindowMode=2 in td5re.ini is BORDERLESS at the desktop resolution
## Round I: AI at forks, merges and crests

### London: splits and merges   (about 2 min)
Launch: hand_test.bat 38
Do: watch the first 90 seconds (your car drives itself; the grid is at span 440, before two road splits and two merges).
Expect: no car cuts across into the divider where the road splits, and none stops and reverses into the right wall just after a merge.
If wrong: TD5RE_AI_FORK_REACH=0 (the cut into the divider), TD5RE_AI_RECOVERY_SIDEWAYS=0 (the stop after a merge), TD5RE_AI_CREST=0 (speed over crests).

### Newcastle reverse: the fork   (about 1 min)
Launch: hand_test.bat 39
Do: watch the first lap (your car drives itself; the first fork is about 25 spans after the grid).
Expect: the six cars go through the fork, some on each road, without one stopping at the split.
If wrong: TD5RE_TRACK_FORK_SIDE_DATA=0

### ERA cup: five races, five tracks, then the cup ends   (about 4 min)
Launch: hand_test.bat 40
Do: the AI drives each race to checkpoint 1; on each results menu press NEXT CUP RACE.
Expect: races on Edinburgh, Sydney, Blue Ridge, Munich, Honolulu in that order (the ERA schedule 1,2,3,15,8); after the 5th the menu shows OK (NEXT CUP RACE greyed) and OK leads to CUP WON or CUP FAILED.
If wrong: TD5RE_CUP_NEXT_PEEK=0 (a 6th race is offered again), TD5RE_CUP_SCHEDULE_TRACK=0 (races 2-5 repeat race 1's track when the cup track picker is skipped)

### Rome after a circuit: the checkpoint timer runs   (about 5 min)
Launch: hand_test.bat 41
Do: the self-test races a short Maui (a circuit) and then Rome; watch the Rome race.
Expect: on Rome the big checkpoint timer number shows at the top and counts down (before: no timer on a TD6 point-to-point race run after a circuit).
If wrong: TD5RE_RACE_STATE_RESET=0

### City cop chase: the AI cop starts on the street   (about 1 min)
Launch: hand_test.bat 42
Do: watch the start of the city cop chase (a bot drives your car; the AI cop waits behind the grid).
Expect: the police car stands on the road behind the grid, not in a building or past a closed street, and drives straight off at the go.
If wrong: TD5RE_ROAM_CC_COP_ON_PATH=0

## Auto track (round I IC: seeds 2019, 36, 2039, one build each)

### Roundabout island by a river   (about 1 min)
Launch: hand_test.bat 43
Do: watch (the AI drives your car) as it enters the big roundabout a few seconds after GO.
Expect: the middle of the ring is a whole grass island with its kerb, no lake and no stripes of water inside the ring.
If wrong: TD5RE_TG_RA_ISLAND_OVER_WATER=0

### Shortcut verge   (about 1 min)
Launch: hand_test.bat 44
Do: watch (the AI drives your car) as it takes the dirt shortcut a few seconds after GO.
Expect: grass on both sides of the dirt road all the way, no grey slab lying on the grass beside it.
If wrong: TD5RE_TG_SHORTCUT_UNDERLAY_SKIRT_PAGE=0

### Auto-track sky   (about 1 min)
Launch: hand_test.bat 45
Do: look at the sky above the hills after GO.
Expect: a blue sky over snowy mountains behind the hills, not a dark grey band that reads as water.
If wrong: TD5RE_TG_SKY_SKIP_010=0

## Round F / G pending rows covered by these entries

(CSV line numbers at 6c959aac after the round H HD triage; the rows are marked `covered`.)

| Entry | Pending rows |
|---|---|
| 1 | 39 checkpoint timer + STAGE |
| 3 | 34 roundabouts |
| 5 | 28 ground inside a shortcut's bend, 29 shortcuts |
| 6 | 33 divided stretches |
| 7, 8 | 31 arch, built pieces |
| 9 | 30 pushable wrecks |
| 10 | 9 rain grip everywhere |
| 25, 26 | 12 SMART line kept off on 7 configs |
| 12, 13 | 10 car body at HIGH |
| 29 | 22 car shadow size |
| 14 | 19 benchmark aims at the refresh rate, 69 benchmark tier |
| 15, 16 | 20 RT radius + notice, 21 RT car shadows, 76 roam RT |
| 30 | 21 (LOW half) |
| 18 | 8 more kinds, 16 no dark patches, 17 a piece in every park, 71 shipped pieces in parks |
| 31 | 40 rain reads as rain, 42 WEATHER on FREE ROAM, 9 (city half) |
| 19 | 18 five cars load with the city, 48 up to 9 opponents |
| 20 | 2 TV street cameras, 67 VIEW REPLAY after a city race |
| 21 | 6 ghost see-through, only with a record |
| 22 | 23 AI drives a dropped car, 24 DROPPED IN N S, 65 a gone player is dropped |
| 23 | 23 rejoin |
| 24 | 26 mod download, 64 join refused on different mods |
| 33 | 23, 25 input delay from ping (on a real link) |

Round H entries (2, 4, 11, 27, 28, 17, 32) are the siblings' own changes (HA, HB, HC, HE), not rows of the old list.
Not covered by an entry: 32 (lifted landmark roofs: not identifiable from the race camera; a free-cam check).
