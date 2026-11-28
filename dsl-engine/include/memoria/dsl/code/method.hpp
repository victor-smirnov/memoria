
// Copyright 2023 Victor Smirnov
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

#include <memoria/core/types.hpp>

#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>

#include <string_view>

// DSL code records: tiny-map records in a Writ document (ADR 0062 R11d).

namespace memoria::dsl {

struct Argument: public logos::writ::TinyObjectBase {
    static constexpr NamedCode NAME         = NamedCode(1, "name");
    static constexpr NamedCode METADATA     = NamedCode(2, "metadata");
    static constexpr NamedCode TYPE         = NamedCode(3, "type");
    static constexpr uint64_t  FIELDS       = 3;

public:
    explicit Argument(logos::writ::TinyMapView object):
        logos::writ::TinyObjectBase(std::move(object))
    {}

    explicit Argument(const logos::writ::Object& object):
        logos::writ::TinyObjectBase(object)
    {}
};


struct Method: public logos::writ::TinyObjectBase {
    static constexpr NamedCode NAME         = NamedCode(1, "name");
    static constexpr NamedCode METADATA     = NamedCode(2, "metadata");
    static constexpr NamedCode ARGUMENTS    = NamedCode(3, "arguments");
    static constexpr NamedCode CONSTANTS    = NamedCode(4, "constants");
    static constexpr NamedCode RETURN_TYPE  = NamedCode(5, "return_type");
    static constexpr NamedCode CODE         = NamedCode(6, "code");
    static constexpr uint64_t  FIELDS       = 6;

public:
    explicit Method(logos::writ::TinyMapView object):
        logos::writ::TinyObjectBase(std::move(object))
    {}

    // The method's name; empty when absent or not a string.
    std::string_view name() const {
        auto v = get(static_cast<uint8_t>(NAME.code()));
        if (v) {
            if (auto s = v->as_str()) return *s;
        }
        return {};
    }

    logos::writ::ArrayOf<Argument> arguments() const {
        auto v = get(static_cast<uint8_t>(ARGUMENTS.code()));
        return v ? logos::writ::ArrayOf<Argument>(*v) : logos::writ::ArrayOf<Argument>{};
    }
};

}
