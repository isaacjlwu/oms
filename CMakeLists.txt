cmake_minimum_required(VERSION 3.24)
project(oms VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(OMS_BUILD_QUICKFIX "Build the QuickFIX 4.4 gateway" ON)
option(OMS_BUILD_OPENCTP "Build the OpenCTP TTS gateway" OFF)
option(OMS_BUILD_LIVE_PROCESSES "Build live SHM strategy/risk processes without requiring OpenCTP"
       ${OMS_BUILD_OPENCTP})
option(OMS_BUILD_MATCHING_ENGINE "Build the matching_engine deterministic matching gateway" OFF)
set(OMS_SANITIZER "" CACHE STRING "Sanitizer: address, undefined, or thread")
set(OMS_REFERENCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "quant-resume-prep reference root")
set(OMS_MATCHING_ENGINE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../matching_engine" CACHE PATH "matching_engine root")
set(OMS_MD_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../market_data_feed" CACHE PATH
    "market_data_feed market-data root for the shared mmap journal and book/aggregate code")

find_package(Threads REQUIRED)
enable_testing()

function(oms_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
  if(OMS_SANITIZER)
    if(NOT OMS_SANITIZER MATCHES "^(address|undefined|thread)$")
      message(FATAL_ERROR "Unsupported OMS_SANITIZER=${OMS_SANITIZER}")
    endif()
    target_compile_options(${target} PRIVATE -fsanitize=${OMS_SANITIZER} -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=${OMS_SANITIZER} -fno-omit-frame-pointer)
  endif()
endfunction()

add_library(oms_core STATIC
  src/domain.cpp
  src/ems.cpp
  src/ems_store.cpp
  src/failover_gateway.cpp
  src/gateway.cpp
  src/intraday_risk.cpp
  src/journal.cpp
  src/oms.cpp
  src/pnl.cpp
  src/reconciliation.cpp
  src/risk.cpp
  src/risk_control.cpp
)
target_include_directories(oms_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(oms_core PUBLIC Threads::Threads)
oms_warnings(oms_core)

function(oms_test name source)
  add_executable(${name} "${source}")
  target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_link_libraries(${name} PRIVATE ${ARGN})
  oms_warnings(${name})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

add_library(oms_market STATIC
  src/market_data.cpp
  "${OMS_MD_ROOT}/src/storage/mmap_journal.cpp"
  "${OMS_MD_ROOT}/src/preprocess/book.cpp"
  "${OMS_MD_ROOT}/src/preprocess/aggregate.cpp"
)
target_include_directories(oms_market PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include" "${OMS_MD_ROOT}/include")
target_link_libraries(oms_market PUBLIC Threads::Threads)
oms_warnings(oms_market)

add_library(oms_live_common STATIC src/live_pipeline.cpp)
target_include_directories(oms_live_common PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include" "${OMS_MD_ROOT}/include")
target_link_libraries(oms_live_common PUBLIC Threads::Threads)
oms_warnings(oms_live_common)
oms_test(live_pipeline_tests tests/live_pipeline_tests.cpp oms_live_common)

if(OMS_BUILD_LIVE_PROCESSES OR OMS_BUILD_OPENCTP)
  add_executable(live_strategy apps/live_strategy.cpp)
  target_link_libraries(live_strategy PRIVATE oms_live_common)
  oms_warnings(live_strategy)

  add_executable(live_risk apps/live_risk.cpp)
  target_link_libraries(live_risk PRIVATE oms_live_common)
  oms_warnings(live_risk)
endif()

oms_test(core_tests tests/core_tests.cpp oms_core)
oms_test(ems_tests tests/ems_tests.cpp oms_core)
oms_test(ems_store_tests tests/ems_store_tests.cpp oms_core)
oms_test(intraday_risk_tests tests/intraday_risk_tests.cpp oms_core)
oms_test(reconciliation_tests tests/reconciliation_tests.cpp oms_core)
oms_test(account_risk_tests tests/account_risk_tests.cpp oms_core)
oms_test(failover_gateway_tests tests/failover_gateway_tests.cpp oms_core)
oms_test(risk_control_tests tests/risk_control_tests.cpp oms_core)
oms_test(market_data_tests tests/market_data_tests.cpp oms_market)
oms_test(journal_tests tests/journal_tests.cpp oms_core)
oms_test(recovery_tests tests/recovery_tests.cpp oms_core)
oms_test(reconcile_tests tests/reconcile_tests.cpp oms_core)
oms_test(random_model_tests tests/random_model_tests.cpp oms_core)
set_tests_properties(random_model_tests PROPERTIES TIMEOUT 300 LABELS "full")

add_executable(oms_scenario apps/scenario.cpp)
target_link_libraries(oms_scenario PRIVATE oms_core)
oms_warnings(oms_scenario)
add_test(NAME oms_scenario COMMAND oms_scenario)

add_executable(oms_benchmark apps/benchmark.cpp)
target_link_libraries(oms_benchmark PRIVATE oms_core)
oms_warnings(oms_benchmark)

add_executable(oms_market_view apps/market_view.cpp)
target_link_libraries(oms_market_view PRIVATE oms_market)
oms_warnings(oms_market_view)

add_executable(oms_market_consumer apps/market_consumer.cpp)
target_link_libraries(oms_market_consumer PRIVATE oms_market)
oms_warnings(oms_market_consumer)

if(OMS_BUILD_MATCHING_ENGINE)
  set(SIM_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(SIM_SANITIZER "${OMS_SANITIZER}" CACHE STRING "" FORCE)
  add_subdirectory("${OMS_MATCHING_ENGINE_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/matching_engine" EXCLUDE_FROM_ALL)
  add_library(oms_matching_engine STATIC src/matching_engine_gateway.cpp)
  target_include_directories(oms_matching_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(oms_matching_engine PUBLIC oms_core sim_core)
  oms_warnings(oms_matching_engine)
  oms_test(matching_engine_gateway_tests tests/matching_engine_gateway_tests.cpp oms_matching_engine)
endif()

if(OMS_BUILD_QUICKFIX)
  # Copy QuickFIX before building because it generates headers in its source tree.
  set(OMS_QUICKFIX_SOURCE "${OMS_REFERENCE_ROOT}/project/quickfix")
  set(OMS_QUICKFIX_COPY "${CMAKE_CURRENT_BINARY_DIR}/_deps/quickfix-src")
  file(MAKE_DIRECTORY "${OMS_QUICKFIX_COPY}")
  file(COPY "${OMS_QUICKFIX_SOURCE}/src" "${OMS_QUICKFIX_SOURCE}/cmake"
            "${OMS_QUICKFIX_SOURCE}/spec" "${OMS_QUICKFIX_SOURCE}/CMakeLists.txt"
            "${OMS_QUICKFIX_SOURCE}/cmake_config.h.in"
       DESTINATION "${OMS_QUICKFIX_COPY}")
  set(QUICKFIX_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_TESTS OFF CACHE BOOL "" FORCE)
  set(HAVE_SSL OFF CACHE BOOL "" FORCE)
  set(HAVE_MYSQL OFF CACHE BOOL "" FORCE)
  set(HAVE_POSTGRESQL OFF CACHE BOOL "" FORCE)
  set(HAVE_ODBC OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_LIB_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/quickfix-lib" CACHE PATH "" FORCE)
  add_subdirectory("${OMS_QUICKFIX_COPY}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/quickfix-build")
  set(CMAKE_CXX_STANDARD 20)

  add_library(oms_fix STATIC src/fix_gateway.cpp)
  target_include_directories(oms_fix PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
                                       "${OMS_QUICKFIX_COPY}/src/C++")
  target_link_libraries(oms_fix PUBLIC oms_core quickfix)
  target_compile_definitions(oms_fix PUBLIC FIX44_XML_PATH="${OMS_QUICKFIX_COPY}/spec/FIX44.xml")
  oms_warnings(oms_fix)
  oms_test(fix_gateway_tests tests/fix_gateway_tests.cpp oms_fix)
  set_tests_properties(fix_gateway_tests PROPERTIES TIMEOUT 120)
  if(OMS_SANITIZER STREQUAL "thread")
    set_tests_properties(fix_gateway_tests PROPERTIES
      ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
  endif()
  add_executable(fix_benchmark apps/fix_benchmark.cpp)
  target_link_libraries(fix_benchmark PRIVATE oms_fix)
  oms_warnings(fix_benchmark)
endif()

if(OMS_BUILD_OPENCTP)
  add_subdirectory("${OMS_REFERENCE_ROOT}/lib/openctp"
                   "${CMAKE_CURRENT_BINARY_DIR}/_deps/openctp")
  if(NOT TARGET OpenCTP::TTSTrader OR NOT TARGET OpenCTP::TTSMd)
    message(FATAL_ERROR "OpenCTP TTS Trader/Market SDK is unavailable for this platform")
  endif()
  add_library(oms_openctp STATIC src/openctp_gateway.cpp)
  target_include_directories(oms_openctp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(oms_openctp PUBLIC oms_core OpenCTP::TTSTrader)
  oms_warnings(oms_openctp)
  oms_test(openctp_gateway_tests tests/openctp_gateway_tests.cpp oms_openctp)
  quantcore_openctp_stage_runtime(openctp_gateway_tests OpenCTP::TTSTrader)

  add_executable(live_order_manager apps/live_order_manager.cpp)
  target_link_libraries(live_order_manager PRIVATE oms_openctp oms_live_common)
  oms_warnings(live_order_manager)
  quantcore_openctp_stage_runtime(live_order_manager OpenCTP::TTSTrader)

  # Reuse market_data_feed's verified market adapter without modifying market_data_feed or WonderTrader.
  set(OMS_WT_ROOT "${OMS_REFERENCE_ROOT}/project/wondertrader/src")
  set(OMS_MD_BOOST_ROOT "${OMS_MD_ROOT}/build/deps/sysroot/usr" CACHE PATH
      "Boost prefix for the read-only market_data_feed market adapter")
  set(OMS_CTP_V4_INCLUDE
      "${OMS_REFERENCE_ROOT}/lib/ctp/futures/v6.7.13_20260225/mduserapi/se_linux64")
  add_library(oms_md_openctp_wt STATIC
    "${OMS_MD_ROOT}/src/ingest/instrument_registry.cpp"
    "${OMS_MD_ROOT}/src/ingest/wts_bridge.cpp"
    "${OMS_MD_ROOT}/src/ingest/wt_live.cpp"
  )
  target_include_directories(oms_md_openctp_wt PUBLIC
    "${OMS_MD_ROOT}/include" "${OMS_WT_ROOT}/Includes" "${OMS_WT_ROOT}/ParserCTP"
    "${OMS_WT_ROOT}/ParserXTP" "${OMS_MD_BOOST_ROOT}/include")
  target_link_directories(oms_md_openctp_wt PUBLIC "${OMS_MD_BOOST_ROOT}/lib/x86_64-linux-gnu")
  target_link_libraries(oms_md_openctp_wt PUBLIC
    Threads::Threads boost_filesystem boost_system boost_thread ${CMAKE_DL_LIBS})
  target_compile_definitions(oms_md_openctp_wt PUBLIC FMT_CONSTEVAL=)
  target_compile_definitions(oms_md_openctp_wt PRIVATE MD_CTP_API_V4=1)
  target_compile_options(oms_md_openctp_wt PRIVATE
    -Wno-unknown-pragmas -Wno-unused-parameter -Wno-class-memaccess
    -include "${OMS_CTP_V4_INCLUDE}/ThostFtdcMdApi.h")
  oms_warnings(oms_md_openctp_wt)

  add_executable(openctp_live apps/openctp_live.cpp)
  target_link_libraries(openctp_live PRIVATE oms_openctp oms_md_openctp_wt)
  target_compile_definitions(openctp_live PRIVATE
    OMS_OPENCTP_TTS_MD_MODULE="$<TARGET_FILE:OpenCTP::TTSMd>")
  oms_warnings(openctp_live)
  quantcore_openctp_stage_runtime(openctp_live OpenCTP::TTSTrader)
  quantcore_openctp_stage_runtime(openctp_live OpenCTP::TTSMd)
endif()
