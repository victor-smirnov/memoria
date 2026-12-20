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

#include "ts_objects.hpp"

#include <algorithm>
#include <array>
#include <memory>

namespace memoria::sql::tsearch {

namespace {

constexpr std::array<TokenType, 23> token_types{{
    {1, "asciiword", "Word, all ASCII"},
    {2, "word", "Word, all letters"},
    {3, "numword", "Word, letters and digits"},
    {4, "email", "Email address"},
    {5, "url", "URL"},
    {6, "host", "Host"},
    {7, "sfloat", "Scientific notation"},
    {8, "version", "Version number"},
    {9, "hword_numpart", "Hyphenated word part, letters and digits"},
    {10, "hword_part", "Hyphenated word part, all letters"},
    {11, "hword_asciipart", "Hyphenated word part, all ASCII"},
    {12, "blank", "Space symbols"},
    {13, "tag", "XML tag"},
    {14, "protocol", "Protocol head"},
    {15, "numhword", "Hyphenated word, letters and digits"},
    {16, "asciihword", "Hyphenated word, all ASCII"},
    {17, "hword", "Hyphenated word, all letters"},
    {18, "url_path", "URL path"},
    {19, "file", "File or path name"},
    {20, "float", "Decimal notation"},
    {21, "int", "Signed integer"},
    {22, "uint", "Unsigned integer"},
    {23, "entity", "XML entity"},
}};

Parser make_parser(uint32_t oid, std::string name, std::string start, std::string token, std::string end, std::string headline,
                   std::string lextype, std::string comment)
{
    Parser p;
    p.kind = 'p';
    p.oid = oid;
    p.name = std::move(name);
    p.comment = std::move(comment);
    p.start = std::move(start);
    p.token = std::move(token);
    p.end = std::move(end);
    p.headline = std::move(headline);
    p.lextype = std::move(lextype);
    return p;
}

Template make_template(uint32_t oid, std::string name, std::string init, std::string lexize, std::string comment)
{
    Template t;
    t.kind = 't';
    t.oid = oid;
    t.name = std::move(name);
    t.comment = std::move(comment);
    t.init = std::move(init);
    t.lexize = std::move(lexize);
    return t;
}

Dict make_dict(uint32_t oid, std::string name, uint32_t tmpl, std::vector<DictOption> options, std::string comment)
{
    Dict d;
    d.kind = 'd';
    d.oid = oid;
    d.name = std::move(name);
    d.comment = std::move(comment);
    d.tmpl = tmpl;
    d.options = std::move(options);
    return d;
}

Config make_config(uint32_t oid, std::string name, uint32_t parser, std::string comment)
{
    Config c;
    c.kind = 'c';
    c.oid = oid;
    c.name = std::move(name);
    c.comment = std::move(comment);
    c.parser = parser;
    return c;
}

// snowball_create.pl's languages; hindi's and russian's ASCII words stemmed
// as english's.
constexpr std::array<std::string_view, 31> languages{
    "arabic", "armenian", "basque", "catalan", "danish", "dutch", "english", "esperanto", "estonian", "finnish", "french",
    "german", "greek", "hindi", "hungarian", "indonesian", "irish", "italian", "lithuanian", "nepali", "norwegian", "polish",
    "portuguese", "romanian", "russian", "serbian", "spanish", "swedish", "tamil", "turkish", "yiddish"};
// The languages with a stop word list (src/backend/snowball/stopwords).
constexpr std::array<std::string_view, 15> stop_lists{
    "danish", "dutch", "english", "finnish", "french", "german", "hungarian", "italian", "nepali", "norwegian", "portuguese",
    "russian", "spanish", "swedish", "turkish"};

uint32_t lang_dict_oid(size_t i) { return SnowballTemplateOid + 1 + 2 * uint32_t(i); }
uint32_t lang_config_oid(size_t i) { return SnowballTemplateOid + 2 + 2 * uint32_t(i); }

// The token types a configuration maps (simple's: pg_ts_config_map.dat; a
// language's: snowball.sql.in's, the same set).
constexpr std::array<int, 19> mapped{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 15, 16, 17, 18, 19, 20, 21, 22};

struct Builtins {
    std::vector<Parser> parsers;
    std::vector<Template> templates;
    std::vector<Dict> dicts;
    std::vector<Config> configs;

    Builtins()
    {
        parsers.push_back(make_parser(DefaultParserOid, "default", "prsd_start", "prsd_nexttoken", "prsd_end", "prsd_headline",
                                      "prsd_lextype", "default word parser"));
        templates.push_back(make_template(SimpleTemplateOid, "simple", "dsimple_init", "dsimple_lexize",
                                          "simple dictionary: just lower case and check for stopword"));
        templates.push_back(make_template(3730, "synonym", "dsynonym_init", "dsynonym_lexize", "synonym dictionary: replace word by its synonym"));
        templates.push_back(make_template(3733, "ispell", "dispell_init", "dispell_lexize", "ispell dictionary"));
        templates.push_back(make_template(3742, "thesaurus", "thesaurus_init", "thesaurus_lexize", "thesaurus dictionary: phrase by phrase substitution"));
        templates.push_back(make_template(SnowballTemplateOid, "snowball", "dsnowball_init", "dsnowball_lexize", "snowball stemmer"));
        dicts.push_back(make_dict(SimpleDictOid, "simple", SimpleTemplateOid, {}, "simple dictionary: just lower case and check for stopword"));
        Config simple = make_config(SimpleConfigOid, "simple", DefaultParserOid, "simple configuration");
        for (int t: mapped) simple.map.push_back({t, {SimpleDictOid}});
        configs.push_back(std::move(simple));
        for (size_t i = 0; i < languages.size(); i++) {
            const std::string lang(languages[i]);
            Dict d = make_dict(lang_dict_oid(i), lang + "_stem", SnowballTemplateOid, {{"language", lang}},
                               "snowball stemmer for " + lang + " language");
            if (std::ranges::find(stop_lists, languages[i]) != stop_lists.end()) d.options.push_back({"stopwords", lang});
            dicts.push_back(std::move(d));
        }
        for (size_t i = 0; i < languages.size(); i++) {
            const std::string lang(languages[i]);
            const bool english_ascii = lang == "hindi" || lang == "russian";
            const uint32_t own = lang_dict_oid(i);
            const uint32_t ascii = english_ascii ? lang_dict_oid(size_t(std::ranges::find(languages, std::string_view("english")) - languages.begin())) : own;
            Config c = make_config(lang_config_oid(i), lang, DefaultParserOid, "configuration for " + lang + " language");
            for (int t: mapped) {
                // asciiword, hword_asciipart, asciihword: the ASCII dictionary;
                // word, hword_part, hword: the language's; the others simple.
                const uint32_t d = t == 1 || t == 11 || t == 16 ? ascii : t == 2 || t == 10 || t == 17 ? own : SimpleDictOid;
                c.map.push_back({t, {d}});
            }
            configs.push_back(std::move(c));
        }
    }
};

const Builtins& objects()
{
    static const Builtins o;
    return o;
}

bool catalog_schema(std::string_view schema) { return schema.empty() || schema == "pg_catalog"; }

}

std::span<const TokenType> default_token_types() { return token_types; }
std::span<const Parser> parsers() { return objects().parsers; }
std::span<const Template> templates() { return objects().templates; }
std::span<const Dict> dicts() { return objects().dicts; }
std::span<const Config> configs() { return objects().configs; }

namespace {

template <typename T>
const T* by_oid(std::span<const T> all, uint32_t oid)
{
    for (const auto& x: all) {
        if (x.oid == oid) return &x;
    }
    return nullptr;
}

template <typename T>
std::optional<uint32_t> by_name(std::span<const T> all, std::string_view schema, std::string_view name)
{
    if (!catalog_schema(schema)) return std::nullopt;
    for (const auto& x: all) {
        if (x.name == name) return x.oid;
    }
    return std::nullopt;
}

// A built-in as a shared pointer (owning nothing: the built-ins live as long as the program).
template <typename T>
std::shared_ptr<const Object> unowned(const T* x)
{
    return x ? std::shared_ptr<const Object>(std::shared_ptr<const Object>{}, x) : nullptr;
}

template <typename T>
std::shared_ptr<const T> as(std::shared_ptr<const Object> o, char kind)
{
    if (!o || o->kind != kind) return nullptr;
    return std::static_pointer_cast<const T>(std::move(o));
}

}

const Parser* parser(uint32_t oid) { return by_oid(parsers(), oid); }
const Template* template_of(uint32_t oid) { return by_oid(templates(), oid); }

// FTS3: a dictionary or a configuration by OID directly (a lookup a token):
// simple's first, then a language's in snowball_create.pl's order.
const Dict* dict(uint32_t oid)
{
    const auto& ds = objects().dicts;
    if (oid == SimpleDictOid) return &ds[0];
    const uint32_t i = (oid - lang_dict_oid(0)) / 2;
    if (oid >= lang_dict_oid(0) && (oid - lang_dict_oid(0)) % 2 == 0 && i < languages.size()) return &ds[1 + i];
    return nullptr;
}

const Config* config(uint32_t oid)
{
    const auto& cs = objects().configs;
    if (oid == SimpleConfigOid) return &cs[0];
    const uint32_t i = (oid - lang_config_oid(0)) / 2;
    if (oid >= lang_config_oid(0) && (oid - lang_config_oid(0)) % 2 == 0 && i < languages.size()) return &cs[1 + i];
    return nullptr;
}

std::optional<uint32_t> parser_oid(std::string_view schema, std::string_view name) { return by_name(parsers(), schema, name); }
std::optional<uint32_t> template_oid(std::string_view schema, std::string_view name) { return by_name(templates(), schema, name); }
std::optional<uint32_t> dict_oid(std::string_view schema, std::string_view name) { return by_name(dicts(), schema, name); }
std::optional<uint32_t> config_oid(std::string_view schema, std::string_view name) { return by_name(configs(), schema, name); }

std::shared_ptr<const Object> builtin_object(char kind, uint32_t oid)
{
    switch (kind) {
        case 'p': return unowned(parser(oid));
        case 't': return unowned(template_of(oid));
        case 'd': return unowned(dict(oid));
        case 'c': return unowned(config(oid));
        default: return nullptr;
    }
}

std::optional<uint32_t> builtin_oid(char kind, std::string_view schema, std::string_view name)
{
    switch (kind) {
        case 'p': return parser_oid(schema, name);
        case 't': return template_oid(schema, name);
        case 'd': return dict_oid(schema, name);
        case 'c': return config_oid(schema, name);
        default: return std::nullopt;
    }
}

std::shared_ptr<const Parser> parser_of(const Objects* objs, uint32_t oid)
{
    return as<Parser>(objs ? objs->object('p', oid) : builtin_object('p', oid), 'p');
}
std::shared_ptr<const Template> template_of(const Objects* objs, uint32_t oid)
{
    return as<Template>(objs ? objs->object('t', oid) : builtin_object('t', oid), 't');
}
std::shared_ptr<const Dict> dict_of(const Objects* objs, uint32_t oid)
{
    return as<Dict>(objs ? objs->object('d', oid) : builtin_object('d', oid), 'd');
}
std::shared_ptr<const Config> config_of(const Objects* objs, uint32_t oid)
{
    return as<Config>(objs ? objs->object('c', oid) : builtin_object('c', oid), 'c');
}
std::optional<uint32_t> oid_of(const Objects* objs, char kind, std::string_view schema, std::string_view name)
{
    return objs ? objs->oid_of(kind, schema, name) : builtin_oid(kind, schema, name);
}

std::string_view kind_words(char kind)
{
    switch (kind) {
        case 'p': return "text search parser";
        case 't': return "text search template";
        case 'd': return "text search dictionary";
        default: return "text search configuration";
    }
}

}

namespace memoria::sql {
std::string quote_ident_text(std::string_view s);
}

namespace memoria::sql::tsearch {

std::optional<std::vector<DictOption>> parse_options_text(std::string_view text)
{
    // options_text's own form: name = 'value' (E'...' when it has a
    // backslash; quotes and backslashes doubled) or a number unquoted, ", "
    // between.
    std::vector<DictOption> r;
    size_t i = 0;
    auto skip = [&] { while (i < text.size() && text[i] == ' ') i++; };
    while (true) {
        skip();
        if (i >= text.size()) break;
        std::string name;
        if (i < text.size() && text[i] == '"') {
            // quote_identifier's: "" a quote.
            i++;
            while (true) {
                if (i >= text.size()) return std::nullopt;
                if (text[i] == '"') {
                    if (i + 1 < text.size() && text[i + 1] == '"') {
                        name += '"';
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                name += text[i++];
            }
        }
        else {
            while (i < text.size() && text[i] != ' ' && text[i] != '=') name += text[i++];
        }
        skip();
        if (i >= text.size() || text[i] != '=' || name.empty()) return std::nullopt;
        i++;
        skip();
        if (i < text.size() && text[i] != '\'' && !(text[i] == 'E' && i + 1 < text.size() && text[i + 1] == '\'')) {
            // A number (an Integer's or a Float's).
            std::string value;
            while (i < text.size() && text[i] != ',' && text[i] != ' ') value += text[i++];
            if (value.empty()) return std::nullopt;
            r.push_back(DictOption{std::move(name), value, value.find_first_of(".eE") == std::string::npos ? 'i' : 'f'});
            skip();
            if (i < text.size()) {
                if (text[i] != ',') return std::nullopt;
                i++;
            }
            continue;
        }
        if (i < text.size() && text[i] == 'E') i++;
        if (i >= text.size() || text[i] != '\'') return std::nullopt;
        i++;
        std::string value;
        while (true) {
            if (i >= text.size()) return std::nullopt;
            const char c = text[i++];
            if (c == '\'' || c == '\\') {
                if (i < text.size() && text[i] == c) {
                    value += c;
                    i++;
                    continue;
                }
                if (c == '\'') break;
                return std::nullopt;
            }
            value += c;
        }
        r.push_back(DictOption{std::move(name), std::move(value), 's'});
        skip();
        if (i < text.size()) {
            if (text[i] != ',') return std::nullopt;
            i++;
        }
    }
    return r;
}

std::optional<std::string_view> function_returns(std::string_view name)
{
    static constexpr std::pair<std::string_view, std::string_view> fns[] = {
        {"prsd_start", "internal"}, {"prsd_nexttoken", "internal"}, {"prsd_end", "void"}, {"prsd_headline", "internal"},
        {"prsd_lextype", "internal"}, {"dsimple_init", "internal"}, {"dsimple_lexize", "internal"},
        {"dsynonym_init", "internal"}, {"dsynonym_lexize", "internal"}, {"dispell_init", "internal"},
        {"dispell_lexize", "internal"}, {"thesaurus_init", "internal"}, {"thesaurus_lexize", "internal"},
        {"dsnowball_init", "internal"}, {"dsnowball_lexize", "internal"},
    };
    for (const auto& [n, t]: fns) {
        if (n == name) return t;
    }
    return std::nullopt;
}

uint32_t function_oid(std::string_view name)
{
    static constexpr std::pair<std::string_view, uint32_t> oids[] = {
        {"prsd_start", 3717}, {"prsd_nexttoken", 3718}, {"prsd_end", 3719}, {"prsd_headline", 3720}, {"prsd_lextype", 3721},
        {"dsimple_init", 3725}, {"dsimple_lexize", 3726}, {"dsynonym_init", 3728}, {"dsynonym_lexize", 3729},
        {"dispell_init", 3731}, {"dispell_lexize", 3732}, {"thesaurus_init", 3740}, {"thesaurus_lexize", 3741},
        {"dsnowball_init", SnowballTemplateOid - 2}, {"dsnowball_lexize", SnowballTemplateOid - 1},
    };
    for (const auto& [n, o]: oids) {
        if (n == name) return o;
    }
    return 0;
}

std::string options_text(const std::vector<DictOption>& options)
{
    // tsearchcmds.c's serialize_deflist: name = 'value' (quotes and
    // backslashes doubled, E'' when there is a backslash), an Integer's or a
    // Float's value unquoted.
    std::string r;
    for (const auto& [n, v, k]: options) {
        if (!r.empty()) r += ", ";
        r += quote_ident_text(n) + " = ";
        if (k == 'i' || k == 'f') {
            r += v;
            continue;
        }
        if (v.find('\\') != std::string::npos) r += 'E';
        r += '\'';
        for (char c: v) {
            if (c == '\'' || c == '\\') r += c;
            r += c;
        }
        r += '\'';
    }
    return r;
}

}
