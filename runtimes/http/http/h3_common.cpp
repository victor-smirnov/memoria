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

#include "h3_common.hpp"

namespace memoria::http {

std::string_view h3_error_name(uint64_t code) noexcept
{
    switch (code) {
        case NGHTTP3_H3_NO_ERROR:                 return "H3_NO_ERROR";
        case NGHTTP3_H3_GENERAL_PROTOCOL_ERROR:   return "H3_GENERAL_PROTOCOL_ERROR";
        case NGHTTP3_H3_INTERNAL_ERROR:           return "H3_INTERNAL_ERROR";
        case NGHTTP3_H3_STREAM_CREATION_ERROR:    return "H3_STREAM_CREATION_ERROR";
        case NGHTTP3_H3_CLOSED_CRITICAL_STREAM:   return "H3_CLOSED_CRITICAL_STREAM";
        case NGHTTP3_H3_FRAME_UNEXPECTED:         return "H3_FRAME_UNEXPECTED";
        case NGHTTP3_H3_FRAME_ERROR:              return "H3_FRAME_ERROR";
        case NGHTTP3_H3_EXCESSIVE_LOAD:           return "H3_EXCESSIVE_LOAD";
        case NGHTTP3_H3_ID_ERROR:                 return "H3_ID_ERROR";
        case NGHTTP3_H3_SETTINGS_ERROR:           return "H3_SETTINGS_ERROR";
        case NGHTTP3_H3_MISSING_SETTINGS:         return "H3_MISSING_SETTINGS";
        case NGHTTP3_H3_REQUEST_REJECTED:         return "H3_REQUEST_REJECTED";
        case NGHTTP3_H3_REQUEST_CANCELLED:        return "H3_REQUEST_CANCELLED";
        case NGHTTP3_H3_REQUEST_INCOMPLETE:       return "H3_REQUEST_INCOMPLETE";
        case NGHTTP3_H3_MESSAGE_ERROR:            return "H3_MESSAGE_ERROR";
        case NGHTTP3_H3_CONNECT_ERROR:            return "H3_CONNECT_ERROR";
        case NGHTTP3_H3_VERSION_FALLBACK:         return "H3_VERSION_FALLBACK";
        case NGHTTP3_QPACK_DECOMPRESSION_FAILED:  return "QPACK_DECOMPRESSION_FAILED";
        case NGHTTP3_QPACK_ENCODER_STREAM_ERROR:  return "QPACK_ENCODER_STREAM_ERROR";
        case NGHTTP3_QPACK_DECODER_STREAM_ERROR:  return "QPACK_DECODER_STREAM_ERROR";
        default:                                  return "unknown error code";
    }
}

quic::QuicApplicationInfo h3_application_info(quic::QuicTransportParams params)
{
    quic::QuicApplicationInfo info;
    info.alpn = "h3";
    info.params = params;
    info.no_error_code = H3_NO_ERROR;
    info.excessive_load_code = H3_EXCESSIVE_LOAD;
    info.error_names = h3_error_name;
    return info;
}

Method method_of_name(std::string_view name) noexcept
{
    static constexpr std::pair<std::string_view, Method> methods[] = {
        {"GET", Method::GET}, {"HEAD", Method::HEAD}, {"POST", Method::POST}, {"PUT", Method::PUT},
        {"DELETE", Method::DELETE}, {"CONNECT", Method::CONNECT}, {"OPTIONS", Method::OPTIONS},
        {"TRACE", Method::TRACE}, {"PATCH", Method::PATCH},
    };
    for (auto& [n, m]: methods) {
        if (n == name) {
            return m;
        }
    }
    return Method::OTHER;
}

bool h3_server_owned_header(std::string_view name) noexcept
{
    return iequals(name, "content-length") || iequals(name, "transfer-encoding") ||
           iequals(name, "connection") || iequals(name, "date") || iequals(name, "keep-alive") ||
           iequals(name, "proxy-connection") || iequals(name, "upgrade") || iequals(name, "te");
}

}
