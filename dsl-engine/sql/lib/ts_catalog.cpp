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

// FTS3 (docs/sql-fts-extensions-design.md): the text search objects a
// storage's statements see, its catalog's beside the built-ins (pg_catalog's).

#include "engine.hpp"

namespace memoria::sql {

namespace {

// PostgreSQL's FirstNormalObjectId: a built-in's OID is below.
constexpr uint32_t FirstUserOid = 16384;

}

std::shared_ptr<const tsearch::Object> StorageTsObjects::object(char kind, uint32_t oid) const
{
    if (oid < FirstUserOid) return tsearch::builtin_object(kind, oid);
    auto rid = st_.rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    auto o = st_.ts_object_by_rid(*rid);
    return o && o->kind == kind ? o : nullptr;
}

std::optional<uint32_t> StorageTsObjects::oid_of(char kind, std::string_view schema, std::string_view name) const
{
    auto in = [&](uint64_t so) -> std::optional<uint32_t> {
        if (so == PgCatalogOid) return tsearch::builtin_oid(kind, {}, name);
        if (auto o = st_.ts_object(kind, so, name)) return o->oid;
        return std::nullopt;
    };
    if (!schema.empty()) {
        auto so = st_.schema_oid(schema);
        if (!so) return std::nullopt;
        return in(*so);
    }
    for (uint64_t so: st_.search_schema_oids()) {
        if (auto r = in(so)) return r;
    }
    return std::nullopt;
}

std::string StorageTsObjects::shown(char kind, uint32_t oid) const
{
    auto o = object(kind, oid);
    if (!o) return std::to_string(oid);
    // Qualified unless the search path finds it by its name (regconfigout's
    // TSConfigIsVisible).
    if (oid_of(kind, {}, o->name) == oid) return quote_ident_text(o->name);
    return quote_ident_text(o->builtin() ? std::string("pg_catalog") : st_.schema_name(o->schema)) + "." + quote_ident_text(o->name);
}

bool StorageTsObjects::schema_exists(std::string_view name) const
{
    return name == "pg_catalog" || st_.schema_oid(name).has_value();
}

std::string StorageTsObjects::schema_name(uint64_t schema) const
{
    return schema == 0 ? std::string("pg_catalog") : st_.schema_name(schema);
}

}
