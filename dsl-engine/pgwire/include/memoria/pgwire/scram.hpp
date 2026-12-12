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

// SCRAM-SHA-256 (RFC 5802, RFC 7677) as PostgreSQL speaks it (docs/msql-design.md,
// M4): the client's and the server's sides, and the stored verifier
// ("SCRAM-SHA-256$<iterations>:<salt>$<StoredKey>:<ServerKey>", base64, as
// pg_authid.rolpassword). No channel binding ("n,,"). The password is used
// as given (no SASLprep: ASCII passwords are the same).

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::pgwire {

std::string base64_encode(std::string_view bytes);
std::optional<std::string> base64_decode(std::string_view text);

struct ScramVerifier {
    int iterations{4096};
    std::string salt;          // bytes
    std::string stored_key;    // bytes
    std::string server_key;    // bytes

    static std::optional<ScramVerifier> parse(std::string_view text);
    std::string text() const;
};

// A verifier of the password: a random salt unless one is given.
ScramVerifier scram_verifier(std::string_view password, int iterations = 4096, std::string_view salt = {});

class ScramServer {
public:
    // `nonce`: the server's part of the nonce; empty: random.
    explicit ScramServer(ScramVerifier v, std::string nonce = {});

    // client-first-message -> server-first-message; nothing when malformed.
    std::optional<std::string> first(std::string_view client_first);
    // client-final-message -> server-final-message; nothing when the proof is wrong.
    std::optional<std::string> final(std::string_view client_final);

private:
    ScramVerifier v_;
    std::string server_nonce_;
    std::string client_first_bare_;
    std::string server_first_;
    std::string nonce_;
};

class ScramClient {
public:
    // The most PBKDF2 iterations the client runs for a server: a server
    // that asks for more is refused (M-R20, M-R18's open item: any count up
    // to 2^31 was run, minutes of CPU on a server's word). PostgreSQL's
    // default is 4096; a million is a hardened setting.
    static constexpr int MAX_ITERATIONS = 10'000'000;

    // `nonce`: the client's nonce; empty: random.
    explicit ScramClient(std::string password, std::string nonce = {});

    std::string first();                                            // client-first-message
    std::optional<std::string> final(std::string_view server_first);   // client-final-message
    bool verify(std::string_view server_final) const;                 // the server's signature

private:
    std::string password_;
    std::string nonce_;
    std::string client_first_bare_;
    std::string server_signature_;
};

}
