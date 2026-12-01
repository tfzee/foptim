#pragma once
#include <optional>

#include "ir/builder.hpp"
#include "ir/context.hpp"
#include "optim/analysis/loop_analysis.hpp"
#include "optim/analysis/mem/loop_mem_dep.hpp"
#include "optim/helper/scev_expander.hpp"

namespace foptim::optim {

// Facts a loop transformation assumed that only hold at run time. The
// transformation keeps the original loop, emit_assumption_failure builds the
// condition that is true when one of them does not hold and the original loop
// has to run. Recurrences of the ScalarEvo that were assumed not to wrap
// (ScalarEvo::assumed_no_wrap) are always part of it. A new kind of assumption
// is a new member here and a new block in emit_assumption_failure.
struct LoopAssumptions {
  TVec<LoopMemDep::RangeCheck> disjoint;

  [[nodiscard]] bool empty(const ScalarEvo &evo) const {
    return disjoint.empty() && evo.assumed_no_wrap().empty();
  }
};

inline std::optional<fir::ValueR> emit_assumption_failure(
    fir::Context &ctx, ScalarEvo &evo, fir::Instr insert_before,
    fir::ValueR last_iter, const LoopAssumptions &as) {
  using BinSub = fir::BinaryInstrSubType;
  if (as.empty(evo)) {
    return std::nullopt;
  }
  // the expander and the builder both insert in front of insert_before and do
  // not know about each other, so everything is expanded first
  SCEVExpander ex{ctx, evo, insert_before};
  TMap<SCEVRef, fir::ValueR> starts;
  for (const auto &nw : evo.assumed_no_wrap()) {
    const auto a = evo.expr(nw.rec).a;
    starts.insert({a, ex.expand(a)});
  }
  for (const auto &rc : as.disjoint) {
    starts.insert({rc.start_a, ex.expand(rc.start_a)});
    starts.insert({rc.start_b, ex.expand(rc.start_b)});
  }
  fir::Builder b{insert_before};
  const auto i64 = ctx->get_int_type(64);
  const auto cint = [&](i128 v, u32 bw) {
    return fir::ValueR{ctx->get_constant_int(v, bw)};
  };
  std::optional<fir::ValueR> failed;
  const auto add = [&](fir::ValueR bad) {
    failed = failed ? b.build_binary_op(*failed, bad, BinSub::Or) : bad;
  };
  const u32 last_bw = last_iter.get_type()->get_bitwidth();
  const auto last64 = last_bw < 64 ? b.build_zext(last_iter, i64) : last_iter;

  if (!evo.assumed_no_wrap().empty()) {
    const auto k = b.build_int_add(last64, cint(1, 64));
    for (const auto &nw : evo.assumed_no_wrap()) {
      const auto rec = evo.expr(nw.rec);
      const auto start = starts.at(rec.a);
      const auto narrow = ctx->get_int_type(static_cast<u16>(rec.bw));
      const auto step = evo.expr(rec.b).cval_i();
      auto widen = [&](fir::ValueR v) {
        return nw.is_signed ? b.build_sext(v, i64) : b.build_zext(v, i64);
      };
      const auto wend =
          b.build_int_add(widen(start), b.build_int_mul(k, cint(step, 64)));
      add(b.build_int_cmp(widen(b.build_itrunc(wend, narrow)), wend,
                          fir::ICmpInstrSubType::NE));
    }
  }

  // [lo, hi) of the bytes an access touches in all iterations
  const auto range = [&](SCEVRef start, i128 step, u32 size) {
    const auto s0 = starts.at(start);
    const auto end =
        b.build_int_add(s0, b.build_int_mul(last64, cint(step, 64)));
    if (step >= 0) {
      return std::pair{s0, b.build_int_add(end, cint(size, 64))};
    }
    return std::pair{end, b.build_int_add(s0, cint(size, 64))};
  };
  for (const auto &rc : as.disjoint) {
    const auto [lo_a, hi_a] = range(rc.start_a, rc.step_a, rc.size_a);
    const auto [lo_b, hi_b] = range(rc.start_b, rc.step_b, rc.size_b);
    const auto a_over = b.build_int_cmp(hi_a, lo_b, fir::ICmpInstrSubType::UGT);
    const auto b_over = b.build_int_cmp(hi_b, lo_a, fir::ICmpInstrSubType::UGT);
    add(b.build_binary_op(a_over, b_over, BinSub::And));
  }
  return failed;
}

}  // namespace foptim::optim
