# Generate embedded asset header/source without exceeding C++ string literal
# length limits (-Woverlength-strings under -Wpedantic).

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/config/defaults.json" KILN_DEFAULTS)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/config/model-context.json" KILN_MODEL_CONTEXT)
# Keep arbitrary public IDs from terminating the C++ raw string.
string(REPLACE ")" "\\u0029" KILN_MODEL_CONTEXT "${KILN_MODEL_CONTEXT}")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/index.html" KILN_HTML)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/style.css" KILN_CSS)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/app.js" KILN_JS)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/overview.html" KILN_OVERVIEW_HTML)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/overview.css" KILN_OVERVIEW_CSS_BASE)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/overview_cards.css" KILN_OVERVIEW_CSS_CARDS)
set(KILN_OVERVIEW_CSS "${KILN_OVERVIEW_CSS_BASE}\n${KILN_OVERVIEW_CSS_CARDS}")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/overview_render.js" KILN_OVERVIEW_JS_RENDER)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ui/overview.js" KILN_OVERVIEW_JS_MAIN)
set(KILN_OVERVIEW_JS "${KILN_OVERVIEW_JS_RENDER}\n${KILN_OVERVIEW_JS_MAIN}")

function(_kiln_append_asset_fn _fn_name _content_var _out_var)
    set(_content "${${_content_var}}")
    string(FIND "${_content}" ")KILNASSET\"" _bad_delim)
    if(NOT _bad_delim EQUAL -1)
        message(FATAL_ERROR
            "Embedded asset '${_fn_name}' contains forbidden raw-string delimiter )KILNASSET\"")
    endif()

    set(_chunk_target 16384)
    set(_line_limit 32768)
    string(LENGTH "${_content}" _len)
    set(_pos 0)
    set(_chunks "")

    while(_pos LESS _len)
        math(EXPR _rem "${_len} - ${_pos}")
        if(_rem LESS_EQUAL _chunk_target)
            set(_take ${_rem})
        else()
            string(SUBSTRING "${_content}" ${_pos} ${_chunk_target} _win)
            string(FIND "${_win}" "\n" _nl REVERSE)
            if(_nl GREATER -1)
                math(EXPR _take "${_nl} + 1")
            elseif(_rem LESS_EQUAL _line_limit)
                set(_take ${_rem})
            else()
                math(EXPR _tail_pos "${_pos} + ${_chunk_target}")
                math(EXPR _tail_len "${_line_limit} - ${_chunk_target}")
                string(SUBSTRING "${_content}" ${_tail_pos} ${_tail_len} _tail_win)
                string(FIND "${_tail_win}" "\n" _next_nl)
                if(_next_nl GREATER -1)
                    math(EXPR _take "${_chunk_target} + ${_next_nl} + 1")
                else()
                    # Single line exceeds 32768 bytes: split right after an ASCII byte (< 0x80)
                    # so multi-byte UTF-8 sequences are never split mid-character.
                    set(_take 0)
                    set(_scan ${_chunk_target})
                    while(_scan GREATER 0)
                        math(EXPR _byte_pos "${_pos} + ${_scan} - 1")
                        string(SUBSTRING "${_content}" ${_byte_pos} 1 _ch)
                        string(HEX "${_ch}" _hex)
                        if(_hex MATCHES "^[0-7][0-9a-fA-F]$")
                            set(_take ${_scan})
                            break()
                        endif()
                        math(EXPR _scan "${_scan} - 1")
                    endwhile()
                    if(_take EQUAL 0)
                        # Fallback if 16 KiB had zero ASCII bytes: split before a UTF-8 lead byte.
                        set(_scan ${_chunk_target})
                        while(_scan GREATER 0)
                            math(EXPR _byte_pos "${_pos} + ${_scan}")
                            string(SUBSTRING "${_content}" ${_byte_pos} 1 _ch)
                            string(HEX "${_ch}" _hex)
                            if(NOT _hex MATCHES "^[89abAB][0-9a-fA-F]$")
                                set(_take ${_scan})
                                break()
                            endif()
                            math(EXPR _scan "${_scan} - 1")
                        endwhile()
                    endif()
                    if(_take EQUAL 0)
                        message(FATAL_ERROR
                            "Embedded asset '${_fn_name}' cannot be split on a UTF-8 boundary")
                    endif()
                endif()
            endif()
        endif()

        string(SUBSTRING "${_content}" ${_pos} ${_take} _slice)
        string(APPEND _chunks "        R\"KILNASSET(" "${_slice}" ")KILNASSET\",\n")
        math(EXPR _pos "${_pos} + ${_take}")
    endwhile()

    set(_fn_code "const std::string& ${_fn_name}() {\n")
    string(APPEND _fn_code "    static const std::string value = join_chunks({\n")
    string(APPEND _fn_code "${_chunks}")
    string(APPEND _fn_code "    });\n")
    string(APPEND _fn_code "    return value;\n")
    string(APPEND _fn_code "}\n\n")

    set(_existing "${${_out_var}}")
    string(APPEND _existing "${_fn_code}")
    set(${_out_var} "${_existing}" PARENT_SCOPE)
endfunction()

function(_kiln_write_if_changed _path _content_var)
    set(_content "${${_content_var}}")
    set(_needs_write TRUE)
    if(EXISTS "${_path}")
        file(READ "${_path}" _existing)
        string(SHA256 _existing_hash "${_existing}")
        string(SHA256 _content_hash "${_content}")
        if(_existing_hash STREQUAL _content_hash)
            set(_needs_write FALSE)
        endif()
    endif()
    if(_needs_write)
        file(WRITE "${_path}" "${_content}")
    endif()
endfunction()

set(_kiln_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${_kiln_generated_dir}")

set(_kiln_assets_hpp "#pragma once
#include <string>

namespace kilncode::assets {
const std::string& defaults();
const std::string& model_context();
const std::string& html();
const std::string& css();
const std::string& js();
const std::string& overview_html();
const std::string& overview_css();
const std::string& overview_js();
} // namespace kilncode::assets
")

set(_kiln_assets_cpp "#include \"assets.hpp\"
#include <cstddef>
#include <initializer_list>
#include <string_view>

namespace kilncode::assets {
namespace {
std::string join_chunks(std::initializer_list<std::string_view> chunks) {
    std::size_t total = 0;
    for (const auto chunk : chunks) total += chunk.size();
    std::string out;
    out.reserve(total);
    for (const auto chunk : chunks) out.append(chunk.data(), chunk.size());
    return out;
}
} // namespace

")

_kiln_append_asset_fn(defaults KILN_DEFAULTS _kiln_assets_cpp)
_kiln_append_asset_fn(model_context KILN_MODEL_CONTEXT _kiln_assets_cpp)
_kiln_append_asset_fn(html KILN_HTML _kiln_assets_cpp)
_kiln_append_asset_fn(css KILN_CSS _kiln_assets_cpp)
_kiln_append_asset_fn(js KILN_JS _kiln_assets_cpp)
_kiln_append_asset_fn(overview_html KILN_OVERVIEW_HTML _kiln_assets_cpp)
_kiln_append_asset_fn(overview_css KILN_OVERVIEW_CSS _kiln_assets_cpp)
_kiln_append_asset_fn(overview_js KILN_OVERVIEW_JS _kiln_assets_cpp)

string(APPEND _kiln_assets_cpp "} // namespace kilncode::assets\n")

_kiln_write_if_changed("${_kiln_generated_dir}/assets.hpp" _kiln_assets_hpp)
_kiln_write_if_changed("${_kiln_generated_dir}/assets.cpp" _kiln_assets_cpp)
