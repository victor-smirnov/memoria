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

// A SQL database read in a store's snapshot, for inspection (datascope;
// docs/sql-tables-design.md, T-i): its relations as the catalog has them, a
// table's rows as the engine reads them. Read only: nothing is written to the
// snapshot.

#include <memoria/core/error.hpp>
#include <memoria/api/store/memory_store_api.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class Storage;

class Inspection {
public:
    struct Column {
        std::string name;
        std::string type;          // its SQL name: "integer", "numeric(10,2)", ...
        bool not_null{};
    };

    struct Relation {
        uint64_t oid{};
        std::string schema;
        std::string name;
        std::string kind;          // table, view, index
        std::string sql;           // as the catalog keeps it
        std::vector<Column> cols;  // a table's
        std::string table;         // an index's table: schema.name
        std::vector<uint64_t> containers;   // the container numbers (ctr ids: ctr_text())
        bool clustered{};          // a table clustered by its integer key (T1)
    };

    // The database in the snapshot, or nothing when it has no SQL catalog.
    static Expected<std::optional<Inspection>> open(SnpSharedPtr<IMemorySnapshot<CoreApiProfile>> snp);

    const std::vector<Relation>& relations() const noexcept { return rels_; }

    // A table's rows in its order (RID, or key when clustered): the RID and
    // the row as a JSON object of its columns (numbers and booleans as JSON's,
    // the rest as strings, NULL as null); false from fn stops. `from`: the
    // rows from this row number (0: the first) on.
    Expected<void> rows(uint64_t oid, const std::function<bool (int64_t rid, std::string_view json)>& fn,
                        uint64_t from = 0) const;

    // The text of a container number as the store's CtrID (datascope's ctr_id).
    static std::string ctr_text(uint64_t n);

private:
    std::shared_ptr<Storage> st_;
    std::vector<Relation> rels_;
};

}
