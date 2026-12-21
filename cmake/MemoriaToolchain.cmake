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

# The GCC installation the build uses, included before project() by the top
# level and by the standalone MBT build.
#
# MEMORIA_GCC_ROOT is the prefix of a GCC built outside the system (the
# presets use $HOME/opt/gcc-16.2). When it is set, the C and C++ compilers are
# its bin/gcc and bin/g++, and every executable and shared library gets an
# rpath to its lib64, so that at run time the binaries load that GCC's
# libstdc++.so.6 (and libasan, libtsan, libubsan) instead of the older system
# ones. Libraries built by the system compilers (Writ/C++ from Logos, Boost,
# ICU, fmt) need only symbols the newer libstdc++ also has, so one process
# uses one libstdc++.
#
# When it is empty, CMAKE_C_COMPILER and CMAKE_CXX_COMPILER are used as given;
# they must be GCC 16 or later unless BUILD_CORE_ONLY is on.

set(MEMORIA_GCC_ROOT "" CACHE PATH
    "Prefix of the GCC installation to build with (bin/gcc, bin/g++, lib64); empty: use CMAKE_<LANG>_COMPILER as given")

if (MEMORIA_GCC_ROOT)
  foreach(_memoria_gcc_file bin/gcc bin/g++ lib64/libstdc++.so.6)
    if (NOT EXISTS "${MEMORIA_GCC_ROOT}/${_memoria_gcc_file}")
      message(FATAL_ERROR
        "MEMORIA_GCC_ROOT is '${MEMORIA_GCC_ROOT}', but '${MEMORIA_GCC_ROOT}/${_memoria_gcc_file}' does not exist. "
        "Install GCC 16.2 there (README.md, \"Toolchain\") or pass -DMEMORIA_GCC_ROOT=<prefix of GCC 16.2>.")
    endif()
  endforeach()

  set(CMAKE_C_COMPILER   "${MEMORIA_GCC_ROOT}/bin/gcc")
  set(CMAKE_CXX_COMPILER "${MEMORIA_GCC_ROOT}/bin/g++")

  # RUNPATH, not LD_LIBRARY_PATH: the binaries run the same from ctest, from a
  # shell and from a debugger. The *_INIT variables seed the cache at the first
  # configure, so try_compile and try_run see the flag too.
  set(_memoria_gcc_rpath "-Wl,-rpath,${MEMORIA_GCC_ROOT}/lib64")
  string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT    " ${_memoria_gcc_rpath}")
  string(APPEND CMAKE_SHARED_LINKER_FLAGS_INIT " ${_memoria_gcc_rpath}")
  string(APPEND CMAKE_MODULE_LINKER_FLAGS_INIT " ${_memoria_gcc_rpath}")
endif()
