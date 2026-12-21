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

// pg_hba.conf (docs/msqld-cluster-design.md, C5, CL6): PostgreSQL's hba.c's
// reading (tokenize_auth_file, parse_hba_line) and matching (check_hba).

#include <memoria/pgwire/hba.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <regex>
#include <sstream>

#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <sys/stat.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace memoria::pgwire {

namespace {

namespace fs = std::filesystem;

constexpr int MaxDepth = 10;   // PostgreSQL's CONF_FILE_MAX_DEPTH

// A file's text; an error: its errno (positive: it was not opened).
using Reader = std::function<std::optional<std::string>(const std::string&, int& error)>;

using Field = std::vector<HbaToken>;
using Fields = std::vector<Field>;

// tokenize_auth_file's TokenizedAuthLine.
struct TokLine {
    std::string file;
    int line{};
    Fields fields;
    std::string error;
};

// pg_isblank as PostgreSQL 19's behaves (H-R14: a CR inside a line is a
// token's byte there; a line's trailing CRs and LFs are stripped).
bool blank(char c) { return c == ' ' || c == '\t'; }

bool keyword(const HbaToken& t, std::string_view k) { return !t.quoted && t.text == k; }

std::string mask_text(int family, const std::array<uint8_t, 16>& m)
{
    char buf[INET6_ADDRSTRLEN]{};
    inet_ntop(family == 4 ? AF_INET : AF_INET6, m.data(), buf, sizeof(buf));
    return buf;
}

std::array<uint8_t, 16> cidr_mask(int bits)
{
    std::array<uint8_t, 16> m{};
    for (int i = 0; i < 16 && bits > 0; i++, bits -= 8) m[size_t(i)] = bits >= 8 ? 0xFF : uint8_t(0xFF << (8 - bits));
    return m;
}

bool matches_masked(int family, const std::array<uint8_t, 16>& a, const std::array<uint8_t, 16>& b, const std::array<uint8_t, 16>& m)
{
    const size_t n = family == 4 ? 4 : 16;
    for (size_t i = 0; i < n; i++) {
        if ((a[i] & m[i]) != (b[i] & m[i])) return false;
    }
    return true;
}

// hba.c's regcomp_auth_token: a token that starts with '/', quoted or not
// (PostgreSQL's: a quote takes a keyword's meaning, not a pattern's).
bool regex_token(const HbaToken& t) { return !t.text.empty() && t.text[0] == '/'; }

std::optional<std::string> regex_error(const HbaRegex& rx, const HbaToken& t)
{
    if (!regex_token(t)) return std::nullopt;
    const std::string_view pattern = std::string_view(t.text).substr(1);
    std::optional<std::string> e;
    if (rx.check) {
        e = rx.check(pattern);
    }
    else {
        try {
            std::regex re{std::string(pattern)};
            (void)re;
        }
        catch (const std::regex_error& x) {
            e = x.what();
        }
    }
    if (!e) return std::nullopt;
    return std::format("invalid regular expression \"{}\": {}", pattern, *e);
}

bool regex_matches(const HbaRegex& rx, const HbaToken& t, const std::string& s)
{
    const std::string_view pattern = std::string_view(t.text).substr(1);
    if (rx.search) return rx.search(pattern, s);
    try {
        return std::regex_search(s, std::regex(std::string(pattern)));
    }
    catch (const std::regex_error&) {
        return false;
    }
}

// getaddrinfo with AI_NUMERICHOST (PostgreSQL's pg_getaddrinfo_all): 0 and
// the address, or its error (EAI_NONAME: not numeric, a host name).
int numeric_address(const std::string& text, int& family, std::array<uint8_t, 16>& addr)
{
    addrinfo hints{};
    hints.ai_flags = AI_NUMERICHOST;
    hints.ai_family = AF_UNSPEC;
    addrinfo* res = nullptr;
    const int rc = getaddrinfo(text.c_str(), nullptr, &hints, &res);
    if (rc != 0) return rc;
    if (!res) return EAI_NONAME;
    addr = {};
    if (res->ai_family == AF_INET) {
        family = 4;
        std::memcpy(addr.data(), &reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr, 4);
    }
    else {
        family = 6;
        std::memcpy(addr.data(), &reinterpret_cast<sockaddr_in6*>(res->ai_addr)->sin6_addr, 16);
    }
    freeaddrinfo(res);
    return 0;
}

// canonicalize_path's result for the paths here: no "." or "..", no
// trailing '/'.
std::string canonical_path(const fs::path& p)
{
    std::string r = p.lexically_normal().string();
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    return r;
}

// AbsoluteConfigLocation: relative to the including file's directory.
std::string absolute(const std::string& location, const std::string& from)
{
    if (!location.empty() && location[0] == '/') return location;
    return canonical_path(fs::path(from).parent_path() / location);
}

struct Tokenizer {
    const Reader& read;

    // open_auth_file and its read: none, `error` set (`errno_out` the open's).
    std::optional<std::string> open(const std::string& path, int depth, std::string& error, int& errno_out) const
    {
        errno_out = 0;
        if (depth > MaxDepth) {
            error = std::format("could not open file \"{}\": maximum nesting depth exceeded", path);
            return std::nullopt;
        }
        int e = 0;
        auto text = read(path, e);
        if (!text) {
            if (e < 0) return std::string();   // opened, not read (a directory): PostgreSQL's stops at its ferror, no lines
            errno_out = e;
            error = std::format("could not open file \"{}\": {}", path, std::strerror(e));
            return std::nullopt;
        }
        return text;
    }

    // next_token: false at the line's end (or a comment).
    static bool next_token(std::string_view s, size_t& i, std::string& buf, bool& initial_quote, bool& terminating_comma)
    {
        buf.clear();
        initial_quote = false;
        terminating_comma = false;
        bool in_quote = false, was_quote = false, saw_quote = false;
        while (i < s.size() && (blank(s[i]) || s[i] == ',')) i++;
        while (i < s.size() && (!blank(s[i]) || in_quote)) {
            const char c = s[i];
            if (c == '#' && !in_quote) {
                i = s.size();
                break;
            }
            if (c == ',' && !in_quote) {
                terminating_comma = true;
                break;
            }
            if (c != '"' || was_quote) buf.push_back(c);
            if (in_quote && c == '"') was_quote = !was_quote;
            else was_quote = false;
            if (c == '"') {
                in_quote = !in_quote;
                saw_quote = true;
                if (buf.empty()) initial_quote = true;
            }
            i++;
        }
        return saw_quote || !buf.empty();
    }

    // next_field_expand: a field's tokens, @files' expanded.
    Field next_field(const std::string& file, std::string_view s, size_t& i, int depth, std::string& error) const
    {
        Field tokens;
        std::string buf;
        bool initial_quote = false, trailing_comma = false;
        do {
            if (!next_token(s, i, buf, initial_quote, trailing_comma)) break;
            if (!initial_quote && buf.size() > 1 && buf[0] == '@') expand(tokens, file, buf.substr(1), depth + 1, error);
            else tokens.push_back(HbaToken{buf, initial_quote});
        } while (trailing_comma && error.empty());
        return tokens;
    }

    // tokenize_expand_file: the tokens of a file's lines, appended.
    void expand(Field& tokens, const std::string& from, const std::string& name, int depth, std::string& error) const
    {
        const std::string path = absolute(name, from);
        int e = 0;
        auto text = open(path, depth, error, e);
        if (!text) return;
        std::vector<TokLine> lines;
        tokenize(path, *text, depth, lines);
        for (auto& l: lines) {
            if (!l.error.empty()) {
                error = l.error;
                break;
            }
            for (auto& f: l.fields) {
                for (auto& t: f) tokens.push_back(std::move(t));
            }
        }
    }

    // tokenize_include_file.
    void include(const std::string& from, const std::string& name, int depth, bool missing_ok, std::vector<TokLine>& out,
                 std::string& error) const
    {
        const std::string path = absolute(name, from);
        int e = 0;
        auto text = open(path, depth, error, e);
        if (!text) {
            if (e == ENOENT && missing_ok) error.clear();   // PostgreSQL's: a LOG line, skipped
            return;
        }
        tokenize(path, *text, depth, out);
    }

    // GetConfFilesInDir: the directory's *.conf files (not starting with
    // '.', not directories), in name order.
    static std::optional<std::vector<std::string>> conf_files(const std::string& from, const std::string& name, std::string& error)
    {
        const std::string dir = absolute(name, from);
        std::error_code ec;
        fs::directory_iterator it(dir, ec);
        if (ec) {
            error = std::format("could not open directory \"{}\"", dir);
            return std::nullopt;
        }
        std::vector<std::string> r;
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            const std::string n = it->path().filename().string();
            if (n.size() < 6 || n[0] == '.' || !n.ends_with(".conf")) continue;
            const std::string path = canonical_path(fs::path(dir) / n);
            struct stat st{};
            if (::stat(path.c_str(), &st) != 0) {
                error = std::format("could not stat file \"{}\"", path);
                return std::nullopt;
            }
            if (!S_ISDIR(st.st_mode)) r.push_back(path);
        }
        if (ec) {
            error = std::format("could not open directory \"{}\"", dir);
            return std::nullopt;
        }
        std::sort(r.begin(), r.end());
        return r;
    }

    // tokenize_auth_file: the file's lines, each its fields or its error;
    // include lines replaced by the included files' lines.
    void tokenize(const std::string& path, std::string_view text, int depth, std::vector<TokLine>& out) const
    {
        size_t pos = 0;
        int line_number = 1;
        while (pos < text.size()) {
            // The next line, '\' continuations joined (the backslash the
            // line's last byte, after the last one's). C strings, fgets' and
            // strlen's (pg_get_line_append): a NUL ends the line's text, and
            // the line goes on with the next one, as its '\n' is not seen.
            std::string buf;
            size_t last_backslash = 0;
            int continuations = 0;
            while (pos < text.size()) {
                do {
                    const size_t nl = text.find('\n', pos);
                    const size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
                    buf.append(text.substr(pos, end - pos));
                    pos = end;
                    if (const size_t z = buf.find('\0'); z != std::string::npos) buf.resize(z);
                } while (pos < text.size() && (buf.empty() || buf.back() != '\n'));
                while (!buf.empty() && (buf.back() == '\n' || buf.back() == '\r')) buf.pop_back();
                if (buf.size() > last_backslash && !buf.empty() && buf.back() == '\\') {
                    buf.pop_back();
                    last_backslash = buf.size();
                    continuations++;
                    continue;
                }
                break;
            }
            std::string error;
            Fields fields;
            size_t i = 0;
            while (i < buf.size() && error.empty()) {
                Field f = next_field(path, buf, i, depth, error);
                if (!f.empty()) fields.push_back(std::move(f));
            }
            const int this_line = line_number;
            line_number += continuations + 1;
            if (fields.empty() && error.empty()) continue;
            if (error.empty() && fields.size() == 2) {
                const std::string& first = fields[0][0].text;
                const std::string& second = fields[1][0].text;
                if (first == "include" || first == "include_if_exists") {
                    include(path, second, depth + 1, first == "include_if_exists", out, error);
                    if (error.empty()) continue;
                }
                else if (first == "include_dir") {
                    if (auto files = conf_files(path, second, error)) {
                        std::string all;
                        for (const auto& f: *files) {
                            std::string e;
                            include(path, f, depth + 1, false, out, e);
                            if (!e.empty()) {
                                if (!all.empty()) all += '\n';
                                all += e;
                            }
                        }
                        if (all.empty()) continue;
                        error = std::move(all);
                    }
                }
            }
            out.push_back(TokLine{path, this_line, std::move(fields), std::move(error)});
        }
    }
};

bool one_of(std::string_view s, std::initializer_list<std::string_view> l)
{
    return std::ranges::find(l, s) != l.end();
}

// parse_hba_auth_opt's checks of an option of the method; its error, or none.
std::optional<std::string> auth_option(const std::string& name, const std::string& val, const std::string& method,
                                       const std::string& type, std::vector<std::string>& seen)
{
    auto only = [&](std::string_view methods) {
        return std::format("authentication option \"{}\" is only valid for authentication methods {}", name, methods);
    };
    seen.push_back(name);
    if (name == "map") {
        if (!one_of(method, {"ident", "peer", "gss", "sspi", "cert", "oauth"})) return only("ident, peer, gssapi, sspi, cert, and oauth");
        return std::nullopt;
    }
    if (name == "clientcert") {
        if (type != "hostssl") return "clientcert can only be configured for \"hostssl\" rows";
        if (val == "verify-full") return std::nullopt;
        if (val == "verify-ca") {
            if (method == "cert") return "clientcert can only be set to \"verify-full\" when using \"cert\" authentication";
            return std::nullopt;
        }
        return std::format("invalid value for clientcert: \"{}\"", val);
    }
    if (name == "clientname") {
        if (type != "hostssl") return "clientname can only be configured for \"hostssl\" rows";
        if (val != "CN" && val != "DN") return std::format("invalid value for clientname: \"{}\"", val);
        return std::nullopt;
    }
    if (name == "pamservice" || name == "pam_use_hostname") return method == "pam" ? std::nullopt : std::optional(only("pam"));
    if (name.starts_with("ldap") &&
        one_of(name, {"ldapurl", "ldaptls", "ldapscheme", "ldapserver", "ldapport", "ldapbinddn", "ldapbindpasswd",
                      "ldapsearchattribute", "ldapsearchfilter", "ldapbasedn", "ldapprefix", "ldapsuffix"})) {
        if (method != "ldap") return only("ldap");
        if (name == "ldapscheme" && val != "ldap" && val != "ldaps") return std::format("invalid ldapscheme value: \"{}\"", val);
        return std::nullopt;
    }
    if (name == "krb_realm" || name == "include_realm") {
        return one_of(method, {"gss", "sspi"}) ? std::nullopt : std::optional(only("gssapi and sspi"));
    }
    if (name == "compat_realm" || name == "upn_username") return method == "sspi" ? std::nullopt : std::optional(only("sspi"));
    if (one_of(name, {"radiusservers", "radiussecrets", "radiusidentifiers", "radiusports"})) {
        return method == "radius" ? std::nullopt : std::optional(only("radius"));
    }
    if (one_of(name, {"issuer", "scope", "validator", "delegate_ident_mapping"})) {
        return method == "oauth" ? std::nullopt : std::optional(only("oauth"));
    }
    seen.pop_back();
    return std::format("unrecognized authentication option name: \"{}\"", name);
}

// parse_hba_line: PostgreSQL's checks in its order; msqld's own refusals
// (a host name, a method it has not, client certificates) after them, so a
// line PostgreSQL refuses gets its error.
HbaLine parse_line(TokLine&& t, const HbaOptions& o)
{
    HbaLine l;
    l.file = t.file;
    l.line = t.line;
    auto fail = [&](std::string e) {
        HbaLine x;
        x.file = t.file;
        x.line = t.line;
        x.error = std::move(e);
        return x;
    };
    if (!t.error.empty()) return fail(std::move(t.error));
    auto& f = t.fields;
    size_t fi = 0;
    if (f[0].size() > 1) return fail("multiple values specified for connection type");
    const std::string type = f[0][0].text;
    if (!one_of(type, {"local", "host", "hostssl", "hostnossl", "hostgssenc", "hostnogssenc"})) {
        return fail(std::format("invalid connection type \"{}\"", type));
    }
    l.type = type;
    const bool local = type == "local";
    std::string note;
    if (local) note = "local connections are not supported: msqld has no Unix-domain socket";
    else if (type == "hostssl" && !o.ssl) note = "hostssl record cannot match because SSL is disabled";
    else if (type == "hostgssenc") note = "hostgssenc record cannot match because GSSAPI is not supported by this build";

    if (++fi >= f.size()) return fail("end-of-line before database specification");
    for (const auto& tok: f[fi]) {
        if (auto e = regex_error(o.regex, tok)) return fail(*e);
    }
    l.databases = std::move(f[fi]);
    if (++fi >= f.size()) return fail("end-of-line before role specification");
    for (const auto& tok: f[fi]) {
        if (auto e = regex_error(o.regex, tok)) return fail(*e);
    }
    l.users = std::move(f[fi]);

    std::string hostname;
    bool is_hostname = false;
    if (!local) {
        if (++fi >= f.size()) return fail("end-of-line before IP address specification");
        if (f[fi].size() > 1) return fail("multiple values specified for host address");
        const HbaToken& a = f[fi][0];
        if (keyword(a, "all") || keyword(a, "samehost") || keyword(a, "samenet")) {
            l.addr_kind = a.text == "all" ? 0 : a.text == "samehost" ? 1 : 2;
            l.address = a.text;
        }
        else {
            l.addr_kind = 3;
            const size_t slash = a.text.find('/');
            const std::string host = a.text.substr(0, slash);
            const int rc = numeric_address(host, l.family, l.addr);
            if (rc == EAI_NONAME) {
                is_hostname = true;
                hostname = host;
            }
            else if (rc != 0) {
                return fail(std::format("invalid IP address \"{}\": {}", host, gai_strerror(rc)));
            }
            if (slash != std::string::npos) {
                if (is_hostname) return fail(std::format("specifying both host name and CIDR mask is invalid: \"{}\"", a.text));
                // pg_sockaddr_cidr_mask: strtol's, all of it.
                const std::string bits = a.text.substr(slash + 1);
                char* end = nullptr;
                errno = 0;
                const long b = std::strtol(bits.c_str(), &end, 10);
                const long max = l.family == 4 ? 32 : 128;
                if (bits.empty() || *end != '\0' || b < 0 || b > max) {
                    return fail(std::format("invalid CIDR mask in address \"{}\"", a.text));
                }
                l.mask = cidr_mask(int(b));
            }
            else if (!is_hostname) {
                if (++fi >= f.size()) return fail("end-of-line before netmask specification");
                if (f[fi].size() > 1) return fail("multiple values specified for netmask");
                int mf = 0;
                const int mrc = numeric_address(f[fi][0].text, mf, l.mask);
                if (mrc != 0) return fail(std::format("invalid IP mask \"{}\": {}", f[fi][0].text, gai_strerror(mrc)));
                if (mf != l.family) return fail("IP address and mask do not match");
            }
            if (!is_hostname) {
                l.address = mask_text(l.family, l.addr);
                l.netmask = mask_text(l.family, l.mask);
            }
            else {
                l.address = hostname;
            }
        }
    }

    if (++fi >= f.size()) return fail("end-of-line before authentication method");
    if (f[fi].size() > 1) return fail("multiple values specified for authentication type");
    const std::string method = f[fi][0].text;
    if (!one_of(method, {"trust", "ident", "peer", "password", "gss", "sspi", "reject", "md5", "scram-sha-256", "pam", "bsd",
                         "ldap", "cert", "radius", "oauth"})) {
        return fail(std::format("invalid authentication method \"{}\"", method));
    }
    if (method == "sspi" || method == "bsd") {   // PostgreSQL's (Linux) builds have neither
        return fail(std::format("invalid authentication method \"{}\": not supported by this build", method));
    }
    l.method = method;
    if (local && method == "gss") return fail("gssapi authentication is not supported on local sockets");
    if (!local && method == "peer") return fail("peer authentication is only supported on local sockets");
    if (type != "hostssl" && method == "cert") return fail("cert authentication is only supported on hostssl connections");

    std::vector<std::string> seen;
    for (size_t i = fi + 1; i < f.size(); i++) {
        for (const auto& tok: f[i]) {
            const size_t eq = tok.text.find('=');
            if (eq == std::string::npos) return fail(std::format("authentication option not in name=value format: {}", tok.text));
            if (auto e = auth_option(tok.text.substr(0, eq), tok.text.substr(eq + 1), method, type, seen)) return fail(*e);
            l.options.push_back(tok.text);
        }
    }
    auto has = [&](std::string_view n) { return std::ranges::find(seen, n) != seen.end(); };
    if (method == "ldap") {
        if (has("ldapprefix") || has("ldapsuffix")) {
            if (has("ldapbasedn") || has("ldapbinddn") || has("ldapbindpasswd") || has("ldapsearchattribute") || has("ldapsearchfilter")) {
                return fail("cannot mix options for simple bind and search+bind modes");
            }
        }
        else if (!has("ldapbasedn") && !has("ldapurl")) {
            return fail("authentication method \"ldap\" requires argument \"ldapbasedn\", \"ldapprefix\", or \"ldapsuffix\" to be set");
        }
        if (has("ldapsearchattribute") && has("ldapsearchfilter")) return fail("cannot use ldapsearchattribute together with ldapsearchfilter");
    }
    if (method == "radius") {
        if (!has("radiusservers")) return fail("list of RADIUS servers cannot be empty");
        if (!has("radiussecrets")) return fail("list of RADIUS secrets cannot be empty");
    }

    // Lines that never match here: kept, whatever they ask.
    if (local || type == "hostgssenc") {
        l.note = std::move(note);
        return l;
    }
    if (is_hostname) {
        return fail(std::format("host names are not supported in pg_hba.conf (\"{}\"): give an IP address", hostname));
    }
    if (!one_of(method, {"trust", "reject", "md5", "scram-sha-256", "password"})) {
        return fail(std::format("invalid authentication method \"{}\": not supported by this build", method));
    }
    if (has("clientcert") || has("clientname")) {
        return fail(std::format("{} is not supported: msqld does not verify client certificates", has("clientcert") ? "clientcert" : "clientname"));
    }
    l.note = std::move(note);
    return l;
}

// The host's own addresses and their masks (samehost, samenet).
std::vector<std::tuple<int, std::array<uint8_t, 16>, std::array<uint8_t, 16>>> interfaces()
{
    std::vector<std::tuple<int, std::array<uint8_t, 16>, std::array<uint8_t, 16>>> r;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return r;
    for (auto* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr) continue;
        std::array<uint8_t, 16> a{}, m{};
        if (i->ifa_addr->sa_family == AF_INET) {
            std::memcpy(a.data(), &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, 4);
            if (i->ifa_netmask) std::memcpy(m.data(), &reinterpret_cast<sockaddr_in*>(i->ifa_netmask)->sin_addr, 4);
            r.emplace_back(4, a, m);
        }
        else if (i->ifa_addr->sa_family == AF_INET6) {
            std::memcpy(a.data(), &reinterpret_cast<sockaddr_in6*>(i->ifa_addr)->sin6_addr, 16);
            if (i->ifa_netmask) std::memcpy(m.data(), &reinterpret_cast<sockaddr_in6*>(i->ifa_netmask)->sin6_addr, 16);
            r.emplace_back(6, a, m);
        }
    }
    freeifaddrs(list);
    return r;
}

bool address_matches(const HbaLine& l, const HbaConnection& c)
{
    if (l.addr_kind == 0) return true;
    if (c.family == 0) return false;
    if (l.addr_kind == 3) return l.family == c.family && matches_masked(c.family, l.addr, c.addr, l.mask);
    for (const auto& [fam, a, m]: interfaces()) {
        if (fam != c.family) continue;
        if (l.addr_kind == 1 ? matches_masked(fam, a, c.addr, cidr_mask(128)) : matches_masked(fam, a, c.addr, m)) return true;
    }
    return false;
}

}  // namespace

std::optional<std::pair<int, std::array<uint8_t, 16>>> parse_ip(std::string_view text)
{
    const std::string s(text);
    std::array<uint8_t, 16> a{};
    if (inet_pton(AF_INET, s.c_str(), a.data()) == 1) return std::pair{4, a};
    if (inet_pton(AF_INET6, s.c_str(), a.data()) == 1) return std::pair{6, a};
    return std::nullopt;
}

namespace {

HbaFile parse_with(const std::string& path, std::string_view text, const Reader& read, const HbaOptions& options)
{
    HbaFile out;
    out.path = path;
    out.regex = options.regex;
    std::vector<TokLine> lines;
    Tokenizer{read}.tokenize(path, text, 0, lines);
    for (auto& l: lines) out.lines.push_back(parse_line(std::move(l), options));
    return out;
}

}  // namespace

HbaFile parse_hba(const std::string& path, std::string_view text,
                  const std::function<std::optional<std::string>(const std::string&)>& read, const HbaOptions& options)
{
    Reader r = [&](const std::string& p, int& error) {
        auto t = read(p);
        if (!t) error = ENOENT;
        return t;
    };
    return parse_with(path, text, r, options);
}

HbaFile read_hba(const std::string& path, const HbaOptions& options)
{
    Reader read = [](const std::string& p, int& error) -> std::optional<std::string> {
        const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            error = errno;
            return std::nullopt;
        }
        std::string s;
        char buf[65536];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                error = -errno;
                ::close(fd);
                return std::nullopt;
            }
            if (n == 0) break;
            s.append(buf, size_t(n));
        }
        ::close(fd);
        return s;
    };
    int e = 0;
    std::string error;
    auto text = Tokenizer{read}.open(path, 0, error, e);
    if (!text) {
        HbaFile out;
        out.path = path;
        out.regex = options.regex;
        HbaLine l;
        l.file = path;
        l.error = std::move(error);
        out.lines.push_back(std::move(l));
        return out;
    }
    return parse_with(path, *text, read, options);
}

const HbaLine* check_hba(const HbaFile& file, const HbaConnection& c)
{
    auto member = [&](std::string_view role) { return c.member_of && c.member_of(role); };
    for (const auto& l: file.lines) {
        if (!l.error.empty()) continue;
        if (l.type == "local" || l.type == "hostgssenc") continue;   // no Unix-domain socket, no GSSAPI
        if (l.type == "hostssl" && !c.ssl) continue;
        if (l.type == "hostnossl" && c.ssl) continue;
        if (!address_matches(l, c)) continue;
        // check_db
        const bool db = std::ranges::any_of(l.databases, [&](const HbaToken& t) {
            if (keyword(t, "all")) return true;
            if (keyword(t, "sameuser")) return c.database == c.user;
            if (keyword(t, "samegroup") || keyword(t, "samerole")) return member(c.database);
            if (keyword(t, "replication")) return false;   // no replication connections
            if (regex_token(t)) return regex_matches(file.regex, t, c.database);
            return t.text == c.database;
        });
        if (!db) continue;
        // check_role
        const bool user = std::ranges::any_of(l.users, [&](const HbaToken& t) {
            if (!t.quoted && !t.text.empty() && t.text[0] == '+') return member(std::string_view(t.text).substr(1));
            if (keyword(t, "all")) return true;
            if (regex_token(t)) return regex_matches(file.regex, t, c.user);
            return t.text == c.user;
        });
        if (!user) continue;
        return &l;
    }
    return nullptr;
}

}  // namespace memoria::pgwire
