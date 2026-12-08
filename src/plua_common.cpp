#include "plua_internal.h"

const char *const kDefaultIgnoreNames[] = {
    "?", "function 'xpcall'", "upvalue 'xpcall'", "field 'xpcall'",
    "function 'pcall'", "upvalue 'pcall'", "field 'pcall'",
    "function", "local 'func'"
};
const int kDefaultIgnoreNameCount = (int)(sizeof(kDefaultIgnoreNames) / sizeof(kDefaultIgnoreNames[0]));

std::map<lua_State *, ProfilerSession *> gSessions;
int gDefaultCpuIntervalMs = DEFAULT_CPU_SAMPLE_ITER_MS;
int gDefaultCpuHookCount = DEFAULT_CPU_HOOK_COUNT;
int gDefaultMemProfileRate = DEFAULT_MEM_PROFILE_RATE;
int gForceCountBackend = 0; // 1 = force LUA_MASKCOUNT
int gThreadCheck = 1;
std::atomic<int> gThreadMisuse{0};
std::vector<std::string> gIgnoreNames;
int gIgnoreNamesExplicit = 0;
int gBoundarySnapshots = 1;
int gVerbose = 0;
unsigned gForkGen = 0;

#if defined(PLUA_HAS_TICK_TIMER)
int gTickTimerUsers = 0;
int gTickIntervalMs = 0;
static_assert(ATOMIC_INT_LOCK_FREE == 2, "tick timer requires lock-free unsigned atomics");
std::atomic<unsigned> gCpuTicks{0};
ProfilerSession *gCpuOwner = NULL;
CallStack gCpuSnapshot = {};
#endif

static std::atomic<int> gOwnerThreadSet{0};
static std::atomic<unsigned long> gOwnerThreadId{0};
static const int kMaxTrackedFds = 64;
static int gTrackedFds[kMaxTrackedFds];
static int gTrackedFdCount = 0;
static std::atomic<int> gGuardsReady{0};

void llog(const char *header, const char *file, const char *func, int pos, const char *fmt, ...) {
    FILE *pLog = fopen("plua.log", "a+");
    if (pLog == NULL) {
        return;
    }

    time_t clock1 = time(0);
    struct tm *tptr = localtime(&clock1);

    long long ms = 0;
#if defined(PLUA_WINDOWS)
    ms = (long long)clock1 * 1000;
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ms = (long long)((tv.tv_sec) * 1000 + (tv.tv_usec) / 1000);
#endif

    fprintf(pLog, "===========================[%d.%d.%d, %d.%d.%d %lld]%s:%d,%s:===========================\n%s",
            tptr->tm_year + 1900, tptr->tm_mon + 1,
            tptr->tm_mday, tptr->tm_hour, tptr->tm_min,
            tptr->tm_sec, ms, file, pos, func, header);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(pLog, fmt, ap);
    fprintf(pLog, "\n\n");
    va_end(ap);

    va_start(ap, fmt);
    vprintf(fmt, ap);
    printf("\n\n");
    va_end(ap);

    fclose(pLog);
}

int env_int(const char *name, int defval) {
    const char *v = getenv(name);
    if (!v || !*v) return defval;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return defval;
    return (int)n;
}

void load_env_defaults() {
    static int loaded = 0;
    if (loaded) return;
    loaded = 1;
    gDefaultCpuIntervalMs = env_int("PLUA_CPU_INTERVAL_MS", DEFAULT_CPU_SAMPLE_ITER_MS);
    if (gDefaultCpuIntervalMs <= 0) gDefaultCpuIntervalMs = DEFAULT_CPU_SAMPLE_ITER_MS;
    gDefaultCpuHookCount = env_int("PLUA_CPU_HOOK_COUNT", DEFAULT_CPU_HOOK_COUNT);
    if (gDefaultCpuHookCount <= 0) gDefaultCpuHookCount = DEFAULT_CPU_HOOK_COUNT;
    gDefaultMemProfileRate = env_int("PLUA_MEM_RATE", DEFAULT_MEM_PROFILE_RATE);
    if (gDefaultMemProfileRate <= 0) gDefaultMemProfileRate = DEFAULT_MEM_PROFILE_RATE;
    const char *backend = getenv("PLUA_CPU_BACKEND");
    if (backend && (strcmp(backend, "count") == 0 || strcmp(backend, "maskcount") == 0)) {
        gForceCountBackend = 1;
    }
    const char *tc = getenv("PLUA_THREAD_CHECK");
    if (tc && (strcmp(tc, "0") == 0 || strcmp(tc, "off") == 0 || strcmp(tc, "false") == 0)) {
        gThreadCheck = 0;
    }
    const char *bs = getenv("PLUA_BOUNDARY_SNAPSHOTS");
    if (bs && (strcmp(bs, "0") == 0 || strcmp(bs, "off") == 0 || strcmp(bs, "false") == 0)) {
        gBoundarySnapshots = 0;
    }
    const char *vb = getenv("PLUA_VERBOSE");
    if (vb && *vb && strcmp(vb, "0") != 0 && strcmp(vb, "off") != 0 && strcmp(vb, "false") != 0) {
        gVerbose = 1;
    }
    ensure_default_ignore();
    ensure_runtime_guards();
}

void ensure_default_ignore() {
    // An explicit ignore_names = {} from set_config means "ignore nothing".
    if (gIgnoreNamesExplicit) return;
    if (!gIgnoreNames.empty()) return;
    for (int i = 0; i < kDefaultIgnoreNameCount; i++) {
        gIgnoreNames.push_back(kDefaultIgnoreNames[i]);
    }
}

unsigned long plua_thread_id() {
#if defined(PLUA_WINDOWS)
    return (unsigned long)GetCurrentThreadId();
#else
    return (unsigned long)pthread_self();
#endif
}

bool plua_check_thread() {
    if (!gThreadCheck) return true;
    unsigned long id = plua_thread_id();
    int expected = 0;
    if (gOwnerThreadSet.compare_exchange_strong(expected, 1, std::memory_order_relaxed)) {
        gOwnerThreadId.store(id, std::memory_order_relaxed);
        return true;
    }
    if (gOwnerThreadId.load(std::memory_order_relaxed) != id) {
        gThreadMisuse.store(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool plua_is_owner_thread() {
    // Unlike plua_check_thread, never claims ownership for the calling thread.
    if (!gThreadCheck) return true;
    if (gOwnerThreadSet.load(std::memory_order_relaxed) == 0) return true;
    return gOwnerThreadId.load(std::memory_order_relaxed) == plua_thread_id();
}

void plua_note_thread_misuse() {
    gThreadMisuse.store(1, std::memory_order_relaxed);
}

bool plua_push_thread_error(lua_State *L, const char *what) {
    if (plua_check_thread()) return false;
    lua_pushinteger(L, -1);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "pLua is not thread-safe; %s must run on the same OS thread that first used the profiler",
             what ? what : "this API");
    lua_pushstring(L, buf);
    return true;
}

static void track_fd(int fd) {
    if (fd < 0) return;
    if (gTrackedFdCount < kMaxTrackedFds) {
        gTrackedFds[gTrackedFdCount++] = fd;
    }
}

static void untrack_fd(int fd) {
    if (fd < 0) return;
    for (int i = 0; i < gTrackedFdCount; i++) {
        if (gTrackedFds[i] == fd) {
            gTrackedFds[i] = gTrackedFds[--gTrackedFdCount];
            return;
        }
    }
}

int plua_open_profile(const char *path) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_BINARY, 0666);
    if (fd >= 0) track_fd(fd);
    return fd;
}

void plua_close_profile(int *fd) {
    if (!fd || *fd < 0) return;
    untrack_fd(*fd);
    close(*fd);
    *fd = -1;
}

#if !defined(PLUA_WINDOWS)
static void atfork_child() {
    // Async-signal-style constraints: close inherited profile FDs and bump
    // the generation so inherited sessions refuse to write. No Lua APIs,
    // allocations, or container mutations.
    gForkGen++;
#if defined(PLUA_HAS_TICK_TIMER)
    gCpuTicks.store(0, std::memory_order_relaxed);
    gCpuOwner = NULL;
    gCpuSnapshot.depth = 0;
    gTickTimerUsers = 0;
    gTickIntervalMs = 0;
#endif
#if defined(PLUA_HAS_POSIX_PROF)
    struct itimerval timer;
    memset(&timer, 0, sizeof(timer));
    setitimer(ITIMER_PROF, &timer, NULL);
#endif
    for (int i = 0; i < gTrackedFdCount; i++) {
        if (gTrackedFds[i] >= 0) {
            close(gTrackedFds[i]);
        }
    }
    gTrackedFdCount = 0;
}
#endif

void ensure_runtime_guards() {
    int expected = 0;
    if (!gGuardsReady.compare_exchange_strong(expected, 1, std::memory_order_relaxed)) {
        return;
    }
#if !defined(PLUA_WINDOWS)
    pthread_atfork(NULL, NULL, atfork_child);
#endif
}

void isolate_if_stale(ProfilerSession *s) {
    if (!s || s->forkGen == gForkGen) return;
    s->cpuData.fd = -1;
    s->memData.alloc_size_fd = -1;
    s->memData.usage_fd = -1;
    s->cpuRunning = false;
    s->memRunning = false;
    s->useSigprof = false;
    s->pendingCpuSample.store(false, std::memory_order_relaxed);
    s->pendingMemSample.store(false, std::memory_order_relaxed);
#if defined(PLUA_HAS_TICK_TIMER)
    forget_cpu_owner(s);
#endif
    if (s->L && s->memData.oldAlloc) {
        lua_setallocf(s->L, s->memData.oldAlloc, s->memData.oldAllocUd);
        s->memData.oldAlloc = NULL;
        s->memData.oldAllocUd = NULL;
    }
    if (s->L) {
        lua_sethook(s->L, 0, 0, 0);
    }
    clear_cpu_samples(s);
    free_mem_maps(s);
    clear_string_tables(s);
    s->forkGen = gForkGen;
}

bool plua_backend_is_tick(const char *b) {
    return b && (strcmp(b, "sigprof") == 0 || strcmp(b, "timer") == 0);
}

uint32_t plua_cpu_backend_id(const ProfilerSession *s) {
    // Prefer the backend recorded when sampling started: stop/close/exit clear
    // useSigprof before the final flush, which used to relabel SIGPROF/timer
    // profiles as count.
    if (s && s->cpuBackendId != 0) return s->cpuBackendId;
    if (!s || !s->useSigprof) return PLUA_BACKEND_COUNT;
#if defined(PLUA_WINDOWS)
    return PLUA_BACKEND_TIMER;
#else
    return PLUA_BACKEND_SIGPROF;
#endif
}

const char *plua_cpu_backend_name(const ProfilerSession *s, bool running) {
    if (running && s) {
        if (s->useSigprof) {
#if defined(PLUA_WINDOWS)
            return "timer";
#else
            return "sigprof";
#endif
        }
        return "count";
    }
    if (gForceCountBackend) return "count";
#if defined(PLUA_WINDOWS)
    return "timer";
#else
    return "sigprof";
#endif
}
