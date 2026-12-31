cmake_minimum_required(VERSION 3.25)
project(kilncode VERSION 1.0.0 LANGUAGES C CXX)
set(KILNCODE_VERSION "${PROJECT_VERSION}" CACHE STRING "Version embedded in kilncode")

if(NOT UNIX)
    message(FATAL_ERROR "Kiln Code uses POSIX files and processes. On Windows, build inside WSL.")
endif()

if(APPLE)
    set(_kiln_had_ignore_prefix FALSE)
    if(DEFINED CMAKE_IGNORE_PREFIX_PATH)
        set(_kiln_had_ignore_prefix TRUE)
        set(_kiln_saved_ignore_prefix "${CMAKE_IGNORE_PREFIX_PATH}")
    endif()
    set(_kiln_had_prefix_path FALSE)
    if(DEFINED CMAKE_PREFIX_PATH)
        set(_kiln_had_prefix_path TRUE)
        set(_kiln_saved_prefix_path "${CMAKE_PREFIX_PATH}")
        list(FILTER CMAKE_PREFIX_PATH EXCLUDE REGEX "^(/opt/homebrew|/usr/local)(/|$)")
    endif()
    set(_kiln_had_no_curl_cmake FALSE)
    if(DEFINED CURL_NO_CURL_CMAKE)
        set(_kiln_had_no_curl_cmake TRUE)
        set(_kiln_saved_no_curl_cmake "${CURL_NO_CURL_CMAKE}")
    endif()
    set(_kiln_had_disable_pkgconfig FALSE)
    if(DEFINED CMAKE_DISABLE_FIND_PACKAGE_PkgConfig)
        set(_kiln_had_disable_pkgconfig TRUE)
        set(_kiln_saved_disable_pkgconfig "${CMAKE_DISABLE_FIND_PACKAGE_PkgConfig}")
    endif()

    list(APPEND CMAKE_IGNORE_PREFIX_PATH
        /opt/homebrew /usr/local /opt/homebrew/opt/curl /usr/local/opt/curl)
    set(CURL_NO_CURL_CMAKE ON)
    set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig ON)
    find_package(CURL REQUIRED)

    if(_kiln_had_ignore_prefix)
        set(CMAKE_IGNORE_PREFIX_PATH "${_kiln_saved_ignore_prefix}")
    else()
        unset(CMAKE_IGNORE_PREFIX_PATH)
    endif()
    if(_kiln_had_prefix_path)
        set(CMAKE_PREFIX_PATH "${_kiln_saved_prefix_path}")
    else()
        unset(CMAKE_PREFIX_PATH)
    endif()
    if(_kiln_had_no_curl_cmake)
        set(CURL_NO_CURL_CMAKE "${_kiln_saved_no_curl_cmake}")
    else()
        unset(CURL_NO_CURL_CMAKE)
    endif()
    if(_kiln_had_disable_pkgconfig)
        set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig "${_kiln_saved_disable_pkgconfig}")
    else()
        unset(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig)
    endif()

    foreach(_kiln_curl_path IN LISTS CURL_LIBRARIES CURL_INCLUDE_DIRS)
        if(_kiln_curl_path MATCHES "^(/opt/homebrew|/usr/local)(/|$)")
            message(FATAL_ERROR
                "macOS builds must use system libcurl, not non-system path: ${_kiln_curl_path}")
        endif()
    endforeach()
else()
    find_package(CURL REQUIRED)
endif()
if(NOT APPLE)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()
find_package(Threads REQUIRED)
include(FetchContent)
find_path(JSON_INCLUDE_DIR nlohmann/json.hpp HINTS /opt/homebrew/include /usr/local/include)
if(NOT JSON_INCLUDE_DIR)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/include.zip
        URL_HASH SHA256=a22461d13119ac5c78f205d3df1db13403e58ce1bb1794edc9313677313f4a9d)
    FetchContent_MakeAvailable(nlohmann_json)
    set(JSON_INCLUDE_DIR "${nlohmann_json_SOURCE_DIR}/include")
endif()
option(KILNCODE_USE_SYSTEM_FTXUI "Use system-installed FTXUI instead of pinned FetchContent archive" OFF)
if(KILNCODE_USE_SYSTEM_FTXUI)
    find_package(ftxui 6 CONFIG QUIET)
endif()
if(NOT TARGET ftxui::dom)
    set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(FTXUI_QUIET ON CACHE BOOL "" FORCE)
    FetchContent_Declare(ftxui
        URL https://codeload.github.com/ArthurSonzogni/FTXUI/tar.gz/refs/tags/v6.1.9
        URL_HASH SHA256=45819c1e54914783d4a1ca5633885035d74146778a1f74e1213cdb7b76340e71)
    FetchContent_MakeAvailable(ftxui)
    set_target_properties(component PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()
FetchContent_Declare(httplib
    URL https://codeload.github.com/yhirose/cpp-httplib/tar.gz/refs/tags/v0.20.1
    URL_HASH SHA256=b74b1c2c150be2841eba80192f64d93e9a6711985b3ae8aaa1a9cec4863d1dd9
    SOURCE_SUBDIR header-only)
FetchContent_MakeAvailable(httplib)

FetchContent_Declare(libyaml
    URL https://codeload.github.com/yaml/libyaml/tar.gz/refs/tags/0.2.5
    URL_HASH SHA256=fa240dbf262be053f3898006d502d514936c818e422afdcf33921c63bed9bf2e
    SOURCE_SUBDIR header-only)
FetchContent_MakeAvailable(libyaml)
add_library(kiln_yaml STATIC)
foreach(unit api reader scanner parser loader writer emitter dumper)
    target_sources(kiln_yaml PRIVATE "${libyaml_SOURCE_DIR}/src/${unit}.c")
endforeach()
target_compile_definitions(kiln_yaml PRIVATE YAML_VERSION_STRING="0.2.5"
    YAML_VERSION_MAJOR=0 YAML_VERSION_MINOR=2 YAML_VERSION_PATCH=5 YAML_DECLARE_STATIC)
target_include_directories(kiln_yaml PUBLIC "${libyaml_SOURCE_DIR}/include")

add_executable(kilncode
    src/main.cpp
    src/core/common.cpp src/core/auth_spec.cpp src/core/schema.cpp src/core/yaml_config.cpp
    src/core/config.cpp src/core/model_context.cpp src/core/providers.cpp src/core/effort.cpp src/core/workspace.cpp
    src/ipc/uds.cpp
    src/event/jsonl_store.cpp src/event/compactor.cpp src/event/session_query.cpp
    src/protocol/auth.cpp src/protocol/adapters.cpp src/protocol/responses_decoder.cpp src/protocol/adapters_request.cpp
    src/protocol/discovery.cpp src/protocol/http_sse_client.cpp src/protocol/retry_policy.cpp
    src/harness/files.cpp src/harness/file_harness.cpp src/harness/file_scanner.cpp src/harness/shell_runner.cpp
    src/harness/apply_patch.cpp src/harness/file_search.cpp src/harness/sandbox.cpp src/harness/pty_exec.cpp
    src/ops/history.cpp src/ops/forge.cpp
    src/corps/commander.cpp src/corps/tool_batch.cpp src/corps/turn_outcome.cpp src/corps/turn_steering.cpp src/corps/session_lifecycle.cpp src/corps/control.cpp src/corps/setup_wizard.cpp src/corps/setup_helpers.cpp
    src/corps/worker_entry.cpp src/corps/blackboard.cpp
    src/security/approval_broker.cpp src/security/permission_gate.cpp src/security/exec_policy.cpp
    src/swarm/wave_scheduler.cpp src/swarm/wave_process.cpp
    src/swarm/swarm_board.cpp src/swarm/swarm_board_store.cpp src/swarm/swarm_board_cli.cpp
    src/plugin/registry.cpp src/tools/bootstrap_tools.cpp src/tools/prompt_builder.cpp
    src/tui/terminal.cpp src/tui/terminal_input.cpp src/tui/terminal_frame.cpp
    src/tui/screen.cpp src/tui/markdown.cpp src/tui/activity.cpp src/tui/dock.cpp src/tui/app_ui.cpp
    src/web/server.cpp src/web/overview_server.cpp)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    config/defaults.json config/model-context.json ui/index.html ui/style.css ui/app.js
    ui/overview.html ui/overview.css ui/overview_cards.css ui/overview_render.js ui/overview.js)
file(READ config/defaults.json KILN_DEFAULTS)
file(READ config/model-context.json KILN_MODEL_CONTEXT)
# Keep arbitrary public IDs from terminating the C++ raw string.
string(REPLACE ")" "\\u0029" KILN_MODEL_CONTEXT "${KILN_MODEL_CONTEXT}")
file(READ ui/index.html KILN_HTML)
file(READ ui/style.css KILN_CSS)
file(READ ui/app.js KILN_JS)
file(READ ui/overview.html KILN_OVERVIEW_HTML)
file(READ ui/overview.css KILN_OVERVIEW_CSS_BASE)
file(READ ui/overview_cards.css KILN_OVERVIEW_CSS_CARDS)
set(KILN_OVERVIEW_CSS "${KILN_OVERVIEW_CSS_BASE}\n${KILN_OVERVIEW_CSS_CARDS}")
file(READ ui/overview_render.js KILN_OVERVIEW_JS_RENDER)
file(READ ui/overview.js KILN_OVERVIEW_JS_MAIN)
set(KILN_OVERVIEW_JS "${KILN_OVERVIEW_JS_RENDER}\n${KILN_OVERVIEW_JS_MAIN}")
configure_file(src/core/assets.hpp.in generated/assets.hpp @ONLY)
target_compile_features(kilncode PRIVATE cxx_std_20)
target_compile_definitions(kilncode PRIVATE KILNCODE_VERSION="${KILNCODE_VERSION}")
target_include_directories(kilncode PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(kilncode SYSTEM PRIVATE "${JSON_INCLUDE_DIR}" "${httplib_SOURCE_DIR}")
target_link_libraries(kilncode PRIVATE kiln_yaml CURL::libcurl ftxui::dom Threads::Threads)
if(NOT APPLE)
    target_link_libraries(kilncode PRIVATE OpenSSL::Crypto)
endif()
target_compile_options(kilncode PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS kilncode RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME contracts COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/contracts.py")
    foreach(suite cli_args clean_scope board_cli board_resume board_input board_stop board_interrupted board_outcome board_messages board_paging overview_live overview_partial overview_waves batch_context kernel collaboration swarm swarm_board extensions web overview rollback scans sessions protocols protocols_telemetry wave_recovery routing terminal terminal_exit tui_session providers onboarding catalog model_context activity cockpit steering_and_feedback forge_and_skills harness_alignment codex_parity_v2)
        add_test(NAME ${suite} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py" $<TARGET_FILE:kilncode>)
        set_tests_properties(${suite} PROPERTIES TIMEOUT 120)
    endforeach()
    # Keep the CPU comparison independent of concurrent CLI workloads.
    set_tests_properties(batch_context PROPERTIES RUN_SERIAL TRUE)
endif()
