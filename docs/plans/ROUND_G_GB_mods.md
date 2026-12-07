# Round G GB item 4: different mods -> named, then downloaded from the host

TD5RE-only. Design sent to the orchestrator before coding and approved with changes (allow-list of
types, reserved names, no reparse points, a send-rate and byte cap per token, refusal harness cases).

## What a refused player sees
The host's JOIN_NAK(MODS) now carries a download token. The player's game fetches the host's
offer and compares it with its own race-affecting mods (td5_mods_is_sim): MISSING (host only),
DIFFERENT (same id, other content: the version shows), ONLY YOURS (player only). The prompt names
them, the size, the host, and says mods may contain Lua scripts (sandboxed). YES downloads,
installs, reloads the mods and joins again; ONLY YOURS mods are turned off in modlist.ini (what the
MODS screen writes). NO or ESC goes back. A second MODS refusal after the install undoes it.

## What is sent
Only the host's ENABLED race-affecting mods, whole folders (mod.json, scripts, every asset file,
cosmetic ones included). The offer lists each mod (id, version, content hash, size) and each file
(path, size, fnv64). The host reads files only by (mod, file) index from its own list, never by a
path from the wire.

## Wire (game socket, magic-tagged control, protocol 8)
MOD_LIST_REQ 10 / MOD_LIST 11 (896-byte pages of the offer), MOD_RANGE_REQ 12 / MOD_CHUNK 13 (up to
64 chunks of 960 bytes per request). Every message carries the token; the host answers only the
token's address:port, only in the lobby, two downloaders at most, 60 s idle expiry, a byte rate
(TD5RE_NET_MOD_SHARE_KBPS 4096) and a byte total per token (offer x 1.5 + 4 MB, retries included).
The client accepts these types only from the host it dialled. TD5RE_NET_MOD_SHARE=0: no token.

## Checks on the client (any failure refuses the whole download, staging removed)
Manifest id rule; mods/<id> chosen by the client; every path: td5_mods_path_is_safe, printable
ASCII, no Windows reserved name (CON PRN AUX NUL COM0-9 LPT0-9, any extension), no part starting
with a dot or ending with a dot or space, no two paths equal but for case, depth <= 12, mod.json at
the top; type allow-list: json lua png tga bmp jpg jpeg wav ogg mp3 ttf otf bin dat txt nfo prr csv
trk hed r8 r16 md ini; 4096 files, 64 MB per file, 512 MB per mod, TD5RE_NET_MOD_DL_MAX_MB (256)
for the download; each file's size + fnv64, then each mod's content hash. Staging in
mods/.download/<id>.<rand>/ (CREATE_NEW files, every folder checked not to be a link or junction);
an older copy goes to mods/.replaced/<id>-<time>/, never deleted. End-to-end proof: the join after
the reload is accepted only if td5_mods_sim_hash equals the host's.

## Tests (verify/net_loopback.py)
g-gb-mods-dl-2p (download, join, race in sync), g-gb-mods-decline-2p, and refusals through the dev
knob TD5RE_NET_TEST_MODS_TAMPER on the host: -traversal, -reserved, -ext, -cap, -hash. Each refusal
row checks the player's mods/ is left empty.
