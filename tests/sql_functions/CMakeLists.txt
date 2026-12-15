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

# Compile-fail tests of MEMORIA_SQL_FUNCTION's diagnostics
# (docs/sql-functions-design.md, 5): sql_function_errors.cpp with
# SQL_FUNCTION_ERROR=n must fail with the message; without it, it compiles,
# registers its function and runs.

add_executable(sql_function_errors sql_function_errors.cpp)
target_link_libraries(sql_function_errors PRIVATE MemoriaSql)
add_test(NAME sql_functions.errors.none COMMAND sql_function_errors)
set_tests_properties(sql_functions.errors.none PROPERTIES TIMEOUT 60 LABELS "unit")

function(sql_function_error_test n regex)
    set(test sql_functions.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DSQL_FUNCTION_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:sql_function_errors,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:MemoriaSql,INTERFACE_INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:MemoriaSql,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:MemoriaSql,COMPILE_DEFINITIONS>,PREPEND,-D>"
            -DMMA_ICU_CXX_NS=icu
            -freflection
            ${CMAKE_CURRENT_SOURCE_DIR}/sql_function_errors.cpp
        COMMAND_EXPAND_LISTS)
    # Matched against the whole output: a file that compiles has none.
    set_tests_properties(${test} PROPERTIES TIMEOUT 180 LABELS "unit" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

set(UNMAPPED "which has no SQL type \\(memoria/sql/functions.hpp: SqlMap\\)")
sql_function_error_test(1 "a SQL function's parameter 2 has the C\\+\\+ type `.*Point`, ${UNMAPPED}")
sql_function_error_test(2 "a SQL function's result has the C\\+\\+ type `.*Point`, ${UNMAPPED}")
sql_function_error_test(3 "a RowSink's column 2 has the C\\+\\+ type `.*Point`, ${UNMAPPED}")
sql_function_error_test(4 "FunctionContext& is a SQL function's first parameter")
sql_function_error_test(5 "a RowSink& is a set-returning SQL function's last parameter, and its only one")
sql_function_error_test(6 "a set-returning SQL function \\(one with a RowSink& parameter\\) returns void or Expected<void>")
sql_function_error_test(7 "a SQL function that writes \\(sql::writes\\) is volatile: not sql::immutable or sql::stable")
sql_function_error_test(8 "a SQL function is sql::immutable or sql::stable, not both")
sql_function_error_test(9 "a RowSink& is a set-returning SQL function's last parameter, and its only one")
