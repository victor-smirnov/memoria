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

// Small helpers over Writ values for the tables library.

#include <memoria/core/error.hpp>

#include <logos/writ/any_val.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/view.hpp>

#include <optional>
#include <string_view>

namespace memoria::tables::detail {

namespace lw = logos::writ;

inline lw::AnyVal ref_to(const void* p) noexcept {
    lw::AnyVal v;
    v.set_ref(p);
    return v;
}

inline lw::AnyVal small_int(int64_t v) noexcept { return lw::AnyVal::pod(v, uint8_t(lw::tc::WA_I56)); }
inline lw::AnyVal boolean(bool v) noexcept { return lw::AnyVal::pod_bool(v, uint8_t(lw::tc::WA_BOOL)); }

inline const lw::ObjectArray* array_of(lw::AnyVal v) noexcept {
    return lw::is_ref_of(v, lw::tc::ARRAY) ? reinterpret_cast<const lw::ObjectArray*>(v.resolve()) : nullptr;
}
inline const lw::ObjectMap* map_of(lw::AnyVal v) noexcept {
    return lw::is_ref_of(v, lw::tc::MAP) ? reinterpret_cast<const lw::ObjectMap*>(v.resolve()) : nullptr;
}
inline std::optional<std::string_view> str_of(lw::AnyVal v) noexcept { return lw::Object(v, nullptr).as_str(); }
inline std::optional<uint64_t> u64_of(lw::AnyVal v) noexcept { return lw::Object(v, nullptr).as_u64(); }
inline std::optional<int64_t> i64_of(lw::AnyVal v) noexcept { return lw::Object(v, nullptr).as_i64(); }
inline std::optional<bool> bool_of(lw::AnyVal v) noexcept { return lw::Object(v, nullptr).as_bool(); }

// `v` deep-copied into `doc`'s arena.
inline Expected<lw::AnyVal> copy_into(lw::WritCtr& doc, lw::AnyVal v)
{
    if (!v.is_ref()) {
        return v;
    }
    lw::DeepCopyState st(doc.holder());
    lw::AnyVal r = lw::deep_copy_anyval(v, st);
    if (st.failed || r.is_null()) {
        return make_error(ErrorCode::OUT_OF_SPACE, "a value could not be copied (too deep, or out of memory)");
    }
    return r;
}

// A document whose root is a copy of `v`; no document for a null.
inline Expected<lw::WritCtr> own_value(lw::AnyVal v)
{
    if (v.is_null()) {
        return lw::WritCtr{};
    }
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    LOGOS_TRY(auto c, copy_into(doc, v));
    doc.set_root(c);
    return doc;
}

}
