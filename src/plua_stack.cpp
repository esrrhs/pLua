#include "plua_internal.h"

// Build a stable display name for a Lua debug frame.
// C frames are normally skipped in get_cur_callstack (vLua-style); this helper
// still formats them if a caller needs a label.
std::string get_funcname(lua_State *L, lua_Debug *ar) {
    (void)L;
    char buf[MAX_FUNC_NAME_SIZE + 1] = {0};
    if (ar->namewhat != NULL && *ar->namewhat != '\0' && ar->name != NULL) {
        snprintf(buf, MAX_FUNC_NAME_SIZE, "%s '%s'", ar->namewhat, ar->name);
    } else if (ar->what != NULL && *ar->what == 'm') {
        snprintf(buf, MAX_FUNC_NAME_SIZE, "main chunk");
    } else if (ar->what == NULL || *ar->what != 'C') {
        snprintf(buf, MAX_FUNC_NAME_SIZE, "function <%s:%d>",
                 ar->short_src, ar->linedefined);
    } else {
        // Rare: C frame label (usually filtered out when walking the stack)
        snprintf(buf, MAX_FUNC_NAME_SIZE, "[C] %s", ar->name ? ar->name : "?");
    }
    return buf;
}

void clear_string_tables(ProfilerSession *s) {
    s->string2Id.clear();
    s->id2String.clear();
    s->ignoreCount = 0;
}

void init_ignore_names(ProfilerSession *s) {
    ensure_default_ignore();
    for (int i = 0; i < (int)gIgnoreNames.size(); i++) {
        s->string2Id[gIgnoreNames[i]] = i;
        s->id2String[i] = gIgnoreNames[i];
    }
    s->ignoreCount = (int)gIgnoreNames.size();
}

// Walk the Lua debug stack top→bottom (level 0 is the leaf). Like vLua (which
// only keeps CallInfo frames with CIST_LUA), skip pure C frames and record
// Lua/main frames so a sample that lands while a C API / C callback is active
// still attributes to the nearest/top Lua caller (source/name/line via
// lua_getinfo). Frames are collected leaf-first into a temporary array and then
// stored root-first, so when the Lua stack is deeper than MAX_STACK_SIZE the
// leaf (the sampled frame) is kept and only distant ancestors are truncated.
// Frame identity includes currentline so pprof/flame can show line-level
// hotspots; the function label still uses linedefined for stability.
void get_cur_callstack(ProfilerSession *s, CallStack &cs, bool returning) {
    lua_State *L = s->L;
    lua_Debug ar;
    int leafFirst[MAX_STACK_SIZE];
    int n = 0;
    int level = returning ? 1 : 0;
    cs.depth = 0;

    while (n < MAX_STACK_SIZE && lua_getstack(L, level, &ar)) {
        lua_getinfo(L, "Slnt", &ar);
        level++;

        // Skip C frames — recover surrounding Lua attribution (vLua approach
        // adapted to the public debug API).
        if (ar.what != NULL && ar.what[0] == 'C') {
            continue;
        }

        std::string base = get_funcname(L, &ar);
        // Filter on the function label (ignore list), not the line suffix,
        // so pcall/xpcall and user filters still match every line of a frame.
        auto baseIt = s->string2Id.find(base);
        if (baseIt != s->string2Id.end() && baseIt->second < s->ignoreCount) {
            continue;
        }

        std::string funcname = base;
        int line = ar.currentline > 0 ? ar.currentline : ar.linedefined;
        if (line > 0 && ar.short_src[0] != '\0') {
            char suffix[MAX_FUNC_NAME_SIZE + 32];
            snprintf(suffix, sizeof(suffix), " at %s:%d", ar.short_src, line);
            funcname += suffix;
        }
        if ((int)funcname.size() > MAX_FUNC_NAME_SIZE) {
            funcname.resize(MAX_FUNC_NAME_SIZE);
        }

        int id = 0;
        auto iter = s->string2Id.find(funcname);
        if (iter == s->string2Id.end()) {
            id = (int)s->string2Id.size();
            s->string2Id[funcname] = id;
            s->id2String[id] = funcname;
        } else {
            id = iter->second;
        }

        LLOG("%s %d %d", funcname.c_str(), id, level);
        leafFirst[n++] = id;
    }

    // Reverse into root-first order (the .pro layout is unchanged).
    for (int i = 0; i < n; i++) {
        cs.stack[i] = leafFirst[n - 1 - i];
    }
    cs.depth = n;
}
