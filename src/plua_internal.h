#ifndef PLUA_INTERNAL_H
#define PLUA_INTERNAL_H

#include <string>
#include <vector>
#include <map>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include <errno.h>
#include <unordered_map>
#include <algorithm>
#include <atomic>
#include <limits.h>
#include <math.h>

#if defined(_WIN32)
#  define PLUA_WINDOWS 1
#  define PLUA_HAS_TICK_TIMER 1
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#  ifndef _SSIZE_T_DEFINED
#    include <BaseTsd.h>
     typedef SSIZE_T ssize_t;
#    define _SSIZE_T_DEFINED
#  endif
#  include <io.h>
#  include <fcntl.h>
#  include <sys/types.h>
#  include <sys/stat.h>
#  define open _open
#  define close _close
#  define write _write
#  define O_CREAT _O_CREAT
#  define O_WRONLY _O_WRONLY
#  define O_TRUNC _O_TRUNC
#  define O_BINARY _O_BINARY
#  ifndef S_IRUSR
#    define S_IRUSR _S_IREAD
#    define S_IWUSR _S_IWRITE
#  endif
#else
#  include <sys/time.h>
#  include <signal.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <pthread.h>
#  define PLUA_HAS_POSIX_PROF 1
#  define PLUA_HAS_TICK_TIMER 1
#endif

#ifndef O_BINARY
#  define O_BINARY 0
#endif

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

#if LUA_VERSION_NUM < 502
#  error "pLua requires Lua 5.2 or newer (Lua 5.1 / LuaJIT are not supported by this build)"
#endif

const int open_debug = 0;

#define LLOG(...) if (open_debug) {llog("[DEBUG] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__);}
#define LERR(...) if (open_debug) {llog("[ERROR] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__);}

void llog(const char *header, const char *file, const char *func, int pos, const char *fmt, ...);

static const int MAX_FUNC_NAME_SIZE = 127;
static const int MAX_STACK_SIZE = 64;
static const int DEFAULT_CPU_SAMPLE_ITER_MS = 10;
static const int DEFAULT_CPU_HOOK_COUNT = 1000;
static const int DEFAULT_MEM_PROFILE_RATE = 524288;  // 512K
static const uint32_t PLUA_PRO_MAGIC = 0x41554C50; // 'PLUA' LE
static const uint32_t PLUA_PRO_VERSION = 2;

// v2 kind / backend identifiers written into the .pro header.
static const uint32_t PLUA_KIND_CPU = 1;
static const uint32_t PLUA_KIND_MEM_ALLOC = 2;
static const uint32_t PLUA_KIND_MEM_USAGE = 3;
static const uint32_t PLUA_BACKEND_SIGPROF = 1;
static const uint32_t PLUA_BACKEND_COUNT = 2;
static const uint32_t PLUA_BACKEND_TIMER = 3;     // Windows process-CPU timer
static const uint32_t PLUA_BACKEND_ALLOCATOR = 1; // memory sampling

extern const char *const kDefaultIgnoreNames[];
extern const int kDefaultIgnoreNameCount;

struct CallStack {
    int depth;
    int stack[MAX_STACK_SIZE];
};

struct CallStackHash {
    size_t operator()(const CallStack &cs) const {
        size_t hash = 0;
        for (int i = 0; i < cs.depth; i++) {
            int id = cs.stack[i];
            hash = (hash << 8) | (hash >> (8 * (sizeof(hash) - 1)));
            hash += (id * 31) + (id * 7) + (id * 3);
        }
        return hash;
    }
};

struct CallStackEqual {
    bool operator()(const CallStack &cs1, const CallStack &cs2) const {
        if (cs1.depth != cs2.depth) {
            return false;
        }
        return memcmp(cs1.stack, cs2.stack, sizeof(int) * cs1.depth) == 0;
    }
};

struct ProfileData {
    std::unordered_map<CallStack, int, CallStackHash, CallStackEqual> callstack;
    int total = 0;
    int fd = -1;
};

struct MemInfo {
    MemInfo() {}
    MemInfo(uint32_t a, uint32_t f) : allocs(a), frees(f) {}
    uint32_t allocs = 0;
    uint32_t frees = 0;
};

struct CallStackPointerHash {
    size_t operator()(CallStack *cs) const {
        size_t hash = 0;
        for (int i = 0; i < cs->depth; i++) {
            int id = cs->stack[i];
            hash = (hash << 8) | (hash >> (8 * (sizeof(hash) - 1)));
            hash += (id * 31) + (id * 7) + (id * 3);
        }
        return hash;
    }
};

struct CallStackPointerEqual {
    bool operator()(CallStack *cs1, CallStack *cs2) const {
        if (cs1->depth != cs2->depth) {
            return false;
        }
        return memcmp(cs1->stack, cs2->stack, sizeof(int) * cs1->depth) == 0;
    }
};

struct MemProfileData {
    std::unordered_map<CallStack *, MemInfo, CallStackPointerHash, CallStackPointerEqual> callstack;
    std::unordered_map<void *, CallStack *> ptr2Callstack;
    int total = 0;
    lua_Alloc oldAlloc = NULL;
    void *oldAllocUd = NULL;
    ssize_t nextSample = 0;
    uint64_t rand = 0;
    int alloc_size_fd = -1;
    int usage_fd = -1;
    int is_in_hook = 0;
    void *hook_alloc_ptr = 0;
    size_t hook_alloc_sz = 0;
    // A sampled allocation whose stack has not been captured yet (deferred to
    // the next Lua hook). Track realloc/free of that block until then.
    bool hookSamplePending = false;
    bool hookSampleFreed = false;
    int allocDepth = 0;           // re-entrancy depth of my_lua_Alloc
};

struct ProfilerSession {
    lua_State *L = NULL;
    bool cpuRunning = false;
    bool memRunning = false;
    bool useSigprof = false; // tick-timer backend (POSIX SIGPROF or Windows timer)
    // Backend that collected this CPU profile (PLUA_BACKEND_*), kept after the
    // backend is stopped so stop/close/exit write the correct header.
    uint32_t cpuBackendId = 0;
    unsigned forkGen = 0;
    int ignoreCount = 0;

    int cpuSampleLimit = 0;       // 0 = unlimited (from duration seconds)
    int cpuIntervalMs = DEFAULT_CPU_SAMPLE_ITER_MS;
    int cpuHookCount = DEFAULT_CPU_HOOK_COUNT;
    int cpuRotateIndex = 0;
    bool cpuFlushed = false;
    std::string cpuFilename;
    ProfileData cpuData;

    int memSampleLimit = 0;
    int memProfileRate = DEFAULT_MEM_PROFILE_RATE;
    int memRotateIndex = 0;
    bool memFlushed = false;
    std::string memFilename;
    MemProfileData memData;

    std::unordered_map<std::string, int> string2Id;
    std::unordered_map<int, std::string> id2String;

    // Safe-context requests for count sampling and allocator-driven mem sampling.
    std::atomic<bool> pendingCpuSample{false};
    std::atomic<bool> pendingMemSample{false};
    // Injected memory stop (lrealstopmem) requested; finalize on the VM thread.
    std::atomic<bool> pendingMemStop{false};
};

// ---- globals (defined in plua_common.cpp) ----
extern std::map<lua_State *, ProfilerSession *> gSessions;
extern int gDefaultCpuIntervalMs;
extern int gDefaultCpuHookCount;
extern int gDefaultMemProfileRate;
extern int gForceCountBackend;
extern int gThreadCheck;
extern std::atomic<int> gThreadMisuse;
extern std::vector<std::string> gIgnoreNames;
extern int gIgnoreNamesExplicit;   // 1 = user set ignore_names (possibly empty)
extern int gBoundarySnapshots;     // 0 = no call/return boundary snapshots
extern int gVerbose;               // 1 = print "pLua flush ok" on success
extern unsigned gForkGen;

#if defined(PLUA_HAS_TICK_TIMER)
extern int gTickTimerUsers;
extern int gTickIntervalMs;
// The timer/signal callback never touches sessions, Lua, containers, or snapshots.
extern std::atomic<unsigned> gCpuTicks;
// Accessed only by the single VM/host thread, never by the timer callback.
extern ProfilerSession *gCpuOwner;
extern CallStack gCpuSnapshot;
#endif

// ---- common ----
int env_int(const char *name, int defval);
void load_env_defaults();
void ensure_default_ignore();
void ensure_runtime_guards();
unsigned long plua_thread_id();
bool plua_check_thread();
void plua_note_thread_misuse();
bool plua_push_thread_error(lua_State *L, const char *what);
bool plua_is_owner_thread();
void isolate_if_stale(ProfilerSession *s);
int plua_open_profile(const char *path);
void plua_close_profile(int *fd);
uint32_t plua_cpu_backend_id(const ProfilerSession *s);
const char *plua_cpu_backend_name(const ProfilerSession *s, bool running);
bool plua_backend_is_tick(const char *b);

// ---- session ----
ProfilerSession *get_session(lua_State *L, bool create);
void ensure_session_anchor(lua_State *L);
void detach_session_anchor(lua_State *L);
void destroy_session(ProfilerSession *s);
void release_session_if_idle(ProfilerSession *s);

// ---- stack ----
std::string get_funcname(lua_State *L, lua_Debug *ar);
void clear_string_tables(ProfilerSession *s);
void init_ignore_names(ProfilerSession *s);
void get_cur_callstack(ProfilerSession *s, CallStack &cs, bool returning = false);

// ---- io / dump ----
bool flush_file(int fd, const char *buf, size_t len);
bool write_pro_header_v2(int fd, uint32_t kind, uint32_t backend, uint32_t period, uint32_t hookCount);
bool flush_string_table(ProfilerSession *s, int fd);
std::string get_mem_filename(std::string path, const std::string &suffix);
std::string rotated_path(const std::string &path, int n);
bool write_cpu_profile(ProfilerSession *s, const std::string &path);
bool write_mem_profiles(ProfilerSession *s, const std::string &alloc_path, const std::string &usage_path);
void clear_cpu_samples(ProfilerSession *s);
void reset_mem_period_counters(ProfilerSession *s);
void free_mem_maps(ProfilerSession *s);
bool flush_cpu(ProfilerSession *s);
bool flush_mem(ProfilerSession *s);
int dump_session(ProfilerSession *s, bool rotate);
bool replace_profile_file(const std::string &tmp, const std::string &dst);

// ---- cpu ----
void take_cpu_sample(ProfilerSession *s);
#if defined(PLUA_HAS_TICK_TIMER)
void drain_cpu_ticks();
void forget_cpu_owner(ProfilerSession *s);
void snapshot_cpu_owner(ProfilerSession *s, bool returning);
#endif
void SessionHook(lua_State *L, lua_Debug *par);
void rearm_session_hook(ProfilerSession *s);
void request_hook(ProfilerSession *s, bool cpu, bool mem);
int start_cpu_backend(ProfilerSession *s);
void stop_cpu_backend(ProfilerSession *s);
int lrealstartsafe(lua_State *L);
int lrealstopsafe(lua_State *L);
extern "C" int lrealstart(lua_State *L, int second, const char *file);
extern "C" int lrealstop(lua_State *L);
extern "C" int lrealstartmem(lua_State *L, int count, const char *file);
extern "C" int lrealstopmem(lua_State *L);
extern "C" int lrealdump(lua_State *L);
extern "C" int lrealrotate(lua_State *L);

// ---- mem ----
uint64_t next_random(uint64_t rnd);
ssize_t gen_next_sample(ProfilerSession *s);
void take_mem_sample(ProfilerSession *s);
int lrealstartmemsafe(lua_State *L);
int lrealstopmemsafe(lua_State *L);
void maybe_finish_mem_stop(ProfilerSession *s);
int cpu_boundary_mask(const ProfilerSession *s);

#endif // PLUA_INTERNAL_H
