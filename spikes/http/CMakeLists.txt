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

# The HTTP spikes (docs/http-design.md): can nghttp2, OpenSSL, ngtcp2,
# nghttp3 and llhttp run on the reactor's fibers? Each spike is a program
# that prints ok/FAIL lines and is run as a test (label "spike"). They are
# built by default so they keep compiling while the reactor changes; each
# needs system packages found through pkg-config and is skipped, with a
# message, when they are missing.

find_package(PkgConfig REQUIRED)

pkg_check_modules(SPIKE_OPENSSL IMPORTED_TARGET openssl>=3.5)
pkg_check_modules(SPIKE_NGHTTP2 IMPORTED_TARGET libnghttp2)
pkg_check_modules(SPIKE_NGTCP2 IMPORTED_TARGET libngtcp2 libngtcp2_crypto_ossl)
pkg_check_modules(SPIKE_NGHTTP3 IMPORTED_TARGET libnghttp3)
pkg_check_modules(SPIKE_LLHTTP IMPORTED_TARGET libllhttp)

if (NOT SPIKE_OPENSSL_FOUND)
    message(STATUS "HTTP spikes: OpenSSL >= 3.5 not found (libssl-dev); all HTTP spikes are skipped")
else()
    add_library(HttpSpikeCommon STATIC common/spike.cpp common/tls.cpp)
    target_link_libraries(HttpSpikeCommon PUBLIC ReactorLib PkgConfig::SPIKE_OPENSSL)
    target_include_directories(HttpSpikeCommon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(HttpSpikeCommon PRIVATE -fno-exceptions)

    add_executable(tls_errors_spike tls_errors_spike.cpp)
    target_link_libraries(tls_errors_spike PRIVATE HttpSpikeCommon)
    add_test(NAME tls_errors_spike COMMAND tls_errors_spike)
    set_tests_properties(tls_errors_spike PROPERTIES TIMEOUT 60 LABELS "spike" RUN_SERIAL TRUE)

    if (SPIKE_NGHTTP2_FOUND)
        add_executable(h2_spike h2_spike.cpp)
        target_link_libraries(h2_spike PRIVATE HttpSpikeCommon PkgConfig::SPIKE_NGHTTP2)
        add_test(NAME h2_spike COMMAND h2_spike)
        set_tests_properties(h2_spike PROPERTIES TIMEOUT 120 LABELS "spike" RUN_SERIAL TRUE)
    else()
        message(STATUS "HTTP spikes: libnghttp2 not found (libnghttp2-dev); the HTTP/2 spike is skipped")
    endif()

    if (SPIKE_NGTCP2_FOUND AND SPIKE_NGHTTP3_FOUND)
        add_executable(h3_spike h3_spike.cpp)
        target_link_libraries(h3_spike PRIVATE HttpSpikeCommon PkgConfig::SPIKE_NGTCP2 PkgConfig::SPIKE_NGHTTP3)
        add_test(NAME h3_spike COMMAND h3_spike)
        set_tests_properties(h3_spike PROPERTIES TIMEOUT 120 LABELS "spike" RUN_SERIAL TRUE)
    else()
        message(STATUS "HTTP spikes: libngtcp2, libngtcp2_crypto_ossl or libnghttp3 not found "
                       "(libngtcp2-dev, libngtcp2-crypto-ossl-dev, libnghttp3-dev); the HTTP/3 spike is skipped")
    endif()

    # ngtcp2 behaviour HRPC over QUIC relies on (docs/hrpc-quic.md, "Order of
    # work", step 2). Client and server in one process, no reactor.
    if (SPIKE_NGTCP2_FOUND)
        add_executable(quic_checks_spike quic_checks_spike.cpp)
        target_link_libraries(quic_checks_spike PRIVATE PkgConfig::SPIKE_NGTCP2 PkgConfig::SPIKE_OPENSSL)
        add_test(NAME quic_checks_spike COMMAND quic_checks_spike)
        set_tests_properties(quic_checks_spike PROPERTIES TIMEOUT 60 LABELS "spike")
    else()
        message(STATUS "HTTP spikes: libngtcp2 or libngtcp2_crypto_ossl not found "
                       "(libngtcp2-dev, libngtcp2-crypto-ossl-dev); the QUIC checks spike is skipped")
    endif()
    if (SPIKE_LLHTTP_FOUND)
        add_executable(h1_spike h1_spike.cpp)
        target_link_libraries(h1_spike PRIVATE HttpSpikeCommon PkgConfig::SPIKE_LLHTTP)
        add_test(NAME h1_spike COMMAND h1_spike)
        set_tests_properties(h1_spike PROPERTIES TIMEOUT 60 LABELS "spike" RUN_SERIAL TRUE)
    else()
        message(STATUS "HTTP spikes: libllhttp not found (libllhttp-dev); the HTTP/1.1 spike is skipped")
    endif()
endif()
