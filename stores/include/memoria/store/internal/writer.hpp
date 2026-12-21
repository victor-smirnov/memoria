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

// The internal writer handle (docs/write-transactions.md, "Internal handle"):
// explicit begin, prepare, commit and rollback for code a write() lambda does
// not fit: the SQL engine's interactive transactions and savepoints, the crash
// and recovery tests (a prepared, uncommitted writer), the stores' own tools.
// User code writes through write().
//
// The handle keeps W2 (a writer's handles refuse mutations after its end) and
// W3 (its mutations are its owner fiber's; prepare, commit and rollback make
// the calling fiber the owner), but its owner ends it.

#include <memoria/api/store/txn_ctx.hpp>

namespace memoria::store::internal {

// begin(store), begin(store, branch), branch_from(store, source, name),
// branch(snapshot) (memory store), prepare(writer, cp), commit(writer, cp),
// rollback(writer).
template <typename Store>
auto begin(Store& store) { return WriterAccess::begin(store); }

template <typename Store>
auto begin(Store& store, U8StringView branch) { return WriterAccess::begin(store, branch); }

template <typename Store, typename Source>
auto branch_from(Store& store, const Source& source, U8StringView new_branch) {
    return WriterAccess::branch_from(store, source, new_branch);
}

template <typename Snapshot>
auto branch(Snapshot& snapshot) { return WriterAccess::branch(snapshot); }

template <typename Ptr>
void prepare(Ptr&& writer, ConsistencyPoint cp = ConsistencyPoint::AUTO) { WriterAccess::prepare(writer, cp); }

// CL2 (docs/msqld-cluster-design.md): a two-phase prepare, `mark` the
// transaction's ID (not null). The writer's parent must be the store's last
// consistency point (CONFLICT otherwise); its commit then publishes it, and a
// crash before leaves it in doubt: the next open asks SWMRParams::resolve_in_doubt().
template <typename Ptr>
void prepare_two_phase(Ptr&& writer, const UUID& mark) { WriterAccess::prepare_two_phase(writer, mark); }

template <typename Ptr>
void commit(Ptr&& writer, ConsistencyPoint cp = ConsistencyPoint::AUTO) { WriterAccess::commit(writer, cp); }

template <typename Ptr>
void rollback(Ptr&& writer) { WriterAccess::rollback(writer); }

// The writer's owner (W3) made the current fiber: its work goes on there
// (the SQL engine's producer fibers, docs/session-store-design.md 7.3.2).
// The fibers it moves between must not run its work at once.
template <typename Ptr>
void adopt(Ptr&& writer) { WriterAccess::adopt(writer); }

}
