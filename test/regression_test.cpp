// Regression tests for the backlog fixed after 3334d55:
//  - CPU header backend survives stop()/close()/lua_close (recorded backend)
//  - memory realloc accounting (shrink live, unsampled/sampled growth, free
//    before deferred stack capture)
//  - stacks deeper than 64 frames keep the leaf
//  - dump/rotate/stop report write failures and keep samples
//  - injected lrealstopmem flushes without a later allocation
//  - ignore_names = {} clears the default ignore list
//  - boundary_snapshots opt-out
//  - owner-thread misuse from a second OS thread
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "plua_internal.h"

extern "C" {
int luaopen_libplua(lua_State *L);
int lrealstopmem(lua_State *L);
}

#define CHECK(c) do { if (!(c)) { std::cerr << "CHECK failed: " #c << " at " << __FILE__ << ":" << __LINE__ << '\n'; std::exit(1); } } while (0)

static uint32_t u32(const std::vector<unsigned char> &d, size_t pos) {
    CHECK(pos + 4 <= d.size());
    return (uint32_t)d[pos] | ((uint32_t)d[pos + 1] << 8) | ((uint32_t)d[pos + 2] << 16) | ((uint32_t)d[pos + 3] << 24);
}

struct Sample { int count; std::vector<int> stack; };
struct Profile {
    uint32_t version = 0, kind = 0, backend = 0;
    std::map<int, std::string> names;
    std::vector<Sample> samples;
    long total = 0;
    std::string leaf(const Sample &s) const { return names.at(s.stack.back()); }
    std::string root(const Sample &s) const { return names.at(s.stack.front()); }
    long count_leaf(const std::string &needle) const {
        long n = 0;
        for (const auto &s : samples) if (leaf(s).find(needle) != std::string::npos) n += s.count;
        return n;
    }
    bool any_frame(const std::string &needle) const {
        for (const auto &kv : names) if (kv.second.find(needle) != std::string::npos) return true;
        return false;
    }
};

static bool read_bytes(const char *path, std::vector<unsigned char> &d) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    d.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return true;
}

static Profile read_profile(const char *path) {
    std::vector<unsigned char> d;
    CHECK(read_bytes(path, d));
    CHECK(d.size() >= 28 && u32(d, 0) == 0x41554C50);
    Profile p;
    p.version = u32(d, 4);
    CHECK(p.version == 2);
    p.kind = u32(d, 8);
    p.backend = u32(d, 12);
    size_t header = 24;
    size_t end = d.size() - 4;
    unsigned names = u32(d, end);
    for (unsigned i = 0; i < names; ++i) {
        end -= 4; int id = (int)u32(d, end);
        end -= 4; unsigned len = u32(d, end);
        CHECK(end >= len + header); end -= len;
        p.names[id] = std::string((const char *)&d[end], len);
    }
    CHECK((end - header) % 264 == 0);
    for (size_t pos = header; pos < end; pos += 264) {
        Sample s; s.count = (int)u32(d, pos);
        unsigned depth = u32(d, pos + 4);
        CHECK(depth > 0 && depth <= 64 && s.count > 0);
        for (unsigned i = 0; i < depth; ++i) {
            int id = (int)u32(d, pos + 8 + i * 4);
            CHECK(p.names.count(id));
            s.stack.push_back(id);
        }
        p.total += s.count;
        p.samples.push_back(s);
    }
    return p;
}

static long file_size(const char *path) {
    std::vector<unsigned char> d;
    if (!read_bytes(path, d)) return -1;
    return (long)d.size();
}

static void run(lua_State *L, const char *code) {
    int rc = luaL_dostring(L, code);
    if (rc != LUA_OK) std::cerr << lua_tostring(L, -1) << '\n';
    CHECK(rc == LUA_OK);
}

static lua_State *state() {
    lua_State *L = luaL_newstate();
    CHECK(L);
    luaL_openlibs(L);
    luaL_requiref(L, "libplua", luaopen_libplua, 1);
    lua_pop(L, 1);
    return L;
}

static long lua_int(lua_State *L, const char *expr) {
    std::string code = std::string("REG_RESULT = (") + expr + ")";
    run(L, code.c_str());
    lua_getglobal(L, "REG_RESULT");
    long v = (long)lua_tointeger(L, -1);
    lua_pop(L, 1);
    return v;
}

static const char *kWork =
    "local function reg_leaf() local n=0 for i=1,1500000 do n=n+i end return n end\n"
    "for i=1,4 do reg_leaf() end\n";

// ---- 1. backend header ----
static void test_backend_header() {
    std::cout << "[Regression] CPU header backend after dump/stop/close..." << std::endl;
    const uint32_t tickBackend =
#if defined(PLUA_WINDOWS)
        PLUA_BACKEND_TIMER;
#else
        PLUA_BACKEND_SIGPROF;
#endif
    // mid-run dump
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='sigprof'}");
        std::remove("reg_dump.pro");
        run(L, "assert(p.start(0,'reg_dump.pro')==0)");
        run(L, kWork);
        run(L, "assert(p.dump()==0)");
        CHECK(read_profile("reg_dump.pro").backend == tickBackend);
        lua_close(L); // exit finalization rewrites the file
        Profile p = read_profile("reg_dump.pro");
        CHECK(p.backend == tickBackend);
        std::remove("reg_dump.pro");
    }
    // explicit stop
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='sigprof'}");
        std::remove("reg_stop.pro");
        run(L, "assert(p.start(0,'reg_stop.pro')==0)");
        run(L, kWork);
        run(L, "assert(p.stop()==0)");
        CHECK(read_profile("reg_stop.pro").backend == tickBackend);
        run(L, "assert(p.close()==0)");
        CHECK(read_profile("reg_stop.pro").backend == tickBackend);
        lua_close(L);
        CHECK(read_profile("reg_stop.pro").backend == tickBackend);
        std::remove("reg_stop.pro");
    }
    // no stop: lua_close finalizes
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='sigprof'}");
        std::remove("reg_close.pro");
        run(L, "assert(p.start(0,'reg_close.pro')==0)");
        run(L, kWork);
        lua_close(L);
        CHECK(read_profile("reg_close.pro").backend == tickBackend);
        std::remove("reg_close.pro");
    }
    // sample-limit auto stop
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='sigprof'}");
        std::remove("reg_limit.pro");
        run(L, "assert(p.start(1,'reg_limit.pro')==0)");
        run(L, kWork);
        run(L, kWork);
        CHECK(lua_int(L, "p.status().cpu_running") == 0);
        lua_close(L);
        CHECK(read_profile("reg_limit.pro").backend == tickBackend);
        std::remove("reg_limit.pro");
    }
    // forced count backend stays count
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='count',cpu_hook_count=500}");
        std::remove("reg_count.pro");
        run(L, "assert(p.start(0,'reg_count.pro')==0)");
        run(L, kWork);
        run(L, "assert(p.stop()==0)");
        lua_close(L);
        CHECK(read_profile("reg_count.pro").backend == PLUA_BACKEND_COUNT);
        std::remove("reg_count.pro");
    }
    // restart with a different backend records the new one
    {
        lua_State *L = state();
        run(L, "p=require('libplua'); p.set_config{cpu_backend='sigprof'}");
        run(L, "assert(p.start(0,'reg_re1.pro')==0)");
        run(L, kWork);
        run(L, "assert(p.stop()==0)");
        run(L, "p.set_config{cpu_backend='count',cpu_hook_count=500}; assert(p.start(0,'reg_re2.pro')==0)");
        run(L, kWork);
        run(L, "assert(p.stop()==0)");
        lua_close(L);
        CHECK(read_profile("reg_re1.pro").backend == tickBackend);
        CHECK(read_profile("reg_re2.pro").backend == PLUA_BACKEND_COUNT);
        std::remove("reg_re1.pro");
        std::remove("reg_re2.pro");
    }
    std::cout << "  -> backend header OK (tick backend id " << tickBackend << ")" << std::endl;
}

// ---- 2. memory realloc accounting ----
static void test_mem_realloc() {
    std::cout << "[Regression] memory realloc accounting..." << std::endl;
    struct Case { const char *name; long alloc; long usage; };
    // Each case: sampled 100000-byte block, then realloc, optional free.
    // Expected sampled-object counts.
    const char *modes[] = {"shrink_live", "shrink_free", "grow_unsampled_free", "grow_sampled_live", "free_before_hook"};
    for (const char *mode : modes) {
        lua_State *L = state();
        std::remove("reg_ma_ALLOC_SIZE.pro");
        std::remove("reg_ma_USAGE.pro");
        run(L, "p=require('libplua'); assert(p.start_mem(0,'reg_ma.pro')==0)");
        void *ud = NULL;
        lua_Alloc A = lua_getallocf(L, &ud);
        ProfilerSession *s = get_session(L, false);
        CHECK(s != NULL);
        auto hook = [&]() { run(L, "local reg_hook_tick = 1"); };
        s->memData.nextSample = 0;
        void *p = A(ud, NULL, 0, 100000);
        CHECK(p != NULL);
        long expAlloc = 1, expUsage = 0;
        if (std::strcmp(mode, "shrink_live") == 0) {
            hook();
            p = A(ud, p, 100000, 50000);
            expUsage = 1;
        } else if (std::strcmp(mode, "shrink_free") == 0) {
            hook();
            p = A(ud, p, 100000, 50000);
            p = A(ud, p, 50000, 0);
        } else if (std::strcmp(mode, "grow_unsampled_free") == 0) {
            hook();
            s->memData.nextSample = (ssize_t)1 << 40;
            p = A(ud, p, 100000, 100016);
            p = A(ud, p, 100016, 0);
        } else if (std::strcmp(mode, "grow_sampled_live") == 0) {
            hook();
            s->memData.nextSample = 0;
            p = A(ud, p, 100000, 300000);
            hook();
            expUsage = 1;
        } else if (std::strcmp(mode, "free_before_hook") == 0) {
            p = A(ud, p, 100000, 0);
            hook();
        }
        run(L, "assert(p.stop_mem()==0)");
        Profile a = read_profile("reg_ma_ALLOC_SIZE.pro");
        Profile u = read_profile("reg_ma_USAGE.pro");
        if (a.total != expAlloc || u.total != expUsage) {
            std::cerr << "mode " << mode << ": alloc=" << a.total << " (want " << expAlloc
                      << ") usage=" << u.total << " (want " << expUsage << ")\n";
            CHECK(false);
        }
        lua_close(L);
    }
    std::remove("reg_ma_ALLOC_SIZE.pro");
    std::remove("reg_ma_USAGE.pro");
    std::cout << "  -> realloc accounting OK" << std::endl;
}

// ---- 3. deep stacks keep the leaf ----
static void run_named(lua_State *L, const char *code, const char *name) {
    int rc = luaL_loadbuffer(L, code, std::strlen(code), name);
    if (rc == LUA_OK) rc = lua_pcall(L, 0, 0, 0);
    if (rc != LUA_OK) std::cerr << lua_tostring(L, -1) << '\n';
    CHECK(rc == LUA_OK);
}

static void test_deep_stack() {
    std::cout << "[Regression] deep stack keeps leaf frame..." << std::endl;
    lua_State *L = state();
    std::remove("reg_deep.pro");
    run_named(L,
        "p=require('libplua'); p.set_config{cpu_backend='count',cpu_hook_count=200}\n"
        "local function reg_leafdeep() local n=0 for i=1,4000 do n=n+i end return n end\n"
        "local function reg_rec(k) if k==0 then return reg_leafdeep() end local r=reg_rec(k-1) return r end\n"
        "assert(p.start(0,'reg_deep.pro')==0)\n"
        "reg_rec(120)\n"
        "assert(p.stop()==0)\n", "@reg_deep.lua");
    Profile p = read_profile("reg_deep.pro");
    CHECK(p.count_leaf("reg_deep.lua:2>") > 0);
    bool truncated = false;
    for (const auto &s : p.samples) {
        CHECK(s.stack.size() <= 64);
        if (p.leaf(s).find("reg_deep.lua:2>") != std::string::npos) {
            CHECK(s.stack.size() == 64);
            // Root-first order among retained frames: ancestors near the root
            // were dropped, so the first stored frame is a reg_rec frame.
            CHECK(p.root(s).find("reg_rec") != std::string::npos);
            truncated = true;
        }
    }
    CHECK(truncated);
    // Shallow stack keeps root-first order with the main chunk at the root.
    std::remove("reg_shallow.pro");
    run(L,
        "local function reg_shallow_leaf() local n=0 for i=1,400000 do n=n+i end return n end\n"
        "assert(p.start(0,'reg_shallow.pro')==0)\n"
        "reg_shallow_leaf()\n"
        "assert(p.stop()==0)\n");
    Profile q = read_profile("reg_shallow.pro");
    bool found = false;
    for (const auto &s : q.samples) {
        if (q.leaf(s).find("reg_shallow_leaf") != std::string::npos) {
            CHECK(q.root(s).find("main chunk") != std::string::npos);
            found = true;
        }
    }
    CHECK(found);
    lua_close(L);
    std::remove("reg_deep.pro");
    std::remove("reg_shallow.pro");
    std::cout << "  -> deep stack leaf OK" << std::endl;
}

// ---- 4. write failures ----
#if !defined(_WIN32)
static void test_write_failures() {
    std::cout << "[Regression] dump/rotate/stop write failures..." << std::endl;
    if (geteuid() == 0) {
        std::cout << "  -> skipped (running as root; directory permissions do not block writes)" << std::endl;
        return;
    }
    lua_State *L = state();
    std::remove("reg_rot.pro");
    std::remove("reg_rot.1.pro");
    run(L, "p=require('libplua'); p.set_config{cpu_backend='count',cpu_hook_count=100}");
    run(L, "assert(p.start(0,'reg_rot.pro')==0)");
    run(L, kWork);
    long samples = lua_int(L, "p.status().cpu_samples");
    CHECK(samples > 0);
    // Make the rotated destination a directory so it cannot be replaced.
    CHECK(mkdir("reg_rot.1.pro", 0755) == 0);
    CHECK(lua_int(L, "(p.dump{rotate=true})") == -1);
    CHECK(lua_int(L, "p.status().cpu_rotate") == 0);
    CHECK(lua_int(L, "p.status().cpu_samples") == samples);
    CHECK(rmdir("reg_rot.1.pro") == 0);
    run(L, "assert(p.dump{rotate=true}==0)");
    CHECK(lua_int(L, "p.status().cpu_rotate") == 1);
    CHECK(lua_int(L, "p.status().cpu_samples") == 0);
    CHECK(file_size("reg_rot.1.pro") > 24);

    // stop() failure keeps samples and path; dump() retries successfully.
    run(L, kWork);
    samples = lua_int(L, "p.status().cpu_samples");
    CHECK(samples > 0);
    std::remove("reg_rot.pro");
    CHECK(mkdir("reg_rot.pro", 0755) == 0);
    CHECK(lua_int(L, "(p.stop())") == -1);
    CHECK(lua_int(L, "p.status().cpu_samples") == samples);
    run(L, "assert(p.status().cpu_output == 'reg_rot.pro')");
    CHECK(rmdir("reg_rot.pro") == 0);
    run(L, "assert(p.dump()==0)");
    CHECK(file_size("reg_rot.pro") > 24);
    CHECK(read_profile("reg_rot.pro").total == samples);

    // dump() failure on the base path returns an error too.
    std::remove("reg_rot.pro");
    CHECK(mkdir("reg_rot.pro", 0755) == 0);
    CHECK(lua_int(L, "(p.dump())") == -1);
    CHECK(rmdir("reg_rot.pro") == 0);
    run(L, "assert(p.close()==0)");
    lua_close(L);
    std::remove("reg_rot.pro");
    std::remove("reg_rot.1.pro");
    std::cout << "  -> write failure reporting OK" << std::endl;
}
#endif

// ---- 5. injected memory stop ----
static void test_injected_mem_stop() {
    std::cout << "[Regression] injected lrealstopmem flushes promptly..." << std::endl;
    lua_State *L = state();
    std::remove("reg_ms_ALLOC_SIZE.pro");
    std::remove("reg_ms_USAGE.pro");
    run(L, "p=require('libplua'); p.set_config{mem_rate=4096}; assert(p.start_mem(0,'reg_ms.pro')==0)\n"
           "reg_holder={} for i=1,5000 do reg_holder[i]={i,tostring(i)} end");
    CHECK(lrealstopmem(L) == 0);
    CHECK(file_size("reg_ms_ALLOC_SIZE.pro") > 24);
    CHECK(file_size("reg_ms_USAGE.pro") > 24);
    CHECK(lua_int(L, "p.status().mem_running") == 0);
    lua_close(L);

    // Injected from another OS thread: only flags the stop (no Lua access from
    // that thread); the owner VM thread finalizes at its next hook.
    L = state();
    std::remove("reg_ms_ALLOC_SIZE.pro");
    std::remove("reg_ms_USAGE.pro");
    run(L, "p=require('libplua'); p.set_config{mem_rate=4096,cpu_backend='count',cpu_hook_count=50}; assert(p.start_mem(0,'reg_ms.pro')==0)\n"
           "assert(p.start(0,'reg_ms_cpu.pro')==0)\n"
           "reg_holder={} for i=1,5000 do reg_holder[i]={i,tostring(i)} end");
    std::thread t([&]() { lrealstopmem(L); });
    t.join();
    ProfilerSession *s = get_session(L, false);
    CHECK(s && s->pendingMemStop.load() && !s->memRunning);
    run(L, "local n=0 for i=1,100000 do n=n+i end"); // CPU count hooks run SessionHook
    CHECK(file_size("reg_ms_ALLOC_SIZE.pro") > 24);
    CHECK(lua_int(L, "p.status().mem_running") == 0);
    run(L, "p.stop()");
    lua_close(L);
    std::remove("reg_ms_ALLOC_SIZE.pro");
    std::remove("reg_ms_USAGE.pro");
    std::remove("reg_ms_cpu.pro");
    std::cout << "  -> injected memory stop OK" << std::endl;
}

// ---- 7. ignore_names = {} ----
static void test_ignore_empty() {
    std::cout << "[Regression] ignore_names = {} clears defaults..." << std::endl;
    lua_State *L = state();
    CHECK(lua_int(L, "#require('libplua').get_config().ignore_names") == 9);
    run(L, "require('libplua').set_config{ignore_names={}}");
    CHECK(lua_int(L, "#require('libplua').get_config().ignore_names") == 0);
    // Defaults must stay cleared when a profile starts (init_ignore_names).
    std::remove("reg_ign.pro");
    run(L,
        "p=require('libplua')\n"
        "p.set_config{cpu_backend='count',cpu_hook_count=50}\n"
        "function reg_via_pcall()\n"
        "  local function reg_pcall_inner() local n=0 for i=1,300000 do n=n+i end return n end\n"
        "  return reg_pcall_inner()\n"
        "end\n"
        "assert(p.start(0,'reg_ign.pro')==0)\n"
        "for i=1,5 do pcall(reg_via_pcall) end\n");
    // The session copied the (explicitly empty) list at start.
    ProfilerSession *s = get_session(L, false);
    CHECK(s != NULL);
    CHECK(s->ignoreCount == 0);
    run(L, "assert(p.stop()==0)");
    // A non-empty explicit list still applies to a fresh session.
    run(L, "p.set_config{ignore_names={\"global 'reg_via_pcall'\", \"function 'reg_via_pcall'\"}}; assert(p.close()==0)");
    CHECK(lua_int(L, "#p.get_config().ignore_names") == 2);
    std::remove("reg_ign.pro");
    run(L, "assert(p.start(0,'reg_ign.pro')==0)");
    s = get_session(L, false);
    CHECK(s != NULL && s->ignoreCount == 2);
    run(L, "for i=1,5 do reg_via_pcall() end; assert(p.stop()==0)");
    lua_close(L);
    std::remove("reg_ign.pro");
    std::cout << "  -> ignore_names explicit empty OK" << std::endl;
}

// ---- 8. boundary snapshot opt-out ----
static void test_boundary_optout() {
    std::cout << "[Regression] boundary_snapshots opt-out..." << std::endl;
    lua_State *L = state();
    CHECK(lua_int(L, "require('libplua').get_config().boundary_snapshots and 1 or 0") == 1);
    run(L, "require('libplua').set_config{boundary_snapshots=false, cpu_backend='sigprof'}");
    CHECK(lua_int(L, "require('libplua').get_config().boundary_snapshots and 1 or 0") == 0);
    std::remove("reg_nb.pro");
    run(L, "p=require('libplua'); assert(p.start(0,'reg_nb.pro')==0)");
    ProfilerSession *s = get_session(L, false);
    CHECK(s != NULL);
    int mask = lua_gethookmask(L);
    CHECK((mask & (LUA_MASKCALL | LUA_MASKRET)) == 0);
    CHECK(cpu_boundary_mask(s) == 0);
    run(L, kWork);
    run(L, "assert(p.stop()==0)");
    CHECK(file_size("reg_nb.pro") > 24);
    run(L, "p.set_config{boundary_snapshots=true}; assert(p.start(0,'reg_nb.pro')==0)");
    mask = lua_gethookmask(L);
    ProfilerSession *s2 = get_session(L, false);
    if (s2 && s2->useSigprof) {
        CHECK((mask & (LUA_MASKCALL | LUA_MASKRET)) == (LUA_MASKCALL | LUA_MASKRET));
    }
    run(L, "assert(p.stop()==0)");
    lua_close(L);
    std::remove("reg_nb.pro");
    std::cout << "  -> boundary opt-out OK" << std::endl;
}

// ---- 9. two-thread misuse ----
static void test_two_thread_misuse() {
    std::cout << "[Regression] owner-thread misuse detection..." << std::endl;
    lua_State *L = state();
    run(L, "p=require('libplua'); p.set_config{thread_check=true}; assert(p.start(0,'reg_thr.pro')==0)");
    int rc = 0;
    std::string err;
    std::thread t([&]() {
        lua_getglobal(L, "p");
        lua_getfield(L, -1, "stop");
        rc = lua_pcall(L, 0, 2, 0);
        if (lua_isstring(L, -1)) err = lua_tostring(L, -1);
        lua_settop(L, 0);
    });
    t.join();
    CHECK(rc == LUA_OK);
    CHECK(err.find("not thread-safe") != std::string::npos);
    CHECK(lua_int(L, "p.status().cpu_running and 1 or 0") == 1); // not stopped by the other thread
    CHECK(lua_int(L, "p.status().thread_misuse and 1 or 0") == 1);
    run(L, kWork);
    run(L, "assert(p.stop()==0)");
    lua_close(L);
    std::remove("reg_thr.pro");
    std::cout << "  -> two-thread misuse OK" << std::endl;
}

int main() {
    test_backend_header();
    test_mem_realloc();
    test_deep_stack();
#if !defined(_WIN32)
    test_write_failures();
#endif
    test_injected_mem_stop();
    test_ignore_empty();
    test_boundary_optout();
    test_two_thread_misuse();
    std::remove("plua.log");
    std::cout << "[Regression] all regression tests passed" << std::endl;
    return 0;
}
