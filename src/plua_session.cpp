#include "plua_internal.h"

static const char *kSessionAnchorKey = "plua.session_anchor";

struct SessionAnchor {
    lua_State *owner = NULL;
};

ProfilerSession *get_session(lua_State *L, bool create) {
    auto it = gSessions.find(L);
    if (it != gSessions.end()) {
        isolate_if_stale(it->second);
        return it->second;
    }
    if (!create) return NULL;
    ProfilerSession *s = new ProfilerSession();
    s->L = L;
    s->forkGen = gForkGen;
    load_env_defaults();
    s->cpuIntervalMs = gDefaultCpuIntervalMs;
    s->cpuHookCount = gDefaultCpuHookCount;
    s->memProfileRate = gDefaultMemProfileRate;
    gSessions[L] = s;
    ensure_session_anchor(L);
    return s;
}

static int session_anchor_gc(lua_State *L) {
    SessionAnchor *a = (SessionAnchor *)lua_touserdata(L, 1);
    if (!a || !a->owner) return 0;
    lua_State *owner = a->owner;
    a->owner = NULL;
    auto it = gSessions.find(owner);
    if (it == gSessions.end()) return 0;
    destroy_session(it->second);
    return 0;
}

void ensure_session_anchor(lua_State *L) {
    // A registry is shared by coroutines; one anchor per registry would leak
    // every session except the first. Keep each enrolled thread alive until
    // explicit close/stop, or until lua_close finalizes all anchors.
    lua_getfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    }
    lua_pushlightuserdata(L, L);
    lua_newtable(L);
    SessionAnchor *a = (SessionAnchor *)lua_newuserdata(L, sizeof(SessionAnchor));
    a->owner = L;
    if (luaL_newmetatable(L, "plua.session_anchor_mt")) {
        lua_pushcfunction(L, session_anchor_gc);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "anchor");
    lua_pushthread(L);
    lua_setfield(L, -2, "thread");
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

void detach_session_anchor(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    if (lua_istable(L, -1)) {
        lua_pushlightuserdata(L, L);
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "anchor");
            SessionAnchor *a = (SessionAnchor *)lua_touserdata(L, -1);
            if (a) a->owner = NULL; // an old finalizer must not destroy a restarted session
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        lua_pushlightuserdata(L, L);
        lua_pushnil(L);
        lua_rawset(L, -3);
    }
    lua_pop(L, 1);
}

void destroy_session(ProfilerSession *s) {
    if (!s) return;
    lua_State *L = s->L;

#if defined(PLUA_HAS_TICK_TIMER)
    drain_cpu_ticks();
    forget_cpu_owner(s);
#endif
    s->pendingCpuSample.store(false, std::memory_order_relaxed);
    s->pendingMemSample.store(false, std::memory_order_relaxed);

    bool stale = (s->forkGen != gForkGen);
    if (s->useSigprof && !stale) {
        s->cpuRunning = false;
        stop_cpu_backend(s);
    }
    s->cpuRunning = false;
    s->memRunning = false;
    s->useSigprof = false;

    if (L && s->memData.oldAlloc) {
        lua_setallocf(L, s->memData.oldAlloc, s->memData.oldAllocUd);
        s->memData.oldAlloc = NULL;
        s->memData.oldAllocUd = NULL;
    }

    if (L) {
        lua_sethook(L, 0, 0, 0);
    }

    if (!stale) {
        flush_cpu(s);
        flush_mem(s);
    } else {
        plua_close_profile(&s->cpuData.fd);
        plua_close_profile(&s->memData.alloc_size_fd);
        plua_close_profile(&s->memData.usage_fd);
        clear_cpu_samples(s);
        free_mem_maps(s);
    }
    clear_string_tables(s);

    if (L) {
        gSessions.erase(L);
        detach_session_anchor(L);
    }
    s->L = NULL;
    delete s;
}

void release_session_if_idle(ProfilerSession *s) {
    if (!s) return;
    if (s->cpuRunning || s->memRunning) return;
    if (s->cpuData.fd >= 0 || s->memData.alloc_size_fd >= 0 || s->memData.usage_fd >= 0) return;
    if (s->memData.oldAlloc) return;
    // Unwritten samples left behind by a failed final flush: keep the session
    // so dump()/close() can retry writing them.
    if (!s->cpuFilename.empty() && s->cpuData.total > 0) return;
    if (!s->memFilename.empty() && (!s->memFlushed || s->memData.total > 0)) return;
    destroy_session(s);
}
