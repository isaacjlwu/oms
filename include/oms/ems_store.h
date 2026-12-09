#pragma once

#include "oms/ems.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace oms {

// Durable, single-writer shared-memory table for EMS parent orders. Each parent
// occupies one slot keyed by parent_id; slot payloads are CRC protected and a
// torn write leaves the sequence at zero instead of exposing partial state.
class EmsStore {
 public:
  EmsStore();
  ~EmsStore();

  EmsStore(const EmsStore&) = delete;
  EmsStore& operator=(const EmsStore&) = delete;

  bool open(const std::string& name, std::size_t slots, std::string& error);
  void close();
  bool is_open() const;
  std::size_t capacity() const;
  std::string name() const;

  bool load(std::vector<ParentOrderState>& states, std::string& error) const;
  bool save(const ParentOrderState& state, std::string& error);

  static bool unlink(const std::string& name, std::string& error);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace oms
