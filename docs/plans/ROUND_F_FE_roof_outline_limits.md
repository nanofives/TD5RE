# Round F FE, feature 4: ROOF AND OUTLINE LIMITS in the free-roam city

TD5RE-only. RE basis: N/A.

## Goal

Lift the limits that left La Plata's landmark buildings short of their real shape in free roam:

1. the 48-point cap on a footprint / relation ring;
2. spire needles and any roof shape the S3D builder lacks;
3. the 3 OSM relations refused as "on a road" (16788567, 1649709 Ministerio de Economia, 16826959);
4. vaults over the carriage arches (`s3d_edge_portals` cut square openings);
5. a facing rule for the set pieces of feature 3 (they were turned by the hash).

## What existed

- `TD5_GEOB_RING_MAX 48`: `geob_ring_parse` decimated every longer ring. 11 building rings and 3 relation rings are
  over 48 points (the Catedral is 182).
- Roof shapes: the parser already maps every OSM `roof:shape` (unknown -> pyramidal). La Plata has gabled 18,
  flat 12, mansard 9, hipped 5, pyramidal 5, round 2, half-hipped 1, skillion 1. No shape is missing. The only gap is
  slenderness: the two Catedral spires (rise 3.26 x their width) were drawn as squat pyramids.
- Relation outlines (`lm_wins 2`) stand over SERVICE ribbons (the courtyard drives) but any junction patch
  (triangle, `seg < 0`) refused them.
- Carriage arches: a square hole in the wall.
- Set pieces: of the two yaws that fit, the hash picks one.

## Design

| Item | Rule | Knob (default 1 / value) |
|---|---|---|
| Ring cap | `TD5_GEOB_RING_MAX 192`; the runtime cap `td5_geob_ring_cap()` decimates to it (building rings, plaza rings, relation rings and their holes budget) | `TD5RE_GEO_RING_MAX` 3..192, 48 = old |
| Needle | a pyramidal or cone roof on a star-shaped ring of at most 96 points whose rise is 4 x its inradius or more gets broach rows: every edge split at its midpoint, rows at 0 / 8 / 40 / 100 % of the rise, radius ring / 0.92 / 0.5 inradius / 0 | `TD5RE_ROAM_S3D_NEEDLE` |
| Relations | a junction patch is let through under a relation outline when every ribbon within its half width + 2 m of the triangle's corners or centre is SERVICE (`sc_patch_service_only`) | `TD5RE_ROAM_REL_SERVICE_PATCH` |
| Vault | each carriage-arch lintel gets 8 spandrel quads between a round head (radius min(half opening, 0.4 x storey)) and the lintel line | `TD5RE_ROAM_S3D_VAULT` |
| Facing | after the spot is chosen, the flip whose local -Z (the front, `tg_prefab_place` convention) points to the nearest street (`roam_nearest_edge`, 200 m) | `TD5RE_ROAM_SETPIECE_FACING` |

`TD5_ROAM_SCENERY_RULES` 25 -> 26. Scenery is visual only: the sim does not see any of it.

Dev log: `TD5RE_S3D_VAULT_LOG=1` names the first vault of each tile (place frame), for tours. A refused landmark
outline now logs the first hit that stopped it (`[ROAM LM] ... stopped by ...`, with the way classes of a patch).

## Results (casco, 462 tiles)

`roam roofs [round F FE]: ring cap 192 points, relation outlines built 24, spire needles 2, vaulted arches 46`.
`roam set pieces`: placed 12, faced to their street 12 (turned round 6). GUARD 0. Build 52 s, max tile 779 ms.

All knobs at their old value: all 462 tiles byte-identical to feature 3 (checked at rules 25, before the bump).
17 tiles change with the knobs on (`log/fe4_tiles.txt`).

The 3 relations:

- **16788567** (tile 6,45): built. Its outline sits over a junction of two service drives.
- **1649709 Ministerio de Economia** (tile 17,55) and **16826959** (tile 22,60): still refused. Both are stopped by
  the junction patch where the courtyard drive meets a residential street (way classes service + residential).
  Letting them through would draw the building over the street mouth. The fix is to clip the outline at that
  street's kerb, a shape change to the real footprint: left for Mariano to decide.

## Rows

- `fe4-roof-census`: `--RoamBuildScenery=list:log/fe4_tiles.txt` 3 times plus `--RoamThread=1 --RoamOrder=rev`:
  tiles hash `5E3CA5FA` in all 4.
- `roam` row: PASS 6197t `6EF725CB` (unchanged).
- Seed 99991 identity: MODELS `63F4D047`, STRIP `0641EDB7`, TEXTURES `5B4E005A` (unchanged).
- Frames, read by hand: the Catedral spires with needles on / off; relation 16788567 on (block) / off (empty lot); a
  vaulted arch at the Casa de Gobierno part 1450354280 (4 poses, round head on, square off); set pieces lm17 (9,46)
  and lm02 (21,46) turned round, lm17 (11,61) and lm20 (18,46) unchanged (already facing).

## Notes

- A set piece's back now faces into its park. lm02 is an arcade fragment with open back walls, seen from inside the
  park.
- The two remaining relations need the kerb clip above.
