#pragma once
#include "optim/cost_model/machine.hpp"
#include "utils/types.hpp"

namespace foptim::optim::cost_model {
enum class ForwardResult : u8 {
  // the byte ranges do not meet
  Independent,
  // the load lies inside the store, the data is passed on
  Forwarded,
  // the load overlaps the store without lying inside it
  Fail,
};

// delta is the start of the load minus the start of the store, in bytes.
// every caller turns its own address model into delta and the two sizes
[[nodiscard]] inline ForwardResult classify_forward(i64 delta, u32 store_bytes,
                                                    u32 load_bytes) {
  const i64 load_end = delta + static_cast<i64>(load_bytes);
  if (delta >= static_cast<i64>(store_bytes) || load_end <= 0) {
    return ForwardResult::Independent;
  }
  if (delta >= 0 && load_end <= static_cast<i64>(store_bytes)) {
    return ForwardResult::Forwarded;
  }
  return ForwardResult::Fail;
}

// whether a store this many instructions before a load is still in flight
[[nodiscard]] inline bool store_in_flight(const Machine &m, u64 distance) {
  return distance <= m.core().store_forward_window;
}

// cycles from the store having its data to the load having its result, 0 for
// independent ranges
[[nodiscard]] inline double forward_latency(const Machine &m,
                                            ForwardResult r) {
  switch (r) {
    case ForwardResult::Independent:
      return 0.0;
    case ForwardResult::Forwarded:
      return m.core().store_forward_latency;
    case ForwardResult::Fail:
      return m.core().store_forward_fail;
  }
  return 0.0;
}
}  // namespace foptim::optim::cost_model
