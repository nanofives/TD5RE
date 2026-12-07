/**
 * td5_mods_share.c -- netplay MOD DOWNLOAD (PORT-ONLY, round G GB item 4).
 * Contract, rules and folders: td5_mods_share.h. Plan: docs/plans/ROUND_G_GB_mods.md.
 */
#include "td5_mods_share.h"
#include "td5_mods.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5_i18n.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define LOG_TAG "asset"

/* every format in this module goes through here: the messages are cut at the
 * buffer on purpose (noinline keeps -Wformat-truncation out of it) */
static __attribute__((noinline)) int ms_snp(char *dst, size_t n, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = vsnprintf(dst, n, fmt, ap);
    va_end(ap);
    return r;
}


#define MS_FILES_MAX      4096
#define MS_FILE_MAX       (64LL * 1024 * 1024)
#define MS_MOD_MAX        (512LL * 1024 * 1024)
#define MS_DEPTH_MAX      12
#define MS_REL_MAX        200
#define MS_OFFER_MAX      (4u * 1024u * 1024u)    /* serialized offer cap */
#define MS_OFFER_MAGIC    0x314F534Du              /* "MSO1" */

typedef struct {
    char     rel[MS_REL_MAX + 1];    /* relative to the mod folder, '/' separators */
    uint32_t size;
    uint64_t hash;                   /* fnv64 of the bytes */
} MsFile;

typedef struct {
    char     id[TD5_MOD_ID_MAX + 1];
    char     version[24];
    char     folder[64];             /* host: the local folder; client: = id */
    uint64_t content_hash;           /* fnv64 over (rel, file hash) in rel order */
    uint64_t total;
    int      nfiles;
    MsFile  *files;
} MsMod;

/* ======================================================================== */
/* hashing + rules                                                          */
/* ======================================================================== */

static uint64_t fnv64(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
#define FNV64_INIT 14695981039346656037ull

static int file_cmp(const void *a, const void *b)
{
    return strcmp(((const MsFile *)a)->rel, ((const MsFile *)b)->rel);
}

static uint64_t content_hash(const MsMod *m)
{
    uint64_t h = FNV64_INIT;
    int i;
    for (i = 0; i < m->nfiles; i++) {
        h = fnv64(h, m->files[i].rel, strlen(m->files[i].rel) + 1);
        h = fnv64(h, &m->files[i].hash, sizeof m->files[i].hash);
        h = fnv64(h, &m->files[i].size, sizeof m->files[i].size);
    }
    return h;
}

static int ext_allowed(const char *rel)
{
    /* The types the mod loader reads: the manifest, Lua scripts, and the asset
     * formats under re/assets (pictures, sounds, fonts, track/car data, text). */
    static const char *const k_ext[] = {
        "json", "lua", "png", "tga", "bmp", "jpg", "jpeg", "wav", "ogg", "mp3", "ttf", "otf",
        "bin", "dat", "txt", "nfo", "prr", "csv", "trk", "hed", "r8", "r16", "md", "ini",
    };
    const char *slash = strrchr(rel, '/');
    const char *dot = strrchr(rel, '.');
    char low[8];
    size_t i, n;
    if (!dot || (slash && dot < slash)) return 0;
    n = strlen(dot + 1);
    if (n == 0 || n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)tolower((unsigned char)dot[1 + i]);
    for (i = 0; i < sizeof k_ext / sizeof k_ext[0]; i++)
        if (strcmp(low, k_ext[i]) == 0) return 1;
    return 0;
}

static int reserved_name(const char *seg, size_t len)
{
    static const char *const k_res[] = { "con", "prn", "aux", "nul" };
    char base[8];
    size_t n = 0, i;
    while (n < len && seg[n] != '.' && n < sizeof base - 1) { base[n] = (char)tolower((unsigned char)seg[n]); n++; }
    if (n < len && seg[n] != '.') return 0;          /* base longer than any reserved name */
    base[n] = '\0';
    for (i = 0; i < 4; i++) if (strcmp(base, k_res[i]) == 0) return 1;
    if (n == 4 && (strncmp(base, "com", 3) == 0 || strncmp(base, "lpt", 3) == 0) &&
        base[3] >= '0' && base[3] <= '9') return 1;
    return 0;
}

int td5_modshare_rel_ok(const char *rel, char *why, size_t why_n)
{
    const char *seg, *p;
    int depth = 0;
#define MS_NO(msg) do { if (why && why_n) ms_snp(why, why_n, "%s: %.60s", msg, rel ? rel : ""); return 0; } while (0)
    if (!rel || !rel[0] || strlen(rel) > MS_REL_MAX) MS_NO("path empty or too long");
    for (p = rel; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7E || *p == '\\') MS_NO("path character not allowed");
    if (!td5_mods_path_is_safe(rel)) MS_NO("path leaves the mod folder");
    seg = rel;
    for (;;) {
        const char *e = strchr(seg, '/');
        size_t len = e ? (size_t)(e - seg) : strlen(seg);
        if (len == 0) MS_NO("empty path part");
        if (seg[0] == '.') MS_NO("path part starts with a dot");
        if (seg[len - 1] == '.' || seg[len - 1] == ' ') MS_NO("path part ends with a dot or a space");
        if (reserved_name(seg, len)) MS_NO("Windows reserved name");
        if (++depth > MS_DEPTH_MAX + 1) MS_NO("folders nested too deep");
        if (!e) break;
        seg = e + 1;
    }
    if (!ext_allowed(rel)) MS_NO("file type not allowed");
#undef MS_NO
    return 1;
}

/* Checks one mod's list: rules on every path, sizes, duplicates (by case), mod.json. */
static int mod_list_ok(const MsMod *m, char *why, size_t why_n)
{
    int i, has_manifest = 0;
    uint64_t total = 0;
    if (!td5_mods_id_valid(m->id)) { ms_snp(why, why_n, "bad mod id"); return 0; }
    if (m->nfiles <= 0 || m->nfiles > MS_FILES_MAX) { ms_snp(why, why_n, "%s: %d files", m->id, m->nfiles); return 0; }
    for (i = 0; i < m->nfiles; i++) {
        char w[120];
        int k;
        if (!td5_modshare_rel_ok(m->files[i].rel, w, sizeof w)) { ms_snp(why, why_n, "%s: %s", m->id, w); return 0; }
        if ((int64_t)m->files[i].size > MS_FILE_MAX) { ms_snp(why, why_n, "%s: a file over 64 MB", m->id); return 0; }
        total += m->files[i].size;
        if (strcmp(m->files[i].rel, "mod.json") == 0) has_manifest = 1;
        for (k = 0; k < i; k++)
            if (_stricmp(m->files[k].rel, m->files[i].rel) == 0) {
                ms_snp(why, why_n, "%s: two paths differ only by case: %.60s", m->id, m->files[i].rel);
                return 0;
            }
    }
    if ((int64_t)total > MS_MOD_MAX) { ms_snp(why, why_n, "%s: over 512 MB", m->id); return 0; }
    if (total != m->total) { ms_snp(why, why_n, "%s: sizes do not add up", m->id); return 0; }
    if (!has_manifest) { ms_snp(why, why_n, "%s: no mod.json", m->id); return 0; }
    return 1;
}

/* ======================================================================== */
/* walking a local mod folder (host offer, client comparison)               */
/* ======================================================================== */

static int walk(MsMod *m, const char *abs_dir, const char *rel_dir, int depth, int hash_files, char *why, size_t why_n)
{
    char pattern[MAX_PATH + 8];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (depth > MS_DEPTH_MAX) { ms_snp(why, why_n, "%s: nested too deep", m->id); return 0; }
    ms_snp(pattern, sizeof pattern, "%s/*", abs_dir);
    h = FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) return 1;
    do {
        char rel[MS_REL_MAX + 2], abs[MAX_PATH + 8];
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            ms_snp(why, why_n, "%s: link or junction inside", m->id);
            FindClose(h);
            return 0;
        }
        if (ms_snp(rel, sizeof rel, "%s%s%s", rel_dir, rel_dir[0] ? "/" : "", fd.cFileName) >= (int)sizeof rel ||
            ms_snp(abs, sizeof abs, "%s/%s", abs_dir, fd.cFileName) >= (int)sizeof abs) {
            ms_snp(why, why_n, "%s: path too long", m->id);
            FindClose(h);
            return 0;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!walk(m, abs, rel, depth + 1, hash_files, why, why_n)) { FindClose(h); return 0; }
            continue;
        }
        if (m->nfiles >= MS_FILES_MAX) { ms_snp(why, why_n, "%s: over 4096 files", m->id); FindClose(h); return 0; }
        {
            MsFile *f = &m->files[m->nfiles];
            int64_t sz = ((int64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (sz > MS_FILE_MAX) { ms_snp(why, why_n, "%s: a file over 64 MB", m->id); FindClose(h); return 0; }
            ms_snp(f->rel, sizeof f->rel, "%s", rel);
            f->size = (uint32_t)sz;
            f->hash = FNV64_INIT;
            if (hash_files) {
                FILE *fp = fopen(abs, "rb");
                uint8_t buf[16384];
                size_t got;
                if (!fp) { ms_snp(why, why_n, "%s: cannot read %.60s", m->id, rel); FindClose(h); return 0; }
                while ((got = fread(buf, 1, sizeof buf, fp)) > 0) f->hash = fnv64(f->hash, buf, got);
                fclose(fp);
            }
            m->total += f->size;
            m->nfiles++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 1;
}

/* Every ENABLED race-affecting local mod, files hashed. Returns the count. */
static int local_sim_mods(MsMod *out, int max, char *why, size_t why_n)
{
    int i, n = 0;
    why[0] = '\0';
    for (i = 0; i < td5_mods_count() && n < max; i++) {
        const TD5_ModInfo *mi = td5_mods_get(i);
        MsMod *m;
        char dir[MAX_PATH + 80];
        if (!mi || mi->state != TD5_MOD_ENABLED || !td5_mods_is_sim(i)) continue;
        m = &out[n];
        memset(m, 0, sizeof *m);
        ms_snp(m->id, sizeof m->id, "%s", mi->id);
        ms_snp(m->version, sizeof m->version, "%s", mi->version);
        ms_snp(m->folder, sizeof m->folder, "%s", mi->folder);
        m->files = (MsFile *)calloc(MS_FILES_MAX, sizeof(MsFile));
        if (!m->files) { ms_snp(why, why_n, "out of memory"); return -1; }
        ms_snp(dir, sizeof dir, "%s/%s", td5_mods_root(), mi->folder);
        if (!walk(m, dir, "", 0, 1, why, why_n)) { n++; return -(n); }
        qsort(m->files, (size_t)m->nfiles, sizeof(MsFile), file_cmp);
        m->content_hash = content_hash(m);
        n++;
    }
    return n;
}

static void free_mods(MsMod *m, int n)
{
    int i;
    for (i = 0; i < n; i++) { free(m[i].files); m[i].files = NULL; }
}

/* ======================================================================== */
/* offer serialization                                                      */
/* ======================================================================== */

typedef struct { uint8_t *p; uint32_t n, cap; int bad; } Buf;
static void put(Buf *b, const void *d, uint32_t n)
{
    if (b->bad || b->n + n > b->cap) { b->bad = 1; return; }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}

static uint32_t serialize(const MsMod *mods, int n, uint8_t *out, uint32_t cap)
{
    Buf b = { out, 0, cap, 0 };
    uint32_t magic = MS_OFFER_MAGIC, nm = (uint32_t)n;
    int i, k;
    put(&b, &magic, 4);
    put(&b, &nm, 4);
    for (i = 0; i < n; i++) {
        const MsMod *m = &mods[i];
        uint32_t nf = (uint32_t)m->nfiles;
        put(&b, m->id, sizeof m->id);
        put(&b, m->version, sizeof m->version);
        put(&b, &m->content_hash, 8);
        put(&b, &m->total, 8);
        put(&b, &nf, 4);
        for (k = 0; k < m->nfiles; k++) {
            uint16_t rl = (uint16_t)strlen(m->files[k].rel);
            put(&b, &rl, 2);
            put(&b, m->files[k].rel, rl);
            put(&b, &m->files[k].size, 4);
            put(&b, &m->files[k].hash, 8);
        }
    }
    return b.bad ? 0 : b.n;
}

/* Parses an offer into mods[]; 0 and why on anything malformed. */
static int parse_offer(const uint8_t *p, uint32_t len, MsMod *mods, int *n_out, char *why, size_t why_n)
{
    uint32_t at = 0, magic, nm, i;
#define TAKE(dst, n) do { if (at + (n) > len) { ms_snp(why, why_n, "the host's mod list is cut short"); return 0; } \
                          memcpy((dst), p + at, (n)); at += (n); } while (0)
    TAKE(&magic, 4);
    TAKE(&nm, 4);
    if (magic != MS_OFFER_MAGIC || nm > TD5_MODSHARE_MAX_MODS) { ms_snp(why, why_n, "the host's mod list is not readable"); return 0; }
    for (i = 0; i < nm; i++) {
        MsMod *m = &mods[i];
        uint32_t nf, k;
        memset(m, 0, sizeof *m);
        TAKE(m->id, sizeof m->id);
        TAKE(m->version, sizeof m->version);
        m->id[sizeof m->id - 1] = '\0';
        m->version[sizeof m->version - 1] = '\0';
        TAKE(&m->content_hash, 8);
        TAKE(&m->total, 8);
        TAKE(&nf, 4);
        *n_out = (int)i + 1;
        if (nf == 0 || nf > MS_FILES_MAX) { ms_snp(why, why_n, "%s: %u files", m->id, (unsigned)nf); return 0; }
        m->files = (MsFile *)calloc(nf, sizeof(MsFile));
        if (!m->files) { ms_snp(why, why_n, "out of memory"); return 0; }
        for (k = 0; k < nf; k++) {
            uint16_t rl;
            TAKE(&rl, 2);
            if (rl == 0 || rl > MS_REL_MAX) { ms_snp(why, why_n, "%s: a path too long", m->id); return 0; }
            TAKE(m->files[k].rel, rl);
            m->files[k].rel[rl] = '\0';
            TAKE(&m->files[k].size, 4);
            TAKE(&m->files[k].hash, 8);
            m->nfiles++;
        }
        for (k = 0; k < sizeof m->version && m->version[k]; k++)
            if ((unsigned char)m->version[k] < 0x20 || (unsigned char)m->version[k] > 0x7E) m->version[k] = '?';
    }
#undef TAKE
    *n_out = (int)nm;
    return 1;
}

/* ======================================================================== */
/* host                                                                     */
/* ======================================================================== */

static CRITICAL_SECTION s_host_cs;
static int       s_host_cs_init;
static unsigned  s_host_gen = 0xFFFFFFFFu;
static MsMod     s_host_mods[TD5_MODSHARE_MAX_MODS];
static int       s_host_n;
static uint8_t  *s_host_offer;
static uint32_t  s_host_offer_len;
static uint64_t  s_host_total;
static char      s_host_why[160];

static void host_lock(void)
{
    if (!s_host_cs_init) { InitializeCriticalSection(&s_host_cs); s_host_cs_init = 1; }
    EnterCriticalSection(&s_host_cs);
}

const uint8_t *td5_modshare_host_offer(uint32_t *len, uint64_t *total_bytes, char *why, size_t why_n)
{
    const uint8_t *res;
    host_lock();
    if (s_host_gen != td5_mods_generation()) {
        int n, i;
        free_mods(s_host_mods, s_host_n);
        s_host_n = 0;
        free(s_host_offer);
        s_host_offer = NULL;
        s_host_offer_len = 0;
        s_host_total = 0;
        s_host_why[0] = '\0';
        s_host_gen = td5_mods_generation();
        n = local_sim_mods(s_host_mods, TD5_MODSHARE_MAX_MODS, s_host_why, sizeof s_host_why);
        if (n < 0) { s_host_n = -n; goto done; }
        s_host_n = n;
        for (i = 0; i < n; i++) {
            char w[160];
            if (!mod_list_ok(&s_host_mods[i], w, sizeof w)) {
                ms_snp(s_host_why, sizeof s_host_why, "cannot be shared: %s", w);
                goto done;
            }
            s_host_total += s_host_mods[i].total;
        }
        if (n > 0) {
            s_host_offer = (uint8_t *)malloc(MS_OFFER_MAX);
            if (s_host_offer) s_host_offer_len = serialize(s_host_mods, n, s_host_offer, MS_OFFER_MAX);
            if (!s_host_offer_len) ms_snp(s_host_why, sizeof s_host_why, "the mod list is too long to send");
        }
#ifndef TD5RE_RELEASE
        {   /* DEV: TD5RE_NET_TEST_MODS_TAMPER=traversal|reserved|ext|cap|hash makes the host
             * send a bad offer / bad bytes, to prove the client refuses each of them */
            const char *t = getenv("TD5RE_NET_TEST_MODS_TAMPER");
            if (t && t[0] && s_host_offer_len && n > 0 && s_host_mods[0].nfiles > 1) {
                MsMod *m = &s_host_mods[0];
                int k = (strcmp(m->files[0].rel, "mod.json") == 0) ? 1 : 0;
                if (strcmp(t, "traversal") == 0) ms_snp(m->files[k].rel, sizeof m->files[k].rel, "../escape.png");
                else if (strcmp(t, "reserved") == 0) ms_snp(m->files[k].rel, sizeof m->files[k].rel, "assets/con.png");
                else if (strcmp(t, "ext") == 0) ms_snp(m->files[k].rel, sizeof m->files[k].rel, "assets/run.exe");
                else if (strcmp(t, "cap") == 0) { m->total += 40u * 1024u * 1024u - m->files[k].size; m->files[k].size = 40u * 1024u * 1024u; }
                s_host_offer_len = serialize(s_host_mods, n, s_host_offer, MS_OFFER_MAX);
                TD5_LOG_W(LOG_TAG, "mods share: DEV tamper '%s' applied to the offer", t);
            }
        }
#endif
        TD5_LOG_I(LOG_TAG, "mods share: offer %d race-affecting mod(s), %llu bytes, list %u bytes%s%s",
                  n, (unsigned long long)s_host_total, (unsigned)s_host_offer_len,
                  s_host_why[0] ? " -- " : "", s_host_why);
    }
done:
    if (s_host_why[0] || !s_host_offer_len) {
        if (why && why_n) ms_snp(why, why_n, "%s", s_host_why[0] ? s_host_why : "no race-affecting mod");
        res = NULL;
    } else {
        if (len) *len = s_host_offer_len;
        if (total_bytes) *total_bytes = s_host_total;
        res = s_host_offer;
    }
    LeaveCriticalSection(&s_host_cs);
    return res;
}

int td5_modshare_host_read(uint32_t mi, uint32_t fi, uint32_t offset, uint8_t *out, int max)
{
    char path[MAX_PATH + 300];
    FILE *fp;
    int got = -1;
    host_lock();
    if ((int)mi < s_host_n && s_host_mods[mi].files && (int)fi < s_host_mods[mi].nfiles &&
        offset < s_host_mods[mi].files[fi].size) {
        const MsFile *f = &s_host_mods[mi].files[fi];
        ms_snp(path, sizeof path, "%s/%s/%s", td5_mods_root(), s_host_mods[mi].folder, f->rel);
        fp = fopen(path, "rb");
        if (fp) {
            uint32_t want = f->size - offset;
            if (want > (uint32_t)max) want = (uint32_t)max;
            if (fseek(fp, (long)offset, SEEK_SET) == 0) got = (int)fread(out, 1, want, fp);
            fclose(fp);
#ifndef TD5RE_RELEASE
            {
                const char *t = getenv("TD5RE_NET_TEST_MODS_TAMPER");
                if (got > 0 && t && strcmp(t, "hash") == 0 && offset == 0) out[0] ^= 0x5A;
            }
#endif
        }
    }
    LeaveCriticalSection(&s_host_cs);
    return got;
}

/* ======================================================================== */
/* client                                                                   */
/* ======================================================================== */

#define MS_LIST_PAGES_MAX  (MS_OFFER_MAX / TD5_MODSHARE_PAGE + 1)

static CRITICAL_SECTION s_cl_cs;
static int       s_cl_cs_init;
static volatile LONG s_cl_state;
static uint32_t  s_cl_token;
static char      s_cl_error[192];
/* offer download */
static uint8_t  *s_cl_list;
static uint32_t  s_cl_list_len;
static uint32_t  s_cl_list_pages;
static uint8_t  *s_cl_list_have;            /* per page */
static uint32_t  s_cl_list_got;
static uint32_t  s_cl_req_ms;
/* comparison */
static MsMod     s_cl_offer[TD5_MODSHARE_MAX_MODS];
static int       s_cl_offer_n;
static int       s_cl_need[TD5_MODSHARE_MAX_MODS];   /* 1 = MISSING, 2 = DIFFERENT */
static char      s_cl_have_ver[TD5_MODSHARE_MAX_MODS][24];
static char      s_cl_extra[TD5_MODSHARE_MAX_MODS][TD5_MOD_ID_MAX + 1];
static char      s_cl_extra_ver[TD5_MODSHARE_MAX_MODS][24];
static int       s_cl_extra_n;
static uint64_t  s_cl_dl_total;
/* file download (one file at a time) */
static int       s_cl_mod, s_cl_file;
static uint8_t  *s_cl_fbuf;
static uint8_t  *s_cl_fhave;                /* per chunk */
static uint32_t  s_cl_fchunks, s_cl_fgot;
static uint32_t  s_cl_range_from;           /* lowest chunk not received yet */
static uint32_t  s_cl_req_hi;               /* chunks requested so far (window top) */
static uint64_t  s_cl_done_bytes;
/* staging + install journal */
static char      s_cl_stage[TD5_MODSHARE_MAX_MODS][MAX_PATH];
static char      s_cl_installed[TD5_MODSHARE_MAX_MODS][MAX_PATH];
static char      s_cl_replaced_from[TD5_MODSHARE_MAX_MODS][MAX_PATH];
static char      s_cl_replaced_to[TD5_MODSHARE_MAX_MODS][MAX_PATH];
static int       s_cl_installed_n, s_cl_replaced_n;
static char      s_cl_disabled[TD5_MODSHARE_MAX_MODS][TD5_MOD_ID_MAX + 1];
static int       s_cl_disabled_n;

static void cl_lock(void)
{
    if (!s_cl_cs_init) { InitializeCriticalSection(&s_cl_cs); s_cl_cs_init = 1; }
    EnterCriticalSection(&s_cl_cs);
}
static void cl_unlock(void) { LeaveCriticalSection(&s_cl_cs); }

static void cl_fail(const char *msg)
{
    ms_snp(s_cl_error, sizeof s_cl_error, "%s", msg);
    InterlockedExchange(&s_cl_state, TD5_MS_FAILED);
    TD5_LOG_W(LOG_TAG, "mods download: refused: %s", msg);
}

static int dl_max_mb(void)
{
    return td5_env_int("TD5RE_NET_MOD_DL_MAX_MB", 256, 1, 4096);
}

/* A folder we write into: it must not be a link or a junction. Creates it. */
static int safe_dir(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    if (a == INVALID_FILE_ATTRIBUTES) {
        if (!CreateDirectoryA(path, NULL)) return 0;
        a = GetFileAttributesA(path);
    }
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
           !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

/* Removes a folder WE created (staging): files and sub-folders, never following a
 * link (one found is left in place and the removal reports failure). */
static int remove_tree(const char *dir)
{
    char pattern[MAX_PATH + 8];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int ok = 1;
    DWORD a = GetFileAttributesA(dir);
    if (a == INVALID_FILE_ATTRIBUTES) return 1;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return 0;
    ms_snp(pattern, sizeof pattern, "%s/*", dir);
    h = FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char p[MAX_PATH + 8];
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            ms_snp(p, sizeof p, "%s/%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { ok = 0; continue; }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok &= remove_tree(p);
            else ok &= DeleteFileA(p) ? 1 : 0;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (ok) ok = RemoveDirectoryA(dir) ? 1 : 0;
    return ok;
}

static void cl_clean_staging(void)
{
    char dl[MAX_PATH + 16];
    int i;
    for (i = 0; i < TD5_MODSHARE_MAX_MODS; i++)
        if (s_cl_stage[i][0]) { remove_tree(s_cl_stage[i]); s_cl_stage[i][0] = '\0'; }
    ms_snp(dl, sizeof dl, "%s/.download", td5_mods_root());
    RemoveDirectoryA(dl);                     /* only when empty */
}

static void cl_free(void)
{
    free(s_cl_list); s_cl_list = NULL;
    free(s_cl_list_have); s_cl_list_have = NULL;
    free(s_cl_fbuf); s_cl_fbuf = NULL;
    free(s_cl_fhave); s_cl_fhave = NULL;
    free_mods(s_cl_offer, s_cl_offer_n);
    s_cl_offer_n = 0;
}

void td5_modshare_client_cancel(void)
{
    cl_lock();
    if (s_cl_state == TD5_MS_DOWNLOADING) cl_clean_staging();
    cl_free();
    InterlockedExchange(&s_cl_state, TD5_MS_IDLE);
    cl_unlock();
}

void td5_modshare_client_begin(uint32_t token)
{
    cl_lock();
    cl_free();
    memset(s_cl_stage, 0, sizeof s_cl_stage);
    s_cl_token = token;
    s_cl_error[0] = '\0';
    s_cl_list_len = 0;
    s_cl_list_pages = 0;
    s_cl_list_got = 0;
    s_cl_req_ms = 0;
    s_cl_extra_n = 0;
    s_cl_dl_total = 0;
    s_cl_done_bytes = 0;
    s_cl_installed_n = s_cl_replaced_n = s_cl_disabled_n = 0;
    InterlockedExchange(&s_cl_state, TD5_MS_LISTING);
    TD5_LOG_I(LOG_TAG, "mods download: the host offers its mods (token %08X)", (unsigned)token);
    cl_unlock();
}

int td5_modshare_client_state(void) { return (int)s_cl_state; }
uint32_t td5_modshare_client_token(void) { return s_cl_token; }
const char *td5_modshare_client_error(void) { return s_cl_error; }

void td5_modshare_client_on_list(uint32_t page, uint32_t npages, uint32_t total_len,
                                 const uint8_t *data, int n)
{
    cl_lock();
    if (s_cl_state != TD5_MS_LISTING || n < 0 || n > TD5_MODSHARE_PAGE) { cl_unlock(); return; }
    if (!s_cl_list) {
        if (total_len == 0 || total_len > MS_OFFER_MAX || npages != (total_len + TD5_MODSHARE_PAGE - 1) / TD5_MODSHARE_PAGE) {
            cl_unlock();
            return;
        }
        s_cl_list = (uint8_t *)calloc(1, total_len);
        s_cl_list_have = (uint8_t *)calloc(1, npages);
        if (!s_cl_list || !s_cl_list_have) { cl_unlock(); return; }
        s_cl_list_len = total_len;
        s_cl_list_pages = npages;
    }
    if (npages == s_cl_list_pages && total_len == s_cl_list_len && page < npages && !s_cl_list_have[page]) {
        uint32_t off = page * TD5_MODSHARE_PAGE;
        uint32_t want = (off + TD5_MODSHARE_PAGE <= total_len) ? TD5_MODSHARE_PAGE : total_len - off;
        if ((uint32_t)n == want) {
            memcpy(s_cl_list + off, data, want);
            s_cl_list_have[page] = 1;
            s_cl_list_got++;
        }
    }
    cl_unlock();
}

void td5_modshare_client_on_chunk(uint32_t m, uint32_t f, uint32_t off, const uint8_t *data, int n)
{
    cl_lock();
    if (s_cl_state == TD5_MS_DOWNLOADING && (int)m == s_cl_mod && (int)f == s_cl_file && s_cl_fbuf &&
        off % TD5_MODSHARE_CHUNK == 0 && n > 0 && n <= TD5_MODSHARE_CHUNK) {
        const MsFile *fi = &s_cl_offer[m].files[f];
        uint32_t c = off / TD5_MODSHARE_CHUNK;
        uint32_t want = (off + TD5_MODSHARE_CHUNK <= fi->size) ? TD5_MODSHARE_CHUNK : fi->size - off;
        if (c < s_cl_fchunks && !s_cl_fhave[c] && (uint32_t)n == want) {
            memcpy(s_cl_fbuf + off, data, (size_t)n);
            s_cl_fhave[c] = 1;
            s_cl_fgot++;
            s_cl_done_bytes += (uint64_t)n;
        }
    }
    cl_unlock();
}

/* Offer received in full: parse, check every rule, compare with ours. */
static void cl_compare(void)
{
    MsMod mine[TD5_MODSHARE_MAX_MODS];
    char why[192];
    int nmine, i, k, any_need = 0;
    if (!parse_offer(s_cl_list, s_cl_list_len, s_cl_offer, &s_cl_offer_n, why, sizeof why)) { cl_fail(why); return; }
    memset(mine, 0, sizeof mine);
    nmine = local_sim_mods(mine, TD5_MODSHARE_MAX_MODS, why, sizeof why);
    if (nmine < 0) { free_mods(mine, -nmine); cl_fail(why); return; }
    s_cl_dl_total = 0;
    for (i = 0; i < s_cl_offer_n; i++) {
        const MsMod *o = &s_cl_offer[i];
        s_cl_need[i] = 1;
        s_cl_have_ver[i][0] = '\0';
        for (k = 0; k < nmine; k++)
            if (strcmp(mine[k].id, o->id) == 0) {
                s_cl_need[i] = (mine[k].content_hash == o->content_hash) ? 0 : 2;
                ms_snp(s_cl_have_ver[i], sizeof s_cl_have_ver[i], "%s", mine[k].version);
            }
        if (s_cl_need[i]) {
            if (!mod_list_ok(o, why, sizeof why)) { free_mods(mine, nmine); cl_fail(why); return; }
            s_cl_dl_total += o->total;
            any_need = 1;
        }
    }
    s_cl_extra_n = 0;
    for (k = 0; k < nmine; k++) {
        int found = 0;
        for (i = 0; i < s_cl_offer_n; i++) if (strcmp(mine[k].id, s_cl_offer[i].id) == 0) found = 1;
        if (!found && s_cl_extra_n < TD5_MODSHARE_MAX_MODS) {
            ms_snp(s_cl_extra[s_cl_extra_n], sizeof s_cl_extra[0], "%s", mine[k].id);
            ms_snp(s_cl_extra_ver[s_cl_extra_n], sizeof s_cl_extra_ver[0], "%s", mine[k].version);
            s_cl_extra_n++;
        }
    }
    free_mods(mine, nmine);
    if (s_cl_dl_total > (uint64_t)dl_max_mb() * 1024u * 1024u) {
        ms_snp(why, sizeof why, "the download is %llu MB, over the %d MB limit",
                 (unsigned long long)(s_cl_dl_total >> 20), dl_max_mb());
        cl_fail(why);
        return;
    }
    if (!any_need && !s_cl_extra_n) { cl_fail("the mods match: nothing to download"); return; }
    TD5_LOG_I(LOG_TAG, "mods download: %d mod(s) offered, %llu bytes to download, %d extra of ours",
              s_cl_offer_n, (unsigned long long)s_cl_dl_total, s_cl_extra_n);
    InterlockedExchange(&s_cl_state, TD5_MS_READY);
}

int td5_modshare_client_lines(char (*lines)[96], int max)
{
    int i, n = 0;
    cl_lock();
    for (i = 0; i < s_cl_offer_n && n < max; i++) {
        if (s_cl_need[i] == 1)
            ms_snp(lines[n++], 96, TR("MISSING: %s %s"), s_cl_offer[i].id, s_cl_offer[i].version);
        else if (s_cl_need[i] == 2)
            ms_snp(lines[n++], 96, TR("DIFFERENT: %s %s (YOU %s)"), s_cl_offer[i].id, s_cl_offer[i].version,
                     s_cl_have_ver[i][0] ? s_cl_have_ver[i] : "?");
    }
    for (i = 0; i < s_cl_extra_n && n < max; i++)
        ms_snp(lines[n++], 96, TR("ONLY YOURS: %s %s"), s_cl_extra[i], s_cl_extra_ver[i]);
    cl_unlock();
    return n;
}

uint64_t td5_modshare_client_download_bytes(void) { return s_cl_dl_total; }
int td5_modshare_client_needs_download(void) { return s_cl_dl_total > 0; }
int td5_modshare_client_extra_count(void) { return s_cl_extra_n; }

int td5_modshare_client_progress(uint64_t *done, uint64_t *total)
{
    if (done) *done = s_cl_done_bytes;
    if (total) *total = s_cl_dl_total;
    return s_cl_dl_total ? (int)(s_cl_done_bytes * 100u / s_cl_dl_total) : 100;
}

/* next file to download, from (m, f) on; 0 when everything is in */
static int cl_next_file(void)
{
    while (s_cl_mod < s_cl_offer_n) {
        if (!s_cl_need[s_cl_mod]) { s_cl_mod++; s_cl_file = 0; continue; }
        if (s_cl_file < s_cl_offer[s_cl_mod].nfiles) return 1;
        s_cl_mod++;
        s_cl_file = 0;
    }
    return 0;
}

static int cl_open_file(void)
{
    const MsFile *f = &s_cl_offer[s_cl_mod].files[s_cl_file];
    free(s_cl_fbuf);
    free(s_cl_fhave);
    s_cl_fchunks = (f->size + TD5_MODSHARE_CHUNK - 1) / TD5_MODSHARE_CHUNK;
    s_cl_fbuf = (uint8_t *)malloc(f->size ? f->size : 1);
    s_cl_fhave = (uint8_t *)calloc(1, s_cl_fchunks ? s_cl_fchunks : 1);
    s_cl_fgot = 0;
    s_cl_range_from = 0;
    s_cl_req_hi = 0;
    s_cl_req_ms = 0;
    return s_cl_fbuf && s_cl_fhave;
}

/* writes the finished file into the mod's staging folder */
static int cl_store_file(char *why, size_t why_n)
{
    const MsMod *m = &s_cl_offer[s_cl_mod];
    const MsFile *f = &m->files[s_cl_file];
    char path[MAX_PATH + 300], *p;
    HANDLE h;
    DWORD wrote = 0;
    uint64_t hh = fnv64(FNV64_INIT, s_cl_fbuf, f->size);
    if (hh != f->hash) { ms_snp(why, why_n, "%s: %.60s does not match its checksum", m->id, f->rel); return 0; }
    if (!s_cl_stage[s_cl_mod][0]) {
        char dl[MAX_PATH + 16];
        ms_snp(dl, sizeof dl, "%s/.download", td5_mods_root());
        if (!safe_dir(td5_mods_root()) || !safe_dir(dl)) { ms_snp(why, why_n, "cannot use the mods/.download folder"); return 0; }
        ms_snp(s_cl_stage[s_cl_mod], MAX_PATH, "%s/%s.%08x", dl, m->id, (unsigned)(GetTickCount() ^ (s_cl_token * 2654435761u)));
        if (!CreateDirectoryA(s_cl_stage[s_cl_mod], NULL) || !safe_dir(s_cl_stage[s_cl_mod])) {
            ms_snp(why, why_n, "cannot create the staging folder"); return 0;
        }
    }
    ms_snp(path, sizeof path, "%s/%s", s_cl_stage[s_cl_mod], f->rel);
    for (p = path + strlen(s_cl_stage[s_cl_mod]) + 1; *p; p++) {   /* sub-folders, each checked */
        if (*p != '/') continue;
        *p = '\0';
        if (!safe_dir(path)) { *p = '/'; ms_snp(why, why_n, "cannot create a folder for %.60s", f->rel); return 0; }
        *p = '/';
    }
    h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { ms_snp(why, why_n, "cannot write %.60s", f->rel); return 0; }
    if (f->size && (!WriteFile(h, s_cl_fbuf, f->size, &wrote, NULL) || wrote != f->size)) {
        CloseHandle(h);
        ms_snp(why, why_n, "cannot write %.60s", f->rel);
        return 0;
    }
    CloseHandle(h);
    return 1;
}

/* every needed mod is staged and checked: move them in, the old copies aside */
static int cl_install(char *why, size_t why_n)
{
    char rp[MAX_PATH + 16];
    int i, k;
    SYSTEMTIME st;
    GetLocalTime(&st);
    ms_snp(rp, sizeof rp, "%s/.replaced", td5_mods_root());
    for (i = 0; i < s_cl_offer_n; i++) {
        char dst[MAX_PATH + 80];
        const MsMod *m = &s_cl_offer[i];
        if (!s_cl_need[i]) continue;
        if (content_hash(m) != m->content_hash) { ms_snp(why, why_n, "%s: the file list does not match its checksum", m->id); return 0; }
        ms_snp(dst, sizeof dst, "%s/%s", td5_mods_root(), m->id);
        /* the old copy (any folder holding that id, or a folder named like it) goes aside */
        for (k = 0; k <= td5_mods_count(); k++) {
            char from[MAX_PATH + 80], to[MAX_PATH + 120];
            const TD5_ModInfo *mi = (k < td5_mods_count()) ? td5_mods_get(k) : NULL;
            if (mi && strcmp(mi->id, m->id) != 0) continue;
            if (mi) ms_snp(from, sizeof from, "%s/%s", td5_mods_root(), mi->folder);
            else ms_snp(from, sizeof from, "%s", dst);
            if (GetFileAttributesA(from) == INVALID_FILE_ATTRIBUTES) continue;
            if (!safe_dir(rp)) { ms_snp(why, why_n, "cannot use the mods/.replaced folder"); return 0; }
            ms_snp(to, sizeof to, "%s/%s-%04d%02d%02d-%02d%02d%02d-%d", rp, m->id, st.wYear, st.wMonth, st.wDay,
                     st.wHour, st.wMinute, st.wSecond, s_cl_replaced_n);
            if (!MoveFileExA(from, to, 0)) { ms_snp(why, why_n, "cannot move the old %s aside", m->id); return 0; }
            ms_snp(s_cl_replaced_from[s_cl_replaced_n], MAX_PATH, "%s", from);
            ms_snp(s_cl_replaced_to[s_cl_replaced_n], MAX_PATH, "%s", to);
            s_cl_replaced_n++;
            TD5_LOG_I(LOG_TAG, "mods download: old copy %s -> %s", from, to);
        }
        if (!MoveFileExA(s_cl_stage[i], dst, 0)) { ms_snp(why, why_n, "cannot install %s", m->id); return 0; }
        ms_snp(s_cl_installed[s_cl_installed_n++], MAX_PATH, "%s", dst);
        s_cl_stage[i][0] = '\0';
        TD5_LOG_I(LOG_TAG, "mods download: installed %s %s (%d files, %llu bytes)", m->id, m->version,
                  m->nfiles, (unsigned long long)m->total);
    }
    return 1;
}

void td5_modshare_client_accept(void)
{
    cl_lock();
    if (s_cl_state == TD5_MS_READY) {
        s_cl_mod = 0;
        s_cl_file = 0;
        s_cl_done_bytes = 0;
        InterlockedExchange(&s_cl_state, TD5_MS_DOWNLOADING);
        if (cl_next_file() && !cl_open_file()) cl_fail("out of memory");
        TD5_LOG_I(LOG_TAG, "mods download: accepted, %llu bytes", (unsigned long long)s_cl_dl_total);
    }
    cl_unlock();
}

static void cl_finish(void)
{
    char why[192];
    int i, k;
    if (!cl_install(why, sizeof why)) {
        td5_modshare_client_rollback();    /* the lock is reentrant on this thread */
        cl_clean_staging();
        cl_fail(why);
        return;
    }
    cl_clean_staging();
    /* the player's own race-affecting mods the host does not run: off for now */
    for (i = 0; i < s_cl_extra_n; i++)
        for (k = 0; k < td5_mods_count(); k++) {
            const TD5_ModInfo *mi = td5_mods_get(k);
            if (mi && strcmp(mi->id, s_cl_extra[i]) == 0) {
                td5_mods_ui_set_enabled(k, 0);
                ms_snp(s_cl_disabled[s_cl_disabled_n++], sizeof s_cl_disabled[0], "%s", mi->id);
            }
        }
    if (s_cl_disabled_n) td5_mods_ui_save();
    td5_mods_reload();
    TD5_LOG_I(LOG_TAG, "mods download: done, mods reloaded (netplay hash %016llx)",
              (unsigned long long)td5_mods_sim_hash());
    InterlockedExchange(&s_cl_state, TD5_MS_DONE);
}

void td5_modshare_client_pump(TD5_ModShareSendFn send, uint32_t now_ms)
{
    uint32_t msg[8];
    cl_lock();
    if (s_cl_state == TD5_MS_LISTING) {
        if (s_cl_list && s_cl_list_got == s_cl_list_pages) {
            cl_compare();
        } else if (now_ms - s_cl_req_ms >= 150u) {
            uint32_t from = 0;
            if (s_cl_list_have) while (from < s_cl_list_pages && s_cl_list_have[from]) from++;
            msg[0] = 0; msg[1] = TD5_MODSHARE_REQ_LIST;   /* the sender writes the magic */
            msg[2] = s_cl_token; msg[3] = from; msg[4] = 32;
            cl_unlock();
            send(msg, 20);
            cl_lock();
            s_cl_req_ms = now_ms;
        }
    } else if (s_cl_state == TD5_MS_DOWNLOADING) {
        if (s_cl_fhave && s_cl_fgot == s_cl_fchunks) {
            char why[192];
            if (!cl_store_file(why, sizeof why)) {
                cl_clean_staging();
                cl_fail(why);
            } else {
                s_cl_file++;
                if (cl_next_file()) {
                    if (!cl_open_file()) cl_fail("out of memory");
                } else {
                    cl_finish();
                }
            }
        } else if (s_cl_fhave) {
            /* sliding window: ask for the next range once less than half a range is
             * still in flight; after 250 ms without progress ask again from the lowest
             * missing chunk (lost datagrams, or the host's rate cap skipped some) */
            uint32_t lo = s_cl_range_from, from = 0, n = 0;
            while (lo < s_cl_fchunks && s_cl_fhave[lo]) lo++;
            if (lo != s_cl_range_from) { s_cl_range_from = lo; s_cl_req_ms = now_ms; }
            if (s_cl_req_hi < lo) s_cl_req_hi = lo;
            if (now_ms - s_cl_req_ms >= 250u) {
                from = lo;
                s_cl_req_hi = lo;
                s_cl_req_ms = now_ms;
            } else if (s_cl_req_hi - lo < TD5_MODSHARE_RANGE / 2 && s_cl_req_hi < s_cl_fchunks) {
                from = s_cl_req_hi;
            } else {
                from = s_cl_fchunks;               /* enough in flight */
            }
            if (from < s_cl_fchunks) {
                n = s_cl_fchunks - from;
                if (n > TD5_MODSHARE_RANGE) n = TD5_MODSHARE_RANGE;
                s_cl_req_hi = from + n;
                msg[0] = 0; msg[1] = TD5_MODSHARE_REQ_RANGE;
                msg[2] = s_cl_token; msg[3] = (uint32_t)s_cl_mod; msg[4] = (uint32_t)s_cl_file;
                msg[5] = from * TD5_MODSHARE_CHUNK; msg[6] = n;
                cl_unlock();
                send(msg, 28);
                cl_lock();
            }
        }
    }
    cl_unlock();
}

void td5_modshare_client_rollback(void)
{
    int i;
    cl_lock();
    for (i = s_cl_installed_n - 1; i >= 0; i--) {
        char dl[MAX_PATH + 16], tmp[MAX_PATH + 64];
        ms_snp(dl, sizeof dl, "%s/.download", td5_mods_root());
        safe_dir(dl);
        ms_snp(tmp, sizeof tmp, "%s/rollback.%08x.%d", dl, (unsigned)GetTickCount(), i);
        if (MoveFileExA(s_cl_installed[i], tmp, 0)) remove_tree(tmp);
        TD5_LOG_W(LOG_TAG, "mods download: rolled back %s", s_cl_installed[i]);
    }
    for (i = s_cl_replaced_n - 1; i >= 0; i--) {
        if (MoveFileExA(s_cl_replaced_to[i], s_cl_replaced_from[i], 0))
            TD5_LOG_W(LOG_TAG, "mods download: restored %s", s_cl_replaced_from[i]);
    }
    for (i = 0; i < s_cl_disabled_n; i++) {
        int k;
        for (k = 0; k < td5_mods_count(); k++) {
            const TD5_ModInfo *mi = td5_mods_get(k);
            if (mi && strcmp(mi->id, s_cl_disabled[i]) == 0) td5_mods_ui_set_enabled(k, 1);
        }
    }
    if (s_cl_disabled_n) td5_mods_ui_save();
    s_cl_installed_n = s_cl_replaced_n = s_cl_disabled_n = 0;
    {
        char dl[MAX_PATH + 16];
        ms_snp(dl, sizeof dl, "%s/.download", td5_mods_root());
        RemoveDirectoryA(dl);
    }
    cl_unlock();
    td5_mods_reload();
}
