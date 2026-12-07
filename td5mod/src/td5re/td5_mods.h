/**
 * td5_mods.h -- the MODS folder: drop-in mods with a manifest and a load order (PORT-ONLY).
 *
 * A mod is one folder under `mods/` next to the exe (TD5RE_MODS_DIR overrides the root):
 *   mods/<folder>/mod.json        manifest (id, name, version, author, priority, load_after,
 *                                 provides, balance, tracks), see docs/MODDING.md
 *   mods/<folder>/assets/...      files that mirror re/assets/... and replace them
 *
 * Enabled mods load in a defined order (mods/modlist.ini, then priority + id, then the
 * load_after hints). The LAST mod wins a file, and every mod wins over the base game.
 * td5_plat_file_open / td5_plat_file_exists and the direct game-data fopen sites route
 * every `re/assets/<rel>` read through td5_mods_resolve(). The index is built once at boot
 * (immutable while the game runs; only the selftest rows rebuild it).
 *
 * Knob: TD5RE_MODS=0 turns the whole layer off (no folder scan, no redirect).
 * Plan: docs/plans/ROUND_F_FF_mods_folder.md.
 */
#ifndef TD5_MODS_H
#define TD5_MODS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TD5_MODS_MAX            64
#define TD5_MOD_ID_MAX          48

enum {
    TD5_MOD_ENABLED  = 0,
    TD5_MOD_DISABLED = 1,   /* the player turned it off (modlist.ini Disabled=) */
    TD5_MOD_ERROR    = 2    /* broken: never loaded, `error` says why */
};

typedef struct {
    char folder[64];                 /* folder name under mods/ */
    char id[TD5_MOD_ID_MAX + 1];
    char name[64];
    char version[24];
    char author[48];
    char description[160];
    char provides[96];               /* manifest tags, comma-joined (informational) */
    int  priority;
    int  state;                      /* TD5_MOD_* as LOADED this session */
    int  next_enabled;               /* what the MODS screen wants for the next start */
    char error[160];
    int  file_count;
    long long total_bytes;
    int  files_won;                  /* files it provides that no later mod overrides */
    int  files_lost;                 /* files a later mod overrides (conflicts) */
    char first_conflict[96];         /* "<rel> -> <winner id>" for the screen */
    int  balance_count;
    int  track_count;
    int  has_script;                 /* [round F FF item 2] manifest "script" loaded */
    int  script_cosmetic;            /* "script_scope": "cosmetic" */
    char script_error[160];          /* set when td5_script.c switched the script off */
} TD5_ModInfo;

/* Boot scan (after INI + CLI, before any asset read). Never fails: a broken mod is
 * marked TD5_MOD_ERROR with a message. Returns the number of ENABLED mods. */
int  td5_mods_init(void);
/* Drop everything and scan again (selftest rows; main thread, no race running). */
int  td5_mods_reload(void);
void td5_mods_shutdown(void);

/* +1 every scan (boot, td5_mods_reload): per-mod state kept elsewhere is stale on change. */
unsigned td5_mods_generation(void);

/* 1 when the layer is on and at least one mod is enabled. */
int  td5_mods_active(void);
const char *td5_mods_root(void);

/* All mods found, in LOAD order (index 0 loads first). */
int  td5_mods_count(void);
const TD5_ModInfo *td5_mods_get(int i);

/* If `path` is `re/assets/<rel>` (either slash, any case) and an enabled mod provides
 * <rel>, write the mod's file path to out and return 1. Else return 0 (out untouched). */
int  td5_mods_resolve(const char *path, char *out, size_t out_n);
/* Convenience for fopen sites: returns `buf` holding the redirected path, or `path`. */
const char *td5_mods_path(const char *path, char *buf, size_t buf_n);
/* fopen() for game-data READS that do not go through td5_plat_file_open. */
FILE *td5_mods_fopen(const char *path, const char *mode);

/* Merged files: the path of `rel` (relative to re/assets/) inside the i-th mod in load
 * order, if that mod is enabled and ships it. Iterate i = 0..td5_mods_count()-1. */
int  td5_mods_provider_path(int i, const char *rel, char *out, size_t out_n);

/* Distinct immediate sub-folder names under `rel_dir` (e.g. "cars") that any enabled
 * mod ships, filtered by prefix (NULL = all). Lower case. Returns the count written. */
int  td5_mods_list_dirs(const char *rel_dir, const char *prefix,
                        char (*names)[64], int max_names);

/* Manifest "balance" entries of every enabled mod, in load order, applied to a carparam
 * image of car `code` (the zip basename, e.g. "vip" or "custom_gt"). */
void td5_mods_apply_balance(const char *code, uint8_t *bytes, int size);

/* [round F FF item 2] Lua source of mod i (manifest "script"), NUL-terminated, or NULL when
 * the mod is not enabled or has no script. Read once at boot (cap 256 KB). */
const char *td5_mods_script_source(int i, int *len);

/* td5_script.c: the mod's script was switched off for this session (shown on the MODS screen). */
void td5_mods_set_script_error(int i, const char *msg);

/* Manifest "tracks" array of mod i as JSON text ("[...]"), or NULL. */
const char *td5_mods_tracks_json(int i);

/* NETPLAY: FNV-1a 64 of the enabled SIM-AFFECTING content in load order (ids, versions,
 * relative paths + bytes of every non-cosmetic file, balance and track entries).
 * 0 = no sim-affecting mod is enabled, which matches an unmodded peer. Computed once,
 * then cached (td5_mods_reload clears it). td5_net.c compares it in the handshake. */
uint64_t td5_mods_sim_hash(void);
/* "id@version,id@version" of the enabled sim-affecting mods (for a mismatch message). */
int  td5_mods_sim_summary(char *out, size_t out_n);
/* [round G GB item 4] enabled mod i (load index) counts in td5_mods_sim_hash */
int  td5_mods_is_sim(int i);
/* [round G GB item 4] the manifest id rule (a-z 0-9 _ -, 1..48 chars) */
int  td5_mods_id_valid(const char *id);

/* MODS screen edits: they change only the NEXT start (modlist.ini). The screen lists the
 * mods in the NEXT load order: position `pos` shows mod td5_mods_ui_at(pos). */
int  td5_mods_ui_at(int pos);
void td5_mods_ui_set_enabled(int mod_index, int on);
int  td5_mods_ui_move(int pos, int delta);   /* returns the new position */
int  td5_mods_ui_dirty(void);                /* 1 = differs from what is loaded */
/* 1 when mod `mod_index` sits ABOVE (earlier than) a mod its manifest load_after names, in the
 * screen's order: the rule wins at the next start, so the screen says so. dep_out = that id. */
int  td5_mods_ui_load_after_conflict(int mod_index, char *dep_out, size_t dep_n);
int  td5_mods_ui_save(void);                 /* writes mods/modlist.ini; 1 on success */

/* Test hook (selftest rows): is a relative manifest path safe? 1 = yes. */
int  td5_mods_path_is_safe(const char *rel);

#ifdef __cplusplus
}
#endif

#endif /* TD5_MODS_H */
