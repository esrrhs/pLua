#include "plua_internal.h"

static int lstart(lua_State *L) {
    if (plua_push_thread_error(L, "start")) return 2;
    int second = (int)lua_tointeger(L, 1);
    const char *file = lua_tostring(L, 2);
    if (lua_gettop(L) >= 3 && lua_isnumber(L, 3)) {
        int ms = (int)lua_tointeger(L, 3);
        if (ms > 0) gDefaultCpuIntervalMs = ms;
    }
    if (!file) {
        lua_pushinteger(L, -1);
        lua_pushstring(L, "cpu start failed: missing output path");
        return 2;
    }
    ProfilerSession *existing = get_session(L, false);
    if (existing && existing->cpuRunning) {
        lua_pushinteger(L, -1);
        lua_pushstring(L, "cpu start failed: already running on this lua_State");
        return 2;
    }
    int ret = lrealstart(L, second, file);
    if (ret == 0) {
        // Lua API can start synchronously, so backend/file failures are visible
        // to the caller. The exported injection API still arms a start hook.
        ret = lrealstartsafe(L);
        ProfilerSession *s = get_session(L, false);
#if defined(PLUA_HAS_TICK_TIMER)
        drain_cpu_ticks();
        snapshot_cpu_owner(s, false);
#endif
        rearm_session_hook(s);
        if (ret != 0) release_session_if_idle(s);
    }
    lua_pushinteger(L, ret);
    if (ret != 0) {
        lua_pushstring(L, "cpu start failed: file/backend error or conflicting SIGPROF interval");
        return 2;
    }
    return 1;
}

static int lstop(lua_State *L) {
    if (plua_push_thread_error(L, "stop")) return 2;
    ProfilerSession *s = get_session(L, false);
    LLOG("lstop %s", s ? s->cpuFilename.c_str() : "");
    int ret = lrealstop(L);
    lua_pushinteger(L, ret);
    if (ret != 0) {
        lua_pushstring(L, "cpu stop: failed to write profile (samples kept; retry with dump())");
        return 2;
    }
    return 1;
}

static int lstart_mem(lua_State *L) {
    if (plua_push_thread_error(L, "start_mem")) return 2;
    int count = (int)lua_tointeger(L, 1);
    const char *file = lua_tostring(L, 2);
    if (lua_gettop(L) >= 3 && lua_isnumber(L, 3)) {
        int rate = (int)lua_tointeger(L, 3);
        if (rate > 0) gDefaultMemProfileRate = rate;
    }
    if (!file) {
        lua_pushinteger(L, -1);
        lua_pushstring(L, "mem start failed: missing output path");
        return 2;
    }
    ProfilerSession *existing = get_session(L, false);
    if (existing && existing->memRunning) {
        lua_pushinteger(L, -1);
        lua_pushstring(L, "mem start failed: already running on this lua_State");
        return 2;
    }
    int ret = lrealstartmem(L, count, file);
    if (ret == 0) {
        ret = lrealstartmemsafe(L);
        ProfilerSession *s = get_session(L, false);
        rearm_session_hook(s);
        if (ret != 0) release_session_if_idle(s);
    }
    lua_pushinteger(L, ret);
    if (ret != 0) {
        lua_pushstring(L, "mem start failed: could not start profiler (file or setup error)");
        return 2;
    }
    return 1;
}

static int lstop_mem(lua_State *L) {
    if (plua_push_thread_error(L, "stop_mem")) return 2;
    ProfilerSession *s = get_session(L, false);
    LLOG("lstop_mem %s", s ? s->memFilename.c_str() : "");
    lrealstopmem(L);
    int ret = lrealstopmemsafe(L);
    lua_pushinteger(L, ret);
    if (ret != 0) {
        lua_pushstring(L, "mem stop: failed to write profile (samples kept; retry with dump())");
        return 2;
    }
    return 1;
}

static void push_ignore_table(lua_State *L) {
    ensure_default_ignore();
    lua_newtable(L);
    for (int i = 0; i < (int)gIgnoreNames.size(); i++) {
        lua_pushstring(L, gIgnoreNames[i].c_str());
        lua_rawseti(L, -2, i + 1);
    }
}

static void push_config_table(lua_State *L) {
    lua_newtable(L);
    lua_pushinteger(L, gDefaultCpuIntervalMs);
    lua_setfield(L, -2, "cpu_interval_ms");
    lua_pushinteger(L, gDefaultCpuHookCount);
    lua_setfield(L, -2, "cpu_hook_count");
    lua_pushinteger(L, gDefaultMemProfileRate);
    lua_setfield(L, -2, "mem_rate");
    lua_pushstring(L, plua_cpu_backend_name(NULL, false));
    lua_setfield(L, -2, "cpu_backend");
    lua_pushboolean(L, gThreadCheck ? 1 : 0);
    lua_setfield(L, -2, "thread_check");
    lua_pushboolean(L, gBoundarySnapshots ? 1 : 0);
    lua_setfield(L, -2, "boundary_snapshots");
    push_ignore_table(L);
    lua_setfield(L, -2, "ignore_names");
}

static int lstatus(lua_State *L) {
    load_env_defaults();
    ProfilerSession *s = get_session(L, false);
    if (s) isolate_if_stale(s);

    lua_newtable(L);
    lua_pushboolean(L, s && s->cpuRunning);
    lua_setfield(L, -2, "cpu_running");
    lua_pushboolean(L, s && s->memRunning);
    lua_setfield(L, -2, "mem_running");
    lua_pushinteger(L, s ? s->cpuData.total : 0);
    lua_setfield(L, -2, "cpu_samples");
    lua_pushinteger(L, s ? s->memData.total : 0);
    lua_setfield(L, -2, "mem_samples");

    if (s && !s->cpuFilename.empty()) {
        lua_pushstring(L, s->cpuFilename.c_str());
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "cpu_output");

    if (s && !s->memFilename.empty()) {
        lua_pushstring(L, s->memFilename.c_str());
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "mem_output");

    lua_pushstring(L, plua_cpu_backend_name(s, s && s->cpuRunning));
    lua_setfield(L, -2, "cpu_backend");

    lua_pushinteger(L, s ? s->cpuRotateIndex : 0);
    lua_setfield(L, -2, "cpu_rotate");
    lua_pushinteger(L, s ? s->memRotateIndex : 0);
    lua_setfield(L, -2, "mem_rotate");
    lua_pushboolean(L, gThreadMisuse.load(std::memory_order_relaxed) ? 1 : 0);
    lua_setfield(L, -2, "thread_misuse");

    push_config_table(L);
    lua_setfield(L, -2, "config");
    return 1;
}

static int lclose(lua_State *L) {
    if (plua_push_thread_error(L, "close")) return 2;
    ProfilerSession *s = get_session(L, false);
    if (!s) {
        lua_pushinteger(L, 0);
        return 1;
    }
    isolate_if_stale(s);
    if (s->cpuRunning || s->cpuData.fd >= 0 || s->cpuData.total > 0 || !s->cpuFilename.empty()) {
        lrealstop(L);
        s = get_session(L, false);
    }
    if (s && (s->memRunning || s->memData.oldAlloc ||
              s->memData.alloc_size_fd >= 0 || s->memData.usage_fd >= 0 ||
              !s->memFilename.empty())) {
        lrealstopmem(L);
        lrealstopmemsafe(L);
        s = get_session(L, false);
    }
    if (s) {
        destroy_session(s);
    }
    lua_pushinteger(L, 0);
    return 1;
}

static int lset_config(lua_State *L) {
    if (plua_push_thread_error(L, "set_config")) return 2;
    load_env_defaults();
    if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "cpu_interval_ms");
        if (lua_isnumber(L, -1)) {
            int v = (int)lua_tointeger(L, -1);
            if (v > 0) gDefaultCpuIntervalMs = v;
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "cpu_hook_count");
        if (lua_isnumber(L, -1)) {
            int v = (int)lua_tointeger(L, -1);
            if (v > 0) gDefaultCpuHookCount = v;
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "mem_rate");
        if (lua_isnumber(L, -1)) {
            int v = (int)lua_tointeger(L, -1);
            if (v > 0) gDefaultMemProfileRate = v;
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "cpu_backend");
        if (lua_isstring(L, -1)) {
            const char *b = lua_tostring(L, -1);
            if (b && (strcmp(b, "count") == 0 || strcmp(b, "maskcount") == 0)) {
                gForceCountBackend = 1;
            } else if (plua_backend_is_tick(b)) {
                gForceCountBackend = 0;
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "thread_check");
        if (lua_isboolean(L, -1)) {
            gThreadCheck = lua_toboolean(L, -1) ? 1 : 0;
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "boundary_snapshots");
        if (lua_isboolean(L, -1)) {
            gBoundarySnapshots = lua_toboolean(L, -1) ? 1 : 0;
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "ignore_names");
        if (lua_istable(L, -1)) {
            gIgnoreNames.clear();
            gIgnoreNamesExplicit = 1; // {} really means "ignore nothing"
            size_t n = lua_rawlen(L, -1);
            for (size_t i = 1; i <= n; i++) {
                lua_rawgeti(L, -1, (int)i);
                if (lua_isstring(L, -1)) {
                    const char *nm = lua_tostring(L, -1);
                    if (nm && *nm) gIgnoreNames.push_back(nm);
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    lua_pushinteger(L, 0);
    return 1;
}

static int lget_config(lua_State *L) {
    load_env_defaults();
    push_config_table(L);
    return 1;
}

static int ldump(lua_State *L) {
    if (plua_push_thread_error(L, "dump")) return 2;
    bool rotate = false;
    if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "rotate");
        rotate = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    } else if (lua_isboolean(L, 1)) {
        rotate = lua_toboolean(L, 1) != 0;
    }
    ProfilerSession *s = get_session(L, false);
    if (!s) {
        lua_pushinteger(L, 0);
        return 1;
    }
    int ret = dump_session(s, rotate);
    lua_pushinteger(L, ret);
    if (ret != 0) {
        lua_pushstring(L, rotate ? "rotate failed: write error (samples kept, rotate index unchanged)"
                                 : "dump failed: write error");
        return 2;
    }
    return 1;
}

extern "C" int lrealdump(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    return dump_session(s, false);
}

extern "C" int lrealrotate(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    return dump_session(s, true);
}

static void register_plua_api(lua_State *L) {
    luaL_Reg l[] = {
            {"start",      lstart},
            {"stop",       lstop},
            {"start_mem",  lstart_mem},
            {"stop_mem",   lstop_mem},
            {"status",     lstatus},
            {"close",      lclose},
            {"set_config", lset_config},
            {"get_config", lget_config},
            {"dump",       ldump},
            {NULL, NULL},
    };
    luaL_newlib(L, l);
}

extern "C" int luaopen_libplua(lua_State *L) {
    luaL_checkversion(L);
    load_env_defaults();
    register_plua_api(L);
    return 1;
}

// Alias so `require "plua"` also works when the shared library is named accordingly.
extern "C" int luaopen_plua(lua_State *L) {
    return luaopen_libplua(L);
}
