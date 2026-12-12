cmake_minimum_required(VERSION 3.20)
project(ebpf_latency_collector VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(EBPF_BUILD_BPF "Build and load the kernel eBPF collector" ON)
set(MARKET_LIVE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../market_data_feed/include"
    CACHE PATH "Read-only market_data_feed public ABI include directory")
if(NOT EXISTS "${MARKET_LIVE_INCLUDE_DIR}/market/live/protocol.h" OR
   NOT EXISTS "${MARKET_LIVE_INCLUDE_DIR}/market/live/shm_spsc.h" OR
   NOT EXISTS "${MARKET_LIVE_INCLUDE_DIR}/market/live/config.h")
  message(FATAL_ERROR "Public live ABI not found under MARKET_LIVE_INCLUDE_DIR=${MARKET_LIVE_INCLUDE_DIR}")
endif()

find_package(Threads REQUIRED)
enable_testing()

add_library(collector_core STATIC
  ctp_protocol.cpp
  flow_parser.cpp
  correlation.cpp
  latency_stats.cpp
)
target_include_directories(collector_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${MARKET_LIVE_INCLUDE_DIR}")
target_link_libraries(collector_core PUBLIC Threads::Threads)

function(collector_warnings target)
  target_compile_options(${target} PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endfunction()
collector_warnings(collector_core)

add_executable(protocol_tests tests/protocol_tests.cpp)
target_link_libraries(protocol_tests PRIVATE collector_core)
collector_warnings(protocol_tests)
add_test(NAME protocol_tests COMMAND protocol_tests)

add_executable(pcap_replay tests/pcap_replay.cpp)
target_link_libraries(pcap_replay PRIVATE collector_core)
collector_warnings(pcap_replay)

add_executable(shm_observer_tests tests/shm_observer_tests.cpp)
target_link_libraries(shm_observer_tests PRIVATE collector_core)
collector_warnings(shm_observer_tests)
add_test(NAME shm_observer_tests COMMAND shm_observer_tests)

if(NOT EBPF_BUILD_BPF)
  message(WARNING "EBPF_BUILD_BPF=OFF: only user-space protocol/statistics tests and SHM observer tests will be built")
  return()
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "The eBPF collector requires Linux with kernel BTF")
endif()

find_program(CLANG_EXECUTABLE NAMES clang clang-21 clang-20 clang-19 clang-18 clang-17)
find_program(BPFTOOL_EXECUTABLE NAMES bpftool)
find_path(LIBBPF_INCLUDE_DIR NAMES bpf/libbpf.h)
find_library(LIBBPF_LIBRARY NAMES bpf)
set(missing_dependencies)
if(NOT CLANG_EXECUTABLE)
  list(APPEND missing_dependencies "clang with BPF target")
endif()
if(NOT BPFTOOL_EXECUTABLE)
  list(APPEND missing_dependencies "bpftool")
endif()
if(NOT LIBBPF_INCLUDE_DIR OR NOT LIBBPF_LIBRARY)
  list(APPEND missing_dependencies "libbpf headers and library (libbpf-dev)")
endif()
if(NOT EXISTS "/sys/kernel/btf/vmlinux")
  list(APPEND missing_dependencies "kernel BTF /sys/kernel/btf/vmlinux (CONFIG_DEBUG_INFO_BTF=y)")
endif()
if(missing_dependencies)
  list(JOIN missing_dependencies ", " dependency_text)
  message(FATAL_ERROR
    "Missing eBPF build dependencies: ${dependency_text}. "
    "Install clang, bpftool and libbpf-dev on a BTF-enabled Linux host, "
    "or configure -DEBPF_BUILD_BPF=OFF to build only the user-space tests.")
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  set(BPF_TARGET_ARCH x86)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  set(BPF_TARGET_ARCH arm64)
else()
  message(FATAL_ERROR "Add a __TARGET_ARCH mapping for ${CMAKE_SYSTEM_PROCESSOR} before compiling eBPF")
endif()

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(VMLINUX_HEADER "${GENERATED_DIR}/vmlinux.h")
set(BPF_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/packet_capture.bpf.o")
add_custom_command(
  OUTPUT "${VMLINUX_HEADER}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${GENERATED_DIR}"
  COMMAND /bin/sh -c "\"${BPFTOOL_EXECUTABLE}\" btf dump file /sys/kernel/btf/vmlinux format c > \"${VMLINUX_HEADER}\""
  DEPENDS /sys/kernel/btf/vmlinux
  COMMENT "Generating build-local vmlinux.h from kernel BTF"
  VERBATIM
)
add_custom_command(
  OUTPUT "${BPF_OBJECT}"
  COMMAND "${CLANG_EXECUTABLE}" -target bpf -D__TARGET_ARCH_${BPF_TARGET_ARCH} -DPACKET_ABI_BPF
          -g -O2 -Wall -Werror -Wno-missing-declarations "-I${GENERATED_DIR}" "-I${LIBBPF_INCLUDE_DIR}"
          "-I${CMAKE_CURRENT_SOURCE_DIR}" -c "${CMAKE_CURRENT_SOURCE_DIR}/packet_capture.bpf.c"
          -o "${BPF_OBJECT}"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/packet_capture.bpf.c"
          "${CMAKE_CURRENT_SOURCE_DIR}/packet_abi.h" "${VMLINUX_HEADER}"
  COMMENT "Compiling TC ingress/egress eBPF programs"
  VERBATIM
)
add_custom_target(packet_capture_bpf ALL DEPENDS "${BPF_OBJECT}")

add_executable(latency_collector latency_collector.cpp)
add_dependencies(latency_collector packet_capture_bpf)
target_include_directories(latency_collector PRIVATE "${LIBBPF_INCLUDE_DIR}")
target_link_libraries(latency_collector PRIVATE collector_core "${LIBBPF_LIBRARY}")
target_compile_definitions(latency_collector PRIVATE BPF_OBJECT_PATH="${BPF_OBJECT}")
collector_warnings(latency_collector)
