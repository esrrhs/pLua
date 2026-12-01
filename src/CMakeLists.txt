set(PLUA_SOURCES
    plua.cpp
    plua_common.cpp
    plua_session.cpp
    plua_stack.cpp
    plua_io.cpp
    plua_cpu.cpp
    plua_mem.cpp
)

add_library(plua SHARED ${PLUA_SOURCES})
target_include_directories(plua PRIVATE ${LUA_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})

# Produce libplua.so / libplua.dylib / libplua.dll so require("libplua") works
# consistently across platforms. On Windows this yields libplua.dll.
set_target_properties(plua PROPERTIES PREFIX "lib" OUTPUT_NAME "plua")

find_package(Threads)
if(Threads_FOUND)
    target_link_libraries(plua PRIVATE Threads::Threads)
endif()

if(APPLE)
    set_target_properties(plua PROPERTIES
        LINK_FLAGS "-undefined dynamic_lookup"
        SUFFIX ".dylib"
    )
    # Also emit libplua.so so Lua package.cpath patterns that look for .so work.
    add_custom_command(TARGET plua POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy
            "$<TARGET_FILE:plua>"
            "$<TARGET_FILE_DIR:plua>/libplua.so"
        COMMENT "Copy libplua.dylib to libplua.so for Lua package.cpath"
    )
endif()

if(WIN32)
    # Export luaopen_* for require()
    set_target_properties(plua PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    target_link_libraries(plua PRIVATE winmm)
endif()

if(LUA_LIBRARIES)
    # Usually not required for a Lua C module (symbols come from the host),
    # but link when CMake provides them (helps some Windows toolchains).
    if(WIN32)
        target_link_libraries(plua PRIVATE ${LUA_LIBRARIES})
    endif()
endif()

install(TARGETS plua
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
    ARCHIVE DESTINATION lib
)
