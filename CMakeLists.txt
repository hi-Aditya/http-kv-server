cmake_minimum_required(VERSION 3.21)
project(kvx CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)

option(KVX_SANITIZE "address,undefined | thread" "")
if(KVX_SANITIZE)
  add_compile_options(-fsanitize=${KVX_SANITIZE} -fno-omit-frame-pointer -O1 -g)
  add_link_options(-fsanitize=${KVX_SANITIZE})
endif()

find_package(Threads REQUIRED)

add_library(kvx_core STATIC
  src/http/http.cpp
  src/http/handler.cpp
  src/store/store.cpp
  src/shard/shard.cpp
  src/persist/wal.cpp
  src/persist/data_dir.cpp
  src/persist/shard_log.cpp
  src/server.cpp
  src/net/event_loop.cpp)
target_include_directories(kvx_core PUBLIC src)
target_link_libraries(kvx_core PUBLIC Threads::Threads)

add_executable(kvx src/main.cpp)
target_link_libraries(kvx PRIVATE kvx_core)

enable_testing()
add_executable(test_http tests/test_http.cpp)
target_link_libraries(test_http PRIVATE kvx_core)
add_test(NAME http_unit COMMAND test_http)
add_executable(test_store tests/test_store.cpp)
target_link_libraries(test_store PRIVATE kvx_core)
add_test(NAME store_unit COMMAND test_store)

add_executable(test_wal tests/test_wal.cpp)
target_link_libraries(test_wal PRIVATE kvx_core)
add_test(NAME wal_unit COMMAND test_wal)
set_tests_properties(wal_unit PROPERTIES TIMEOUT 300)

add_executable(test_snapshot tests/test_snapshot.cpp)
target_link_libraries(test_snapshot PRIVATE kvx_core)
add_test(NAME snapshot_unit COMMAND test_snapshot)

add_executable(test_shards tests/test_shards.cpp)
target_link_libraries(test_shards PRIVATE kvx_core)
add_test(NAME shard_stress COMMAND test_shards)
set_tests_properties(shard_stress PROPERTIES TIMEOUT 300)

add_executable(loadgen bench/loadgen.cpp)
target_link_libraries(loadgen PRIVATE Threads::Threads)

add_executable(bench_store bench/bench_store.cpp)
target_link_libraries(bench_store PRIVATE kvx_core)
add_test(NAME functional
  COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/functional.py $<TARGET_FILE:kvx>)
set_tests_properties(functional PROPERTIES TIMEOUT 900)
add_test(NAME crash_smoke
  COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/crash_harness.py $<TARGET_FILE:kvx> --kills 25 --max-run 0.2)
set_tests_properties(crash_smoke PROPERTIES TIMEOUT 600)
add_test(NAME crash_smoke_snap
  COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/crash_harness.py $<TARGET_FILE:kvx> --kills 25 --max-run 0.3 --snapshot-kb 8)
set_tests_properties(crash_smoke_snap PROPERTIES TIMEOUT 600)
add_test(NAME functional_mt
  COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/functional.py $<TARGET_FILE:kvx>)
set_tests_properties(functional_mt PROPERTIES TIMEOUT 900 ENVIRONMENT "KVX_ARGS=--shards 4 --io-threads 3")
if(KVX_SANITIZE)
  set_tests_properties(functional functional_mt PROPERTIES ENVIRONMENT_MODIFICATION KVX_SANITIZED=set:1)
endif()
