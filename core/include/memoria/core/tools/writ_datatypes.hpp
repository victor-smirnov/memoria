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

// Memoria datatypes in Writ documents (ADR 0062 R11g): of Hermes's datatypes only
// Uid256 and Uid64 are not Writ natives, so they are Writ user datatypes, registered
// at core init (InitTypeReflections).

#include <memoria/core/error.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>

#include <logos/writ/any_val.hpp>
#include <logos/writ/arena.hpp>
#include <logos/writ/user_datatype.hpp>

#include <optional>

namespace memoria {

inline constexpr uint64_t WRIT_UID256_CODE = logos::writ::USER_DATATYPE_CODE_BASE + TypeHash<Uid256>::Value;
inline constexpr uint64_t WRIT_UID64_CODE  = logos::writ::USER_DATATYPE_CODE_BASE + TypeHash<Uid64>::Value;

// A UID value made in `arena`; Writ's error when it refuses it.
Expected<logos::writ::AnyVal> writ_uid256(logos::writ::Arena& arena, const UID256& uid);
Expected<logos::writ::AnyVal> writ_uid64(logos::writ::Arena& arena, const UID64& uid);

// The UID `v` holds, or nullopt when it holds another kind.
std::optional<UID256> writ_as_uid256(logos::writ::AnyVal v);
std::optional<UID64> writ_as_uid64(logos::writ::AnyVal v);

}
