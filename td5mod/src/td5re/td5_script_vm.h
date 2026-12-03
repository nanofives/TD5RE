/**
 * td5_script_vm.h -- the two hooks the vendored Lua TU (td5_lua_vendor.c) calls into the
 * script layer (td5_script.c) for deterministic pointer hashing / printing. Round F FF.
 *
 * Both map an address to a number that does not depend on where Windows put the heap or the
 * exe: an address inside the arena of the script being run becomes its offset in that arena;
 * any other address (a C function of the exe) becomes its offset from the exe image base.
 */
#ifndef TD5_SCRIPT_VM_H
#define TD5_SCRIPT_VM_H

#include <stddef.h>

unsigned int td5_lua_p2u(const void *p);
size_t       td5_lua_p2off(const void *p);

#endif /* TD5_SCRIPT_VM_H */
