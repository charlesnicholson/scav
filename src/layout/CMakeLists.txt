set(SCAV_THREAD_BACKEND "AUTO" CACHE STRING
  "Thread shim backend: AUTO|NULL|PTHREAD|WIN32")
set_property(CACHE SCAV_THREAD_BACKEND PROPERTY STRINGS AUTO NULL PTHREAD WIN32)

set(scav_thread_backend "${SCAV_THREAD_BACKEND}")
if(scav_thread_backend STREQUAL "AUTO")
  if(WIN32)
    set(scav_thread_backend "WIN32")
  else()
    set(scav_thread_backend "PTHREAD")
  endif()
endif()
if(NOT scav_thread_backend MATCHES "^(NULL|PTHREAD|WIN32)$")
  message(FATAL_ERROR
    "SCAV_THREAD_BACKEND=${SCAV_THREAD_BACKEND}: expected AUTO, NULL, PTHREAD or WIN32")
endif()
# Cached; the root scope reads it when configuring the package file.
set(SCAV_THREAD_BACKEND_RESOLVED "${scav_thread_backend}" CACHE INTERNAL
  "SCAV_THREAD_BACKEND with AUTO resolved")
string(TOLOWER "${scav_thread_backend}" scav_thread_backend_file)

# The layout library: its input contracts, the decomposition, and the
# pipeline that writes the geometry columns.
scav_static_library(scavlayout
  # The selected thread shim backend, from the src/ root; consumers get it through layout.
  "../scav_thread_${scav_thread_backend_file}.cpp"
  c_api.cpp
  candidate_memo.cpp
  layout.cpp
  profile.cpp
  router.cpp
  router_straight.cpp
  router_orthogonal.cpp
  spaces.cpp
  decompose.cpp
  order.cpp
  coords.cpp
  memo.cpp
  pack.cpp
  size.cpp
  route.cpp
  reclaim.cpp
  trace.cpp
  trace_stream.cpp
  nudge.cpp
  label.cpp
  cost.cpp
)
scav_install_library(scavlayout layout)
# Files off the search's hot path; the rest of layout builds at -O3.
scav_optimize_for_size(scavlayout SOURCES
  "../scav_thread_${scav_thread_backend_file}.cpp"
  c_api.cpp
  layout.cpp
  profile.cpp
  router.cpp
  router_straight.cpp
  spaces.cpp
  trace.cpp
  trace_stream.cpp
)
target_link_libraries(scavlayout PUBLIC scavcore)
target_link_libraries(scavlayout_testable PUBLIC scavcore_testable)

# PUBLIC: consumers of either variant link with -pthread.
if(scav_thread_backend STREQUAL "PTHREAD")
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(scavlayout PUBLIC Threads::Threads)
  target_link_libraries(scavlayout_testable PUBLIC Threads::Threads)
endif()

# scav_shared exports every library's C API.
target_sources(scav_shared PRIVATE c_api.cpp)
target_link_libraries(scav_shared PRIVATE scavlayout)

if(SCAV_BUILD_TESTS)
  scav_tests(scav_layout_tests
    c_api_tests.cpp
    candidate_memo_tests.cpp
    layout_tests.cpp
    bench_tests.cpp
    gauntlet_tests.cpp
    # Suite-level, beside test_synth, the fixture it shares with the unit tests.
    tests/determinism_tests.cpp
    tests/test_synth.cpp
    profile_tests.cpp
    router_tests.cpp
    router_orthogonal_tests.cpp
    spaces_tests.cpp
    decompose_tests.cpp
    order_tests.cpp
    coords_tests.cpp
    memo_tests.cpp
    frame_memo_tests.cpp
    search_memo_tests.cpp
    search_cull_tests.cpp
    geom_tests.cpp
    pack_tests.cpp
    size_tests.cpp
    trace_tests.cpp
    trace_stream_tests.cpp
    route_tests.cpp
    reclaim_tests.cpp
    nudge_tests.cpp
    label_tests.cpp
    cost_tests.cpp
    # Tests for the src/-root primitives that replace standard-library facilities.
    ../scav_chunk_queue.cpp  # also compiled into the CLI
    ../scav_chunk_queue_tests.cpp
    ../scav_rnd_tests.cpp
    ../scav_shard_tests.cpp
    ../scav_thread_tests.cpp
    ../scav_vec_tests.cpp
    ../scav_pod_vector_tests.cpp
    # The last shard excludes the others' filters; every case runs once.
    SHARDS
      gauntlet "-tc=gauntlet:*"
      search_a "-tc=search: a*"
      search_e "-tc=search: e*,search: t*"
      search_f "-tc=search: f*"
      layout "-tc=layout:*"
      rest "-tce=gauntlet:*,search: a*,search: e*,search: t*,search: f*,layout:*"
  )
  target_link_libraries(scav_layout_tests PRIVATE scavlayout_testable)
  # Perf floors are asserted only with SCAV_PERF_FLOORS on, in non-Debug builds with no
  # sanitizer or coverage.
  set(scav_perf_light OFF)
  if(NOT SCAV_SANITIZER STREQUAL "NONE" OR SCAV_COVERAGE)
    set(scav_perf_light ON)
  endif()
  set(scav_light "$<OR:$<BOOL:${scav_perf_light}>,$<CONFIG:Debug>>")
  target_compile_definitions(scav_layout_tests PRIVATE
    "SCAV_PERF_ASSERT_FLOOR=$<IF:$<AND:$<BOOL:${SCAV_PERF_FLOORS}>,$<NOT:${scav_light}>>,1,0>")
endif()
