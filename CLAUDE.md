# TD5RE — Test Drive 5 Reverse Engineering & Source Port

## What this is

Reverse engineering project and clean-room C source port of **Test Drive 5** (Pitbull Syndicate / Accolade, 1999), derived from a full Ghidra decompilation of `TD5_d3d.exe` (822 functions analyzed, 864 named).

Build target: **td5re.exe** — standalone source-port executable (D3D12 backend, no original DLLs needed).

The original binary is a Win32 x86 DirectDraw/Direct3D 3 game. The source port replaces the DDraw layer with a D3D12 wrapper (`ddraw_wrapper/`). (The original D3D11 backend was retired at the 2026-07-31 cutover; see docs/plans/D3D12_PORT_PLAN.md.)

## Directory layout

```
TD5RE/
├── td5re.exe             # DEV build output (debug affordances, trace harness)
├── td5re_release.exe     # RELEASE build output (TD5RE_RELEASE, stripped)
├── td5re.ini             # Runtime config (dev); td5re_release.ini for release
├── log/                  # Runtime logs + CSV traces (gitignored)
├── original/             # Clean unmodified game files (backup, not used at runtime)
│   ├── TD5_d3d.exe       # Original binary (RE target)
│   ├── M2DX.dll          # Original M2DX middleware
│   ├── level*.zip        # Track data archives
│   ├── cars/             # Car data archives
│   ├── Front End/        # Frontend assets (frontend.zip, TGAs)
│   ├── sound/            # Audio archives
│   └── movie/            # FMV files
├── td5mod/
│   ├── src/td5re/        # Source port modules (~58 .c files, see generated table below)
│   ├── ddraw_wrapper/    # DirectDraw → D3D12 translation layer (static lib)
│   └── deps/mingw64/     # Bundled MinGW-w64 x86_64 toolchain (i686 retired 2026-07-30, parked in _archive/)
├── re/                   # RE analysis, extracted assets, tools
│   ├── assets/           # All game data — pre-extracted PNGs, DATs, WAVs, meshes (runtime asset directory)
│   ├── ghidra_export/    # FULL decompilation as greppable text (functions/, symbols.csv, structs.h) — check BEFORE live Ghidra
│   ├── tools/            # RE helper scripts (extractor, alpha tool, etc.)
│   ├── analysis/         # RE analysis notes
│   └── sessions/         # RE session logs
├── scripts/              # selftest.ps1, ExportAllDecomp.java, deploy/worktree helpers
├── tools/                # Cloned MCP helper repos, capture_window.ps1, frida CSVs
├── docs/                 # Hand-written architecture docs + docs/plans/ (shipped plan docs)
├── ghidra/               # ALL Ghidra material (2026-07-24 restructure), gitignored:
│   ├── ghidra_12.0.3_PUBLIC/   # Ghidra installation
│   ├── TD5.gpr, TD5.rep/       # master TD5_d3d.exe analysis project
│   ├── TD5_headless.gpr        # headless-session project stub
│   ├── headless-mcp/           # ghidra-headless-mcp clone (the `ghidra` MCP server)
│   ├── td6/                    # TD6 Ghidra project (was ghidra_td6/)
│   └── pool/                   # TD6_re side project (was ghidra_pool/; TD5 pool retired 2026-07-03)
└── _archive/             # regenerable scratch parked for review (see _archive/MANIFEST.md)
```

## Build commands

```bat
cd td5mod\src\td5re
build_all.bat                 :: canonical — refresh ddraw_wrapper lib if stale, then DEV + RELEASE
build_standalone.bat          :: DEV only     -> td5re.exe
build_standalone.bat release  :: RELEASE only -> td5re_release.exe (-DTD5RE_RELEASE -DNDEBUG, stripped)
fastbuild.bat td5_tg_city.c   :: FAST incremental — recompile only these modules, ~9 s
```

**`fastbuild.bat` (fast incremental, ~9 s vs ~2.5 min).** Recompiles only the
`.c` files you name, reuses every other `.o` already in `build\`, then archives
and links the FULL `srcs.txt` list, so the exe is complete:

```bat
fastbuild.bat td5_tg_city.c                 :: DEV, one module
fastbuild.bat td5_geo.c td5_tg_road.c       :: DEV, several
fastbuild.bat release td5_tg_city.c         :: RELEASE (build_release\)
set FASTSRCS=a.c b.c && fastbuild.bat       :: legacy env form
```

It sets `TD5RE_FASTSRCS` and calls `build_standalone.bat`, which resolves
`srcs.txt` / `cflags.txt` / `link_libs.txt` exactly as always — so it carries no
flag or module list of its own and cannot drift from the real build. It refuses
to run when `build\main.o` is missing (nothing to reuse yet).

**It does NOT track header dependencies.** After editing any `.h` (or
`srcs.txt` / `cflags.txt`), run the full `build_standalone.bat` — a fast build
would keep `.o` files compiled against the old header and link a mixed exe.
`build_all.bat` stays the canonical final build.

Both exes are **x86_64** (i686 retired 2026-07-30; toolchain parked in `_archive/`,
last 32-bit tree in git history). The port has **no zlib dependency** — embedded
tinfl DEFLATE decoder + zlib-free PNG encoder.

Both exes deploy to the project root. Object dirs are `build\` (dev) and
`build_release\` — separate so differing `-D` flags never share a stale .o cache.
The D3D12 wrapper is a prebuilt static lib at `td5mod/ddraw_wrapper/build/libddraw_wrapper.a`;
`build_all.bat` rebuilds it automatically when `ddraw_wrapper/src` is newer
(standalone wrapper rebuild: `td5mod/ddraw_wrapper/build.bat`).

DEV vs RELEASE: same module list; `TD5RE_RELEASE` compiles out dev affordances
(trace knobs, debug overlays, net selftest) and strips symbols.

Single-source build config (never hand-edit a per-build copy): module list in
`srcs.txt`, compile flags in `cflags.txt`, system libs in `link_libs.txt` —
all three read by build_standalone.bat, td5mod/Makefile and the CI workflows.
The D3D12 wrapper has its own pair, `ddraw_wrapper/wrapper_srcs.txt` +
`wrapper_cflags.txt`, read by `ddraw_wrapper/build.bat`, td5mod/Makefile and
the CI workflows the same way. `build.yml` and `release.yml` both call the
same reusable workflow (`.github/workflows/_build-td5re.yml`, `dev`/`release`
selected via an input) so the build steps can't drift between them.
Structural ratchets (`scripts/lint_structure.ps1` + its baseline JSON) run
report-only at the end of `build_all.bat` and FAIL the CI build on any
regression: no new `extern` decls in .c files, no new `td5_game.h`
includers, no new compiler warnings per -W class.

## Runtime logs & dev harness

- `[Logging] Enabled=1` in td5re.ini routes `TD5_LOG_*` to `log/`:
  `frontend.log` (frontend/hud/save/input), `race.log` (game/physics/ai/track/camera/vfx),
  `engine.log` (render/asset/platform/sound/net/fmv/main). The frontend log flushes
  on clean shutdown — close the window, don't kill the process.
- Every INI key has a `--Key=N` CLI override (CLI > INI), e.g.
  `td5re.exe --AutoRace=1 --SkipIntro=1 --DefaultTrack=5`.
- `[Game] AutoRace/SkipIntro/StartScreen` — boot straight into a race / frontend screen N.
- `[Trace] RaceTrace=1` — per-sim-tick CSV trace to `log/race_trace_*.csv`
  (modular via `Modules`/`Stages`; fixes the RNG seed for deterministic A/B runs).
- `TD5RE_WINDOW_TITLE` env var — overrides the window caption (test harnesses).
- `--InputScript=<file>` (dev builds; `[Trace] InputScript`) — scripted input; verb list in
  `td5_inputscript.h`. Round Y YD added `focus <label>` (menu focus to the button with that
  label, then `key enter press`) and `type <text>` (typed characters for text fields;
  `\n` Enter, `\b` Backspace, `\s` space). Example: `inputscripts/yd2_span_entry.txt`.
- **Self-test suite** (dev builds): `td5re.exe --SelfTest=1` (smoke, ~30 s) or
  `--SelfTest=1 --SelfTestSuite=1` (full, ~1 min; races at 8x) runs an in-session
  automated suite — frontend screen walk with nav-reachability checks + a
  multi-race matrix (repeats, circuit, reverse, TD6, drag, arcade/traffic/cops,
  spectate panes) with degradation monitoring (private bytes, GDI/handles,
  frame times) across repeated races. Report: `log/selftest_report.{csv,md}`;
  process exit code 0/1. Runner: `pwsh scripts/selftest.ps1 [-Suite full]`.
  See `td5mod/src/td5re/td5_selftest.c`; thresholds via `TD5RE_SELFTEST_*`.
- **Golden traces: RETIRED 2026-08-07, by design; the code is gone too (round X,
  2026-12-01).** The `.trace_golden` field, the trace / render golden compare and
  update code, `trace_goldens.txt` / `render_goldens.txt` and the knobs
  `TD5RE_TRACE_GOLDEN_UPDATE`, `TD5RE_SELFTEST_RENDER_L1`, `TD5RE_SELFTEST_RENDER_CELL`
  were removed from `td5_selftest.c` and the tree. The behavioral net is now the invariant checker on every race row
  (`ok (N samp) air=.. spd=.. jmp=.. prog=.. span=..`, `st_invariants_*` in
  `td5_selftest.c`), which is robust to intentional physics/AI tuning. CI can't
  run the suite (no game assets on runners), so CI gates on the structure lint.
  For a byte-level check of the generated track use
  `verify/geo_tags_identity.ps1 -Arm synthetic -NoControl` (move
  `re/assets/geo/SELECTED.TXT` aside first). That is the ONLY generated track
  since round S (2026-10-30): the strip geo BUILD (level091, `-Arm geo`,
  `TD5RE_GEO_STRIP_BUILD`) is deleted and real places race in the free-roam
  city (docs/plans/geo_free_roam/S_STRIP_DELETED.md).
- **Comparing generated-track bytes: same algorithm on both sides, then read
  GENSTAMP.TXT.** `python verify/geo_level_identity.py <levelDir> [<other>]`
  prints **both** the sha256 prefix and the md5, plus the build identity
  (`seed=`/`spec=`/`env=`/`exe=`), and names which input moved.
  ⚠️ `verify/geo_tags_identity.ps1` prints a **sha256** prefix while the round
  memories record **md5**: compare like with like (the old "a fresh worktree
  builds a different hash" warning was exactly that mix-up, verified 2026-10-13).
  **A fresh worktree is NOT a variable**: the same exe and seed give the same
  bytes in the main tree and in fresh worktrees; only a knob that changes
  generation moves them. Synthetic level090 reference (seed 99991): MODELS
  sha256 `D7AD1DB8…`, md5 `A6689639…`, STRIP `396AD966…`, TEXTURES `EFB15200…`
  (round H HE, 2026-12-07: a set piece's verge reservation is in the road frame,
  so it keeps trees, props and facades off the piece's OWN verge, not the opposite
  one, `TD5RE_TG_SETPIECE_SIDE_FIX` default 1; and no hole in the ground at a
  roundabout's mouths, S-bends and arm mouths, checked by `verify/ra_mouth_audit.py`:
  the mouth underlay over F-2..F+8 and R-8..R+2, ground under a ring arm's open
  verge, and the guard trims a flagged skirt per quad within 2 spans of a
  roundabout instead of dropping it whole, `TD5RE_TG_RA_MOUTH_GROUND` default 1.
  Side fix alone at 0: MODELS `0ABB9EED…`, md5 `E54B90FE…`; mouth ground alone
  at 0: MODELS `BE5716FC…`, md5 `5B4F545A…`;
  BOTH at 0 give the bytes before: MODELS `90019A49…`, md5 `5F5806E8…`, and every
  older value below also needs both at 0)
  (round F FD greenline, 2026-12-06: nothing above a shortcut's dirt, checked by
  `verify/sc_dirt_audit.py`; the chord's rows near a mouth take the main road's height,
  `TD5RE_TG_SHORTCUT_MOUTH_BLEND` 4000, and every ground quad near the dirt is cut and pressed
  under it, `TD5RE_TG_SHORTCUT_GROUND_CLIP` 1. With both at 0 it is the bytes before: MODELS
  `B5FC37ED…`, md5 `AA24D908…`, STRIP `49533D7F…`; every older value below also needs both at 0)
  (round F FD, 2026-12-06: a shortcut's ground underlay is laid only where the skirt starts past the dirt's far
  edge; no knob, the bytes before were MODELS `173D2596…`, md5 `CC86BE34…`)
  (round F FD, 2026-12-06: a dirt shortcut has no pavement and no paved verge, grass both sides;
  `TD5RE_TG_SHORTCUT_PAVED=1` gives the bytes before: MODELS `6A8044CC…`, md5 `FF4D28F1…`;
  every older value below also needs it at 1)
  (round F FD feature 3 fixes, 2026-12-06: a shortcut's gore is laid square to the chord and
  two ground underlays fill the bow past the chord and the mouths, `TD5RE_TG_SHORTCUT_GORE_CHORD`
  default 1; with it at 0 MODELS sha256 `28ABF37A…`, md5 `A3DF36C2…`. Same day, no knob: a
  set piece's footprint test also reads the occupancy cell each sample lies IN (the 150-unit
  `tg_world_occ_near` read no cell for most samples; seed 36's petrol stood on a roundabout
  corridor, and 99991's L23.lm03 / lm01 / lm10 stood on street cells and now stand elsewhere).
  The bytes before both: MODELS `2EF920CC…`, md5 `4E0D01A1…`)
  (round F FD feature 3, 2026-12-06: SHORTCUTS, default rolled 0..2 per seed,
  `TD5RE_TG_SHORTCUTS`; the walk bends the road out in a deliberate detour and a one-lane
  dirt road runs straight across its chord; 99991 gets one, fork 1372, rejoin 1429,
  corridor spans 2176..2231, saving 18%. With `TD5RE_TG_SHORTCUTS=0` MODELS sha256
  `111C2BAD…`, md5 `9664B0B6…`, STRIP `BE8DA5BF…` (before the set-piece cell fix: the
  set-piece bytes `7E51728B…`, md5 `DECAAAAA…`); every older value below also needs it at 0)
  (round F FD feature 6, 2026-12-05: SET PIECES, default rolled 3..8 per seed,
  `TD5RE_TG_SETPIECES` (0 = the old Moscow-only table); the pool mixes level023's pieces,
  7 lifted from other shipped tracks and 7 generator-built ones (`re/tools/tg_built_pieces.py`),
  in per-seed landmark page SLOTS; plus at most one road-through ARCH, `TD5RE_TG_ARCH`
  (-1 rolled at `TD5RE_TG_ARCH_PCT` 60, 0 off, 1 forced; 99991 rolls none, STRIP unchanged).
  With `TD5RE_TG_SETPIECES=0` it is the prefab-roof bytes: MODELS sha256 `BE77E2E9…`, md5
  `12DE9935…`, TEXTURES `0D516215…`; every older value below also needs it at 0)
  (round F FD prefab roofs, 2026-12-05: `re/tools/td5_assetlib.py` attach_raised keeps
  a landmark's raised non-flat "ground"-role parts as structure, so L23.lm11's roof cone
  and parts of lm01/lm02/lm03/lm14 come back; 163 landmark pages, was 161. This is a data
  change with no knob: the bytes before it were MODELS sha256 `DB543601…`, md5 `7A1B993A…`,
  TEXTURES `46F49DC9…`, and every older value below is from the old prefab data)
  (round F FD feature 5, 2026-12-05: DIVIDED stretches, default rolled 0..3 per seed,
  `TD5RE_TG_DIVIDED`; 99991 rolls none, so these bytes are unchanged)
  (round F FD feature 4, 2026-12-04: ROUNDABOUTS, default rolled 0..2 per seed,
  `TD5RE_TG_ROUNDABOUTS`; 99991 gets one 25 m town ring at span 977. With it at 0
  MODELS sha256 `7C3C2B73…`, md5 `502F443E…`, STRIP `41EB277E…`, TEXTURES `46F49DC9…`;
  every older value below also needs `TD5RE_TG_ROUNDABOUTS=0`)
  (round F FD stall fix, 2026-12-04: an ACUTE block turn has a radius of at least
  6000 units, `TD5RE_TG_ACUTE_MIN_RADIUS`; with it at 0 MODELS `3876B04B…`, STRIP
  `C7092727…`. Since this, 99991 has no left fork: the fd1 rows race seed 1036.
  Round F FD item C, same day: no road span open over water. A water deck
  survives a planned fork window, `TD5RE_TG_WATER_OVER_FORK`; water is decked
  whatever the BRIDGES roll, `TD5RE_TG_WATER_DECK_ALWAYS`; a forced conform keeps
  its water deck as long as the water, `TD5RE_TG_BRIDGE_WATER_MAX` 96 being a soft
  cap the audit WARNs past. These three and the radius floor at 0 give
  the fixes A+B bytes: MODELS sha256 `81A6E563…`, md5 `94310817…`, STRIP
  `36247E71…`, TEXTURES `46F49DC9…`
  (round F FD fixes A+B, 2026-12-04: a STAGE gantry over each intermediate
  checkpoint, `TD5RE_AUTOTRACK_STAGE_BANNERS` default 1, and no lane change on or
  after a tight bend, `TD5RE_TG_LANE_BEND_GUARD` default 1; TEXTURES has 4 more
  pages whatever the knobs). With those two at 0 it is MODELS
  sha256 `9EAD1564…`, md5 `77E81821…`, STRIP `84925962…` (round F FD feature 2,
  2026-12-04: the 260-span long branch, `TD5RE_R8_SHAPE_LONGBRANCH` default 1,
  buildings along city corridors, `TD5RE_TG_CORRIDOR_BUILDINGS` default 1, and
  fork spans carry the lane base of the road they join, `TD5RE_TG_FORK_LANE_BASE`
  default 1, STRIP only: with it at 0 STRIP is `E7EDE510…`). With
  those two at 0 it is the round F FD feature 1 bytes: sha256 `F40774B3…`, md5
  `45338A44…`, STRIP `4E9973B4…` (bypasses may lie on the LEFT, `TD5RE_TG_NET_LEFT`
  default 1, and every bypass bow is rounded, `TD5RE_TG_BYPASS_SMOOTH` default 2);
  every older value below also needs those two at 0 (and the two of fixes A+B and the three of item C). With `TD5RE_TG_NET_LEFT=0
  TD5RE_TG_BYPASS_SMOOTH=0` it is the round Z bytes: sha256 `63F4D047…`, md5
  `20E55F6F…`, STRIP `0641EDB7…` (round Z ZI, 2026-12-02: seed 99991 rolls
  RUN-OFF NONE and its finish now sits 12 spans before the end wall, so the
  finish gantry is built); the older values below also need those two knobs. With `TD5RE_AUTOTRACK_RUNOFF_MIN=0` it is the round Y
  bytes: sha256 `B3427F8D…`, md5 `FA502CCE…` (YF's water plane follows the
  river + over-water audit). With that and `TD5RE_YF_WATER_FOLLOW=0` and
  `TD5RE_YF_WATER_AUDIT=0` it is still the round S bytes: sha256 `E2F1F33C…`,
  md5 `43FA3161…`. TEXTURES `5B4E005A…` before round F FD fix A.
- **Live-control socket** (dev builds): `td5re.exe --Control=1` (or `[Control]
  Enabled=1`) opens a localhost UDP command socket (`127.0.0.1:37060`,
  `TD5RE_CONTROL_PORT` override; default OFF) so an external process can drive
  a running game — launch/abort races, jump screens, get/set whitelisted knobs,
  inject input, query state. Game side: `td5mod/src/td5re/td5_control.c`
  (listener thread → ring, drained on the main thread at the top of
  `td5_game_tick`). Driver: the `td5re` MCP server in `scripts/td5re_mcp/`
  (or its stdlib `game_client.py` directly). Compiled out of RELEASE.
- **Fast free-cam tours** (dev builds, round 1019 T): `pwsh verify/geo_tour.ps1 -Tag x -Track 60
  (-Poses file | -Picks file | -Spans 561,922 [-TopDown]) [-Extra @{TD5RE_KNOB=v}]`
  (its default `-Track 61` was the deleted strip geo track: a geo slot now races in
  the city, so pass `-Track 60` for the auto track)
  captures EVERY pose of a list in ONE launch (world poses, picks, or span-relative
  `name:@span,lateral,height,yawrel,pitch`, corridor spans included) and quits cleanly:
  ~10 s warm, ~26 s cold for 20 poses, vs ~10 min with the old per-round tour scripts
  (now thin wrappers). It reuses the built level (the GENSTAMP no longer hashes the
  `TD5RE_FREECAM_*` knobs), starts only when the scenery is complete, centres the track
  walk on each pose's span (render-only, sim frozen), and the manifest flags any pose
  captured with incomplete scenery. Knobs go ONLY through `-Extra` (the script clears
  `TD5RE_*`). Details: docs/plans/GEO_FORK_VALIDATION.md "Fast tours".

## Fast navigation (read this BEFORE grepping the 10k-line modules)

**Code map first.** `codemap/*.tsv` (gitignored, regenerated by every
`build_all.bat` in the tree that builds, and in the main tree by `/end` right after
its merge; after a merge by hand run `python scripts/gen_codemap.py` in the main
tree; also run it if the directory is missing/stale) answers location questions with ONE grep on a
small file instead of a fan-out over ~145k LOC:

| File | One row per | Ask it |
|------|------------|--------|
| `codemap/functions.tsv` | function (file, line, static/public, name, LOC, desc) | "where is X / how big / what's near it" |
| `codemap/sections.tsv` | `/* ==== */` banner + `SECTION:` anchor (file, line, title) | "give me a Read offset into a giant module" |
| `codemap/xref_g_td5.tsv` | (g_td5 field, file, reads, writes) | "who reads/WRITES this state" |
| `codemap/includes.tsv` | `#include ""` edge | "who includes what" |
| `codemap/statics.tsv` | file-scope mutable static | "where does this module hide state" |

**Routing table — symptom → where to look:**

| Symptom / topic | Start at |
|-----------------|----------|
| Camera (chase, countdown fly-in, spline, spectate) | `td5_camera.c` (presets: `td5_camera_profiles.h`; fly-in gate: `td5_camera_flyin_enabled`) |
| Menu screens, layout, navigation | `FRONTEND_SCREEN_GUIDE.md` FIRST; screen table `td5_frontend.c` + `TD5_ScreenIndex` in `td5_types.h`; per-area `td5_fe_*.c` |
| Race HUD, minimap, pause overlay, split-screen panes | `td5_hud.c` (SECTION anchors: filler pane, vector minimap) |
| Vehicle physics, collisions, suspension | `td5_physics*.c` (V2V/V2W: `_collision`; PORT-ONLY tuning: `_assists`) |
| AI drivers, rubber-band, traffic | `td5_ai.c` (SECTION anchors: smart_*, trf_dyn_*, traffic lifecycle) |
| Track geometry, span contacts, position walker | `td5_track.c` (SECTION anchors: contact resolvers, walker) |
| Game modes (cop chase, drag, battle, cup) | `td5_game.c` mode config + `td5_damage.c`; read-only queries: `td5_race_state.h` |
| Netplay, lockstep, desync | `td5_net.c` + `td5_msvc_rand.c` (determinism); restart/seed: `td5_game.c` pause path |
| Texture/blend/z render states, foliage AA | `ddraw_wrapper/src/d3d12_backend.c` (state cache; `Backend_IsFoliageAA`) |
| Mesh draw, culling, banners, billboards | `td5_render*.c` |
| Auto track: world heightfield, sea, rivers, occupancy raster | `td5_tg_world.c` (docs/plans/AUTOTRACK_TOPOLOGY.md) |
| Auto track: road walk, steering, bridge/tunnel detection, grade profile | `td5_tg_road.c` (`[STRUCT]`/`[STEER]` log lines; `TD5RE_TG_BRIDGE_MAX`/`_TUNNEL_MAX`) |
| Auto track: side streets, back streets, loops, bypass corridors, NETWORK.JSON | `td5_tg_network.c` (mouth table; audit `re/tools/tg_network_audit.py`) |
| Asset loading (zips, TGA, levels, cars) | `td5_asset.c` (+ `td5_assetsrc.c` pack-on-load) |
| Mods folder (mods/, load order, MODS screen, netplay mod hash) | `td5_mods.c` + `td5_fe_mods.c` (docs/MODDING.md) |
| Mod scripts (sandboxed Lua 5.4: events, API, budgets) | `td5_script.c` (+ `td5_lua_vendor.c`, `deps/lua/`; docs/MODDING.md "Scripts") |
| Sound / music / internet radio | `td5_sound.c` / `td5_music.c` / `td5_radio.c` |
| "Is this behavior a bug?" | `EXPECTED_BEHAVIOR.md` |
| "What did the ORIGINAL do?" | grep `re/ghidra_export/` (see RE section below) |
| Architecture direction / where does new state go | `STRUCTURE_ROADMAP.md` + the g_td5 ownership contract in `td5re.h` |

## Source port modules

The table below is GENERATED from `srcs.txt` + each module's own header
comment — regenerate after adding/splitting modules with
`pwsh scripts/gen_module_table.ps1 -Write`. Never hand-edit between the markers.

<!-- BEGIN MODULE TABLE (generated by scripts/gen_module_table.ps1 - do not hand-edit) -->
| File | Responsibility |
|------|---------------|
| `td5re.c` | Master module table, global state, init/shutdown |
| `td5_game.c` | Main game loop, state machine, game flow |
| `td5_physics.c` | Vehicle dynamics, suspension, collision |
| `td5_physics_assists.c` | PORT-ONLY vehicle-dynamics assists & tuning |
| `td5_physics_collision.c` | V2V + V2W collision (byte-faithful + hitbox layer) |
| `td5_physics_drivetrain.c` | Engine, transmission, drive torque, gravity |
| `td5_physics_suspension.c` | Suspension, wheel contacts, pose integration |
| `td5_track.c` | Track geometry, segment contacts, strip data |
| `td5_track_parser.c` | MODELS.DAT parsing (S6 module split, see REFACTOR_PLAN.md) |
| `td5_track_registry.c` | runtime registry for custom (user-built) tracks. |
| `td5_strip_overrides_data.c` | per-track strip surface overrides (g_perTrackStripAttributeOverrides 0x0046CB10) |
| `td5_geo.c` | GEO TRACK: real-world terrain source for the auto-track |
| `td5_geo_roads.c` | GEO TRACK: real OSM road graph (ROADS.JSON) reader (PORT-ONLY) |
| `td5_roam_cache.c` | GEO FREE ROAM: the cache ROADS reader (PORT-ONLY). |
| `td5_geo_buildings.c` | GEO TRACK: real OSM building footprints and area |
| `td5_geo_landmarks.c` | GEO TRACK: which footprints belong to one LANDMARK (PORT-ONLY) |
| `td5_geo_signals.c` | GEO TRACK: traffic-signal nodes + the lamp cycle |
| `td5_geo_footways.c` | GEO TRACK: real OSM pedestrian ways (FOOTWAYS.JSON) |
| `td5_geo_sidewalk.c` | GEO TRACK: where a pavement's WIDTH comes from |
| `td5_geo_route.c` | GEO TRACK: route + condition, in C (PORT-ONLY) |
| `td5_roam_height.c` | GEO FREE ROAM: height from the SOURCE rasters, by window |
| `td5_roam_ribbon.c` | GEO FREE ROAM: street ribbons + heights (PORT-ONLY, |
| `td5_roam_world.c` | GEO FREE ROAM: the street GRAPH (PORT-ONLY, F1 task T3). |
| `td5_roam_junction.c` | GEO FREE ROAM: junction CLUSTERS and their PATCH |
| `td5_roam_tile.c` | GEO FREE ROAM: tile assembly + the ROAMTILE file |
| `td5_roam_locate.c` | GEO FREE ROAM: the road locator (PORT-ONLY, F1 task T6b). |
| `td5_roam_mode.c` | GEO FREE ROAM: the ROAM game mode (PORT-ONLY, F2 task A). |
| `td5_roam_physics.c` | GEO FREE ROAM: the contact provider + the resident set |
| `td5_roam_drive.c` | GEO FREE ROAM: scripted drive + verdict for the `roam` selftest rows |
| `td5_roam_render.c` | GEO FREE ROAM plain road + ground render (PORT-ONLY, F2-C). |
| `td5_roam_scenery.c` | GEO FREE ROAM: the SCENERY layer of one tile (PORT-ONLY, |
| `td5_roam_furniture.c` | GEO FREE ROAM: street FURNITURE of one tile (PORT-ONLY, |
| `td5_roam_rails.c` | GEO FREE ROAM: RAILWAYS of one tile (PORT-ONLY, roam ID). |
| `td5_roam_plaza.c` | GEO FREE ROAM: PLAZA FURNITURE AND MONUMENTS of one tile (PORT-ONLY, roam LD). |
| `td5_roam_stadium.c` | GEO FREE ROAM: STADIUMS and SPORTS PITCHES of one tile (PORT-ONLY, roam PB). |
| `td5_roam_landmark.c` | GEO FREE ROAM: the LANDMARK LIBRARY (Tier B, PORT-ONLY, round F FE). |
| `td5_roam_setpiece.c` | GEO FREE ROAM: the shipped SET PIECES in the city's parks (PORT-ONLY, round F FE feature 3). |
| `td5_roam_cut.c` | GEO FREE ROAM: CUTTINGS, the walls of a road that runs under the ground (PORT-ONLY, roam NC). |
| `td5_roam_shops.c` | GEO FREE ROAM: shopfronts and the ground-floor identity of a footprint |
| `td5_roam_muni.c` | GEO FREE ROAM: the MUNICIPAL LINE of a block (PORT-ONLY, roam NA). See td5_roam_muni.h. |
| `td5_roam_outskirts.c` | GEO FREE ROAM: poles, wires, guard rails, gates outside the casco |
| `td5_roam_greenhouse.c` | GEO FREE ROAM: arched greenhouses on the horticulture belt's footprints (PORT-ONLY, |
| `td5_roam_partido.c` | GEO FREE ROAM: the place boundary + the light street layer (PORT-ONLY, F9b). |
| `td5_roam_rebase.c` | GEO FREE ROAM: dynamic world-origin rebasing (PORT-ONLY, F9b). |
| `td5_roam_stream.c` | GEO FREE ROAM: tile streaming (PORT-ONLY, F3-A). |
| `td5_roam_route.c` | GEO FREE ROAM: the route model + planner (PORT-ONLY, F5-A). |
| `td5_roam_rules.c` | GEO FREE ROAM: posted speed limits + turn restrictions of the real map (PORT-ONLY, roam LG). |
| `td5_roam_lanes.c` | GEO FREE ROAM: bus-lane / bike-lane paint data (PORT-ONLY, roam PA). |
| `td5_roam_route_ui.c` | GEO FREE ROAM: route planner input + drawing (PORT-ONLY, F5-A). |
| `td5_roam_barrier.c` | GEO FREE ROAM: NFSU2 route barriers (PORT-ONLY, F6-A). |
| `td5_roam_race.c` | GEO FREE ROAM: the sprint race flow (PORT-ONLY, F6-B). |
| `td5_roam_race_wall.c` | GEO FREE ROAM: the racer-only barrier collision layer (PORT-ONLY, F6-B). |
| `td5_roam_lap.c` | GEO FREE ROAM: lap counting on a closed route polyline (PORT-ONLY, F9a). |
| `td5_roam_race_drive.c` | GEO FREE ROAM: the `roam-sprint` self-test (PORT-ONLY, DEV-ONLY, F6-B). |
| `td5_roam_wall_test.c` | GEO FREE ROAM: the `roam-walls` test (PORT-ONLY, DEV-ONLY, round H task HE). |
| `td5_roam_handoff.c` | GEO FREE ROAM: a route handed from the frontend to the next roam session |
| `td5_roam_tvcam.c` | GEO FREE ROAM: the TV-style replay camera of a city race (PORT-ONLY, round G GE item 1). |
| `td5_roam_ai.c` | GEO FREE ROAM: AI racers on the planned route (PORT-ONLY, F7). |
| `td5_roam_traffic.c` | GEO FREE ROAM: ambient traffic on the street graph (PORT-ONLY, F8). |
| `td5_roam_cops.c` | GEO FREE ROAM: police on the street graph (PORT-ONLY, F10). |
| `td5_roam_cops_test.c` | GEO FREE ROAM: the `roam-cops` self-test drive + verdict (PORT-ONLY, DEV-ONLY, F10). |
| `td5_police.c` | POLICE PURSUIT for the normal races (PORT-ONLY, round H HH). Contract and rules: td5_police.h. |
| `td5_police_test.c` | the `police` self-test drive + verdict (PORT-ONLY, DEV-ONLY, round H HH). |
| `td5_ib_test.c` | round I IB self-test rows: stop-span brake, split-screen voices, frontend render scale (PORT-ONLY, DEV-ONLY). |
| `td5_roam_gcensus.c` | GEO FREE ROAM: planner street graph vs drivable surface census |
| `td5_roam_groundfix.c` | the ground held at or under the road, shared by the renderer and the scenery. |
| `td5_roam_pavecensus.c` | GEO FREE ROAM G4b: pavement vs ground-as-drawn census (PORT-ONLY, DEV-ONLY). |
| `td5_roam_ram_test.c` | GEO FREE ROAM: the `roam-ram` self-test (PORT-ONLY, DEV-ONLY, F8e). |
| `td5_geo_tiles.c` | OUTBOUND-ONLY OSM raster tile client. See td5_geo_tiles.h |
| `td5_trackgen.c` | procedural (AUTO-GENERATED) track builder: spec, RNG, centerline, elevation, strip + routes, scenery orchestration, build/regenerate entry points (PORT-ONLY) |
| `td5_tg_world.c` | auto-track WORLD: seeded heightfield (sea, coast, rivers, mountains, flats), sparse conform/occupancy overlay, terrain classes |
| `td5_tg_road.c` | auto-track ROAD on the WORLD: terrain-steered centerline walk, structure table (bridge/tunnel by terrain, not by hash), grade-limited terrain-following elevation, road-bed conform |
| `td5_tg_network.c` | auto-track STREET NETWORK: planar road graph (city streets, avenues, back streets, bend continuations, country loops, underpass crossings) validated on the world occupancy raster; the (span,side) street authority; NETWORK.JSON |
| `td5_tg_branch.c` | auto-track BRANCHES: fork corridors, long diverging branch, carriageway query, branch pavement + avenue divider |
| `td5_tg_divided.c` | auto-track DIVIDED stretches: an oncoming carriageway apart from the race road (PORT-ONLY, round F FD feature 5) |
| `td5_tg_guard.c` | auto-track GUARD: on-road geometry backstop, MESHTAG sidecar, pavement provenance marks, over-water / coast audits |
| `td5_tg_city.c` | auto-track CITY: bend-fold authority, facade walls, turn continuation, pavement geometry, run-end census, side-street occupancy, street furniture |
| `td5_tg_s3d.c` | GEO: OSM Simple 3D Buildings mass + roof for FREE ROAM (PORT-ONLY, roam JC). |
| `td5_tg_streets.c` | auto-track SIDE STREETS: direction, occupancy, intersections, parks + houses, real intersections, infill, measurement sweeps |
| `td5_tg_terrain.c` | auto-track TERRAIN + BIOMES: trees, props, road surfaces, biome table + adjacency, snow, sea, outskirts, topo authority, forest side roads, tree bands, ponds, ground chain, gantry/sign context |
| `td5_tg_bridge.c` | auto-track BRIDGES, TUNNELS, OVERPASSES and WATER: water plane, bore vs underpass, portal, overpass, run coalesce, structural tie, median faces, measurement harness |
| `td5_tg_furniture.c` | auto-track roadside FURNITURE: guardrails, start/finish gantry, curve direction signage, geo traffic lights |
| `td5_tg_mastarm.c` | GEO TRACK: mast-arm traffic lights + street-name plates |
| `td5_tg_prefab.c` | auto-track PREFABS: shipped set-piece geometry lifted out |
| `td5_tg_pages.c` | auto-track TEXTURES.DAT: every page emitter (procedural + real shipped pages) |
| `td5_trackgen_preview.c` | background route-preview worker (PORT-ONLY). |
| `td5_trackgen_stream.c` | streamed scenery worker (PORT-ONLY). |
| `td5_ai.c` | AI routing, rubber-banding, traffic, script VM |
| `td5_ai_traffic.c` | Traffic subsystem (S5 module split, see REFACTOR_PLAN.md) |
| `td5_ai_line.c` | SMART racing line (PORT-ONLY, round Z ZC) |
| `td5_render.c` | Scene setup, mesh transform, frustum cull |
| `td5_render_effects.c` | Per-actor render effects & world billboards |
| `td5_render_mesh.c` | Scene rendering: meshes, actors, spans, texture cache |
| `td5_render_pipeline.c` | Trig, matrix/vector ops, projection pipeline |
| `td5_frontend.c` | Menu screens, screen table, navigation |
| `td5_fe_net.c` | frontend screens: net play / multiplayer lobbies. |
| `td5_fe_race.c` | frontend screens: race setup + post-race flow. |
| `td5_fe_menu.c` | frontend screens: boot flow + main menu + options. |
| `td5_fe_mp_setup.c` | Multiplayer setup: split layouts, car-select grid, |
| `td5_fe_carstats.c` | Car stat bars + physics-derived MORE STATS panel |
| `td5_fe_devscreens.c` | CHANGELOG + PENDING TO TEST dev screens |
| `td5_fe_mods.c` | frontend screen: MODS (OPTIONS > MODS) (PORT-ONLY, round F FF). |
| `td5_fe_chaos.c` | CHAOS CO-OP frontend: the CHAOS TEAMS seat/role board |
| `td5_fe_geo.c` | GEOSPATIAL TRACK GENERATOR: the in-game map + route builder |
| `td5_font.c` | runtime TTF glyph cache (stb_truetype). See td5_font.h. |
| `td5_i18n.c` | runtime string localization (PORT-ONLY). See td5_i18n.h. |
| `td5_hud.c` | Race HUD, minimap, text rendering, pause menu overlay |
| `td5_minimap_streets.c` | surrounding street network for the in-race minimap |
| `td5_sound.c` | Sound playback, vehicle audio, ambient, CD |
| `td5_music.c` | Pluggable music-backend seam (see td5_music.h). |
| `td5_radio.c` | Internet-radio music backend (see td5_radio.h). |
| `td5_input.c` | Input polling, controller config, force feedback, |
| `td5_asset.c` | ZIP archive reading, TGA decoding, mesh parsing, asset loading |
| `td5_assetsrc.c` | Editable-source "pack-on-load" asset layer. |
| `td5_carbalance.c` | tracked per-car carparam corrections (PORT-ONLY). |
| `td5_mods.c` | the MODS folder: drop-in mods with a manifest and a load order (PORT-ONLY). |
| `td5_mods_share.c` | netplay MOD DOWNLOAD (PORT-ONLY, round G GB item 4). |
| `td5_script.c` | MOD SCRIPTING: sandboxed Lua 5.4 per mod, run at sim ticks (PORT-ONLY). |
| `td5_lua_vendor.c` | (vendored third-party) Lua 5.4.7 compiled as ONE translation unit |
| `td5_customcar.c` | drop-in custom-car discovery (see td5_customcar.h). |
| `td5_horns.c` | selectable car-horn catalogue (see td5_horns.h). |
| `cJSON.c` | (vendored third-party) |
| `td5_inflate.c` | DEFLATE decompressor bridge |
| `td5_save.c` | Config/cup save/load with XOR encryption |
| `td5_config.c` | shared TD5RE_* environment-knob accessors. See td5_config.h. |
| `td5_alloc_log.c` | raw-CRT allocation logger. See td5_alloc_log.h. |
| `td5_pending.c` | Dev/QA "pending to test" checklist + in-game overlay. |
| `td5_net.c` | Multiplayer protocol, lockstep sync |
| `td5_upnp.c` | Minimal UPnP IGD port-mapping client (see td5_upnp.h). |
| `td5_camera.c` | Chase cam, trackside cam, spline cam, camera transforms |
| `td5_pick.c` | dev-only free-cam geometry/texture PICKER. See td5_pick.h. |
| `td5_replay.c` | full ghost-state "View Replay" recorder (PORT-ONLY). |
| `td5_vfx.c` | Particles, tire tracks, smoke, weather, billboards, taillights |
| `td5_light.c` | Dynamic light system (foundation) + vehicle headlight emitter |
| `td5_light2.c` | Lighting rework v2 (P0 infrastructure) |
| `td5_material.c` | Material identity table (lighting rework P0 / RT2-P5) |
| `td5_rt.c` | game-side ray-traced lighting layer (LIGHTING QUALITY: HIGH). |
| `td5_rt_bench.c` | LIGHTING tier from a measured ray-tracing benchmark (PORT-ONLY, round F FC item 4). |
| `td5_damage.c` | GTA4-style car damage system (PORT-ONLY) |
| `td5_tutorial.c` | First-race controller-tutorial overlay (PORT ENHANCEMENT). |
| `td5_chaos.c` | CHAOS CO-OP: seat table, role map, rotation (PORT-ONLY) |
| `td5_chaos_fold.c` | CHAOS CO-OP: N-seat -> 2-car input fold (PORT-ONLY) |
| `td5_laneassist.c` | optional steering aid (PORT-ONLY, default OFF) |
| `td5_fmv.c` | FMV playback module (replaces EA TGQ codec) |
| `td5_benchmark.c` | Benchmark frame-rate capture + report |
| `td5_trace.c` | Modular per-module CSV race-trace emitter |
| `td5_inputscript.c` | scripted input harness (see td5_inputscript.h) |
| `td5_selftest.c` | in-session automated test suite (PORT-ONLY, DEV-ONLY) |
| `td5_control.c` | live-control MCP transport (PORT-ONLY, DEV-ONLY) |
| `td5_trig_lut_data.c` | baked 12-bit trig LUT data (dumped from the original exe) |
| `td5_profile.c` | per-phase frame profiler (see td5_profile.h). |
| `td5_hitchwatch.c` | DEV-only main-thread stall sampler (PORT-ONLY, roam F3-B). |
| `td5_jobs.c` | fork/join worker pool (Win32 CONDITION_VARIABLE based). |
| `td5_rcmd.c` | per-pane CPU render command list. See td5_rcmd.h. |
| `td5_platform_win32.c` | Win32 platform layer for TD5RE |
| `td5_platform_win32_fs.c` | Filesystem/memory platform primitives |
| `td5_platform_win32_log.c` | Threading + multi-file logging platform primitives |
| `td5_platform_win32_audio.c` | Audio-device platform primitives (DirectSound8, |
| `td5_platform_win32_window.c` | Window/Display + Timing platform primitives |
| `td5_msvc_rand.c` | MSVC-compatible rand()/srand() override. |
| `main.c` | Standalone entry point for TD5RE source port |
<!-- END MODULE TABLE -->

Key headers: `td5_types.h` (structs, verified against 0x388 actor stride),
`td5re.h` (global state `g_td5` + INI struct), `td5_platform.h` (platform API +
`TD5_LOG_*`), `td5_camera_profiles.h` (chase-preset tables),
`td5_orig_globals.h` (Ghidra name ↔ port name mapping, documentation only).

## Key constants (from RE)

| Constant | Value | Meaning |
|----------|-------|---------|
| Actor stride | `0x388` (904 bytes) | sizeof(Actor) in original binary |
| Max racers | 6 | Player + AI cars |
| Max traffic | 6 | Background vehicles |
| Fixed-point shift | 8 | 24.8 format |
| Angle full circle | `0x1000` (4096) | Internal angle units |
| Game heap | 24 MB | Initial allocation |
| Frontend screens | 30 | Screen table entries |

## RE conventions

- **Address references**: Use Ghidra virtual addresses (e.g., `0x00401234`)
- **Function naming**: Match Ghidra names; use `td5_<module>_<verb>_<noun>` for new names
- **Fixed-point**: Coordinates use 24.8 fixed-point. As of the Wave S1 refactor
  (2026-07-10), raw shifts (`>> 8` / `<< 8`) are **no longer** the blessed style
  for the 24.8 truncate/scale idiom — readability now outranks literal
  Ghidra-shift fidelity, per docs/plans/REFACTOR_PLAN.md's north star. Use the shared
  `td5_fp.h` macros instead: `FP_TRUNC(x)` (was `(x) >> 8`), `FP_SCALE(x)`
  (was `(x) << 8`), `FP_ANGLE(x)` (was `((x) >> 8) & 0xFFF`). Each macro is a
  pure syntactic wrapper — same operator/operand/type — so conversions are
  bit-identical; verify via golden traces when touching golden-guarded modules.
  NOT every `>> 8` is this idiom — ARGB color-channel pack/unpack and raw
  byte-array deserialization also happen to shift by 8 and must stay raw
  shifts (converting those would be a false positive, not a fixed-point op).
  `FP_TO_FLOAT(x)` (unrelated, float conversion) stays as-is in existing
  port-only code (e.g. td5_vfx.c).
- **Structs**: Defined in `td5_types.h`; verify field offsets against `0x388` actor stride
- **Calling convention**: `__stdcall` for original functions, `__cdecl` for source port
- **BGRA**: Original uses BGRA color order (not RGBA)

## MCP servers (project-local)

| Server | Purpose | Auto-invoke when |
|--------|---------|-----------------|
| `ghidra` | Static decompilation, function rename, struct defs | Analyzing original binary |
| `x64dbg` | Live debugging, breakpoints, register inspection | Step-debugging TD5_d3d.exe (requires x32dbg install) |
| `microsoft-learn` | Win32 API / DirectX / DXGI docs | Any Win32/DX API lookup |
| `frida-game-hacking` | Runtime hooking, memory scan, AoB patterns | Observing runtime behavior of TD5.exe |
| `codebase-memory` | Cross-reference source port (2286 nodes; index predates the 2026-07 module splits — re-index before trusting, or prefer `codemap/*.tsv` which every build refreshes) | Navigation across source modules |
| `pyghidra-mcp` | Headless multi-binary Ghidra analysis | Cross-binary call tracing |
| `radare2` (pending) | Quick binary triage, 26+ tools | Fast analysis without Ghidra startup |
| `semgrep` | C static analysis (OSS, tools deprecated) | Use Bash semgrep directly |
| `td5re` | Drive a RUNNING dev td5re.exe (launch/abort races, jump screens, get/set knobs, inject input, screenshot, tail logs) via the live-control socket | Interactive/automated in-game testing — see `scripts/td5re_mcp/` |

**Frida attach:** `attach("TD5.exe")` or `attach("TD5_d3d.exe")` — process must be running.
**codebase-memory index:** `td5mod/src/td5re` only (deps/mingw crashes the indexer).

### Ghidra: offline export first, live master second

**Before opening live Ghidra, grep `re/ghidra_export/`** — the full annotated decompilation as text
(`functions/0x<addr>_<Name>.c`, `symbols.csv`, `globals.csv`, `structs.h`; see its README). It answers
most "what did the original do?" questions with zero locking, and facts found there count as confirmed
decompilation data (`[CONFIRMED @ 0xADDR]`). Live Ghidra is only needed for interactive xref exploration
or writing annotations. Regenerate the export after annotation work:
`ghidra/ghidra_12.0.3_PUBLIC/support/analyzeHeadless.bat ghidra TD5 -process TD5_d3d.exe -noanalysis -readOnly -scriptPath scripts -postScript ExportAllDecomp.java`

Also: fixes/features that are **TD5RE-only** (no original counterpart — arcade, lane assist, drag mode,
selftest, MP extensions, etc.) need **no** original-binary research at all — see the triage step in `/fix`.

### Live Ghidra (rare — open the master project directly)

The pool of project clones was retired 2026-07-03 (with `re/ghidra_export/` there is no parallel live
access to arbitrate; `ghidra/pool/` now holds only the `TD6_re` side project). For the rare live session:

`project_program_open_existing(project_location="C:/Users/maria/Desktop/Proyectos/TD5RE/ghidra", project_name="TD5", program_name="TD5_d3d.exe", read_only=true)`

**HARD RULE: `read_only=true` for all research.** `read_only=false` is reserved for `/ghidra-apply`
(annotation writes; single writer, one at a time), which must regenerate `re/ghidra_export/` afterwards.
If open fails with LockException and no Ghidra session is actually running, the lock is stale —
`rm -f ghidra/TD5.lock ghidra/TD5.lock~` and retry.

## Debug shortcuts (in-race)

- **F12** — toggle the collision-wireframe overlay (white = wall rails, cyan = span boundaries, yellow = player's current span). Mirrors `td5re.ini [Debug] Collisions` and `--DebugCollisions=N`.

## Known issues / current work

See `td5mod/src/td5re/EXPECTED_BEHAVIOR.md` for full behavioral spec.

## Semgrep (local scan)

```bash
# Run directly — MCP tool is deprecated in OSS version
semgrep --config=auto --lang=c --quiet td5mod/src/td5re/
```

## Delegating read-only analysis (repo-fleet worker)

Workspace policy (Proyectos): read-only analysis goes to the worker account (account2/Accenture —
headless, never prompts, doesn't burn this account's quota). A user-level PreToolUse gate denies plain
local Agent/Task spawns under Proyectos; prefix an agent prompt with `[local]` only for the keep-local
cases below.

Delegate one task (result prints to stdout; add `-Model haiku|sonnet` for bulk, default is opus):

```
pwsh -NoProfile -File "C:\Users\maria\Desktop\Proyectos\.claude\skills\repo-fleet\scripts\delegate.ps1" -Prompt "<task>" -Repo TD5RE
```

**Good delegation targets here** (read-only over the working tree — the worker has Read/Grep/Glob):
- stub/TODO/FIXME/divergence audits across the 28 port modules
- cross-referencing ported code in `td5mod/src/td5re/` against `re/analysis/` exports; RVA /
  `FUN_XXXXXXXX` lookups in already-exported sources and docs
- convention sweeps (fixed-point usage, BGRA order, `__stdcall`/`__cdecl`, naming) and consistency hunts
- summarizing/drafting docs from sources; reviewing committed diffs read-only via `.git`

**Keep local** (`[local]` prefix or in-session): anything needing Ghidra/x64dbg/frida MCP, builds,
running the game/dev harness, semgrep, edits/writes, git mutations.


## Voice and tone (writing as Mariano)

Before drafting ANY text that goes out under Mariano's name (emails, Teams messages, DMs, slide copy,
CV/portfolio prose, replies, nudges, status reports), read [VOICE.md](C:\Users\maria\Desktop\Proyectos\VOICE.md).

Non-negotiables from that file: no em-dashes, no semicolons, no emoji, no ellipsis, no intensifiers
(`very`/`really`/`significantly`), never invent a metric. Fact before ask, verdict first, emphasis by
number not adjective. Match his language (ES/EN) rather than switching it.
