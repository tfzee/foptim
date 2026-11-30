#pragma once
#include "ir/instruction.hpp"
#include "optim/analysis/mem/basic_alias_test.hpp"
#include "utils/types.hpp"

namespace foptim::optim {

// Answer of a memory dependence query. Meant to grow (needs runtime check,
// conflicting) without changing the callers, so do not use a bool.
enum class MemDep : u8 {
  Independent,
  Dependent,
};

// The address and metadata part shared by BlockMemAccesses and LoopMemDep: can
// these two loads / stores touch the same bytes. With across_iterations a and
// b may be from different iterations of a loop, span names that loop (see
// IterSpan). The caller handles the case of two loads.
inline MemDep access_dep(AliasAnalyis &aa, fir::Instr a, fir::Instr b,
                         bool across_iterations = false,
                         const IterSpan *span = nullptr) {
  return aa.alias_access(a, b, across_iterations, span) ==
                 AliasAnalyis::AAResult::NoAlias
             ? MemDep::Independent
             : MemDep::Dependent;
}

// Can two accesses of a loop run for vf iterations at once, from what the
// addresses say alone. Both move by step bytes per iteration and start d bytes
// apart (b minus a) at the same iteration. The loop version of this is
// LoopMemDep, the loop nest cost model asks it for the lifted accesses.
inline MemDep loop_access_dep(i128 step, u32 size_a, u32 size_b, i128 d,
                              u32 vf) {
  if (step <= 0 || step < static_cast<i128>(size_a) || size_a != size_b) {
    return MemDep::Dependent;
  }
  if (d == 0) {
    return MemDep::Independent;
  }
  if (d % step != 0) {
    // partial overlap of different iterations
    return MemDep::Dependent;
  }
  const i128 dist = (d < 0 ? -d : d) / step;
  // conflicting iterations at least vf apart never share a vector iteration
  return dist >= static_cast<i128>(vf) ? MemDep::Independent
                                       : MemDep::Dependent;
}

}  // namespace foptim::optim
