#pragma once

#include "market/live/shm_spsc.h"

#include <cstddef>
#include <string>
#include <utility>

namespace oms::live_pipeline {

template <typename T>
class OwnedShmWriter {
 public:
  OwnedShmWriter(std::string name, std::size_t capacity)
      : name_(std::move(name)), writer_(name_, capacity) {}
  ~OwnedShmWriter() { ::live::ShmWriter<T>::unlink(name_); }

  bool try_push(const T& value) noexcept { return writer_.try_push(value); }

 private:
  std::string name_;
  ::live::ShmWriter<T> writer_;
};

}  // namespace oms::live_pipeline
