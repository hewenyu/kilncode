cmake_minimum_required(VERSION 3.18)
project(kilncode VERSION 0.1.0 LANGUAGES CXX)

if(NOT UNIX)
    message(FATAL_ERROR "KilnCode uses POSIX files and processes. On Windows, build inside WSL.")
endif()

find_package(CURL REQUIRED)
find_path(JSON_INCLUDE_DIR nlohmann/json.hpp REQUIRED)

add_executable(kilncode
    src/main.cpp src/common.cpp src/agent.cpp src/protocol.cpp src/http.cpp
    src/tools.cpp src/files.cpp src/shell.cpp src/session.cpp src/history.cpp
    src/peers.cpp src/terminal.cpp src/swarm.cpp)
target_compile_features(kilncode PRIVATE cxx_std_20)
target_compile_definitions(kilncode PRIVATE KILNCODE_VERSION="${PROJECT_VERSION}")
target_compile_options(kilncode PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(kilncode SYSTEM PRIVATE "${JSON_INCLUDE_DIR}")
target_link_libraries(kilncode PRIVATE CURL::libcurl)

install(TARGETS kilncode RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        foreach(suite cli teams)
            add_test(NAME ${suite} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py" $<TARGET_FILE:kilncode>)
            set_tests_properties(${suite} PROPERTIES TIMEOUT 90)
        endforeach()
    endif()
endif()
