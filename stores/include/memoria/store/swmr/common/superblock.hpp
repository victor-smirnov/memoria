
// Copyright 2020-2025 Victor Smirnov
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

#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/profiles/common/common.hpp>

#include <cstddef>
#include <cstring>
#include <span>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/tools/block_hash.hpp>
#include <memoria/core/tools/bitmap.hpp>
#include <memoria/core/tools/arena_buffer.hpp>
#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/strings/format.hpp>
#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/api/store/swmr_store_api.hpp>

#include <memoria/core/tools/span.hpp>
#include <memoria/core/tools/writ_bridge.hpp>

#include <logos/writ/document.hpp>
#include <logos/writ/clone.hpp>

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>


namespace memoria {

// Key of the branch name in a snapshot superblock's metadata tiny map.
constexpr uint8_t SWMR_METADATA_BRANCH_NAME = 1;

template <typename BlockID> class CounterCodec;

enum class SWMRStoreStatus {
    UNCLEAN, CLEAN
};


template <typename Profile>
class SWMRSuperblock {
public:
    static constexpr uint64_t PROFILE_HASH = TypeHash<Profile>::Value;
    // 2 (2026-12-06): the check word, docs/swmr-aio-design.md A5.
    // 3 (2026-12-06): two block counter areas, one per header slot (A10).
    // 4 (2026-12-07): the reclamation mode and the eviction queue's chain
    // (docs/oltp-store-design.md, P10).
    // 5 (2026-12-07): file_size is the store's size, which grows; the retired
    // counters run (docs/swmr-file-growth-design.md, G1, G4).
    // 6 (2026-12-07): Cow's block IDs from a counter, block_id_base and
    // next_block_id (docs/cow-block-ids.md, B4).
    // 7 (2026-12-09): blocks sealed (XXH3-128 in a node's header, in a chain
    // block's last 16 bytes; superblock copies by their check word), the
    // check word XXH3 (docs/merkle-design.md, stage 1).
    // 8 (2026-12-09): the system roots' hashes; a branch node's child
    // references and the directory's values carry hashes (docs/merkle-design.md,
    // stage 2).
    // 9 (2026-12-10): a counters or eviction queue block names its
    // consistency point (review M-R12: a lost write left a sealed block of
    // an older one in the area, read as the current one).
    // 10 (2026-12-13): two retired counters runs (docs/swmr-file-growth-design.md,
    // G4: one retired before the last consistency point, one since; with one
    // slot a growth after a consistency point was refused: OUT_OF_SPACE).
    // 11 (2026-12-16): the two-phase prepare's mark; an OLTP store keeps its
    // previous consistency point (docs/msqld-cluster-design.md, CL2): every
    // file of this format protects CP2, so it opens.
    // Older files are refused (no migration).
    static constexpr uint64_t VERSION = 11;

    // A counters run a growth replaced (G4): allocated until the prepare()
    // of consistency point `cp` frees it. Zero blocks: none.
    struct RetiredRun {
        uint64_t pos;
        uint64_t blocks;
        uint64_t cp;
    };
    static constexpr size_t RETIRED_RUNS = 2;

    // b18ba23f-fb6d-4c70-a2c5-f759a3c38b5a
    static constexpr UUID MAGICK1 = UUID(8091963556349774769ull, 6524523591532791202ull);

    // 67ca2314-39fe-4264-ae0d-28fcc7e78ef6
    static constexpr UUID MAGICK2 = UUID(7224616273360177767ull, 17766392426138176942ull);

    using BlockID    = ProfileBlockID<Profile>;
    using SnapshotID   = ApiProfileSnapshotID<ApiProfile<Profile>>;
    using SequenceID = uint64_t;
    using CtrSizeT   = ProfileCtrSizeT<Profile>;

    using AllocationMetadataT = AllocationMetadata<ApiProfile<Profile>>;

    static constexpr size_t METADATA_SIZE = 1536;
    static constexpr int32_t ALLOCATION_MAP_LEVELS = ICtrApi<AllocationMap, ApiProfile<Profile>>::LEVELS;

private:

    UUID magick1_;
    UUID magick2_;
    uint64_t profile_hash_;
    uint64_t version_;
    // A header slot's check word: the low half of XXH3-128 of its 4096 bytes
    // with this field zero (seal()). A torn slot fails it, and the other slot
    // stands.
    uint64_t check_word_;

    // 336 bytes: with the check word, the retired counters runs, the block
    // ID counter, the roots' hashes and the prepared mark (CL2) the
    // superblock stays within its 4 KiB (the description is under 300
    // characters).
    char magic_buffer_[336];
    SequenceID sequence_id_;
    SequenceID consistency_point_sequence_id_;
    SnapshotID snapshot_id_;
    // The store's size as this snapshot sees it: the positions its allocation
    // map covers. The file may be larger (docs/swmr-file-growth-design.md, G1).
    uint64_t file_size_;
    uint64_t superblock_file_pos_;
    uint64_t superblock_size_;
    uint64_t global_block_counters_file_pos_;
    uint64_t global_block_counters_size_;
    uint64_t global_block_counters_blocks_;

    BlockID history_root_id_;
    BlockID directory_root_id_;
    BlockID allocator_root_id_;
    BlockID blockmap_root_id_;

    // The roots' seals (docs/merkle-design.md 2.3), zero for a root the
    // running snapshot set (R1) until its commit.
    Hash128 history_root_hash_;
    Hash128 directory_root_hash_;
    Hash128 allocator_root_hash_;
    Hash128 blockmap_root_hash_;

    SWMRStoreStatus store_status_;

    SWMRReclamation reclamation_;
    // QUEUE: the eviction queue's entries a consistency point left
    // unreleased, in the counters area of its header slot (the position of
    // the first block, the number of entries).
    uint64_t evc_queue_file_pos_;
    uint64_t evc_queue_size_;

    // The counters runs growths replaced (docs/swmr-file-growth-design.md, G4).
    RetiredRun retired_[RETIRED_RUNS];

    // CL2 (docs/msqld-cluster-design.md): a two-phase prepare's transaction
    // (null: none). A head with it is in doubt after an open until resolved.
    UUID prepared_mark_;

    // Cow (docs/cow-block-ids.md, B1): a block's ID is the base with atom 0
    // replaced by the counter. Store-wide: a snapshot takes them from the head.
    UID256 block_id_base_;
    uint64_t next_block_id_;

    AllocationPoolData<216> allocation_pool_data_;

    uint8_t metadata_[METADATA_SIZE];

public:
    SWMRSuperblock()  = default;

    static constexpr size_t alc_pool_data_capacity() {
        return decltype(allocation_pool_data_)::capacity();
    }

    // Cow's next block ID (docs/cow-block-ids.md, B1).
    UID256 make_block_id() noexcept
    {
        UID256 id = block_id_base_;
        id.set_atom(0, next_block_id_++);
        id.set_type(UID256::Type::TYPE1);
        return id;
    }
    const UID256& block_id_base() const noexcept { return block_id_base_; }
    uint64_t next_block_id() const noexcept { return next_block_id_; }

    BlockID& history_root_id()    {return history_root_id_;}
    BlockID& directory_root_id()  {return directory_root_id_;}
    BlockID& allocator_root_id()  {return allocator_root_id_;}
    BlockID& blockmap_root_id()   {return blockmap_root_id_;}

    const BlockID& history_root_id() const    {return history_root_id_;}
    const BlockID& directory_root_id() const  {return directory_root_id_;}
    const BlockID& allocator_root_id() const  {return allocator_root_id_;}
    const BlockID& blockmap_root_id() const  {return blockmap_root_id_;}

    Hash128& history_root_hash()    {return history_root_hash_;}
    Hash128& directory_root_hash()  {return directory_root_hash_;}
    Hash128& allocator_root_hash()  {return allocator_root_hash_;}
    Hash128& blockmap_root_hash()   {return blockmap_root_hash_;}

    const Hash128& history_root_hash() const    {return history_root_hash_;}
    const Hash128& directory_root_hash() const  {return directory_root_hash_;}
    const Hash128& allocator_root_hash() const  {return allocator_root_hash_;}
    const Hash128& blockmap_root_hash() const   {return blockmap_root_hash_;}

    auto& allocation_pool_data() {
        return allocation_pool_data_;
    }

    const auto& allocation_pool_data() const {
        return allocation_pool_data_;
    }

    Span<uint8_t> metadata()  {
        return Span<uint8_t>(metadata_, METADATA_SIZE);
    }

    Span<const uint8_t> metadata() const  {
        return Span<const uint8_t>(metadata_, METADATA_SIZE);
    }

    const char* magic_buffer() const  {return magic_buffer_;}
    static constexpr size_t magic_buffer_size()  {return sizeof(magic_buffer_);}
    char* magic_buffer()  {return magic_buffer_;}

    const UUID& magick1() const  {
        return magick1_;
    }

    const UUID& magick2() const  {
        return magick2_;
    }

    uint64_t profile_hash() const  {
        return profile_hash_;
    }

    uint64_t version() const  {
        return version_;
    }

    const SequenceID& sequence_id() const  {return sequence_id_;}
    SequenceID& sequence_id()  {return sequence_id_;}

    SequenceID consistency_point_sequence_id() const  {
        return consistency_point_sequence_id_;
    }

    void inc_consistency_point_sequence_id()  {
        consistency_point_sequence_id_++;
    }

    // CC1 (docs/msqld-concurrency-design.md): a writer's superblock follows
    // a consistency point made after its begin (flush_head()).
    void set_consistency_point_sequence_id(SequenceID id)  {
        consistency_point_sequence_id_ = id;
    }

    void mark_for_rollback()
    {
        consistency_point_sequence_id_ -= 2;
        snapshot_id_ = SnapshotID{};
    }

    const SnapshotID& snapshot_id() const  {return snapshot_id_;}
    void set_snapshot_id(const SnapshotID& id)  {snapshot_id_ = id;}

    uint64_t file_size() const  {return file_size_;}
    void set_file_size(uint64_t size)  {file_size_ = size;}

    uint64_t superblock_size() const  {return superblock_size_;}
    void set_superblock_size(uint64_t size)  {superblock_size_ = size;}

    uint64_t superblock_file_pos() const  {return superblock_file_pos_;}
    void set_superblock_file_pos(uint64_t pos)  {superblock_file_pos_ = pos;}

    uint64_t global_block_counters_file_pos() const  {return global_block_counters_file_pos_;}
    void set_global_block_counters_file_pos(uint64_t pos)  {global_block_counters_file_pos_ = pos;}

    uint64_t global_block_counters_size() const  {return global_block_counters_size_;}
    void set_global_block_counters_size(uint64_t size)  {global_block_counters_size_ = size;}

    uint64_t global_block_counters_blocks() const  {return global_block_counters_blocks_;}
    void set_global_block_counters_blocks(uint64_t blocks)  {global_block_counters_blocks_ = blocks;}


    SWMRReclamation reclamation() const  {return reclamation_;}
    void set_reclamation(SWMRReclamation value)  {reclamation_ = value;}
    bool is_queue_reclamation() const  {return reclamation_ == SWMRReclamation::QUEUE;}

    const RetiredRun& retired_run(size_t i) const  {return retired_[i];}
    bool has_retired_counters() const  {
        for (const auto& r: retired_) {
            if (r.blocks > 0) return true;
        }
        return false;
    }
    void set_retired_run(size_t i, uint64_t pos, uint64_t blocks, uint64_t cp)  {
        retired_[i] = RetiredRun{pos, blocks, cp};
    }

    const UUID& prepared_mark() const  {return prepared_mark_;}
    void set_prepared_mark(const UUID& mark)  {prepared_mark_ = mark;}

    uint64_t evc_queue_file_pos() const  {return evc_queue_file_pos_;}
    uint64_t evc_queue_size() const  {return evc_queue_size_;}
    void set_evc_queue(uint64_t file_pos, uint64_t size)  {
        evc_queue_file_pos_ = file_pos;
        evc_queue_size_ = size;
    }

    SWMRStoreStatus status() const  {return store_status_;}

    bool is_clean() const  {return store_status_ == SWMRStoreStatus::CLEAN;}
    bool is_unclean() const  {return store_status_ == SWMRStoreStatus::UNCLEAN;}

    void set_clean_status()  {
        store_status_ = SWMRStoreStatus::CLEAN;
    }

    void set_unclean_status()  {
        store_status_ = SWMRStoreStatus::UNCLEAN;
    }

    bool match_magick() const  {
        return magick1_ == MAGICK1 && magick2_ == MAGICK2;
    }

    bool match_profile_hash() const  {
        return profile_hash_ == PROFILE_HASH;
    }

    bool match_version() const  {
        return version_ == VERSION;
    }

    static constexpr size_t SLOT_SIZE = 4096;

    // XXH3-128's low half of the slot, its check word hashed as zeros
    // (VERSION 7; it was FNV-1a, a byte a step).
    static uint64_t slot_hash(std::span<const uint8_t> slot) noexcept
    {
        const HashHole hole[] = {{offsetof(SWMRSuperblock, check_word_), sizeof(uint64_t)}};
        return block_hash(slot.first(SLOT_SIZE), std::span<const HashHole>(hole)).lo;
    }

    // Sets the check word of a header slot's bytes.
    static void seal(std::span<uint8_t> slot) noexcept
    {
        uint64_t h = slot_hash(slot);
        std::memcpy(slot.data() + offsetof(SWMRSuperblock, check_word_), &h, sizeof(h));
    }

    // Whether a header slot's bytes carry their check word.
    static bool sealed(std::span<const uint8_t> slot) noexcept
    {
        uint64_t stored;
        std::memcpy(&stored, slot.data() + offsetof(SWMRSuperblock, check_word_), sizeof(stored));
        return stored == slot_hash(slot);
    }


    // The metadata area holds a Writ document image, its byte length first
    // (ADR 0062 R11e; it was a Hermes image).
    void init_metadata(const logos::writ::WritCtr& doc)
    {
        auto image = writ_ok(logos::writ::compactify(doc), "superblock metadata");
        uint64_t length = image.blob_size();

        if (sizeof(length) + length <= METADATA_SIZE) {
            std::memset(metadata_, 0, METADATA_SIZE);
            std::memcpy(metadata_, &length, sizeof(length));
            std::memcpy(metadata_ + sizeof(length), image.blob_data(), length);
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Superblock metadata size is too big: {}", length).do_throw();
        }
    }

    void init(
            uint64_t superblock_file_pos,
            uint64_t file_size,
            const SnapshotID& commit_id,
            size_t superblock_size,
            SequenceID sequence_id,
            SequenceID cp_sequence_id,
            const logos::writ::WritCtr& meta
    )
    {
        magick1_ = MAGICK1;
        magick2_ = MAGICK2;
        profile_hash_ = PROFILE_HASH;
        version_ = VERSION;
        check_word_ = 0;

        std::memset(magic_buffer_, 0, sizeof(magic_buffer_));

        sequence_id_ = sequence_id;
        consistency_point_sequence_id_ = cp_sequence_id;
        snapshot_id_   = commit_id;

        superblock_file_pos_ = superblock_file_pos;
        file_size_           = file_size;
        superblock_size_     = superblock_size;

        global_block_counters_file_pos_ = 0;
        global_block_counters_size_ = 0;
        global_block_counters_blocks_ = 0;

        history_root_id_   = BlockID{};
        directory_root_id_ = BlockID{};
        allocator_root_id_ = BlockID{};
        blockmap_root_id_  = BlockID{};

        history_root_hash_   = Hash128{};
        directory_root_hash_ = Hash128{};
        allocator_root_hash_ = Hash128{};
        blockmap_root_hash_  = Hash128{};

        store_status_ = SWMRStoreStatus::UNCLEAN;

        reclamation_ = SWMRReclamation::COUNTERS;
        evc_queue_file_pos_ = 0;
        evc_queue_size_ = 0;
        prepared_mark_ = UUID{};

        for (auto& r: retired_) r = RetiredRun{0, 0, 0};

        block_id_base_ = UID256::make_random();
        next_block_id_ = 1;

        allocation_pool_data_.reset();

        init_metadata(meta);
    }

    // A new snapshot's superblock. `other` is the store's head, the last
    // committed snapshot on any branch; `parent` is the snapshot the new one
    // starts from, which is the head only when it continues the branch that
    // was committed last.
    //
    // The containers directory is the data the snapshot sees, so it comes
    // from the parent. Everything else is store-wide and comes from the
    // head: the history (every snapshot of every branch), the allocation map
    // and the allocation pool (which blocks of the file are in use), the
    // BlockMap (Cow: block ID to file position for every live block; it is
    // only ever added to, so the head's map resolves the parent's blocks
    // too), the sequence and consistency point counters, the file size and
    // the block counters area.
    void init_from(
            const SWMRSuperblock& other,
            const SWMRSuperblock& parent,
            uint64_t superblock_file_pos,
            const SnapshotID& commit_id,
            const logos::writ::WritCtr& meta)
    {
        magick1_ = other.magick1_;
        magick2_ = other.magick2_;
        profile_hash_ = other.profile_hash_;
        version_ = other.version_;
        check_word_ = 0;

        history_root_id_   = other.history_root_id_;
        directory_root_id_ = parent.directory_root_id_;
        allocator_root_id_ = other.allocator_root_id_;
        blockmap_root_id_  = other.blockmap_root_id_;

        history_root_hash_   = other.history_root_hash_;
        directory_root_hash_ = parent.directory_root_hash_;
        allocator_root_hash_ = other.allocator_root_hash_;
        blockmap_root_hash_  = other.blockmap_root_hash_;

        sequence_id_ = other.sequence_id_ + 1;
        consistency_point_sequence_id_ = other.consistency_point_sequence_id_;
        snapshot_id_   = commit_id;

        superblock_file_pos_ = superblock_file_pos;
        file_size_           = other.file_size_;
        superblock_size_     = other.superblock_size_;
        global_block_counters_file_pos_ = other.global_block_counters_file_pos_;
        global_block_counters_size_ = other.global_block_counters_size_;
        global_block_counters_blocks_ = other.global_block_counters_blocks_;

        // A new snapshot changes block counters, so the ones a FULL
        // consistency point stored for the parent are stale for it. It is
        // clean only once its own FULL consistency point or close() stores
        // them again.
        store_status_        = SWMRStoreStatus::UNCLEAN;

        reclamation_ = other.reclamation_;
        evc_queue_file_pos_ = other.evc_queue_file_pos_;
        evc_queue_size_ = other.evc_queue_size_;
        prepared_mark_ = UUID{};   // a prepare's own (CL2), never inherited

        for (size_t i = 0; i < RETIRED_RUNS; i++) retired_[i] = other.retired_[i];

        block_id_base_ = other.block_id_base_;
        next_block_id_ = other.next_block_id_;

        allocation_pool_data_ = other.allocation_pool_data_;

        init_metadata(meta);
    }

    // Loaded data: the block IDs it names are of a type IDs have (a damaged
    // superblock's type byte panicked deep in a descent). Empty if they are,
    // or what is wrong.
    std::string id_problem() const
    {
        auto bad = [](const auto& id) {
            if constexpr (requires { id.type(); }) {
                return static_cast<uint64_t>(id.type()) > static_cast<uint64_t>(UID256::Type::TYPE3);
            }
            else {
                return false;
            }
        };
        const std::pair<const char*, const BlockID*> ids[] = {
            {"history root", &history_root_id_}, {"directory root", &directory_root_id_},
            {"allocator root", &allocator_root_id_}, {"BlockMap root", &blockmap_root_id_},
        };
        for (const auto& [name, id]: ids) {
            if (bad(*id)) {
                return fmt::format("the {} ID {} is of no ID type", name, *id);
            }
        }
        if (bad(snapshot_id_)) {
            return fmt::format("the snapshot ID is of no ID type");
        }
        if (bad(block_id_base_)) {
            return fmt::format("the block ID base is of no ID type");
        }
        return {};
    }

    // A copy of the metadata document.
    logos::writ::WritCtr metadata_doc() const
    {
        uint64_t length;
        std::memcpy(&length, metadata_, sizeof(length));
        // Loaded data: the sum sizeof(length) + length wrapped for lengths
        // near 2^64.
        if (MMA_UNLIKELY(length == 0 || length > METADATA_SIZE - sizeof(length))) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "Invalid superblock metadata length: {}", length));
        }
        // Loaded data, not sealed in a snapshot's superblock: the image's
        // structure is checked before a view reads it (a damaged reference
        // crashed the history's load).
        if (auto checked = writ_check_image(std::span<const uint8_t>(metadata_ + sizeof(length), length)); !checked) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "Invalid superblock metadata: {}",
                                   checked.error().message()));
        }
        return writ_ok(logos::writ::WritCtr::from_bytes(metadata_ + sizeof(length), length), "superblock metadata");
    }

    void set_metadata_doc(const logos::writ::WritCtr& doc) {
        init_metadata(doc);
    }

    void build_superblock_description()
    {
        return set_description(
            "MEMORIA {} MAPPED STORE. VERSION:{}; SnapshotID:{}, SeqID:{}, CPSeqID:{}, SBFilePos:{}, FileSize:{}, Status:{}, Counters:{}, CounterAt:{}, Profile:{}",
            (is_queue_reclamation() ? "OLTP" : "SWMR"), version_, snapshot_id_, sequence_id_,
            consistency_point_sequence_id_, superblock_file_pos_,
            file_size_, (is_clean() ? "CLEAN" : "UNCLEAN"), global_block_counters_size_,
                    global_block_counters_file_pos_,
                    TypeNameFactory<Profile>::name()
        );
    }


    template <typename... Args>
    void set_description(const char* fmt, Args&&... args)
    {
        U8String str = format_u8(fmt, std::forward<Args>(args)...);
        if (str.length() < sizeof(magic_buffer_))
        {
            MemCpyBuffer(str.data(), magic_buffer_, str.length());
            magic_buffer_[str.length()] = 0;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("Supplied SWMR Superblock magic string is too long: {}", str).do_throw();
        }
    }

private:
    static int32_t allocator_block_size(size_t superblock_size)
    {
        int32_t sb_size = sizeof(SWMRSuperblock);
        int32_t alloc_size = sizeof(PackedAllocator);
        return superblock_size - (sb_size - alloc_size);
    }
};

}
