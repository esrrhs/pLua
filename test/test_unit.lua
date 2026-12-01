-- Unit tests for pLua
local cpath_candidates = {
    "../bin/?.so",
    "../bin/?.dylib",
    "../bin/?.dll",
    "../../bin/?.so",
    "../../bin/?.dylib",
    "../../bin/?.dll",
    "bin/?.so",
    "bin/?.dylib",
    "bin/?.dll",
    "./?.so",
    "./?.dylib",
    "./?.dll",
}
for _, p in ipairs(cpath_candidates) do
    package.cpath = p .. ";" .. package.cpath
end

local function file_exists_and_not_empty(filepath)
    local f = io.open(filepath, "rb")
    if not f then return false end
    local size = f:seek("end")
    f:close()
    return size and size > 0
end

local function remove_file(filepath)
    os.remove(filepath)
end

local function read_magic(filepath)
    local f = io.open(filepath, "rb")
    if not f then return nil end
    local magic = f:read(4)
    f:close()
    return magic
end

print("========================================")
print("Running pLua Unit Tests")
print("========================================")

-- 1. Test Module Loading
print("[Test 1] Module Loading...")
local ok, plua = pcall(require, "libplua")
assert(ok, "Failed to load libplua module: " .. tostring(plua))
assert(type(plua) == "table", "Expected libplua to return a table")
assert(type(plua.start) == "function", "Missing function plua.start")
assert(type(plua.stop) == "function", "Missing function plua.stop")
assert(type(plua.start_mem) == "function", "Missing function plua.start_mem")
assert(type(plua.stop_mem) == "function", "Missing function plua.stop_mem")
assert(type(plua.set_config) == "function", "Missing function plua.set_config")
assert(type(plua.get_config) == "function", "Missing function plua.get_config")
assert(type(plua.status) == "function", "Missing function plua.status")
assert(type(plua.close) == "function", "Missing function plua.close")
assert(type(plua.dump) == "function", "Missing function plua.dump")
print("  -> Passed: libplua module and API functions loaded successfully")

-- 1b. Config API
print("[Test 1b] Config API...")
local cfg = plua.get_config()
assert(type(cfg) == "table", "get_config should return a table")
assert(type(cfg.cpu_interval_ms) == "number", "cpu_interval_ms missing")
assert(type(cfg.mem_rate) == "number", "mem_rate missing")
assert(plua.set_config({ cpu_interval_ms = cfg.cpu_interval_ms, mem_rate = cfg.mem_rate }) == 0)
print("  -> Passed: config get/set OK (backend=" .. tostring(cfg.cpu_backend) .. ")")

-- 2. Test CPU Profiling
print("[Test 2] CPU Profiling...")
local cpu_out = "unit_cpu_test.pro"
remove_file(cpu_out)

local function fib(n)
    if n <= 1 then return n end
    return fib(n - 1) + fib(n - 2)
end

local function cpu_work()
    local sum = 0
    for i = 1, 5000 do
        sum = sum + math.sqrt(i)
    end
    fib(22)
    return sum
end

local ret = plua.start(0, cpu_out)
assert(ret == 0, "plua.start returned error: " .. tostring(ret))

for i = 1, 50 do
    cpu_work()
end

ret = plua.stop()
assert(ret == 0, "plua.stop returned error: " .. tostring(ret))

assert(file_exists_and_not_empty(cpu_out), "CPU profile file was not created or is empty: " .. cpu_out)
assert(read_magic(cpu_out) == "PLUA", "CPU profile missing PLUA magic header")
print("  -> Passed: CPU profile generated successfully (" .. cpu_out .. ")")

-- 3. Test Memory Profiling
print("[Test 3] Memory Profiling...")
local mem_out = "unit_mem_test.pro"
local mem_alloc = "unit_mem_test_ALLOC_SIZE.pro"
local mem_usage = "unit_mem_test_USAGE.pro"
remove_file(mem_alloc)
remove_file(mem_usage)

local ret_mem = plua.start_mem(0, mem_out)
assert(ret_mem == 0, "plua.start_mem returned error: " .. tostring(ret_mem))

local holder = {}
for i = 1, 50000 do
    table.insert(holder, { index = i, str = "plua_test_allocation_" .. i })
end
collectgarbage("collect")

local stop_ret = plua.stop_mem()
assert(stop_ret == 0, "plua.stop_mem returned error: " .. tostring(stop_ret))

assert(file_exists_and_not_empty(mem_alloc), "Memory ALLOC_SIZE profile not created: " .. mem_alloc)
assert(file_exists_and_not_empty(mem_usage), "Memory USAGE profile not created: " .. mem_usage)
assert(read_magic(mem_alloc) == "PLUA", "mem profile missing PLUA magic")
print("  -> Passed: Memory profiles generated successfully (" .. mem_alloc .. ", " .. mem_usage .. ")")

-- 4. Test Guard Against Concurrent Profiling (same state, same mode)
print("[Test 4] Concurrent Profiling Guards...")
local guard_out = "unit_guard_test.pro"
remove_file(guard_out)

ret = plua.start(0, guard_out)
assert(ret == 0, "Initial plua.start should succeed")

local ret2 = plua.start(0, guard_out)
assert(ret2 == -1, "Secondary plua.start while running should fail with -1, got: " .. tostring(ret2))

plua.stop()
remove_file(guard_out)
print("  -> Passed: Re-entrancy guard correctly rejected concurrent start")

-- 5. Independent CPU + mem on same state
print("[Test 5] Independent CPU + Memory...")
remove_file(cpu_out)
remove_file(mem_alloc)
remove_file(mem_usage)
assert(plua.start(0, cpu_out) == 0)
assert(plua.start_mem(0, mem_out) == 0)
for i = 1, 20 do cpu_work() end
holder = {}
for i = 1, 20000 do holder[i] = { i = i } end
collectgarbage("collect")
assert(plua.stop() == 0)
assert(plua.stop_mem() == 0)
assert(file_exists_and_not_empty(cpu_out))
assert(file_exists_and_not_empty(mem_alloc))
print("  -> Passed: CPU and mem can run together on one state")

-- 6. status() API
print("[Test 6] status() API...")
local st = plua.status()
assert(type(st) == "table", "status should return a table")
assert(st.cpu_running == false)
assert(st.mem_running == false)
assert(type(st.cpu_samples) == "number")
assert(type(st.mem_samples) == "number")
assert(type(st.cpu_backend) == "string")
assert(type(st.config) == "table")
assert(plua.start(0, cpu_out) == 0)
st = plua.status()
assert(st.cpu_running == true, "cpu_running should be true after start")
assert(st.cpu_output == cpu_out)
for i = 1, 20 do cpu_work() end
assert(plua.stop() == 0)
st = plua.status()
assert(st.cpu_running == false)
-- clearer error on double-start
assert(plua.start(0, cpu_out) == 0)
local r2, err2 = plua.start(0, cpu_out)
assert(r2 == -1, "second start should fail")
assert(type(err2) == "string" and #err2 > 0, "start failure should return error message")
plua.stop()
remove_file(cpu_out)
print("  -> Passed: status() and start error messages OK")

-- 7. close() after stop
print("[Test 7] close() after stop...")
assert(plua.start(0, cpu_out) == 0)
for i = 1, 10 do cpu_work() end
assert(plua.stop() == 0)
assert(plua.close() == 0)
st = plua.status()
assert(st.cpu_running == false)
assert(st.mem_running == false)
-- can start again after close
assert(plua.start(0, cpu_out) == 0)
for i = 1, 10 do cpu_work() end
assert(plua.stop() == 0)
remove_file(cpu_out)
print("  -> Passed: close() and restart OK")

-- 8. C-callback / C API samples still attribute to Lua frames
print("[Test 8] Lua attribution through C API calls...")
remove_file(cpu_out)
remove_file(mem_alloc)
remove_file(mem_usage)
-- Force count backend so samples are deterministic on any platform.
assert(plua.set_config({ cpu_backend = "count", cpu_hook_count = 50, mem_rate = 1024 }) == 0)

local function plua_c_attr_cpu_leaf()
    local n = 0
    for i = 1, 2000 do
        -- Spend time in C (string.find / string.rep) with Lua leaf on stack.
        local s = string.rep("abcdef", 20)
        local a, b = string.find(s, "cde", 1, true)
        n = n + (a or 0) + (b or 0) + #s
    end
    return n
end

assert(plua.start(0, cpu_out) == 0)
for i = 1, 30 do
    plua_c_attr_cpu_leaf()
end
assert(plua.stop() == 0)
assert(file_exists_and_not_empty(cpu_out), "CPU profile missing after C API workload")

local function pro_contains(path, needle)
    local f = io.open(path, "rb")
    assert(f, "cannot open " .. path)
    local data = f:read("*a")
    f:close()
    return data ~= nil and string.find(data, needle, 1, true) ~= nil
end

assert(pro_contains(cpu_out, "plua_c_attr_cpu_leaf"),
    "CPU profile should attribute through C APIs to Lua function plua_c_attr_cpu_leaf")

local function plua_c_attr_mem_leaf()
    local t = {}
    for i = 1, 5000 do
        -- Allocations often happen inside C (string / table ops).
        t[i] = string.rep(tostring(i), 8)
    end
    return t
end

assert(plua.start_mem(0, mem_out) == 0)
local holder8 = plua_c_attr_mem_leaf()
assert(#holder8 > 0)
collectgarbage("collect")
assert(plua.stop_mem() == 0)
assert(file_exists_and_not_empty(mem_alloc), "mem profile missing after C alloc path")
assert(pro_contains(mem_alloc, "plua_c_attr_mem_leaf"),
    "mem profile should attribute C-side alloc samples to Lua plua_c_attr_mem_leaf")
print("  -> Passed: C API samples recover top Lua frame names")


-- 9. dump / rotate without stopping
print("[Test 9] dump() and rotate...")
remove_file(cpu_out)
remove_file("unit_cpu_test.1.pro")
assert(plua.set_config({ cpu_backend = "count", cpu_hook_count = 20 }) == 0)
assert(plua.start(0, cpu_out) == 0)
for i = 1, 20 do cpu_work() end
assert(plua.dump() == 0)
assert(file_exists_and_not_empty(cpu_out), "dump() should write a complete profile")
assert(read_magic(cpu_out) == "PLUA")
assert(plua.status().cpu_running == true, "dump must not stop CPU profiling")
for i = 1, 20 do cpu_work() end
assert(plua.dump({ rotate = true }) == 0)
assert(file_exists_and_not_empty("unit_cpu_test.1.pro"), "rotate should write unit_cpu_test.1.pro")
assert(plua.status().cpu_rotate == 1)
assert(plua.status().cpu_running == true)
assert(plua.stop() == 0)
assert(file_exists_and_not_empty(cpu_out))
remove_file(cpu_out)
remove_file("unit_cpu_test.1.pro")
print("  -> Passed: dump/rotate keep sampling and write complete files")

-- 10. ignore_names filter and line-level names
print("[Test 10] ignore_names + line-level frames...")
remove_file(cpu_out)
local cfg = plua.get_config()
assert(type(cfg.ignore_names) == "table")
assert(type(cfg.thread_check) == "boolean")
local names = {}
for i = 1, #cfg.ignore_names do names[i] = cfg.ignore_names[i] end
names[#names + 1] = "local 'hidden_hot'"
names[#names + 1] = "function 'hidden_hot'"
assert(plua.set_config({ cpu_backend = "count", cpu_hook_count = 10, ignore_names = names }) == 0)
assert(plua.close() == 0)
local function visible_hot()
    local n = 0
    for i = 1, 20000 do n = n + i end
    return n
end
local function hidden_hot()
    local n = 0
    for i = 1, 20000 do n = n + i end
    return n
end
assert(plua.start(0, cpu_out) == 0)
visible_hot()
hidden_hot()
assert(plua.stop() == 0)
assert(pro_contains(cpu_out, "visible_hot"), "visible_hot should be in the profile")
assert(not pro_contains(cpu_out, "hidden_hot"), "hidden_hot should be filtered")
assert(pro_contains(cpu_out, " at "), "frame names should include currentline suffixes")
remove_file(cpu_out)
print("  -> Passed: filter API and line-level frame names")

-- 11. memory v2 header
print("[Test 11] memory v2 metadata...")
remove_file(mem_alloc)
remove_file(mem_usage)
assert(plua.set_config({ mem_rate = 2048 }) == 0)
assert(plua.start_mem(0, mem_out) == 0)
holder = {}
for i = 1, 20000 do holder[i] = { i = i } end
assert(plua.dump() == 0)
assert(plua.status().mem_running == true)
collectgarbage("collect")
assert(plua.stop_mem() == 0)
assert(read_magic(mem_alloc) == "PLUA")
assert(read_magic(mem_usage) == "PLUA")
remove_file(mem_alloc)
remove_file(mem_usage)
print("  -> Passed: memory profiles are v2 and dumpable mid-run")


-- Cleanup
remove_file(cpu_out)
remove_file(mem_alloc)
remove_file(mem_usage)
remove_file("plua.log")

print("========================================")
print("ALL UNIT TESTS PASSED SUCCESSFULLY!")
print("========================================")
print("Note: multi-lua_State coverage lives in the C++ unit_test (--multistate).")
