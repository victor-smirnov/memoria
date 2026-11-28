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

# Memoria's HTTP server and client on the reactor (docs/http-design.md):
# TLS over reactor TCP streams (OpenSSL), HTTP/1.1 (llhttp), HTTP/2 (nghttp2),
# HTTP/3 (nghttp3 on the QUIC layer of runtimes/quic, which also has the TLS
# core: OpenSSL's initialization, SslCall, TLS contexts).
# The packages come from pkg-config; without them the library, its tests and
# its benchmark are not built.

find_package(PkgConfig REQUIRED)
pkg_check_modules(MEMORIA_OPENSSL IMPORTED_TARGET openssl>=3.5)
pkg_check_modules(MEMORIA_LLHTTP IMPORTED_TARGET libllhttp)
# 1.68 for its flood limits (glitches, CONTINUATION, resets).
pkg_check_modules(MEMORIA_NGHTTP2 IMPORTED_TARGET libnghttp2>=1.68)
# 1.15 and 1.12 for their glitch limits.
pkg_check_modules(MEMORIA_NGTCP2 IMPORTED_TARGET libngtcp2>=1.15 libngtcp2_crypto_ossl>=1.15)
pkg_check_modules(MEMORIA_NGHTTP3 IMPORTED_TARGET libnghttp3>=1.12)

if (NOT MEMORIA_QUIC_FOUND OR NOT MEMORIA_OPENSSL_FOUND OR NOT MEMORIA_LLHTTP_FOUND OR NOT MEMORIA_NGHTTP2_FOUND OR
    NOT MEMORIA_NGTCP2_FOUND OR NOT MEMORIA_NGHTTP3_FOUND)
  message(STATUS "HTTP: the QUIC library (runtimes/quic), OpenSSL >= 3.5 (libssl-dev), llhttp (libllhttp-dev), nghttp2 >= 1.68 (libnghttp2-dev), "
                 "ngtcp2 >= 1.15 with crypto_ossl (libngtcp2-dev, libngtcp2-crypto-ossl-dev) or nghttp3 >= 1.12 "
                 "(libnghttp3-dev) not found; the HTTP library is not built")
  set(MEMORIA_HTTP_FOUND OFF CACHE INTERNAL "")
  return()
endif()
set(MEMORIA_HTTP_FOUND ON CACHE INTERNAL "")

add_library(HttpLib STATIC)
set_target_properties(HttpLib PROPERTIES OUTPUT_NAME memoria_http)

file(GLOB_RECURSE HTTP_HEADERS include/*.hpp)
file(GLOB HTTP_SOURCES http/*.cpp http/*.hpp)

target_sources(HttpLib PRIVATE ${HTTP_HEADERS} ${HTTP_SOURCES})

target_include_directories(HttpLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/http/include>
)

# The public headers name OpenSSL's SSL types and llhttp's parser; nghttp2
# and nghttp3 stay inside, but the tests build HTTP/2 frames with nghttp2's
# HPACK encoder and QUIC packets with ngtcp2 (QuicLib's).
target_link_libraries(HttpLib PUBLIC QuicLib ReactorLib PkgConfig::MEMORIA_OPENSSL PkgConfig::MEMORIA_LLHTTP PkgConfig::MEMORIA_NGHTTP2
                      PkgConfig::MEMORIA_NGTCP2 PkgConfig::MEMORIA_NGHTTP3)

# Exception-free (docs/error-model.md): the compiler checks it.
target_compile_options(HttpLib PRIVATE -fno-exceptions)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/http
)

# HRPC over HTTP/2 and HTTP/3 (docs/hrpc-transport.md): the reactor's HRPC
# transport on this library's streams. Its source sits with the reactor's
# other transports; it is a library of its own because ReactorLib is below
# HttpLib.
add_library(HRPCHttpLib STATIC)
set_target_properties(HRPCHttpLib PROPERTIES OUTPUT_NAME memoria_hrpc_http)
target_sources(HRPCHttpLib PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../reactor/reactor/hrpc/http/http.cpp)
target_link_libraries(HRPCHttpLib PUBLIC HttpLib ReactorLib RuntimeApi)
target_compile_options(HRPCHttpLib PRIVATE -fno-exceptions)
