/**
 * td5_lua_vendor.c -- (vendored third-party) Lua 5.4.7 compiled as ONE translation unit
 * for the mod scripting layer (td5_script.c). Round F FF.
 *
 * Source: https://www.lua.org/ftp/lua-5.4.7.tar.gz (sha256 9fbf5e28...cfbf1e30), files under
 * deps/lua/ UNMODIFIED. MIT licence: deps/lua/LICENSE and THIRD_PARTY_NOTICES at the repo root.
 *
 * Only the core and the safe libraries are built: base, string, table, math, utf8. NOT built:
 * io, os, package (require), debug, coroutine, linit, the standalone interpreter / compiler.
 *
 * Determinism overrides (the selftest pins the race seed and checks per-tick state hashes, and
 * netplay peers must run scripts identically):
 *   luai_makeseed     constant: string-hash seed no longer from time() + ASLR addresses
 *   l_randomizePivot  constant: table.sort pivot no longer from clock()/time()
 *   point2uint        pointer -> hash uses the offset inside the script's own arena (or the
 *                     exe image for C functions), so pairs() order over table/function keys
 *                     does not depend on where Windows put the heap
 *   lua_pointer2str   tostring(table) prints the same offset, never a raw address
 * math.random / math.randomseed are replaced by td5_script.c (race-seeded generator).
 *
 * Warnings: Lua is not written for this tree's -Wall -Wextra; the classes it trips are silenced
 * for this file only so the structure lint's warning baseline does not move.
 */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wcast-function-type"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Wclobbered"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"

#define LUA_CORE
#define LUA_LIB

#define luai_makeseed(L)    (0x7D5E5EEDu)
#define l_randomizePivot()  (~0u)

#include "deps/lua/lprefix.h"
#include "deps/lua/luaconf.h"
/* Everything private to this TU except the lua_* / luaL_* / luaopen_* API (as Lua's own
 * onelua.c does; luaconf.h sets these unconditionally, so they are replaced after it). */
#undef  LUAI_FUNC
#undef  LUAI_DDEC
#undef  LUAI_DDEF
#define LUAI_FUNC        static
#define LUAI_DDEC(dec)   static dec
#define LUAI_DDEF        static
#include "deps/lua/llimits.h"
#include "td5_script_vm.h"           /* td5_lua_p2u / td5_lua_p2off */

#undef  point2uint
#define point2uint(p)   td5_lua_p2u((const void *)(p))
#undef  lua_pointer2str
#define lua_pointer2str(buff, sz, p)  l_sprintf(buff, sz, "0x%08llx", (unsigned long long)td5_lua_p2off((const void *)(p)))

/* core, in the order of Lua's own onelua.c */
#include "deps/lua/lzio.c"
#include "deps/lua/lctype.c"
#include "deps/lua/lopcodes.c"
#include "deps/lua/lmem.c"
#include "deps/lua/lundump.c"
#include "deps/lua/ldump.c"
#include "deps/lua/lstate.c"
#include "deps/lua/lgc.c"
#include "deps/lua/llex.c"
#include "deps/lua/lcode.c"
#include "deps/lua/lparser.c"
#include "deps/lua/ldebug.c"
#include "deps/lua/lfunc.c"
#include "deps/lua/lobject.c"
#include "deps/lua/ltm.c"
#include "deps/lua/lstring.c"
#include "deps/lua/ltable.c"
#include "deps/lua/ldo.c"
#include "deps/lua/lvm.c"
#include "deps/lua/lapi.c"

/* auxiliary + the safe libraries */
#include "deps/lua/lauxlib.c"
#include "deps/lua/lbaselib.c"
#include "deps/lua/lmathlib.c"
#include "deps/lua/lstrlib.c"
#include "deps/lua/ltablib.c"
#include "deps/lua/lutf8lib.c"
