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

// The HTTP server as an origin of the HTTP Garden
// (https://github.com/narfindustries/http-garden; docs/http-design.md, "Conformance"):
// every request it accepts gets 200 and a JSON echo of what it parsed,
//
//   {"method": B, "uri": B, "version": B, "headers": [[B, B], ...], "body": B}
//
// each B base64; trailer fields follow the header fields. A request the
// server rejects gets its 4xx or 5xx, which the garden counts as a
// rejection. Serves on 127.0.0.1 until killed:
//
//   http_garden_origin [--port 18081] [--cpus N]

#include <memoria/http/server.hpp>

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::http;

namespace {

std::string base64(std::string_view in)
{
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t c = 0;
    for (; c + 2 < in.size(); c += 3) {
        uint32_t v = (uint8_t(in[c]) << 16) | (uint8_t(in[c + 1]) << 8) | uint8_t(in[c + 2]);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
    }
    if (c + 1 == in.size()) {
        uint32_t v = uint8_t(in[c]) << 16;
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += "==";
    }
    else if (c + 2 == in.size()) {
        uint32_t v = (uint8_t(in[c]) << 16) | (uint8_t(in[c + 1]) << 8);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

Expected<Response> echo(Request& r)
{
    std::string json = "{\"method\":\"" + base64(r.method_name()) + "\",\"uri\":\"" + base64(r.target()) +
                       "\",\"version\":\"" + base64(fmt::format("HTTP/{}.{}", r.version_major(), r.version_minor())) +
                       "\",\"headers\":[";
    bool first = true;
    auto field = [&](HeaderView h) {
        json += first ? "[\"" : ",[\"";
        first = false;
        json += base64(h.name);
        json += "\",\"";
        json += base64(h.value);
        json += "\"]";
    };
    for (std::size_t c = 0; c < r.header_count(); c++) {
        field(r.header(c));
    }
    for (std::size_t c = 0; c < r.trailer_count(); c++) {
        field(r.trailer(c));
    }
    json += "],\"body\":\"" + base64(r.body()) + "\"}";
    return Response::text(200, std::move(json), "application/json");
}

}

int main(int argc, char** argv)
{
    uint16_t port = 18081;
    int cpus = 1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) {
            port = static_cast<uint16_t>(std::atoi(argv[++i]));
        }
        else if (a == "--cpus" && i + 1 < argc) {
            cpus = std::max(1, std::atoi(argv[++i]));
        }
        else {
            std::fprintf(stderr, "usage: http_garden_origin [--port 18081] [--cpus N]\n");
            return 2;
        }
    }

    std::string threads = std::to_string(cpus);
    std::vector<char*> args{argv[0], const_cast<char*>("--threads"), threads.data(), nullptr};
    return reactor::Application::run(static_cast<int>(args.size() - 1), args.data(), [port, cpus] {
        reactor::ShutdownOnScopeExit shutdown;
        Routes routes;
        routes.fallback(echo);
        ServerConfig config;
        config.port = port;
        auto group = ServerGroup::start(config, routes, cpus);
        if (!group) {
            std::fprintf(stderr, "http_garden_origin: %s\n", to_string(group.error()).c_str());
            return 1;
        }
        std::printf("serving the HTTP Garden's origin format on 127.0.0.1:%u (%d CPUs)\n", (*group)->port(), cpus);
        std::fflush(stdout);
        while (true) {
            reactor::engine().sleep_for(std::chrono::milliseconds(1000));
        }
        return 0;
    });
}
