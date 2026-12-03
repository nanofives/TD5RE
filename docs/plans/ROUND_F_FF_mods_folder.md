# Round F FF feature 1: the MODS folder

Basis: `re/analysis/modding_strategy.md` Phase 2. TD5RE-only (no original research).

## Goal
A mod is ONE folder dropped into `mods/` next to the exe. It has a small manifest
(`mod.json`) and an `assets/` tree that mirrors `re/assets/`. Enabled mods load in a
defined order; a later mod overrides earlier ones and the base game.

## What exists today
- Every game-data read resolves to a cwd-relative `re/assets/...` path and goes through
  `td5_plat_file_open` / `td5_plat_file_exists` (`td5_platform_win32_fs.c:32,101`), which
  covers the ZIP-to-loose resolver (`td5_asset.c:200-265`), PNG decode
  (`td5_asset.c:1985`), archives (`td5_asset.c:838`), WAVs through `td5_asset_open_and_read`.
- A dozen direct `fopen(..., "rb")` of game data bypass that layer: `td5_asset.c:414,594`,
  `td5_assetsrc.c:44,61`, `td5_game.c:5537`, `td5_hud.c:1184`, `td5_render_effects.c:3626`,
  `td5_track_registry.c:67`, `td5_i18n.c:205`, `td5_font.c:129`, `td5_frontend.c:8620`,
  `td5_platform_win32_audio.c:1068`, `td5_horns.c:80`.
- Custom cars: `td5_customcar.c:50` scans `re/assets/cars/custom_*`. Custom tracks:
  `td5_track_registry.c` reads `re/assets/levels/custom_tracks.json`. Car balance:
  `td5_carbalance.c` patches carparam at the single read choke point.
- LAN updater (`td5re_update.ps1`): downloads only manifest paths (`re/assets/**` + fixed
  meta files, `scripts/make_release_manifest.ps1`) and `-Prune` deletes only under
  `re\assets`. A top-level `mods/` is never written or deleted. Checked by `verify/ff_mods_updater_check.py`.

## Design
- **Folder**: `<exe dir>/mods/<folder>/mod.json` + `assets/...`. `TD5RE_MODS_DIR` overrides
  the root (tests). `TD5RE_MODS=0` turns the whole layer off (A/B knob, default ON).
- **Manifest** (JSON, vendored cJSON, arrays walked by the linked list):
  `format` (1), `id` (`[a-z0-9_-]{1,48}`, unique), `name`, `version`, `author`,
  `description`, `priority` (int, -1000..1000, default 0), `load_after` (ids),
  `provides` (informational tags), `balance` (array of `{car, field, value}`),
  `tracks` (custom_tracks.json-style entries, merged into the registry).
- **Load order**: `mods/modlist.ini` `[Mods] Order=` (ids, user order from the MODS screen)
  then any new mod sorted by (priority, id); `load_after` hints are applied by a stable
  pass that moves a mod after the ids it names (cycles are reported, order kept).
  `Disabled=` lists disabled ids. Index 0 loads first, the last one wins.
- **Lookup**: at init one pass walks every enabled mod's `assets/` and builds an
  immutable hash index (lowercase relative path -> winning mod + bitmask of providers).
  `td5_mods_resolve()` maps `re/assets/<rel>` to `mods/<folder>/assets/<rel>` on a hit.
  Hooked in `td5_plat_file_open` (read modes) and `td5_plat_file_exists`, and the direct
  `fopen` sites above route through it. No per-open disk probes. An SRW lock guards the
  index (rebuilt only by the selftest rows and at boot).
- **Merged files** (not wholesale): `levels/custom_tracks.json` + manifest `tracks`
  (registry appends every provider in order, a later slot wins), language catalogs
  `frontend/lang/*.txt` (per-key: base, then each mod in order), car balance.
- **Custom cars**: the scan lists `cars/custom_*` folders from the base tree AND the index.
- **Conflicts**: two enabled mods with the same file: later wins, one log line per file,
  per-mod counts + the first paths shown on the MODS screen.
- **Safety**: reject a manifest path with `..`, a drive, a leading slash or backslash, or a
  `:`; any reparse point (junction/symlink) inside a mod disables that mod; caps:
  manifest 64 KB, 4096 files and 512 MB per mod, 64 MB per file, 64 mods. Any error
  disables just that mod with a message (log + screen). Nothing aborts the boot.
- **Netplay**: `td5_mods_sim_hash()` = FNV-1a 64 over the enabled sim-affecting content in
  load order (id, relative path, bytes of every non-cosmetic file, balance + tracks
  entries). Cosmetic = png/tga/bmp/jpg/wav/ogg/mp3/ttf/otf and `frontend/lang/`. 0 means
  "no sim-affecting mods" (matches an unmodded peer). FA owns `td5_net.c`: it calls this.
- **MODS screen** (OPTIONS > MODS, new screen enum): one row per mod (name, version,
  ON / OFF / ERROR), A toggles, LEFT/RIGHT moves it earlier/later, right panel shows id,
  author, provides, conflicts and the error. Writes `mods/modlist.ini`. Changes apply on
  restart (footer says so).
- **Release**: the layer is not dev-only; only the selftest rows are.

## What could break
Every asset read now consults the index: with no `mods/` folder it is one flag check.
Paths opened for write are never redirected. Generated-track identity is untouched (no
mods in the worktree). Tick hash unchanged with no mods.

## Rows (dev selftest, single player, COUNTDOWN depth, fixture under `log/selftest_mods/`)
`ff-mods-order`, `ff-mods-override`, `ff-mods-broken`, `ff-mods-escape`, `ff-mods-disabled`.

## Out of scope
Scripting (feature 2), the game-mode registry, mods for generated-track caches
(trackgen / geo / roam output), live enable without restart, mod download/sharing.
