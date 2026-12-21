#!/bin/bash
# Builds Memoria against the oldest Logos it claims to build with
# (MEMORIA_LOGOS_WRIT_VERSION, cmake/LogosWrit.cmake) and runs its tests.
#
#   scripts/check-logos-minimum.sh <logos-repo> <work-dir> [ctest args...]
#
# The Logos sources of that version are taken from <logos-repo> with
# `git archive` (the repository and its builds are not touched), at the commit
# that set the version, and Writ/C++ (liblogos-writ, peg_gen_cpp) is built in
# <work-dir>/logos-<version>-build. Memoria is configured in
# <work-dir>/memoria-<version> as build/dev is (GCC 16.2 from MEMORIA_GCC_ROOT,
# default $HOME/opt/gcc-16.2; CMake 4 from MEMORIA_CMAKE, default cmake on PATH),
# built, and tested (ctest -j16 --timeout 900, or the arguments given).
#
# Run it when the minimum changes and before a release; a newer Logos feature
# is used behind a probe (a Logos feature macro or a requires-expression), not
# by raising the minimum, unless Memoria cannot do without it.

set -eu

logos_repo="$1"
work="$2"
shift 2

here="$(cd "$(dirname "$0")/.." && pwd)"
version="$(sed -n 's/^set(MEMORIA_LOGOS_WRIT_VERSION \([0-9.]*\)).*/\1/p' "$here/cmake/LogosWrit.cmake")"
[ -n "$version" ] || { echo "no MEMORIA_LOGOS_WRIT_VERSION in cmake/LogosWrit.cmake" >&2; exit 2; }

# The commit that set the version (the oldest with it).
commit="$(git -C "$logos_repo" log --format=%H -S"VERSION $version " -- CMakeLists.txt | tail -1)"
[ -n "$commit" ] || { echo "no Logos commit sets version $version" >&2; exit 2; }
echo "Logos $version: $(git -C "$logos_repo" log -1 --format='%h %ad %s' --date=short "$commit")"

src="$work/logos-$version"
lbuild="$work/logos-$version-build"
mbuild="$work/memoria-$version"
mkdir -p "$src" "$lbuild" "$mbuild"
if [ ! -f "$src/CMakeLists.txt" ]; then
    git -C "$logos_repo" archive "$commit" | tar -x -C "$src"
fi

llvm=/usr/lib/llvm-20/lib/cmake
(cd "$lbuild" && /usr/bin/cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_COMPILER=clang++-20 -DCMAKE_C_COMPILER=clang-20 \
    -DLOGOS_LLVM_DIR=$llvm/llvm -DLOGOS_CLANG_DIR=$llvm/clang -DLOGOS_MLIR_DIR=$llvm/mlir "$src" > configure.log \
    && ninja lib/logos/writ/liblogos-writ.so peg_gen_cpp > build.log)

cmake_bin="${MEMORIA_CMAKE:-cmake}"
(cd "$mbuild" && "$cmake_bin" -G Ninja "$here" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO=-O2 -g -fno-omit-frame-pointer" \
    "-DCMAKE_C_FLAGS_RELWITHDEBINFO=-O2 -g -fno-omit-frame-pointer" \
    -DMEMORIA_GCC_ROOT="${MEMORIA_GCC_ROOT:-$HOME/opt/gcc-16.2}" -DMEMORIA_CXX_STANDARD=26 -DMEMORIA_REFLECTION=ON \
    -DLogosWrit_DIR="$lbuild" ${CMAKE_PREFIX_PATH:+-DCMAKE_PREFIX_PATH="$CMAKE_PREFIX_PATH"} > configure.log \
    && ninja > build.log)

cd "$mbuild"
if [ $# -eq 0 ]; then
    set -- -j16 --timeout 900
fi
ctest "$@"
