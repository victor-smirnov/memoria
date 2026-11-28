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

# Finds the libclang C++ API that MBT is built against.
#
# The Clang C++ API changes between major releases, so the major version is
# pinned by MEMORIA_LLVM_VERSION. ClangConfigVersion.cmake only accepts an
# exact major.minor request, which is why the major version is checked here
# instead of being passed to find_package(). Set Clang_DIR to use a Clang
# installed outside /usr/lib/llvm-<version>.

set(MEMORIA_LLVM_VERSION 21 CACHE STRING "Major LLVM/Clang version MBT is built against")

find_package(Clang CONFIG REQUIRED
  PATHS /usr/lib/llvm-${MEMORIA_LLVM_VERSION}
  NO_DEFAULT_PATH
)

string(REGEX MATCH "^[0-9]+" MEMORIA_FOUND_CLANG_MAJOR "${Clang_VERSION}")
if (NOT MEMORIA_FOUND_CLANG_MAJOR STREQUAL MEMORIA_LLVM_VERSION)
  message(FATAL_ERROR
    "MBT requires Clang ${MEMORIA_LLVM_VERSION}, found ${Clang_VERSION} at ${Clang_DIR}. "
    "Set MEMORIA_LLVM_VERSION or Clang_DIR.")
endif()

message(STATUS "MBT uses Clang ${Clang_VERSION} from ${Clang_DIR}")
