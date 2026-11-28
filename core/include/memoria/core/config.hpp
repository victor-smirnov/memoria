
// Copyright 2018 Victor Smirnov
// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#if __cplusplus < 202302L
#error "C++23 is required for Memoria"
#endif

#ifndef __linux__
#error "Memoria supports only Linux"
#endif

#define MMA_LINUX
#define MMA_POSIX

#ifdef __clang__
#define MMA_CLANG
#endif


#   define MMA_V1_ALWAYS_INLINE __attribute__((always_inline))
#   define MMA_LIKELY(expr) __builtin_expect((expr),1)
#   define MMA_UNLIKELY(expr) __builtin_expect((expr),0)

#if defined(MMA_CLANG)
#   pragma clang diagnostic ignored "-Woverloaded-virtual"
#   pragma clang diagnostic ignored "-Wunused-private-field"
#   pragma clang diagnostic ignored "-Wunused-command-line-argument"
#endif


#   define MMA_NODISCARD [[nodiscard]]
#   define MMA_HAS_INT128 1

#ifndef MMA_SOURCE
#   define MMA_JOIN( X, Y ) MMA_INT0_JOIN( X, Y )
#   define MMA_INT0_JOIN( X, Y ) MMA_INT1_JOIN(X,Y)
#   define MMA_INT1_JOIN( X, Y ) X##Y

#   define MMA_STRINGIFY(x) #x
#   define MMA_TOSTRING(x) MMA_STRINGIFY(x)

#   define MMA_AT MMA_TOSTRING(__LINE__)

#   define MMA_SOURCE (__FILE__ ":" MMA_AT)
#   define MMA_RAW_SOURCE (__FILE__ ":" MMA_AT)
#   define MA_SRC MMA_SOURCE
#   define MMA_SRC MMA_SOURCE
#   define MA_RAW_SRC MMA_RAW_SOURCE
#endif


#ifndef MMA_ICU_CXX_NS
#   define MMA_ICU_CXX_NS icu_60
#endif

// Packed stucts mutators must be designed in the SAFE way by default,
// that means if OOM occurs, then resizing and repeating the mutator must
// return the structure into consistent state.

// This is currently a documentation tag marking mutator methods of packed
// structutres whaich are known to leave structure in an
// inconsistent state in case of Out-Of-Memory error. Before
// mutating a structure with such method, a deep copy of the entire
// strucuture must be performed for rollbacking.

#define MMA_PKD_OOM_UNSAFE

// It's not yet known if all packed struct mutators are OOM-safe, so,
// until refactoring is done, they should
// be considered unsafe, unless OOM-safety is explicitly specified with
// MMA_PKD_OOM_SAFE macro tag.

#define MMA_PKD_OOM_SAFE

#define MMA_DECLARE_EXPLICIT_CU_LINKING(Name) \
    extern int Name##_compilation_referencing_tag(); \
    static int Name##_compilation_unit_tag_var = Name##_compilation_referencing_tag()

#define MMA_DEFINE_EXPLICIT_CU_LINKING(Name) \
    int Name##_compilation_referencing_tag() {return 0;}

#define MEMORIA_API

// Only little endian is currently supported
#define MEMORIA_LITTLE_ENDIAN 1
