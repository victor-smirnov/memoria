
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

Expected<Response> cancel_rq_handler(ContextPtr context)
{
    bool cancelled = false;
    context->set_cancel_listener([&]{
        println("RQ Cancelled");
        cancelled = true;
    });

    // A cancelled call's inputs end in an error, not a clean end (M-R20,
    // M-R6's open item): the handler can't take them for the whole input.
    auto ch = context->input_channel(0);
    Message msg;
    Expected<bool> got = true;
    while (got && *got) {
        got = ch->pop(msg);
    }
    if (got) {
        return make_error(ErrorCode::INTERNAL, "a cancelled call's input ended clean");
    }
    if (!has_error_code(got.error(), ErrorCode::CLOSED)
            || describe(got.error()).find("cancellation") == std::string::npos) {
        return make_error(ErrorCode::INTERNAL, "unexpected input error: {}", describe(got.error()));
    }

    println("Input Stream failed as cancelled");

    if (!context->is_cancelled()) {
        return make_error(ErrorCode::INTERNAL, "'cancelled' flag must be set here");
    }
    else {
        return Response::ok(cancelled);
    }
}

}

using namespace memoria;
using namespace memoria::hrpc;

TEST_CASE( "Cancel request" ) {
    auto rq = Request::make();

    rq.set_output_channels(1);

    auto call = require_value(session()->call(CANCEL_RQ_TEST, rq));

    require_value(call->cancel());
    require_value(call->output_channel(0)->close());

    hrpc::Response rs = require_value(call->wait());
    REQUIRE(rs.status_code() == hrpc::StatusCode::OK);

    bool result = rs.result().value().as_bool().value();
    CHECK(result == true);
}


