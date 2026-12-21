
// Copyright 2023 Victor Smirnov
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

#include "hrpc_tests_common.hpp"

namespace memoria {

using namespace hrpc;

Expected<Response> input_stream_handler(ContextPtr context)
{
    println("Start input_stream_handler");
    auto ch = context->input_channel(0);

    int64_t sum{}, cnt{};
    Message msg;
    while (true) {
        LOGOS_TRY(bool got, ch->pop(msg));
        if (!got) {
            break;
        }
        cnt++;
        auto val = msg.data().value().as_i64().value();
        sum += val;
        if (cnt % 10000 == 0) {
            println("cnt: {}", cnt);
        }
    }

    println("Finish input_stream_handler");
    return Response::ok(sum);
}

Expected<Response> output_stream_handler(ContextPtr context)
{
    println("Start output_stream_handler");

    LOGOS_TRY(auto params, context->request().parameters());
    LOGOS_TRY(int64_t size, params.expect_i64(ARG1));
    auto ch = context->output_channel(0);

    int64_t sum = 0;
    for (int c = 0; c < size; c++)
    {
        Message msg = Message::empty();
        msg.set_data(c);
        LOGOS_TRY_VOID(ch->push(msg));
        sum += c;
    }

    LOGOS_TRY_VOID(ch->close());

    println("Finish output_stream_handler");
    return Response::ok(sum);
}

}

using namespace memoria;
using namespace memoria::hrpc;

int32_t STREAM_SIZE = 100000;

TEST_CASE( "Input channel handling" ) {
    auto rq = Request::make();
    rq.set_output_channels(1);

    auto call = require_value(session()->call(INPUT_CHANNEL_TEST, rq));
    auto ch = call->output_channel(0);

    size_t sum = 0;
    for (int c = 0; c < STREAM_SIZE; c++)
    {
        Message msg = Message::empty();
        msg.set_data(c);
        sum += c;
        require_value(ch->push(msg));
    }

    require_value(ch->close());

    hrpc::Response rs = require_value(call->wait());
    REQUIRE(rs.status_code() == hrpc::StatusCode::OK);

    int64_t result = rs.result().value().as_i64().value();
    CHECK(result == sum);
}


TEST_CASE( "Output channel handling" ) {
    auto rq = Request::make();
    rq.set_input_channels(1);

    rq.set_parameter(ARG1, STREAM_SIZE);

    auto call = require_value(session()->call(OUTPUT_CHANNEL_TEST, rq));
    auto ch = call->input_channel(0);

    Message msg;
    size_t sum{}, cnt{};
    while (require_value(ch->pop(msg))) {
        cnt++;
        auto val = msg.data().value().as_i64().value();
        sum += val;
        if (cnt % 10000 == 0) {
            println("cnt: {}", cnt);
        }
    }

    hrpc::Response rs = require_value(call->wait());
    REQUIRE(rs.status_code() == hrpc::StatusCode::OK);

    int64_t result = rs.result().value().as_i64().value();
    CHECK(result == sum);
}
