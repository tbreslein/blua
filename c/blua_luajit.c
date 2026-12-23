/*
 * Blua reference shim for LuaJIT 2.1 (GC64 + CHECKHOOK).
 *
 * This file is the only place that calls the Lua C API. Blood sees opaque
 * handles, (ptr,len) slices and plain status codes. The shim keeps all Lua
 * allocation and error-prone operations behind lua_pcall boundaries, tracks a
 * hard allocator cap and arms a count-hook deadline that survives JIT traces
 * when LuaJIT is built with LUAJIT_ENABLE_CHECKHOOK.
 *
 * Status codes are mirrored in blua.blood. Keep them in sync:
 *   0 ok, 1 syntax, 2 runtime, 3 memory, 4 deadline, 5 handler, 6 invalid.
 */
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#define BLUA_OK 0
#define BLUA_ERR_SYNTAX 1
#define BLUA_ERR_RUNTIME 2
#define BLUA_ERR_MEMORY 3
#define BLUA_ERR_DEADLINE 4
#define BLUA_ERR_HANDLER 5
#define BLUA_ERR_INVALID 6

#define BLUA_NAME_MAX 128u
#define BLUA_GC64_POINTER_LIMIT ((uint64_t)1u << 47)

typedef int (*BluaBloodFn)(void *L);

typedef struct BluaState {
    lua_State *L;

    /* Capped allocator accounting. has_cap separates Unlimited from a 0-byte cap. */
    size_t used;
    size_t cap;
    int has_cap;
    size_t peak;
    uint64_t oom_count;

    /* Count-hook deadline, milliseconds since CLOCK_MONOTONIC. */
    int64_t deadline_ns;
    int interrupted;
    uint64_t hook_calls;

    /* Last protected-call error, copied out of Lua before its stack unwinds. */
    uint8_t *err;
    size_t err_len;
    size_t err_cap;

    /* Registry reference for the full-userdata handle metatable. */
    int handle_mt_ref;

    /* Protected-helper scratch. Helpers run synchronously inside pcall. */
    const uint8_t *op_bytes;
    size_t op_len;
    uint64_t op_u64;
    double op_num;
    int op_i32;
    int op_status;
    char op_name[BLUA_NAME_MAX];
    BluaBloodFn op_fn;

    /* Blood callback staging. Populated without calling into Lua. */
    int stage_kind; /* 0 none, 1 number, 2 bool, 3 bytes, 4 error, 5 nil */
    double stage_num;
    int stage_bool;
    uint64_t stage_u64;
    uint8_t *stage_bytes;
    size_t stage_len;
} BluaState;

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static BluaState *state_of(lua_State *L) {
    void *ud = NULL;
    (void)lua_getallocf(L, &ud);
    return (BluaState *)ud;
}

static void clear_error(BluaState *s) {
    s->err_len = 0;
}

static void set_error(BluaState *s, const char *msg, size_t len) {
    if (len > s->err_cap) {
        size_t cap = len;
        if (cap < 64) cap = 64;
        uint8_t *next = (uint8_t *)realloc(s->err, cap);
        if (next == NULL) {
            s->err_len = 0;
            return;
        }
        s->err = next;
        s->err_cap = cap;
    }
    if (len > 0) memcpy(s->err, msg, len);
    s->err_len = len;
}

static void capture_error_top(BluaState *s) {
    lua_State *L = s->L;
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t len = 0;
        const char *p = lua_tolstring(L, -1, &len);
        if (p != NULL) {
            set_error(s, p, len);
            return;
        }
    }
    static const char fallback[] = "(non-string Lua error)";
    set_error(s, fallback, sizeof(fallback) - 1);
}

static int status_from_lua(BluaState *s, int rc) {
    if (rc == 0) return BLUA_OK;
    if (rc == LUA_ERRSYNTAX) return BLUA_ERR_SYNTAX;
    if (rc == LUA_ERRMEM) return BLUA_ERR_MEMORY;
    if (rc == LUA_ERRERR) return BLUA_ERR_HANDLER;
    if (rc == LUA_ERRRUN) {
        return s->interrupted ? BLUA_ERR_DEADLINE : BLUA_ERR_RUNTIME;
    }
    return BLUA_ERR_INVALID;
}

/* Run a C helper under lua_pcall. On error the Lua error is captured and
 * popped, so a longjmp never crosses the Blood frame that called us. */
static int protect_call(BluaState *s, lua_CFunction helper, int nresults) {
    lua_State *L = s->L;
    lua_pushcfunction(L, helper);
    int rc = lua_pcall(L, 0, nresults, 0);
    if (rc != 0) {
        capture_error_top(s);
        lua_pop(L, 1);
        return status_from_lua(s, rc);
    }
    return BLUA_OK;
}

static void *blua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    BluaState *s = (BluaState *)ud;
    size_t old = ptr == NULL ? 0 : osize;

    if (nsize == 0) {
        if (ptr != NULL) {
            if (s->used >= old) {
                s->used -= old;
            } else {
                s->used = 0;
            }
            free(ptr);
        }
        return NULL;
    }

    if (nsize > old) {
        size_t delta = nsize - old;
        if (s->has_cap &&
            (delta > s->cap || s->used > s->cap - delta)) {
            s->oom_count++;
            return NULL;
        }
    }

    void *next = realloc(ptr, nsize);
    if (next == NULL) {
        s->oom_count++;
        return NULL;
    }

    /* GC64 pointers must stay below 2^47. Release builds do not check every
     * allocation, so the allocator itself enforces this invariant. */
    if (sizeof(uintptr_t) > 4u &&
        (uint64_t)(uintptr_t)next >= BLUA_GC64_POINTER_LIMIT) {
        free(next);
        s->oom_count++;
        return NULL;
    }

    if (nsize >= old) {
        s->used += nsize - old;
    } else {
        if (s->used >= old - nsize) {
            s->used -= old - nsize;
        } else {
            s->used = 0;
        }
    }
    if (s->used > s->peak) s->peak = s->used;
    return next;
}

static int handle_ptr(lua_State *L, BluaState *s, int idx, uint64_t *out) {
    if (idx < 0 && idx > LUA_REGISTRYINDEX) {
        int top = lua_gettop(L);
        idx = top + idx + 1;
    }
    if (lua_type(L, idx) != LUA_TUSERDATA) return 0;
    if (s->handle_mt_ref == LUA_NOREF) return 0;
    void *p = lua_touserdata(L, idx);
    if (p == NULL) return 0;
    lua_rawgeti(L, LUA_REGISTRYINDEX, s->handle_mt_ref);
    if (!lua_getmetatable(L, idx)) {
        lua_pop(L, 1);
        return 0;
    }
    int equal = lua_rawequal(L, -1, -2);
    lua_pop(L, 2);
    if (!equal) return 0;
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    if (out != NULL) *out = v;
    return 1;
}

static int handle_eq(lua_State *L) {
    BluaState *s = state_of(L);
    uint64_t a = 0;
    uint64_t b = 0;
    int both = lua_gettop(L) == 2 && handle_ptr(L, s, 1, &a) &&
               handle_ptr(L, s, 2, &b);
    lua_pushboolean(L, both && a == b);
    return 1;
}

static void ensure_handle_mt(lua_State *L, BluaState *s) {
    if (s->handle_mt_ref != LUA_NOREF) return;
    lua_newtable(L);
    lua_pushcfunction(L, handle_eq);
    lua_setfield(L, -2, "__eq");
    s->handle_mt_ref = luaL_ref(L, LUA_REGISTRYINDEX);
}

/* --- protected stack pushes --- */

static int helper_push_nil(lua_State *L) {
    lua_pushnil(L);
    return 1;
}

static int helper_push_bool(lua_State *L) {
    BluaState *s = state_of(L);
    lua_pushboolean(L, s->op_i32);
    return 1;
}

static int helper_push_number(lua_State *L) {
    BluaState *s = state_of(L);
    lua_pushnumber(L, (lua_Number)s->op_num);
    return 1;
}

static int helper_push_bytes(lua_State *L) {
    BluaState *s = state_of(L);
    const char *p = s->op_bytes != NULL ? (const char *)s->op_bytes : "";
    lua_pushlstring(L, p, s->op_len);
    return 1;
}

static int helper_push_handle(lua_State *L) {
    BluaState *s = state_of(L);
    ensure_handle_mt(L, s);
    uint64_t *slot = (uint64_t *)lua_newuserdata(L, sizeof(uint64_t));
    *slot = s->op_u64;
    lua_rawgeti(L, LUA_REGISTRYINDEX, s->handle_mt_ref);
    lua_setmetatable(L, -2);
    return 1;
}

/* --- lifecycle / eval --- */

static int helper_openlibs(lua_State *L) {
    luaL_openlibs(L);
    return 0;
}

static int helper_load(lua_State *L) {
    BluaState *s = state_of(L);
    const char *p = s->op_bytes != NULL ? (const char *)s->op_bytes : "";
    int rc = luaL_loadbufferx(L, p, s->op_len, "=blua", NULL);
    s->op_status = rc;
    if (rc != 0) {
        capture_error_top(s);
        lua_pop(L, 1);
        return 0;
    }
    return 1;
}

void *blua_open(uint64_t cap, int has_cap) {
    BluaState *s = (BluaState *)calloc(1, sizeof(BluaState));
    if (s == NULL) return NULL;
    s->cap = (size_t)cap;
    s->has_cap = has_cap != 0;
    s->deadline_ns = -1;
    s->handle_mt_ref = LUA_NOREF;
    s->op_status = 0;
    s->L = lua_newstate(blua_alloc, s);
    if (s->L == NULL) {
        free(s);
        return NULL;
    }
    return s;
}

void blua_close(void *ctx) {
    BluaState *s = (BluaState *)ctx;
    if (s == NULL) return;
    if (s->L != NULL) lua_close(s->L);
    free(s->err);
    free(s->stage_bytes);
    free(s);
}

int blua_openlibs(void *ctx) {
    BluaState *s = (BluaState *)ctx;
    s->interrupted = 0;
    clear_error(s);
    return protect_call(s, helper_openlibs, 0);
}

int blua_load(void *ctx, const uint8_t *src, size_t len) {
    BluaState *s = (BluaState *)ctx;
    s->interrupted = 0;
    clear_error(s);
    s->op_bytes = src;
    s->op_len = len;
    s->op_status = 0;
    int rc = protect_call(s, helper_load, LUA_MULTRET);
    if (rc != BLUA_OK) return rc;
    if (s->op_status == 0) return BLUA_OK;
    return status_from_lua(s, s->op_status);
}

int blua_pcall(void *ctx, int nargs, int nresults) {
    BluaState *s = (BluaState *)ctx;
    lua_State *L = s->L;
    s->interrupted = 0;
    clear_error(s);
    int rc = lua_pcall(L, nargs, nresults, 0);
    if (rc != 0) {
        capture_error_top(s);
        lua_pop(L, 1);
        /* pcall restores the saved hook state on error; clear it after pcall
         * or the armed count hook survives the caught error. */
        s->deadline_ns = -1;
        lua_sethook(L, NULL, 0, 0);
        return status_from_lua(s, rc);
    }
    return BLUA_OK;
}

/* --- protected stack pushes --- */

int blua_push_nil(void *ctx) {
    BluaState *s = (BluaState *)ctx;
    return protect_call(s, helper_push_nil, 1);
}

int blua_push_bool(void *ctx, int value) {
    BluaState *s = (BluaState *)ctx;
    s->op_i32 = value != 0;
    return protect_call(s, helper_push_bool, 1);
}

int blua_push_number(void *ctx, double value) {
    BluaState *s = (BluaState *)ctx;
    s->op_num = value;
    return protect_call(s, helper_push_number, 1);
}

int blua_push_bytes(void *ctx, const uint8_t *src, size_t len) {
    BluaState *s = (BluaState *)ctx;
    s->op_bytes = src;
    s->op_len = len;
    return protect_call(s, helper_push_bytes, 1);
}

int blua_push_handle(void *ctx, uint64_t value) {
    BluaState *s = (BluaState *)ctx;
    s->op_u64 = value;
    return protect_call(s, helper_push_handle, 1);
}

/* --- stack reads (non-allocating) --- */

static int kind_of(lua_State *L, int idx) {
    switch (lua_type(L, idx)) {
        case LUA_TNONE: return 0;
        case LUA_TNIL: return 1;
        case LUA_TBOOLEAN: return 2;
        case LUA_TNUMBER: return 3;
        case LUA_TSTRING: return 4;
        case LUA_TTABLE: return 5;
        case LUA_TFUNCTION: return 6;
        case LUA_TUSERDATA: return 7;
        case LUA_TTHREAD: return 8;
        case LUA_TLIGHTUSERDATA: return 9;
        default: return 10;
    }
}

int blua_kind_at(void *ctx, int idx) {
    return kind_of(((BluaState *)ctx)->L, idx);
}

int blua_truthy_at(void *ctx, int idx) {
    return lua_toboolean(((BluaState *)ctx)->L, idx);
}

double blua_number_at(void *ctx, int idx) {
    lua_State *L = ((BluaState *)ctx)->L;
    if (lua_type(L, idx) != LUA_TNUMBER) return 0.0;
    return (double)lua_tonumber(L, idx);
}

uint64_t blua_bytes_len_at(void *ctx, int idx) {
    lua_State *L = ((BluaState *)ctx)->L;
    if (lua_type(L, idx) != LUA_TSTRING) return UINT64_MAX;
    size_t len = 0;
    (void)lua_tolstring(L, idx, &len);
    return (uint64_t)len;
}

uint64_t blua_bytes_copy_at(void *ctx, int idx, uint8_t *out, size_t cap) {
    lua_State *L = ((BluaState *)ctx)->L;
    if (lua_type(L, idx) != LUA_TSTRING) return UINT64_MAX;
    size_t len = 0;
    const char *p = lua_tolstring(L, idx, &len);
    if (p == NULL) return UINT64_MAX;
    size_t n = len < cap ? len : cap;
    if (n > 0 && out != NULL) memcpy(out, p, n);
    return (uint64_t)len;
}

int blua_is_handle_at(void *ctx, int idx) {
    BluaState *s = (BluaState *)ctx;
    return handle_ptr(s->L, s, idx, NULL);
}

uint64_t blua_handle_at(void *ctx, int idx) {
    BluaState *s = (BluaState *)ctx;
    uint64_t value = 0;
    (void)handle_ptr(s->L, s, idx, &value);
    return value;
}

int blua_gettop(void *ctx) { return lua_gettop(((BluaState *)ctx)->L); }

void blua_settop(void *ctx, int idx) { lua_settop(((BluaState *)ctx)->L, idx); }

/* --- errors / metrics --- */

uint64_t blua_error_len(void *ctx) {
    return (uint64_t)((BluaState *)ctx)->err_len;
}

uint64_t blua_error_copy(void *ctx, uint8_t *out, size_t cap) {
    BluaState *s = (BluaState *)ctx;
    size_t n = s->err_len < cap ? s->err_len : cap;
    if (n > 0 && out != NULL) memcpy(out, s->err, n);
    return (uint64_t)s->err_len;
}

uint64_t blua_used(void *ctx) { return (uint64_t)((BluaState *)ctx)->used; }
uint64_t blua_peak(void *ctx) { return (uint64_t)((BluaState *)ctx)->peak; }
uint64_t blua_oom_count(void *ctx) { return ((BluaState *)ctx)->oom_count; }

void blua_set_cap(void *ctx, uint64_t cap, int has_cap) {
    BluaState *s = (BluaState *)ctx;
    s->cap = (size_t)cap;
    s->has_cap = has_cap != 0;
}

uint64_t blua_hook_calls(void *ctx) { return ((BluaState *)ctx)->hook_calls; }
int blua_interrupted(void *ctx) { return ((BluaState *)ctx)->interrupted; }
int blua_hook_mask(void *ctx) { return lua_gethookmask(((BluaState *)ctx)->L); }
int blua_hook_count(void *ctx) { return lua_gethookcount(((BluaState *)ctx)->L); }

static void blua_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    BluaState *s = state_of(L);
    if (s == NULL) return;
    s->hook_calls++;
    if (s->deadline_ns >= 0 && (int64_t)mono_ns() >= s->deadline_ns) {
        s->interrupted = 1;
        s->deadline_ns = -1;
        lua_sethook(L, NULL, 0, 0);
        luaL_error(L, "blua: deadline exceeded");
    }
}

void blua_set_deadline(void *ctx, uint64_t ms, int count) {
    BluaState *s = (BluaState *)ctx;
    s->interrupted = 0;
    s->hook_calls = 0;
    if (ms == 0) {
        s->deadline_ns = -1;
        lua_sethook(s->L, NULL, 0, 0);
        return;
    }
    uint64_t now = mono_ns();
    if (ms > (uint64_t)INT64_MAX / 1000000ull) {
        s->deadline_ns = INT64_MAX;
    } else {
        uint64_t end = now + ms * 1000000ull;
        s->deadline_ns = end > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)end;
    }
    lua_sethook(s->L, blua_hook, LUA_MASKCOUNT, count > 0 ? count : 1000);
}

void blua_clear_deadline(void *ctx) {
    BluaState *s = (BluaState *)ctx;
    s->deadline_ns = -1;
    lua_sethook(s->L, NULL, 0, 0);
}

int blua_is_luajit(void) { return 1; }

int blua_luajit_version(void) { return (int)LUAJIT_VERSION_NUM; }

int blua_jit_set(void *ctx, int on) {
    lua_State *L = ((BluaState *)ctx)->L;
    int flags = LUAJIT_MODE_ENGINE | (on ? LUAJIT_MODE_ON : LUAJIT_MODE_OFF);
    return luaJIT_setmode(L, 0, flags);
}

/* --- Blood callbacks --- */

static void reset_stage(BluaState *s) {
    free(s->stage_bytes);
    s->stage_bytes = NULL;
    s->stage_len = 0;
    s->stage_kind = 0;
    s->stage_num = 0.0;
    s->stage_bool = 0;
}

static void stage_bytes_copy(BluaState *s, int kind, const uint8_t *src,
                             size_t len) {
    reset_stage(s);
    s->stage_kind = kind;
    if (len == 0) return;
    uint8_t *copy = (uint8_t *)malloc(len);
    if (copy == NULL) {
        s->stage_kind = 4;
        static const char oom[] = "blua: out of memory staging callback result";
        size_t n = sizeof(oom) - 1;
        uint8_t *fallback = (uint8_t *)malloc(n);
        if (fallback != NULL) {
            memcpy(fallback, oom, n);
            s->stage_bytes = fallback;
            s->stage_len = n;
        }
        return;
    }
    memcpy(copy, src, len);
    s->stage_bytes = copy;
    s->stage_len = len;
}

void blua_cb_number(void *Lraw, double value) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    reset_stage(s);
    s->stage_kind = 1;
    s->stage_num = value;
}

void blua_cb_bool(void *Lraw, int value) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    reset_stage(s);
    s->stage_kind = 2;
    s->stage_bool = value != 0;
}

void blua_cb_nil(void *Lraw) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    reset_stage(s);
    s->stage_kind = 5;
}

void blua_cb_handle(void *Lraw, uint64_t value) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    reset_stage(s);
    s->stage_kind = 6;
    s->stage_u64 = value;
}

void blua_cb_bytes(void *Lraw, const uint8_t *src, size_t len) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    stage_bytes_copy(s, 3, src, len);
}

void blua_cb_error(void *Lraw, const uint8_t *msg, size_t len) {
    BluaState *s = state_of((lua_State *)Lraw);
    if (s == NULL) return;
    stage_bytes_copy(s, 4, msg, len);
}

static int callback_trampoline(lua_State *L) {
    BluaState *s = state_of(L);
    BluaBloodFn fn =
        (BluaBloodFn)(uintptr_t)lua_touserdata(L, lua_upvalueindex(1));
    reset_stage(s);
    int result = fn(L);
    if (result < 0) {
        if (s->stage_kind == 4 && s->stage_bytes != NULL) {
            lua_pushlstring(L, (const char *)s->stage_bytes, s->stage_len);
        } else {
            lua_pushliteral(L, "blua: callback failed");
        }
        reset_stage(s);
        lua_error(L); /* Blood frame has returned; safe to unwind. */
        return 0;
    }
    if (result == 0) {
        reset_stage(s);
        return 0;
    }
    if (result == 1) {
        int ok = 1;
        switch (s->stage_kind) {
            case 1:
                lua_pushnumber(L, (lua_Number)s->stage_num);
                break;
            case 2:
                lua_pushboolean(L, s->stage_bool);
                break;
            case 3:
                lua_pushlstring(L, s->stage_bytes != NULL
                                      ? (const char *)s->stage_bytes
                                      : "",
                                s->stage_len);
                break;
            case 5:
                lua_pushnil(L);
                break;
            case 6: {
                ensure_handle_mt(L, s);
                uint64_t *slot = (uint64_t *)lua_newuserdata(L, sizeof(uint64_t));
                *slot = s->stage_u64;
                lua_rawgeti(L, LUA_REGISTRYINDEX, s->handle_mt_ref);
                lua_setmetatable(L, -2);
                break;
            }
            default:
                ok = 0;
                break;
        }
        reset_stage(s);
        if (ok) return 1;
        lua_pushliteral(L, "blua: callback returned 1 without a staged value");
        lua_error(L);
        return 0;
    }
    reset_stage(s);
    lua_pushliteral(L, "blua: callback must return -1, 0 or 1");
    lua_error(L);
    return 0;
}

/* --- callback-side reads/staging --- */

int blua_l_top(void *Lraw) { return lua_gettop((lua_State *)Lraw); }

int blua_l_kind(void *Lraw, int idx) {
    return kind_of((lua_State *)Lraw, idx);
}

int blua_l_truthy(void *Lraw, int idx) {
    return lua_toboolean((lua_State *)Lraw, idx);
}

double blua_l_number(void *Lraw, int idx) {
    lua_State *L = (lua_State *)Lraw;
    if (lua_type(L, idx) != LUA_TNUMBER) return 0.0;
    return (double)lua_tonumber(L, idx);
}

uint64_t blua_l_bytes_len(void *Lraw, int idx) {
    lua_State *L = (lua_State *)Lraw;
    if (lua_type(L, idx) != LUA_TSTRING) return UINT64_MAX;
    size_t len = 0;
    (void)lua_tolstring(L, idx, &len);
    return (uint64_t)len;
}

uint64_t blua_l_bytes_copy(void *Lraw, int idx, uint8_t *out, size_t cap) {
    lua_State *L = (lua_State *)Lraw;
    if (lua_type(L, idx) != LUA_TSTRING) return UINT64_MAX;
    size_t len = 0;
    const char *p = lua_tolstring(L, idx, &len);
    if (p == NULL) return UINT64_MAX;
    size_t n = len < cap ? len : cap;
    if (n > 0 && out != NULL) memcpy(out, p, n);
    return (uint64_t)len;
}

/* Expose callback staging functions through the raw L too; they do not call
 * into Lua. Blood callback helpers use these directly. */
int blua_l_is_handle(void *Lraw, int idx) {
    lua_State *L = (lua_State *)Lraw;
    BluaState *s = state_of(L);
    return s != NULL && handle_ptr(L, s, idx, NULL);
}

uint64_t blua_l_handle(void *Lraw, int idx) {
    lua_State *L = (lua_State *)Lraw;
    BluaState *s = state_of(L);
    uint64_t value = 0;
    if (s != NULL) (void)handle_ptr(L, s, idx, &value);
    return value;
}

/* --- callback registration --- */

static int helper_register_callback(lua_State *L) {
    BluaState *s = state_of(L);
    lua_pushlightuserdata(L, (void *)(uintptr_t)s->op_fn);
    lua_pushcclosure(L, callback_trampoline, 1);
    lua_setglobal(L, s->op_name);
    return 0;
}

int blua_register_callback(void *ctx, const uint8_t *name, size_t len,
                           BluaBloodFn fn) {
    BluaState *s = (BluaState *)ctx;
    clear_error(s);
    if (len == 0 || len >= BLUA_NAME_MAX) {
        static const char msg[] = "blua: callback name must be 1..127 bytes";
        set_error(s, msg, sizeof(msg) - 1);
        return BLUA_ERR_INVALID;
    }
    if (memchr(name, 0, len) != NULL) {
        static const char msg[] = "blua: callback name contains NUL";
        set_error(s, msg, sizeof(msg) - 1);
        return BLUA_ERR_INVALID;
    }
    memcpy(s->op_name, name, len);
    s->op_name[len] = 0;
    s->op_fn = fn;
    return protect_call(s, helper_register_callback, 0);
}
