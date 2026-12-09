#include "oms/ems_store.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <set>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace oms {
namespace {

constexpr std::uint32_t kMagic = 0x454D5345U;  // ESME
constexpr std::uint16_t kVersion = 1;
constexpr std::size_t kHeaderSize = 64;
constexpr std::size_t kParentIdSize = 64;
constexpr std::size_t kSlotPayload = 32768;

struct Header {
  std::uint32_t magic{0};
  std::uint16_t version{0};
  std::uint16_t reserved{0};
  std::uint32_t slots{0};
  std::uint32_t payload{0};
  std::uint32_t reserved2{0};
  std::uint64_t generation{0};
  std::uint8_t padding[32]{};
};
static_assert(sizeof(Header) == kHeaderSize);

struct Slot {
  std::uint64_t sequence{0};
  std::uint32_t payload_size{0};
  std::uint32_t crc{0};
  char parent_id[kParentIdSize]{};
  std::uint8_t data[kSlotPayload]{};
};
static_assert(sizeof(Slot) % alignof(std::uint64_t) == 0);

std::uint32_t crc32_bytes(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t index = 0; index < size; ++index) {
    crc ^= data[index];
    for (int bit = 0; bit < 8; ++bit) {
      const std::uint32_t mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1U)));
      crc = (crc >> 1U) ^ (0xEDB88320U & mask);
    }
  }
  return ~crc;
}

std::string normalize_name(const std::string& name) {
  if (name.empty()) {
    return {};
  }
  return name.front() == '/' ? name : "/" + name;
}

class Writer {
 public:
  void u8(std::uint8_t value) { data_.push_back(value); }
  void u16(std::uint16_t value) {
    u8(static_cast<std::uint8_t>(value & 0xFFU));
    u8(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  }
  void u32(std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      u8(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void u64(std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      u8(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }
  void text(std::string_view value) {
    u32(static_cast<std::uint32_t>(value.size()));
    data_.insert(data_.end(), value.begin(), value.end());
  }
  const std::vector<std::uint8_t>& data() const { return data_; }

 private:
  std::vector<std::uint8_t> data_;
};

class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool ok() const { return ok_; }
  std::size_t remaining() const { return ok_ ? size_ - offset_ : 0; }

  std::uint8_t u8() {
    if (!ok_ || offset_ + 1 > size_) {
      ok_ = false;
      return 0;
    }
    return data_[offset_++];
  }
  std::uint16_t u16() {
    std::uint16_t value = 0;
    for (int shift = 0; shift < 16; shift += 8) {
      value |= static_cast<std::uint16_t>(static_cast<std::uint16_t>(u8()) << shift);
    }
    return value;
  }
  std::uint32_t u32() {
    std::uint32_t value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      value |= static_cast<std::uint32_t>(u8()) << shift;
    }
    return value;
  }
  std::uint64_t u64() {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      value |= static_cast<std::uint64_t>(u8()) << shift;
    }
    return value;
  }
  std::int64_t i64() { return static_cast<std::int64_t>(u64()); }
  std::string text() {
    const std::uint32_t length = u32();
    if (!ok_ || length > remaining() || length > 65536U) {
      ok_ = false;
      return {};
    }
    std::string value(reinterpret_cast<const char*>(data_ + offset_), length);
    offset_ += length;
    return value;
  }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t offset_{0};
  bool ok_{true};
};

bool valid_algo(std::uint8_t value) { return value >= 1 && value <= 4; }
bool valid_status(std::uint8_t value) { return value >= 1 && value <= 6; }
bool valid_side(std::uint8_t value) { return value == 1 || value == 2; }
bool valid_offset(std::uint8_t value) { return value >= 1 && value <= 4; }
bool valid_tif(std::uint8_t value) { return value == 1 || value == 2; }

std::vector<std::uint8_t> serialize(const ParentOrderState& state) {
  const ParentOrderRequest& request = state.request;
  Writer writer;
  writer.text(request.parent_id);
  writer.text(request.instrument_id);
  writer.u8(static_cast<std::uint8_t>(request.side));
  writer.u8(static_cast<std::uint8_t>(request.offset));
  writer.i64(request.quantity);
  writer.i64(request.child_quantity);
  writer.i64(request.limit_price);
  writer.i64(request.price_offset);
  writer.u8(static_cast<std::uint8_t>(request.algo));
  writer.i64(request.start_ns);
  writer.i64(request.end_ns);
  writer.u32(static_cast<std::uint32_t>(request.slice_count));
  writer.i64(request.slice_interval_ns);
  writer.u32(static_cast<std::uint32_t>(request.volume_profile.size()));
  for (const std::uint32_t weight : request.volume_profile) {
    writer.u32(weight);
  }
  writer.u32(request.participation_ppm);
  writer.u8(static_cast<std::uint8_t>(request.time_in_force));
  writer.text(request.owner_id);
  writer.text(request.account_id);
  writer.text(request.strategy_id);
  writer.text(request.market_instrument_id);
  writer.u8(static_cast<std::uint8_t>(state.status));
  writer.i64(state.filled_quantity);
  writer.i64(state.sent_quantity);
  writer.u64(state.child_sequence);
  writer.u64(state.cancel_sequence);
  writer.i64(state.next_due_ns);
  writer.text(state.active_child_id);
  writer.i64(state.active_child_reported);
  writer.u32(static_cast<std::uint32_t>(state.next_slice));
  writer.u64(state.pov_volume);
  writer.text(state.stop_reason);
  return writer.data();
}

bool deserialize(const std::uint8_t* data, std::size_t size, ParentOrderState& state) {
  Reader reader(data, size);
  ParentOrderRequest& request = state.request;
  request.parent_id = reader.text();
  request.instrument_id = reader.text();
  const std::uint8_t side = reader.u8();
  const std::uint8_t offset = reader.u8();
  request.quantity = reader.i64();
  request.child_quantity = reader.i64();
  request.limit_price = reader.i64();
  request.price_offset = reader.i64();
  const std::uint8_t algo = reader.u8();
  request.start_ns = reader.i64();
  request.end_ns = reader.i64();
  request.slice_count = reader.u32();
  request.slice_interval_ns = reader.i64();
  const std::uint32_t profile_size = reader.u32();
  if (profile_size > 100000U) {
    return false;
  }
  request.volume_profile.resize(profile_size);
  for (std::uint32_t& weight : request.volume_profile) {
    weight = reader.u32();
  }
  request.participation_ppm = reader.u32();
  const std::uint8_t tif = reader.u8();
  request.owner_id = reader.text();
  request.account_id = reader.text();
  request.strategy_id = reader.text();
  request.market_instrument_id = reader.text();
  const std::uint8_t status = reader.u8();
  state.filled_quantity = reader.i64();
  state.sent_quantity = reader.i64();
  state.child_sequence = reader.u64();
  state.cancel_sequence = reader.u64();
  state.next_due_ns = reader.i64();
  state.active_child_id = reader.text();
  state.active_child_reported = reader.i64();
  state.next_slice = reader.u32();
  state.pov_volume = reader.u64();
  state.stop_reason = reader.text();
  if (!reader.ok() || !valid_algo(algo) || !valid_status(status) || !valid_side(side) ||
      !valid_offset(offset) || !valid_tif(tif) || request.parent_id.empty()) {
    return false;
  }
  request.side = static_cast<Side>(side);
  request.offset = static_cast<Offset>(offset);
  request.algo = static_cast<AlgoType>(algo);
  request.time_in_force = static_cast<TimeInForce>(tif);
  state.status = static_cast<ParentStatus>(status);
  return true;
}

}  // namespace

struct EmsStore::Impl {
  int fd{-1};
  void* mapping{nullptr};
  std::size_t size{0};
  std::size_t slots{0};
  std::string name;
  Header* header{nullptr};
  Slot* records{nullptr};

  void close() {
    if (mapping != nullptr) {
      ::munmap(mapping, size);
      mapping = nullptr;
    }
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    header = nullptr;
    records = nullptr;
    size = 0;
    slots = 0;
    name.clear();
  }
};

EmsStore::EmsStore() : impl_(std::make_unique<Impl>()) {}
EmsStore::~EmsStore() { impl_->close(); }

bool EmsStore::open(const std::string& name, std::size_t slots, std::string& error) {
  impl_->close();
  if (name.empty() || slots == 0 || slots > 65536) {
    error = "invalid EMS shared-memory name or slot count";
    return false;
  }
  const std::string normalized = normalize_name(name);
  if (normalized.size() < 2) {
    error = "invalid EMS shared-memory name";
    return false;
  }
  const std::size_t total = kHeaderSize + slots * sizeof(Slot);
  if (total < kHeaderSize) {
    error = "EMS shared-memory size overflow";
    return false;
  }
  const int fd = ::shm_open(normalized.c_str(), O_RDWR | O_CREAT, 0600);
  if (fd < 0) {
    error = "shm_open failed: " + std::string(std::strerror(errno));
    return false;
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0) {
    error = "fstat failed: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }
  bool created = false;
  if (info.st_size == 0) {
    if (::ftruncate(fd, static_cast<off_t>(total)) != 0) {
      error = "ftruncate failed: " + std::string(std::strerror(errno));
      ::close(fd);
      ::shm_unlink(normalized.c_str());
      return false;
    }
    created = true;
  } else if (static_cast<std::size_t>(info.st_size) != total) {
    error = "existing EMS shared memory has a different size";
    ::close(fd);
    return false;
  }
  void* mapping = ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    error = "mmap failed: " + std::string(std::strerror(errno));
    ::close(fd);
    if (created) {
      ::shm_unlink(normalized.c_str());
    }
    return false;
  }
  Header* header = static_cast<Header*>(mapping);
  Slot* records = reinterpret_cast<Slot*>(static_cast<std::uint8_t*>(mapping) + kHeaderSize);
  if (created) {
    std::memset(mapping, 0, total);
    header->magic = kMagic;
    header->version = kVersion;
    header->slots = static_cast<std::uint32_t>(slots);
    header->payload = static_cast<std::uint32_t>(kSlotPayload);
    header->generation = 0;
  } else if (header->magic != kMagic || header->version != kVersion ||
             header->slots != slots || header->payload != kSlotPayload) {
    error = "EMS shared memory header is incompatible";
    ::munmap(mapping, total);
    ::close(fd);
    return false;
  }
  impl_->fd = fd;
  impl_->mapping = mapping;
  impl_->size = total;
  impl_->slots = slots;
  impl_->name = normalized;
  impl_->header = header;
  impl_->records = records;
  return true;
}

void EmsStore::close() { impl_->close(); }

bool EmsStore::is_open() const { return impl_->mapping != nullptr; }

std::size_t EmsStore::capacity() const { return impl_->slots; }

std::string EmsStore::name() const { return impl_->name; }

bool EmsStore::save(const ParentOrderState& state, std::string& error) {
  if (!is_open()) {
    error = "EMS shared memory is not open";
    return false;
  }
  if (state.request.parent_id.empty() || state.request.parent_id.size() >= kParentIdSize) {
    error = "parent id does not fit in the EMS shared-memory record";
    return false;
  }
  const std::vector<std::uint8_t> payload = serialize(state);
  if (payload.size() > kSlotPayload) {
    error = "serialized EMS parent state exceeds the shared-memory slot";
    return false;
  }
  Slot* target = nullptr;
  for (std::size_t index = 0; index < impl_->slots; ++index) {
    Slot& slot = impl_->records[index];
    const std::uint64_t sequence = __atomic_load_n(&slot.sequence, __ATOMIC_ACQUIRE);
    if (sequence != 0 && std::strncmp(slot.parent_id, state.request.parent_id.c_str(),
                                      kParentIdSize) == 0) {
      target = &slot;
      break;
    }
    if (sequence == 0 && target == nullptr) {
      target = &slot;
    }
  }
  if (target == nullptr) {
    error = "EMS shared memory has no free slot";
    return false;
  }
  const std::uint64_t sequence = impl_->header->generation + 1;
  __atomic_store_n(&target->sequence, 0, __ATOMIC_RELEASE);
  target->payload_size = static_cast<std::uint32_t>(payload.size());
  target->crc = crc32_bytes(payload.data(), payload.size());
  std::memset(target->parent_id, 0, kParentIdSize);
  std::memcpy(target->parent_id, state.request.parent_id.data(), state.request.parent_id.size());
  std::memset(target->data, 0, kSlotPayload);
  std::memcpy(target->data, payload.data(), payload.size());
  __atomic_store_n(&target->sequence, sequence, __ATOMIC_RELEASE);
  impl_->header->generation = sequence;
  return true;
}

bool EmsStore::load(std::vector<ParentOrderState>& states, std::string& error) const {
  if (!is_open()) {
    error = "EMS shared memory is not open";
    return false;
  }
  states.clear();
  std::set<std::string, std::less<>> seen;
  for (std::size_t index = 0; index < impl_->slots; ++index) {
    const Slot& slot = impl_->records[index];
    const std::uint64_t sequence = __atomic_load_n(&slot.sequence, __ATOMIC_ACQUIRE);
    if (sequence == 0) {
      continue;
    }
    if (slot.payload_size == 0 || slot.payload_size > kSlotPayload) {
      error = "EMS shared-memory record length is invalid";
      return false;
    }
    if (crc32_bytes(slot.data, slot.payload_size) != slot.crc) {
      error = "EMS shared-memory record CRC mismatch";
      return false;
    }
    ParentOrderState state;
    if (!deserialize(slot.data, slot.payload_size, state)) {
      error = "EMS shared-memory record cannot be decoded";
      return false;
    }
    if (!seen.insert(state.request.parent_id).second) {
      error = "duplicate parent id in EMS shared memory";
      return false;
    }
    states.push_back(std::move(state));
  }
  return true;
}

bool EmsStore::unlink(const std::string& name, std::string& error) {
  const std::string normalized = normalize_name(name);
  if (normalized.empty()) {
    error = "invalid EMS shared-memory name";
    return false;
  }
  if (::shm_unlink(normalized.c_str()) != 0 && errno != ENOENT) {
    error = "shm_unlink failed: " + std::string(std::strerror(errno));
    return false;
  }
  return true;
}

}  // namespace oms
