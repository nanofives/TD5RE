/**
 * td5_mods_share.h -- netplay MOD DOWNLOAD: a player refused for different mods
 * gets the host's race-affecting mods (PORT-ONLY, round G GB item 4).
 *
 * The wire lives in td5_net.c (magic-tagged control datagrams, token-bound to the
 * refused player's address); this module owns the offer (host), the rules, the
 * download state, the staging folder and the install (client).
 *
 * Rules a downloaded mod must pass, all of them, or the whole download is refused
 * and the staging folder removed (docs/MODDING.md "Safety rules" + round G):
 *   - id: the manifest id rule; it lands in mods/<id>, never in a host-chosen name;
 *   - every path: td5_mods_path_is_safe, printable ASCII, no Windows reserved name
 *     (CON PRN AUX NUL COM0-9 LPT0-9, any extension), no component starting with a
 *     dot or ending with a dot or a space, no two paths equal but for case, depth
 *     <= 12, mod.json at the top;
 *   - file types: an ALLOW-list (manifest, Lua, the asset types the game loads);
 *   - sizes: 4096 files, 64 MB per file, 512 MB per mod, TD5RE_NET_MOD_DL_MAX_MB
 *     (256) for the whole download; every file's size and fnv64 match the list.
 * Staging: mods/.download/<id>.<rand>/ (the scan skips dot folders); an older copy
 * of the mod moves to mods/.replaced/<id>-<time>/, never deleted.
 */
#ifndef TD5_MODS_SHARE_H
#define TD5_MODS_SHARE_H

#include <stdint.h>
#include <stddef.h>

#define TD5_MODSHARE_MAX_MODS  16
#define TD5_MODSHARE_CHUNK     960     /* file bytes per MOD_CHUNK datagram   */
#define TD5_MODSHARE_PAGE      896     /* offer bytes per MOD_LIST datagram   */
#define TD5_MODSHARE_RANGE     64      /* chunks per MOD_RANGE request (max)  */
/* request kinds in word 1 of a client request (td5_net.c turns them into wire types):
 * LIST  = [0][kind][token][first page][page count]
 * RANGE = [0][kind][token][mod][file][offset][chunk count] */
#define TD5_MODSHARE_REQ_LIST  1
#define TD5_MODSHARE_REQ_RANGE 2

/* ---- rules (both sides) ---- */
/* 1 when `rel` (relative to the mod folder, '/' separators) may be downloaded;
 * else 0 and a short reason in why. */
int td5_modshare_rel_ok(const char *rel, char *why, size_t why_n);

/* ---- host ---- */
/* The serialized offer: every ENABLED race-affecting mod with every file of its
 * folder. Built once per mods scan. NULL when there is nothing to offer or a
 * race-affecting mod breaks a rule (why says which). */
const uint8_t *td5_modshare_host_offer(uint32_t *len, uint64_t *total_bytes, char *why, size_t why_n);
/* File bytes of offer mod m, file f (indices into the offer). -1 on error. */
int td5_modshare_host_read(uint32_t m, uint32_t f, uint32_t offset, uint8_t *out, int max);

/* ---- client ---- */
enum {
    TD5_MS_IDLE = 0,
    TD5_MS_LISTING,      /* fetching the host's offer                         */
    TD5_MS_READY,        /* compared: the prompt can be shown                 */
    TD5_MS_DOWNLOADING,
    TD5_MS_DONE,         /* installed and mods reloaded: join again           */
    TD5_MS_FAILED        /* td5_modshare_client_error() says why              */
};
typedef int (*TD5_ModShareSendFn)(const void *msg, int len);

void td5_modshare_client_begin(uint32_t token);   /* after JOIN_NAK(MODS) carrying a token */
void td5_modshare_client_cancel(void);            /* drops buffers + staging              */
int  td5_modshare_client_state(void);
uint32_t td5_modshare_client_token(void);
/* worker thread: datagrams from the host */
void td5_modshare_client_on_list(uint32_t page, uint32_t npages, uint32_t total_len,
                                 const uint8_t *data, int n);
void td5_modshare_client_on_chunk(uint32_t m, uint32_t f, uint32_t off, const uint8_t *data, int n);
/* game thread, every frame: requests, file checks, install */
void td5_modshare_client_pump(TD5_ModShareSendFn send, uint32_t now_ms);
/* the prompt: one line per differing mod ("MISSING CARPACK 1.2", ...) */
int  td5_modshare_client_lines(char (*lines)[96], int max);
uint64_t td5_modshare_client_download_bytes(void);
int  td5_modshare_client_needs_download(void);    /* MISSING or DIFFERENT mods */
int  td5_modshare_client_extra_count(void);       /* race-affecting mods only this player has */
void td5_modshare_client_accept(void);            /* the player said YES */
int  td5_modshare_client_progress(uint64_t *done, uint64_t *total);
const char *td5_modshare_client_error(void);
/* The host refused again after the install: put everything back as it was. */
void td5_modshare_client_rollback(void);

#endif /* TD5_MODS_SHARE_H */
