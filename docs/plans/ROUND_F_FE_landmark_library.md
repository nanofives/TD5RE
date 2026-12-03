# Round F FE, feature 1: the LANDMARK LIBRARY (Tier B) in free roam

TD5RE-only (free roam). RE basis: N/A.

## Goal

The notable buildings of La Plata, Berisso and Ensenada get a dedicated model in the free-roam city instead of the
generic OSM extrusion: a model picked from a library folder by OSM id, wikidata or name. Each one is built from
the real footprint plus authored parametric pieces (towers, domes, porticos, spires, turrets, vaults), and a
hand-made mesh can be dropped in as a pure asset operation.

## What exists today

- `td5_roam_scenery.c` `sc_emit_buildings` (~:2549): every OSM / Overture / S3D-relation footprint of the 3x3 halo
  goes through the vetoes, the clearance and `tg_geo_emit_building_core` (td5_tg_city.c), which hands free roam to
  `tg_s3d_build` (td5_tg_s3d.c, Simple 3D Buildings: parts, roof shapes, courtyards, civic pages).
- Tiers (GEO_LANDMARKS.md section 3): A (OSM 3D) is done, C (Moscow set pieces) is off in roam since IB
  (`TD5RE_ROAM_LM_PREFAB=0`), D is generic. **Tier B does not exist.**
- The cache already carries what matching needs: `name` and `tags.wikidata` on BUILDINGS records and on
  S3D_RELATIONS.JSON relations. **No new fetch is needed** (no network, no budget).
- Textures: roam faces name pages of the roam host TEXTURES.DAT (fixed block + runtime sign pages up to page 800).

## Design

- **Library**: `re/assets/library/<id>/LANDMARK.JSON` (+ optional `MODEL.OBJ`). The tracked seed lives in
  `re/tools/landmark_library/`. `re/tools/geo_landmark_library.py install` copies it in place.
  `census` resolves every entry against the cache offline.
- **Match** (`td5_roam_landmark.c`), first hit wins: `osm` (`w<id>` / `r<id>`), then `wikidata` (`Q<n>`), then
  `name` (accent-folded, lowercase, alphanumerics only, FNV-1a). Optional `place` filter.
- **Replace modes**: `none` keeps the OSM mass and its parts and adds pieces. `parts` hides every building:part,
  Overture blob and other footprint whose centroid is inside the outline, and keeps the outline as the base.
  `all` also hides the outline: pieces or mesh only.
- **Base**: optional override of the outline's height, roof shape, roof height, wall / roof colour and civic flag. It
  still goes through the S3D core, so courtyards, civic pages and carriage arches keep working.
- **Frame**: the minimum-area box of the ring. Its FRONT is the side facing the nearest plaza within 150 m, else the
  nearest street, else a compass `facing` from the entry. Pieces use box-normalised `at` (u right, v front, -1..1),
  sizes in metres or box fractions, heights in metres over the base.
- **Pieces**: `box` (cap flat / pyramid / hip / gable / mansard / dome / barrel), `cyl` (n sides, cap flat / cone /
  dome / onion / spire), `spire` (needle), `portico` (columns + entablature + pediment), `steps`.
  Pages by palette name (`plaster`, `palace`, `stone`, `stone_grey`, `brick`, `stone_gable`, `slate`, `cast`,
  `metal`, `white`) or `page:N`, tinted per vertex.
- **Mesh drop-in**: `MODEL.OBJ` in metres (+X right, +Y up, +Z front, origin = box centre at the base). `usemtl`
  names a palette page. When it loads, it replaces the pieces.
- **Budget / LOD**: `max_quads` per entry (default 6000). Past it, `detail` pieces are dropped first and a cap warning
  is counted. `TD5RE_ROAM_LM_LIB_DETAIL=0` drops every detail piece. All quads of one landmark go to the sub-block of
  its anchor, 128 quads per record. The 256-mesh list cap is already handled by `rr_draw_dl` slicing.
- **Guard**: a piece whose plan meets the drivable surface at its base height is dropped and counted.
- **Knob**: `TD5RE_ROAM_LM_LIB` (default 1; 0 = the round Z scenery, byte for byte).
  `TD5_ROAM_SCENERY_RULES` is bumped, so no stale tile is reused.

## Format / save changes

New untracked asset folder `re/assets/library/` (carried by the LAN manifest, which takes `re/assets/**`). The
ROAMTILE road tiles and PLACE.JSON are untouched (no road-tile rebuild). Scenery is built at run time.

## What could break

The tick-exact sim cannot: scenery is render-only, no collision. What can move are the buildings at the matched
sites (hidden parts) and the tile's scenery bytes (hash). FC (RT feed) reads the same scenery records, and FB
touches no building code.

## Test rows

- `fe-lmlib-census`: `--RoamBuildScenery=list:<tiles of every entry>` census. Landmarks matched, placed,
  pieces, meshes, quads, hidden, cap warnings, guard hits must be 0. Run 3 times with an identical scenery hash, plus
  `--RoamThread=1` for thread determinism.
- `roam` selftest row 3 times with an identical tick hash (sim untouched).
- Frames: `verify/roam/f4a_tour.ps1` spawned at each landmark, read by hand.

## Out of scope

New texture art (library pages need a slot in the roam page zone, follow-up), distance LOD (needs renderer
support), the YPF refinery and port structures (not in the map data as buildings), and authored fills (feature 2).

## Result (2026-12-03)

| entry | match | mode | before (library off) | after |
|---|---|---|---|---|
| museo_la_plata | r1649731 | parts | courtyard ring, red roof | civic stone block, 6-column portico, rounded ends, attic |
| pasaje_dardo_rocha | w23102951 | parts | 28 m purple glass-grid slab | mansard palace, domed central pavilion, end pavilions |
| estacion_la_plata | w540088678 | parts | orange 6-storey office block | stone hall, 2 pyramid-capped towers, gabled entrance (hall vault dropped: over a drive) |
| planetario_observatorio | w576113603 | parts | nothing (green veto) | round drum, silver dome |
| rdn_casa_de_gobierno | w207204616 | parts | nothing (green veto) | palace, 2 cone turrets, central pyramid tower |
| rdn_legislatura | w207204614 | parts | nothing (green veto) | domed block, columned portico |
| rdn_museo_del_muneco | r13928585 | parts | courtyard block | 4 cone turrets, central tower |
| casa_curutchet | w1175788098 | parts | plain box | white box + brise-soleil band (reads as a box) |
| catedral, municipalidad, casa_de_gobierno, legislatura, teatro_argentino | ids | none | OSM building:parts (Tier A) | unchanged, byte-identical tiles |

Census (`--RoamBuildScenery=list:` the 11 tiles): matched 13, placed 13, mesh 0, base overrides 8, pieces 24,
1 piece on a road dropped, hidden inside 2, meshes 16, quads 836, guard_overlaps 0, 0 cap warnings. Tiles hash
400B2B38 on 3 runs and on the worker thread in reverse order. Fixture `verify/roam/fe_lmlib_fixture` (MODEL.OBJ,
replace all): placed 1 by mesh, 19 quads. `roam` row: PASS 6197 ticks, final hash 6EF725CB on 3 runs, the same with
TD5RE_ROAM_LM_LIB=0 and after race-r2-stress-max.

Not in the map data as a building, so not in the library: the YPF refinery, port cranes / grain elevator, the Hipodromo
grandstand (a PARK_RELATIONS track only). Estadio Unico: drawn by td5_roam_stadium.c (bowl), not a footprint record.
