cmake_minimum_required(VERSION 3.18)
project(kilncode VERSION 0.1.0 LANGUAGES CXX)

if(NOT UNIX)
    message(FATAL_ERROR "KilnCode uses POSIX files and processes. On Windows, build inside WSL.")
endif()

find_package(CURL REQUIRED)
find_path(JSON_INCLUDE_DIR nlohmann/json.hpp REQUIRED)

add_executable(kilncode
    src/main.cpp src/common.cpp src/agent.cpp src/protocol.cpp src/http.cpp
    src/tools.cpp src/files.cpp src/shell.cpp src/session.cpp src/history.cpp)
target_compile_features(kilncode PRIVATE cxx_std_20)
target_compile_definitions(kilncode PRIVATE KILNCODE_VERSION="${PROJECT_VERSION}")
target_compile_options(kilncode PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(kilncode SYSTEM PRIVATE "${JSON_INCLUDE_DIR}")
target_link_libraries(kilncode PRIVATE CURL::libcurl)

find_path(EDIT_INCLUDE_DIR editline/readline.h)
find_library(EDIT_LIBRARY edit)
if(EDIT_INCLUDE_DIR AND EDIT_LIBRARY)
    target_include_directories(kilncode PRIVATE "${EDIT_INCLUDE_DIR}")
    target_link_libraries(kilncode PRIVATE "${EDIT_LIBRARY}")
    target_compile_definitions(kilncode PRIVATE KILNCODE_LIBEDIT)
endif()

install(TARGETS kilncode RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME cli COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli.py" $<TARGET_FILE:kilncode>)
        set_tests_properties(cli PROPERTIES TIMEOUT 90)
    endif()
endif()
