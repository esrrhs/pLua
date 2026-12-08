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

static void report_flush(bool ok, int total, const char *path) {
    if (ok) {
        // Success is quiet unless PLUA_VERBOSE=1.
        if (gVerbose) printf("pLua flush ok %d\n", total);
    } else {
        fprintf(stderr, "pLua flush failed (write error) %s, samples=%d\n", path ? path : "", total);
    }
}

static std::string tmp_profile_path(const std::string &path) {
    return path + ".plua-tmp";
}

bool replace_profile_file(const std::string &tmp, const std::string &dst) {
#if defined(PLUA_WINDOWS)
    if (!MoveFileExA(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp.c_str());
        return false;
    }
    return true;
#else
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
#endif
}

// Returns true when the profile is on disk (written now or already flushed).
bool flush_cpu(ProfilerSession *s) {
    plua_close_profile(&s->cpuData.fd);
    if (s->cpuFilename.empty()) {
        clear_cpu_samples(s);
        return true;
    }
    if (s->cpuFlushed && s->cpuData.total <= 0) {
        return true;
    }
    LLOG("flush cpu...");
    std::string tmp = tmp_profile_path(s->cpuFilename);
    bool ok = write_cpu_profile(s, tmp) && replace_profile_file(tmp, s->cpuFilename);
    int total = s->cpuData.total;
    if (ok) {
        s->cpuFlushed = true;
        clear_cpu_samples(s);
    }
    report_flush(ok, total, s->cpuFilename.c_str());
    return ok;
}

bool flush_mem(ProfilerSession *s) {
    plua_close_profile(&s->memData.alloc_size_fd);
    plua_close_profile(&s->memData.usage_fd);
    if (s->memFilename.empty()) {
        free_mem_maps(s);
        return true;
    }
    if (s->memFlushed && s->memData.total <= 0 && s->memData.callstack.empty()) {
        return true;
    }
    LLOG("flush mem...");
    std::string a = get_mem_filename(s->memFilename, "_ALLOC_SIZE");
    std::string u = get_mem_filename(s->memFilename, "_USAGE");
    std::string ta = tmp_profile_path(a);
    std::string tu = tmp_profile_path(u);
    bool ok = write_mem_profiles(s, ta, tu);
    if (ok) ok = replace_profile_file(ta, a);
    else remove(ta.c_str());
    if (ok) ok = replace_profile_file(tu, u);
    else remove(tu.c_str());
    int total = s->memData.total;
    if (ok) {
        s->memFlushed = true;
        free_mem_maps(s);
    }
    report_flush(ok, total, s->memFilename.c_str());
    return ok;
}

// Mid-run snapshot (rotate=false) or rotation (rotate=true). Writes go to a
// temporary file that replaces the destination only when complete, so a failed
// write neither truncates an earlier snapshot nor loses in-memory samples.
// Returns 0 on success, -1 if any profile could not be written.
int dump_session(ProfilerSession *s, bool rotate) {
    if (!s) return 0;
    isolate_if_stale(s);
#if defined(PLUA_HAS_TICK_TIMER)
    drain_cpu_ticks();
#endif
    int ret = 0;
    if (s->cpuRunning || s->cpuData.total > 0 || !s->cpuFilename.empty()) {
        std::string path = s->cpuFilename;
        if (rotate && !path.empty()) {
            path = rotated_path(s->cpuFilename, s->cpuRotateIndex + 1);
        }
        if (!path.empty()) {
            std::string tmp = tmp_profile_path(path);
            bool ok = write_cpu_profile(s, tmp) && replace_profile_file(tmp, path);
            if (!ok) {
                fprintf(stderr, "pLua %s failed (write error) %s\n", rotate ? "rotate" : "dump", path.c_str());
                ret = -1;
            } else if (rotate) {
                s->cpuRotateIndex++;
                clear_cpu_samples(s);
            }
        }
    }
    if (s->memRunning || s->memData.total > 0 || !s->memFilename.empty()) {
        std::string base = s->memFilename;
        if (rotate && !base.empty()) {
            base = rotated_path(s->memFilename, s->memRotateIndex + 1);
        }
        if (!base.empty()) {
            std::string a = get_mem_filename(base, "_ALLOC_SIZE");
            std::string u = get_mem_filename(base, "_USAGE");
            std::string ta = tmp_profile_path(a);
            std::string tu = tmp_profile_path(u);
            bool ok = write_mem_profiles(s, ta, tu);
            if (ok) ok = replace_profile_file(ta, a);
            else remove(ta.c_str());
            if (ok) ok = replace_profile_file(tu, u);
            else remove(tu.c_str());
            if (!ok) {
                fprintf(stderr, "pLua %s failed (write error) %s\n", rotate ? "rotate" : "dump", base.c_str());
                ret = -1;
            } else if (rotate) {
                s->memRotateIndex++;
                reset_mem_period_counters(s);
            }
        }
    }
    return ret;
}
