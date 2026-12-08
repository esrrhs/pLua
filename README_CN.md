# pLua

[English](README.md) | [中文文档](README_CN.md)

[<img src="https://img.shields.io/github/license/esrrhs/pLua">](https://github.com/esrrhs/pLua)
[<img src="https://img.shields.io/github/languages/top/esrrhs/pLua">](https://github.com/esrrhs/pLua)
[<img src="https://img.shields.io/github/actions/workflow/status/esrrhs/pLua/ccpp.yml?branch=master">](https://github.com/esrrhs/pLua/actions)

Lua 性能及内存分析工具。

## 简介

类似于 `gperftools`，**pLua** 可以分析 Lua 程序的 CPU 热点与内存分配。以共享库方式嵌入，采集 `.pro` 采样文件，再用 `tools/plua` 转换为 [火焰图](https://github.com/brendangregg/FlameGraph) SVG 或兼容 `pprof` 的调用图。

> 主文档（English）：[README.md](README.md)

## 特性

- **简单**：只需几行 Lua 即可启停采样。在 **Linux** 上还可通过 [hookso](https://github.com/esrrhs/hookso) 动态注入运行中的进程，无需改业务代码。
- **CPU 归因**：POSIX 使用 `ITIMER_PROF` / `SIGPROF` tick 和安全上下文中的 Lua 栈快照，可归因 CPU 密集 C 调用。Windows 使用进程 CPU 定时器线程，采用相同的「计数器 + 边界快照」模型（定时器无法启动或强制指定时回退到 count 后端）。精度限制见下文。
- **多 State**：每个 `lua_State` 拥有独立会话，可在同一进程中对多个 State 分别采样。**多 State ≠ 多 OS 线程安全**——采样操作应在同一 OS 线程进行，进程 CPU 限制见下文。
- **CPU / 内存独立开关**：`cpuRunning` / `memRunning` 分离，同一 State 上可同时开启。
- **可配置采样率**：`set_config` / `get_config`、环境变量，以及 `start` / `start_mem` 的可选速率参数。
- **运行时状态查询**：`status()` 可查看 CPU/内存是否在采、样本数、输出路径、当前后端与配置快照；`close()` 用于释放当前 `lua_State` 上的会话。
- **可调开销**：采样频率可调；call/return 栈快照的额外开销取决于工作负载。可重复基准见 [`test/OVERHEAD.md`](test/OVERHEAD.md)（`./bin/overhead_bench`）。
- **行号级热点**：帧名包含 `currentline`，`tools/plua -proto` 会填写 pprof 的 `Location.line` / `Function.filename`。
- **运行中 dump / 轮转**：`dump()` 在不停采的情况下写出完整 `.pro`；`dump({ rotate = true })` 会落地带序号的文件并开启新周期。
- **可选过滤**：`set_config({ ignore_names = { ... } })` 可替换默认的 pcall/xpcall 忽略列表。
- **C 回调仍可归因到 Lua**：安全边界快照跳过 C 帧（参考 [vLua](https://github.com/esrrhs/vLua)），保留最近的 Lua 帧（源文件/函数名/当前行）。这不是完整的原生 C 栈展开，只恢复 Lua 侧信息；见下文「明确不做」。
- **直观**：兼容现代 `go tool pprof`（`-proto`，CPU 与内存 v2）以及火焰图折叠栈 / SVG。

---

## 平台

| 平台 | 产物 | CPU 后端 | hookso 注入 | 说明 |
|------|------|----------|-------------|------|
| Linux | `bin/libplua.so` | `SIGPROF`（默认）或 `LUA_MASKCOUNT` | 支持 | 主平台 |
| macOS | `bin/libplua.dylib`，并复制一份 `libplua.so` 以适配 `package.cpath` | `SIGPROF`（默认）或 count | **不支持** | 嵌入可用 |
| Windows | `bin/libplua.dll` | 进程 CPU 定时器（默认）或 `LUA_MASKCOUNT` | **不支持** | 嵌入可用 |

### Lua 版本

支持 **Lua 5.2 / 5.3 / 5.4 / 5.5**（依赖 `luaL_newlib` / `luaL_checkversion` / `luaL_requiref`）。CI 在 Ubuntu 上覆盖 5.2–5.4 版本矩阵，另有一个从源码构建 Lua 5.5.1 的 Ubuntu 任务，并运行 ASan/UBSan。Lua 5.5 在开启 call hook 时会投递 `LUA_HOOKTAILCALL` 事件；pLua 把它当作 call 边界处理，尾调用精度测试在 5.5.1 上通过。

**Lua 5.1 与 LuaJIT 不受支持，并且正式定为 wontfix。** 模块加载、registry 锚点与整数 API 均以 5.2+ 为准；LuaJIT 的 debug hook / trace 是另一套 VM。不会再单独做 5.1/JIT 后端。

---

## 依赖安装

### Ubuntu / Debian

```shell
sudo apt-get update
sudo apt-get install -y lua5.3 liblua5.3-dev
```

### CentOS / RHEL / Fedora

```shell
sudo yum install -y lua-devel
```

### macOS (Homebrew)

```shell
brew install lua
```

### Windows

安装 Lua 5.4 开发头文件与库（vcpkg、Chocolatey 或自行编译），必要时通过 `LUA_INCLUDE_DIR` / `LUA_LIBRARIES` 告知 CMake。

---

## 编译构建

```shell
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build .
```

产物位于 `bin/`：

- Linux：`libplua.so`
- macOS：`libplua.dylib`（并在同目录复制 `libplua.so`）
- Windows：`libplua.dll`
- 若系统有 Go：还会编译 `plua` 转换工具（`tools/plua.go`）

仓库包含 `plua-scm-1.rockspec`，可用 LuaRocks 安装（`luarocks make`）。CI 还可把 `libplua` 与 `plua` 打包为 Actions artifact（见 `.github/workflows/artifacts.yml`）；该工作流**不会**发布 GitHub Release。

---

## 单元测试

```shell
cd build
ctest --output-on-failure
```

或直接运行 Lua 单元测试（需先完成构建）：

```shell
cd test
lua test_unit.lua
```

多 `lua_State` 场景由 C++ 测试覆盖（`unit_test` / `unit_test --multistate`）。

---

## 使用说明

### 模块名

```lua
local p = require "libplua"   -- 推荐（与 libplua.so / .dll 对应）
-- 若将库命名/软链为 plua.so，也可 require "plua"（提供 luaopen_plua 别名）
```

按需把库目录加入 `package.cpath`：

```lua
package.cpath = "./bin/?.so;./bin/?.dylib;./bin/?.dll;" .. package.cpath
```

### 1. 获取 CPU 采样数据

#### 方式一：在 Lua 中嵌入

```lua
local p = require "libplua"

-- 参数 1：采样时长（秒），0 表示一直采样直到显式停止
-- 参数 2：输出 .pro 文件路径
-- 参数 3（可选）：CPU 采样间隔毫秒（会更新全局默认；否则用 PLUA_CPU_INTERVAL_MS / 10）
p.start(0, "call.pro")
-- p.start(0, "call.pro", 5)

do_some_thing()

p.stop()
```

#### 方式二：使用 [hookso](https://github.com/esrrhs/hookso) 注入（**仅 Linux**）

```shell
# a) 获取目标进程中的 lua_State 指针
./hookso arg $PID xxx.so lua_settop 1
# -> 例如输出 123456

# b) 加载 libplua.so
./hookso dlopen $PID ./libplua.so

# c) 开启 CPU 采样：lrealstart(L, seconds, path)
./hookso call $PID libplua.so lrealstart i=123456 i=0 s="./call.pro"

# d) 运行中快照（不停采）
./hookso call $PID libplua.so lrealdump i=123456
#    ./hookso call $PID libplua.so lrealrotate i=123456

# e) 结束 CPU 采样
./hookso call $PID libplua.so lrealstop i=123456
```

macOS / Windows **不支持** hookso 注入，请使用嵌入方式。

---

### 2. 获取内存采样数据

#### 方式一：在 Lua 中嵌入

```lua
local p = require "libplua"

-- 参数 1：最大采样次数（0 表示一直采样直到停止）
-- 参数 2：输出文件名前缀，生成 <prefix>_ALLOC_SIZE.pro 与 <prefix>_USAGE.pro
-- 参数 3（可选）：采样字节率（会更新全局默认；否则用 PLUA_MEM_RATE / 524288）
p.start_mem(0, "mem.pro")
-- p.start_mem(0, "mem.pro", 262144)

do_some_thing()
collectgarbage("collect")  -- 可选，便于观察常驻内存（_USAGE）
p.stop_mem()
```

#### 方式二：使用 hookso 注入（**仅 Linux**）

```shell
./hookso arg $PID xxx.so lua_settop 1
./hookso dlopen $PID ./libplua.so
./hookso call $PID libplua.so lrealstartmem i=123456 i=0 s="./mem.pro"
./hookso call $PID libplua.so lrealstopmem i=123456
```

`lrealstopmem` 会停止内存采样；如果它在 VM 所属线程上执行，会立即恢复原分配器并写出内存 profile，即使目标之后不再分配。如果它在其它 OS 线程上执行，则只标记待停止（不会从该线程调用 Lua），由所属 VM 线程在下一次 Lua hook 或分配时完成收尾。若 VM 完全空闲、之后既不执行 Lua 也不分配，则待停止状态由 `stop_mem()` / `close()` / `lua_close` 完成收尾。

---

### 3. 多 `lua_State`

每个 State 维护独立会话（CPU 与/或内存）。停止其中一个不会影响其他 State。

```lua
-- 在宿主 C/C++ 中：创建 L1、L2，分别 require libplua，再按 State 调用 start/stop。
```

**线程安全：** 所有 pLua/Lua 操作限于同一 OS 线程，会话和归因快照不支持跨线程。默认开启的 `thread_check` 会记录首次使用 pLua 的 OS 线程，后续来自其他线程的 API 调用会失败（hook/分配器若观察到错线程，还会置位 `status().thread_misuse`）。不会在 Lua 外加一把“半吊子”互斥锁。POSIX / Windows 定时器测量的是**进程 CPU**：即使 Lua 访问加锁，其他活跃原生线程仍会污染归因。并行运行的 tick 定时器会话必须使用相同间隔，冲突的 start 会返回错误。

**`fork` 之后（Linux/macOS）：** 子进程会继承 hook 与 profile FD，但不会继承 `ITIMER_PROF`。pLua 通过 `pthread_atfork` 关闭继承来的输出 FD，并隔离子进程中的旧会话，避免写到父进程的文件。子进程可以重新 `start` 新会话。这是残留正确性处理，不是 hookso 父进程注入问题。

---

### 4. Hook 独占与协程边界

**`lua_sethook` 独占。** pLua 通过 `lua_sethook` 安装调试钩子做 CPU 采样（内存采样武装时也会短暂使用）。在某个 `lua_State` 上采样期间，它假定 **独占** 该 State 的 hook：

- **不要**在同一 State 上同时运行其它也会调用 `lua_sethook` 的调试器 / 分析器 / 覆盖率工具——彼此会互相覆盖，导致采样缺失或对方工具失效。
- 在接入其它基于 hook 的工具之前，请先 `stop` / `stop_mem` / `close` 停止 pLua。

**协程。** Lua 5.2–5.5 创建新线程时可能复制 debug hook，但这**不代表**创建了 pLua 会话。需要分析的协程应在自身内部显式 `start` / `stop`。已注册的协程会被保活，直到 stop/close 或全局 `lua_close`。

- 在开始采样**之后**创建的未注册协程，在支持的 Lua 版本上会继承边界 hook；其 CPU tick 会被排除，重复 yield/resume 也一样。
- **预先存在且没有 hook 的协程，以及从 C 进入的未插桩 Lua State，公共 API 无法检测。** 其耗时可能归给外层 `coroutine.resume` / C 桥的 Lua 调用者。应显式注册，或解读父线程结果时排除这类工作负载。
- 尾调用会从 Lua debug 栈中抹掉调用者；pLua 不会虚构已消失的帧。

会话回收：stop/close 只注销当前会话；按线程保存的 registry anchor 会在全局 `lua_close` 时清理仍活跃的会话。停止一个协程不会使另一个协程的 anchor 失效。

**C 耗时精度（POSIX / Windows 定时器）。** call、return、count hook 在正常 VM 上下文里生成 Lua/main 帧快照，跳过 C 帧。信号或定时器回调只递增无锁计数器，**不调用 Lua API、不分配、不加锁、不遍历会话容器、不做 native 栈回溯**。下一个边界先把所有已投递 tick 记到**旧快照**，再替换快照。因此长 C 调用可以保留多次 tick，并归给其 Lua 调用者，而不是返回后的无关 Lua 工作；Lua→C→Lua 在回调进入/返回时切换归因。直接在 C 中调用 `lrealstop(L)` 也会收集 pending tick 并落盘；只能在 VM 线程的安全上下文调用，不能从信号处理函数或定时器线程调用。

这并非 vLua 基于 VM 内部结构的精确中断栈采样：两次 hook 之间快照可能过时，错误展开/continuation 可能跳过 return hook，hook 本身也有额外开销（尤其是调用密集、深栈代码）。POSIX 信号仍可能在**内核中合并**，被阻塞/延迟的信号无法重建。没有可恢复 Lua 帧的纯 C 工作被排除；观察到的 VM 退出/进入之间没有 owner 时，宿主 CPU 不计入，未观察到的切换仍有上述限制。pLua 独占 `SIGPROF` / `ITIMER_PROF`（Windows 上为进程 CPU 观察线程），不能和其他使用者共用。CPU 时间是已投递 tick × 配置间隔的估计，不是精确耗时。count 后端只采 Lua VM 指令，不能测量 C 时间。

---

### 5. 运行时状态

```lua
local st = p.status()
-- st.cpu_running / st.mem_running  (boolean)
-- st.cpu_samples / st.mem_samples  (number，当前已采样本数)
-- st.cpu_output / st.mem_output    (路径或 nil)
-- st.cpu_backend                   ("sigprof"、"timer" 或 "count")
-- st.cpu_rotate / st.mem_rotate    (已完成的轮转文件数)
-- st.thread_misuse                 (boolean；其它 OS 线程触碰了 pLua)
-- st.config                        (与 get_config() 同结构)

p.close()  -- 如有需要会先 stop cpu/mem，并释放本 State 上的会话

-- 不停采写出完整 .pro。rotate=true 会落盘 path.N.pro
--（以及 mem.N_ALLOC_SIZE.pro / mem.N_USAGE.pro）并开始新周期。
p.dump()
p.dump({ rotate = true })
```

`start` / `start_mem` 失败时返回 `-1`，并在第二个返回值给出错误说明（例如已在运行、缺少输出路径、OS 线程不匹配）。导出的 C 接口 `lrealdump` / `lrealrotate` 供 hookso 使用。

**写文件失败。** `dump`、`dump({ rotate = true })`、`stop`、`stop_mem` 先写入临时文件 `*.plua-tmp`，只有完整写完才替换目标文件。写失败时返回 `-1` 并在第二个返回值给出错误说明，同时向 stderr 输出 `pLua ... failed (write error)`；内存中的样本会保留，rotate 也不会递增序号，修正路径后可用 `dump()` 重试。由于采用临时文件再改名，失败的重写不会截断之前的快照。若 CPU 与内存同时轮转且只有一个写失败，写成功的那一个仍会完成轮转。导出的 `lrealdump` / `lrealrotate` / `lrealstop` 失败时返回 `-1`。

成功的 flush 默认不再输出。设置 `PLUA_VERBOSE=1` 可恢复 `pLua flush ok N`。

`set_config` / `get_config` 还支持：

```lua
p.set_config({
  ignore_names = { "function 'pcall'", "function 'xpcall'" }, -- 替换默认列表
  thread_check = true,   -- 默认开启；设为 false 可关闭所属线程检查
  cpu_backend = "timer", -- "sigprof" 的别名；Windows 默认是进程 CPU 定时器
  boundary_snapshots = true -- 默认开启；false 关闭 call/return 快照（见下文）
})
```

`ignore_names = {}` 表示显式清空默认忽略列表（什么都不忽略）。不传 `ignore_names` 则保留默认列表。

忽略列表在下一次 `start` / `start_mem` 时生效（中途修改请先 close 或开新会话）。匹配的是函数标签（如 `function 'pcall'`），不是行号后缀。

---

### 6. 可配置采样率

Lua API：

```lua
p.set_config({
  cpu_interval_ms = 10,   -- SIGPROF 间隔（POSIX）
  cpu_hook_count = 1000,  -- LUA_MASKCOUNT 步长（回退 / 与 tick 并存的 count hook）
  mem_rate = 524288,      -- 内存采样字节周期
  cpu_backend = "sigprof" -- 或 "timer" / "count" / "maskcount"
})

local cfg = p.get_config()
print(cfg.cpu_backend, cfg.cpu_interval_ms, cfg.cpu_hook_count, cfg.mem_rate)
```

环境变量（在首次调用 start / config API 时读取一次）：

| 变量 | 含义 | 默认 |
|------|------|------|
| `PLUA_CPU_INTERVAL_MS` | POSIX 定时器间隔（毫秒） | `10` |
| `PLUA_CPU_HOOK_COUNT` | `LUA_MASKCOUNT` 每样本指令数 | `1000` |
| `PLUA_MEM_RATE` | 内存采样周期（字节） | `524288` |
| `PLUA_CPU_BACKEND` | `sigprof` / `timer` 或 `count` / `maskcount` | POSIX 默认 `sigprof`，Windows 默认 `timer` |
| `PLUA_THREAD_CHECK` | `0` / `off` / `false` 关闭所属线程检查 | 默认开启 |
| `PLUA_BOUNDARY_SNAPSHOTS` | `0` / `off` / `false` 关闭 call/return 边界快照 | 默认开启 |
| `PLUA_VERBOSE` | 除 `0` / `off` / `false` 外的值会输出 `pLua flush ok N` | 默认安静 |

**边界快照开关。** SIGPROF / Windows 定时器后端会安装 Lua `call`/`return` hook，把 C 中消耗的 CPU tick 归给周围的 Lua 帧。这些 hook 在每次 Lua 调用和返回时都会遍历调试栈，对调用密集的代码开销很大（`test/OVERHEAD.md` 中可达几十倍）。设置 `boundary_snapshots = false`（或 `PLUA_BOUNDARY_SNAPSHOTS=0`）可跳过这些快照：定时器仍会采样，但 C 内的时间会归到下一个 count hook / Lua 边界看到的栈，而不是进入 C 之前的快照。默认保持精确行为。该设置是进程级的。

---

## `.pro` 文件格式（CPU 与内存均为 v2）

现有小端格式的整数均为 32 位。v2 头部是六个 `uint32`：magic `0x41554C50`（`PLUA`）、version `2`、kind、backend、周期、hook 步长。这样无需按文件名猜单位。

| kind | 含义 | backend | 周期字段 | hook 步长 |
|------|------|---------|----------|-----------|
| `1` | CPU | `1` SIGPROF，`2` count，`3` Windows 进程 CPU 定时器 | 间隔毫秒 | `cpu_hook_count` |
| `2` | 内存 `*_ALLOC_SIZE` | `1` 分配器 | `mem_rate`（字节） | `1` |
| `3` | 内存 `*_USAGE` | `1` 分配器 | `mem_rate`（字节） | `1` |

CPU backend 字段记录的是实际采集样本的后端。它在开始采样时确定，因此运行中的 `dump()`、`stop()`、达到样本上限自动停止以及进程退出（`lua_close`）写出的值一致；SIGPROF / 定时器 profile 在 stop 之后经 `tools/plua -proto` 仍保留 `cpu/nanoseconds`。

旧版 v1 只有 magic + version `1`；v0 没有头部。负载不变：每条记录为 count/权重、深度和 64 个根帧在前的 frame ID（Lua 栈超过 64 帧时保留叶子帧，丢弃最远的祖先帧）；尾部字符串表为若干 `(名称字节、字节长度、ID)`，最后为条目数。帧名带有 ` at source:currentline` 后缀，用于行号级归因。空 profile 也有合法尾表。SIGPROF / Windows 定时器权重是已投递 tick 数，count 权重是 hook 样本数，内存权重是采样分配**次数**（估计字节 ≈ count × `mem_rate`，泊松采样）。`tools/plua` 支持 v0/v1/v2，拒绝未知版本和畸形/截断记录；旧转换器需更新后才能读取 v2。

---

## 可视化与工具

### `tools/plua`

Go 转换工具（安装了 Go 时会编译到 `bin/plua`）：

```shell
# 火焰图折叠堆栈
./bin/plua -i call.pro -flame call.fl

# 旧版 gperftools 符号化 profile（-pprof 保持不变）
./bin/plua -i call.pro -pprof call.prof

# 现代 gzip profile.proto（v2 CPU 与内存，无第三方 Go 依赖）
./bin/plua -i call.pro -proto call.pb.gz
./bin/plua -i mem_ALLOC_SIZE.pro -proto mem_alloc.pb.gz
go tool pprof -top call.pb.gz
go tool pprof -sample_index=samples -top call.pb.gz
go tool pprof -top mem_alloc.pb.gz

# 同时生成
./bin/plua -i call.pro -flame call.fl -proto call.pb.gz -pprof call.prof
```

`-collapsed` 是 `-flame` 的别名。`-proto` 输出叶帧在前的栈，function/location ID 合法、字符串表索引 0 为空，并从 ` at file:line` 解析 pprof 行号。SIGPROF 与 Windows 定时器导出 `samples/count` 和估计 `cpu/nanoseconds`、CPU period，权重为 count × 间隔。count 后端只导出 `samples/count`，period 为名义 `instructions/count`，绝不虚构 CPU 纳秒。内存 v2 导出 `alloc_objects`/`alloc_space` 或 `inuse_objects`/`inuse_space`，space = count × `mem_rate`。同时开启内存采样可能缩短部分 count hook 间隔。不虚构时间戳或持续时间。

`-proto` 仍然拒绝旧版/v1 文件（缺少类型与周期元数据）。`show.sh` 会同时写出 `-proto`（`.pb.gz`）和旧 `-pprof`，并在可用时优先用 proto 生成调用图。

### 精度与转换器测试

```shell
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build -j2
ctest --test-dir build --output-on-failure
(cd tools && go test ./... -v)
# 可选统计实验，不作为 CI 时间阈值：
./bin/precision_test --experiment
# 可重复开销数字（见 test/OVERHEAD.md）：
./bin/overhead_bench
```

确定性测试注入已投递 SIGPROF tick，精确检查权重/叶帧归因：长 C 边界批次、C→Lua 回调、pending stop、尾调用消帧、协程重复恢复、全局关闭/重启和独立 State。Windows 仅运行 count 后端检查。转换器测试覆盖元数据、单位、栈顺序、ID、截断/畸形输入、旧格式/火焰图输出，并真实调用 `go tool pprof -top` 验证 CPU/count fixture。可选实验消耗 600ms C CPU，报告相对名义 60 tick 的偏差，不使用易抖动的统计断言。

### 可选依赖

- **FlameGraph**：若本地没有 `flamegraph.pl`，`show.sh` 会尝试自动下载
- **Graphviz**：用于调用图 PNG（`dot`）
- **pprof**：`go install github.com/google/pprof@latest`

### 批量生成可视化

```shell
cd tools
./show.sh ../test
```

每个 `.pro` 可产出：`.fl`（折叠堆栈）、`.svg`（火焰图）、`.pb.gz`（现代 pprof）、`.prof`（旧 pprof），以及可选的 `.dot` / `.png` 调用图。

---

## 示例

### CPU 火焰图与调用图

![call](test/call.png)

### 内存分配图

![mem_ALLOC_SIZE](test/mem_ALLOC_SIZE.png)

---

## 明确不做（wontfix）

**Lua 5.1 / LuaJIT。** pLua 建立在 Lua 5.2+ 公共 API 上（`luaL_newlib`、`luaL_checkversion`、`luaL_requiref`，以及 5.2 的整数与 registry 行为）。LuaJIT 的 tracing JIT 与 debug hook 是另一套 VM；要做忠实后端等于另起一个项目。构建期会以 `#error` 拒绝 5.1/JIT。

**完整原生 C 栈展开。** Issue #9 已据此关闭。信号 / 定时器回调只递增无锁计数器：在其中走 DWARF / Win64 展开表、分配或加锁都不是 signal-safe 的。公共 Lua debug API 只能把 C 帧标成 `[C]`，没有指令指针。因此 pLua 通过边界快照把长 C 调用归给 Lua 调用者，并在文档中说明剩余限制（快照过时、信号合并、未注册协程、其它原生线程）。

---

## 相关项目

- [lua-family-bucket](https://github.com/esrrhs/lua-family-bucket)
- [hookso](https://github.com/esrrhs/hookso)（Linux 进程注入辅助工具）
