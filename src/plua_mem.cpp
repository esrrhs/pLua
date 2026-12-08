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

// Move the tracking entry of a live sampled block from oldp to newp after a
// realloc (newp == NULL: the block was freed -> count a free). Also follows a
// sampled allocation whose stack capture is still pending.
static void mem_relocate_block(ProfilerSession *s, void *oldp, void *newp) {
    if (!oldp) return;
    auto it = s->memData.ptr2Callstack.find(oldp);
    if (it != s->memData.ptr2Callstack.end()) {
        CallStack *cs = it->second;
        s->memData.ptr2Callstack.erase(it);
        if (newp) {
            s->memData.ptr2Callstack[newp] = cs;
        } else {
            auto it2 = s->memData.callstack.find(cs);
            if (it2 != s->memData.callstack.end()) {
                it2->second.frees++;
            }
        }
    }
    if (s->memData.hookSamplePending && s->memData.hook_alloc_ptr == oldp) {
        if (newp) {
            s->memData.hook_alloc_ptr = newp;
        } else {
            s->memData.hookSampleFreed = true;
        }
    }
}

void take_mem_sample(ProfilerSession *s) {
    s->memData.is_in_hook++;
    auto hook_alloc_ptr = s->memData.hook_alloc_ptr;
    bool freed = s->memData.hookSampleFreed;
    s->memData.hookSamplePending = false;
    s->memData.hookSampleFreed = false;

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
    if (freed || !hook_alloc_ptr) {
        // Allocated and freed before this hook ran: record both so usage is 0.
        auto it2 = s->memData.callstack.find(pointer_cs);
        if (freed && it2 != s->memData.callstack.end()) it2->second.frees++;
    } else {
        s->memData.ptr2Callstack[hook_alloc_ptr] = pointer_cs;
    }
    LLOG("alloc %p", hook_alloc_ptr);
    s->memData.is_in_hook--;
}


static void *my_lua_Alloc_inner(ProfilerSession *s, void *ptr, size_t osize, size_t nsize) {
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
        // Reached when lrealstopmem (hookso) only cleared memRunning, or a
        // deferred stop is pending. Finalize after leaving this allocator call.
        return ret;
    }

    // Allocations made by pLua itself (stack capture, containers) are not sampled.
    if (s->memData.is_in_hook) {
        return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
    }

    if (ptr != NULL && nsize == 0) {
        // Free.
        mem_relocate_block(s, ptr, NULL);
        return s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
    }

    if (ptr != NULL && nsize <= realosize) {
        // Shrink (block stays live): keep tracking it, follow a moved pointer,
        // and do not count a free. Counting one here and again on the real free
        // used to undercount _USAGE.
        void *ret = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        if (ret) mem_relocate_block(s, ptr, ret);
        return ret;
    }

    // New allocation (ptr == NULL) or growth.
    LLOG("my_lua_Alloc alloc %p %p %u %u", (void *)s, ptr, (unsigned)osize, (unsigned)nsize);

    if (s->memSampleLimit != 0 && s->memSampleLimit <= s->memData.total) {
        LLOG("lrealstopmem...");
        s->memRunning = false;
        s->pendingMemStop.store(true, std::memory_order_relaxed);
        void *ret = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
        if (ptr && ret) mem_relocate_block(s, ptr, ret);
        return ret;
    }

    // Was the old block a sampled live object (tracked, or sampled but its
    // stack capture is still pending)? If so the resized block keeps that
    // identity: no extra sampled alloc, no lost free.
    bool tracked = false;
    if (ptr) {
        tracked = s->memData.ptr2Callstack.find(ptr) != s->memData.ptr2Callstack.end() ||
                  (s->memData.hookSamplePending && s->memData.hook_alloc_ptr == ptr &&
                   !s->memData.hookSampleFreed);
    }

    size_t alloc_sz = nsize - realosize;
    bool sample = false;
    if (static_cast<ssize_t>(alloc_sz) < s->memData.nextSample) {
        s->memData.nextSample -= static_cast<ssize_t>(alloc_sz);
    } else {
        s->memData.nextSample = gen_next_sample(s);
        sample = !tracked;
    }
    if (sample) {
        // Only one deferred capture slot. If an earlier sampled allocation is
        // still waiting for its hook, arm the hook but skip this one (it stays
        // untracked) instead of overwriting the earlier pointer.
        if (s->memData.hookSamplePending) {
            sample = false;
            request_hook(s, false, true);
        } else {
            s->memData.total++;
        }
    }

    void *alloc_ptr = s->memData.oldAlloc(s->memData.oldAllocUd, ptr, osize, nsize);
    if (!alloc_ptr) {
        // Failed realloc/alloc: the old block (if any) is still valid.
        return NULL;
    }
    if (ptr) {
        mem_relocate_block(s, ptr, alloc_ptr);
    }
    if (sample) {
        s->memData.hook_alloc_ptr = alloc_ptr;
        s->memData.hook_alloc_sz = alloc_sz;
        s->memData.hookSamplePending = true;
        s->memData.hookSampleFreed = false;
        request_hook(s, false, true);
    }
    return alloc_ptr;
}

static void *my_lua_Alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    ProfilerSession *s = (ProfilerSession *)ud;
    s->memData.allocDepth++;
    void *ret = my_lua_Alloc_inner(s, ptr, osize, nsize);
    s->memData.allocDepth--;
    // Deferred stop (injected lrealstopmem / sample limit): finalize once we
    // are fully outside the allocator hook, on the owner VM thread.
    if (s->memData.allocDepth == 0 && !s->memRunning &&
        s->pendingMemStop.load(std::memory_order_relaxed) && s->forkGen == gForkGen) {
        maybe_finish_mem_stop(s);
    }
    return ret;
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
    s->pendingMemStop.store(false, std::memory_order_relaxed);
    int ret = 0;
    bool flushed = flush_mem(s);
    if (flushed) {
        s->memFilename.clear();
    } else {
        ret = -1; // keep samples + path so dump() can retry
    }
    if (!s->cpuRunning) {
        if (flushed) clear_string_tables(s);
        rearm_session_hook(s);
        release_session_if_idle(s);
    }
    return ret;
}

// Finalize a deferred memory stop when it is safe: on the owner VM thread and
// not from inside the allocator hook itself.
void maybe_finish_mem_stop(ProfilerSession *s) {
    if (!s) return;
    if (!s->pendingMemStop.load(std::memory_order_relaxed)) return;
    if (s->memData.allocDepth > 0) return;
    if (!plua_is_owner_thread()) return;
    lrealstopmemsafe(s->L);
}

extern "C" int lrealstopmem(lua_State *L) {
    // hookso injection entry. Runs in whatever thread the injector hijacked.
    // Stop sampling now; restore the allocator and write the profile promptly
    // when this is the owner VM thread, otherwise let the next Lua hook or
    // allocation on the VM thread finalize it.
    ProfilerSession *s = get_session(L, false);
    if (!s) return 0;
    isolate_if_stale(s);
    bool active = s->memRunning || s->memData.oldAlloc != NULL || !s->memFilename.empty();
    if (!active) return 0;
    s->memRunning = false;
    s->pendingMemStop.store(true, std::memory_order_relaxed);
    if (!plua_is_owner_thread()) {
        // Do not touch Lua hooks/allocator from another OS thread.
        return 0;
    }
    if (s->memData.allocDepth > 0) {
        return 0; // finish when the allocator call returns
    }
    return lrealstopmemsafe(L);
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
