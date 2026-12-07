/**
 * td5_mods.c -- the MODS folder: drop-in mods with a manifest and a load order (PORT-ONLY).
 *
 * See td5_mods.h for the contract and docs/plans/ROUND_F_FF_mods_folder.md for the design.
 *
 * One boot pass:
 *   1. list mods/<folder>/ (reparse-point folders are refused), parse each mod.json
 *   2. order: modlist.ini Order= first, new mods by (priority, id), then load_after hints
 *   3. walk each ENABLED mod's assets tree (caps + reparse refusal), insert every file
 *      into one hash index in load order: a later mod takes the file (conflict logged)
 * After that the index is read-only: td5_mods_resolve() is a hash probe under a shared
 * SRW lock, no disk access. A broken mod is marked TD5_MOD_ERROR and never loaded.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "td5_mods.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_carparam.h"
#include "deps/cjson/cJSON.h"

#define LOG_TAG "asset"

/* ---- caps (a broken or hostile mod must not stall or exhaust the boot) ---- */
#define MOD_MANIFEST_MAX     (64 * 1024)
#define MOD_FILES_MAX        4096
#define MOD_BYTES_MAX        (512LL * 1024 * 1024)
#define MOD_FILE_BYTES_MAX   (64LL * 1024 * 1024)
#define MOD_DEPTH_MAX        12
#define MOD_AFTER_MAX        8
#define MOD_BALANCE_MAX      128
#define MOD_REL_MAX          200
#define MOD_SCRIPT_MAX       (256 * 1024)

typedef struct {
    char    code[48];
    int     offset;
    int     is32;
    int32_t value;
} ModBalance;

typedef struct {
    TD5_ModInfo info;
    char        assets_dir[64];          /* manifest "assets", default "assets" */
    char        after[MOD_AFTER_MAX][TD5_MOD_ID_MAX + 1];
    int         n_after;
    ModBalance *balance;
    char       *tracks_json;             /* "[...]" or NULL */
    char       *script_src;              /* [round F FF item 2] Lua source, NUL-terminated, or NULL */
    int         script_len;
    /* walk result, before it goes into the index */
    char      **files;                   /* lowercase rel paths */
    int64_t    *sizes;
    int         n_files, cap_files;
    int         in_list_pos;             /* position in modlist.ini Order=, -1 = new */
} Mod;

typedef struct {
    char     *rel;          /* lowercase, '/' separators, relative to re/assets/ */
    uint32_t  h;
    int       winner;       /* index into s_mods (load order) */
    uint64_t  mask;         /* every enabled mod that ships it (bit = load index) */
    int64_t   size;         /* winner's size */
} IdxEnt;

static SRWLOCK  s_lock = SRWLOCK_INIT;
static int      s_on = 0;              /* layer on (knob) and initialised */
static char     s_root[MAX_PATH];      /* absolute mods root, '/' separators */
static Mod      s_mods[TD5_MODS_MAX];
static int      s_mod_count = 0;
static int      s_enabled_count = 0;
static IdxEnt  *s_idx = NULL;
static int      s_idx_cap = 0, s_idx_n = 0;
static int      s_hash_done = 0;
static uint64_t s_hash = 0;
static int      s_ui_order[TD5_MODS_MAX];
static unsigned s_generation;           /* [round F FF item 2] +1 per scan (td5_script.c resets on change) */

/* ======================================================================== */
/* small helpers                                                            */
/* ======================================================================== */

static uint32_t fnv32(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h ? h : 1u;
}

static uint64_t fnv64_bytes(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

static uint64_t fnv64_str(uint64_t h, const char *s)
{
    h = fnv64_bytes(h, s, strlen(s));
    return fnv64_bytes(h, "\0", 1);     /* separator: "ab"+"c" != "a"+"bc" */
}

static void lower_slash(char *s)
{
    for (; *s; s++) {
        if (*s == '\\') *s = '/';
        else if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
    }
}

static void copy_str(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    if (!n) return;
    if (src) {
        for (; src[i] && i + 1 < n; i++) {
            unsigned char c = (unsigned char)src[i];
            dst[i] = (c < 0x20 || c == 0x7F) ? '?' : (char)c;   /* no control chars on screen */
        }
    }
    dst[i] = '\0';
}

static int id_is_valid(const char *s)
{
    size_t n = s ? strlen(s) : 0, i;
    if (n < 1 || n > TD5_MOD_ID_MAX) return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

int td5_mods_path_is_safe(const char *rel)
{
    const char *seg;
    size_t n;
    if (!rel) return 0;
    n = strlen(rel);
    if (n == 0 || n > MOD_REL_MAX) return 0;
    if (rel[0] == '/' || rel[0] == '\\') return 0;               /* absolute / UNC */
    if (strchr(rel, ':')) return 0;                              /* drive letter, ADS */
    for (seg = rel; *seg; seg++) {
        unsigned char c = (unsigned char)*seg;
        if (c < 0x20 || strchr("*?\"<>|", c)) return 0;
    }
    seg = rel;
    while (*seg) {                                               /* no "." or ".." segment */
        const char *e = seg;
        while (*e && *e != '/' && *e != '\\') e++;
        if ((e - seg == 1 && seg[0] == '.') ||
            (e - seg == 2 && seg[0] == '.' && seg[1] == '.')) return 0;
        if (e - seg == 0) return 0;                              /* "a//b" */
        seg = *e ? e + 1 : e;
    }
    return 1;
}

/* noinline: the message is cut at 159 chars on purpose; inlined, GCC flags every caller. */
static __attribute__((noinline)) void mod_fail(Mod *m, const char *fmt, const char *arg)
{
    if (m->info.state == TD5_MOD_ERROR) return;     /* keep the first reason */
    m->info.state = TD5_MOD_ERROR;
    int w = snprintf(m->info.error, sizeof m->info.error, fmt, arg ? arg : "");
    (void)w;   /* return used: a long message is cut, never a warning */
    TD5_LOG_W(LOG_TAG, "mods: '%s' DISABLED: %s", m->info.folder, m->info.error);
}

static void mod_free(Mod *m)
{
    int i;
    for (i = 0; i < m->n_files; i++) free(m->files[i]);
    free(m->files);
    free(m->sizes);
    free(m->balance);
    free(m->tracks_json);
    free(m->script_src);
    memset(m, 0, sizeof *m);
}

static char *read_small_file(const char *path, long max, long *out_n, int *too_big)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (too_big) *too_big = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > max) { fclose(f); if (too_big) *too_big = 1; return NULL; }
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    if (n && fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    buf[n] = '\0';
    if (out_n) *out_n = n;
    return buf;
}

/* ======================================================================== */
/* manifest                                                                 */
/* ======================================================================== */

typedef struct { const char *name; int offset; int is32; } BalField;
static const BalField k_bal_fields[] = {
    { "top_speed",       TD5CP_OFF_TOP_SPEED,       0 },
    { "drive_torque",    TD5CP_OFF_DRIVE_TORQUE,    0 },
    { "brake_force",     TD5CP_OFF_BRAKE_FORCE,     0 },
    { "aero",            TD5CP_OFF_AERO,            0 },
    { "collision_mass",  TD5CP_OFF_COLLISION_MASS,  0 },
    { "lateral_slip",    TD5CP_OFF_LATERAL_SLIP,    0 },
    { "front_weight",    TD5CP_OFF_FRONT_WEIGHT,    0 },
    { "rear_weight",     TD5CP_OFF_REAR_WEIGHT,     0 },
    { "drivetrain",      TD5CP_OFF_DRIVETRAIN,      0 },
    { "vehicle_inertia", TD5CP_OFF_VEHICLE_INERTIA, 1 },
};
#define CARPARAM_SIZE 0x10C

static int car_code_is_valid(const char *s)
{
    size_t n = s ? strlen(s) : 0, i;
    if (n < 1 || n > 47) return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

static void parse_manifest(Mod *m, const char *dir)
{
    char path[MAX_PATH + 32];
    long n = 0;
    int too_big = 0;
    char *text;
    cJSON *root, *it, *el;
    char fmt_num[16];

    if (snprintf(path, sizeof path, "%s/mod.json", dir) >= (int)sizeof path) {
        mod_fail(m, "folder path too long", NULL);
        return;
    }
    text = read_small_file(path, MOD_MANIFEST_MAX, &n, &too_big);
    if (!text) {
        mod_fail(m, too_big ? "mod.json is larger than 64 KB" : "no mod.json in the folder", NULL);
        return;
    }
    root = cJSON_Parse(text);
    free(text);
    if (!root || !cJSON_IsObject(root)) {
        mod_fail(m, "mod.json is not valid JSON", NULL);
        cJSON_Delete(root);
        return;
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "format");
    if (it && (!cJSON_IsNumber(it) || it->valuedouble != 1.0)) {
        snprintf(fmt_num, sizeof fmt_num, "%g", cJSON_IsNumber(it) ? it->valuedouble : -1.0);
        mod_fail(m, "unsupported manifest format %s (this game reads 1)", fmt_num);
        goto done;
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (!cJSON_IsString(it) || !id_is_valid(it->valuestring)) {
        mod_fail(m, "\"id\" missing or not [a-z0-9_-], 1..48 chars", NULL);
        goto done;
    }
    copy_str(m->info.id, sizeof m->info.id, it->valuestring);

    it = cJSON_GetObjectItemCaseSensitive(root, "name");
    copy_str(m->info.name, sizeof m->info.name,
             cJSON_IsString(it) && it->valuestring[0] ? it->valuestring : m->info.id);
    it = cJSON_GetObjectItemCaseSensitive(root, "version");
    copy_str(m->info.version, sizeof m->info.version, cJSON_IsString(it) ? it->valuestring : "0");
    it = cJSON_GetObjectItemCaseSensitive(root, "author");
    copy_str(m->info.author, sizeof m->info.author, cJSON_IsString(it) ? it->valuestring : "");
    it = cJSON_GetObjectItemCaseSensitive(root, "description");
    copy_str(m->info.description, sizeof m->info.description, cJSON_IsString(it) ? it->valuestring : "");

    it = cJSON_GetObjectItemCaseSensitive(root, "priority");
    if (it) {
        if (!cJSON_IsNumber(it) || it->valuedouble < -1000 || it->valuedouble > 1000) {
            mod_fail(m, "\"priority\" must be a number from -1000 to 1000", NULL);
            goto done;
        }
        m->info.priority = (int)it->valuedouble;
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "assets");
    if (it) {
        if (!cJSON_IsString(it) || !td5_mods_path_is_safe(it->valuestring) ||
            strlen(it->valuestring) >= sizeof m->assets_dir) {
            mod_fail(m, "unsafe \"assets\" path (no .., no drive, no leading slash): %s",
                     cJSON_IsString(it) ? it->valuestring : "?");
            goto done;
        }
        copy_str(m->assets_dir, sizeof m->assets_dir, it->valuestring);
    } else {
        strcpy(m->assets_dir, "assets");
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "load_after");
    if (it) {
        if (!cJSON_IsArray(it)) { mod_fail(m, "\"load_after\" must be a list of ids", NULL); goto done; }
        cJSON_ArrayForEach(el, it) {                 /* linked list: O(n), not GetArrayItem */
            if (!cJSON_IsString(el) || !id_is_valid(el->valuestring)) {
                mod_fail(m, "\"load_after\" holds an invalid id", NULL);
                goto done;
            }
            if (m->n_after < MOD_AFTER_MAX)
                copy_str(m->after[m->n_after++], sizeof m->after[0], el->valuestring);
        }
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "provides");
    if (cJSON_IsArray(it)) {
        size_t used = 0;
        cJSON_ArrayForEach(el, it) {
            if (!cJSON_IsString(el)) continue;
            used += (size_t)snprintf(m->info.provides + used, sizeof m->info.provides - used,
                                     "%s%s", used ? ", " : "", el->valuestring);
            if (used >= sizeof m->info.provides - 1) break;
        }
        copy_str(m->info.provides, sizeof m->info.provides, m->info.provides);
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "balance");
    if (it) {
        int cnt = 0;
        if (!cJSON_IsArray(it)) { mod_fail(m, "\"balance\" must be a list", NULL); goto done; }
        m->balance = (ModBalance *)calloc(MOD_BALANCE_MAX, sizeof(ModBalance));
        if (!m->balance) { mod_fail(m, "out of memory", NULL); goto done; }
        cJSON_ArrayForEach(el, it) {
            const cJSON *car = cJSON_GetObjectItemCaseSensitive(el, "car");
            const cJSON *fld = cJSON_GetObjectItemCaseSensitive(el, "field");
            const cJSON *off = cJSON_GetObjectItemCaseSensitive(el, "offset");
            const cJSON *val = cJSON_GetObjectItemCaseSensitive(el, "value");
            ModBalance *b;
            size_t k;
            if (cnt >= MOD_BALANCE_MAX) { mod_fail(m, "more than 128 balance entries", NULL); goto done; }
            if (!cJSON_IsString(car) || !car_code_is_valid(car->valuestring) || !cJSON_IsNumber(val)) {
                mod_fail(m, "balance entry needs \"car\" (lower-case code) and a numeric \"value\"", NULL);
                goto done;
            }
            b = &m->balance[cnt];
            copy_str(b->code, sizeof b->code, car->valuestring);
            b->offset = -1;
            if (cJSON_IsString(fld)) {
                for (k = 0; k < sizeof k_bal_fields / sizeof k_bal_fields[0]; k++)
                    if (strcmp(fld->valuestring, k_bal_fields[k].name) == 0) {
                        b->offset = k_bal_fields[k].offset;
                        b->is32   = k_bal_fields[k].is32;
                    }
                if (b->offset < 0) { mod_fail(m, "unknown balance field \"%s\"", fld->valuestring); goto done; }
            } else if (cJSON_IsNumber(off) && off->valuedouble >= 0 && off->valuedouble <= CARPARAM_SIZE - 2) {
                b->offset = (int)off->valuedouble;
            } else {
                mod_fail(m, "balance entry needs \"field\" or an \"offset\" inside the carparam", NULL);
                goto done;
            }
            if ((!b->is32 && (val->valuedouble < -32768 || val->valuedouble > 32767)) ||
                (b->is32 && (val->valuedouble < -2147483648.0 || val->valuedouble > 2147483647.0))) {
                mod_fail(m, "balance value out of range for \"%s\"", b->code);
                goto done;
            }
            b->value = (int32_t)val->valuedouble;
            cnt++;
        }
        m->info.balance_count = cnt;
    }

    /* [round F FF item 2] "script": a Lua file inside the mod folder (td5_script.c runs it per
     * race); "script_scope": "race" (default, may change the race, counts in the netplay hash)
     * or "cosmetic" (presentation calls only; the race-changing calls are refused). */
    it = cJSON_GetObjectItemCaseSensitive(root, "script");
    if (it) {
        char spath[MAX_PATH + 80];
        DWORD sattr;
        long sn = 0;
        int sbig = 0;
        const cJSON *sc = cJSON_GetObjectItemCaseSensitive(root, "script_scope");
        if (!cJSON_IsString(it) || !td5_mods_path_is_safe(it->valuestring)) {
            mod_fail(m, "unsafe \"script\" path (no .., no drive, no leading slash): %s",
                     cJSON_IsString(it) ? it->valuestring : "?");
            goto done;
        }
        if (sc && (!cJSON_IsString(sc) ||
                   (strcmp(sc->valuestring, "race") != 0 && strcmp(sc->valuestring, "cosmetic") != 0))) {
            mod_fail(m, "\"script_scope\" must be \"race\" or \"cosmetic\"", NULL);
            goto done;
        }
        m->info.script_cosmetic = (sc && strcmp(sc->valuestring, "cosmetic") == 0);
        if (snprintf(spath, sizeof spath, "%s/%s", dir, it->valuestring) >= (int)sizeof spath) {
            mod_fail(m, "script path too long", NULL);
            goto done;
        }
        sattr = GetFileAttributesA(spath);
        if (sattr != INVALID_FILE_ATTRIBUTES && (sattr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            mod_fail(m, "the script is a link (refused): %s", it->valuestring);
            goto done;
        }
        m->script_src = read_small_file(spath, MOD_SCRIPT_MAX, &sn, &sbig);
        if (!m->script_src) {
            mod_fail(m, sbig ? "script larger than 256 KB: %s" : "script file missing: %s", it->valuestring);
            goto done;
        }
        m->script_len = (int)sn;
        m->info.has_script = 1;
    }

    it = cJSON_GetObjectItemCaseSensitive(root, "tracks");
    if (it) {
        if (!cJSON_IsArray(it)) { mod_fail(m, "\"tracks\" must be a list", NULL); goto done; }
        cJSON_ArrayForEach(el, it) {
            if (!cJSON_IsObject(el) || !cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(el, "slot")) ||
                !cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(el, "level"))) {
                mod_fail(m, "each track entry needs numeric \"slot\" and \"level\"", NULL);
                goto done;
            }
            m->info.track_count++;
        }
        m->tracks_json = cJSON_PrintUnformatted(it);
    }

done:
    cJSON_Delete(root);
}

/* ======================================================================== */
/* assets walk                                                              */
/* ======================================================================== */

static int mod_add_file(Mod *m, const char *rel, int64_t size)
{
    if (m->n_files >= m->cap_files) {
        int nc = m->cap_files ? m->cap_files * 2 : 64;
        char **nf = (char **)realloc(m->files, (size_t)nc * sizeof(char *));
        int64_t *ns;
        if (!nf) return 0;
        m->files = nf;
        ns = (int64_t *)realloc(m->sizes, (size_t)nc * sizeof(int64_t));
        if (!ns) return 0;
        m->sizes = ns;
        m->cap_files = nc;
    }
    m->files[m->n_files] = _strdup(rel);
    if (!m->files[m->n_files]) return 0;
    lower_slash(m->files[m->n_files]);
    m->sizes[m->n_files] = size;
    m->n_files++;
    return 1;
}

/* Returns 0 when the mod must be refused (error already set). */
static int walk_dir(Mod *m, const char *abs_dir, const char *rel_dir, int depth)
{
    char pattern[MAX_PATH + 8];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int ok = 1;

    if (depth > MOD_DEPTH_MAX) { mod_fail(m, "assets folder nested deeper than 12 levels", NULL); return 0; }
    snprintf(pattern, sizeof pattern, "%s/*", abs_dir);
    h = FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) return 1;          /* empty / unreadable: nothing to add */
    do {
        char rel[MAX_PATH * 2 + 4], abs[MAX_PATH + 8];
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            int w = snprintf(rel, sizeof rel, "%s%s%s", rel_dir, rel_dir[0] ? "/" : "", fd.cFileName);
            (void)w;
            mod_fail(m, "link or junction inside the mod (refused): %s", rel);
            ok = 0;
            break;
        }
        if ((size_t)snprintf(rel, sizeof rel, "%s%s%s", rel_dir, rel_dir[0] ? "/" : "", fd.cFileName) >= sizeof rel ||
            !td5_mods_path_is_safe(rel)) {
            mod_fail(m, "unusable file name: %s", fd.cFileName);
            ok = 0;
            break;
        }
        if (snprintf(abs, sizeof abs, "%s/%s", abs_dir, fd.cFileName) >= (int)sizeof abs) {
            mod_fail(m, "path too long: %s", rel);
            ok = 0;
            break;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!walk_dir(m, abs, rel, depth + 1)) { ok = 0; break; }
        } else {
            int64_t sz = ((int64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (sz > MOD_FILE_BYTES_MAX) { mod_fail(m, "file larger than 64 MB: %s", rel); ok = 0; break; }
            if (m->n_files >= MOD_FILES_MAX) { mod_fail(m, "more than 4096 files", NULL); ok = 0; break; }
            m->info.total_bytes += sz;
            if (m->info.total_bytes > MOD_BYTES_MAX) { mod_fail(m, "more than 512 MB of files", NULL); ok = 0; break; }
            if (!mod_add_file(m, rel, sz)) { mod_fail(m, "out of memory", NULL); ok = 0; break; }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return ok;
}

/* ======================================================================== */
/* index                                                                    */
/* ======================================================================== */

static IdxEnt *idx_find(const char *rel, uint32_t h)
{
    int i;
    if (!s_idx_cap) return NULL;
    i = (int)(h & (uint32_t)(s_idx_cap - 1));
    while (s_idx[i].rel) {
        if (s_idx[i].h == h && strcmp(s_idx[i].rel, rel) == 0) return &s_idx[i];
        i = (i + 1) & (s_idx_cap - 1);
    }
    return NULL;
}

static void idx_insert(int mod_i, const char *rel, int64_t size)
{
    uint32_t h = fnv32(rel);
    int i = (int)(h & (uint32_t)(s_idx_cap - 1));
    while (s_idx[i].rel) {
        if (s_idx[i].h == h && strcmp(s_idx[i].rel, rel) == 0) {
            Mod *loser = &s_mods[s_idx[i].winner];
            loser->info.files_lost++;
            if (!loser->info.first_conflict[0])
                snprintf(loser->info.first_conflict, sizeof loser->info.first_conflict,
                         "%s -> %s", rel, s_mods[mod_i].info.id);
            TD5_LOG_I(LOG_TAG, "mods: conflict re/assets/%s: '%s' overrides '%s' (later wins)",
                      rel, s_mods[mod_i].info.id, loser->info.id);
            s_idx[i].winner = mod_i;
            s_idx[i].mask |= 1ull << mod_i;
            s_idx[i].size = size;
            return;
        }
        i = (i + 1) & (s_idx_cap - 1);
    }
    s_idx[i].rel = _strdup(rel);
    s_idx[i].h = h;
    s_idx[i].winner = mod_i;
    s_idx[i].mask = 1ull << mod_i;
    s_idx[i].size = size;
    s_idx_n++;
}

static void idx_free(void)
{
    int i;
    for (i = 0; i < s_idx_cap; i++) free(s_idx[i].rel);
    free(s_idx);
    s_idx = NULL;
    s_idx_cap = s_idx_n = 0;
}

/* ======================================================================== */
/* order                                                                    */
/* ======================================================================== */

static int find_mod_by_id(const char *id)
{
    int i;
    for (i = 0; i < s_mod_count; i++)
        if (s_mods[i].info.id[0] && strcmp(s_mods[i].info.id, id) == 0) return i;
    return -1;
}

static int list_has(const char *list, const char *id)
{
    const char *p = list;
    size_t n = strlen(id);
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (*p == ' ')) { p++; len--; }
        while (len && p[len - 1] == ' ') len--;
        if (len == n && strncmp(p, id, n) == 0) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

static int list_pos(const char *list, const char *id)
{
    const char *p = list;
    size_t n = strlen(id);
    int pos = 0;
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (*p == ' ')) { p++; len--; }
        while (len && p[len - 1] == ' ') len--;
        if (len == n && strncmp(p, id, n) == 0) return pos;
        pos++;
        p = e ? e + 1 : NULL;
    }
    return -1;
}

static int mod_cmp(const void *a, const void *b)
{
    const Mod *x = (const Mod *)a, *y = (const Mod *)b;
    int xl = x->in_list_pos >= 0, yl = y->in_list_pos >= 0;
    if (xl != yl) return xl ? -1 : 1;                 /* listed mods keep the player's order */
    if (xl) return x->in_list_pos - y->in_list_pos;
    if (x->info.priority != y->info.priority)        /* higher priority loads later = wins */
        return x->info.priority < y->info.priority ? -1 : 1;
    return strcmp(x->info.id[0] ? x->info.id : x->info.folder,
                  y->info.id[0] ? y->info.id : y->info.folder);
}

/* load_after hints: a stable topological pass over the base order. Each step takes the
 * FIRST remaining mod (base order) whose load_after targets are all placed already (a
 * target that is absent is ignored). When none qualifies the hints form a cycle: the
 * first remaining mod is taken as is (logged) and the pass goes on, so one cycle never
 * blocks the hints of unrelated mods. O(n^2 * hints), n <= 64. */
static void apply_load_after(void)
{
    static Mod  out[TD5_MODS_MAX];
    int placed[TD5_MODS_MAX] = {0};
    int n = 0, cycles = 0;
    while (n < s_mod_count) {
        int i, pick = -1;
        for (i = 0; i < s_mod_count && pick < 0; i++) {
            int k, ready = 1;
            if (placed[i]) continue;
            for (k = 0; k < s_mods[i].n_after && ready; k++) {
                int d = find_mod_by_id(s_mods[i].after[k]);
                if (d >= 0 && d != i && !placed[d]) ready = 0;
            }
            if (ready) pick = i;
        }
        if (pick < 0) {
            for (i = 0; i < s_mod_count; i++) if (!placed[i]) { pick = i; break; }
            cycles++;
            TD5_LOG_W(LOG_TAG, "mods: load_after hints of '%s' form a cycle; it loads where it is",
                      s_mods[pick].info.id);
        }
        placed[pick] = 1;
        out[n++] = s_mods[pick];
    }
    memcpy(s_mods, out, (size_t)s_mod_count * sizeof(Mod));
    (void)cycles;
}

/* ======================================================================== */
/* scan                                                                     */
/* ======================================================================== */

static void resolve_root(void)
{
    const char *env = getenv("TD5RE_MODS_DIR");
    char tmp[MAX_PATH];
    if (env && env[0]) {
        if (!GetFullPathNameA(env, sizeof tmp, tmp, NULL)) copy_str(tmp, sizeof tmp, env);
    } else {
        td5_plat_ini_resolve_path("mods", tmp, sizeof tmp);
    }
    copy_str(s_root, sizeof s_root, tmp);
    { char *p; for (p = s_root; *p; p++) if (*p == '\\') *p = '/'; }
    { size_t n = strlen(s_root); while (n && s_root[n - 1] == '/') s_root[--n] = '\0'; }
}

static void modlist_path(char *out, size_t n)
{
    snprintf(out, n, "%s/modlist.ini", s_root);
}

static int scan(void)
{
    char pattern[MAX_PATH + 8], order[2048], disabled[2048], ini[MAX_PATH + 16];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int i, cap;

    s_mod_count = s_enabled_count = 0;
    resolve_root();
    snprintf(pattern, sizeof pattern, "%s/*", s_root);
    h = FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) {
        TD5_LOG_I(LOG_TAG, "mods: no mods folder at %s (0 mods)", s_root);
        return 0;
    }
    /* FindFirstFile order is NTFS name order, but sort explicitly: duplicate-id
     * resolution must not depend on the filesystem. */
    do {
        Mod *m;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.') continue;
        if (s_mod_count >= TD5_MODS_MAX) {
            TD5_LOG_W(LOG_TAG, "mods: more than %d mod folders; ignoring '%s'", TD5_MODS_MAX, fd.cFileName);
            continue;
        }
        m = &s_mods[s_mod_count++];
        memset(m, 0, sizeof *m);
        copy_str(m->info.folder, sizeof m->info.folder, fd.cFileName);
        m->in_list_pos = -1;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            mod_fail(m, "the mod folder is a link or junction (refused)", NULL);
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    for (i = 1; i < s_mod_count; i++) {               /* folder-name order */
        Mod tmp = s_mods[i];
        int j = i - 1;
        while (j >= 0 && _stricmp(s_mods[j].info.folder, tmp.info.folder) > 0) { s_mods[j + 1] = s_mods[j]; j--; }
        s_mods[j + 1] = tmp;
    }

    for (i = 0; i < s_mod_count; i++) {
        char dir[MAX_PATH + 72];
        Mod *m = &s_mods[i];
        if (m->info.state == TD5_MOD_ERROR) continue;
        snprintf(dir, sizeof dir, "%s/%s", s_root, m->info.folder);
        parse_manifest(m, dir);
        if (m->info.state != TD5_MOD_ERROR) {
            int d = find_mod_by_id(m->info.id);
            if (d >= 0 && d < i) {
                char msg[96];
                snprintf(msg, sizeof msg, "%s (also in folder %s)", m->info.id, s_mods[d].info.folder);
                mod_fail(m, "duplicate id %s", msg);
                m->info.id[0] = '\0';                  /* keep find_mod_by_id unambiguous */
            }
        }
    }

    modlist_path(ini, sizeof ini);
    td5_plat_ini_get_str(ini, "Mods", "Order", "", order, sizeof order);
    td5_plat_ini_get_str(ini, "Mods", "Disabled", "", disabled, sizeof disabled);
    for (i = 0; i < s_mod_count; i++) {
        Mod *m = &s_mods[i];
        if (!m->info.id[0]) continue;
        m->in_list_pos = list_pos(order, m->info.id);
        if (m->info.state != TD5_MOD_ERROR && list_has(disabled, m->info.id))
            m->info.state = TD5_MOD_DISABLED;
    }
    qsort(s_mods, (size_t)s_mod_count, sizeof(Mod), mod_cmp);
    apply_load_after();

    /* walk + index, in load order */
    for (i = 0; i < s_mod_count; i++) {
        Mod *m = &s_mods[i];
        char adir[MAX_PATH + 140];
        DWORD attr;
        if (m->info.state != TD5_MOD_ENABLED) continue;
        if (snprintf(adir, sizeof adir, "%s/%s/%s", s_root, m->info.folder, m->assets_dir) >= (int)sizeof adir)
            continue;
        attr = GetFileAttributesA(adir);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (attr & FILE_ATTRIBUTE_REPARSE_POINT) mod_fail(m, "the assets folder is a link or junction (refused)", NULL);
            else if (attr & FILE_ATTRIBUTE_DIRECTORY) walk_dir(m, adir, "", 0);
        }
        if (m->info.state == TD5_MOD_ENABLED) {
            m->info.file_count = m->n_files;
            s_enabled_count++;
        }
    }
    cap = 64;
    for (i = 0; i < s_mod_count; i++) if (s_mods[i].info.state == TD5_MOD_ENABLED) cap += s_mods[i].n_files;
    { int c = 128; while (c < cap * 2) c <<= 1; cap = c; }
    s_idx = (IdxEnt *)calloc((size_t)cap, sizeof(IdxEnt));
    s_idx_cap = s_idx ? cap : 0;
    for (i = 0; i < s_mod_count && s_idx; i++) {
        Mod *m = &s_mods[i];
        int k;
        if (m->info.state != TD5_MOD_ENABLED) continue;
        for (k = 0; k < m->n_files; k++) idx_insert(i, m->files[k], m->sizes[k]);
    }
    for (i = 0; i < s_idx_cap; i++)
        if (s_idx[i].rel) s_mods[s_idx[i].winner].info.files_won++;

    for (i = 0; i < s_mod_count; i++) {
        Mod *m = &s_mods[i];
        m->info.next_enabled = (m->info.state == TD5_MOD_ENABLED);
        s_ui_order[i] = i;
        TD5_LOG_I(LOG_TAG, "mods: [%d] %-20s %-8s v%s files=%d won=%d lost=%d balance=%d tracks=%d%s%s",
                  i, m->info.id[0] ? m->info.id : m->info.folder,
                  m->info.state == TD5_MOD_ENABLED ? "ENABLED" : m->info.state == TD5_MOD_DISABLED ? "OFF" : "ERROR",
                  m->info.version, m->info.file_count, m->info.files_won, m->info.files_lost,
                  m->info.balance_count, m->info.track_count,
                  m->info.error[0] ? " error=" : "", m->info.error);
    }
    return s_enabled_count;
}

static void clear_all(void)
{
    int i;
    idx_free();
    for (i = 0; i < s_mod_count; i++) mod_free(&s_mods[i]);
    s_mod_count = s_enabled_count = 0;
    s_hash_done = 0;
    s_hash = 0;
}

int td5_mods_init(void)
{
    int n;
    AcquireSRWLockExclusive(&s_lock);
    clear_all();
    s_generation++;
    s_on = td5_env_flag_on("TD5RE_MODS");             /* default ON */
    if (!s_on) {
        TD5_LOG_I(LOG_TAG, "mods: layer OFF (TD5RE_MODS=0)");
        ReleaseSRWLockExclusive(&s_lock);
        return 0;
    }
    n = scan();
    ReleaseSRWLockExclusive(&s_lock);
    TD5_LOG_I(LOG_TAG, "mods: %d found, %d enabled, %d files indexed (root %s)",
              s_mod_count, n, s_idx_n, s_root);
    return n;
}

int td5_mods_reload(void) { return td5_mods_init(); }

void td5_mods_shutdown(void)
{
    AcquireSRWLockExclusive(&s_lock);
    clear_all();
    s_on = 0;
    ReleaseSRWLockExclusive(&s_lock);
}

int td5_mods_active(void)          { return s_on && s_enabled_count > 0; }
unsigned td5_mods_generation(void) { return s_generation; }
const char *td5_mods_root(void)    { return s_root; }
int td5_mods_count(void)           { return s_mod_count; }

const TD5_ModInfo *td5_mods_get(int i)
{
    return (i >= 0 && i < s_mod_count) ? &s_mods[i].info : NULL;
}

/* ======================================================================== */
/* lookup                                                                   */
/* ======================================================================== */

/* "re/assets/<rel>" -> lowercase rel. 0 when the path is not a game-data read. */
static int rel_of(const char *path, char *rel, size_t n)
{
    char tmp[MAX_PATH];
    const char *p = path;
    size_t len;
    if (!path) return 0;
    while (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) p += 2;
    if (_strnicmp(p, "re", 2) != 0 || (p[2] != '/' && p[2] != '\\') ||
        _strnicmp(p + 3, "assets", 6) != 0 || (p[9] != '/' && p[9] != '\\'))
        return 0;
    p += 10;
    len = strlen(p);
    if (len == 0 || len >= sizeof tmp || len >= n) return 0;
    memcpy(tmp, p, len + 1);
    lower_slash(tmp);
    {   /* collapse "//" (callers build "dir/" + "/name" now and then) */
        char *r = tmp, *w = tmp;
        for (; *r; r++) if (!(r[0] == '/' && w > tmp && w[-1] == '/')) *w++ = *r;
        *w = '\0';
    }
    if (!td5_mods_path_is_safe(tmp)) return 0;          /* never map "re/assets/../x" */
    memcpy(rel, tmp, strlen(tmp) + 1);
    return 1;
}

int td5_mods_resolve(const char *path, char *out, size_t out_n)
{
    char rel[MAX_PATH];
    IdxEnt *e;
    int hit = 0;
    if (!s_on || !s_idx_n) return 0;
    if (!rel_of(path, rel, sizeof rel)) return 0;
    AcquireSRWLockShared(&s_lock);
    e = idx_find(rel, fnv32(rel));
    if (e) {
        const Mod *m = &s_mods[e->winner];
        int w = snprintf(out, out_n, "%s/%s/%s/%s", s_root, m->info.folder, m->assets_dir, rel);
        hit = (w > 0 && (size_t)w < out_n);
    }
    ReleaseSRWLockShared(&s_lock);
    return hit;
}

const char *td5_mods_path(const char *path, char *buf, size_t buf_n)
{
    return td5_mods_resolve(path, buf, buf_n) ? buf : path;
}

FILE *td5_mods_fopen(const char *path, const char *mode)
{
    char buf[MAX_PATH + 64];
    if (mode && mode[0] == 'r' && !strchr(mode, '+') && td5_mods_resolve(path, buf, sizeof buf)) {
        FILE *f = fopen(buf, mode);
        if (f) return f;
    }
    return fopen(path, mode);
}

int td5_mods_provider_path(int i, const char *rel_in, char *out, size_t out_n)
{
    char rel[MAX_PATH];
    IdxEnt *e;
    int hit = 0;
    if (!s_on || !s_idx_n || i < 0 || i >= s_mod_count || i >= 64) return 0;
    if (s_mods[i].info.state != TD5_MOD_ENABLED) return 0;
    copy_str(rel, sizeof rel, rel_in);
    lower_slash(rel);
    AcquireSRWLockShared(&s_lock);
    e = idx_find(rel, fnv32(rel));
    if (e && (e->mask & (1ull << i))) {
        int w = snprintf(out, out_n, "%s/%s/%s/%s", s_root, s_mods[i].info.folder, s_mods[i].assets_dir, rel);
        hit = (w > 0 && (size_t)w < out_n);
    }
    ReleaseSRWLockShared(&s_lock);
    return hit;
}

int td5_mods_list_dirs(const char *rel_dir, const char *prefix, char (*names)[64], int max_names)
{
    char dir[MAX_PATH];
    size_t dl, pl = prefix ? strlen(prefix) : 0;
    int count = 0, i;
    if (!s_on || !s_idx_n || !rel_dir || !names) return 0;
    copy_str(dir, sizeof dir, rel_dir);
    lower_slash(dir);
    dl = strlen(dir);
    AcquireSRWLockShared(&s_lock);
    for (i = 0; i < s_idx_cap && count < max_names; i++) {
        const char *r = s_idx[i].rel, *sub, *end;
        size_t sl;
        int k, dup = 0;
        if (!r || strncmp(r, dir, dl) != 0 || r[dl] != '/') continue;
        sub = r + dl + 1;
        end = strchr(sub, '/');
        if (!end) continue;                           /* a file, not a folder */
        sl = (size_t)(end - sub);
        if (sl >= 64 || sl < pl || (pl && strncmp(sub, prefix, pl) != 0)) continue;
        for (k = 0; k < count; k++)
            if (strlen(names[k]) == sl && strncmp(names[k], sub, sl) == 0) { dup = 1; break; }
        if (dup) continue;
        memcpy(names[count], sub, sl);
        names[count][sl] = '\0';
        count++;
    }
    ReleaseSRWLockShared(&s_lock);
    return count;
}

void td5_mods_apply_balance(const char *code, uint8_t *bytes, int size)
{
    int i, k;
    if (!s_on || !code || !bytes || size < CARPARAM_SIZE) return;
    for (i = 0; i < s_mod_count; i++) {
        const Mod *m = &s_mods[i];
        if (m->info.state != TD5_MOD_ENABLED || !m->balance) continue;
        for (k = 0; k < m->info.balance_count; k++) {
            const ModBalance *b = &m->balance[k];
            if (_stricmp(b->code, code) != 0) continue;
            if (b->is32) {
                int32_t old;
                if (b->offset + 4 > size) continue;
                memcpy(&old, bytes + b->offset, 4);
                memcpy(bytes + b->offset, &b->value, 4);
                TD5_LOG_I(LOG_TAG, "mods: balance %s off=0x%X %d -> %d (mod %s)",
                          code, (unsigned)b->offset, (int)old, (int)b->value, m->info.id);
            } else {
                int16_t old, v = (int16_t)b->value;
                if (b->offset + 2 > size) continue;
                memcpy(&old, bytes + b->offset, 2);
                memcpy(bytes + b->offset, &v, 2);
                TD5_LOG_I(LOG_TAG, "mods: balance %s off=0x%X %d -> %d (mod %s)",
                          code, (unsigned)b->offset, (int)old, (int)v, m->info.id);
            }
        }
    }
}

const char *td5_mods_script_source(int i, int *len)
{
    if (len) *len = 0;
    if (!s_on || i < 0 || i >= s_mod_count || s_mods[i].info.state != TD5_MOD_ENABLED) return NULL;
    if (len) *len = s_mods[i].script_len;
    return s_mods[i].script_src;
}

void td5_mods_set_script_error(int i, const char *msg)
{
    if (i < 0 || i >= s_mod_count) return;
    copy_str(s_mods[i].info.script_error, sizeof s_mods[i].info.script_error, msg ? msg : "error");
}

const char *td5_mods_tracks_json(int i)
{
    if (!s_on || i < 0 || i >= s_mod_count || s_mods[i].info.state != TD5_MOD_ENABLED) return NULL;
    return s_mods[i].tracks_json;
}

/* ======================================================================== */
/* netplay hash                                                             */
/* ======================================================================== */

static int rel_is_cosmetic(const char *rel)
{
    static const char *const k_ext[] = {
        ".png", ".tga", ".bmp", ".jpg", ".jpeg", ".wav", ".ogg", ".mp3", ".ttf", ".otf",
    };
    const char *dot = strrchr(rel, '.');
    size_t k;
    if (strncmp(rel, "frontend/lang/", 14) == 0) return 1;
    if (!dot || strchr(dot, '/')) return 0;
    for (k = 0; k < sizeof k_ext / sizeof k_ext[0]; k++)
        if (strcmp(dot, k_ext[k]) == 0) return 1;
    return 0;
}

static int idx_cmp(const void *a, const void *b)
{
    const IdxEnt *x = *(const IdxEnt *const *)a, *y = *(const IdxEnt *const *)b;
    return strcmp(x->rel, y->rel);
}

uint64_t td5_mods_sim_hash(void)
{
    uint64_t h = 14695981039346656037ull;
    int i, any = 0, n = 0;
    IdxEnt **list;
    if (s_hash_done) return s_hash;
    s_hash_done = 1;
    s_hash = 0;
    if (!s_on || !s_enabled_count) return 0;

    AcquireSRWLockShared(&s_lock);
    list = (IdxEnt **)malloc((size_t)(s_idx_n ? s_idx_n : 1) * sizeof(IdxEnt *));
    if (list) {
        for (i = 0; i < s_idx_cap; i++)
            if (s_idx[i].rel && !rel_is_cosmetic(s_idx[i].rel)) list[n++] = &s_idx[i];
        qsort(list, (size_t)n, sizeof(IdxEnt *), idx_cmp);
    }
    for (i = 0; i < s_mod_count; i++) {
        const Mod *m = &s_mods[i];
        int k, sim = 0;
        if (m->info.state != TD5_MOD_ENABLED) continue;
        for (k = 0; k < n && !sim; k++) sim = (list[k]->winner == i);
        if (m->script_src && !m->info.script_cosmetic) sim = 1;   /* [round F FF item 2] */
        if (!sim && !m->info.balance_count && !m->info.track_count) continue;
        any = 1;
        h = fnv64_str(h, m->info.id);
        h = fnv64_str(h, m->info.version);
        for (k = 0; k < m->info.balance_count; k++) {
            h = fnv64_str(h, m->balance[k].code);
            h = fnv64_bytes(h, &m->balance[k].offset, sizeof(int));
            h = fnv64_bytes(h, &m->balance[k].value, sizeof(int32_t));
        }
        if (m->tracks_json) h = fnv64_str(h, m->tracks_json);
        if (m->script_src && !m->info.script_cosmetic)
            h = fnv64_bytes(h, m->script_src, (size_t)m->script_len);
    }
    for (i = 0; i < n; i++) {                         /* bytes of every sim-affecting file */
        const Mod *m = &s_mods[list[i]->winner];
        char path[MAX_PATH + 300];
        FILE *f;
        h = fnv64_str(h, list[i]->rel);
        f = NULL;
        if (snprintf(path, sizeof path, "%s/%s/%s/%s", s_root, m->info.folder, m->assets_dir,
                     list[i]->rel) < (int)sizeof path)
            f = fopen(path, "rb");
        if (f) {
            unsigned char buf[16384];
            size_t got;
            while ((got = fread(buf, 1, sizeof buf, f)) > 0) h = fnv64_bytes(h, buf, got);
            fclose(f);
        }
    }
    ReleaseSRWLockShared(&s_lock);
    free(list);
    s_hash = any ? (h ? h : 1) : 0;
    TD5_LOG_I(LOG_TAG, "mods: netplay sim hash %016llx (%d sim-affecting files)",
              (unsigned long long)s_hash, n);
    return s_hash;
}

/* [round G GB item 4] 1 when enabled mod i (load index) counts in the netplay
 * hash: it wins a non-cosmetic file, or has a race-scope script, balance rows or
 * tracks. The same rule as td5_mods_sim_hash. */
int td5_mods_is_sim(int i)
{
    int k, sim = 0;
    const Mod *m;
    if (!s_on || i < 0 || i >= s_mod_count) return 0;
    m = &s_mods[i];
    if (m->info.state != TD5_MOD_ENABLED) return 0;
    if (m->script_src && !m->info.script_cosmetic) return 1;
    if (m->info.balance_count || m->info.track_count) return 1;
    AcquireSRWLockShared(&s_lock);
    for (k = 0; k < s_idx_cap && !sim; k++)
        if (s_idx[k].rel && s_idx[k].winner == i && !rel_is_cosmetic(s_idx[k].rel)) sim = 1;
    ReleaseSRWLockShared(&s_lock);
    return sim;
}

int td5_mods_id_valid(const char *id) { return id_is_valid(id); }

int td5_mods_sim_summary(char *out, size_t out_n)
{
    size_t used = 0;
    int i, cnt = 0;
    if (!out || !out_n) return 0;
    out[0] = '\0';
    if (!td5_mods_sim_hash()) return 0;
    for (i = 0; i < s_mod_count; i++) {
        const Mod *m = &s_mods[i];
        if (m->info.state != TD5_MOD_ENABLED) continue;
        used += (size_t)snprintf(out + used, out_n - used, "%s%s@%s", cnt ? "," : "", m->info.id, m->info.version);
        cnt++;
        if (used >= out_n - 1) break;
    }
    return cnt;
}

/* ======================================================================== */
/* MODS screen edits (next start only)                                      */
/* ======================================================================== */

int td5_mods_ui_at(int pos)
{
    return (pos >= 0 && pos < s_mod_count) ? s_ui_order[pos] : -1;
}

void td5_mods_ui_set_enabled(int mod_index, int on)
{
    if (mod_index < 0 || mod_index >= s_mod_count) return;
    if (s_mods[mod_index].info.state == TD5_MOD_ERROR) return;
    s_mods[mod_index].info.next_enabled = on ? 1 : 0;
}

int td5_mods_ui_move(int pos, int delta)
{
    int np = pos + delta, t;
    if (pos < 0 || pos >= s_mod_count || np < 0 || np >= s_mod_count) return pos;
    t = s_ui_order[pos];
    s_ui_order[pos] = s_ui_order[np];
    s_ui_order[np] = t;
    return np;
}

int td5_mods_ui_dirty(void)
{
    int i;
    for (i = 0; i < s_mod_count; i++) {
        const TD5_ModInfo *m = &s_mods[i].info;
        if (s_ui_order[i] != i) return 1;
        if (m->state != TD5_MOD_ERROR && m->next_enabled != (m->state == TD5_MOD_ENABLED)) return 1;
    }
    return 0;
}

int td5_mods_ui_load_after_conflict(int mod_index, char *dep_out, size_t dep_n)
{
    int pos_self = -1, k, p;
    if (mod_index < 0 || mod_index >= s_mod_count) return 0;
    for (p = 0; p < s_mod_count; p++) if (s_ui_order[p] == mod_index) pos_self = p;
    for (k = 0; k < s_mods[mod_index].n_after; k++) {
        int d = find_mod_by_id(s_mods[mod_index].after[k]);
        if (d < 0 || d == mod_index) continue;
        for (p = pos_self + 1; p < s_mod_count; p++)
            if (s_ui_order[p] == d) {
                if (dep_out && dep_n) copy_str(dep_out, dep_n, s_mods[d].info.id);
                return 1;
            }
    }
    return 0;
}

int td5_mods_ui_save(void)
{
    char order[2048] = "", disabled[2048] = "", ini[MAX_PATH + 16];
    size_t uo = 0, ud = 0;
    int pos;
    if (!s_root[0]) return 0;
    CreateDirectoryA(s_root, NULL);
    for (pos = 0; pos < s_mod_count; pos++) {
        const TD5_ModInfo *m = &s_mods[s_ui_order[pos]].info;
        if (!m->id[0]) continue;
        if (uo < sizeof order - 1)
            uo += (size_t)snprintf(order + uo, sizeof order - uo, "%s%s", uo ? "," : "", m->id);
        if (m->state != TD5_MOD_ERROR && !m->next_enabled && ud < sizeof disabled - 1)
            ud += (size_t)snprintf(disabled + ud, sizeof disabled - ud, "%s%s", ud ? "," : "", m->id);
    }
    modlist_path(ini, sizeof ini);
    td5_plat_ini_set_str(ini, "Mods", "Order", order);
    td5_plat_ini_set_str(ini, "Mods", "Disabled", disabled);
    td5_plat_ini_flush(ini);
    TD5_LOG_I(LOG_TAG, "mods: saved %s Order=%s Disabled=%s (applies on restart)", ini, order, disabled);
    return 1;
}
