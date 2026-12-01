package = "plua"
version = "scm-1"
source = {
   url = "git+https://github.com/esrrhs/pLua.git"
}
description = {
   summary = "Lua CPU and memory profiler with pprof / FlameGraph export",
   detailed = [[
      pLua is a shared-library profiler for Lua 5.2–5.4. It samples CPU
      (POSIX SIGPROF or a Windows process-CPU timer, with a VM-count fallback)
      and memory allocations, writes .pro files, and ships a Go converter
      for FlameGraph and modern pprof profiles.
   ]],
   homepage = "https://github.com/esrrhs/pLua",
   license = "MIT"
}
dependencies = {
   "lua >= 5.2, < 5.5"
}
build = {
   type = "builtin",
   modules = {
      libplua = {
         sources = {
            "src/plua.cpp",
            "src/plua_common.cpp",
            "src/plua_session.cpp",
            "src/plua_stack.cpp",
            "src/plua_io.cpp",
            "src/plua_cpu.cpp",
            "src/plua_mem.cpp",
         },
         incdirs = { "src" }
      }
   },
   platforms = {
      unix = {
         modules = {
            libplua = {
               sources = {
                  "src/plua.cpp",
                  "src/plua_common.cpp",
                  "src/plua_session.cpp",
                  "src/plua_stack.cpp",
                  "src/plua_io.cpp",
                  "src/plua_cpu.cpp",
                  "src/plua_mem.cpp",
               },
               incdirs = { "src" },
               libraries = { "pthread" }
            }
         }
      },
      macosx = {
         modules = {
            libplua = {
               sources = {
                  "src/plua.cpp",
                  "src/plua_common.cpp",
                  "src/plua_session.cpp",
                  "src/plua_stack.cpp",
                  "src/plua_io.cpp",
                  "src/plua_cpu.cpp",
                  "src/plua_mem.cpp",
               },
               incdirs = { "src" },
               libraries = { "pthread" }
            }
         }
      }
   }
}
