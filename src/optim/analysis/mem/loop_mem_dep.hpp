#pragma once
#include "optim/analysis/loop_analysis.hpp"
#include "optim/analysis/mem/alias_query.hpp"
#include "optim/analysis/mem/basic_alias_test.hpp"
#include "optim/analysis/mem/block_mem_access.hpp"

namespace foptim::optim {

// Can two accesses of a loop run for VF iterations at once, with every
// statement as one vector operation. This is the loop version of
// BlockMemAccesses can_sink and gives the same MemDep answer.
class LoopMemDep {
 public:
  struct Access {
    fir::Instr instr;
    // start plus step per iteration, if the address is affine
    SCEVRef addr = InvalidSCEV;
    u32 size = 0;
    bool is_store = false;
  };

  // Two accesses with affine addresses that cannot be separated statically but
  // do not overlap at run time when their address ranges over the whole trip
  // count are disjoint. start is the address in the first iteration.
  struct RangeCheck {
    SCEVRef start_a = InvalidSCEV;
    SCEVRef start_b = InvalidSCEV;
    i128 step_a = 0;
    i128 step_b = 0;
    u32 size_a = 0;
    u32 size_b = 0;
  };

  // span is the loop the accesses belong to, it lets the alias query answer
  // pairs whose addresses the loop does not move (an empty one is sound but
  // gives up on them, see IterSpan)
  LoopMemDep(ScalarEvo &evo, AliasAnalyis &aa, IterSpan span = {})
      : evo(evo), aa(aa), span(span) {}

  // When check is given and the pair is Dependent only because the distance of
  // the addresses is unknown, it is filled and Dependent is still returned,
  // the caller may accept the pair behind a run time check of the ranges.
  [[nodiscard]] MemDep query(const Access &a, const Access &b, u32 vf,
                             RangeCheck *check = nullptr);

 private:
  ScalarEvo &evo;
  AliasAnalyis &aa;
  IterSpan span;
};

inline MemDep LoopMemDep::query(const Access &a, const Access &b, u32 vf,
                                RangeCheck *check) {
  if (!a.is_store && !b.is_store) {
    return MemDep::Independent;
  }
  if (access_dep(aa, a.instr, b.instr, true, &span) == MemDep::Independent) {
    return MemDep::Independent;
  }
  if (a.addr == InvalidSCEV || b.addr == InvalidSCEV) {
    return MemDep::Dependent;
  }
  const auto &ea = evo.expr(a.addr);
  const auto &eb = evo.expr(b.addr);
  if (ea.t != SCEVExpr::Type::AddRec || eb.t != SCEVExpr::Type::AddRec ||
      !evo.is_const(ea.b) || !evo.is_const(eb.b)) {
    return MemDep::Dependent;
  }
  const auto fill_check = [&] {
    // pairs with a known base are compared by their offsets and a range check
    // would never pass, only unrelated bases are worth checking
    if (check != nullptr &&
        aa.alias_access(a.instr, b.instr) ==
            AliasAnalyis::AAResult::MightAlias &&
        evo.is_expandable(ea.a) && evo.is_expandable(eb.a) &&
        evo.expr(ea.a).bw == 64 && evo.expr(eb.a).bw == 64) {
      *check = {.start_a = ea.a,
                .start_b = eb.a,
                .step_a = evo.expr(ea.b).cval_i(),
                .step_b = evo.expr(eb.b).cval_i(),
                .size_a = a.size,
                .size_b = b.size};
    }
  };
  if (evo.expr(ea.b).cval_i() != evo.expr(eb.b).cval_i()) {
    fill_check();
    return MemDep::Dependent;
  }
  const i128 step = evo.expr(ea.b).cval_i();
  if (evo.same_expr(ea.a, eb.a)) {
    return loop_access_dep(step, a.size, b.size, 0, vf);
  }
  // b - a at the same iteration, has to be a constant
  const auto minus_one = evo.mk_const(-1, evo.expr(ea.a).bw);
  const auto diff = evo.mk_add(eb.a, evo.mk_mul(minus_one, ea.a));
  if (!evo.is_const(diff)) {
    fill_check();
    return MemDep::Dependent;
  }
  return loop_access_dep(step, a.size, b.size, evo.expr(diff).cval_i(), vf);
}

}  // namespace foptim::optim
