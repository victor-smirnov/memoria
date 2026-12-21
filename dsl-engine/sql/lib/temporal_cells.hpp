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

// Cells of dates, times and timestamps (C18, docs/sql-engine-design.md 12.1):
// values of the catalog's Date, Time, Timestamp and TimestampWithTZ (Writ user
// datatypes, int64 from 1970-01-01, catalog.hpp), the engine's from 2000-01-01.

#include <memoria/sql/datetime.hpp>
#include <memoria/sql/types.hpp>

#include <memoria/core/datatypes/catalog.hpp>

#include <cstring>
#include <optional>

namespace memoria::sql {

// The catalog's datatype of a temporal SQL type.
inline const DatatypeDescr& temporal_datatype(TypeId t) noexcept
{
    switch (t) {
        case TypeId::date: return datatype_of<Date>();
        case TypeId::time: return datatype_of<Time>();
        case TypeId::timestamptz: return datatype_of<TimestampWithTZ>();
        default: return datatype_of<Timestamp>();
    }
}

// The SQL type of a catalog's temporal datatype; nullopt for another.
inline std::optional<TypeId> temporal_type_of(const DatatypeDescr& dt) noexcept
{
    if (&dt == &datatype_of<Date>()) return TypeId::date;
    if (&dt == &datatype_of<Time>()) return TypeId::time;
    if (&dt == &datatype_of<Timestamp>()) return TypeId::timestamp;
    if (&dt == &datatype_of<TimestampWithTZ>()) return TypeId::timestamptz;
    return std::nullopt;
}

inline Expected<logos::writ::AnyVal> temporal_cell(logos::writ::Arena& arena, TypeId t, int64_t v)
{
    const int64_t repr = t == TypeId::date ? catalog_days(v) : (t == TypeId::time ? v : catalog_us(v));
    return detail::dt_user_value(arena, temporal_datatype(t).writ_code, &repr);
}

// The engine's value of a cell; nullopt when it is not one of the type.
inline std::optional<int64_t> temporal_value(logos::writ::AnyVal cell, TypeId t) noexcept
{
    const uint8_t* bytes = detail::dt_user_bytes(cell, temporal_datatype(t).writ_code);
    if (!bytes) {
        return std::nullopt;
    }
    int64_t v;
    std::memcpy(&v, bytes, sizeof(v));
    return t == TypeId::date ? engine_days(v) : (t == TypeId::time ? v : engine_us(v));
}

}
