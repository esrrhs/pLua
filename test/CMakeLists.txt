add_executable(unit_test unit_test.cpp)
target_include_directories(unit_test PRIVATE ${LUA_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(unit_test PRIVATE plua ${LUA_LIBRARIES} ${CMAKE_DL_LIBS})

add_test(NAME CppUnitTest COMMAND unit_test)

if(LUA_EXECUTABLE)
    add_test(NAME LuaUnitTest COMMAND ${LUA_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_unit.lua
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()

# Multi-state tests need the C++ harness (two lua_State* in one process)
add_test(NAME CppMultiStateTest COMMAND unit_test --multistate)

add_executable(precision_test precision_test.cpp)
target_include_directories(precision_test PRIVATE ${LUA_INCLUDE_DIR})
target_link_libraries(precision_test PRIVATE plua ${LUA_LIBRARIES} ${CMAKE_DL_LIBS})
add_test(NAME PrecisionDeterministicTest COMMAND precision_test)
if(GO_EXECUTABLE)
    add_test(NAME ConverterGoTest COMMAND ${GO_EXECUTABLE} test ./...
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/tools)
endif()

add_executable(overhead_bench overhead_bench.cpp)
target_include_directories(overhead_bench PRIVATE ${LUA_INCLUDE_DIR})
target_link_libraries(overhead_bench PRIVATE plua ${LUA_LIBRARIES} ${CMAKE_DL_LIBS})
# Runnable locally and in CI without pass/fail thresholds (prints a table).
add_test(NAME OverheadBenchSmoke COMMAND overhead_bench 1)

add_executable(regression_test regression_test.cpp)
target_include_directories(regression_test PRIVATE ${LUA_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(regression_test PRIVATE plua ${LUA_LIBRARIES} ${CMAKE_DL_LIBS})
find_package(Threads)
if(Threads_FOUND)
    target_link_libraries(regression_test PRIVATE Threads::Threads)
endif()
add_test(NAME RegressionTest COMMAND regression_test)
