#include "intrin_conv.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>

#include "ir/basic_block_ref.hpp"
#include "ir/builder.hpp"
#include "ir/instruction.hpp"
#include "ir/instruction_data.hpp"
#include "optim/analysis/cfg.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/analysis/loop_analysis.hpp"
#include "optim/analysis/mem/alias_query.hpp"
#include "optim/analysis/mem/basic_alias_test.hpp"
#include "optim/helper/scev_expander.hpp"

namespace foptim::optim {

namespace {

// the block args passed on the loop exit edge, empty optional if one is
// defined inside the loop (the loop is removed so it can not be forwarded)
std::optional<TVec<fir::ValueR>> exit_edge_args(fir::Instr term,
                                                fir::BasicBlock loop_bb,
                                                size_t exit_idx) {
  TVec<fir::ValueR> res;
  for (auto arg : term->get_bb_args()[exit_idx].args) {
    if ((arg.is_instr() && arg.as_instr()->get_parent() == loop_bb) ||
        (arg.is_bb_arg() && arg.as_bb_arg()->get_parent() == loop_bb)) {
      return std::nullopt;
    }
    res.push_back(arg);
  }
  return res;
}

// A pointer of a single block loop as base + off0 + stride * k in iteration k,
// off0 is only known when the start of every index is a constant.
struct PtrForm {
  fir::ValueR base;
  std::optional<i128> off0 = 0;
  i128 stride = 0;
};

// the values the header arguments get on the edge into the loop
struct LoopCtx {
  fir::BasicBlock bb;
  TVec<fir::ValueR> incoming;
};

std::optional<PtrForm> ptr_form(fir::ValueR v, const LoopCtx &lc,
                                ScalarEvo &evo) {
  if (v.is_instr() && v.as_instr()->get_parent() == lc.bb) {
    auto i = v.as_instr();
    if (!i->is(fir::BinaryInstrSubType::PtrAdd)) {
      return std::nullopt;
    }
    auto p = ptr_form(i->args[0], lc, evo);
    if (!p) {
      return std::nullopt;
    }
    const SCEVRef idx = evo.get(i->args[1]);
    SCEVRef start = idx;
    if (evo.is_addrec(idx)) {
      const auto &e = evo.expr(idx);
      if (!evo.is_const(e.b)) {
        return std::nullopt;
      }
      p->stride += evo.expr(e.b).cval_i();
      start = e.a;
    } else if (!evo.is_invariant(idx)) {
      return std::nullopt;
    }
    if (p->off0 && evo.is_const(start)) {
      *p->off0 += evo.expr(start).cval_i();
    } else {
      p->off0 = std::nullopt;
    }
    return p;
  }
  if (v.is_bb_arg() && v.as_bb_arg()->get_parent() == lc.bb) {
    // a pointer that is bumped by a constant every iteration
    size_t pos = 0;
    while (lc.bb->args[pos] != v.as_bb_arg()) {
      pos++;
    }
    auto term = lc.bb->get_terminator();
    for (size_t e = 0; e < term->bbs.size(); e++) {
      if (term->bbs[e].bb != lc.bb) {
        continue;
      }
      auto back = term->bbs[e].args[pos];
      if (!back.is_instr() ||
          !back.as_instr()->is(fir::BinaryInstrSubType::PtrAdd) ||
          back.as_instr()->args[0] != v ||
          !back.as_instr()->args[1].is_constant_int()) {
        return std::nullopt;
      }
      return PtrForm{
          .base = lc.incoming[pos],
          .off0 = 0,
          .stride = back.as_instr()->args[1].as_constant()->as_int()};
    }
    return std::nullopt;
  }
  return PtrForm{.base = v};
}

enum class CopyKind : u8 { Memcpy, Memmove, None };

// store and load are the accesses of the loop, their metadata can prove the
// regions apart where the addresses cannot (they may be from different
// iterations). span is the loop they are in, both addresses move with it so it
// only lets the query rule the base out, never the offsets.
CopyKind classify_copy(const PtrForm &dst, const PtrForm &src,
                       std::optional<i128> bytes, i128 elem_size,
                       fir::Instr store, fir::Instr load, AliasAnalyis &aa,
                       const IterSpan &span) {
  if (dst.stride != elem_size || src.stride != elem_size) {
    return CopyKind::None;
  }
  const auto meta_disjoint = [&] {
    return aa.alias_access(store, load, true, &span) ==
           AliasAnalyis::AAResult::NoAlias;
  };
  if (dst.base == src.base) {
    if (dst.off0 && src.off0 && bytes &&
        (*dst.off0 + *bytes <= *src.off0 || *src.off0 + *bytes <= *dst.off0)) {
      return CopyKind::Memcpy;
    }
    if (meta_disjoint()) {
      return CopyKind::Memcpy;
    }
    // dst in front of src is a forward memmove
    return dst.off0 && src.off0 && *dst.off0 < *src.off0 ? CopyKind::Memmove
                                                         : CopyKind::None;
  }
  const auto extent = [&](const PtrForm &f) {
    return f.off0 && bytes && *f.off0 >= 0
               ? static_cast<size_t>(*f.off0 + *bytes)
               : size_t{0};
  };
  return aa.alias(dst.base, src.base, extent(dst), extent(src)) ==
                     AliasAnalyis::AAResult::NoAlias ||
                 meta_disjoint()
             ? CopyKind::Memcpy
             : CopyKind::None;
}

// x if v is -x
fir::ValueR negated_operand(fir::ValueR v) {
  if (!v.is_instr()) {
    return {};
  }
  auto i = v.as_instr();
  const auto is_zero = [](fir::ValueR z) {
    return z.is_constant() &&
           ((z.as_constant()->is_int() && z.as_constant()->as_int_sat() == 0) ||
            (z.as_constant()->is_float() && z.as_constant()->as_f64() == 0));
  };
  if (i->is(fir::UnaryInstrSubType::IntNeg) ||
      i->is(fir::UnaryInstrSubType::FloatNeg)) {
    return i->args[0];
  }
  if ((i->is(fir::BinaryInstrSubType::IntSub) ||
       i->is(fir::BinaryInstrSubType::FloatSub)) &&
      is_zero(i->args[0])) {
    return i->args[1];
  }
  return {};
}

// Whether the select condition being true means the value is negative, for
// value cmp c. Nothing if the compare says nothing about the sign.
std::optional<bool> true_means_negative(fir::ICmpInstrSubType pred, i128 c) {
  using fir::ICmpInstrSubType;
  switch (pred) {
    case ICmpInstrSubType::SLT:
      return c == 0 || c == 1 ? std::optional{true} : std::nullopt;
    case ICmpInstrSubType::SLE:
      return c == 0 || c == -1 ? std::optional{true} : std::nullopt;
    case ICmpInstrSubType::SGT:
      return c == 0 || c == -1 ? std::optional{false} : std::nullopt;
    case ICmpInstrSubType::SGE:
      return c == 0 || c == 1 ? std::optional{false} : std::nullopt;
    default:
      return std::nullopt;
  }
}

// The fabs arm is only exact when the other arm is taken for strictly positive
// values and the compare is false for NaN exactly when the fabs arm is the one
// taken for it.
std::optional<bool> true_means_negative(fir::FCmpInstrSubType pred,
                                        bool fabs_arm) {
  using fir::FCmpInstrSubType;
  switch (pred) {
    case FCmpInstrSubType::OLT:
    case FCmpInstrSubType::ULT:
    case FCmpInstrSubType::OLE:
      return fabs_arm ? std::nullopt : std::optional{true};
    case FCmpInstrSubType::ULE:
      return true;
    case FCmpInstrSubType::OGT:
      return false;
    case FCmpInstrSubType::UGT:
    case FCmpInstrSubType::OGE:
    case FCmpInstrSubType::UGE:
      return fabs_arm ? std::nullopt : std::optional{false};
    default:
      return std::nullopt;
  }
}

// select (x < 0), -x, x and its variants, also with a fabs of x as the arm for
// negative values
fir::ValueR select_abs_operand(fir::Instr sel, bool exact_neg) {
  if (!sel->args[0].is_instr()) {
    return {};
  }
  auto cmp = sel->args[0].as_instr();
  const bool is_float = cmp->is(fir::InstrType::FCmp);
  if (!is_float && !cmp->is(fir::InstrType::ICmp)) {
    return {};
  }
  const bool zero_rhs = cmp->args[1].is_constant() &&
                        cmp->args[1].as_constant()->is_float() &&
                        cmp->args[1].as_constant()->as_f64() == 0;
  if (is_float ? !zero_rhs : !cmp->args[1].is_constant_int()) {
    return {};
  }
  auto x = cmp->args[0];
  // a compare of a sign extended narrow value is a compare of the value
  if (!is_float && x.is_instr() && x.as_instr()->is(fir::InstrType::SExt)) {
    x = x.as_instr()->args[0];
  }
  if (x.get_type() != sel->result_type()) {
    return {};
  }
  const auto arm_form = [&](fir::ValueR arm) {
    if (negated_operand(arm) == x) {
      return 1;
    }
    if (is_float && arm.is_instr() &&
        arm.as_instr()->is(fir::IntrinsicSubType::FAbs) &&
        arm.as_instr()->args[0] == x) {
      return 2;
    }
    return 0;
  };
  for (const bool neg_is_true_arm : {true, false}) {
    const int form = arm_form(sel->args[neg_is_true_arm ? 1 : 2]);
    if (sel->args[neg_is_true_arm ? 2 : 1] != x || form == 0) {
      continue;
    }
    // -x is not fabs(x) for zeros and NaNs
    if (is_float && form == 1 && !exact_neg) {
      continue;
    }
    const auto neg_when_true =
        is_float
            ? true_means_negative(
                  static_cast<fir::FCmpInstrSubType>(cmp->subtype), form == 2)
            : true_means_negative(
                  static_cast<fir::ICmpInstrSubType>(cmp->subtype),
                  cmp->args[1].as_constant()->as_int_sat());
    if (neg_when_true == neg_is_true_arm) {
      return x;
    }
  }
  return {};
}

// m is x >> (bitwidth - 1), narrow values are shifted as sign extended i32
bool is_sign_mask(fir::ValueR m, fir::ValueR x) {
  if (!m.is_instr() || !x.get_type()->is_int()) {
    return false;
  }
  const auto width = static_cast<i128>(x.get_type()->get_bitwidth());
  auto i = m.as_instr();
  fir::ValueR shifted = m;
  if (i->is(fir::InstrType::ITrunc)) {
    shifted = i->args[0];
  }
  if (!shifted.is_instr() ||
      !shifted.as_instr()->is(fir::BinaryInstrSubType::AShr)) {
    return false;
  }
  auto shr = shifted.as_instr();
  auto src = shr->args[0];
  if (shifted != m && src.is_instr() &&
      src.as_instr()->is(fir::InstrType::SExt)) {
    src = src.as_instr()->args[0];
  }
  const i128 shift_width = shr->result_type()->get_bitwidth();
  return src == x && shr->args[1].is_constant_int() &&
         shr->args[1].as_constant()->as_int_sat() >= width - 1 &&
         shr->args[1].as_constant()->as_int_sat() < shift_width;
}

// x if p is x op m or m op x with m the sign mask of x
fir::ValueR operand_with_sign_mask(fir::ValueR p, fir::ValueR m) {
  auto u = p.as_instr()->args[0];
  auto v = p.as_instr()->args[1];
  if (m == v && is_sign_mask(v, u)) {
    return u;
  }
  if (m == u && is_sign_mask(u, v)) {
    return v;
  }
  return {};
}

bool is_instr_of(fir::ValueR v, fir::BinaryInstrSubType sub) {
  return v.is_instr() && v.as_instr()->is(sub);
}

// The branch free forms (x + m) ^ m, (x ^ m) - m and (x ^ m) + (m & 1) with
// m = x >> (bitwidth - 1).
fir::ValueR bit_trick_abs_operand(fir::Instr instr) {
  using Sub = fir::BinaryInstrSubType;
  if (instr->is(Sub::Xor)) {
    for (size_t k = 0; k < 2; k++) {
      if (instr->args[k].is_instr(Sub::IntAdd)) {
        auto x = operand_with_sign_mask(instr->args[k], instr->args[1 - k]);
        if (!x.is_invalid()) {
          return x;
        }
      }
    }
  } else if (instr->is(Sub::IntSub)) {
    if (instr->args[0].is_instr(Sub::Xor)) {
      return operand_with_sign_mask(instr->args[0], instr->args[1]);
    }
  } else if (instr->is(Sub::IntAdd)) {
    for (size_t k = 0; k < 2; k++) {
      auto p = instr->args[k];
      auto q = instr->args[1 - k];
      if (!p.is_instr(Sub::Xor) || !q.is_instr(Sub::And)) {
        continue;
      }
      for (size_t j = 0; j < 2; j++) {
        auto one = q.as_instr()->args[1 - j];
        if (one.is_constant_int() && one.as_constant()->as_int_sat() == 1) {
          auto x = operand_with_sign_mask(p, q.as_instr()->args[j]);
          if (!x.is_invalid()) {
            return x;
          }
        }
      }
    }
  }
  return {};
}

// and with the mask that clears the sign bit of a float
bool is_fabs_mask_and(fir::Instr instr) {
  if (!instr->is(fir::BinaryInstrSubType::And) ||
      !instr->result_type()->is_float() || !instr->args[1].is_constant() ||
      !instr->args[1].as_constant()->is_float()) {
    return false;
  }
  auto c = instr->args[1].as_constant();
  return instr->result_type()->get_bitwidth() == 32
             ? std::bit_cast<u32>(c->as_f32()) == 0x7FFFFFFFU
             : std::bit_cast<u64>(c->as_f64()) == 0x7FFFFFFFFFFFFFFFULL;
}

};  // namespace

namespace {

// the value fills memory with one repeated byte, so a memset of it is as
// cheap as the byte loop
bool is_byte_splat(fir::ValueR v) {
  const auto ty = v.get_type();
  if (!ty->is_int() || ty->get_bitwidth() % 8 != 0) {
    return false;
  }
  if (ty->get_bitwidth() == 8) {
    return true;
  }
  if (!v.is_constant_int() || ty->get_bitwidth() > 64) {
    return false;
  }
  const auto bits = static_cast<u64>(v.as_constant()->as_int());
  for (u32 k = 1; k < ty->get_bitwidth() / 8; k++) {
    if (((bits >> (8 * k)) & 0xFF) != (bits & 0xFF)) {
      return false;
    }
  }
  return true;
}

// Converts the first loop that is a fill or a copy, the loop is one block that
// runs exactly the trip count times.
bool convert_one_loop(fir::Context &ctx, fir::Function &func) {
  CFG cfg{func};
  Dominators dom{cfg};
  LoopInfoAnalysis linfo{dom};
  AliasAnalyis aa;

  for (auto &l : linfo.info) {
    if (l.body_nodes.size() != 1 || l.body_nodes[0] != l.head) {
      continue;
    }
    auto loop_bb = cfg.bbrs[l.head].bb;
    ScalarEvo evo{cfg, l};
    TripCountAnalysis tc;
    if (!tc.update(cfg, dom, l, evo, false, nullptr, true) || tc.modular ||
        tc.exit_iter == InvalidSCEV || tc.from_bb != loop_bb) {
      continue;
    }
    if (tc.cmp_rec != InvalidSCEV && (tc.cmp_signed || tc.cmp_unsigned)) {
      evo.assume_no_wrap(tc.cmp_rec, tc.cmp_signed, std::nullopt, tc.cmp_limit);
    }
    // the count is computed in front of the loop, the exit iteration is
    // one less than the number of executions of the body
    auto entry = evo.entry_block();
    if (!entry.is_valid() || !evo.is_expandable(tc.exit_iter) ||
        evo.expr(tc.exit_iter).bw > 64) {
      continue;
    }
    LoopCtx lc{.bb = loop_bb, .incoming = {}};
    for (u32 p : cfg.bbrs[l.head].pred) {
      if (std::ranges::find(l.body_nodes, p) == l.body_nodes.end()) {
        auto pred_term = cfg.bbrs[p].bb->get_terminator();
        auto edge = pred_term.get_bb_id(loop_bb);
        for (auto a : pred_term->bbs[edge].args) {
          lc.incoming.push_back(a);
        }
        break;
      }
    }
    if (lc.incoming.size() != loop_bb->args.size()) {
      continue;
    }

    // if all vlaues in this loop arent used afterwards && we dont load we only
    // have a store of a constant we can conver it
    bool outside_use = false;
    bool other_effects = false;
    fir::Instr store_instr{fir::Instr::invalid()};
    fir::Instr load_instr{fir::Instr::invalid()};
    for (auto i : loop_bb->instructions) {
      for (auto use : i->uses) {
        if (use.user->get_parent() != loop_bb) {
          outside_use = true;
          break;
        }
      }
      if (i->pot_modifies_mem() || i->pot_reads_mem() ||
          i->has_pot_sideeffects() || i->is_critical()) {
        if (i->is(fir::InstrType::StoreInstr) && !store_instr.is_valid()) {
          store_instr = i;
          continue;
        }
        if (i->is(fir::InstrType::LoadInstr) && !load_instr.is_valid()) {
          load_instr = i;
          continue;
        }
        if (i->is(fir::InstrType::CondBranchInstr) ||
            i->is(fir::InstrType::BranchInstr) ||
            i->is(fir::InstrType::SwitchInstr) ||
            i->is(fir::InstrType::ReturnInstr)) {
          continue;
        }
        other_effects = true;
        break;
      }
      if (outside_use) {
        break;
      }
    }

    if (other_effects || outside_use || !store_instr.is_valid()) {
      continue;
    }
    if (store_instr->Volatile || store_instr->Atomic) {
      continue;
    }

    const std::optional<i128> const_count =
        tc.const_exit_iter ? std::optional{*tc.const_exit_iter + 1}
                           : std::nullopt;
    const bool is_copy = load_instr.is_valid();
    PtrForm dst_form;
    PtrForm src_form;
    CopyKind kind = CopyKind::Memcpy;
    if (is_copy) {
      if (load_instr->result_type() != store_instr.result_type() ||
          store_instr->args[1] != load_instr.result() || load_instr->Volatile ||
          load_instr->Atomic) {
        continue;
      }
      auto d = ptr_form(store_instr->args[0], lc, evo);
      auto s = ptr_form(load_instr->args[0], lc, evo);
      if (!d || !s) {
        continue;
      }
      dst_form = *d;
      src_form = *s;
      const i128 elem_size = load_instr->result_type()->get_size();
      kind = classify_copy(
          dst_form, src_form,
          const_count ? std::optional{*const_count * elem_size} : std::nullopt,
          elem_size, store_instr, load_instr, aa, IterSpan{&cfg, &l});
      if (kind == CopyKind::None) {
        continue;
      }
    } else {
      auto store_val = store_instr->args[1];
      bool is_constant = store_val.is_constant();
      bool is_instr_loop_constant_value =
          store_val.is_instr() && loop_bb != store_val.as_instr()->get_parent();
      bool is_bb_arg_loop_constant_value =
          store_val.is_bb_arg() &&
          loop_bb != store_val.as_bb_arg()->get_parent();
      if (!is_constant && !is_instr_loop_constant_value &&
          !is_bb_arg_loop_constant_value) {
        continue;
      }
      if (!const_count && !is_byte_splat(store_val)) {
        continue;
      }
      auto d = ptr_form(store_instr->args[0], lc, evo);
      if (!d ||
          d->stride != static_cast<i128>(store_val.get_type()->get_size())) {
        continue;
      }
      dst_form = *d;
    }

    auto old_term = loop_bb->get_terminator();
    ASSERT(old_term->bbs.size() == 2);
    const size_t exit_idx = old_term->bbs[0].bb == loop_bb ? 1 : 0;
    auto exit_args = exit_edge_args(old_term, loop_bb, exit_idx);
    if (!exit_args.has_value()) {
      continue;
    }

    fir::ValueR count;
    if (const_count) {
      count = fir::ValueR{func.ctx->get_constant_int(*const_count, 64)};
    } else {
      auto entry_term = entry->get_terminator();
      SCEVExpander ex(ctx, evo, entry_term);
      auto iters = ex.expand(tc.exit_iter);
      fir::Builder eb{entry_term};
      if (iters.get_type()->get_bitwidth() < 64) {
        iters = eb.build_zext(iters, func.ctx->get_int_type(64));
      }
      count = eb.build_int_add(
          iters, fir::ValueR{func.ctx->get_constant_int(1, 64)}, true, true);
    }

    fir::Builder buh{store_instr};
    buh.at_end(loop_bb);
    if (is_copy) {
      auto memcpy_instr = buh.build_intrinsic(
          store_instr->args[0], load_instr->args[0], count,
          kind == CopyKind::Memcpy ? fir::IntrinsicSubType::Memcpy
                                   : fir::IntrinsicSubType::Memmove,
          func.ctx->get_void_type());
      memcpy_instr.as_instr()->extra_type = load_instr->result_type();
    } else {
      buh.build_intrinsic(store_instr->args[0], store_instr->args[1], count,
                          fir::IntrinsicSubType::Memset,
                          func.ctx->get_void_type());
    }
    fir::BasicBlock target_bb{old_term->bbs[exit_idx].bb};
    auto new_br = buh.build_branch(target_bb);
    for (auto arg : *exit_args) {
      new_br.add_bb_arg(0, arg);
    }
    if (is_copy) {
      load_instr.destroy();
    }
    store_instr.destroy();
    old_term.destroy();
    return true;
  }
  return false;
}

}  // namespace

// detect single basicblock memset/memcpy
bool match_memsetcpy(fir::Context &ctx, fir::Function &func) {
  bool modified = false;
  while (convert_one_loop(ctx, func)) {
    modified = true;
  }
  return modified;
}

// select, bit trick and sign mask forms of abs and fabs
bool match_abs(fir::Context &ctx, fir::Function &func) {
  TVec<fir::Instr> candidates;
  for (auto bb : func.basic_blocks) {
    for (auto instr : bb->get_instrs()) {
      if (instr->is(fir::InstrType::SelectInstr) ||
          instr->is(fir::InstrType::BinaryInstr)) {
        candidates.push_back(instr);
      }
    }
  }
  // selects last, they can pick up the fabs made from an and
  std::ranges::stable_partition(candidates, [](fir::Instr i) {
    return !i->is(fir::InstrType::SelectInstr);
  });
  const auto &flt = ctx.config->optim.fltOpt;
  const bool exact_neg = flt.no_signed_zeros && flt.no_nans;
  bool modified = false;
  for (auto instr : candidates) {
    fir::ValueR x;
    bool is_float = false;
    if (instr->is(fir::InstrType::SelectInstr)) {
      x = select_abs_operand(instr, exact_neg);
      is_float = instr->result_type()->is_float();
    } else if (is_fabs_mask_and(instr)) {
      x = instr->args[0];
      is_float = true;
    } else {
      x = bit_trick_abs_operand(instr);
    }
    if (x.is_invalid()) {
      continue;
    }
    fir::Builder b{instr};
    auto res = b.build_intrinsic(
        x, is_float ? fir::IntrinsicSubType::FAbs : fir::IntrinsicSubType::Abs);
    instr->replace_all_uses(res);
    instr.destroy();
    modified = true;
  }
  return modified;
}

namespace {

// Where every byte of an integer value comes from: a byte of the leaf value
// or a known zero.
struct ByteSrc {
  bool zero = true;
  u32 idx = 0;
};
struct ByteMap {
  std::array<ByteSrc, 8> bytes{};
};

constexpr size_t MaxBswapNodes = 64;

// Per byte provenance of v, nullopt if some bit is not a plain copy of a bit
// of one common leaf value.
std::optional<ByteMap> byte_map(fir::ValueR v, fir::ValueR &leaf,
                                size_t &budget) {
  using Sub = fir::BinaryInstrSubType;
  if (!v.get_type()->is_int()) {
    return std::nullopt;
  }
  const u32 bits = v.get_type()->get_bitwidth();
  if (bits % 8 != 0 || bits > 64 || budget == 0) {
    return std::nullopt;
  }
  budget--;
  const u32 n = bits / 8;
  ByteMap res;
  const auto as_leaf = [&]() -> std::optional<ByteMap> {
    if (!leaf.is_invalid() && !(leaf == v)) {
      return std::nullopt;
    }
    leaf = v;
    for (u32 i = 0; i < n; i++) {
      res.bytes[i] = ByteSrc{.zero = false, .idx = i};
    }
    return res;
  };
  if (v.is_constant_int()) {
    if (v.as_constant()->as_int_sat() != 0) {
      return std::nullopt;
    }
    return res;
  }
  if (!v.is_instr()) {
    return as_leaf();
  }
  auto i = v.as_instr();
  if (i->is(fir::IntrinsicSubType::Bswap) && i->args[0].get_type()->is_int() &&
      i->args[0].get_type()->get_bitwidth() == bits) {
    auto inner = byte_map(i->args[0], leaf, budget);
    if (!inner) {
      return std::nullopt;
    }
    for (u32 b = 0; b < n; b++) {
      res.bytes[b] = inner->bytes[n - 1 - b];
    }
    return res;
  }
  if (i->is(fir::InstrType::ITrunc) || i->is(fir::InstrType::ZExt)) {
    auto inner = byte_map(i->args[0], leaf, budget);
    if (!inner) {
      return std::nullopt;
    }
    for (u32 b = 0; b < n; b++) {
      res.bytes[b] = inner->bytes[b];
    }
    return res;
  }
  if (!i->is(fir::InstrType::BinaryInstr)) {
    return as_leaf();
  }
  if (i->is(Sub::Shl) || i->is(Sub::Shr)) {
    if (!i->args[1].is_constant_int()) {
      return as_leaf();
    }
    const i128 amount = i->args[1].as_constant()->as_int_sat();
    if (amount < 0 || amount >= bits || amount % 8 != 0) {
      return std::nullopt;
    }
    auto inner = byte_map(i->args[0], leaf, budget);
    if (!inner) {
      return std::nullopt;
    }
    const u32 by = static_cast<u32>(amount / 8);
    for (u32 b = 0; b < n; b++) {
      if (i->is(Sub::Shl)) {
        if (b >= by) {
          res.bytes[b] = inner->bytes[b - by];
        }
      } else if (b + by < n) {
        res.bytes[b] = inner->bytes[b + by];
      }
    }
    return res;
  }
  if (i->is(Sub::And)) {
    if (!i->args[1].is_constant_int()) {
      return as_leaf();
    }
    const u64 mask = static_cast<u64>(i->args[1].as_constant()->as_int());
    auto inner = byte_map(i->args[0], leaf, budget);
    if (!inner) {
      return std::nullopt;
    }
    for (u32 b = 0; b < n; b++) {
      const u64 m = (mask >> (8 * b)) & 0xFF;
      if (m == 0xFF) {
        res.bytes[b] = inner->bytes[b];
      } else if (m != 0 && !inner->bytes[b].zero) {
        return std::nullopt;
      }
    }
    return res;
  }
  if (i->is(Sub::Or) || i->is(Sub::Xor) || i->is(Sub::IntAdd)) {
    auto l = byte_map(i->args[0], leaf, budget);
    auto r = l ? byte_map(i->args[1], leaf, budget) : std::nullopt;
    if (!l || !r) {
      return std::nullopt;
    }
    // bytes with a single non zero side behave like an or
    for (u32 b = 0; b < n; b++) {
      if (!l->bytes[b].zero && !r->bytes[b].zero) {
        return std::nullopt;
      }
      res.bytes[b] = l->bytes[b].zero ? r->bytes[b] : l->bytes[b];
    }
    return res;
  }
  return as_leaf();
}

// the leaf value that root is a byte reversal of, invalid if it is none
fir::ValueR bswap_operand(fir::Instr root) {
  if (!root->result_type()->is_int()) {
    return {};
  }
  const u32 bits = root->result_type()->get_bitwidth();
  if (bits != 16 && bits != 32 && bits != 64) {
    return {};
  }
  fir::ValueR leaf{};
  size_t budget = MaxBswapNodes;
  auto map = byte_map(root.result(), leaf, budget);
  if (!map || leaf.is_invalid()) {
    return {};
  }
  const u32 n = bits / 8;
  for (u32 b = 0; b < n; b++) {
    if (map->bytes[b].zero || map->bytes[b].idx != n - 1 - b) {
      return {};
    }
  }
  // the leaf has to cover all bytes, a wider one is truncated by the caller
  if (leaf.get_type()->get_bitwidth() < bits) {
    return {};
  }
  return leaf;
}

}  // namespace

bool match_bswap(fir::Context &ctx, fir::Function &func) {
  (void)ctx;
  TVec<fir::Instr> candidates;
  for (auto bb : func.basic_blocks) {
    for (auto instr : bb->get_instrs()) {
      // a root is the last or like op of a chain, parts of one are skipped
      if (instr->is(fir::BinaryInstrSubType::Or) ||
          instr->is(fir::BinaryInstrSubType::Xor) ||
          instr->is(fir::BinaryInstrSubType::IntAdd) ||
          instr->is(fir::InstrType::ITrunc)) {
        candidates.push_back(instr);
      }
    }
  }
  bool modified = false;
  for (auto instr : candidates) {
    auto x = bswap_operand(instr);
    if (x.is_invalid()) {
      continue;
    }
    fir::Builder b{instr};
    if (x.get_type() != instr->result_type()) {
      x = b.build_itrunc(x, instr->result_type());
    }
    auto res = b.build_intrinsic(x, fir::IntrinsicSubType::Bswap);
    instr->replace_all_uses(res);
    instr.destroy();
    modified = true;
  }
  return modified;
}

}  // namespace foptim::optim
