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

#include <cstdint>

namespace memoria::oltp {

// The OLTP store's eviction queue holds, for each snapshot, a marker with the
// snapshot's sequence id and then the IDs of the blocks the snapshot evicted.
// The blocks evicted by snapshots older than the oldest reader can be
// released.
//
// Walks the queue from its first chunk, leaf by leaf, calls release(entry)
// for every block entry it passes, and stops at the first marker of a
// snapshot a reader can still see (sequence id >= oldest_reader). Returns
// the number of entries passed, markers included: the prefix of the queue
// that can be removed.
template <typename ChunkPtr, typename IsMarker, typename MarkerSeq, typename Release>
uint64_t scan_eviction_queue(ChunkPtr chunk, uint64_t oldest_reader, IsMarker&& is_marker,
                             MarkerSeq&& marker_seq, Release&& release)
{
    uint64_t entries = 0;
    while (chunk && !chunk->is_after_end() && !chunk->is_before_start())
    {
        for (auto val: chunk->keys())
        {
            if (!is_marker(val)) {
                release(val);
            }
            else if (marker_seq(val) >= oldest_reader) {
                return entries;
            }
            entries++;
        }

        chunk = chunk->next_chunk();
    }

    return entries;
}

}
