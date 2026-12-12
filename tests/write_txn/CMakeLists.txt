# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Compile-fail tests of the write transactions' diagnostics
# (docs/write-transactions.md): write_txn_errors.cpp with WRITE_TXN_ERROR=n
# must fail with the deleted member's message; without it, it compiles.

add_executable(write_txn_errors write_txn_errors.cpp)
target_link_libraries(write_txn_errors PRIVATE Stores)
# The compile-fail commands below take the target's own include directories,
# not the linked libraries' interfaces.
target_include_directories(write_txn_errors PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/containers-api/include
    ${CMAKE_SOURCE_DIR}/containers/include
    ${CMAKE_SOURCE_DIR}/stores/include
    ${CMAKE_SOURCE_DIR}/stores-api/include
    $<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(write_txn_errors PRIVATE MMA_ICU_CXX_NS=icu)
set_target_properties(write_txn_errors PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
add_test(NAME write_txn.errors.none COMMAND write_txn_errors)
set_tests_properties(write_txn.errors.none PROPERTIES TIMEOUT 60 LABELS "unit")

set(WRITE_TXN_BEGIN "a write transaction is a lambda: store->write\\(\\[&\\]\\(auto& ctx\\) { ... }\\)")
set(WRITE_TXN_END "a write transaction commits when its write\\(\\) lambda returns a value, and rolls back on an error, ctx.abort\\(\\) or an exception")

function(write_txn_error_test n regex)
    set(test write_txn.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DWRITE_TXN_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:write_txn_errors,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:write_txn_errors,COMPILE_DEFINITIONS>,PREPEND,-D>"
            "$<TARGET_PROPERTY:write_txn_errors,COMPILE_OPTIONS>"
            -freflection
            ${CMAKE_CURRENT_SOURCE_DIR}/write_txn_errors.cpp
        COMMAND_EXPAND_LISTS)
    # Matched against the whole output: a file that compiles has none.
    set_tests_properties(${test} PROPERTIES TIMEOUT 180 LABELS "unit" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

write_txn_error_test(1 "begin\\(\\).*${WRITE_TXN_BEGIN}")
write_txn_error_test(2 "begin\\(.*${WRITE_TXN_BEGIN}")
write_txn_error_test(3 "branch_from\\(.*${WRITE_TXN_BEGIN}")
write_txn_error_test(5 "a transaction context lives in its write\\(\\) call")
write_txn_error_test(6 "commit\\(.*${WRITE_TXN_END}")
write_txn_error_test(7 "prepare\\(.*${WRITE_TXN_END}")
write_txn_error_test(8 "rollback\\(\\).*${WRITE_TXN_END}")
write_txn_error_test(9 "branch\\(\\).*${WRITE_TXN_BEGIN}")
write_txn_error_test(10 "rollback\\(\\).*${WRITE_TXN_END}")
write_txn_error_test(11 "commit\\(.*${WRITE_TXN_END}")
