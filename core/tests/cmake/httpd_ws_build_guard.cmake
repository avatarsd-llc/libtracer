# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# #3091 — the WebSocket server link's build requirements, run by ctest in script mode
# (`cmake -P`). `httpd_ws_link.cpp` refuses, with `#error`, a build for an ESP-IDF version
# outside the supported range and a build with `CONFIG_HTTPD_QUEUE_WORK_BLOCKING` set. What is
# under test is a build REJECTION, which no compiled test binary can observe, so this drives
# the compiler itself over the REAL translation unit, the way bus_can_guard.cmake does:
#
#   ALLOWED                         -> must compile (the fake's supported version, option off).
#                                      Without it the arms below pass for any broken build.
#   BLOCKING (option set)           -> must FAIL naming CONFIG_HTTPD_QUEUE_WORK_BLOCKING.
#   VERSION  (each of 6.0.0-6.0.2, and 5.5.4)
#                                   -> must FAIL naming the required ESP-IDF versions.
#   6.0.3 and 5.5.5                 -> must compile.
#
# -fsyntax-only: `#error` stops the front end, so codegen and linking would buy nothing.
#
# Required -D arguments: LT_CXX, LT_INCLUDES (`|`-separated), LT_PROBE. Optional: LT_FLAGS
# (the build's CMAKE_CXX_FLAGS, `|`-separated, for a preset's own -I).

foreach(_arg LT_CXX LT_INCLUDES LT_PROBE)
    if(NOT DEFINED ${_arg})
        message(FATAL_ERROR "httpd_ws_build_guard.cmake: -D${_arg}=... is required")
    endif()
endforeach()

string(REPLACE "|" ";" _dirs "${LT_INCLUDES}")
set(_base -std=c++23 -fsyntax-only)
foreach(_d IN LISTS _dirs)
    if(NOT _d STREQUAL "")
        list(APPEND _base "-I${_d}")
    endif()
endforeach()
if(DEFINED LT_FLAGS AND NOT LT_FLAGS STREQUAL "")
    string(REPLACE "|" ";" _flags "${LT_FLAGS}")
    list(APPEND _base ${_flags})
endif()

# Compile the probe with @p ARGN; set <name>_rc and <name>_log in the caller's scope.
function(_guard_compile name)
    execute_process(COMMAND "${LT_CXX}" ${_base} ${ARGN} "${LT_PROBE}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(${name}_rc "${_rc}" PARENT_SCOPE)
    set(${name}_log "${_out}${_err}" PARENT_SCOPE)
endfunction()

function(_guard_version major minor patch)
    _guard_compile(v -DESP_IDF_VERSION_MAJOR=${major} -DESP_IDF_VERSION_MINOR=${minor}
                   -DESP_IDF_VERSION_PATCH=${patch})
    set(_v_rc "${v_rc}" PARENT_SCOPE)
    set(_v_log "${v_log}" PARENT_SCOPE)
endfunction()

_guard_compile(allowed)
if(NOT allowed_rc EQUAL 0)
    message(FATAL_ERROR "ALLOWED arm did not compile: every arm below would pass for the wrong "
                        "reason.\n${allowed_log}")
endif()

_guard_compile(blocking -DCONFIG_HTTPD_QUEUE_WORK_BLOCKING=1)
if(blocking_rc EQUAL 0)
    message(FATAL_ERROR "BLOCKING arm COMPILED: the link builds with the work queue option set.")
endif()
if(NOT blocking_log MATCHES "CONFIG_HTTPD_QUEUE_WORK_BLOCKING=n")
    message(FATAL_ERROR "BLOCKING arm failed, but not on the guard.\n${blocking_log}")
endif()

foreach(_refused "6;0;0" "6;0;1" "6;0;2" "5;5;4")
    _guard_version(${_refused})
    if(_v_rc EQUAL 0)
        message(FATAL_ERROR "VERSION arm ${_refused} COMPILED: it is outside the supported range.")
    endif()
    if(NOT _v_log MATCHES "requires ESP-IDF 5.5.5 or later in 5.5, or 6.0.3 or later")
        message(FATAL_ERROR "VERSION arm ${_refused} failed, but not on the guard.\n${_v_log}")
    endif()
endforeach()

foreach(_supported "6;0;3" "5;5;5")
    _guard_version(${_supported})
    if(NOT _v_rc EQUAL 0)
        message(FATAL_ERROR "VERSION arm ${_supported} did not compile: it is supported.\n${_v_log}")
    endif()
endforeach()

message(STATUS "httpd_ws_build_guard: OK — the supported build compiles, each refused one is "
               "rejected by name")
