#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "lauxlib.h"

extern unsigned catalog_opens, preflight_states;
extern void *owned;
extern void release_buffer(void *p);
static FILE *count_open(const char *p, const char *mode) { ++catalog_opens; return fopen(p, mode); }
static lua_State *preflight(void) { ++preflight_states; return luaL_newstate(); }
static void *allocate(size_t size) { assert(!owned); owned = malloc(size); return owned; }
#define malloc allocate
#define free release_buffer
#define fopen count_open
#define luaL_newstate preflight
#include "szapp.c"
