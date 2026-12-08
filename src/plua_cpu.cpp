#include "plua_internal.h"

void take_cpu_sample(ProfilerSession *s) {
    if (!s->cpuRunning) return;
    if (s->cpuSampleLimit != 0 && s->cpuSampleLimit <= s->cpuData.total) {
        return;
    }
    CallStack cs = {};
    get_cur_callstack(s, cs);
    // No Lua frame recoverable (e.g. pure C with empty debug stack) — drop.
    if (cs.depth <= 0) return;
    s->cpuData.callstack[cs]++;
    s->cpuData.total++;
}

#if defined(PLUA_HAS_TICK_TIMER)
void drain_cpu_ticks() {
    unsigned ticks = gCpuTicks.exchange(0, std::memory_order_relaxed);
    ProfilerSession *s = gCpuOwner;
    if (!ticks || !s || !s->cpuRunning || !s->useSigprof || gCpuSnapshot.depth == 0) return;
    if (s->forkGen != gForkGen) return;
    // A weighted sample for EVERY delivered tick, not one boolean per hook.
    unsigned room = (unsigned)(INT_MAX - s->cpuData.total);
    if (s->cpuSampleLimit > 0)
        room = std::min(room, (unsigned)std::max(0, s->cpuSampleLimit - s->cpuData.total));
    ticks = std::min(ticks, room);
    if (ticks) {
        s->cpuData.callstack[gCpuSnapshot] += (int)ticks;
        s->cpuData.total += (int)ticks;
    }
}

void forget_cpu_owner(ProfilerSession *s) {
    if (gCpuOwner == s) {
        gCpuOwner = NULL;
        gCpuSnapshot.depth = 0;
    }
}

void snapshot_cpu_owner(ProfilerSession *s, bool returning) {
    gCpuOwner = NULL;
    gCpuSnapshot = {};
    if (s && s->cpuRunning && s->useSigprof && s->forkGen == gForkGen) {
        get_cur_callstack(s, gCpuSnapshot, returning);
        if (gCpuSnapshot.depth) gCpuOwner = s;
    }
}
#endif

void SessionHook(lua_State *L, lua_Debug *par) {
    (void)par;
    if (!plua_check_thread()) {
        return;
    }
#if defined(PLUA_HAS_TICK_TIMER)
    drain_cpu_ticks(); // charge the OLD snapshot before changing frames/owner
#endif
    ProfilerSession *s = get_session(L, false);
    if (s) isolate_if_stale(s);
    if (!s || s->L != L || (!s->cpuRunning && !s->memRunning &&
                            !s->pendingMemSample.load(std::memory_order_relaxed) &&
                            !s->pendingMemStop.load(std::memory_order_relaxed))) {
#if defined(PLUA_HAS_TICK_TIMER)
        snapshot_cpu_owner(NULL, false); // inherited coroutine hook: not enrolled
        if (gTickTimerUsers > 0 && s && s->L == L) {
            // Isolated inherited session after fork, or fully stopped.
            lua_sethook(L, 0, 0, 0);
            return;
        }
        if (gTickTimerUsers > 0 && (!s || s->L != L)) {
            // Keep inherited boundary hooks: removing them would silently bill
            // the parent on the coroutine's SECOND resume.
            int inherited = LUA_MASKCOUNT | (gBoundarySnapshots ? (LUA_MASKCALL | LUA_MASKRET) : 0);
            lua_sethook(L, SessionHook, inherited, DEFAULT_CPU_HOOK_COUNT);
            return;
        }
#endif
        lua_sethook(L, 0, 0, 0);
        return;
    }

    bool didCpu = s->pendingCpuSample.exchange(false, std::memory_order_relaxed);
    bool didMem = s->pendingMemSample.exchange(false, std::memory_order_relaxed);

    if (didCpu || (s->cpuRunning && s->useSigprof)) {
        if (didCpu && !s->useSigprof && s->cpuRunning && (s->cpuSampleLimit == 0 || s->cpuSampleLimit > s->cpuData.total)) {
            take_cpu_sample(s);
        }
        if (s->cpuRunning && s->cpuSampleLimit != 0 && s->cpuSampleLimit <= s->cpuData.total) {
            // stop cpu when limit hit — defer actual stop to avoid reentrancy issues
            s->cpuRunning = false;
            if (s->useSigprof) {
                stop_cpu_backend(s);
            }
            s->useSigprof = false;
#if defined(PLUA_HAS_TICK_TIMER)
            forget_cpu_owner(s);
#endif
            // Keep the output path if the write failed so dump()/close() can retry.
            bool flushed = flush_cpu(s);
            if (flushed) {
                s->cpuFilename.clear();
            }
            if (!s->memRunning) {
                if (flushed) clear_string_tables(s);
                release_session_if_idle(s);
                return; // session may be deleted
            }
        }
    }
    if (didMem) {
        take_mem_sample(s);
    }
    if (s->pendingMemStop.load(std::memory_order_relaxed)) {
        // Injected lrealstopmem: finalize on the VM thread at the next hook,
        // without waiting for another allocation.
        maybe_finish_mem_stop(s);
        s = get_session(L, false);
        if (!s) return;
    }

#if defined(PLUA_HAS_TICK_TIMER)
    snapshot_cpu_owner(s, par->event == LUA_HOOKRET);
#endif
    rearm_session_hook(s);
}

void rearm_session_hook(ProfilerSession *s) {
    if (!s || !s->L) return;
    const int boundaryMask = cpu_boundary_mask(s);
    if (s->pendingMemSample.load(std::memory_order_relaxed)) {
        lua_sethook(s->L, SessionHook, LUA_MASKCOUNT | boundaryMask, 1);
        return;
    }
    if (s->cpuRunning && !s->useSigprof) {
        s->pendingCpuSample.store(true, std::memory_order_relaxed);
        lua_sethook(s->L, SessionHook, LUA_MASKCOUNT, s->cpuHookCount);
        return;
    }
    if (s->cpuRunning && s->useSigprof) {
        lua_sethook(s->L, SessionHook, LUA_MASKCOUNT | boundaryMask, s->cpuHookCount);
        return;
    }
    lua_sethook(s->L, 0, 0, 0);
}

void request_hook(ProfilerSession *s, bool cpu, bool mem) {
    // Called from Lua alloc path / safe contexts — NOT from a timer callback.
    if (cpu) s->pendingCpuSample.store(true, std::memory_order_relaxed);
    if (mem) s->pendingMemSample.store(true, std::memory_order_relaxed);
    if (s->L) {
        lua_sethook(s->L, SessionHook, LUA_MASKCOUNT | cpu_boundary_mask(s), 1);
    }
}

#if defined(PLUA_HAS_POSIX_PROF)
static void SignalHandler(int sig, siginfo_t *sinfo, void *ucontext) {
    (void)sig; (void)sinfo; (void)ucontext;
    gCpuTicks.fetch_add(1, std::memory_order_relaxed);
}

static bool gSigHandlerInstalled = false;

static int ensure_sigprof_handler() {
    if (gSigHandlerInstalled) return 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = SignalHandler;
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL) == -1) {
        LERR("sigaction(SIGPROF) failed");
        return -1;
    }
    gSigHandlerInstalled = true;
    return 0;
}

static int start_posix_timer(ProfilerSession *s) {
    if (gTickTimerUsers && gTickIntervalMs != s->cpuIntervalMs) return -1;
    if (ensure_sigprof_handler() != 0) return -1;
    if (gTickTimerUsers == 0) {
        gCpuTicks.store(0, std::memory_order_relaxed);
        gTickIntervalMs = s->cpuIntervalMs;
        struct itimerval timer;
        timer.it_interval.tv_sec = s->cpuIntervalMs / 1000;
        timer.it_interval.tv_usec = (s->cpuIntervalMs % 1000) * 1000;
        timer.it_value = timer.it_interval;
        int ret = setitimer(ITIMER_PROF, &timer, NULL);
        if (ret != 0) {
            LERR("setitimer fail %d", ret);
            return -1;
        }
    }
    gTickTimerUsers++;
    return 0;
}

static void stop_posix_timer() {
    if (gTickTimerUsers <= 0) return;
    gTickTimerUsers--;
    if (gTickTimerUsers == 0) {
        struct itimerval timer;
        memset(&timer, 0, sizeof(timer));
        setitimer(ITIMER_PROF, &timer, NULL);
    }
}
#endif

#if defined(PLUA_WINDOWS)
static HANDLE gTimerThread = NULL;
static HANDLE gTimerStopEvent = NULL;

// Process-CPU watcher: only increments the lock-free tick counter. No Lua,
// allocations, locks, or session access — same contract as SIGPROF.
static DWORD WINAPI WinTimerThread(LPVOID) {
    FILETIME ct, et, kt, ut;
    ULONGLONG last = 0;
    bool haveLast = false;
    timeBeginPeriod(1);
    for (;;) {
        DWORD wait = WaitForSingleObject(gTimerStopEvent, 1);
        if (wait == WAIT_OBJECT_0) break;
        if (wait != WAIT_TIMEOUT) break;
        int intervalMs = gTickIntervalMs;
        if (intervalMs <= 0) continue;
        if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) continue;
        ULARGE_INTEGER k, u;
        k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
        u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
        ULONGLONG cpu = k.QuadPart + u.QuadPart;
        if (!haveLast) {
            last = cpu;
            haveLast = true;
            continue;
        }
        if (cpu < last) {
            last = cpu;
            continue;
        }
        ULONGLONG interval100ns = (ULONGLONG)intervalMs * 10000ULL;
        if (interval100ns == 0) continue;
        ULONGLONG delta = cpu - last;
        unsigned ticks = (unsigned)(delta / interval100ns);
        if (ticks) {
            last += ticks * interval100ns;
            gCpuTicks.fetch_add(ticks, std::memory_order_relaxed);
        }
    }
    timeEndPeriod(1);
    return 0;
}

static int start_windows_timer(ProfilerSession *s) {
    if (gTickTimerUsers && gTickIntervalMs != s->cpuIntervalMs) return -1;
    if (gTickTimerUsers == 0) {
        gCpuTicks.store(0, std::memory_order_relaxed);
        gTickIntervalMs = s->cpuIntervalMs;
        gTimerStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!gTimerStopEvent) return -1;
        gTimerThread = CreateThread(NULL, 0, WinTimerThread, NULL, 0, NULL);
        if (!gTimerThread) {
            CloseHandle(gTimerStopEvent);
            gTimerStopEvent = NULL;
            return -1;
        }
    }
    gTickTimerUsers++;
    return 0;
}

static void stop_windows_timer() {
    if (gTickTimerUsers <= 0) return;
    gTickTimerUsers--;
    if (gTickTimerUsers == 0) {
        if (gTimerStopEvent) SetEvent(gTimerStopEvent);
        if (gTimerThread) {
            WaitForSingleObject(gTimerThread, 2000);
            CloseHandle(gTimerThread);
            gTimerThread = NULL;
        }
        if (gTimerStopEvent) {
            CloseHandle(gTimerStopEvent);
            gTimerStopEvent = NULL;
        }
        gTickIntervalMs = 0;
    }
}
#endif

static int start_tick_timer(ProfilerSession *s) {
#if defined(PLUA_HAS_POSIX_PROF)
    return start_posix_timer(s);
#elif defined(PLUA_WINDOWS)
    return start_windows_timer(s);
#else
    (void)s;
    return -1;
#endif
}

static void stop_tick_timer() {
#if defined(PLUA_HAS_POSIX_PROF)
    stop_posix_timer();
#elif defined(PLUA_WINDOWS)
    stop_windows_timer();
#endif
}

int start_cpu_backend(ProfilerSession *s) {
#if defined(PLUA_HAS_TICK_TIMER)
    if (!gForceCountBackend) {
        int result = start_tick_timer(s);
        if (result == 0) {
            s->useSigprof = true;
#if defined(PLUA_WINDOWS)
            s->cpuBackendId = PLUA_BACKEND_TIMER;
#else
            s->cpuBackendId = PLUA_BACKEND_SIGPROF;
#endif
            return 0;
        }
        // Conflicting interval is a hard error (another session owns the timer
        // at a different period). Other timer failures fall back to count.
        if (gTickTimerUsers && gTickIntervalMs != s->cpuIntervalMs) {
            s->useSigprof = false;
            return -1;
        }
        LERR("tick timer unavailable, falling back to count backend");
    }
#endif
    s->useSigprof = false;
    s->cpuBackendId = PLUA_BACKEND_COUNT;
    s->pendingCpuSample.store(false, std::memory_order_relaxed);
    // SessionHook / rearm_session_hook arms LUA_MASKCOUNT sampling.
    return 0;
}

// Call/return boundary snapshots for the tick backends, unless opted out.
int cpu_boundary_mask(const ProfilerSession *s) {
    if (!gBoundarySnapshots) return 0;
    return (s && s->cpuRunning && s->useSigprof) ? (LUA_MASKCALL | LUA_MASKRET) : 0;
}

void stop_cpu_backend(ProfilerSession *s) {
#if defined(PLUA_HAS_TICK_TIMER)
    if (s->useSigprof) {
        stop_tick_timer();
    }
    drain_cpu_ticks();
    forget_cpu_owner(s);
#endif
    s->useSigprof = false;
    // Only clear hook if mem is not pending work; rearm handles it
    if (s->L && s->forkGen == gForkGen) {
        rearm_session_hook(s);
    }
}

int lrealstopsafe(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    if (!s) {
        return 0;
    }
    isolate_if_stale(s);
    // A sample limit may have cleared cpuRunning; still tear down open resources.
    bool was_running = s->cpuRunning || s->cpuData.fd >= 0 || s->cpuData.total > 0 || s->useSigprof || !s->cpuFilename.empty();
    int ret = 0;
    if (was_running) {
        stop_cpu_backend(s);
        s->cpuRunning = false;
        if (flush_cpu(s)) {
            s->cpuFilename.clear();
        } else {
            ret = -1; // keep samples + path so dump() can retry
        }
        if (ret == 0 && !s->memRunning) {
            clear_string_tables(s);
        }
    }
    if (!s->memRunning) {
        release_session_if_idle(s);
    }
    return ret;
}

extern "C" int lrealstop(lua_State *L) {
    // Must be called on the VM thread in a safe context (not a signal handler).
    // Stop the timer before the final drain; retain pending C ticks even when
    // the caller stops directly from C without another Lua hook.
    return lrealstopsafe(L);
}

int lrealstartsafe(lua_State *L) {
    ProfilerSession *s = get_session(L, false);
    if (!s) return -1;
    isolate_if_stale(s);
    if (s->cpuRunning) {
        LERR("cpu start again, failed");
        return -1;
    }

    if (s->string2Id.empty()) {
        init_ignore_names(s);
    }

    s->cpuData.total = 0;
    s->cpuData.callstack.clear();
    plua_close_profile(&s->cpuData.fd);

    // Fail synchronously if the output path cannot be created (hookso / Lua API).
    int fd = plua_open_profile(s->cpuFilename.c_str());
    if (fd < 0) {
        LERR("open file fail %s", s->cpuFilename.c_str());
        return -1;
    }
    plua_close_profile(&fd);

    if (start_cpu_backend(s) != 0) {
        return -1;
    }
    s->cpuRunning = true;
    return 0;
}

static void StartHandlerHook(lua_State *L, lua_Debug *par) {
    (void)par;
    lrealstartsafe(L);
    ProfilerSession *s = get_session(L, false);
#if defined(PLUA_HAS_TICK_TIMER)
    drain_cpu_ticks();
    snapshot_cpu_owner(s, false);
#endif
    rearm_session_hook(s);
}

extern "C" int lrealstart(lua_State *L, int second, const char *file) {
    load_env_defaults();
    ProfilerSession *s = get_session(L, true);
    isolate_if_stale(s);
    if (s->cpuRunning) {
        LERR("cpu start again, failed");
        return -1;
    }
    if (!file) {
        LERR("cpu start missing file");
        return -1;
    }

    s->cpuIntervalMs = gDefaultCpuIntervalMs;
    s->cpuHookCount = gDefaultCpuHookCount;
    s->cpuSampleLimit = (second > 0) ? (second * 1000 / s->cpuIntervalMs) : 0;
    s->cpuFilename = file;
    s->cpuRotateIndex = 0;
    s->cpuFlushed = false;

    lua_sethook(L, StartHandlerHook, LUA_MASKCOUNT, 1);
    LLOG("lstart %u %s", s->cpuSampleLimit, file);
    return 0;
}
