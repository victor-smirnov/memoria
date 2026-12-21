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

#include <memoria/store/device/block_cache.hpp>
#include <memoria/fibers/fibers.hpp>

#include <algorithm>
#include <cstring>

namespace memoria::store {

using detail::CacheEntry;

namespace {

// Until the entry leaves `state`; the entry is pinned by the caller. A
// context that waits by reaping (the thread's main context over a ring)
// reaps until then; the others suspend on the entry.
void wait_out(IoQueue& queue, CacheEntry* e, uint8_t state)
{
    while (e->state == state) {
        if (queue.waiter_reaps()) {
            queue.wait_some();
        }
        else {
            e->waiters.wait(state == CacheEntry::LOADING ? "block load" : "block write-back");
        }
    }
}

}

// ---------------------------------------------------------------- CachePin

bool CachePin::dirty() const noexcept {
    auto s = entry_->state;
    return s == CacheEntry::DIRTY || s == CacheEntry::WRITING;
}

CachePin CachePin::clone() const noexcept {
    entry_->pins++;
    return CachePin(cache_, entry_);
}

void CachePin::reset() noexcept {
    if (entry_) {
        BlockCache::unpin(entry_);
        entry_ = nullptr;
        cache_ = nullptr;
    }
}

// ---------------------------------------------------------------- BlockCache

struct BlockCache::BackgroundWrite {
    IoRequest request;
    CacheEntry* entry;
    BlockCache* cache;
};

struct BlockCache::PrefetchRead {
    IoRequest request;
    CacheEntry* entry;
    BlockCache* cache;
};

BlockCache::BlockCache(BlockDevice& device, size_t bound, Validator validator, size_t max_block_size):
    queue_(device), validator_(std::move(validator)), max_block_size_(max_block_size)
{
    set_bound(bound);
}

BlockCache::BlockCache(IoDriver& driver, size_t bound, Validator validator, size_t max_block_size):
    queue_(driver), validator_(std::move(validator)), max_block_size_(max_block_size)
{
    set_bound(bound);
}

BlockCache::~BlockCache() noexcept {
    clear();
}

void BlockCache::set_dirty_thresholds(size_t background, size_t limit) noexcept
{
    dirty_background_ = background;
    dirty_limit_ = std::max(limit, background);
}

void BlockCache::list_dirty(CacheEntry* e) noexcept
{
    // A held block is listed when it is released (hold()).
    if (e->listed || e->held) {
        return;
    }
    e->listed = true;
    e->dirty_prev = dirty_tail_;
    e->dirty_next = nullptr;
    if (dirty_tail_) {
        dirty_tail_->dirty_next = e;
    }
    else {
        dirty_head_ = e;
    }
    dirty_tail_ = e;
    dirty_count_++;
    dirty_bytes_ += e->bytes.size();
}

void BlockCache::unlist_dirty(CacheEntry* e) noexcept
{
    if (!e->listed) {
        return;
    }
    e->listed = false;
    (e->dirty_prev ? e->dirty_prev->dirty_next : dirty_head_) = e->dirty_next;
    (e->dirty_next ? e->dirty_next->dirty_prev : dirty_tail_) = e->dirty_prev;
    e->dirty_prev = e->dirty_next = nullptr;
    dirty_count_--;
    dirty_bytes_ -= e->bytes.size();
}

void BlockCache::set_dirty(CacheEntry* e) noexcept
{
    e->sealed = false;
    if (e->state == CacheEntry::WRITING) {
        e->redirtied = true;
        e->discarded = false;
    }
    else {
        e->state = CacheEntry::DIRTY;
    }
    list_dirty(e);
}

void BlockCache::end_write(CacheEntry* e, bool written) noexcept
{
    if (e->redirtied) {
        e->redirtied = false;
        e->state = CacheEntry::DIRTY;
        list_dirty(e);   // a hold() meanwhile took it off; a held one stays off
    }
    else if (e->discarded) {
        e->discarded = false;
        e->state = CacheEntry::CLEAN;
    }
    else if (written) {
        e->state = CacheEntry::CLEAN;
        unlist_dirty(e);
    }
    else {
        // Failed: dirty, and listed (a hold() and its release meanwhile took
        // it off: flush() would miss it, BC11).
        e->state = CacheEntry::DIRTY;
        list_dirty(e);
    }
    e->pins--;
    e->waiters.notify_all();
    if (--writing_ == 0) {
        writes_done_.notify_all();
    }
}

void BlockCache::wait_writes()
{
    while (writing_ > 0) {
        if (queue_.waiter_reaps()) {
            queue_.wait_some();
        }
        else {
            writes_done_.wait("write-backs before a discard");
        }
    }
}

void BlockCache::insert(CacheEntry* entry) noexcept
{
    map_.emplace(entry->pos, entry);
    entry->ring_index = ring_.size();
    ring_.push_back(entry);
    resident_ += entry->bytes.size();
}

void BlockCache::erase(CacheEntry* entry) noexcept
{
    unlist_dirty(entry);
    map_.erase(entry->pos);
    CacheEntry* last = ring_.back();
    ring_[entry->ring_index] = last;
    last->ring_index = entry->ring_index;
    ring_.pop_back();
    if (hand_ >= ring_.size()) {
        hand_ = 0;
    }
    resident_ -= entry->bytes.size();
}

void BlockCache::unpin(CacheEntry* entry) noexcept
{
    // An entry erased while pinned is deleted by its last unpin.
    if (--entry->pins == CacheEntry::ERASED) {
        delete entry;
    }
}

Expected<CachePin> BlockCache::get(uint64_t pos, size_t size, const Validator& validator)
{
    Use use(*this);
    while (true) {
        auto it = map_.find(pos);
        if (it != map_.end()) {
            CacheEntry* e = it->second;
            if (e->bytes.size() != size) {
                if (e->prefetched) {
                    // BC7: readahead's guess (a damaged ID's level), never
                    // got yet: not data. Dropped, and the block is read as
                    // asked (the hit path is unchanged: only a mismatch
                    // comes here).
                    e->pins++;
                    wait_out(queue_, e, CacheEntry::LOADING);
                    auto again = map_.find(pos);
                    if (e->prefetched && again != map_.end() && again->second == e) {
                        erase(e);
                        e->pins += CacheEntry::ERASED;
                        e->state = CacheEntry::FAILED;
                    }
                    unpin(e);
                    continue;
                }
                // A position read as a block of another size: of a damaged
                // store (a reference into the middle of a node, a wrong
                // level), or an inspection's guess. Data, not a broken
                // invariant of the cache.
                return make_error(ErrorCode::CORRUPT_DATA,
                    "block cache: the block at {} is resident with {} bytes, asked for {}",
                    pos, e->bytes.size(), size);
            }
            e->pins++;
            e->referenced = true;
            const bool waited = e->state == CacheEntry::LOADING;
            wait_out(queue_, e, CacheEntry::LOADING);
            if (e->state == CacheEntry::FAILED) {
                unpin(e);
                continue;   // the loader failed: load again (and fail with the cause)
            }
            if (waited) {
                // BC10: replaced while it waited (a create() over a
                // prefetched block): the map's entry is the block now; this
                // one is not the cache's to use or erase. Only after a wait:
                // the hit path does no second lookup.
                auto again = map_.find(pos);
                if (again == map_.end() || again->second != e) {
                    unpin(e);
                    continue;
                }
            }
            if (e->prefetched) {
                // Loaded by prefetch(): validated now, as a load is (C7).
                Expected<void> valid;
                if (validator_ && !e->from_domain) {
                    valid = validator_(pos, e->bytes.span());
                }
                if (valid && validator) {
                    valid = validator(pos, e->bytes.span());
                }
                if (!valid) {
                    erase(e);
                    e->pins += CacheEntry::ERASED;
                    e->state = CacheEntry::FAILED;
                    unpin(e);
                    return std::unexpected(std::move(valid.error()));
                }
                e->prefetched = false;
                prefetch_hits_++;
                if (domain_ && !e->from_domain) domain_->put(pos, e->bytes.span());
            }
            hits_++;
            return CachePin(this, e);
        }

        auto* e = new CacheEntry(pos, size);
        e->pins = 1;
        insert(e);

        // The domain's copy, else the device's. May suspend: other fibers
        // find the entry LOADING and wait on it.
        const bool from_domain = domain_ && domain_->get(pos, e->bytes.span());
        auto loaded = from_domain ? Expected<void>{} : queue_.read(pos, e->bytes.span(), IoClass::SYNC_READ);
        if (loaded && validator_ && !from_domain) {
            loaded = validator_(pos, e->bytes.span());
        }
        if (loaded && validator) {
            loaded = validator(pos, e->bytes.span());
        }
        if (!loaded) {
            erase(e);
            e->pins += CacheEntry::ERASED;
            e->state = CacheEntry::FAILED;
            e->waiters.notify_all();
            unpin(e);
            return std::unexpected(std::move(loaded.error()));
        }
        e->state = CacheEntry::CLEAN;
        e->waiters.notify_all();
        if (from_domain) {
            domain_hits_++;
        }
        else {
            misses_++;
            if (domain_) domain_->put(pos, e->bytes.span());
        }

        CachePin pin(this, e);
        LOGOS_TRY_VOID(after_grow());
        return std::move(pin);
    }
}

CacheEntry* BlockCache::remove(CacheEntry* entry) noexcept
{
    erase(entry);
    if (entry->pins == 0) {
        return entry;
    }
    // Detached: its holders keep the bytes; never written back.
    entry->state = CacheEntry::CLEAN;
    entry->redirtied = entry->discarded = false;
    entry->pins += CacheEntry::ERASED;
    return nullptr;
}

bool BlockCache::remove_overlapping(uint64_t pos, uint64_t from, uint64_t to) noexcept
{
    bool waited = false;
    while (true) {
        auto it = map_.find(pos);
        if (it == map_.end()) {
            return waited;
        }
        CacheEntry* e = it->second;
        if (pos + e->bytes.size() <= from || pos >= to) {
            return waited;
        }
        auto state = e->state;
        if (state == CacheEntry::WRITING || state == CacheEntry::LOADING) {
            // A write-back (or a load) is in flight: wait it out, pinned so
            // that the entry stays, so that its write does not land after the
            // new block's.
            e->pins++;
            wait_out(queue_, e, state);
            unpin(e);
            waited = true;
            continue;
        }
        delete remove(e);
        return waited;
    }
}

Expected<CachePin> BlockCache::create(uint64_t pos, size_t size, bool zero)
{
    Use use(*this);
    if (size < DEVICE_ALIGNMENT || size > max_block_size_ || (size & (size - 1)) || pos % size) {
        panic("block cache: a block of {} bytes at {}: the size must be a power of two in [{}, {}], "
              "the position a multiple of it", size, pos, DEVICE_ALIGNMENT, max_block_size_);
    }

    // The resident blocks it overlaps: the ones that start inside it, and the
    // larger ones that contain it (each at its own size's multiple).
    // A wait (a write or a load in flight) lets other fibers insert at
    // positions scanned before it: the scan is made again (BC10: an insert
    // over a resident position left the map and the ring disagreeing).
    for (bool waited = true; waited;) {
        waited = false;
        for (uint64_t p = pos; p < pos + size; p += DEVICE_ALIGNMENT) {
            waited |= remove_overlapping(p, pos, pos + size);
        }
        for (uint64_t s = size * 2; s <= max_block_size_; s *= 2) {
            uint64_t start = pos / s * s;
            if (start < pos) {
                waited |= remove_overlapping(start, pos, pos + size);
            }
        }
    }

    auto* e = new CacheEntry(pos, size);
    if (zero) {
        std::memset(e->bytes.data(), 0, size);
    }
    e->pins = 1;
    e->state = CacheEntry::DIRTY;
    insert(e);
    list_dirty(e);
    creates_++;

    CachePin pin(this, e);
    LOGOS_TRY_VOID(after_grow());
    LOGOS_TRY_VOID(throttle());
    return std::move(pin);
}

Expected<void> BlockCache::read_through(uint64_t pos, std::span<uint8_t> out)
{
    Use use(*this);
    const uint64_t end = pos + out.size();
    // Every resident block that overlaps: starting at a multiple of
    // DEVICE_ALIGNMENT from the largest block's reach before pos.
    const uint64_t from = pos >= max_block_size_ ? (pos - max_block_size_ + DEVICE_ALIGNMENT) / DEVICE_ALIGNMENT * DEVICE_ALIGNMENT : 0;

    // Pinned across the read, which may suspend: an eviction meanwhile would
    // write a dirty one back and drop it, and the device's bytes the read
    // got may be older than that write.
    std::vector<CacheEntry*> pinned;
    for (uint64_t p = from; p < end; p += DEVICE_ALIGNMENT) {
        auto it = map_.find(p);
        if (it != map_.end() && p + it->second->bytes.size() > pos) {
            it->second->pins++;
            pinned.push_back(it->second);
        }
    }

    auto read = queue_.read(pos, out, IoClass::SYNC_READ);
    if (read) {
        for (uint64_t p = from; p < end; p += DEVICE_ALIGNMENT) {
            auto it = map_.find(p);
            if (it == map_.end()) {
                continue;
            }
            CacheEntry* e = it->second;
            if (e->state == CacheEntry::LOADING || e->state == CacheEntry::FAILED) {
                continue;   // the device's bytes are the block's
            }
            uint64_t a = std::max(p, pos), b = std::min(p + e->bytes.size(), end);
            if (a < b) {
                std::memcpy(out.data() + (a - pos), e->bytes.data() + (a - p), b - a);
            }
        }
    }
    for (CacheEntry* e: pinned) {
        unpin(e);
    }
    return read;
}

void BlockCache::mark_dirty(const CachePin& pin) noexcept
{
    CacheEntry* e = pin.entry_;
    if (e->pins >= CacheEntry::ERASED) {
        return;     // detached: never written
    }
    set_dirty(e);
    start_background();
}

void BlockCache::discard(uint64_t pos) noexcept
{
    auto it = map_.find(pos);
    if (it == map_.end()) {
        return;
    }
    CacheEntry* e = it->second;
    if (e->state == CacheEntry::LOADING || e->state == CacheEntry::FAILED) {
        return;
    }
    if (e->state == CacheEntry::WRITING) {
        // The write in flight ends it clean, and an eviction drops it.
        e->discarded = true;
        e->redirtied = false;
        unlist_dirty(e);
        return;
    }
    delete remove(e);
}

void BlockCache::hold(uint64_t pos, bool held) noexcept
{
    auto it = map_.find(pos);
    if (it != map_.end()) {
        CacheEntry* e = it->second;
        e->held = held;
        // Held, off the dirty list (C6, BC14): it is never written while
        // held, so it is not what the controller and dirty_limit count (a
        // thousand of them at the list's head kept the controller from the
        // rest). Released dirty (a rollback), it is listed again.
        if (held) {
            unlist_dirty(e);
        }
        else if (e->state == CacheEntry::DIRTY) {
            list_dirty(e);
        }
    }
}

Expected<void> BlockCache::flush()
{
    Use use(*this);
    collect_background();
    std::vector<CacheEntry*> dirty;
    dirty.reserve(dirty_count_);
    for (CacheEntry* e = dirty_head_; e; e = e->dirty_next) {
        e->pins++;
        dirty.push_back(e);
    }

    // Pinned, a block is not chosen by an eviction or the controller again: a
    // write in flight is waited out, and the dirty ones go in one plug (Q5,
    // step 1), WRITING until it ends.
    struct Item {
        IoRequest request;
        CacheEntry* entry;
        Expected<void> status;
    };
    std::vector<Item> items;
    items.reserve(dirty.size());
    for (CacheEntry* e: dirty) {
        wait_out(queue_, e, CacheEntry::WRITING);
        if (e->state == CacheEntry::DIRTY && e->listed && !e->held) {
            e->state = CacheEntry::WRITING;
            writing_++;
            e->pins++;
            seal_for_write(e);
            items.push_back(Item{
                .request = IoRequest{.op = IoOp::WRITE, .cls = IoClass::CHECKPOINT, .pos = e->pos, .buffer = e->bytes.span()},
                .entry = e,
                .status = {},
            });
        }
    }

    {
        IoQueue::Plug plug(queue_);
        for (Item& item: items) {
            item.request.context = &item;
            item.request.done = [](IoRequest& r, Expected<void>&& status) noexcept {
                static_cast<Item*>(r.context)->status = std::move(status);
            };
            plug.add(item.request);
        }
        plug.submit();
    }

    Expected<void> result;
    for (Item& item: items) {
        const bool written = static_cast<bool>(item.status);
        end_write(item.entry, written);
        if (written) {
            flushed_++;
        }
        else if (result) {
            result = std::move(item.status);
        }
    }
    for (CacheEntry* e: dirty) {
        unpin(e);
    }
    return result;
}

bool BlockCache::evict_one(std::vector<CacheEntry*>& writes)
{
    const size_t n = ring_.size();
    for (size_t step = 0; step < 2 * n && !ring_.empty(); step++) {
        if (hand_ >= ring_.size()) {
            hand_ = 0;
        }
        CacheEntry* e = ring_[hand_];
        hand_++;
        if (e->pins > 0 || (e->state != CacheEntry::CLEAN && e->state != CacheEntry::DIRTY)) {
            continue;
        }
        // BC14: a held block (a prepared commit freed it) stays dirty and
        // unwritten until the commit discards it or a rollback releases it
        // (a write to its freed position was harmless, BC12, and wasted).
        if (e->held && e->state == CacheEntry::DIRTY) {
            continue;
        }
        if (std::exchange(e->referenced, false)) {
            continue;
        }

        if (e->state == CacheEntry::CLEAN) {
            erase(e);
            delete e;
            evictions_++;
            return true;
        }

        // Dirty: written to its own position first (A4), pinned by the eviction.
        e->state = CacheEntry::WRITING;
        writing_++;
        e->pins++;
        writes.push_back(e);
        return true;
    }
    return false;
}

Expected<void> BlockCache::write_back(std::vector<CacheEntry*>& writes)
{
    if (writes.empty()) {
        return {};
    }

    struct Item {
        IoRequest request;
        Expected<void> status;
    };
    std::vector<Item> items(writes.size());
    {
        IoQueue::Plug plug(queue_);
        for (size_t c = 0; c < writes.size(); c++) {
            CacheEntry* e = writes[c];
            seal_for_write(e);
            items[c].request = IoRequest{
                .op = IoOp::WRITE, .cls = IoClass::WRITEBACK, .pos = e->pos, .buffer = e->bytes.span(),
                .done = [](IoRequest& r, Expected<void>&& status) noexcept {
                    static_cast<Item*>(r.context)->status = std::move(status);
                },
                .context = &items[c],
            };
            plug.add(items[c].request);
        }
        plug.submit();
    }

    write_back_batches_++;
    Expected<void> result;
    for (size_t c = 0; c < writes.size(); c++) {
        CacheEntry* e = writes[c];
        const bool written = static_cast<bool>(items[c].status);
        // Waiters on WRITING hold pins: a dropped entry has none.
        end_write(e, written);
        if (!written) {
            if (result) {
                result = std::move(items[c].status);
            }
            continue;
        }
        write_backs_++;
        if (e->pins == 0 && e->state == CacheEntry::CLEAN) {
            erase(e);
            delete e;
            evictions_++;
        }
    }
    writes.clear();
    return result;
}

void BlockCache::start_background() noexcept
{
    if (!dirty_background_) {
        return;     // off: one test on every mark_dirty()
    }
    collect_background();
    const size_t unwritten = dirty_bytes_ > bg_bytes_ ? dirty_bytes_ - bg_bytes_ : 0;
    if (unwritten <= dirty_background_) {
        return;
    }
    size_t need = unwritten - dirty_background_;

    // The oldest dirty unpinned blocks. A block whose write starts goes to
    // the list's tail, so that the next scan does not walk it again; pinned
    // ones (the writer's own) are skipped, a bounded number of them.
    std::vector<BackgroundWrite*> writes;
    size_t looked = 0;
    for (CacheEntry* e = dirty_head_; e && need > 0 && writes.size() < WRITE_BACK_BATCH &&
                                      looked < 4 * WRITE_BACK_BATCH; looked++) {
        CacheEntry* next = e->dirty_next;
        if (e->state == CacheEntry::DIRTY && e->pins == 0 && !e->held) {   // BC14
            seal_for_write(e);
            auto* w = new BackgroundWrite{
                .request = IoRequest{.op = IoOp::WRITE, .cls = IoClass::WRITEBACK, .pos = e->pos, .buffer = e->bytes.span()},
                .entry = e,
                .cache = this,
            };
            w->request.context = w;
            w->request.done = [](IoRequest& r, Expected<void>&& status) noexcept {
                auto* bw = static_cast<BackgroundWrite*>(r.context);
                bw->cache->background_done(bw, std::move(status));
            };
            e->state = CacheEntry::WRITING;
            writing_++;
            e->pins++;
            const size_t size = e->bytes.size();
            bg_bytes_ += size;
            bg_in_flight_++;
            need -= std::min(need, size);
            if (next) {
                unlist_dirty(e);
                list_dirty(e);
            }
            writes.push_back(w);
        }
        e = next;
    }
    if (writes.empty()) {
        return;
    }
    IoQueue::Plug plug(queue_);
    for (BackgroundWrite* w: writes) {
        plug.add(w->request);
    }
    plug.start();
}

void BlockCache::background_done(BackgroundWrite* w, Expected<void>&& status) noexcept
{
    CacheEntry* e = w->entry;
    bg_bytes_ -= e->bytes.size();
    bg_in_flight_--;
    const bool written = static_cast<bool>(status);
    end_write(e, written);
    if (written) {
        background_++;
    }
    // The request is the queue's until finish() returns: deleted later.
    bg_done_.push_back(w);
}

void BlockCache::collect_background() noexcept
{
    if (bg_done_.empty() && pf_done_.empty()) {
        return;
    }
    for (BackgroundWrite* w: bg_done_) {
        delete w;
    }
    bg_done_.clear();
    for (PrefetchRead* r: pf_done_) {
        delete r;
    }
    pf_done_.clear();
}

void BlockCache::wait_background()
{
    while (bg_in_flight_ || pf_in_flight_) {
        queue_.wait_some();
    }
    collect_background();
}

bool BlockCache::overlaps_resident(uint64_t pos, size_t size) const noexcept
{
    // The blocks that start inside, and the larger ones that contain pos
    // (a block starts at a multiple of its size).
    for (uint64_t p = pos; p < pos + size; p += DEVICE_ALIGNMENT) {
        if (map_.contains(p)) {
            return true;
        }
    }
    for (uint64_t s = DEVICE_ALIGNMENT; s <= max_block_size_; s *= 2) {
        uint64_t start = pos / s * s;
        if (start < pos) {
            auto it = map_.find(start);
            if (it != map_.end() && start + it->second->bytes.size() > pos) {
                return true;
            }
        }
    }
    return false;
}

bool BlockCache::prefetch(uint64_t pos, size_t size) noexcept
{
    collect_background();
    // Twice the window (4 x 16 blocks): under it, readahead evicted what
    // it read before the scan came (a third used at 64 blocks).
    if (bound_ < 128 * size || pos % size || overlaps_resident(pos, size)) {
        return false;
    }
    // LOADING and pinned by the prefetch: a get() waits for it, an eviction
    // passes it. The bound is kept by the next get() or create().
    auto* e = new CacheEntry(pos, size);
    e->pins = 1;
    e->prefetched = true;
    if (domain_ && domain_->get(pos, e->bytes.span())) {
        // The domain's copy: resident at once, validated by the first get().
        e->pins = 0;
        e->state = CacheEntry::CLEAN;
        e->from_domain = true;
        insert(e);
        prefetches_++;
        return true;
    }
    insert(e);

    auto* r = new PrefetchRead{
        .request = IoRequest{.op = IoOp::READ, .cls = IoClass::READAHEAD, .pos = pos, .buffer = e->bytes.span()},
        .entry = e,
        .cache = this,
    };
    r->request.context = r;
    r->request.done = [](IoRequest& q, Expected<void>&& status) noexcept {
        auto* pr = static_cast<PrefetchRead*>(q.context);
        pr->cache->prefetch_done(pr, std::move(status));
    };
    pf_in_flight_++;
    prefetches_++;
    // The batch's plug is its fiber's: another fiber's prefetch waited for
    // a plug of a suspended fiber (two walks each waiting on the other).
    if (pf_plug_ && pf_owner_ == fibers::this_fiber::get_id()) {
        pf_plug_->add(r->request);
    }
    else {
        queue_.submit(r->request);
    }
    return true;
}

BlockCache::PrefetchBatch::PrefetchBatch(BlockCache& cache) noexcept:
    cache_(cache), plug_(cache.queue_), outer_(cache.pf_plug_ == nullptr)
{
    if (outer_) {
        cache_.pf_plug_ = &plug_;
        cache_.pf_owner_ = fibers::this_fiber::get_id();
    }
}

BlockCache::PrefetchBatch::~PrefetchBatch() noexcept
{
    if (outer_) {
        cache_.pf_plug_ = nullptr;
        plug_.start();
    }
}

void BlockCache::prefetch_done(PrefetchRead* r, Expected<void>&& status) noexcept
{
    CacheEntry* e = r->entry;
    pf_in_flight_--;
    if (status) {
        e->state = CacheEntry::CLEAN;
        // Read ahead to be used: a second chance in the CLOCK sweep (as
        // unused, the first it evicted: under a small bound most were
        // evicted before the scan came).
        e->referenced = true;
    }
    else {
        // Failed, or refused under depth (a hint): nothing stays (C7).
        erase(e);
        e->pins += CacheEntry::ERASED;
        e->state = CacheEntry::FAILED;
    }
    e->waiters.notify_all();
    unpin(e);
    // The request is the queue's until finish() returns: deleted later.
    pf_done_.push_back(r);
}

Expected<void> BlockCache::throttle()
{
    start_background();
    if (!dirty_limit_ || dirty_bytes_ <= dirty_limit_) {
        return {};
    }
    throttled_++;
    // Rounds of the controller's writes until under the limit, or no round
    // makes progress (the rest is pinned, or failing: flush() reports it).
    while (dirty_bytes_ > dirty_limit_) {
        const size_t before = dirty_bytes_;
        start_background();
        if (!bg_in_flight_) {
            break;
        }
        wait_background();
        if (dirty_bytes_ >= before) {
            break;
        }
    }
    return {};
}

Expected<void> BlockCache::after_grow()
{
    if (resident_ <= bound_) {
        return {};
    }
    return shrink();
}

Expected<void> BlockCache::shrink()
{
    Use use(*this);
    // Dirty victims are collected and written in plugs of WRITE_BACK_BATCH;
    // they stay resident (WRITING) until then, so they are counted as freed.
    // Past the bound, down to a low mark: a cache at its bound would
    // otherwise evict a block per block created, and a dirty victim would be
    // a 4 KiB write waited for alone (docs/io-stack-design.md, W3).
    const size_t slack = std::min(bound_ / 32, WRITE_BACK_BATCH * 4096);
    const size_t low = resident_ > bound_ ? bound_ - slack : bound_;
    std::vector<CacheEntry*> writes;
    size_t pending = 0;
    while (resident_ > low + pending) {
        const size_t before = writes.size();
        if (!evict_one(writes)) {
            break;
        }
        if (writes.size() > before) {
            pending += writes.back()->bytes.size();
        }
        if (writes.size() >= WRITE_BACK_BATCH) {
            auto written = write_back(writes);
            pending = 0;
            if (!written) {
                return written;
            }
        }
    }
    return write_back(writes);
}

void BlockCache::clear() noexcept
{
    // Other fibers' calls end first (their I/O completes, they resume); the
    // controller's writes too. Again after that wait: a call that came in
    // meanwhile (its entry removed under its load) ends first as well.
    do {
        while (users_) {
            if (queue_.in_flight()) {
                queue_.wait_some();
            }
            else {
                fibers::this_fiber::yield();
            }
        }
        wait_background();
    } while (users_);
    while (!ring_.empty()) {
        delete remove(ring_.back());
    }
    hand_ = 0;
}


bool BlockCache::resident(uint64_t pos) const
{
    return map_.contains(pos);
}

BlockCacheStats BlockCache::stats() const noexcept
{
    return BlockCacheStats{
        .hits = hits_,
        .misses = misses_,
        .creates = creates_,
        .evictions = evictions_,
        .write_backs = write_backs_,
        .write_back_batches = write_back_batches_,
        .flushed = flushed_,
        .background = background_,
        .throttled = throttled_,
        .prefetches = prefetches_,
        .prefetch_hits = prefetch_hits_,
        .sealed = sealed_,
        .domain_hits = domain_hits_,
    };
}

void BlockCache::seal_for_write(CacheEntry* e) noexcept
{
    if (e->seal_kind && sealer_ && !e->sealed) {
        sealer_(e->seal_kind, e->bytes.span());
        sealed_++;
    }
}

}
