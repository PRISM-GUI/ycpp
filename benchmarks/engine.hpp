// The benchmarks' two engines behind one interface: the workload table in map_bench.cpp calls
// nothing else, so both engines run the very same code.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"

namespace bench {

using byte = ycpp::byte;
using ycpp::Any;

// A document with the handful of calls the workloads need, the same shape in both engines: one
// call is one transaction, and updates are v1 byte strings exactly as they would cross a socket.
class EngineDoc {
public:
  EngineDoc() = default;
  EngineDoc(const EngineDoc&) = delete;
  EngineDoc& operator=(const EngineDoc&) = delete;
  virtual ~EngineDoc() = default;

  virtual void set(std::string_view key, const Any& value) = 0;
  // encodeStateAsUpdate() with no state vector: everything the document holds.
  virtual std::vector<byte> encode_state() const = 0;
  // encodeStateAsUpdate(peer): `peer` is the other side's encoded state vector.
  virtual std::vector<byte> encode_state(std::span<const byte> peer) const = 0;
  virtual std::vector<byte> state_vector() const = 0;
  virtual void apply(std::span<const byte> update) = 0;
  // The root map as JSON with sorted keys, so two engines' output compares as strings.
  virtual std::string json() const = 0;
};

using MakeDoc = std::unique_ptr<EngineDoc> (*)(std::uint64_t client_id, bool gc);

std::unique_ptr<EngineDoc> make_ycpp_doc(std::uint64_t client_id, bool gc);

#if BENCH_YRS
std::unique_ptr<EngineDoc> make_yrs_doc(std::uint64_t client_id, bool gc);
#endif

}
