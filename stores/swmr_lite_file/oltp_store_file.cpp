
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

// The OLTP store (docs/oltp-store-design.md): an SWMR store of CowLite in
// QUEUE reclamation behind IOLTPStore.

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/swmr/block/swmr_file_store.hpp>

#include <sched.h>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace memoria {

namespace {

using Profile = CowLiteProfile;
using ApiProfileT = ApiProfile<Profile>;
using StoreT = FileSWMRStore<Profile>;

class OLTPStoreImpl final: public IOLTPStore<ApiProfileT> {
    SharedPtr<StoreT> store_;

public:
    OLTPStoreImpl(SharedPtr<StoreT> store) noexcept:
        store_(std::move(store))
    {}

    ReadOnlySnapshotPtr open() override {
        return store_->open();
    }

    WritableSnapshotPtr begin_writer() override {
        return store_->begin();
    }

    Optional<SequenceID> check(const CheckResultConsumerFn& consumer) override {
        return store_->check(consumer);
    }

    U8String describe() const override {
        return format_u8("OLTPStore<{}>", TypeNameFactory<Profile>::name());
    }

    void set_async(bool is_async) override {
        store_->set_sync_commits(!is_async);
    }

    bool is_async() const override {
        return !store_->sync_commits();
    }

    // A new store file with the head's state (docs/oltp-store-design.md,
    // P9), durable when this returns. Without compaction: the head's image,
    // every block at its position. With it: the containers copied into a
    // new store, each one's blocks by levels, so a scan of the copy reads
    // forward.
    void copy_to(U8String path, bool with_compaction) override
    {
        // B19: a regular file is made, never overwritten; a partition is
        // the copy's whole device (both copies alike).
        const std::string target = path.to_std_string();
        const bool partition = store::is_block_device_path(target);
        if (!partition && std::filesystem::exists(target)) {
            MEMORIA_MAKE_GENERIC_ERROR("Provided file {} already exists", path).do_throw();
        }
        // Set once this call made the copy's device: only then is a failed
        // copy discarded (a refusal before it, of a partition holding a file
        // system or of a file another copy made meanwhile, touches nothing).
        bool created = false;
        try {
            if (with_compaction) {
                copy_compacted(path, created);
            }
            else {
                copy_image(target, partition, created);
            }
        }
        catch (...) {
            // A failed copy leaves nothing that opens (a retry finds no
            // file in its way).
            if (created) {
                discard_copy(target, partition);
            }
            throw;
        }
    }

private:
    // Without compaction: the head's image, every block at its position.
    void copy_image(const std::string& target, bool partition, bool& created)
    {
        // The head's store size: the file may be larger (G1). A commit
        // before the image is taken may grow it: write_head_image() grows
        // the copy to the head it takes.
        const uint64_t size = store_->head_file_size();
        // Again after head_file_size() (it may suspend): a file another
        // fiber's copy made meanwhile is not truncated.
        if (!partition && std::filesystem::exists(target)) {
            MEMORIA_MAKE_GENERIC_ERROR("Provided file {} already exists", target).do_throw();
        }
        auto device = store::FileDevice::open(target, {.create = true, .initial_size = size});
        if (!device) {
            throw_error(std::move(device).error());
        }
        created = true;
        store_->write_head_image(**device);
    }

    // With compaction: the containers copied into a new store, each one's
    // blocks by levels, so a scan of the copy reads forward.
    void copy_compacted(U8String path, bool& created)
    {
        auto src = store_->open_head_snapshot();

        // The copy starts at the smallest store and grows to its data
        // (docs/swmr-file-growth-design.md).
        SWMRParams params(2);
        params.reclamation(SWMRReclamation::QUEUE);
        auto copy = MakeShared<StoreT>(path, params, CreateFileStore{});
        created = true;
        copy->init_store();

        auto snp = copy->begin();
        try {
            auto writer = memoria_dynamic_pointer_cast<SWMRStoreWritableSnapshotBase<Profile>>(snp);
            for (const auto& ctr_id: src->container_names()) {
                writer->import_compacted(*src, ctr_id);
            }
            ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
        }
        catch (...) {
            if (!snp->is_committed()) {
                try { ::memoria::store::internal::rollback(snp); } catch (...) {}
            }
            snp.reset();
            // Closed here, before the copy is discarded (its destructor
            // would close it as a valid empty store).
            try { copy->close(); } catch (...) {}
            throw;
        }
        copy->close();
    }

    static void discard_copy(const std::string& target, bool partition) noexcept
    {
        try {
            if (!partition) {
                std::error_code ec;
                std::filesystem::remove(target, ec);
                return;
            }
            // A partition stays: its two header slots are zeroed, so the
            // copy does not open.
            auto device = store::FileDevice::open(target, {});
            if (device) {
                store::AlignedBuffer zeros(2 * 4096);
                std::memset(zeros.data(), 0, zeros.size());
                if ((*device)->write(0, zeros.span())) {
                    (void)(*device)->barrier();
                }
            }
        }
        catch (...) {}
    }

public:
    void flush(bool) override {
        store_->flush(FlushType::DEFAULT);
    }

    bool flush_head() override {
        return store_->flush_head();
    }

    uint64_t set_cp_snapshot_threshold(uint64_t commits) override {
        return store_->set_cp_snapshot_threshold(commits);
    }

    uint64_t set_cp_allocation_threshold(uint64_t blocks) override {
        return store_->set_cp_allocation_threshold(blocks);
    }

    int64_t set_cp_timeout(int64_t ms) override {
        return store_->set_cp_timeout(ms);
    }

    void set_trim(const SWMRTrimPolicy& policy) override {
        store_->set_trim(policy);
    }

    uint64_t trim(uint64_t min_run) override {
        return store_->trim(min_run);
    }

    void close() override {
        store_->close();
    }

    uint64_t eviction_queue_blocks() override {
        return store_->eviction_queue_blocks();
    }

    std::shared_ptr<OLTPReaderHub> reader_hub() override {
        return store_->reader_hub(store_->file_name().to_std_string());
    }

    void set_cache_bounds(const OLTPCacheBounds& bounds) override {
        if (bounds.writer && store_->is_attached()) {
            auto& cache = store_->block_cache();
            cache.set_bound(swmr_cache_bound(bounds.writer));
            if (auto r = cache.shrink(); !r) {
                throw_error(std::move(r.error()));
            }
        }
        if (bounds.reader || bounds.domain) {
            reader_hub()->set_cache_bounds(bounds.reader, bounds.domain);
        }
    }

    Optional<SWMRCacheStats> cache_stats() override {
        return store_->is_attached() ? store_->cache_stats() : Optional<SWMRCacheStats>{};
    }

    uint64_t cache_resident_bytes() override {
        const uint64_t own = store_->is_attached() ? store_->block_cache().resident_bytes() : 0;
        return own + reader_hub()->resident_bytes();
    }

    uint64_t device_reads() override {
        const auto own = store_->is_attached() ? store_->block_cache().stats().misses : 0;
        return own + reader_hub()->device_reads();
    }
};

namespace {

// The NUMA node of the core the calling thread runs on (P3.3: its domain),
// from /sys/devices/system/node; 0 without that information.
int current_numa_node()
{
    static const std::vector<int> node_of_cpu = [] {
        std::vector<int> map;
        std::error_code ec;
        const std::filesystem::path root("/sys/devices/system/node");
        for (const auto& entry: std::filesystem::directory_iterator(root, ec)) {
            const std::string name = entry.path().filename().string();
            if (!name.starts_with("node") || name.size() == 4) continue;
            const int node = std::atoi(name.c_str() + 4);
            std::ifstream in(entry.path() / "cpulist");
            std::string list;
            std::getline(in, list);
            // "0-7,16-23"
            size_t i = 0;
            while (i < list.size()) {
                size_t end = list.find(',', i);
                if (end == std::string::npos) end = list.size();
                const std::string item = list.substr(i, end - i);
                const auto dash = item.find('-');
                const int from = std::atoi(item.c_str());
                const int to = dash == std::string::npos ? from : std::atoi(item.c_str() + dash + 1);
                if (from >= 0 && to >= from && to < 65536) {
                    if (map.size() <= size_t(to)) map.resize(size_t(to) + 1, 0);
                    for (int c = from; c <= to; c++) map[size_t(c)] = node;
                }
                i = end + 1;
            }
        }
        return map;
    }();
    const int cpu = sched_getcpu();
    return cpu >= 0 && size_t(cpu) < node_of_cpu.size() ? node_of_cpu[size_t(cpu)] : 0;
}

}

// A read context (docs/msqld-parallelism-design.md, P3.1): an inspection
// open of the store's file on this thread, following the heads the store
// publishes. Its announcement (the hub's slot) is set before the head it
// names is read: the writer frees nothing an announced head reaches.
class OLTPReadContextImpl final: public IOLTPReadContext<ApiProfileT> {
    std::shared_ptr<OLTPReaderHub> hub_;
    std::shared_ptr<OLTPReaderHub::Slot> slot_;   // before hub_ is released
    SharedPtr<StoreT> store_;
    uint64_t followed_{};
    OLTPPoint opened_{};   // the last open's (X2)
    // P3.3, P3.4: the second level, the domain's: the thread's domain (set
    // by what bound it, msqld), else the node it runs on. A thread moved to
    // another domain takes that one's at its next open().
    std::shared_ptr<store::DomainCache> domain_;
    int domain_key_{-1};
    uint64_t domain_bound_{};
    // The hub's bounds applied, and the device reads reported (C2, C3).
    uint64_t bounds_generation_{};
    uint64_t reads_reported_{};

    static int domain_key()
    {
        const int d = store::current_domain();
        return d >= 0 ? d : -2 - current_numa_node();   // a server's keys are its own, >= 0
    }

    void take_domain()
    {
        if (!domain_bound_) return;
        domain_key_ = domain_key();
        auto d = hub_->domain(domain_key_, domain_bound_);
        store_->block_cache().set_domain(d.get());
        domain_ = std::move(d);   // the one before let go after
    }

    // The head to open (the last published; of a store of branches, the
    // branch's): announced with the snapshots in use, then checked to be
    // still published (else announced again). A store of branches' writer
    // evicts no snapshot announced or published (RC-L1,
    // docs/sql-branches-design.md 5.0).
    OLTPReaderHub::Head announce(std::string_view branch = {})
    {
        const auto in_use = store_ ? store_->in_use_sequences() : std::vector<uint64_t>{};
        for (;;) {
            OLTPReaderHub::Head head;
            uint64_t published;
            if (branch.empty()) {
                head = hub_->head();
                published = head.sequence;
            }
            else {
                auto h = hub_->head(branch);
                if (!h) {
                    MEMORIA_MAKE_GENERIC_ERROR("The store has no durable head of branch {}", branch).do_throw();
                }
                head = h->first;
                published = h->second;
            }
            auto held = in_use;
            held.push_back(head.sequence);
            hub_->announce(*slot_, std::move(held));
            if (hub_->published_sequence() == published) {
                return head;
            }
        }
    }

    // To `head`: the positions the writer freed before it leave the cache
    // first (one of them may hold a block of `head`). A store of branches'
    // heads come in any order: the log is taken up to the latest followed.
    void follow(const OLTPReaderHub::Head& head, bool restart = false)
    {
        if (head.sequence > followed_) {
            std::vector<OLTPReaderHub::Run> runs;
            hub_->for_each_freed(followed_, head.sequence, [&](const OLTPReaderHub::Run& r) { runs.push_back(r); });
            store_->discard_cached(runs);
        }
        if (restart) {
            store_->restart_at_consistency_point(head.superblock_pos, head.file_size);
        }
        else {
            store_->follow_consistency_point(head.superblock_pos, head.file_size);
        }
        if (head.sequence > followed_) {
            followed_ = head.sequence;
            slot_->followed.store(followed_, std::memory_order_seq_cst);
        }
    }

public:
    OLTPReadContextImpl(std::shared_ptr<OLTPReaderHub> hub, const SWMRParams& params):
        hub_(std::move(hub))
    {
        slot_ = hub_->add_slot(OLTPReaderHub::NONE);
        const auto head = announce();
        // The file's header may name a later consistency point (written, not
        // yet published) or one rolled back: the published one is followed.
        SWMRParams inspect = params;
        inspect.read_context();
        store_ = MakeShared<StoreT>(U8String(hub_->path()), inspect);
        store_->do_open_store();
        followed_ = store_->head_sequence_id();
        slot_->followed.store(std::min(followed_, head.sequence), std::memory_order_seq_cst);
        domain_bound_ = params.domain_cache_size();
        take_domain();
        // Not the published head (X-R10): the history starts at it.
        follow(head, followed_ != head.sequence);
    }

    ~OLTPReadContextImpl() noexcept override
    {
        try {
            if (store_) {
                store_->close();
            }
        }
        catch (...) {}
        store_.reset();
        slot_.reset();
    }

    void apply_cache_bounds() override
    {
        auto& cache = store_->block_cache();
        if (const auto g = hub_->bounds_generation(); g != bounds_generation_) {
            bounds_generation_ = g;
            if (const auto b = hub_->reader_bound()) {
                cache.set_bound(swmr_cache_bound(b));
                (void)cache.shrink();   // a context's blocks are never dirty
            }
        }
        const uint64_t misses = cache.stats().misses;
        if (misses != reads_reported_) {
            hub_->add_device_reads(misses - reads_reported_);
            reads_reported_ = misses;
        }
        slot_->resident.store(cache.resident_bytes(), std::memory_order_relaxed);
    }

    ReadOnlySnapshotPtr open() override
    {
        apply_cache_bounds();
        if (domain_bound_ && domain_key() != domain_key_) take_domain();
        const auto head = announce();
        follow(head);
        opened_ = OLTPPoint{head.sequence, head.superblock_pos, head.file_size};
        return store_->open();
    }

    ReadOnlySnapshotPtr open(U8StringView branch) override
    {
        apply_cache_bounds();
        if (domain_bound_ && domain_key() != domain_key_) take_domain();
        const auto head = announce(std::string_view(branch.data(), branch.size()));
        follow(head);
        opened_ = OLTPPoint{head.sequence, head.superblock_pos, head.file_size};
        return store_->open();
    }

    void release() override
    {
        hub_->announce(*slot_, store_->in_use_sequences());
    }

    ReadOnlySnapshotPtr open_at(const OLTPPoint& point) override
    {
        apply_cache_bounds();
        if (domain_bound_ && domain_key() != domain_key_) take_domain();
        // Announced with the snapshots in use (the caller's pin keeps it
        // until then); the freed log taken up to it if it is past the
        // followed head.
        auto held = store_->in_use_sequences();
        held.push_back(point.sequence);
        hub_->announce(*slot_, std::move(held));
        const OLTPReaderHub::Head head{point.sequence, point.superblock_pos, point.file_size};
        follow(head);
        opened_ = point;
        auto snp = store_->open();
        if (MMA_UNLIKELY(snp->sequence_id() != point.sequence)) {
            MEMORIA_MAKE_GENERIC_ERROR("The point at {} is sequence {}, not {}",
                                       point.superblock_pos, snp->sequence_id(), point.sequence).do_throw();
        }
        return snp;
    }

    OLTPPoint opened() const override {
        return opened_;
    }

    uint64_t sequence() const override {
        return followed_;
    }

    Optional<SWMRCacheStats> cache_stats() override {
        return store_->cache_stats();
    }
};

}

SharedPtr<IOLTPStore<ApiProfileT>> create_oltp_store(U8StringView path, const SWMRParams& params)
{
    SWMRParams queue_params = params;
    queue_params.reclamation(SWMRReclamation::QUEUE);

    auto ptr = MakeShared<StoreT>(path, queue_params, CreateFileStore{});
    ptr->init_store();

    return MakeShared<OLTPStoreImpl>(ptr);
}

SharedPtr<IOLTPStore<ApiProfileT>> open_oltp_store(U8StringView path, const SWMRParams& params)
{
    auto ptr = MakeShared<StoreT>(path, params);
    ptr->do_open_store();

    if (MMA_UNLIKELY(!ptr->is_queue_mode())) {
        ptr->close();
        MEMORIA_MAKE_GENERIC_ERROR(
            "{} is an SWMR store with block counters, not an OLTP store: open it with open_lite_swmr_store()",
            path
        ).do_throw();
    }

    return MakeShared<OLTPStoreImpl>(ptr);
}

SharedPtr<IOLTPReadContext<ApiProfileT>> open_oltp_read_context(std::shared_ptr<OLTPReaderHub> hub,
                                                                const SWMRParams& params)
{
    return MakeShared<OLTPReadContextImpl>(std::move(hub), params);
}

bool is_oltp_store(U8StringView path)
{
    if (!StoreT::is_my_file(path)) {
        return false;
    }

    // Either header slot: one may be torn.
    using SuperblockT = SWMRSuperblock<Profile>;
    std::ifstream in(U8String(path).to_std_string(), std::ios::binary);
    for (int slot = 0; slot < 2; slot++)
    {
        alignas(8) uint8_t buf[SuperblockT::SLOT_SIZE];
        if (!in.read(ptr_cast<char>(buf), sizeof(buf))) {
            return false;
        }
        const SuperblockT* sb = ptr_cast<const SuperblockT>(buf);
        if (sb->match_magick() && sb->match_profile_hash() && sb->match_version() &&
            SuperblockT::sealed(Span<const uint8_t>(buf, sizeof(buf))))
        {
            return sb->is_queue_reclamation();
        }
    }
    return false;
}

}
