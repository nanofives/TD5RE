/**
 * td5_script.c -- MOD SCRIPTING: sandboxed Lua 5.4 per mod, run at sim ticks (PORT-ONLY).
 * See td5_script.h. Round F FF feature 2.
 *
 * SANDBOX (every state):
 *   libraries   base, string, table, math, utf8 only (io, os, package, debug, coroutine are
 *               not even compiled in, td5_lua_vendor.c)
 *   removed     dofile, loadfile, load, collectgarbage, string.dump, math.randomseed;
 *               print -> the game log (rate limited); math.random -> race-seeded xorshift
 *   chunks      text only (binary bytecode is refused at load)
 *   strings     the shared string metatable is locked (getmetatable("") == "locked")
 *   finalizers  setmetatable refuses a metatable with __gc (finalizers run with hooks off)
 *   xpcall      the message handler runs after the protected call returned (hooks back on)
 *   patterns    find / match / gmatch / gsub: subject <= 4096 bytes, <= 2 quantifiers, and the
 *               worst-case backtracking cost is charged to the instruction budget up front
 *   memory      2 MB arena per mod (deterministic allocator); out of arena = Lua memory error
 *   CPU         20 000 VM instructions per script per tick (200 000 for the file's first run),
 *               counted by a count hook every 100 instructions. Past it the hook re-arms at
 *               EVERY instruction so no pcall inside the script can swallow the error; the
 *               script is switched off for the rest of the session with the reason on the
 *               MODS screen (td5_mods_set_script_error) and the race goes on.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deps/lua/lua.h"
#include "deps/lua/lauxlib.h"
#include "deps/lua/lualib.h"

#include "td5_script.h"
#include "td5_script_vm.h"
#include "td5_mods.h"
#include "td5_platform.h"
#include "td5_config.h"
#include "td5re.h"
#include "td5_types.h"
#include "td5_input.h"
#include "td5_race_state.h"
#include "../../../re/include/td5_actor_struct.h"

#define LOG_TAG "script"

#define SC_ARENA_SIZE      (2u * 1024u * 1024u)
#define SC_HOOK_STEP       100
#define SC_TICK_BUDGET     20000
#define SC_LOAD_BUDGET     200000
#define SC_MAX_TIMERS      16
#define SC_MAX_COLL        32
#define SC_MAX_SLOTS       TD5_MAX_RACER_SLOTS
#define SC_LOG_LINES       40          /* print/log lines per script per race */
#define SC_PAT_MAX_SUBJECT 4096
#define SC_PAT_MAX_QUANT   2
#define SC_TICK_EVERY      6           /* on_tick cadence (sim ticks) */

/* ======================================================================== */
/* deterministic arena allocator                                            */
/* ======================================================================== */

/* Blocks carry a 16-byte header (payload size). Small blocks (<= 512 payload) are recycled
 * through 32 exact-size LIFO bins; bigger ones through one address-ordered first-fit list with
 * forward coalescing; fresh space comes from a bump pointer. No address ever depends on the
 * process heap except the arena base, and the VM hashes offsets from that base. */
typedef struct BigFree { size_t size; struct BigFree *next; } BigFree;

typedef struct {
    uint8_t *base;
    size_t   size, bump, in_use, peak;
    void    *bins[33];
    BigFree *big;
} Arena;

#define HDR 16u
static size_t a_round(size_t n) { return (n + 15u) & ~(size_t)15u; }

static void arena_reset(Arena *a)
{
    a->bump = 0;
    a->in_use = 0;
    a->peak = 0;
    memset(a->bins, 0, sizeof a->bins);
    a->big = NULL;
}

static void *arena_alloc(Arena *a, size_t n)
{
    size_t need = a_round(n ? n : 1);
    uint8_t *blk = NULL;
    if (need <= 512) {
        int bin = (int)(need / 16u);
    if (a->bins[bin]) {
            blk = (uint8_t *)a->bins[bin];
            a->bins[bin] = *(void **)blk;
            blk -= HDR;
        }
    } else {
        BigFree **pp = &a->big;
        while (*pp) {
            BigFree *f = *pp;
            if (f->size >= need) {
                size_t rest = f->size - need;
            if (rest >= 64 + HDR) {            /* split: the tail stays free */
                    BigFree *t = (BigFree *)((uint8_t *)f + HDR + need);
                    t->size = rest - HDR;
                    t->next = f->next;
                    *pp = t;
                    f->size = need;
                } else {
                    *pp = f->next;
                    need = f->size;
                }
                blk = (uint8_t *)f;
                break;
            }
            pp = &f->next;
        }
    }
    if (!blk) {
        if (a->bump + HDR + need > a->size) return NULL;
        blk = a->base + a->bump;
        a->bump += HDR + need;
    }
    *(size_t *)blk = need;
    a->in_use += need + HDR;
    if (a->in_use > a->peak) a->peak = a->in_use;
    return blk + HDR;
}

static size_t arena_cap(const void *p) { return *(const size_t *)((const uint8_t *)p - HDR); }

static void arena_free(Arena *a, void *p)
{
    uint8_t *blk = (uint8_t *)p - HDR;
    size_t sz = *(size_t *)blk;
    a->in_use -= sz + HDR;
    if (sz <= 512) {
        int bin = (int)(sz / 16u);
        *(void **)p = a->bins[bin];
        a->bins[bin] = p;
    } else {
        BigFree *f = (BigFree *)blk, **pp = &a->big;
        f->size = sz;
        while (*pp && (uint8_t *)*pp < blk) pp = &(*pp)->next;
        f->next = *pp;
        *pp = f;
        if (f->next && (uint8_t *)f + HDR + f->size == (uint8_t *)f->next) {   /* merge forward */
            f->size += HDR + f->next->size;
            f->next = f->next->next;
        }
    }
}

static void *lua_arena_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    Arena *a = (Arena *)ud;
    void *np;
    (void)osize;
    if (nsize == 0) {
        if (ptr) arena_free(a, ptr);
        return NULL;
    }
    if (!ptr) return arena_alloc(a, nsize);
    if (arena_cap(ptr) >= nsize) return ptr;      /* shrink / fits: keep the block */
    np = arena_alloc(a, nsize);
    if (!np) return NULL;                          /* Lua raises its memory error */
    memcpy(np, ptr, arena_cap(ptr) < nsize ? arena_cap(ptr) : nsize);
    arena_free(a, ptr);
    return np;
}

/* ======================================================================== */
/* pointer hashing for the VM (td5_script_vm.h)                             */
/* ======================================================================== */

static const Arena *s_cur_arena;
static uintptr_t    s_image_base;

size_t td5_lua_p2off(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    if (s_cur_arena && u >= (uintptr_t)s_cur_arena->base && u < (uintptr_t)s_cur_arena->base + s_cur_arena->size)
        return (size_t)(u - (uintptr_t)s_cur_arena->base) + 0x10000000u;
    if (!s_image_base) s_image_base = (uintptr_t)GetModuleHandleA(NULL);
    return (size_t)(u - s_image_base);
}

unsigned int td5_lua_p2u(const void *p)
{
    uint64_t o = (uint64_t)td5_lua_p2off(p);
    return (unsigned int)(o ^ (o >> 32));
}

/* ======================================================================== */
/* per-mod script state                                                     */
/* ======================================================================== */

typedef struct {
    int        mod;                 /* td5_mods index (load order) */
    char       id[TD5_MOD_ID_MAX + 1];
    int        cosmetic;
    lua_State *L;
    Arena      arena;
    int        disabled;            /* session-long */
    int        budget_used, budget_cap, over;
    uint64_t   rng;
    int        timer_id[SC_MAX_TIMERS], timer_at[SC_MAX_TIMERS], ntimers;
    int        log_lines;
} Script;

static Script  s_sc[TD5_MODS_MAX];
static int     s_nsc;
static int     s_live;              /* scripts with a live state this race */
static int     s_layer_on = -1;
static int     s_started;           /* on_race_start fired */
static int     s_tick0;             /* simulation_tick_counter at the first racing tick */
static Script *s_running;           /* the script whose handler is executing */
static unsigned s_mods_gen;         /* td5_mods_generation() the s_sc list was built for */

/* per-race sim snapshot + effects */
static int     s_prev_lap[SC_MAX_SLOTS], s_prev_place[SC_MAX_SLOTS], s_prev_fin[SC_MAX_SLOTS];
static int     s_prev_wall[SC_MAX_SLOTS];
static uint32_t s_prev_bits[SC_MAX_SLOTS];
static int32_t s_drive_q8[SC_MAX_SLOTS], s_grip_q8[SC_MAX_SLOTS], s_aggr[SC_MAX_SLOTS];
static int     s_drive_left[SC_MAX_SLOTS], s_grip_left[SC_MAX_SLOTS];
static struct { int a, b; int32_t impact; } s_coll[SC_MAX_COLL];
static int     s_ncoll;
static char    s_hud[96];
static int     s_hud_left;
#ifndef TD5RE_RELEASE
static char    s_evlog[2048];
static size_t  s_evlog_n;
#endif

static int layer_on(void)
{
    if (s_layer_on < 0) {
        s_layer_on = td5_env_flag_on("TD5RE_SCRIPTS");
        TD5_LOG_I(LOG_TAG, "scripts: layer %s (TD5RE_SCRIPTS)", s_layer_on ? "ON" : "OFF");
    }
    return s_layer_on;
}

static Script *sc_of(lua_State *L) { return *(Script **)lua_getextraspace(L); }

static void sc_disable(Script *s, const char *why)
{
    char msg[160];
    snprintf(msg, sizeof msg, "%s", why ? why : "error");
    s->disabled = 1;
    TD5_LOG_W(LOG_TAG, "scripts: '%s' switched OFF for this session: %s", s->id, msg);
    td5_mods_set_script_error(s->mod, msg);
    if (s->L) {
        s_cur_arena = &s->arena;
        lua_close(s->L);
        s_cur_arena = NULL;
        s->L = NULL;
        s_live--;
    }
}

/* ---- budget hook ------------------------------------------------------- */

static void sc_hook(lua_State *L, lua_Debug *ar)
{
    Script *s = sc_of(L);
    (void)ar;
    s->budget_used += SC_HOOK_STEP;
    if (s->over || s->budget_used > s->budget_cap) {
        s->over = 1;
        /* every instruction from now on raises: a pcall inside the script cannot keep going */
        lua_sethook(L, sc_hook, LUA_MASKCOUNT, 1);
        luaL_error(L, "instruction budget exceeded (%d per tick)", s->budget_cap);
    }
}

/* Charge C-side work (pattern matching) to the same budget, deterministically. */
static void sc_charge(lua_State *L, double cost)
{
    Script *s = sc_of(L);
    if (cost > 2.0e9) cost = 2.0e9;
    s->budget_used += (int)cost;
    if (s->budget_used > s->budget_cap) {
        s->over = 1;
        lua_sethook(L, sc_hook, LUA_MASKCOUNT, 1);
        luaL_error(L, "instruction budget exceeded (%d per tick)", s->budget_cap);
    }
}

/* Calls the function under `nargs` args on the stack. 0 = ok. */
static int sc_call(Script *s, int nargs, int budget)
{
    int rc;
    s->budget_used = 0;
    s->budget_cap = budget;
    s->over = 0;
    s_running = s;
    s_cur_arena = &s->arena;
    lua_sethook(s->L, sc_hook, LUA_MASKCOUNT, SC_HOOK_STEP);
    rc = lua_pcall(s->L, nargs, 0, 0);
    s_cur_arena = NULL;
    s_running = NULL;
    if (rc != LUA_OK || s->over) {
        char why[160];
        const char *m = (rc != LUA_OK) ? lua_tostring(s->L, -1) : NULL;
        snprintf(why, sizeof why, "%s", s->over ? "instruction budget exceeded" :
                 (rc == LUA_ERRMEM ? "out of memory (2 MB)" : (m ? m : "error")));
        sc_disable(s, why);
        return 1;
    }
    return 0;
}

/* ---- sandboxed library pieces ----------------------------------------- */

static int l_print(lua_State *L)
{
    Script *s = sc_of(L);
    int n = lua_gettop(L), i;
    char line[200];
    size_t u = 0;
    line[0] = '\0';
    for (i = 1; i <= n && u < sizeof line - 1; i++) {
        const char *t = luaL_tolstring(L, i, NULL);
        u += (size_t)snprintf(line + u, sizeof line - u, "%s%s", i > 1 ? " " : "", t);
        lua_pop(L, 1);
    }
    if (s->log_lines++ < SC_LOG_LINES)
        TD5_LOG_I(LOG_TAG, "[%s] %s", s->id, line);
    return 0;
}

static uint64_t sc_rng_next(Script *s)
{
    uint64_t x = s->rng;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    s->rng = x;
    return x;
}

/* math.random([m [, n]]) with Lua's argument rules, from the race-seeded generator. */
static int l_random(lua_State *L)
{
    Script *s = sc_of(L);
    uint64_t r = sc_rng_next(s);
    lua_Integer lo, hi;
    switch (lua_gettop(L)) {
    case 0:
        lua_pushnumber(L, (lua_Number)(r >> 11) * (1.0 / 9007199254740992.0));
        return 1;
    case 1: lo = 1; hi = luaL_checkinteger(L, 1); break;
    case 2: lo = luaL_checkinteger(L, 1); hi = luaL_checkinteger(L, 2); break;
    default: return luaL_error(L, "wrong number of arguments");
    }
    luaL_argcheck(L, lo <= hi, lua_gettop(L), "interval is empty");
    lua_pushinteger(L, lo + (lua_Integer)(r % ((uint64_t)(hi - lo) + 1u)));
    return 1;
}

/* Count unescaped repetition operators in a Lua pattern (outside [] sets it over-counts,
 * which only makes the guard stricter). */
static int pat_quantifiers(const char *p, size_t n)
{
    int q = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        if (p[i] == '%') { i++; continue; }
        if (p[i] == '*' || p[i] == '+' || p[i] == '-' || p[i] == '?') q++;
    }
    return q;
}

/* Upvalue 1 = the original string function. Arg 1 subject, arg 2 pattern. */
static int l_pattern_guard(lua_State *L)
{
    size_t sl = 0, pl = 0;
    const char *pat;
    int q;
    double cost;
    luaL_checklstring(L, 1, &sl);
    pat = luaL_checklstring(L, 2, &pl);
    if (sl > SC_PAT_MAX_SUBJECT)
        return luaL_error(L, "pattern subject longer than %d bytes (sandbox)", SC_PAT_MAX_SUBJECT);
    q = (lua_toboolean(L, 4) && lua_type(L, 4) == LUA_TBOOLEAN) ? 0 : pat_quantifiers(pat, pl);
    if (q > SC_PAT_MAX_QUANT)
        return luaL_error(L, "pattern with more than %d repetitions (sandbox)", SC_PAT_MAX_QUANT);
    cost = (double)(sl + 1);                 /* worst backtracking: len^(q+1) steps */
    for (int k = 0; k < q; k++) cost *= (double)(sl + 1);
    sc_charge(L, cost / 64.0 + 4.0);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

/* setmetatable(t, mt) refusing a __gc field: Lua runs finalizers with hooks OFF (lgc.c GCTM sets
 * allowhook = 0), so an endless __gc would escape the instruction budget. Lua only marks an
 * object for finalization when its metatable HAS __gc at setmetatable time, so checking here is
 * enough (adding __gc to the metatable later never marks it). Upvalue 1 = the original. */
static int l_setmetatable_guard(lua_State *L)
{
    if (lua_type(L, 2) == LUA_TTABLE) {
        int has;
        lua_pushliteral(L, "__gc");
        has = (lua_rawget(L, 2) != LUA_TNIL);
        lua_pop(L, 1);
        if (has) return luaL_error(L, "__gc metamethods are not allowed (sandbox)");
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

/* xpcall(f, msgh, ...) run as pcall(f, ...) and, on error, msgh(err) AFTER the protected call
 * returned. Lua calls a message handler while the error is still being raised, and when the
 * error came from the budget hook the hooks are still off at that point (ldo.c luaD_hook leaves
 * allowhook = 0 across the longjmp): an endless handler would escape the budget. Here the
 * handler runs with hooks back on. Difference from stock xpcall: no traceback of the error
 * site inside the handler (no debug library in the sandbox anyway). */
static int l_xpcall_guard(lua_State *L)
{
    int n = lua_gettop(L), status;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushvalue(L, 1);                          /* f */
    for (int i = 3; i <= n; i++) lua_pushvalue(L, i);
    status = lua_pcall(L, n - 2, LUA_MULTRET, 0);
    if (status == LUA_OK) {
        lua_pushboolean(L, 1);
        lua_insert(L, n + 1);
        return lua_gettop(L) - n;
    }
    lua_pushvalue(L, 2);                          /* msgh(err) */
    lua_insert(L, -2);
    lua_call(L, 1, 1);
    lua_pushboolean(L, 0);
    lua_insert(L, -2);
    return 2;
}

static void wrap_pattern(lua_State *L, const char *name)
{
    lua_getfield(L, -1, name);                    /* string.<name> */
    lua_pushcclosure(L, l_pattern_guard, 1);
    lua_setfield(L, -2, name);
}

/* ---- the game API ------------------------------------------------------ */

static int racers(void) { return td5_game_get_racer_count(); }

static int check_slot(lua_State *L, int arg)
{
    lua_Integer s = luaL_checkinteger(L, arg);
    luaL_argcheck(L, s >= 0 && s < racers() && s < SC_MAX_SLOTS, arg, "no such car slot");
    return (int)s;
}

static void need_race_scope(lua_State *L, const char *fn)
{
    if (sc_of(L)->cosmetic)
        luaL_error(L, "%s() changes the race; this mod is script_scope \"cosmetic\"", fn);
}

static int car_place(int slot)
{
    TD5_Actor *a = td5_game_get_actor(slot);
    return a ? (int)a->race_position + 1 : 0;
}

static int car_kmh(int slot)
{
    TD5_Actor *a = td5_game_get_actor(slot);
    int64_t vx, vz;
    uint64_t sq, r = 0, bit = 1ull << 62;
    if (!a) return 0;
    vx = a->linear_velocity_x;
    vz = a->linear_velocity_z;
    sq = (uint64_t)(vx * vx + vz * vz);
    while (bit > sq) bit >>= 2;                   /* integer sqrt: deterministic */
    while (bit) {
        if (sq >= r + bit) { sq -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
        bit >>= 2;
    }
    return (int)((((int64_t)r >> 8) * 256 + 389) / 778);   /* the HUD's KPH constants */
}

static int l_tick(lua_State *L)     { lua_pushinteger(L, g_td5.simulation_tick_counter - s_tick0); return 1; }
static int l_laps(lua_State *L)     { lua_pushinteger(L, g_td5.track_type == TD5_TRACK_CIRCUIT ? g_td5.circuit_lap_count : 0); return 1; }
static int l_track(lua_State *L)    { lua_pushinteger(L, g_td5.track_index); return 1; }
static int l_reverse(lua_State *L)  { lua_pushboolean(L, g_td5.reverse_direction != 0); return 1; }
static int l_gametype(lua_State *L) { lua_pushinteger(L, (lua_Integer)g_td5.game_type); return 1; }
static int l_racers(lua_State *L)   { lua_pushinteger(L, racers()); return 1; }
static int l_player(lua_State *L)   { lua_pushinteger(L, td5_game_get_player_slot((int)luaL_optinteger(L, 1, 0))); return 1; }
static int l_place(lua_State *L)    { lua_pushinteger(L, car_place(check_slot(L, 1))); return 1; }
static int l_lap(lua_State *L)      { lua_pushinteger(L, td5_game_get_player_lap(check_slot(L, 1)) + 1); return 1; }
static int l_speed(lua_State *L)    { lua_pushinteger(L, car_kmh(check_slot(L, 1))); return 1; }
static int l_span(lua_State *L)     { lua_pushinteger(L, td5_game_get_slot_span(check_slot(L, 1))); return 1; }
static int l_is_player(lua_State *L){ lua_pushboolean(L, td5_game_get_slot_state(check_slot(L, 1)) == 1); return 1; }
static int l_is_ai(lua_State *L)    { lua_pushboolean(L, td5_game_get_slot_state(check_slot(L, 1)) == 0); return 1; }
static int l_car(lua_State *L)      { lua_pushinteger(L, td5_game_get_slot_car_index(check_slot(L, 1))); return 1; }
static int l_finished(lua_State *L) { lua_pushboolean(L, td5_game_slot_is_finished(check_slot(L, 1))); return 1; }

static int l_boost(lua_State *L)
{
    int slot = check_slot(L, 1);
    lua_Integer pct = luaL_checkinteger(L, 2), ticks = luaL_checkinteger(L, 3);
    need_race_scope(L, "boost");
    if (pct < 50) pct = 50;
    if (pct > 150) pct = 150;
    if (ticks < 0) ticks = 0;
    if (ticks > 300) ticks = 300;
    s_drive_q8[slot] = (int32_t)(pct * 256 / 100);
    s_drive_left[slot] = (int)ticks;
    TD5_LOG_I(LOG_TAG, "[%s] boost slot %d %d%% for %d ticks", sc_of(L)->id, slot, (int)pct, (int)ticks);
    return 0;
}

static int l_grip(lua_State *L)
{
    int slot = check_slot(L, 1);
    lua_Integer pct = luaL_checkinteger(L, 2), ticks = luaL_checkinteger(L, 3);
    need_race_scope(L, "grip");
    if (pct < 50) pct = 50;
    if (pct > 150) pct = 150;
    if (ticks < 0) ticks = 0;
    if (ticks > 300) ticks = 300;
    s_grip_q8[slot] = (int32_t)(pct * 256 / 100);
    s_grip_left[slot] = (int)ticks;
    TD5_LOG_I(LOG_TAG, "[%s] grip slot %d %d%% for %d ticks", sc_of(L)->id, slot, (int)pct, (int)ticks);
    return 0;
}

static int l_ai_aggression(lua_State *L)
{
    int slot = check_slot(L, 1);
    lua_Integer lv = luaL_checkinteger(L, 2);
    need_race_scope(L, "ai_aggression");
    if (lv < -2) lv = -2;
    if (lv > 2) lv = 2;
    s_aggr[slot] = (int32_t)lv;
    TD5_LOG_I(LOG_TAG, "[%s] ai_aggression slot %d = %d", sc_of(L)->id, slot, (int)lv);
    return 0;
}

static int l_add_time(lua_State *L)
{
    int slot = check_slot(L, 1);
    lua_Integer ms = luaL_checkinteger(L, 2);
    need_race_scope(L, "add_time");
    if (ms < -30000) ms = -30000;
    if (ms > 30000) ms = 30000;
    td5_game_script_add_time(slot, (int)(ms * 30 / 1000));
    TD5_LOG_I(LOG_TAG, "[%s] add_time slot %d %d ms", sc_of(L)->id, slot, (int)ms);
    return 0;
}

static int l_end_race(lua_State *L)
{
    need_race_scope(L, "end_race");
    TD5_LOG_I(LOG_TAG, "[%s] end_race()", sc_of(L)->id);
    td5_game_script_end_race();
    return 0;
}

static int l_timer(lua_State *L)
{
    Script *s = sc_of(L);
    lua_Integer id = luaL_checkinteger(L, 1), ticks = luaL_checkinteger(L, 2);
    int i;
    if (ticks < 1) ticks = 1;
    if (ticks > 30 * 60 * 30) ticks = 30 * 60 * 30;
    for (i = 0; i < s->ntimers; i++) if (s->timer_id[i] == (int)id) break;
    if (i == s->ntimers) {
        if (s->ntimers >= SC_MAX_TIMERS) return luaL_error(L, "more than %d timers", SC_MAX_TIMERS);
        s->ntimers++;
    }
    s->timer_id[i] = (int)id;
    s->timer_at[i] = g_td5.simulation_tick_counter + (int)ticks;
    return 0;
}

static int l_hud_text(lua_State *L)
{
    size_t n = 0;
    const char *t = luaL_checklstring(L, 1, &n);
    lua_Integer ticks = luaL_optinteger(L, 2, 90);
    if (ticks < 1) ticks = 1;
    if (ticks > 600) ticks = 600;
    snprintf(s_hud, sizeof s_hud, "%s", t);
    s_hud_left = (int)ticks;
    return 0;
}

static const luaL_Reg k_api[] = {
    { "tick", l_tick }, { "laps", l_laps }, { "track", l_track }, { "reverse", l_reverse },
    { "game_type", l_gametype }, { "racers", l_racers }, { "player", l_player },
    { "place", l_place }, { "lap", l_lap }, { "speed", l_speed }, { "span", l_span },
    { "is_player", l_is_player }, { "is_ai", l_is_ai }, { "car", l_car }, { "finished", l_finished },
    { "boost", l_boost }, { "grip", l_grip }, { "ai_aggression", l_ai_aggression },
    { "add_time", l_add_time }, { "end_race", l_end_race }, { "timer", l_timer },
    { "hud_text", l_hud_text }, { "log", l_print }, { "print", l_print },
    { NULL, NULL }
};

/* ---- state construction ------------------------------------------------ */

static void open_lib(lua_State *L, const char *name, lua_CFunction fn)
{
    luaL_requiref(L, name, fn, 1);
    lua_pop(L, 1);
}

static void nil_global(lua_State *L, const char *name)
{
    lua_pushnil(L);
    lua_setglobal(L, name);
}

/* Runs inside a pcall (lua_cpcall-style) so a memory error while building is caught. */
static int sc_build(lua_State *L)
{
    open_lib(L, LUA_GNAME, luaopen_base);
    open_lib(L, LUA_STRLIBNAME, luaopen_string);
    open_lib(L, LUA_TABLIBNAME, luaopen_table);
    open_lib(L, LUA_MATHLIBNAME, luaopen_math);
    open_lib(L, LUA_UTF8LIBNAME, luaopen_utf8);

    nil_global(L, "dofile");
    nil_global(L, "loadfile");
    nil_global(L, "load");
    nil_global(L, "collectgarbage");
    lua_getglobal(L, "setmetatable");
    lua_pushcclosure(L, l_setmetatable_guard, 1);
    lua_setglobal(L, "setmetatable");
    lua_pushcfunction(L, l_xpcall_guard);
    lua_setglobal(L, "xpcall");

    lua_getglobal(L, "string");
    lua_pushnil(L);
    lua_setfield(L, -2, "dump");
    wrap_pattern(L, "find");
    wrap_pattern(L, "match");
    wrap_pattern(L, "gmatch");
    wrap_pattern(L, "gsub");
    lua_pop(L, 1);

    lua_getglobal(L, "math");
    lua_pushcfunction(L, l_random);
    lua_setfield(L, -2, "random");
    lua_pushnil(L);
    lua_setfield(L, -2, "randomseed");
    lua_pop(L, 1);

    lua_pushliteral(L, "");                       /* lock the shared string metatable */
    if (lua_getmetatable(L, -1)) {
        lua_pushliteral(L, "locked");
        lua_setfield(L, -2, "__metatable");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    lua_pushglobaltable(L);
    luaL_setfuncs(L, k_api, 0);
    lua_pop(L, 1);
    return 0;
}

static int sc_open(Script *s, const char *src, int len, uint32_t seed)
{
    int rc;
    char chunk[TD5_MOD_ID_MAX + 4];
    if (!s->arena.base) {
        s->arena.base = (uint8_t *)VirtualAlloc(NULL, SC_ARENA_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        s->arena.size = SC_ARENA_SIZE;
        if (!s->arena.base) { sc_disable(s, "no memory for the script arena"); return 1; }
    }
    arena_reset(&s->arena);
    s_cur_arena = &s->arena;
    s->L = lua_newstate(lua_arena_alloc, &s->arena);
    s_cur_arena = NULL;
    if (!s->L) { sc_disable(s, "could not create the Lua state"); return 1; }
    s_live++;
    *(Script **)lua_getextraspace(s->L) = s;
    s->rng = ((uint64_t)seed << 32) ^ (0x9E3779B97F4A7C15ull * (uint64_t)(s->mod + 1));
    if (!s->rng) s->rng = 1;
    s->ntimers = 0;
    s->log_lines = 0;

    lua_pushcfunction(s->L, sc_build);
    if (sc_call(s, 0, SC_LOAD_BUDGET)) return 1;

    snprintf(chunk, sizeof chunk, "=%s", s->id);
    s_cur_arena = &s->arena;
    rc = luaL_loadbufferx(s->L, src, (size_t)len, chunk, "t");   /* text only: no bytecode */
    s_cur_arena = NULL;
    if (rc != LUA_OK) {
        char why[160];
        snprintf(why, sizeof why, "%s", lua_tostring(s->L, -1) ? lua_tostring(s->L, -1) : "load error");
        sc_disable(s, why);
        return 1;
    }
    return sc_call(s, 0, SC_LOAD_BUDGET);         /* run the file once (defines on_* functions) */
}

/* ======================================================================== */
/* race lifecycle                                                           */
/* ======================================================================== */

int td5_script_active(void) { return s_live > 0; }

static void reset_race_state(void)
{
    int i;
    for (i = 0; i < SC_MAX_SLOTS; i++) {
        s_drive_q8[i] = s_grip_q8[i] = 0x100;
        s_drive_left[i] = s_grip_left[i] = 0;
        s_aggr[i] = 0;
        s_prev_lap[i] = s_prev_place[i] = s_prev_fin[i] = s_prev_wall[i] = 0;
        s_prev_bits[i] = 0;
    }
    s_ncoll = 0;
    s_hud[0] = '\0';
    s_hud_left = 0;
    s_started = 0;
    s_tick0 = 0;
}

void td5_script_race_end(void)
{
    int i;
    for (i = 0; i < s_nsc; i++) {
        Script *s = &s_sc[i];
        if (s->L) {
            s_cur_arena = &s->arena;
            lua_close(s->L);
            s_cur_arena = NULL;
            s->L = NULL;
        }
    }
    s_live = 0;
    reset_race_state();
}

void td5_script_race_begin(void)
{
    int i;
    uint32_t seed;
    td5_script_race_end();
    if (!layer_on() || td5_game_is_replay_active()) return;
    seed = td5_game_script_race_seed();
#ifndef TD5RE_RELEASE
    s_evlog[0] = '\0';
    s_evlog_n = 0;
#endif
    /* the scripted mods are fixed until the mods are scanned again (boot, or a selftest row's
     * fixture): a new scan forgets the per-mod entries, their disabled flags included */
    if (s_mods_gen != td5_mods_generation()) {
        for (i = 0; i < s_nsc; i++)
            if (s_sc[i].arena.base) VirtualFree(s_sc[i].arena.base, 0, MEM_RELEASE);
        s_nsc = 0;
        s_mods_gen = td5_mods_generation();
    }
    for (i = 0; i < td5_mods_count(); i++) {
        int len = 0, k, found = -1;
        const char *src = td5_mods_script_source(i, &len);
        if (!src) continue;
        for (k = 0; k < s_nsc; k++) if (s_sc[k].mod == i) { found = k; break; }
        if (found < 0) {
            if (s_nsc >= TD5_MODS_MAX) break;
            found = s_nsc++;
            memset(&s_sc[found], 0, sizeof s_sc[found]);
            s_sc[found].mod = i;
            snprintf(s_sc[found].id, sizeof s_sc[found].id, "%s", td5_mods_get(i)->id);
            s_sc[found].cosmetic = td5_mods_get(i)->script_cosmetic;
        }
        if (s_sc[found].disabled) continue;
        if (sc_open(&s_sc[found], src, len, seed) == 0)
            TD5_LOG_I(LOG_TAG, "scripts: '%s' loaded (%s, %u bytes of arena)", s_sc[found].id,
                      s_sc[found].cosmetic ? "cosmetic" : "race", (unsigned)s_sc[found].arena.in_use);
    }
    if (s_live)
        TD5_LOG_I(LOG_TAG, "scripts: %d live this race (seed 0x%08X)", s_live, seed);
}

/* ======================================================================== */
/* events                                                                   */
/* ======================================================================== */

#ifndef TD5RE_RELEASE
static void evlog(const char *fmt, int a, int b, int c)
{
    if (s_evlog_n < sizeof s_evlog - 48) {
        int w = snprintf(s_evlog + s_evlog_n, sizeof s_evlog - s_evlog_n, fmt, a, b, c);
    if (w > 0) s_evlog_n += (size_t)w;
    }
}
#else
#define evlog(f, a, b, c) ((void)0)
#endif

/* Call global `fn` with up to 3 integer args in every live script (load order). */
static void fire(const char *fn, int nargs, int a, int b, int c)
{
    int i;
    for (i = 0; i < s_nsc; i++) {
        Script *s = &s_sc[i];
        if (!s->L) continue;
        if (lua_getglobal(s->L, fn) != LUA_TFUNCTION) { lua_pop(s->L, 1); continue; }
        if (nargs > 0) lua_pushinteger(s->L, a);
        if (nargs > 1) lua_pushinteger(s->L, b);
        if (nargs > 2) lua_pushinteger(s->L, c);
        sc_call(s, nargs, SC_TICK_BUDGET);
    }
}

static void fire_input(int slot, const char *action, int pressed)
{
    int i;
    for (i = 0; i < s_nsc; i++) {
        Script *s = &s_sc[i];
        if (!s->L) continue;
        if (lua_getglobal(s->L, "on_input") != LUA_TFUNCTION) { lua_pop(s->L, 1); continue; }
        lua_pushinteger(s->L, slot);
        lua_pushstring(s->L, action);
        lua_pushboolean(s->L, pressed);
        sc_call(s, 3, SC_TICK_BUDGET);
    }
}

static const struct { uint32_t bit; const char *name; } k_actions[] = {
    { TD5_INPUT_HORN,      "horn" },
    { TD5_INPUT_HANDBRAKE, "handbrake" },
    { TD5_INPUT_GEAR_UP,   "gear_up" },
    { TD5_INPUT_GEAR_DOWN, "gear_down" },
};

void td5_script_note_collision(int a, int b, int32_t impact)
{
    if (!s_live || s_ncoll >= SC_MAX_COLL) return;
    if (a < 0 || a >= SC_MAX_SLOTS) { int t = a; a = b; b = t; }   /* report a racer first */
    if (a < 0 || a >= SC_MAX_SLOTS) return;                          /* traffic vs traffic */
    s_coll[s_ncoll].a = a;
    s_coll[s_ncoll].b = b;
    s_coll[s_ncoll].impact = impact;
    s_ncoll++;
}

void td5_script_tick(void)
{
    int n, slot, i, k;
    int circuit = (g_td5.track_type == TD5_TRACK_CIRCUIT);
    if (!s_live) { s_ncoll = 0; return; }
    n = racers();
    if (n > SC_MAX_SLOTS) n = SC_MAX_SLOTS;
    if (!s_started) {
        s_started = 1;
        s_tick0 = g_td5.simulation_tick_counter;
        for (slot = 0; slot < n; slot++) {
            TD5_Actor *a = td5_game_get_actor(slot);
            s_prev_lap[slot]   = td5_game_get_player_lap(slot);
            s_prev_place[slot] = car_place(slot);
            s_prev_fin[slot]   = td5_game_slot_is_finished(slot);
            s_prev_wall[slot]  = a ? a->track_contact_flag : 0;
            s_prev_bits[slot]  = td5_input_get_control_bits(slot);
        }
        evlog("race_start;", 0, 0, 0);
        fire("on_race_start", 0, 0, 0, 0);
    }

    for (slot = 0; slot < n && s_live; slot++) {
        TD5_Actor *a = td5_game_get_actor(slot);
        int lapc = td5_game_get_player_lap(slot);
        int place = car_place(slot);
        int fin = td5_game_slot_is_finished(slot);
        int wall = a ? a->track_contact_flag : 0;
        if (lapc > s_prev_lap[slot]) {
            if (circuit) {
                if (lapc < g_td5.circuit_lap_count) {
                    evlog("lap:%d,%d;", slot, lapc + 1, 0);
                    fire("on_lap", 2, slot, lapc + 1, 0);
                }
            } else {
                evlog("checkpoint:%d,%d;", slot, lapc, 0);
                fire("on_checkpoint", 2, slot, lapc, 0);
            }
        }
        if (place != s_prev_place[slot] && s_prev_place[slot] > 0) {
            evlog("position:%d,%d,%d;", slot, s_prev_place[slot], place);
            fire("on_position", 3, slot, s_prev_place[slot], place);
        }
        if (fin && !s_prev_fin[slot]) {
            int fp = td5_game_slot_finish_place(slot);
            evlog("finish:%d,%d;", slot, fp, 0);
            fire("on_finish", 3, slot, fp, g_td5.simulation_tick_counter - s_tick0);
        }
        if (wall && !s_prev_wall[slot]) {
            evlog("collision:%d,-1,%d;", slot, car_kmh(slot), 0);
            fire("on_collision", 3, slot, -1, car_kmh(slot));
        }
        if (td5_game_get_slot_state(slot) == 1) {            /* humans: action edges */
            uint32_t bits = td5_input_get_control_bits(slot);
            for (k = 0; k < (int)(sizeof k_actions / sizeof k_actions[0]); k++) {
                uint32_t m = k_actions[k].bit;
                if ((bits & m) != (s_prev_bits[slot] & m)) {
                    evlog("input:%d,%d,%d;", slot, k, (bits & m) != 0);
                    fire_input(slot, k_actions[k].name, (bits & m) != 0);
                }
            }
            s_prev_bits[slot] = bits;
        }
        s_prev_lap[slot] = lapc;
        s_prev_place[slot] = place;
        s_prev_fin[slot] = fin;
        s_prev_wall[slot] = wall;
    }

    for (i = 0; i < s_ncoll && s_live; i++) {
        evlog("collision:%d,%d,%d;", s_coll[i].a, s_coll[i].b, (int)s_coll[i].impact);
        fire("on_collision", 3, s_coll[i].a, s_coll[i].b, (int)s_coll[i].impact);
    }
    s_ncoll = 0;

    for (i = 0; i < s_nsc; i++) {                            /* timers, per script */
        Script *s = &s_sc[i];
        int t = 0;
        while (s->L && t < s->ntimers) {
            if (g_td5.simulation_tick_counter >= s->timer_at[t]) {
                int id = s->timer_id[t];
                s->timer_id[t] = s->timer_id[s->ntimers - 1];
                s->timer_at[t] = s->timer_at[s->ntimers - 1];
                s->ntimers--;
                evlog("timer:%d;", id, 0, 0);
                if (lua_getglobal(s->L, "on_timer") == LUA_TFUNCTION) {
                    lua_pushinteger(s->L, id);
                    sc_call(s, 1, SC_TICK_BUDGET);
                } else {
                    lua_pop(s->L, 1);
                }
            } else {
                t++;
            }
        }
    }

    if (((g_td5.simulation_tick_counter - s_tick0) % SC_TICK_EVERY) == 0)
        fire("on_tick", 1, g_td5.simulation_tick_counter - s_tick0, 0, 0);

    for (slot = 0; slot < SC_MAX_SLOTS; slot++) {             /* effect timers */
        if (s_drive_left[slot] > 0 && --s_drive_left[slot] == 0) s_drive_q8[slot] = 0x100;
        if (s_grip_left[slot] > 0 && --s_grip_left[slot] == 0) s_grip_q8[slot] = 0x100;
    }
    if (s_hud_left > 0 && --s_hud_left == 0) s_hud[0] = '\0';
}

/* ======================================================================== */
/* effects read by the sim                                                  */
/* ======================================================================== */

int32_t td5_script_drive_q8(int slot)
{
    return (slot >= 0 && slot < SC_MAX_SLOTS && s_drive_left[slot] > 0) ? s_drive_q8[slot] : 0x100;
}

int32_t td5_script_grip_q8(int slot)
{
    return (slot >= 0 && slot < SC_MAX_SLOTS && s_grip_left[slot] > 0) ? s_grip_q8[slot] : 0x100;
}

int32_t td5_script_ai_bias_delta(int slot)
{
    return (slot >= 0 && slot < SC_MAX_SLOTS && s_live) ? s_aggr[slot] * 16 : 0;   /* 1 level = 6.25 % */
}

const char *td5_script_hud_text(void)
{
    return (s_hud_left > 0 && s_hud[0]) ? s_hud : NULL;
}

/* ======================================================================== */
/* DEV hooks                                                                */
/* ======================================================================== */
#ifndef TD5RE_RELEASE
const char *td5_script_dev_event_log(void) { return s_evlog; }

int td5_script_dev_run(const char *id, const char *src, char *out, int out_n)
{
    static Script s;
    int rc, stopped;
    if (s.L) { s_cur_arena = &s.arena; lua_close(s.L); s_cur_arena = NULL; s.L = NULL; }
    {
        uint8_t *keep = s.arena.base;
        memset(&s, 0, sizeof s);
        s.arena.base = keep;
        s.arena.size = SC_ARENA_SIZE;
    }
    s.mod = -1;
    snprintf(s.id, sizeof s.id, "%s", id);
    if (!s.arena.base) {
        s.arena.base = (uint8_t *)VirtualAlloc(NULL, SC_ARENA_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!s.arena.base) { snprintf(out, (size_t)out_n, "no arena"); return 1; }
    }
    arena_reset(&s.arena);
    s_cur_arena = &s.arena;
    s.L = lua_newstate(lua_arena_alloc, &s.arena);
    s_cur_arena = NULL;
    if (!s.L) { snprintf(out, (size_t)out_n, "no state"); return 1; }
    *(Script **)lua_getextraspace(s.L) = &s;
    s.rng = 0x1234567ull;
    lua_pushcfunction(s.L, sc_build);
    s.budget_used = 0; s.budget_cap = SC_LOAD_BUDGET; s.over = 0;
    s_cur_arena = &s.arena;
    lua_sethook(s.L, sc_hook, LUA_MASKCOUNT, SC_HOOK_STEP);
    rc = lua_pcall(s.L, 0, 0, 0);
    if (rc == LUA_OK) rc = luaL_loadbufferx(s.L, src, strlen(src), "=dev", "t");
    if (rc == LUA_OK) {
        s.budget_used = 0; s.budget_cap = SC_TICK_BUDGET; s.over = 0;
        lua_sethook(s.L, sc_hook, LUA_MASKCOUNT, SC_HOOK_STEP);
        /* DEV plant for the sandbox row's wall-clock watchdog: TD5RE_SCRIPT_DEV_NOHOOK=1 runs the
         * case named "loop" with NO budget hook, i.e. a sandbox regression, which must end the
         * launch with exit 3 and log/selftest_watchdog.txt instead of hanging. */
        if (td5_env_int("TD5RE_SCRIPT_DEV_NOHOOK", 0, 0, 1) && strcmp(id, "loop") == 0)
            lua_sethook(s.L, NULL, 0, 0);
        rc = lua_pcall(s.L, 0, 1, 0);
    }
    stopped = !(rc == LUA_OK && !s.over);
    if (!stopped) {
        const char *r = luaL_tolstring(s.L, -1, NULL);
        snprintf(out, (size_t)out_n, "%s", r ? r : "");
    } else {
        const char *m = lua_tostring(s.L, -1);
        snprintf(out, (size_t)out_n, "%s", s.over ? "instruction budget exceeded" :
                 (rc == LUA_ERRMEM ? "out of memory" : (m ? m : "error")));
    }
    lua_close(s.L);
    s_cur_arena = NULL;
    s.L = NULL;
    TD5_LOG_I(LOG_TAG, "scripts: dev run '%s' -> %s: %s", id, stopped ? "stopped" : "ok", out);
    return stopped;   /* decided BEFORE lua_close: a __gc finalizer may still trip the budget there */
}
#endif
