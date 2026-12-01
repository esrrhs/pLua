#include "plua_internal.h"

uint64_t next_random(uint64_t rnd) {
    const uint64_t prng_mult = 0x5DEECE66DULL;
    const uint64_t prng_add = 0xB;
    const uint64_t prng_mod_power = 48;
    const uint64_t prng_mod_mask = ~((~static_cast<uint64_t>(0)) << prng_mod_power);
    return (prng_mult * rnd + prng_add) & prng_mod_mask;
}

#define MAX_SSIZE (static_cast<ssize_t>(static_cast<size_t>(static_cast<ssize_t>(-1)) >> 1))

ssize_t gen_next_sample(ProfilerSession *s) {
    s->memData.rand = next_random(s->memData.rand);
    const uint64_t prng_mod_power = 48;
    double q = static_cast<uint32_t>(s->memData.rand >> (prng_mod_power - 26)) + 1.0;
    double interval = (log2(q) - 26) * (-log(2.0) * s->memProfileRate);
    return static_cast<ssize_t>(std::min<double>(interval, static_cast<double>(MAX_SSIZE)));
}

void take_mem_sample(ProfilerSession *s) {
    s->memData.is_in_hook++;
    auto hook_alloc_ptr = s->memData.hook_alloc_ptr;
    auto hook_alloc_sz = s->memData.hook_alloc_sz;

    CallStack cs = {};
    get_cur_callstack(s, cs);
    if (cs.depth <= 0) {
        s->memData.is_in_hook--;
        return;
    }

    auto it = s->memData.callstack.find(&cs);
    CallStack *pointer_cs = 0;
    if (it == s->memData.callstack.end()) {
        auto new_cs = new CallStack();
        memcpy(new_cs, &cs, sizeof(cs));
        s->memData.callstack[new_cs] = MemInfo(1, 0);
        pointer_cs = new_cs;
    } else {
        it->second.allocs++;
        pointer_cs = it->first;
    }
    s->memData.ptr2Callstack[hook_alloc_ptr] = pointer_cs;
    LLOG("alloc %p %u", hook_alloc_ptr, (unsigned)hook_alloc_sz);
    s->memData.is_in_hook--;
}

static void *my_lua_Alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    ProfilerSession *s = (ProfilerSession *)ud;
    size_t realosize = (ptr) ? osize : 0;

    // After fork the child inherits the allocator hook but not our FDs.
    // Forward to the previous allocator and do not sample or write.
    if (s->forkGen != gForkGen) {
        if (s->memData.oldAlloc) {
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }
        return NULL;
    }

    if (!plua_check_thread()) {
        if (s->memData.oldAlloc) {
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }
        return NULL;
    }

    if (!s->memRunning) {
        void *ret = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        lrealstopmemsafe(s->L);
        return ret;
    }

    if (realosize < nsize) {
        LLOG("my_lua_Alloc alloc %p %p %u %u", ud, ptr, (unsigned)osize, (unsigned)nsize);

        if (s->memData.is_in_hook) {
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }

        if (s->memSampleLimit != 0 && s->memSampleLimit <= s->memData.total) {
            LLOG("lrealstopmem...");
            s->memRunning = false;
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }

        size_t alloc_sz = nsize - realosize;
        if (realosize > 0 && ptr) {
            s->memData.ptr2Callstack.erase(ptr);
        }

        if (static_cast<ssize_t>(alloc_sz) < s->memData.nextSample) {
            s->memData.nextSample -= static_cast<ssize_t>(alloc_sz);
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }

        s->memData.nextSample = gen_next_sample(s);
        s->memData.total++;

        void *alloc_ptr = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        s->memData.hook_alloc_ptr = alloc_ptr;
        s->memData.hook_alloc_sz = alloc_sz;
        request_hook(s, false, true);
        return alloc_ptr;
    } else if (realosize > nsize) {
        auto it = s->memData.ptr2Callstack.find(ptr);
        if (it == s->memData.ptr2Callstack.end()) {
            return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        }

        CallStack *cs = it->second;
        s->memData.ptr2Callstack.erase(it);

        auto it2 = s->memData.callstack.find(cs);
        if (it2 != s->memData.callstack.end()) {
            it2->second.frees++;
        }

        void *ret = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        if (nsize > 0 && ret) {
            s->memData.ptr2Callstack[ret] = cs;
        }
        return ret;
    } else {
        return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
    }
}

int lrealstopmemsafe(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    if (!s) {
        return 0;
    }
    isolate_if_stale(s);
    bool was_running = s->memRunning || s->memData.oldAlloc != NULL ||
                       s->memData.alloc_size_fd >= 0 || s->memData.usage_fd >= 0 ||
                       !s->memFilename.empty();
    if (!was_running) {
        return 0;
    }

    if (s->memData.oldAlloc) {
        lua_setallocf(L, s->memData.oldAlloc, s->memData.oldAllocUd);
        s->memData.oldAlloc = NULL;
        s->memData.oldAllocUd = NULL;
    }

    s->memRunning = false;
    flush_mem(s);
    s->memFilename.clear();
    if (!s->cpuRunning) {
        clear_string_tables(s);
        rearm_session_hook(s);
        release_session_if_idle(s);
    }
    return 0;
}

extern "C" int lrealstopmem(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    if (s) s->memRunning = false;
    return 0;
}

int lrealstartmemsafe(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    if (!s) return -1;
    isolate_if_stale(s);
    if (s->memRunning) {
        LERR("mem start again, failed");
        return -1;
    }

    if (s->string2Id.empty()) {
        init_ignore_names(s);
    }

    plua_close_profile(&s->memData.alloc_size_fd);
    plua_close_profile(&s->memData.usage_fd);
    free_mem_maps(s);

    {
        std::string a = get_mem_filename(s->memFilename, "_ALLOC_SIZE");
        std::string u = get_mem_filename(s->memFilename, "_USAGE");
        int fd = plua_open_profile(a.c_str());
        if (fd < 0) {
            LERR("open file fail %s", a.c_str());
            return -1;
        }
        plua_close_profile(&fd);
        fd = plua_open_profile(u.c_str());
        if (fd < 0) {
            LERR("open file fail %s", u.c_str());
            return -1;
        }
        plua_close_profile(&fd);
    }

    s->memData.oldAlloc = lua_getallocf(L, &s->memData.oldAllocUd);
    lua_setallocf(L, my_lua_Alloc, s);
    s->memData.rand = (uint64_t)time(NULL);
    for (int i = 0; i < 20; i++) {
        s->memData.rand = next_random(s->memData.rand);
    }
    s->memData.nextSample = gen_next_sample(s);
    s->memData.is_in_hook = 0;
    s->memData.hook_alloc_ptr = 0;
    s->memData.hook_alloc_sz = 0;
    s->memRunning = true;
    return 0;
}

static void StartMemHandlerHook(lua_State *L, lua_Debug *par) {
    (void)par;
    lrealstartmemsafe(L);
    ProfilerSession *s = get_session(L, false);
    rearm_session_hook(s);
}

extern "C" int lrealstartmem(lua_State *L, int count, const char *file) {
    load_env_defaults();
    ProfilerSession *s = get_session(L, true);
    isolate_if_stale(s);
    if (s->memRunning) {
        LERR("mem start again, failed");
        return -1;
    }
    if (!file) {
        LERR("mem start missing file");
        return -1;
    }

    s->memProfileRate = gDefaultMemProfileRate;
    s->memSampleLimit = count;
    s->memFilename = file;
    s->memRotateIndex = 0;
    s->memFlushed = false;
    s->memData.oldAlloc = NULL;
    s->memData.oldAllocUd = NULL;
    s->memData.nextSample = 0;

    lua_sethook(L, StartMemHandlerHook, LUA_MASKCOUNT, 1);
    LLOG("lstartmem %u %s", s->memSampleLimit, file);
    return 0;
}
