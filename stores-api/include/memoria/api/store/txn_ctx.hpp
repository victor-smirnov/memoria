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

// Write transactions as lambdas (docs/write-transactions.md): a store's
// write(fn) begins a writer, calls fn(TxnCtx&) on the calling fiber, and
// commits when fn returns a value, rolls back when it returns an error, calls
// ctx.abort() or throws. Nothing in TxnCtx commits, prepares or rolls back.

#include <memoria/api/store/store_api_common.hpp>
#include <memoria/core/error_adapters.hpp>

#include <concepts>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

namespace memoria {

// The begin, prepare, commit and rollback of a writer: for write() and the
// stores' internal handle (stores/include/memoria/store/internal/writer.hpp)
// only. User code writes through write().
struct WriterAccess {
    template <typename Ptr>
    static void commit(Ptr&& w, ConsistencyPoint cp) { w->commit_writer(cp); }

    template <typename Ptr>
    static void prepare(Ptr&& w, ConsistencyPoint cp) { w->prepare_writer(cp); }

    template <typename Ptr>
    static void prepare_two_phase(Ptr&& w, const UUID& mark) { w->prepare_writer_two_phase(mark); }

    template <typename Ptr>
    static void rollback(Ptr&& w) { w->rollback_writer(); }

    template <typename Ptr>
    static void adopt(Ptr&& w) { w->adopt_writer(); }

    template <typename Store>
    static auto begin(Store& store) { return store.begin_writer(); }

    template <typename Store>
    static auto begin(Store& store, U8StringView branch) { return store.begin_writer(branch); }

    template <typename Store, typename Source>
    static auto branch_from(Store& store, const Source& source, U8StringView new_branch) {
        return store.branch_from_writer(source, new_branch);
    }

    // A child of a committed memory-store snapshot.
    template <typename Snapshot>
    static auto branch(Snapshot& snapshot) { return snapshot.branch_writer(); }
};


namespace detail {

// A container by ID, null when there is none; a container of another type
// is an error.
template <typename CtrName, typename Profile>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find_or_null(IROStoreSnapshotCtrOps<Profile>& snp, const ApiProfileCtrID<Profile>& ctr_id)
{
    if (!snp.ctr_type_name_for(ctr_id)) {
        return CtrSharedPtr<ICtrApi<CtrName, Profile>>{};
    }
    auto ctr_ref = snp.find(ctr_id);
    if (!ctr_ref) {
        return CtrSharedPtr<ICtrApi<CtrName, Profile>>{};
    }
    U8String signature = make_datatype_signature<CtrName>().name();
    if (ctr_ref->describe_datatype() != signature) {
        MEMORIA_MAKE_GENERIC_ERROR(
                    "Container type mismatch. Expected: {}, actual: {}",
                    signature,
                    ctr_ref->describe_datatype()
                    ).do_throw();
    }
    return memoria_static_pointer_cast<ICtrApi<CtrName, Profile>>(std::move(ctr_ref));
}

template <typename T>
struct WriteResultOf {
    using type = T;
    static constexpr bool is_expected = false;
};

template <typename T>
struct WriteResultOf<logos::expected<T, Error>> {
    using type = T;
    static constexpr bool is_expected = true;
};

struct TxnCtxAccess;

}

// The transaction's context. Profile is the store's API profile, WriterPtr the
// pointer to its writer.
template <typename Profile, typename WriterPtr>
class TxnCtx {
    using Writer = typename WriterPtr::element_type;
    using OpsPtr = SnpSharedPtr<IROStoreWritableSnapshotCtrOps<Profile>>;
    using ROOpsPtr = SnpSharedPtr<IROStoreSnapshotCtrOps<Profile>>;

    WriterPtr w_;
    ConsistencyPoint cp_{ConsistencyPoint::AUTO};
    std::optional<Error> abort_;
    bool as_master_{false};
    std::optional<U8String> as_branch_;

    OpsPtr ops() const { return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(w_); }

public:
    using ProfileT    = Profile;
    using CtrID       = ApiProfileCtrID<Profile>;
    using SnapshotID  = ApiProfileSnapshotID<Profile>;
    using CtrReferenceableT = CtrSharedPtr<CtrReferenceable<Profile>>;

    explicit TxnCtx(WriterPtr w): w_(std::move(w)) {}

    TxnCtx(const TxnCtx&) = delete("a transaction context lives in its write() call");
    TxnCtx(TxnCtx&&) = delete("a transaction context lives in its write() call");
    TxnCtx& operator=(const TxnCtx&) = delete("a transaction context lives in its write() call");
    TxnCtx& operator=(TxnCtx&&) = delete("a transaction context lives in its write() call");

    // ctx->op(...) as ctx.op(...): code generic over a snapshot pointer
    // takes the context too.
    TxnCtx* operator->() noexcept { return this; }
    const TxnCtx* operator->() const noexcept { return this; }

    // --------------------------------------------------- containers

    CtrReferenceableT create(const TypeSignature& decl, const CtrID& ctr_id) { return w_->create(decl, ctr_id); }
    CtrReferenceableT create(const TypeSignature& decl) { return w_->create(decl); }
    CtrReferenceableT create(U8StringView type_def, const CtrID& ctr_id) { return w_->create(type_def, ctr_id); }
    CtrReferenceableT create(U8StringView type_def) { return w_->create(type_def); }

    CtrReferenceableT find(const CtrID& ctr_id) { return w_->find(ctr_id); }

    bool drop_ctr(const CtrID& ctr_id) { return w_->drop_ctr(ctr_id); }
    CtrID clone_ctr(const CtrID& ctr_id, const CtrID& new_id) { return w_->clone_ctr(ctr_id, new_id); }
    CtrID clone_ctr(const CtrID& ctr_id) { return w_->clone_ctr(ctr_id); }

    void import_new_ctr_from(ROOpsPtr from, const CtrID& ctr_id) { w_->import_new_ctr_from(std::move(from), ctr_id); }
    void import_ctr_from(ROOpsPtr from, const CtrID& ctr_id) { w_->import_ctr_from(std::move(from), ctr_id); }

    std::vector<CtrID> container_names() const { return w_->container_names(); }
    Optional<U8String> ctr_type_name_for(const CtrID& ctr_id) { return w_->ctr_type_name_for(ctr_id); }
    void check(const CheckResultConsumerFn& consumer) { w_->check(consumer); }

    // A mutation failed (docs/error-model.md, "Failed mutations and space"):
    // the commit will be refused; fn should return.
    bool is_failed() const noexcept { return w_->is_failed(); }

    // --------------------------------------------------- the transaction

    SnapshotID snapshot_id() const
    {
        if constexpr (requires (Writer& w) { w.uuid(); }) {
            return w_->uuid();
        }
        else {
            return w_->snapshot_id();
        }
    }

    // Applied at the commit (SWMR, OLTP; the others ignore it).
    void set_consistency_point(ConsistencyPoint cp) noexcept { cp_ = cp; }
    ConsistencyPoint consistency_point() const noexcept { return cp_; }

    // The transaction is rolled back when fn returns, and write() returns
    // the error. The first abort's error is kept.
    void abort(Error error)
    {
        if (!abort_) {
            abort_.emplace(std::move(error));
        }
    }
    // ctx.abort(make_error(...)).
    void abort(std::unexpected<Error>&& error) { abort(std::move(error).error()); }
    bool is_aborted() const noexcept { return abort_.has_value(); }

    // The transaction's blocks, as inspection tools read them
    // (docs/datascope-design.md); the cursor lives within the transaction.
    auto inspect_blocks(const Optional<CtrID>& ctr_id) requires requires (Writer& w) { w.inspect_blocks(ctr_id); } {
        return w_->inspect_blocks(ctr_id);
    }

    // --------------------------------------------------- SWMR

    void set_transient(bool transient) requires requires (Writer& w) { w.set_transient(true); } {
        w_->set_transient(transient);
    }
    bool remove_snapshot(const SnapshotID& id) requires requires (Writer& w) { w.remove_snapshot(id); } {
        return w_->remove_snapshot(id);
    }
    bool remove_branch(U8StringView name) requires requires (Writer& w) { w.remove_branch(name); } {
        return w_->remove_branch(name);
    }

    // --------------------------------------------------- memory store

    void set_metadata(U8StringRef metadata) requires requires (Writer& w) { w.set_snapshot_metadata(metadata); } {
        w_->set_snapshot_metadata(metadata);
    }
    // The committed snapshot becomes the master, or the branch's head, at
    // the commit.
    void set_as_master() requires requires (Writer& w) { w.set_as_master(); } {
        as_master_ = true;
    }
    void set_as_branch(U8StringView name) requires requires (Writer& w) { w.set_as_branch(U8String(name)); } {
        as_branch_ = U8String(name);
    }
    void copy_ctr_from(ROOpsPtr from, const CtrID& ctr_id) requires requires (Writer& w) { w.copy_ctr_from(from, ctr_id); } {
        w_->copy_ctr_from(std::move(from), ctr_id);
    }
    void copy_new_ctr_from(ROOpsPtr from, const CtrID& ctr_id) requires requires (Writer& w) { w.copy_new_ctr_from(from, ctr_id); } {
        w_->copy_new_ctr_from(std::move(from), ctr_id);
    }

    // --------------------------------------------------- typed containers
    // create(), find(), find_or_create(): free functions below, callable
    // qualified (memoria::create(ctx, ...)) and found by ADL.
    friend struct detail::TxnCtxAccess;

    // --------------------------------------------------- write()'s

    // The commit, with the memory store's master/branch at it.
    void commit_()
    {
        WriterAccess::commit(w_, cp_);
        if constexpr (requires (Writer& w) { w.set_as_master(); }) {
            if (as_master_) {
                w_->set_as_master();
            }
            if (as_branch_) {
                w_->set_as_branch(*as_branch_);
            }
        }
    }

    std::optional<Error>& abort_error_() noexcept { return abort_; }
    WriterPtr& writer_() noexcept { return w_; }
};

namespace detail {

// write()'s body: begin(), fn(ctx), then the commit or the rollback (the
// table in docs/write-transactions.md). A writer that can't begin is the
// error write() returns.
template <typename Profile, typename Begin, typename Fn>
auto run_write(Begin&& begin, Fn&& fn)
{
    using WriterPtr = std::decay_t<std::invoke_result_t<Begin&>>;
    using Ctx = TxnCtx<Profile, WriterPtr>;
    using Ret = std::invoke_result_t<Fn&, Ctx&>;
    using RO = WriteResultOf<Ret>;
    using R = typename RO::type;

    auto began = catch_as_error([&] { return std::invoke(begin); });
    if (!began) {
        return Expected<R>(std::unexpected(std::move(began.error())));
    }

    Ctx ctx(std::move(*began));

    // Rolls back unless the transaction ended: fn threw, returned an error,
    // or the commit failed. A rollback's own failure is not reported over
    // the first error.
    struct Guard {
        Ctx& ctx;
        bool done{false};
        ~Guard() {
            if (!done) {
                (void)catch_as_error([&] { WriterAccess::rollback(ctx.writer_()); });
            }
        }
    } guard{ctx};

    auto call = [&]() -> Expected<R> {
        if constexpr (RO::is_expected) {
            return std::invoke(fn, ctx);
        }
        else if constexpr (std::is_void_v<R>) {
            std::invoke(fn, ctx);
            return {};
        }
        else {
            return std::invoke(fn, ctx);
        }
    };

    Expected<R> result = call();
    if (!result) {
        return result;
    }
    if (ctx.abort_error_()) {
        return Expected<R>(std::unexpected(std::move(*ctx.abort_error_())));
    }

    auto committed = catch_as_error([&] { ctx.commit_(); });
    if (!committed) {
        return Expected<R>(std::unexpected(std::move(committed.error())));
    }
    guard.done = true;
    return result;
}

}

namespace detail {

struct TxnCtxAccess {
    template <typename Ctx>
    static auto ops(Ctx& ctx) { return ctx.ops(); }

    template <typename Ctx>
    static auto& writer(Ctx& ctx) { return *ctx.w_; }
};

}

template <typename CtrName, typename Profile, typename WriterPtr>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(TxnCtx<Profile, WriterPtr>& ctx, const CtrName& ctr_type_name, const ApiProfileCtrID<Profile>& ctr_id) {
    return memoria::create<CtrName, Profile>(detail::TxnCtxAccess::ops(ctx), ctr_type_name, ctr_id);
}

template <typename CtrName, typename Profile, typename WriterPtr>
CtrSharedPtr<ICtrApi<CtrName, Profile>> create(TxnCtx<Profile, WriterPtr>& ctx, const CtrName& ctr_type_name) {
    return memoria::create<CtrName, Profile>(detail::TxnCtxAccess::ops(ctx), ctr_type_name);
}

// Null when there is no such container.
template <typename CtrName, typename Profile, typename WriterPtr>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find(TxnCtx<Profile, WriterPtr>& ctx, const ApiProfileCtrID<Profile>& ctr_id) {
    return detail::find_or_null<CtrName, Profile>(detail::TxnCtxAccess::writer(ctx), ctr_id);
}

template <typename CtrName, typename Profile, typename WriterPtr>
CtrSharedPtr<ICtrApi<CtrName, Profile>> find_or_create(TxnCtx<Profile, WriterPtr>& ctx, const CtrName& ctr_type_name, const ApiProfileCtrID<Profile>& ctr_id) {
    return memoria::find_or_create<CtrName, Profile>(detail::TxnCtxAccess::ops(ctx), ctr_type_name, ctr_id);
}

}
