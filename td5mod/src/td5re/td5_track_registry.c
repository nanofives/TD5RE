/**
 * td5_track_registry.c -- runtime registry for custom (user-built) tracks.
 *
 * Parses re/assets/levels/custom_tracks.json (manifest written by
 * re/tools/td5_trackgen.py) into a small static table queried by the frontend
 * (by slot) and the asset loader (by level). Absent / malformed manifest is
 * non-fatal: the game runs with zero custom tracks.
 *
 * Manifest schema:
 *   { "_format":"td5_custom_tracks", "_version":1,
 *     "tracks": [
 *       { "slot":37, "level":40, "name":"TEST OVAL", "circuit":true,
 *         "start_span":0, "finish_span":0, "sky_pitch":0.08, "tga":-1 }, ...
 *     ] }
 */
#include "td5_track_registry.h"
#include "td5_platform.h"
#include "td5_mods.h"   /* [round F FF] tracks shipped by mods */
#include "deps/cjson/cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_TAG "asset"

#define TD5_CUSTOM_TRACK_MANIFEST "re/assets/levels/custom_tracks.json"

typedef struct {
    int   slot;
    int   level;
    char  name[40];
    int   circuit;       /* 1 = circuit (lap), 0 = point-to-point */
    int   start_span;
    int   finish_span;
    float sky_pitch;
    int   tga;           /* preview trak TGA index, or -1 */
} TD5_CustomTrack;

static TD5_CustomTrack s_tracks[TD5_CUSTOM_TRACK_MAX];
static int s_track_count = 0;
static int s_slot_max = TD5_CUSTOM_TRACK_SLOT_BASE;

/* The procedurally generated track lives OUTSIDE the manifest table. It used
 * to take a row via set_auto, which silently failed once a user's
 * custom_tracks.json filled all TD5_CUSTOM_TRACK_MAX rows -- the auto slot
 * then never registered and its level number fell through to an unrelated
 * shipped level (observed: slot 60 loading level023.zip). Dedicated storage
 * removes the contention entirely. */
static TD5_CustomTrack s_auto;
static int s_auto_valid = 0;

/* [J8 GEO-PICK 2026-10-03] The GEO TRACK places (La Plata, Valparaiso, ...) are
 * selectable tracks in their own right, one slot and one level dir each, so
 * they need N rows -- set_auto's dedicated single struct cannot hold them and
 * the manifest table must stay free for the user's own custom_tracks.json.
 * A third dedicated table costs 12 structs and keeps all three populations
 * independent: a full manifest cannot evict a place, and a place cannot evict
 * the auto track. */
static TD5_CustomTrack s_geo[TD5_GEO_TRACK_MAX];
static int s_geo_valid[TD5_GEO_TRACK_MAX];
static int s_geo_count = 0;

/* Read a whole file into a malloc'd, NUL-terminated buffer (for cJSON_Parse).
 * Mirrors td5_assetsrc.c's reader (which is file-static there). */
static char *registry_read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *buf;
    size_t nread;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    nread = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nread] = '\0';
    return buf;
}

static int json_int(const cJSON *obj, const char *key, int dflt)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(n)) return (int)n->valuedouble;
    return dflt;
}

static int json_bool(const cJSON *obj, const char *key, int dflt)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(n)) return cJSON_IsTrue(n) ? 1 : 0;
    if (cJSON_IsNumber(n)) return n->valuedouble != 0.0 ? 1 : 0;
    return dflt;
}

static float json_float(const cJSON *obj, const char *key, float dflt)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(n)) return (float)n->valuedouble;
    return dflt;
}

/* Append one "tracks" array. [round F FF] a later entry with the same slot REPLACES the
 * earlier one (mods load after the base manifest, in load order: later wins). */
static void registry_add_tracks(const cJSON *tracks, const char *src)
{
    const cJSON *item;
    if (!cJSON_IsArray(tracks)) return;
    {
        cJSON_ArrayForEach(item, tracks) {
            const cJSON *name;
            TD5_CustomTrack *t;
            int slot, k;
            if (!cJSON_IsObject(item)) continue;
            slot = json_int(item, "slot", -1);
            t = NULL;
            for (k = 0; k < s_track_count; k++)
                if (s_tracks[k].slot == slot) {
                    TD5_LOG_I(LOG_TAG, "track registry: slot %d from %s replaces '%s'",
                              slot, src, s_tracks[k].name);
                    t = &s_tracks[k];
                    break;
                }
            if (!t && s_track_count >= TD5_CUSTOM_TRACK_MAX) {
                TD5_LOG_W(LOG_TAG, "track registry: more than %d custom tracks; "
                          "ignoring the rest", TD5_CUSTOM_TRACK_MAX);
                break;
            }
            if (slot < TD5_CUSTOM_TRACK_SLOT_BASE) {
                TD5_LOG_W(LOG_TAG, "track registry: skipping entry with invalid "
                          "slot %d (must be >= %d)", slot, TD5_CUSTOM_TRACK_SLOT_BASE);
                continue;
            }
            if (!t) t = &s_tracks[s_track_count++];
            t->slot       = slot;
            t->level      = json_int(item, "level", -1);
            t->circuit    = json_bool(item, "circuit", 1);
            t->start_span = json_int(item, "start_span", 0);
            t->finish_span = json_int(item, "finish_span", 0);
            t->sky_pitch  = json_float(item, "sky_pitch", 0.08f);
            t->tga        = json_int(item, "tga", -1);
            name = cJSON_GetObjectItemCaseSensitive(item, "name");
            if (cJSON_IsString(name) && name->valuestring) {
                strncpy(t->name, name->valuestring, sizeof(t->name) - 1);
                t->name[sizeof(t->name) - 1] = '\0';
            } else {
                snprintf(t->name, sizeof(t->name), "CUSTOM TRACK %d", slot);
            }
            if (slot + 1 > s_slot_max) s_slot_max = slot + 1;
            TD5_LOG_I(LOG_TAG, "track registry: slot %d -> level %d '%s' (%s, "
                      "start=%d finish=%d)", t->slot, t->level, t->name,
                      t->circuit ? "circuit" : "p2p", t->start_span, t->finish_span);
        }
    }
}

static void registry_add_file(const char *path)
{
    char *text = registry_read_file(path);
    cJSON *root;
    if (!text) return;
    root = cJSON_Parse(text);
    free(text);
    if (!root) {
        TD5_LOG_W(LOG_TAG, "track registry: %s failed to parse; ignoring", path);
        return;   /* non-fatal */
    }
    registry_add_tracks(cJSON_GetObjectItemCaseSensitive(root, "tracks"), path);
    cJSON_Delete(root);
}

int td5_track_registry_init(void)
{
    int i;
    s_track_count = 0;
    s_slot_max = TD5_CUSTOM_TRACK_SLOT_BASE;

    /* The BASE manifest is read directly (not through the mod index): every mod's copy
     * is merged below, in load order, instead of the last one hiding the others. */
    registry_add_file(TD5_CUSTOM_TRACK_MANIFEST);

    /* [round F FF] mods: their own levels/custom_tracks.json, then their manifest "tracks". */
    for (i = 0; i < td5_mods_count(); i++) {
        char path[512];
        const char *js;
        if (td5_mods_provider_path(i, "levels/custom_tracks.json", path, sizeof path))
            registry_add_file(path);
        js = td5_mods_tracks_json(i);
        if (js) {
            cJSON *arr = cJSON_Parse(js);
            registry_add_tracks(arr, td5_mods_get(i)->id);
            cJSON_Delete(arr);
        }
    }
    TD5_LOG_I(LOG_TAG, "track registry: %d custom track(s) loaded", s_track_count);
    return 1;
}

void td5_track_registry_shutdown(void)
{
    s_auto_valid = 0;
    memset(s_geo_valid, 0, sizeof(s_geo_valid));
    s_geo_count = 0;
    s_track_count = 0;
    s_slot_max = TD5_CUSTOM_TRACK_SLOT_BASE;
}

int td5_track_registry_count(void) { return s_track_count; }
int td5_track_registry_slot_max(void) { return s_slot_max; }

int td5_track_registry_set_auto(int slot, int level, const char *name,
                                int circuit, int start_span, int finish_span)
{
    TD5_CustomTrack *t = &s_auto;

    if (slot < TD5_CUSTOM_TRACK_SLOT_BASE) {
        TD5_LOG_W(LOG_TAG, "track registry: set_auto rejected slot %d "
                  "(must be >= %d)", slot, TD5_CUSTOM_TRACK_SLOT_BASE);
        return 0;
    }
    /* Dedicated storage: never consumes a manifest row, so a full
     * custom_tracks.json cannot stop the auto track registering. Re-calling
     * overwrites in place, which is what a per-race regenerate needs. */
    s_auto_valid = 1;

    t->slot        = slot;
    t->level       = level;
    t->circuit     = circuit ? 1 : 0;
    t->start_span  = start_span;
    t->finish_span = finish_span;
    t->sky_pitch   = 0.08f;
    t->tga         = -1;
    if (name && name[0]) {
        strncpy(t->name, name, sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = '\0';
    } else {
        snprintf(t->name, sizeof(t->name), "AUTO TRACK STUDIO %d", slot);
    }
    if (slot + 1 > s_slot_max) s_slot_max = slot + 1;

    TD5_LOG_I(LOG_TAG, "track registry: set_auto slot %d -> level %d '%s' "
              "(%s, start=%d finish=%d)", t->slot, t->level, t->name,
              t->circuit ? "circuit" : "p2p", t->start_span, t->finish_span);
    return 1;
}

int td5_track_registry_set_geo(int index, int slot, int level, const char *name,
                               int circuit, int start_span, int finish_span)
{
    TD5_CustomTrack *t;

    if (index < 0 || index >= TD5_GEO_TRACK_MAX) {
        TD5_LOG_W(LOG_TAG, "track registry: set_geo rejected index %d "
                  "(must be 0..%d)", index, TD5_GEO_TRACK_MAX - 1);
        return 0;
    }
    if (slot < TD5_CUSTOM_TRACK_SLOT_BASE) {
        TD5_LOG_W(LOG_TAG, "track registry: set_geo rejected slot %d "
                  "(must be >= %d)", slot, TD5_CUSTOM_TRACK_SLOT_BASE);
        return 0;
    }
    t = &s_geo[index];
    if (!s_geo_valid[index]) { s_geo_valid[index] = 1; s_geo_count++; }

    t->slot        = slot;
    t->level       = level;
    t->circuit     = circuit ? 1 : 0;
    t->start_span  = start_span;
    t->finish_span = finish_span;
    t->sky_pitch   = 0.08f;
    t->tga         = -1;          /* no shipped trak*.tga: the panel plots the route */
    if (name && name[0]) {
        strncpy(t->name, name, sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = '\0';
    } else {
        snprintf(t->name, sizeof(t->name), "GEO TRACK %d", slot);
    }
    if (slot + 1 > s_slot_max) s_slot_max = slot + 1;

    TD5_LOG_I(LOG_TAG, "track registry: set_geo[%d] slot %d -> level %d '%s' "
              "(%s, start=%d finish=%d)", index, t->slot, t->level, t->name,
              t->circuit ? "circuit" : "p2p", t->start_span, t->finish_span);
    return 1;
}

int td5_track_registry_geo_count(void) { return s_geo_count; }

static const TD5_CustomTrack *find_by_slot(int slot)
{
    int i;
    if (s_auto_valid && s_auto.slot == slot) return &s_auto;
    for (i = 0; i < TD5_GEO_TRACK_MAX; i++)
        if (s_geo_valid[i] && s_geo[i].slot == slot) return &s_geo[i];
    for (i = 0; i < s_track_count; i++)
        if (s_tracks[i].slot == slot) return &s_tracks[i];
    return NULL;
}

static const TD5_CustomTrack *find_by_level(int level)
{
    int i;
    if (s_auto_valid && s_auto.level == level) return &s_auto;
    for (i = 0; i < TD5_GEO_TRACK_MAX; i++)
        if (s_geo_valid[i] && s_geo[i].level == level) return &s_geo[i];
    for (i = 0; i < s_track_count; i++)
        if (s_tracks[i].level == level) return &s_tracks[i];
    return NULL;
}

int td5_track_registry_has_slot(int slot)
{
    return find_by_slot(slot) != NULL;
}

/* FNV-1a over the manifest fields that decide WHICH track loads. Fixed
 * byte-at-a-time order, so the value is identical on every build/arch --
 * it goes on the wire. sky_pitch and tga are deliberately excluded: they are
 * cosmetic and would make two visually-identical tracks fail the net check. */
unsigned int td5_track_registry_fingerprint_for_slot(int slot)
{
    const TD5_CustomTrack *t = find_by_slot(slot);
    unsigned int h = 2166136261u;
    int fields[4];
    int i, b;
    const char *p;

    if (!t) return 0u;

    fields[0] = t->level;
    fields[1] = t->circuit;
    fields[2] = t->start_span;
    fields[3] = t->finish_span;
    for (i = 0; i < 4; i++) {
        for (b = 0; b < 4; b++) {
            h ^= (unsigned int)((fields[i] >> (b * 8)) & 0xFF);
            h *= 16777619u;
        }
    }
    for (p = t->name; *p; p++) {
        h ^= (unsigned int)(unsigned char)*p;
        h *= 16777619u;
    }
    /* Never hand back 0 -- callers use 0 as "no fingerprint". */
    return h ? h : 1u;
}

const char *td5_track_registry_name_for_slot(int slot)
{
    const TD5_CustomTrack *t = find_by_slot(slot);
    return t ? t->name : NULL;
}

int td5_track_registry_level_for_slot(int slot)
{
    const TD5_CustomTrack *t = find_by_slot(slot);
    return t ? t->level : -1;
}

int td5_track_registry_tga_for_slot(int slot)
{
    const TD5_CustomTrack *t = find_by_slot(slot);
    return t ? t->tga : -1;
}

int td5_track_registry_has_level(int level_num)
{
    return find_by_level(level_num) != NULL;
}

int td5_track_registry_is_circuit_for_level(int level_num)
{
    const TD5_CustomTrack *t = find_by_level(level_num);
    return t ? t->circuit : -1;
}

int td5_track_registry_start_span_for_level(int level_num)
{
    const TD5_CustomTrack *t = find_by_level(level_num);
    return t ? t->start_span : -1;
}

int td5_track_registry_finish_span_for_level(int level_num)
{
    const TD5_CustomTrack *t = find_by_level(level_num);
    return t ? t->finish_span : -1;
}

float td5_track_registry_sky_pitch_for_level(int level_num)
{
    const TD5_CustomTrack *t = find_by_level(level_num);
    return t ? t->sky_pitch : -1.0f;
}
