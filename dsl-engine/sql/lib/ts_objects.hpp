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

// Full text search's objects (docs/sql-fts-extensions-design.md, FTS2): the
// parser, the templates, the dictionaries and the configurations initdb makes
// (pg_ts_parser.dat, pg_ts_template.dat, pg_ts_dict.dat, pg_ts_config.dat,
// pg_ts_config_map.dat and snowball_create.pl's), all in pg_catalog. No port
// headers here: the port's ts_cache (lib/pg_ts_cache.cpp) and the engine
// (regconfig, regdictionary, the pg_ts_* relations) both read them.

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql::tsearch {

inline constexpr uint32_t DefaultParserOid = 3722;
inline constexpr uint32_t SimpleTemplateOid = 3727;
inline constexpr uint32_t SimpleDictOid = 3765;
inline constexpr uint32_t SimpleConfigOid = 3748;
// initdb gives snowball's objects OIDs of its own (FirstUnpinnedObjectId
// on); the engine's are fixed: the template, then a dictionary and a
// configuration a language in snowball_create.pl's order.
inline constexpr uint32_t SnowballTemplateOid = 13700;

// FTS3: what the four kinds share. A built-in's `rid` and `schema` are 0 (it is
// pg_catalog's); a user's are its catalog object's RID and its schema's RID, `oid`
// its PostgreSQL OID. Objects are immutable: an ALTER makes a new one.
struct Object {
    char kind{};            // 'p' parser, 't' template, 'd' dictionary, 'c' configuration
    uint32_t oid{};
    std::string name;
    uint64_t rid{};
    uint64_t schema{};
    std::string comment;    // a built-in's description (a user's: COMMENT ON's)

    bool builtin() const noexcept { return rid == 0; }
};

struct Parser: Object {
    std::string start, token, end, headline, lextype;   // pg_ts_parser's functions' names (headline: none)
};

struct Template: Object {
    std::string init, lexize;   // its functions' names (pg_ts_template's; init: none)
};

// A dictionary's option: a value of the kind its DefElem had ('i' an
// Integer, 'f' a Float: unquoted in dictinitoption, serialize_deflist's; 's'
// otherwise).
struct DictOption {
    std::string name;
    std::string value;
    char kind{'s'};
    bool operator==(const DictOption&) const = default;
};

struct Dict: Object {
    uint32_t tmpl{};
    std::vector<DictOption> options;   // in order
};

// A configuration's map: a token type's dictionaries in order.
struct MapEntry {
    int token;
    std::vector<uint32_t> dicts;
};

struct Config: Object {
    uint32_t parser{};
    std::vector<MapEntry> map;   // by token type, ascending
};

// The default parser's token types: their ids from 1, aliases, descriptions
// (wparser_def.c's tok_alias and lex_descr).
struct TokenType {
    int id;
    std::string_view alias;
    std::string_view description;
};
std::span<const TokenType> default_token_types();

// The built-ins.
std::span<const Parser> parsers();
std::span<const Template> templates();
std::span<const Dict> dicts();
std::span<const Config> configs();

const Parser* parser(uint32_t oid);
const Template* template_of(uint32_t oid);
const Dict* dict(uint32_t oid);
const Config* config(uint32_t oid);

// By name in pg_catalog (the built-ins'); a qualified name's schema must be it.
std::optional<uint32_t> parser_oid(std::string_view schema, std::string_view name);
std::optional<uint32_t> template_oid(std::string_view schema, std::string_view name);
std::optional<uint32_t> dict_oid(std::string_view schema, std::string_view name);
std::optional<uint32_t> config_oid(std::string_view schema, std::string_view name);

// A parser's or template's function's pg_proc OID (snowball's: the engine's,
// beside its template's); 0: no such function.
uint32_t function_oid(std::string_view name);
// FTS3: a function a parser or a template may name (the built-in ones', C
// functions the engine has): its return type's name (internal, void; none: not one).
std::optional<std::string_view> function_returns(std::string_view name);

// FTS3: the objects a statement sees, the built-ins and its database's (the
// engine's storage gives them, lib/ts_catalog.cpp; null: the built-ins alone).
// By OID; by name in a schema (non-empty) or along the search path.
class Objects {
public:
    virtual ~Objects() = default;
    virtual std::shared_ptr<const Object> object(char kind, uint32_t oid) const = 0;
    virtual std::optional<uint32_t> oid_of(char kind, std::string_view schema, std::string_view name) const = 0;
    // regconfigout's and regdictionaryout's: qualified unless the search path finds it.
    virtual std::string shown(char kind, uint32_t oid) const = 0;
    // A schema's name (an object's, in the catalog's relations' terms).
    virtual std::string schema_name(uint64_t schema) const = 0;
    // FTS3b: a schema of the name is there (LookupExplicitNamespace's check).
    virtual bool schema_exists(std::string_view name) const = 0;
};

// The built-ins' (no database's): an object of `kind` by OID, by name.
std::shared_ptr<const Object> builtin_object(char kind, uint32_t oid);
std::optional<uint32_t> builtin_oid(char kind, std::string_view schema, std::string_view name);

// By kind, through `objs` (null: the built-ins).
std::shared_ptr<const Parser> parser_of(const Objects* objs, uint32_t oid);
std::shared_ptr<const Template> template_of(const Objects* objs, uint32_t oid);
std::shared_ptr<const Dict> dict_of(const Objects* objs, uint32_t oid);
std::shared_ptr<const Config> config_of(const Objects* objs, uint32_t oid);
std::optional<uint32_t> oid_of(const Objects* objs, char kind, std::string_view schema, std::string_view name);

// The kind's words in PostgreSQL's messages ("text search configuration").
std::string_view kind_words(char kind);

// pg_ts_dict.dictinitoption's text back to its options (deserialize_deflist's
// form: name = 'value', E'' when escaped); nullopt: not that form.
std::optional<std::vector<DictOption>> parse_options_text(std::string_view text);

// pg_ts_dict.dictinitoption's text of options: `language = 'english', stopwords = 'english'`.
std::string options_text(const std::vector<DictOption>& options);

}
