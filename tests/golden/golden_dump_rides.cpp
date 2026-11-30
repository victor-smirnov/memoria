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

// rides.txt: describe() of the standard rides (bt/rides/standard.hpp) on the
// containers they are for, CowLiteProfile: each description with its
// lowering per node level (which struct, which column, which primitive);
// then the standard sequences of rides, step by step.

#include "golden_dump.hpp"

#include <memoria/prototypes/bt/rides/caps.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

namespace memoria::golden {

namespace {

template <typename Name>
using RL = bt::factory::LayoutOf<ProfileCtrSizeT<CowLiteProfile>, Name>;

template <typename Name>
void section(std::string& out, std::initializer_list<const bt::rides::Ride*> rides)
{
    out += "\n" + type_name<Name>() + "\n";
    for (const bt::rides::Ride* r: rides) {
        out += bt::rides::describe<RL<Name>>(*r);
    }
}

template <typename Name>
void sequences(std::string& out, std::initializer_list<const bt::rides::RideSequence*> seqs)
{
    out += "\n" + type_name<Name>() + ", sequences\n";
    for (const bt::rides::RideSequence* s: seqs) {
        out += bt::rides::describe<RL<Name>>(*s);
    }
}

}

std::string dump_rides()
{
    namespace rs = bt::rides::standard;
    std::string out;
    section<Map<BigInt, BigInt>>(out, {&rs::find_ge, &rs::find_gt, &rs::find_sum_ge, &rs::seek, &rs::skip_fw, &rs::skip_bw, &rs::end});
    section<Sequence<4>>(out, {
        &rs::select<2, SeqOpType::EQ>, &rs::select_fw<1, SeqOpType::LT>, &rs::select_bw<3, SeqOpType::EQ_NLT>,
        &rs::rank_uptree<2, SeqOpType::GE>, &rs::seek_rank<1, SeqOpType::EQ>, &rs::skip_fw_count<0, SeqOpType::NEQ>,
        &bt::rides::ride_of(rs::select_eq_nlt<2>)
    });
    section<AllocationMap>(out, {&rs::select0<0>, &rs::select0<5>, &rs::seek_free_units<3>});
    section<Multimap<UBigInt, UBigInt>>(out, {&rs::next_key_with_values, &rs::seek_key, &rs::select_in<1>, &rs::rank_in<0>, &rs::find_ge});
    sequences<Sequence<4>>(out, {&rs::rank_range<1, SeqOpType::EQ>});
    sequences<Multimap<UBigInt, UBigInt>>(out, {&rs::values_window});
    return out;
}

}
