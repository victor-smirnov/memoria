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

# Memoria's QUIC layer on the reactor (docs/hrpc-quic.md, "Refactor"): the
# per-CPU UDP endpoints, QUIC connections on ngtcp2 with OpenSSL's QUIC TLS
# API, the application registry that dispatches a connection by its ALPN,
# and the TLS core (OpenSSL's initialization, SslCall, TLS contexts) that
# HttpLib's TLS streams use too. HTTP/3 (HttpLib) and HRPC run on top of it.
# The packages come from pkg-config; without them the library is not built.

find_package(PkgConfig REQUIRED)
pkg_check_modules(MEMORIA_QUIC_OPENSSL IMPORTED_TARGET openssl>=3.5)
# 1.15 for its glitch limits.
pkg_check_modules(MEMORIA_QUIC_NGTCP2 IMPORTED_TARGET libngtcp2>=1.15 libngtcp2_crypto_ossl>=1.15)

if (NOT MEMORIA_QUIC_OPENSSL_FOUND OR NOT MEMORIA_QUIC_NGTCP2_FOUND)
  message(STATUS "QUIC: OpenSSL >= 3.5 (libssl-dev) or ngtcp2 >= 1.15 with crypto_ossl (libngtcp2-dev, "
                 "libngtcp2-crypto-ossl-dev) not found; the QUIC library is not built")
  set(MEMORIA_QUIC_FOUND OFF CACHE INTERNAL "")
  return()
endif()
set(MEMORIA_QUIC_FOUND ON CACHE INTERNAL "")

add_library(QuicLib STATIC)
set_target_properties(QuicLib PROPERTIES OUTPUT_NAME memoria_quic)

file(GLOB_RECURSE QUIC_HEADERS include/*.hpp)
file(GLOB QUIC_SOURCES quic/*.cpp quic/*.hpp)

target_sources(QuicLib PRIVATE ${QUIC_HEADERS} ${QUIC_SOURCES})

target_include_directories(QuicLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/quic/include>
)

# The public headers name OpenSSL's and ngtcp2's types: applications drive
# their streams through ngtcp2 themselves.
target_link_libraries(QuicLib PUBLIC ReactorLib PkgConfig::MEMORIA_QUIC_OPENSSL PkgConfig::MEMORIA_QUIC_NGTCP2)

# Exception-free (docs/error-model.md): the compiler checks it.
target_compile_options(QuicLib PRIVATE -fno-exceptions)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/quic
)

# HRPC directly over QUIC (docs/hrpc-quic.md): the reactor's HRPC transport
# on this library's connections. Its source sits with the reactor's other
# transports; it is a library of its own because ReactorLib is below QuicLib.
add_library(HRPCQuicLib STATIC)
set_target_properties(HRPCQuicLib PROPERTIES OUTPUT_NAME memoria_hrpc_quic)
target_sources(HRPCQuicLib PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../reactor/reactor/hrpc/quic/quic.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../reactor/include/memoria/reactor/hrpc/quic.hpp
)
target_link_libraries(HRPCQuicLib PUBLIC QuicLib ReactorLib RuntimeApi)
target_compile_options(HRPCQuicLib PRIVATE -fno-exceptions)
