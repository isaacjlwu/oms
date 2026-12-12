#include "shm_observer.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

void check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

template <typename T>
void put(std::uint8_t* base, std::size_t offset, const T& value) {
  std::memcpy(base + offset, &value, sizeof(T));
}

void run_layout(std::size_t header_bytes, std::size_t capacity = live::kTickCapacity) {
  const std::size_t head_offset = header_bytes == 192 ? 64 : 128;
  const std::size_t tail_offset = header_bytes == 192 ? 128 : 192;
  const std::size_t slot_bytes = (sizeof(live::NormalizedTick) + 63) & ~std::size_t{63};
  const std::size_t mapping_bytes = header_bytes + capacity * slot_bytes;
  const std::string name = "/ebpf_ro_observer_" + std::to_string(::getpid()) + "_" +
                           std::to_string(header_bytes) + "_" + std::to_string(capacity);
  struct Cleanup {
    std::string name;
    ~Cleanup() { ::shm_unlink(name.c_str()); }
  } cleanup{name};

  const int fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  check(fd >= 0, "create test SHM");
  check(::ftruncate(fd, static_cast<off_t>(mapping_bytes)) == 0, "size test SHM");
  void* mapped = ::mmap(nullptr, mapping_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  check(mapped != MAP_FAILED, "map test SHM");
  auto* base = static_cast<std::uint8_t*>(mapped);
  std::memcpy(base, "QLJRN001", 8);
  put<std::uint32_t>(base, 8, live::kProtocolVersion);
  put<std::uint32_t>(base, 12, static_cast<std::uint32_t>(header_bytes));
  put<std::uint64_t>(base, 16, mapping_bytes);
  put<std::uint64_t>(base, 24, sizeof(live::NormalizedTick));
  put<std::uint64_t>(base, 32, capacity);

  live::NormalizedTick first{};
  first.tick_id = 11;
  first.instrument_sequence = 1;
  first.callback_mono_ns = 100;
  first.published_mono_ns = 120;
  live::NormalizedTick second = first;
  second.tick_id = 12;
  second.instrument_sequence = 2;
  second.callback_mono_ns = 200;
  second.published_mono_ns = 230;
  put(base, header_bytes, first);
  put(base, header_bytes + slot_bytes, second);
  std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(base + head_offset))
      .store(2, std::memory_order_release);
  std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(base + 40))
      .store(1, std::memory_order_release);

  observer::ReadOnlyShmObserver<live::NormalizedTick> observer(name, 0);
  live::NormalizedTick observed;
  check(observer.cursor() == 0, "observer starts at cursor zero");
  check(observer.try_observe(observed) && observed.tick_id == 11 && observer.cursor() == 1,
        "observer reads first message");
  check(observer.try_observe(observed) && observed.tick_id == 12 && observer.cursor() == 2,
        "observer follows head without consuming");
  check(!observer.try_observe(observed), "observer stops at head");
  check(std::atomic_ref<const std::uint64_t>(
            *reinterpret_cast<const std::uint64_t*>(base + head_offset))
                .load(std::memory_order_acquire) == 2 &&
            std::atomic_ref<const std::uint64_t>(
                *reinterpret_cast<const std::uint64_t*>(base + tail_offset))
                .load(std::memory_order_acquire) == 0,
        "read-only observer never advances business tail");
  check(std::memcmp(base + header_bytes, &first, sizeof(first)) == 0 &&
            std::memcmp(base + header_bytes + slot_bytes, &second, sizeof(second)) == 0,
        "business messages remain available to their real consumer");
  ::munmap(mapped, mapping_bytes);
  ::close(fd);
}

}  // namespace

int main() {
  try {
    run_layout(192);
    run_layout(256);
    run_layout(256, 8);
    std::cout << "shm_observer_tests: all tests passed\n";
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "shm_observer_tests: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
