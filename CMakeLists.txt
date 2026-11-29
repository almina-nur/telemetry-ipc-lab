cmake_minimum_required(VERSION 3.20)
project(telemetry_ipc_lab LANGUAGES CXX)

find_package(Threads REQUIRED)

add_executable(telemetry_ipc src/telemetry.cpp)
target_compile_features(telemetry_ipc PRIVATE cxx_std_17)
set_target_properties(telemetry_ipc PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(telemetry_ipc PRIVATE Threads::Threads)
if(MSVC)
    target_compile_options(telemetry_ipc PRIVATE /W4 /permissive-)
else()
    target_compile_options(telemetry_ipc PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    add_test(NAME telemetry_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ipc.py"
                "$<TARGET_FILE:telemetry_ipc>")
    set_tests_properties(telemetry_integration PROPERTIES TIMEOUT 60)
endif()
