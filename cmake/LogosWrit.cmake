# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Writ/C++ from Logos (ADR 0063 C2), included by the top level and by mbt.
# Memoria builds against one Logos minor: its ABI (liblogos-writ.so.0.<minor>);
# the package's version file accepts only that minor.
#
# Where: LogosWrit_DIR, or CMAKE_PREFIX_PATH, or else the tree of the logosc
# that LOGOSC names (or logosc on PATH): `logosc --print-prefix` is a Logos
# build directory (LogosWritConfig.cmake at its root) or an installed version
# tree (lib/cmake/LogosWrit).

set(MEMORIA_LOGOS_WRIT_VERSION 0.165)

find_package(LogosWrit ${MEMORIA_LOGOS_WRIT_VERSION} CONFIG QUIET)
if(NOT LogosWrit_FOUND AND NOT LogosWrit_CONSIDERED_VERSIONS)
    if(DEFINED ENV{LOGOSC})
        set(_memoria_logosc "$ENV{LOGOSC}")
    else()
        find_program(_memoria_logosc logosc)
    endif()
    if(_memoria_logosc)
        execute_process(COMMAND "${_memoria_logosc}" --print-prefix
            OUTPUT_VARIABLE _memoria_logos_prefix OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        foreach(_dir "${_memoria_logos_prefix}" "${_memoria_logos_prefix}/lib/cmake/LogosWrit")
            if(_memoria_logos_prefix AND EXISTS "${_dir}/LogosWritConfig.cmake")
                set(LogosWrit_DIR "${_dir}" CACHE PATH "Writ/C++ package (from logosc --print-prefix)" FORCE)
                break()
            endif()
        endforeach()
        find_package(LogosWrit ${MEMORIA_LOGOS_WRIT_VERSION} CONFIG QUIET)
    endif()
endif()
if(NOT LogosWrit_FOUND)
    if(LogosWrit_CONSIDERED_VERSIONS)
        message(FATAL_ERROR "Memoria needs Writ/C++ (Logos) ${MEMORIA_LOGOS_WRIT_VERSION}.x; found ${LogosWrit_CONSIDERED_VERSIONS} at ${LogosWrit_CONSIDERED_CONFIGS}")
    endif()
    message(FATAL_ERROR "Writ/C++ (Logos ${MEMORIA_LOGOS_WRIT_VERSION}) not found: pass -DLogosWrit_DIR=<logos-build>, "
        "or CMAKE_PREFIX_PATH=<prefix>/lib/logos/<slot>, or put logosc on PATH (or LOGOSC=<path to logosc>)")
endif()
message(STATUS "Writ/C++ ${LogosWrit_VERSION} from ${LogosWrit_DIR}")
