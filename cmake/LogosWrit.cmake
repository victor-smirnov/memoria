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
# Memoria builds with every Logos from MEMORIA_LOGOS_WRIT_VERSION on, not with
# one version only: 0.177.0 is the first with peg_gen_cpp's `lexer` meta key
# (dsl-engine/sql/grammars; 0.172.1, the minimum before, failed there: checked
# 2026-12-10, the full suite passes with 0.177.0). A newer Logos feature is
# used behind a probe (a feature macro, e.g. LOGOS_WRIT_BORROWED_READ_ONLY in
# writ_documents.hpp, or a requires-expression); the minimum is raised only
# when Memoria cannot do without one. scripts/check-logos-minimum.sh builds
# and tests Memoria against the minimum. The package's version file accepts
# only its own minor (also for a version range), so the package is found
# without a version and its version is checked here.
#
# Where: LogosWrit_DIR, or CMAKE_PREFIX_PATH, or else the tree of the logosc
# that LOGOSC names (or logosc on PATH): `logosc --print-prefix` is a Logos
# build directory (LogosWritConfig.cmake at its root) or an installed version
# tree (lib/cmake/LogosWrit).

set(MEMORIA_LOGOS_WRIT_VERSION 0.177.0)

find_package(LogosWrit CONFIG QUIET)
if(NOT LogosWrit_FOUND)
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
        find_package(LogosWrit CONFIG QUIET)
    endif()
endif()
if(NOT LogosWrit_FOUND)
    message(FATAL_ERROR "Writ/C++ (Logos ${MEMORIA_LOGOS_WRIT_VERSION} or newer) not found: pass -DLogosWrit_DIR=<logos-build>, "
        "or CMAKE_PREFIX_PATH=<prefix>/lib/logos/<slot>, or put logosc on PATH (or LOGOSC=<path to logosc>)")
endif()
if(LogosWrit_VERSION VERSION_LESS MEMORIA_LOGOS_WRIT_VERSION)
    message(FATAL_ERROR "Memoria needs Writ/C++ (Logos) ${MEMORIA_LOGOS_WRIT_VERSION} or newer; found ${LogosWrit_VERSION} at ${LogosWrit_DIR}")
endif()
message(STATUS "Writ/C++ ${LogosWrit_VERSION} from ${LogosWrit_DIR}")
