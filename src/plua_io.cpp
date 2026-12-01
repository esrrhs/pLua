#include "plua_internal.h"

bool flush_file(int fd, const char *buf, size_t len) {
    if (fd < 0) return false;
    while (len > 0) {
        int r = (int)write(fd, buf, (unsigned int)len);
        if (r < 0) {
            if (errno == EINTR) continue;
            LERR("write fail errno=%d", errno);
            return false;
        }
        if (r == 0) {
            LERR("write returned 0");
            return false;
        }
        buf += r;
        len -= (size_t)r;
    }
    return true;
}

bool write_pro_header_v2(int fd, uint32_t kind, uint32_t backend, uint32_t period, uint32_t hookCount) {
    uint32_t header[] = {PLUA_PRO_MAGIC, PLUA_PRO_VERSION, kind, backend, period, hookCount};
    return flush_file(fd, (const char *)header, sizeof(header));
}

bool flush_string_table(ProfilerSession *s, int fd) {
    int total_len = 0;
    for (auto iter = s->string2Id.begin(); iter != s->string2Id.end(); iter++) {
        const std::string &str = iter->first;
        int id = iter->second;
        if (id < s->ignoreCount) continue;

        int len = (int)str.length();
        len = len > MAX_FUNC_NAME_SIZE ? MAX_FUNC_NAME_SIZE : len;
        if (!flush_file(fd, str.c_str(), (size_t)len)) return false;
        if (!flush_file(fd, (const char *)&len, sizeof(len))) return false;
        if (!flush_file(fd, (const char *)&id, sizeof(id))) return false;
        total_len++;
    }
    if (!flush_file(fd, (const char *)&total_len, sizeof(total_len))) return false;
    return true;
}

std::string get_mem_filename(std::string path, const std::string &suffix) {
    auto pos = path.find_last_of('.');
    if (pos == std::string::npos) {
        return path + suffix;
    }
    path.insert(pos, suffix);
    return path;
}

std::string rotated_path(const std::string &path, int n) {
    auto pos = path.find_last_of('.');
    char buf[32];
    snprintf(buf, sizeof(buf), ".%d", n);
    if (pos == std::string::npos) {
        return path + buf;
    }
    return path.substr(0, pos) + buf + path.substr(pos);
}

void clear_cpu_samples(ProfilerSession *s) {
    s->cpuData.total = 0;
    s->cpuData.callstack.clear();
}

void free_mem_maps(ProfilerSession *s) {
    for (auto iter = s->memData.callstack.begin(); iter != s->memData.callstack.end(); iter++) {
        delete iter->first;
    }
    s->memData.callstack.clear();
    s->memData.ptr2Callstack.clear();
    s->memData.total = 0;
}

void reset_mem_period_counters(ProfilerSession *s) {
    // Keep ptr2Callstack so later frees still resolve. Zero period counters
    // so the next rotated file is incremental; retain live objects as the
    // starting in-use set (allocs=1, frees=0 for each live sampled pointer).
    for (auto iter = s->memData.callstack.begin(); iter != s->memData.callstack.end(); iter++) {
        uint32_t live = 0;
        if (iter->second.allocs > iter->second.frees) {
            live = iter->second.allocs - iter->second.frees;
        }
        iter->second.allocs = live;
        iter->second.frees = 0;
    }
    s->memData.total = 0;
}

static bool write_callstacks(int fd, const std::unordered_map<CallStack, int, CallStackHash, CallStackEqual> &m) {
    for (auto iter = m.begin(); iter != m.end(); iter++) {
        const CallStack &cs = iter->first;
        int count = iter->second;
        if (!flush_file(fd, (const char *)&count, sizeof(count))) return false;
        if (!flush_file(fd, (const char *)&cs, sizeof(cs))) return false;
    }
    return true;
}

bool write_cpu_profile(ProfilerSession *s, const std::string &path) {
    int fd = plua_open_profile(path.c_str());
    if (fd < 0) {
        LERR("open file fail %s", path.c_str());
        return false;
    }
    uint32_t period = (uint32_t)(s->useSigprof ? s->cpuIntervalMs : s->cpuHookCount);
    if (period == 0) period = 1;
    bool ok = write_pro_header_v2(fd, PLUA_KIND_CPU, plua_cpu_backend_id(s),
                                  (uint32_t)s->cpuIntervalMs, (uint32_t)(s->cpuHookCount ? s->cpuHookCount : 1));
    (void)period;
    if (ok) ok = write_callstacks(fd, s->cpuData.callstack);
    if (ok) ok = flush_string_table(s, fd);
    plua_close_profile(&fd);
    return ok;
}

static bool write_mem_file(ProfilerSession *s, const std::string &path, uint32_t kind, bool usage) {
    int fd = plua_open_profile(path.c_str());
    if (fd < 0) {
        LERR("open file fail %s", path.c_str());
        return false;
    }
    uint32_t rate = (uint32_t)(s->memProfileRate > 0 ? s->memProfileRate : DEFAULT_MEM_PROFILE_RATE);
    bool ok = write_pro_header_v2(fd, kind, PLUA_BACKEND_ALLOCATOR, rate, 1);
    if (ok) {
        for (auto iter = s->memData.callstack.begin(); iter != s->memData.callstack.end(); iter++) {
            const CallStack &cs = *iter->first;
            auto &mem_info = iter->second;
            int weight;
            if (usage) {
                weight = (int)mem_info.allocs - (int)mem_info.frees;
                if (weight <= 0) continue;
            } else {
                weight = (int)mem_info.allocs;
                if (weight <= 0) continue;
            }
            if (!flush_file(fd, (const char *)&weight, sizeof(weight))) { ok = false; break; }
            if (!flush_file(fd, (const char *)&cs, sizeof(cs))) { ok = false; break; }
        }
    }
    if (ok) ok = flush_string_table(s, fd);
    plua_close_profile(&fd);
    return ok;
}

bool write_mem_profiles(ProfilerSession *s, const std::string &alloc_path, const std::string &usage_path) {
    bool a = write_mem_file(s, alloc_path, PLUA_KIND_MEM_ALLOC, false);
    bool u = write_mem_file(s, usage_path, PLUA_KIND_MEM_USAGE, true);
    return a && u;
}

void flush_cpu(ProfilerSession *s) {
    plua_close_profile(&s->cpuData.fd);
    if (s->cpuFilename.empty()) {
        clear_cpu_samples(s);
        return;
    }
    if (s->cpuFlushed && s->cpuData.total <= 0) {
        return;
    }
    LLOG("flush cpu...");
    bool ok = write_cpu_profile(s, s->cpuFilename);
    int total = s->cpuData.total;
    s->cpuFlushed = true;
    clear_cpu_samples(s);
    if (ok) {
        printf("pLua flush ok %d\n", total);
    } else {
        printf("pLua flush failed (write error), samples=%d\n", total);
    }
}

void flush_mem(ProfilerSession *s) {
    plua_close_profile(&s->memData.alloc_size_fd);
    plua_close_profile(&s->memData.usage_fd);
    if (s->memFilename.empty()) {
        free_mem_maps(s);
        return;
    }
    if (s->memFlushed && s->memData.total <= 0 && s->memData.callstack.empty()) {
        return;
    }
    LLOG("flush mem...");
    bool ok = write_mem_profiles(s, get_mem_filename(s->memFilename, "_ALLOC_SIZE"),
                                 get_mem_filename(s->memFilename, "_USAGE"));
    int total = s->memData.total;
    s->memFlushed = true;
    free_mem_maps(s);
    if (ok) {
        printf("pLua flush ok %d\n", total);
    } else {
        printf("pLua flush failed (write error), samples=%d\n", total);
    }
}

int dump_session(ProfilerSession *s, bool rotate) {
    if (!s) return 0;
    isolate_if_stale(s);
#if defined(PLUA_HAS_TICK_TIMER)
    drain_cpu_ticks();
#endif
    bool did = false;
    if (s->cpuRunning || s->cpuData.total > 0 || !s->cpuFilename.empty()) {
        std::string path = s->cpuFilename;
        if (rotate) {
            s->cpuRotateIndex++;
            path = rotated_path(s->cpuFilename, s->cpuRotateIndex);
        }
        if (!path.empty()) {
            write_cpu_profile(s, path);
            did = true;
        }
        if (rotate) clear_cpu_samples(s);
    }
    if (s->memRunning || s->memData.total > 0 || !s->memFilename.empty()) {
        std::string base = s->memFilename;
        if (rotate) {
            s->memRotateIndex++;
            base = rotated_path(s->memFilename, s->memRotateIndex);
        }
        if (!base.empty()) {
            write_mem_profiles(s, get_mem_filename(base, "_ALLOC_SIZE"),
                               get_mem_filename(base, "_USAGE"));
            did = true;
        }
        if (rotate) reset_mem_period_counters(s);
    }
    (void)did;
    return 0;
}
