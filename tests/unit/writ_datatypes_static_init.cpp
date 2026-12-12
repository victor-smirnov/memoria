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

// M-R20 (M-R8's open item): a program that orders Writ keys has Memoria's
// Writ datatypes registered without any initialisation call; unregistered,
// Writ ordered temporal and UID values by their raw words. No InitMemoria
// here, on purpose.

#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/tools/writ_keys.hpp>

#include <logos/writ/user_datatype.hpp>

#include <cstdio>

int main()
{
    using namespace memoria;
    // Links the file that orders keys, as any user of WritKey does.
    (void)writ_key_type(WritKey());

    const uint64_t codes[] = {WritUserCode<Timestamp>, WritUserCode<Date>, WritUserCode<Interval>, WritUserCode<UUID>};
    for (uint64_t code: codes) {
        const logos::writ::UserDatatype* dt = logos::writ::find_user_datatype(code);
        if (!dt || !dt->compare) {
            std::printf("Writ user datatype %llu is not registered\n", static_cast<unsigned long long>(code));
            return 1;
        }
    }
    std::printf("registered\n");
    return 0;
}
