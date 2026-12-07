# Hand tests

What only a person can judge: looks, feel, sound, two machines, a real pad. Everything a selftest row, audit or hash
already proves is NOT here (see the pending list's `auto` rows and docs/plans/ROUND_H_HD_triage.tsv).

**How to run.** From the game folder: `hand_test.bat list` shows every entry with its minutes; `hand_test.bat <n>`
boots entry n straight into its situation (windowed, intro skipped, no menu walking); `hand_test.bat <n> --show`
prints what it runs. Entries whose Launch line is a plain `td5re.exe ...` command also run with `hand_test.bat <n>`.
Close the window when done (the logs flush on a clean exit). Audio and your graphics settings stay as in your
td5re.ini unless the entry is about graphics.

**One sitting, about 30 minutes.** The entries are grouped so each group reuses what is already built: the two
auto-track seeds build once each (the first launch of a seed takes a few seconds more), then shipped tracks, the
city, netplay. Round F / G pending rows each entry covers are listed at the end: mark them tested from the PENDING TO
TEST screen when the entry passes.

**Adding entries (other children / later rounds).** Append a new `## <area>` section at the END of this file, one
`### ` entry each, in this exact form (a plain `td5re.exe` Launch line needs nothing else):

    ### <short name>   (about N min)
    Launch: <one command from the game folder>
    Do: <at most 3 short steps>
    Expect: <one sentence, something visible in under a minute>
    If wrong: <the knob that restores the old behaviour>

Never insert entries above the end: the numbers of the entries before yours must not move.

## Auto track, seed 99991 (built once, reused by the next three)

### STAGE gantry and the checkpoint timer   (about 1 min)
Launch: hand_test.bat 1
Do: watch (the AI drives your car); the race starts at span 876 with checkpoint timers on.
Expect: about 10 s in, a STAGE 2 gantry spans the road at span 906 and the big timer number at the top jumps up by about 60 as you pass under it.
If wrong: TD5RE_AUTOTRACK_STAGE_BANNERS=0 (no gantry), TD5RE_AUTOTRACK_CP_SIZED=0 (old flat budget)

### Roundabout with a monument island   (about 1 min)
Launch: hand_test.bat 2
Do: watch; the car passes a set piece (span 966) and enters the 25 m town ring at span 977.
Expect: a round island with a monument, both halves drivable, side arms with give-way, no scenery standing on the ring road or inside the island.
If wrong: TD5RE_TG_ROUNDABOUTS=0

### Shortcut across a detour   (about 1 min)
Launch: hand_test.bat 3
Do: watch; every AI car (yours too) takes the shortcut at the fork at span 1372.
Expect: a blue sign and a gap in the rail at the mouth, then a one-lane dirt road with grass on both sides and no pavement, ground filled inside the bend (no pale holes), rejoining the main road at span 1429.
If wrong: TD5RE_TG_SHORTCUTS=0 (no shortcuts); TD5RE_TG_SHORTCUT_PAVED=1 (paved verge)

## Auto track, seed 2001 (built once, reused by the next three)

### Divided stretch   (about 1 min)
Launch: hand_test.bat 4
Do: watch; from span 1383 to 1432 the road splits into two carriageways.
Expect: the oncoming carriageway runs apart behind a median with its own scenery beyond it, traffic on it comes towards you, and both mouths are open (no wall closing either end).
If wrong: TD5RE_TG_DIVIDED=0

### A generator-built set piece   (about 1 min)
Launch: hand_test.bat 5
Do: watch; a water tower stands on the right just past the start (span 1453).
Expect: the water tower stands whole on its own ground at least 8 m off the road, nothing cut through it, no floating parts.
If wrong: TD5RE_TG_SETPIECES=0

### Road-through arch   (about 1 min)
Launch: hand_test.bat 6
Do: watch; the road narrows from 6 to 4 lanes and runs through an arch at span 1630.
Expect: the arch's piers stand outside the road edges, the cars pass under it without touching, and the lanes narrow and widen again smoothly.
If wrong: TD5RE_TG_ARCH=0

## Wrecks (Moscow)

### Push a wreck   (about 1 min)
Launch: hand_test.bat 7
Do: after the countdown your one rival is knocked out 15 m ahead of you; drive into it and keep pushing.
Expect: the wreck slides ahead of you, heavier than a car, and stays on the road (no launch, no sinking).
If wrong: TD5RE_WRECK_PUSHABLE=0

## Shipped tracks

### Rain grip on Moscow   (about 2 min)
Launch: hand_test.bat 8
Do: race the first two corners hard against 5 AI.
Expect: the car slides a bit more in corners and under braking than in the dry, still easy to hold, and the AI eases off in the corners too.
If wrong: TD5RE_RAIN_GRIP=100 TD5RE_RAIN_AI_PACE=100

### Blue Ridge start, SMART line off   (about 1 min)
Launch: hand_test.bat 9
Do: watch; the grid is at span 290, before the stretch where the field used to pile up.
Expect: the six cars run through spans 310-330 without a pile-up.
If wrong: TD5RE_AI_SMART_LINE_EXCLUDE= (empty: the SMART line on here as well)

### Honolulu, SMART line on   (about 1 min)
Launch: hand_test.bat 10
Do: watch the first bends (the AI drives your car too).
Expect: the cars keep one clean line through the bends, none scraping the walls or bunching up.
If wrong: TD5RE_AI_SMART_LINE_TRACKS=shiplist

### Car body at LIGHTING HIGH   (about 1 min)
Launch: hand_test.bat 11
Do: watch the car in the sun for 20 s, then run entry 12 and compare.
Expect: the paint looks the same as at MEDIUM, with only a little darkening low on the sides and under bridges.
If wrong: TD5RE_RT_GI_FACE=0

### Car body at LIGHTING MEDIUM (the reference for 11)   (about 1 min)
Launch: hand_test.bat 12
Do: watch the car for 20 s.
Expect: the reference look for entry 11.
If wrong: (reference only)

### Car shadow size, RT off   (about 1 min)
Launch: hand_test.bat 13
Do: watch the cars on cloudy Edinburgh.
Expect: each car's shadow is a soft dark patch no bigger than the car itself.
If wrong: TD5RE_SHADOW_CONTACT_SPREAD=175

### Lighting benchmark aims at your monitor   (about 1 min)
Launch: hand_test.bat 14
Do: let it drive two short Moscow runs (MEDIUM, then HIGH); close the window when the menu is back.
Expect: the console prints "lighting benchmark: target N fps" with N = your monitor's refresh rate (60, 144, ...); your td5re.ini is put back afterwards.
If wrong: TD5RE_RT_BENCH_TARGET_FPS=60

## City (free roam on La Plata)

### Free roam at HIGH: radius and car shadows   (about 2 min)
Launch: hand_test.bat 15
Do: drive around Plaza Moreno for a minute, past traffic.
Expect: no stutter when the ray-traced radius changes, and each car has one dark soft shadow under it with no lighter patch around it.
If wrong: TD5RE_RT_ROAM_RADIUS_AUTO=0 (fixed radius); TD5RE_ROAM_RT_CAR_SHADOW=0 (old shadows)

### Free roam steps the lighting down with a notice   (about 1 min)
Launch: hand_test.bat 16
Do: drive a few seconds (the frame-rate target is forced out of reach).
Expect: the notice LIGHTING LOWERED TO MEDIUM TO KEEP THE FRAME RATE shows once, then RAY TRACING TURNED OFF TO KEEP THE FRAME RATE once, and the game keeps running.
If wrong: TD5RE_RT_ROAM_AUTO_TIER=0

### Free roam at LOW: the old shadow   (about 1 min)
Launch: hand_test.bat 17
Do: drive past a few cars.
Expect: the soft shadow patch is back under each car and no car looks like it floats.
If wrong: TD5RE_SHADOW_CONTACT_SPREAD=175

### Park set piece, a small park   (about 1 min)
Launch: hand_test.bat 18
Do: look across the street ahead (a small park, tile 15,59); drive round the block if you like (a windmill and a Moscow piece are a few blocks north).
Expect: the water tower stands on the lawn with the trees cleared round it, not on a path, a plaza centre or the street.
If wrong: TD5RE_ROAM_SETPIECES=0

### Park set piece, the big park at Avenida 25   (about 1 min)
Launch: hand_test.bat 19
Do: look across the lawn ahead (Calle 50 / Avenida 25, tile 15,46).
Expect: the Moscow piece (a long grey wall with a red-roofed tower) stands clean on the lawn, no dark ground patch, no loose wall.
If wrong: TD5RE_ROAM_SETPIECES=0

### Rain in the city   (about 1 min)
Launch: hand_test.bat 20
Do: drive a block.
Expect: it reads as rain (dark sky, grey haze near you, dense streaks, headlights on) and the car slides a bit more than in the dry.
If wrong: TD5RE_ROAM_WEATHER=0

### City race with 9 opponents   (about 1 min)
Launch: hand_test.bat 21
Do: watch the grid before the start (a bot drives your car).
Expect: all 9 opponents stand on the grid, each with its own paint, none missing or grey.
If wrong: TD5RE_ROAM_AI_MAX=5

### TV replay of a city race   (about 2 min)
Launch: hand_test.bat 22
Do: the race runs at 6x (a bot drives), then VIEW REPLAY starts by itself; watch it.
Expect: street cameras at corners and kerbs, about 5 m up, pan to follow your car and cut when it gets far or goes behind a building; no camera inside a building or under the ground.
If wrong: TD5RE_ROAM_REPLAY_CAM=1 (old side shots)

### Time trial ghost with traffic   (about 1 min)
Launch: hand_test.bat 23
Do: watch (a bot drives; the record it races was set by the same bot).
Expect: a half see-through copy of your car runs just ahead of you, through the traffic without touching anything, with no shadow and no minimap dot.
If wrong: TD5RE_ROAM_TT_GHOST=0

## Netplay

### Dropped player: the AI takes the car   (about 2 min)
Launch: hand_test.bat 24
Do: drive in window 1 (the host); at 14 s the launcher kills window 2 (Peer1).
Expect: window 1 shows WAITING FOR PEER1, CONNECTION PROBLEM, DROPPED IN 9 S counting down to 0, then the race goes on and Peer1's car drives by itself.
If wrong: TD5RE_NET_DROP_AI=0

### Rejoin and take the car back   (about 2 min)
Launch: hand_test.bat 25
Do: drive in window 1; at 11 s the launcher kills Peer1 (the host drops it after 3 s here), at 15 s starts it again; click its window and drive once it counts down.
Expect: Peer1 catches up behind an overlay, counts 3-2-1 with the AI still driving, then obeys your keys, and both windows show the cars in the same places.
If wrong: TD5RE_NET_REJOIN=0

### Mod download on join   (about 1 min)
Launch: hand_test.bat 26
Do: window 1 hosts with example_car_pack; in window 2 answer YES to the download.
Expect: window 2 shows the download progress, then the lobby, and the race starts in both windows.
If wrong: TD5RE_NET_MOD_SHARE=0

### Two PCs on the LAN   (about 3 min)
Launch: hand_test.bat 27
Do: on the host PC `hand_test.bat 27 host`; on the other PC `hand_test.bat 27 join <host IP>`; mid-race close the joiner's game, start it again with the same command.
Expect: the joiner reaches the lobby, the race starts on both, the AI drives the car while it is gone, and the rejoin gives it back.
If wrong: TD5RE_NET_REJOIN=0

## Round F / G pending rows covered by these entries

(CSV line numbers at 6c959aac after the round H HD triage.)

| Entry | Pending rows |
|---|---|
| 1 | 32 lifted landmark roofs, 39 checkpoint timer + STAGE |
| 2 | 34 roundabouts |
| 3 | 28 ground inside a shortcut's bend, 29 shortcuts |
| 4 | 33 divided stretches |
| 5, 6 | 31 set pieces, built pieces, arch |
| 7 | 30 pushable wrecks |
| 8 | 9 rain grip everywhere |
| 9, 10 | 12 SMART line kept off on 7 configs |
| 11, 12 | 10 car body at HIGH |
| 13 | 22 car shadow size |
| 14 | 19 benchmark aims at the refresh rate, 69 benchmark tier |
| 15, 16 | 20 RT radius + notice, 21 RT car shadows, 76 roam RT |
| 17 | 21 (LOW half) |
| 18, 19 | 8 six more kinds, 16 no dark patches, 17 a piece in every park, 71 shipped pieces in parks |
| 20 | 40 rain reads as rain, 42 WEATHER on FREE ROAM, 9 (city half) |
| 21 | 18 five cars load with the city, 48 up to 9 opponents |
| 22 | 2 TV street cameras, 67 VIEW REPLAY after a city race |
| 23 | 6 ghost see-through, only with a record |
| 24 | 23 AI drives a dropped car, 24 DROPPED IN N S, 65 a gone player is dropped |
| 25 | 23 rejoin |
| 26 | 26 mod download, 64 join refused on different mods |
| 27 | 23, 25 input delay from ping (on a real link) |
