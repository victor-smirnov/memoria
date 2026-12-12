set (SRCS )

add_executable(tests-rr)

# Not under BUILD_TESTS_REACTOR (no such option is set): ADR 0062 R11h.
set (SRCS ${SRCS} reactor/socket_waiters_test.cpp)
set (SRCS ${SRCS} reactor/socket_fd_test.cpp)
set (SRCS ${SRCS} reactor/socket_close_test.cpp)
set (SRCS ${SRCS} reactor/udp_socket_test.cpp)
set (SRCS ${SRCS} reactor/timer_test.cpp)
set (SRCS ${SRCS} reactor/io_review_test.cpp)

if(BUILD_TESTS_REACTOR)
    set (SRCS ${SRCS} reactor/file_stream_test.cpp)
    set (SRCS ${SRCS} reactor/pipe_test.cpp)
    set (SRCS ${SRCS} reactor/socket_test.cpp)
    set (SRCS ${SRCS} reactor/file_block_test.cpp)
    set (SRCS ${SRCS} reactor/file_unbuffered_block_test.cpp)
endif()

if(BUILD_TESTS_PACKED)
    #set (SRCS ${SRCS} packed/bitmap/bitmap_test_suite.cpp)
    #set (SRCS ${SRCS} packed/allocator/palloc_test_suite.cpp)
    #set (SRCS ${SRCS} packed/codecs/packed_codecs_test_suite.cpp)
    set (SRCS ${SRCS} packed/tree/packed_tree_test_suite.cpp)
    #set (SRCS ${SRCS} packed/sequence/fse/pseq_test_suite.cpp)
    #set (SRCS ${SRCS} packed/sequence/ssrle/ssrleseq_test_suite.cpp)

    file (GLOB_RECURSE PSEQ_SRCS packed/sequence/ssrle/*.cpp packed/sequence/ssrle/*.hpp)
    target_sources(tests-rr PRIVATE ${PSEQ_SRCS})
endif()

if(BUILD_TESTS_CONTAINERS AND "CowProfile" IN_LIST MEMORIA_ENABLED_PROFILES)
  set (SRCS ${SRCS} set/set_test_suite.cpp)
  set (SRCS ${SRCS} map/map_test_suite.cpp)
  set (SRCS ${SRCS} multimap/multimap_test_suite.cpp)
  set (SRCS ${SRCS} sequence/sequence_test_suite.cpp)
endif()

if(BUILD_TESTS_DATATYPES)
    set (SRCS ${SRCS} integer/integer_test_suite.cpp)
endif()

if(BUILD_TESTS_STORES)
    set (SRCS ${SRCS} store/swmr_store_test_suite.cpp)

    file (GLOB_RECURSE TEST_SRCS store/*.cpp store/*.hpp)
    target_sources(tests-rr PRIVATE ${TEST_SRCS})
endif()


target_link_libraries(tests-rr PUBLIC Stores Containers AppInit ReactorTests2 )
target_sources(tests-rr PRIVATE tests2.cpp ${SRCS})

# The runner distributes the tests over worker processes itself and writes
# per-test output to an output directory. One ctest entry per group of
# suites, so that a change runs only the groups it can affect (ctest -L).
# Each entry has its own output directory and a bounded number of workers,
# since several of them run at once under ctest -j.
# The output directory holds the suites' stores: in MEMORIA_TEST_TMPDIR (a
# tmpfs, see the top-level CMakeLists.txt), one per build directory.
function(memoria_tests_rr NAME SUITES LABELS)
  if (MEMORIA_TEST_TMPDIR)
    set(out "${MEMORIA_TEST_TMPDIR}/memoria-${MEMORIA_BUILD_TAG}/tests-rr.${NAME}.out")
  else()
    set(out "${CMAKE_CURRENT_BINARY_DIR}/tests-rr.${NAME}.out")
  endif()
  add_test(
    NAME tests-rr.${NAME}
    COMMAND tests-rr --coverage tiny --workers 4 --suites ${SUITES}
            --output ${out}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )
  set_tests_properties(tests-rr.${NAME} PROPERTIES TIMEOUT 1800 LABELS "${LABELS}")
endfunction()

memoria_tests_rr(reactor ReactorSuite "reactor")
if(BUILD_TESTS_PACKED)
  memoria_tests_rr(packed "Tree,SSRleSeq" "packed")
endif()
if(BUILD_TESTS_CONTAINERS AND "CowProfile" IN_LIST MEMORIA_ENABLED_PROFILES)
  memoria_tests_rr(containers "Map,Set,Multimap,Sequence" "containers")
endif()
if(BUILD_TESTS_DATATYPES)
  memoria_tests_rr(datatypes Integer "datatypes")
endif()
if(BUILD_TESTS_STORES)
  memoria_tests_rr(stores SWMRStores "stores")
endif()

#install(TARGETS
#  tests-rr
#  EXPORT MemoriaTargets
#)
