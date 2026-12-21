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

// datascope: SQL over Memoria store introspection relations, as a shell, a one-shot
// query runner and an MCP server (docs/datascope-design.md, section 4).

#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/shell.hpp>

#ifdef MEMORIA_DATASCOPE_HTTP
#include <memoria/datascope/mcp_http.hpp>
#include <arpa/inet.h>
#endif

#include <unistd.h>

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace memoria::datascope;

namespace {

constexpr std::string_view usage =
    "usage:\n"
    "  datascope [options] [open <name>=<path> ...] -e <sql> [-e <sql> ...]   run queries, print results\n"
    "  datascope [options] [open <name>=<path> ...]                           interactive SQL shell\n"
    "  datascope dump <path> <block_id|block_uid> [<snapshot_id>]             the text dump of one node\n"
    "  datascope mcp [options]                                                MCP server on stdio\n"
    "  datascope mcp --http [http options] [options]                          MCP server on Streamable HTTP\n"
    "options:\n"
    "  -f, --format table|jsonl|csv   output format (default table)\n"
    "  --demo                         add the synthetic relations tnodes, edges, trange\n"
    "  --demo-nodes=N                 nodes in the synthetic forest (default 1000)\n"
    "  --demo-roots=N                 roots in the synthetic forest (default 1)\n"
    "  --demo-damage=K                every K-th synthetic node is damaged (default 0: none)\n"
    "  --lock                         open SWMR stores with a shared lock (fails beside a writer)\n"
    "  --snapshot-cache=N             open snapshots kept per store (default 32)\n"
    "  -h, --help                     this text\n"
    "http options (mcp --http):\n"
    "  --listen <ipv4>:<port>         where to listen (default 127.0.0.1:8765; port 0: a free one)\n"
    "  --allow-remote                 allow a non-loopback --listen address (needs a token)\n"
    "  --token-file <file>            require \"Authorization: Bearer <token>\", the token read from the\n"
    "                                 file; without it, from DATASCOPE_MCP_TOKEN if that is set\n"
    "  --tls-cert <pem> --tls-key <pem>  serve HTTPS (HTTP/1.1 and HTTP/2)\n"
    "  --path <path>                  the MCP endpoint (default /mcp)\n"
    "  --allow-origin <origin>        a browser Origin to accept besides the listener's own (repeatable)\n"
    "  --allow-host <host[:port]>     a Host to accept on a loopback listener besides its own (repeatable)\n"
    "  --max-body-bytes=N             the largest request body (default 4194304)\n"
    "  --max-sessions=N               legacy (initialize) sessions at once (default 64)\n"
    "  --session-idle=S               seconds after which an unused session expires (default 3600)\n"
    "Store kinds (detected from the file): swmr-cow, swmr-cowlite, oltp, lmdb (the data file), memory.\n";

std::optional<std::size_t> number(std::string_view s) {
    std::size_t v{};
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

int fail(std::string_view msg) {
    std::cerr << "datascope: " << msg << "\n" << usage;
    return 2;
}

#ifdef MEMORIA_DATASCOPE_HTTP
// The token of a file or of DATASCOPE_MCP_TOKEN, without the trailing newline.
std::optional<std::string> read_token(const std::string& file, std::string* error) {
    std::string text;
    if (!file.empty()) {
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            *error = "cannot read the token file " + file;
            return std::nullopt;
        }
        std::ostringstream s;
        s << in.rdbuf();
        text = s.str();
    }
    else if (const char* env = std::getenv("DATASCOPE_MCP_TOKEN")) text = env;
    else return std::nullopt;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
    if (text.empty()) {
        *error = file.empty() ? "DATASCOPE_MCP_TOKEN is empty" : "the token file " + file + " is empty";
        return std::nullopt;
    }
    for (unsigned char c: text)
        if (c < 0x21 || c > 0x7E) {
            *error = "the token must be visible ASCII characters";
            return std::nullopt;
        }
    return text;
}

std::optional<std::pair<memoria::reactor::IPAddress, std::uint16_t>> parse_listen(std::string_view s) {
    auto colon = s.rfind(':');
    if (colon == std::string_view::npos) return std::nullopt;
    std::string host(s.substr(0, colon));
    auto port = number(s.substr(colon + 1));
    if (!port || *port > 65535) return std::nullopt;
    in_addr a{};
    if (::inet_pton(AF_INET, host.c_str(), &a) != 1) return std::nullopt;
    return std::pair{memoria::reactor::IPAddress(a), static_cast<std::uint16_t>(*port)};
}
#endif

}

int main(int argc, char** argv) {
    std::vector<std::string_view> args(argv + 1, argv + argc);
    bool mcp = false;
    std::size_t i = 0;
    if (!args.empty() && args[0] == "mcp") { mcp = true; i = 1; }
    if (!args.empty() && args[0] == "dump") {
        if (args.size() < 3 || args.size() > 4) return fail("dump needs <path> <block_id> [<snapshot_id>]");
        try {
            Session session;
            session.open_store("s", args[1]);
            std::optional<std::string_view> snapshot;
            if (args.size() == 4) snapshot = args[3];
            auto d = session.dump_block("s", args[2], snapshot);
            std::cout << "block " << d.block_id << " (uid " << d.block_uid << ") in snapshot " << d.snapshot_id << ", container " << d.ctr_id << "\n" << d.text;
            return 0;
        }
        catch (const std::exception& e) {
            std::cerr << "datascope: " << e.what() << '\n';
            return 1;
        }
    }

    SessionOptions so;
    Format format = Format::table;
    std::vector<std::string> sql;
    std::vector<std::pair<std::string, std::string>> stores;
    bool lock = false;

    bool http = false;
    bool http_option = false;   // an option that only --http takes
#ifdef MEMORIA_DATASCOPE_HTTP
    McpHttpOptions ho;
    std::string token_file, tls_cert, tls_key;
#endif

    for (; i < args.size(); i++) {
        auto a = args[i];
        auto value_of = [&](std::string_view opt) -> std::optional<std::string_view> {
            if (a.starts_with(std::string(opt) + "=")) return a.substr(opt.size() + 1);
            return std::nullopt;
        };
        // "--opt value" or "--opt=value".
        auto value_arg = [&](std::string_view opt) -> std::optional<std::string_view> {
            if (auto v = value_of(opt)) return v;
            if (a == opt && i + 1 < args.size()) return args[++i];
            return std::nullopt;
        };
        if (a == "-h" || a == "--help") { std::cout << usage; return 0; }
        else if (mcp && a == "--http") http = true;
        else if (mcp && (a == "--token" || a.starts_with("--token=")))
            return fail("the token is not taken on the command line (other users can read it there); use --token-file or DATASCOPE_MCP_TOKEN");
#ifdef MEMORIA_DATASCOPE_HTTP
        else if (auto v = mcp ? value_arg("--listen") : std::nullopt) {
            auto l = parse_listen(*v);
            if (!l) return fail("--listen needs <ipv4>:<port>");
            ho.address = l->first;
            ho.port = l->second;
            http_option = true;
        }
        else if (mcp && a == "--allow-remote") { ho.allow_remote = true; http_option = true; }
        else if (auto v = mcp ? value_arg("--token-file") : std::nullopt) { token_file = *v; http_option = true; }
        else if (auto v = mcp ? value_arg("--tls-cert") : std::nullopt) { tls_cert = *v; http_option = true; }
        else if (auto v = mcp ? value_arg("--tls-key") : std::nullopt) { tls_key = *v; http_option = true; }
        else if (auto v = mcp ? value_arg("--path") : std::nullopt) { ho.path = *v; http_option = true; }
        else if (auto v = mcp ? value_arg("--allow-origin") : std::nullopt) { ho.allowed_origins.emplace_back(*v); http_option = true; }
        else if (auto v = mcp ? value_arg("--allow-host") : std::nullopt) { ho.allowed_hosts.emplace_back(*v); http_option = true; }
        else if (auto v = mcp ? value_arg("--max-body-bytes") : std::nullopt) {
            auto n = number(*v);
            if (!n || *n == 0) return fail("--max-body-bytes needs a positive number");
            ho.max_body_bytes = *n;
            http_option = true;
        }
        else if (auto v = mcp ? value_arg("--max-sessions") : std::nullopt) {
            auto n = number(*v);
            if (!n || *n == 0) return fail("--max-sessions needs a positive number");
            ho.max_sessions = *n;
            http_option = true;
        }
        else if (auto v = mcp ? value_arg("--session-idle") : std::nullopt) {
            auto n = number(*v);
            if (!n || *n == 0) return fail("--session-idle needs a positive number of seconds");
            ho.session_idle = std::chrono::seconds(*n);
            http_option = true;
        }
#endif
        else if (a == "--demo") so.demo = true;
        else if (auto v = value_of("--demo-nodes")) {
            auto n = number(*v);
            if (!n) return fail("--demo-nodes needs a number");
            so.demo = true;
            so.demo_params.nodes = *n;
        }
        else if (auto v = value_of("--demo-roots")) {
            auto n = number(*v);
            if (!n || *n == 0) return fail("--demo-roots needs a positive number");
            so.demo = true;
            so.demo_params.roots = *n;
        }
        else if (auto v = value_of("--demo-damage")) {
            auto n = number(*v);
            if (!n) return fail("--demo-damage needs a number");
            so.demo = true;
            so.demo_params.damage_every = *n;
        }
        else if (a == "--lock") lock = true;
        else if (auto v = value_of("--snapshot-cache")) {
            auto n = number(*v);
            if (!n || *n == 0) return fail("--snapshot-cache needs a positive number");
            so.snapshot_cache = *n;
        }
        else if (a == "-f" || a == "--format" || a.starts_with("--format=")) {
            std::string_view name;
            if (a.starts_with("--format=")) name = a.substr(9);
            else if (i + 1 < args.size()) name = args[++i];
            auto f = parse_format(name);
            if (!f) return fail("unknown format " + std::string(name));
            format = *f;
        }
        else if (a == "-e") {
            if (i + 1 >= args.size()) return fail("-e needs SQL text");
            sql.emplace_back(args[++i]);
        }
        else if (a == "open" && !mcp) {
            bool any = false;
            while (i + 1 < args.size() && args[i + 1].find('=') != std::string_view::npos && !args[i + 1].starts_with('-')) {
                auto item = args[++i];
                auto eq = item.find('=');
                stores.emplace_back(std::string(item.substr(0, eq)), std::string(item.substr(eq + 1)));
                any = true;
            }
            if (!any) return fail("open needs <name>=<path>");
        }
        else return fail("unknown argument " + std::string(a));
    }

    if (http_option && !http) return fail("the http options need mcp --http");
    if (http) {
#ifdef MEMORIA_DATASCOPE_HTTP
        if (tls_cert.empty() != tls_key.empty()) return fail("--tls-cert and --tls-key go together");
        if (!tls_cert.empty()) ho.certificate = memoria::http::TlsCertificate{tls_cert, tls_key};
        std::string error;
        ho.token = read_token(token_file, &error);
        if (!error.empty()) return fail(error);
        ho.session = so;
        return run_mcp_http(std::move(ho), argv[0]);
#else
        return fail("this build has no HTTP transport (runtimes/http was not built)");
#endif
    }

    try {
        Session session(so);
        if (mcp) {
            std::ios::sync_with_stdio(false);
            McpServer::install_last_gasp_handlers();
            McpServer server(session);
            server.serve(std::cin, std::cout);
            return 0;
        }
        for (auto& [name, path]: stores) session.open_store(name, path, lock);
        if (!sql.empty()) {
            int failures = 0;
            for (auto& q: sql)
                if (!run_sql(session, q, format, std::cout, std::cerr)) failures++;
            return failures ? 1 : 0;
        }
        ShellOptions sh{format, isatty(STDIN_FILENO) != 0};
        if (sh.prompt) std::cout << "datascope: SQL over introspection relations; .help lists the commands\n";
        return run_shell(session, std::cin, std::cout, std::cerr, sh) ? 1 : 0;
    }
    catch (const std::exception& e) {
        std::cerr << "datascope: " << e.what() << '\n';
        return 1;
    }
}
