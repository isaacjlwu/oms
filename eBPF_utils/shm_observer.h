#pragma once

#include "market/live/protocol.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>

namespace observer {

template <typename T>
class ReadOnlyShmObserver {
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  ReadOnlyShmObserver(std::string name, std::size_t expected_capacity) : name_(std::move(name)) {
    fd_ = ::shm_open(name_.c_str(), O_RDONLY | O_CLOEXEC, 0);
    if (fd_ < 0) throw std::runtime_error("shm_open(O_RDONLY) " + name_ + ": " +
                                          std::strerror(errno));
    struct stat status {};
    const int stat_result = ::fstat(fd_, &status);
    if (stat_result != 0 || status.st_size < 192) {
      const int saved = stat_result == 0 ? EINVAL : errno;
      cleanup();
      throw std::runtime_error("fstat " + name_ + ": " + std::strerror(saved));
    }
    bytes_ = static_cast<std::size_t>(status.st_size);
    void* mapped = ::mmap(nullptr, bytes_, PROT_READ, MAP_SHARED, fd_, 0);
    if (mapped == MAP_FAILED) {
      const int saved = errno;
      cleanup();
      throw std::runtime_error("mmap(PROT_READ) " + name_ + ": " + std::strerror(saved));
    }
    base_ = static_cast<const std::uint8_t*>(mapped);
    validate(expected_capacity);
  }

  ~ReadOnlyShmObserver() { cleanup(); }
  ReadOnlyShmObserver(const ReadOnlyShmObserver&) = delete;
  ReadOnlyShmObserver& operator=(const ReadOnlyShmObserver&) = delete;

  bool try_observe(T& value) noexcept {
    for (;;) {
      const std::uint64_t head =
          atomic_at<std::uint64_t>(head_offset_).load(std::memory_order_acquire);
      if (cursor_ == head) return false;
      if (head < cursor_ || head - cursor_ > capacity_) {
        const std::uint64_t oldest = head > capacity_ ? head - capacity_ : 0;
        if (oldest > cursor_) overrun_ += oldest - cursor_;
        cursor_ = oldest;
        if (cursor_ == head) return false;
      }
      const std::uint64_t sequence = cursor_;
      const std::size_t slot = static_cast<std::size_t>(sequence & (capacity_ - 1));
      std::memcpy(&value, base_ + header_bytes_ + slot * slot_bytes_, sizeof(T));
      const std::uint64_t head_after =
          atomic_at<std::uint64_t>(head_offset_).load(std::memory_order_acquire);
      if (head_after < sequence || head_after - sequence > capacity_) {
        const std::uint64_t oldest = head_after > capacity_ ? head_after - capacity_ : 0;
        if (oldest > cursor_) overrun_ += oldest - cursor_;
        cursor_ = oldest;
        if (cursor_ == head_after) return false;
        continue;
      }
      ++cursor_;
      ++observed_;
      return true;
    }
  }

  std::uint64_t cursor() const { return cursor_; }
  std::uint64_t observed() const { return observed_; }
  std::uint64_t overrun() const { return overrun_; }
  const std::string& name() const { return name_; }

 private:
  template <typename U>
  U native_at(std::size_t offset) const {
    U value{};
    std::memcpy(&value, base_ + offset, sizeof(U));
    return value;
  }

  template <typename U>
  std::atomic_ref<const U> atomic_at(std::size_t offset) const {
    return std::atomic_ref<const U>(*reinterpret_cast<const U*>(base_ + offset));
  }

  void validate(std::size_t expected_capacity) {
    header_bytes_ = native_at<std::uint32_t>(12);
    /* 192 is the asserted ABI size; 256 is the size produced by the published padding[24]. */
    if (header_bytes_ != 192 && header_bytes_ != 256) {
      cleanup();
      throw std::runtime_error("unsupported SHM Header size in " + name_);
    }
    head_offset_ = header_bytes_ == 192 ? 64 : 128;
    slot_bytes_ = (sizeof(T) + 63) & ~std::size_t{63};
    const std::uint64_t capacity = native_at<std::uint64_t>(32);
    const std::uint64_t mapping_bytes = native_at<std::uint64_t>(16);
    const std::uint64_t record_bytes = native_at<std::uint64_t>(24);
    const bool power_of_two = capacity != 0 && (capacity & (capacity - 1)) == 0;
    const bool valid = std::memcmp(base_, "QLJRN001", 8) == 0 &&
                       native_at<std::uint32_t>(8) == live::kProtocolVersion &&
                       mapping_bytes == bytes_ && record_bytes == sizeof(T) && power_of_two &&
                       (expected_capacity == 0 || capacity == expected_capacity) &&
                       bytes_ == header_bytes_ + capacity * slot_bytes_ &&
                       atomic_at<std::uint32_t>(40).load(std::memory_order_acquire) == 1;
    if (!valid) {
      cleanup();
      throw std::runtime_error("invalid or incompatible read-only SHM journal: " + name_);
    }
    capacity_ = capacity;
  }

  void cleanup() noexcept {
    if (base_ != nullptr) ::munmap(const_cast<std::uint8_t*>(base_), bytes_);
    if (fd_ >= 0) ::close(fd_);
    base_ = nullptr;
    fd_ = -1;
    bytes_ = 0;
  }

  std::string name_;
  int fd_{-1};
  const std::uint8_t* base_{nullptr};
  std::size_t bytes_{0};
  std::size_t header_bytes_{0};
  std::size_t head_offset_{0};
  std::size_t slot_bytes_{0};
  std::uint64_t capacity_{0};
  std::uint64_t cursor_{0};
  std::uint64_t observed_{0};
  std::uint64_t overrun_{0};
};

}  // namespace observer
