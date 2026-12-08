// Repeatable pLua overhead benchmark: baseline vs count vs tick-timer backends
// on idle, deep-stack, and call-heavy Lua workloads. Not a CI pass/fail test.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
int luaopen_libplua(lua_State *L);
}

static lua_State *make_state() {
    lua_State *L = luaL_newstate();
    if (!L) return NULL;
    luaL_openlibs(L);
    luaL_requiref(L, "libplua", luaopen_libplua, 1);
    lua_pop(L, 1);
    return L;
}

static void run(lua_State *L, const char *code) {
    if (luaL_dostring(L, code) != LUA_OK) {
        std::cerr << lua_tostring(L, -1) << std::endl;
        std::exit(1);
    }
}

static double time_s(lua_State *L, const char *code, int repeats) {
    std::vector<double> samples;
    samples.reserve(repeats);
    for (int i = 0; i < repeats; i++) {
        auto t0 = std::chrono::steady_clock::now();
        run(L, code);
        auto t1 = std::chrono::steady_clock::now();
        samples.push_back(std::chrono::duration<double>(t1 - t0).count());
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

static const char *kIdle =
    "do local n=0; for i=1,8000000 do n=n+i end; idle_sink=n end";
static const char *kDeep =
    "do\n"
    "  local function leaf()\n"
    "    local n=0; for i=1,400000 do n=n+i end; return n\n"
    "  end\n"
    "  local f = leaf\n"
    "  for d=1,40 do\n"
    "    local inner=f\n"
    "    f=function() return inner() end\n"
    "  end\n"
    "  deep_sink=f()\n"
    "end";
static const char *kCalls =
    "do\n"
    "  local function inc(x) return x+1 end\n"
    "  local n=0; for i=1,600000 do n=inc(n) end; call_sink=n\n"
    "end";

int main(int argc, char **argv) {
    int repeats = 3;
    if (argc > 1) repeats = std::max(1, atoi(argv[1]));

    struct Work { const char *name; const char *code; } works[] = {
        {"idle", kIdle},
        {"deep_stack", kDeep},
        {"call_heavy", kCalls},
    };
    struct Mode { const char *name; const char *setup; bool profile; } modes[] = {
        {"baseline", "local p=require('libplua')", false},
        {"count", "local p=require('libplua'); p.set_config{cpu_backend='count',cpu_hook_count=1000,boundary_snapshots=true}", true},
        {"tick", "local p=require('libplua'); p.set_config{cpu_backend='sigprof',cpu_interval_ms=10,cpu_hook_count=1000,boundary_snapshots=true}", true},
        {"tick_nobnd", "local p=require('libplua'); p.set_config{cpu_backend='sigprof',cpu_interval_ms=10,cpu_hook_count=1000,boundary_snapshots=false}", true},
    };

    std::printf("pLua overhead bench  repeats=%d  (median wall seconds)\n", repeats);
    std::printf("%-12s %-10s %10s %10s\n", "workload", "mode", "seconds", "x baseline");
    for (const auto &w : works) {
        double base = 0;
        for (const auto &m : modes) {
            lua_State *L = make_state();
            if (!L) return 1;
            run(L, m.setup);
            if (m.profile) run(L, "require('libplua').start(0, 'overhead_tmp.pro')");
            // Warm up once so closures in deep_stack are built outside the timed window
            // for fairness... actually deep_stack builds closures each run; that's OK
            // and is part of the workload.
            double s = time_s(L, w.code, repeats);
            if (m.profile) run(L, "require('libplua').stop(); require('libplua').close()");
            lua_close(L);
            std::remove("overhead_tmp.pro");
            if (base == 0 && !m.profile) base = s;
            double ratio = (base > 0) ? s / base : 0;
            std::printf("%-12s %-10s %10.4f %10.2f\n", w.name, m.name, s, ratio);
        }
    }
    std::printf("tick = SIGPROF or Windows process-CPU timer (call/return snapshots on).\n");
    std::printf("tick_nobnd = same tick backend with boundary_snapshots=false (no C-boundary snapshots).\n");
    std::printf("Numbers are machine-specific; re-run ./bin/overhead_bench to refresh.\n");
    return 0;
}
