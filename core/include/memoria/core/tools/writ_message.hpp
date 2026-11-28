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
// A flat SDN message ({"code": "GET_TASK", ...}) between a test runner and its
// workers (ADR 0062 R11h: they were Hermes documents).
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/strings/u8_string.hpp>

#include <logos/writ/text_parser.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace memoria {

class WritMessage {
    logos::writ::WritCtr doc_;

    Expected<logos::writ::Object> field(std::string_view key) const {
        auto v = doc_.root_object().get(key);
        if (!v) {
            return make_error(ErrorCode::NOT_FOUND, "message has no field {}", key);
        }
        return *v;
    }

public:
    explicit WritMessage(logos::writ::WritCtr doc): doc_(std::move(doc)) {}

    // Writ's error when `text` does not parse.
    static Expected<WritMessage> parse(std::string_view text) {
        MEMORIA_TRY_CONTEXT(auto doc, logos::writ::text_parse(text), "while parsing a message");
        return WritMessage(std::move(doc));
    }

    // ErrorCode::NOT_FOUND without the field, INVALID_ARGUMENT for another kind.
    Expected<U8String> str(std::string_view key) const {
        LOGOS_TRY(auto f, field(key));
        auto s = f.as_str();
        if (!s) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "message field {} is not a string", key);
        }
        return U8String(s->data(), s->size());
    }

    Expected<int64_t> i64(std::string_view key) const {
        LOGOS_TRY(auto f, field(key));
        auto i = f.as_i64();
        if (!i) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "message field {} is not an integer", key);
        }
        return *i;
    }
};

// `text` as an SDN string literal (test paths: no control characters).
inline U8String sdn_quote(std::string_view text) {
    std::string out("\"");
    for (char c: text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    out += '"';
    return U8String(out);
}

inline U8String sdn_quote(const U8String& text) {
    return sdn_quote(std::string_view(text.data(), text.size()));
}

}
