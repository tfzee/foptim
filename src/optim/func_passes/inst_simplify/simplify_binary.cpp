#include "simplify_binary.hpp"

#include <fmt/base.h>

#include <algorithm>
#include <limits>

#include "ir/builder.hpp"
#include "ir/instruction_data.hpp"
#include "optim/analysis/attributer/KnownBits.hpp"
#include "optim/helper/helper.hpp"

namespace foptim::optim::InstSimp {
namespace {
// the integer constant v of an int type, or a splat of it for a vector type
fir::ValueR int_const_like(fir::Context &ctx, fir::TypeR ty, i128 v) {
  if (!ty->is_vec()) {
    return fir::ValueR{ctx->get_constant_int(v, ty->get_bitwidth())};
  }
  const auto vt = ty->as_vec();
  IRVec<fir::ConstantValueR> members(vt.member_number,
                                     ctx->get_constant_int(v, vt.bitwidth));
  return fir::ValueR{ctx->get_constant_value(std::move(members), ty)};
}

// number of leading bits of v that equal its sign bit (at least 1), 0 when
// nothing is known, only looks through a few operations
u32 num_sign_bits(fir::ValueR v, u32 depth = 0) {
  if (!v.get_type()->is_int()) {
    return 0;
  }
  const u32 bw = v.get_type()->get_bitwidth();
  if (v.is_constant_int()) {
    const APInt val = v.as_constant()->as_apint_resized(bw);
    return val.is_neg() ? (~val).clz() : val.clz();
  }
  if (!v.is_instr() || depth > 6 || !v.as_instr()->has_one_result()) {
    return 0;
  }
  auto i = v.as_instr();
  if (i->is(fir::InstrType::SExt)) {
    return bw - i->args[0].get_type()->get_bitwidth() + 1;
  }
  if (i->is(fir::InstrType::ZExt)) {
    return bw - i->args[0].get_type()->get_bitwidth();
  }
  if (!i->is(fir::InstrType::BinaryInstr)) {
    return 0;
  }
  const auto sub = static_cast<fir::BinaryInstrSubType>(i->subtype);
  if (sub != fir::BinaryInstrSubType::IntAdd &&
      sub != fir::BinaryInstrSubType::IntSub &&
      sub != fir::BinaryInstrSubType::IntMul) {
    return 0;
  }
  const u32 a = num_sign_bits(i->args[0], depth + 1);
  const u32 b = num_sign_bits(i->args[1], depth + 1);
  if (a == 0 || b == 0) {
    return 0;
  }
  if (sub == fir::BinaryInstrSubType::IntMul) {
    const u32 sig = (bw - a + 1) + (bw - b + 1);
    return sig >= bw ? 0 : bw - sig + 1;
  }
  return std::min(a, b) > 1 ? std::min(a, b) - 1 : 0;
}

// and(lo <= x, x <= hi) of two compares of the same value with constants is
// one unsigned compare (x - lo) u< hi - lo + 1
bool simplify_range_and(fir::Instr instr, fir::Context &ctx,
                        WorkList &worklist) {
  using IC = fir::ICmpInstrSubType;
  if (!instr->is(fir::BinaryInstrSubType::And) ||
      !instr->result_type()->is_int() ||
      instr->result_type()->get_bitwidth() != 1 || !instr->args[0].is_instr() ||
      !instr->args[1].is_instr()) {
    return false;
  }
  auto c0 = instr->args[0].as_instr();
  auto c1 = instr->args[1].as_instr();
  if (!c0->is(fir::InstrType::ICmp) || !c1->is(fir::InstrType::ICmp) ||
      c0->args[0] != c1->args[0] || c0->args[0].is_constant() ||
      !c0->args[1].is_constant_int() || !c1->args[1].is_constant_int() ||
      !c0->args[0].get_type()->is_int()) {
    return false;
  }
  const auto ty = c0->args[0].get_type();
  const u32 bw = ty->get_bitwidth();
  if (bw < 2 || bw > 64) {
    return false;
  }
  const u64 mask = bw == 64 ? ~u64{0} : ((u64{1} << bw) - 1);
  const auto sub = [](fir::Instr c) { return static_cast<IC>(c->subtype); };
  const auto is_lower = [](IC p) {
    return p == IC::SGE || p == IC::SGT || p == IC::UGE || p == IC::UGT;
  };
  const auto is_upper = [](IC p) {
    return p == IC::SLE || p == IC::SLT || p == IC::ULE || p == IC::ULT;
  };
  const auto is_signed = [](IC p) {
    return p == IC::SGE || p == IC::SGT || p == IC::SLE || p == IC::SLT;
  };
  fir::Instr lower = c0;
  fir::Instr upper = c1;
  if (!is_lower(sub(lower))) {
    std::swap(lower, upper);
  }
  if (!is_lower(sub(lower)) || !is_upper(sub(upper)) ||
      is_signed(sub(lower)) != is_signed(sub(upper))) {
    return false;
  }
  const bool sgn = is_signed(sub(lower));
  // bounds as inclusive values in the compare domain, i128 holds all of them
  const auto bound = [&](fir::Instr c) -> i128 {
    const u64 u = static_cast<u64>(c->args[1].as_constant()->as_int()) & mask;
    if (!sgn) {
      return static_cast<i128>(u);
    }
    const u64 sign = u64{1} << (bw - 1);
    return (u & sign) != 0 ? static_cast<i128>(u) - (static_cast<i128>(1) << bw)
                           : static_cast<i128>(u);
  };
  i128 lo = bound(lower);
  i128 hi = bound(upper);
  if (sub(lower) == IC::SGT || sub(lower) == IC::UGT) {
    lo += 1;
  }
  if (sub(upper) == IC::SLT || sub(upper) == IC::ULT) {
    hi -= 1;
  }
  const i128 min = sgn ? -(static_cast<i128>(1) << (bw - 1)) : 0;
  const i128 max = sgn ? (static_cast<i128>(1) << (bw - 1)) - 1
                       : (static_cast<i128>(1) << bw) - 1;
  // empty and full ranges are left to the other folds
  if (lo < min || hi > max || lo > hi || (lo == min && hi == max)) {
    return false;
  }
  fir::Builder b(instr);
  fir::ValueR x = c0->args[0];
  if (lo != 0) {
    x = b.build_int_sub(x, fir::ValueR{ctx->get_constant_int(lo, bw)});
    push_instr(worklist, x);
  }
  auto res = b.build_int_cmp(
      x, fir::ValueR{ctx->get_constant_int(hi - lo + 1, bw)}, IC::ULT);
  push_all_uses(worklist, instr);
  instr->replace_all_uses(res);
  instr.destroy();
  return true;
}

bool simplify_bitop_reduction(fir::Instr instr, fir::Context &ctx,
                              WorkList &worklist) {
  if (!instr->is(fir::InstrType::BinaryInstr) ||
      (instr->subtype != static_cast<u32>(fir::BinaryInstrSubType::And) &&
       instr->subtype != static_cast<u32>(fir::BinaryInstrSubType::Or))) {
    return false;
  }
  const bool is_and =
      instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::And);
  const u32 red_width = instr->result_type()->get_bitwidth();
  APInt constval = is_and ? APInt::all_ones(red_width) : APInt::zero(red_width);

  TVec<fir::ValueR> red_args;
  TVec<fir::ValueR> red_worklist{instr.result()};
  while (!red_worklist.empty()) {
    auto c = red_worklist.back();
    red_worklist.pop_back();
    if (c.is_instr()) {
      auto c_in = c.as_instr();
      if (c_in->instr_type == instr->instr_type &&
          c_in->subtype == instr->subtype) {
        for (auto arg : c_in->args) {
          red_worklist.push_back(arg);
        }
      } else {
        red_args.push_back(c);
      }
    } else if (c.is_constant() && c.as_constant()->is_int()) {
      const auto cv = c.as_constant()->as_apint_resized(red_width);
      if (is_and) {
        constval &= cv;
      } else {
        constval |= cv;
      }
    } else {
      red_args.push_back(c);
    }
  }
  size_t n_dupls = 0;
  for (size_t i0 = red_args.size(); i0 > 0; i0--) {
    for (size_t i1 = red_args.size(); i1 > i0; i1--) {
      if (red_args[i0 - 1] == red_args[i1 - 1]) {
        red_args.erase(red_args.begin() + static_cast<i64>(i1) - 1);
        n_dupls++;
        break;
      }
    }
  }
  if (red_args.size() <= 3 || n_dupls < 2) {
    return false;
  }
  fir::Builder b{instr};
  auto red_v = fir::ValueR{ctx->get_constant_int(constval)};
  for (size_t i = 0; i < red_args.size(); i++) {
    red_v =
        b.build_binary_op(red_v, red_args[i],
                          static_cast<fir::BinaryInstrSubType>(instr->subtype));
    push_instr(worklist, red_v);
  }
  push_all_uses(worklist, instr);
  instr->replace_all_uses(red_v);
  instr.destroy();
  return true;
}

// A tree of add, sub, mul by constant and shl by constant as
// sum(leaf * coefficient) + constant (mod 2^bw). Equal leaves merge and zero
// coefficients vanish, so (a + m) - (b + m) is a - b.
struct LinearForm {
  TVec<std::pair<fir::ValueR, APInt>> terms;
  APInt constant;
  TVec<fir::Instr> nodes;
  bool too_big = false;
  size_t n_leaf_uses = 0;
  size_t n_const_uses = 0;
};

constexpr size_t MaxLinearNodes = 64;

// With wide set the tree also looks through trunc, zext / sext and low bit
// masks into wider values, the sum is mod 2^bw. Wide leaves are truncated when
// the sum is built.
void flatten_linear(LinearForm &lf, fir::ValueR v, const APInt &coef,
                    fir::TypeR ty, bool wide = false) {
  const u32 bw = ty->get_bitwidth();
  if (v.is_constant() && v.as_constant()->is_int()) {
    lf.constant += coef * v.as_constant()->as_apint_resized(bw);
    lf.n_const_uses++;
    return;
  }
  const auto vty = v.get_type();
  const bool fits =
      vty == ty || (wide && vty->is_int() && vty->get_bitwidth() > bw);
  if (v.is_instr() && fits) {
    auto in = v.as_instr();
    if (wide) {
      fir::ValueR inner = in->args[0];
      bool look = false;
      if (in->is(fir::InstrType::ITrunc)) {
        look = true;
      } else if (in->is_ext()) {
        look = inner.get_type()->is_int() &&
               inner.get_type()->get_bitwidth() >= bw;
      } else if (in->is(fir::BinaryInstrSubType::And) &&
                 in->args[1].is_constant_int()) {
        const auto m = in->args[1].as_constant()->as_apint_resized(bw);
        look = m.is_all_ones();
      }
      if (look) {
        if (lf.nodes.size() >= MaxLinearNodes) {
          lf.too_big = true;
          return;
        }
        if (std::find(lf.nodes.begin(), lf.nodes.end(), in) == lf.nodes.end()) {
          lf.nodes.push_back(in);
        }
        flatten_linear(lf, inner, coef, ty, wide);
        return;
      }
    }
    if (in->is(fir::InstrType::BinaryInstr)) {
      using ST = fir::BinaryInstrSubType;
      const auto st = static_cast<ST>(in->subtype);
      bool has_scale = false;
      fir::ValueR scaled = in->args[0];
      APInt scale = APInt::zero(bw);
      if (st == ST::IntMul || st == ST::Shl) {
        const auto &c = in->args[1];
        if (c.is_constant() && c.as_constant()->is_int()) {
          has_scale = true;
          scale = c.as_constant()->as_apint_resized(bw);
          if (st == ST::Shl) {
            const u32 w = vty->get_bitwidth();
            const auto amt = c.as_constant()->as_apint_resized(w);
            if (amt.ucmp(APInt::from_u64(w, w)) >= 0) {
              has_scale = false;
            } else if (amt.ucmp(APInt::from_u64(w, bw)) >= 0) {
              scale = APInt::zero(bw);
            } else {
              scale =
                  APInt::from_u64(bw, 1).shl(static_cast<u32>(amt.to_u64()));
            }
          }
        }
      }
      if (st == ST::IntAdd || st == ST::IntSub || has_scale) {
        if (lf.nodes.size() >= MaxLinearNodes) {
          lf.too_big = true;
          return;
        }
        if (std::find(lf.nodes.begin(), lf.nodes.end(), in) == lf.nodes.end()) {
          lf.nodes.push_back(in);
        }
        if (has_scale) {
          flatten_linear(lf, scaled, coef * scale, ty, wide);
        } else {
          flatten_linear(lf, in->args[0], coef, ty, wide);
          flatten_linear(lf, in->args[1], st == ST::IntSub ? -coef : coef, ty,
                         wide);
        }
        return;
      }
    }
  }
  lf.n_leaf_uses++;
  for (auto &[leaf, c] : lf.terms) {
    if (leaf == v) {
      c += coef;
      return;
    }
  }
  lf.terms.emplace_back(v, coef);
}

// The magnitude all coefficients share, 1 if none. Not with a constant, (x + c)
// * k is distributed over the add elsewhere.
template <typename Terms>
APInt common_factor(const Terms &terms, const APInt &constant, u32 bw) {
  const auto one = APInt::from_u64(bw, 1);
  if (terms.size() < 2) {
    return one;
  }
  auto magnitude = [](const APInt &c) { return c.is_neg() ? -c : c; };
  const APInt common = magnitude(terms[0].second);
  for (const auto &[leaf, c] : terms) {
    if (magnitude(c).ucmp(common) != 0) {
      return one;
    }
  }
  return constant.is_zero() ? common : one;
}

// Builds the sum, or only counts the instructions it needs if b is null.
fir::ValueR emit_linear(const LinearForm &lf, fir::Instr root, fir::Builder *b,
                        fir::Context &ctx, WorkList &worklist, u32 bw,
                        size_t &n_ops) {
  n_ops = 0;
  // new instructions go right behind their latest operand, so the partial
  // sums stay where the original chain had them
  auto place = [&](fir::ValueR x, fir::ValueR y) {
    if (b == nullptr) {
      return;
    }
    auto bb = root->get_parent();
    fir::Instr latest = root;
    u64 latest_pos = bb->get_instr_id(root);
    bool found = false;
    for (auto v : {x, y}) {
      if (v.is_instr() && v.as_instr()->get_parent() == bb) {
        const u64 pos = bb->get_instr_id(v.as_instr());
        if (!found || pos > latest_pos) {
          latest = v.as_instr();
          latest_pos = pos;
          found = true;
        }
      }
    }
    if (found) {
      b->after(latest);
    } else {
      b->before(root);
    }
  };
  auto note = [&](fir::ValueR v) {
    n_ops++;
    if (b != nullptr && v.is_instr()) {
      push_instr(worklist, v);
    }
    return v;
  };
  auto constant = [&](const APInt &c) {
    return fir::ValueR{ctx->get_constant_int(c)};
  };
  auto scaled = [&](fir::ValueR leaf, const APInt &k) {
    if (k.is_one()) {
      return leaf;
    }
    const auto kc = constant(k);
    place(leaf, kc);
    return note(b != nullptr ? b->build_int_mul(leaf, kc) : leaf);
  };
  const bool has_pos =
      std::any_of(lf.terms.begin(), lf.terms.end(),
                  [](const auto &t) { return !t.second.is_neg(); });
  fir::ValueR acc = constant(APInt::zero(bw));
  bool have_acc = false;
  auto add_term = [&](fir::ValueR leaf, const APInt &c, bool subtract) {
    if (!have_acc) {
      if (c.is_all_ones()) {
        const auto zero = constant(APInt::zero(bw));
        place(leaf, zero);
        acc = note(b != nullptr ? b->build_int_sub(zero, leaf) : acc);
      } else {
        acc = scaled(leaf, c);
      }
      have_acc = true;
    } else if (subtract) {
      const auto t = scaled(leaf, -c);
      place(acc, t);
      acc = note(b != nullptr ? b->build_int_sub(acc, t) : acc);
    } else {
      const auto t = scaled(leaf, c);
      place(acc, t);
      acc = note(b != nullptr ? b->build_int_add(acc, t) : acc);
    }
  };
  // arguments of the block go last, a loop carried value is then acc + rest
  auto carried = [&](fir::ValueR v) {
    return v.is_bb_arg() && v.as_bb_arg()->get_parent() == root->get_parent();
  };
  auto terms = lf.terms;
  for (auto &[leaf, c] : terms) {
    if (leaf.get_type()->get_bitwidth() != bw) {
      n_ops++;
      if (b != nullptr) {
        b->before(root);
        leaf = b->build_itrunc(leaf, ctx->get_int_type(static_cast<u16>(bw)));
        push_instr(worklist, leaf);
      }
    }
  }
  // 8a - 8b is built as (a - b) * 8
  const APInt common = common_factor(terms, lf.constant, bw);
  if (!common.is_one()) {
    for (auto &[leaf, c] : terms) {
      c = c.is_neg() ? -APInt::from_u64(bw, 1) : APInt::from_u64(bw, 1);
    }
  }
  if (b != nullptr) {
    auto bb = root->get_parent();
    auto pos_of = [&](fir::ValueR v) -> i64 {
      if (carried(v)) {
        return std::numeric_limits<i64>::max();
      }
      return v.is_instr() && v.as_instr()->get_parent() == bb
                 ? static_cast<i64>(bb->get_instr_id(v.as_instr()))
                 : -1;
    };
    std::stable_sort(terms.begin(), terms.end(),
                     [&](const auto &x, const auto &y) {
                       return pos_of(x.first) < pos_of(y.first);
                     });
  }
  // only if one of them is added, else the sum would start with a negation
  const bool args_last = std::any_of(
      terms.begin(), terms.end(),
      [&](const auto &t) { return !carried(t.first) && !t.second.is_neg(); });
  auto emit_group = [&](bool args) {
    for (const auto &[leaf, c] : terms) {
      if (!c.is_neg() && (!args_last || carried(leaf) == args)) {
        add_term(leaf, c, false);
      }
    }
    for (const auto &[leaf, c] : terms) {
      if (c.is_neg() && (!args_last || carried(leaf) == args)) {
        // the most negative number is its own negation
        add_term(leaf, c, has_pos && !(-c).is_neg());
      }
    }
  };
  emit_group(false);
  if (args_last) {
    emit_group(true);
  }
  if (!have_acc) {
    return constant(lf.constant);
  }
  if (!lf.constant.is_zero()) {
    const bool sub_const = lf.constant.is_neg() && !(-lf.constant).is_neg();
    const auto cc = constant(sub_const ? -lf.constant : lf.constant);
    place(acc, cc);
    if (sub_const) {
      acc = note(b != nullptr ? b->build_int_sub(acc, cc) : acc);
    } else {
      acc = note(b != nullptr ? b->build_int_add(acc, cc) : acc);
    }
  }
  if (!common.is_one()) {
    const auto k = constant(common);
    place(acc, k);
    acc = note(b != nullptr ? b->build_int_mul(acc, k) : acc);
  }
  return acc;
}

bool simplify_linear(fir::Instr instr, fir::Context &ctx, WorkList &worklist) {
  if (!instr->is(fir::InstrType::BinaryInstr) ||
      (instr->subtype != static_cast<u32>(fir::BinaryInstrSubType::IntAdd) &&
       instr->subtype != static_cast<u32>(fir::BinaryInstrSubType::IntSub))) {
    return false;
  }
  const auto ty = instr->result_type();
  if (!ty->is_int() || ty->get_bitwidth() < 2 || instr->uses.empty()) {
    return false;
  }
  const u32 bw = ty->get_bitwidth();
  LinearForm lf{.terms = {}, .constant = APInt::zero(bw), .nodes = {}};
  flatten_linear(lf, instr.result(), APInt::from_u64(bw, 1), ty, true);
  if (lf.too_big || lf.nodes.size() < 2) {
    return false;
  }
  std::erase_if(lf.terms, [](const auto &t) { return t.second.is_zero(); });
  // moving a loop carried value to the last add is worth a rebuild of the
  // same size, the vectorizer needs acc + rest
  bool carried_first = false;
  if (lf.constant.is_zero() && lf.terms.size() >= 3) {
    size_t n_carried = 0;
    bool in_root = false;
    bool other_added = false;
    for (const auto &[leaf, c] : lf.terms) {
      // a wider argument is truncated first, so it is never the last operand
      if (leaf.is_bb_arg() &&
          leaf.as_bb_arg()->get_parent() == instr->get_parent() &&
          leaf.get_type() == ty) {
        n_carried++;
        in_root = instr->args[0] == leaf || instr->args[1] == leaf;
        if (!c.is_one()) {
          n_carried += 2;
        }
      } else if (!c.is_neg()) {
        other_added = true;
      }
    }
    carried_first = n_carried == 1 && !in_root && other_added;
  }
  // a lone constant is left to the identity rules (x + 0)
  if (!carried_first && lf.terms.size() == lf.n_leaf_uses &&
      lf.n_const_uses < 2 &&
      common_factor(lf.terms, lf.constant, bw).is_one()) {
    return false;
  }

  // instructions of the tree that die with the root
  TVec<fir::Instr> dead = lf.nodes;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 1; i < dead.size(); i++) {
      bool alive = false;
      for (const auto &u : dead[i]->uses) {
        if (u.user != instr &&
            std::find(dead.begin(), dead.end(), u.user) == dead.end()) {
          alive = true;
          break;
        }
      }
      if (alive) {
        dead.erase(dead.begin() + static_cast<i64>(i));
        changed = true;
        break;
      }
    }
  }

  size_t n_ops = 0;
  emit_linear(lf, instr, nullptr, ctx, worklist, bw, n_ops);
  if (n_ops > dead.size() || (n_ops == dead.size() && !carried_first)) {
    return false;
  }
  fir::Builder b{instr};
  // one leaf times a constant out of nodes that all do not wrap signed is the
  // exact product, so the multiply does not wrap either (the most negative
  // coefficient is left out, a product with it can wrap for the leaf -1)
  const bool exact_product =
      lf.terms.size() == 1 && lf.constant.is_zero() &&
      !lf.terms[0].second.is_zero() &&
      -lf.terms[0].second != lf.terms[0].second &&
      std::all_of(lf.nodes.begin(), lf.nodes.end(), [](fir::Instr n) {
        using ST = fir::BinaryInstrSubType;
        return n->is(fir::InstrType::BinaryInstr) && n->NSW &&
               (n->is(ST::IntAdd) || n->is(ST::IntSub) || n->is(ST::IntMul) ||
                n->is(ST::Shl));
      });
  auto res = emit_linear(lf, instr, &b, ctx, worklist, bw, n_ops);
  if (exact_product && res.is_instr() &&
      res.as_instr()->is(fir::BinaryInstrSubType::IntMul)) {
    res.as_instr()->NSW = true;
  }
  push_all_uses(worklist, instr);
  instr->replace_all_uses(res);
  instr.destroy();
  return true;
}

}  // namespace

// a == b and a != b of two linear forms is lhs - rhs == 0 (mod 2^bw), so what
// cancels between the sides vanishes and each side keeps only its own terms.
bool simplify_linear_cmp(fir::Instr instr, fir::Context &ctx,
                         WorkList &worklist) {
  using fir::ICmpInstrSubType;
  const auto cmp = static_cast<ICmpInstrSubType>(instr->subtype);
  if (!instr->is(fir::InstrType::ICmp) ||
      (cmp != ICmpInstrSubType::EQ && cmp != ICmpInstrSubType::NE)) {
    return false;
  }
  const auto ty = instr->args[0].get_type();
  if (!ty->is_int() || ty->get_bitwidth() < 2 ||
      instr->args[1].get_type() != ty) {
    return false;
  }
  const u32 bw = ty->get_bitwidth();
  LinearForm lf{.terms = {}, .constant = APInt::zero(bw), .nodes = {}};
  flatten_linear(lf, instr->args[0], APInt::from_u64(bw, 1), ty);
  flatten_linear(lf, instr->args[1], -APInt::from_u64(bw, 1), ty);
  if (lf.too_big || lf.nodes.empty()) {
    return false;
  }
  std::erase_if(lf.terms, [](const auto &t) { return t.second.is_zero(); });
  // a value has to merge or cancel, only folding constants would move the
  // adds around (a loop bound into the loop) without removing anything
  if (lf.terms.size() == lf.n_leaf_uses) {
    return false;
  }

  // positive terms stay on the left, negative ones move to the right
  LinearForm left{.terms = {}, .constant = APInt::zero(bw), .nodes = {}};
  LinearForm right{.terms = {}, .constant = APInt::zero(bw), .nodes = {}};
  for (const auto &[leaf, c] : lf.terms) {
    if (c.is_neg()) {
      right.terms.emplace_back(leaf, -c);
    } else {
      left.terms.emplace_back(leaf, c);
    }
  }
  (lf.constant.is_neg() ? right : left).constant =
      lf.constant.is_neg() ? -lf.constant : lf.constant;

  // The old sums may live on for other users until those are simplified too,
  // so only trade them for a strictly smaller expression.
  size_t n_left = 0;
  size_t n_right = 0;
  emit_linear(left, instr, nullptr, ctx, worklist, bw, n_left);
  emit_linear(right, instr, nullptr, ctx, worklist, bw, n_right);
  if (n_left + n_right >= lf.nodes.size()) {
    return false;
  }
  fir::Builder b{instr};
  const auto l = emit_linear(left, instr, &b, ctx, worklist, bw, n_left);
  const auto r = emit_linear(right, instr, &b, ctx, worklist, bw, n_right);
  b.before(instr);
  const auto res = b.build_int_cmp(l, r, cmp);
  push_instr(worklist, res);
  push_all_uses(worklist, instr);
  instr->replace_all_uses(res);
  instr.destroy();
  return true;
}

namespace {
void promote_constant_type(fir::Context &ctx, fir::Instr instr, u32 arg_id,
                           fir::TypeR target_ty) {
  ASSERT(instr->args[arg_id].is_constant());
  auto target_arg = instr->args[arg_id].as_constant();
  switch (target_arg->ty) {
    case fir::ConstantType::PoisonValue:
      instr->args[arg_id] = fir::ValueR{ctx->get_poisson_value(target_ty)};
      return;
    case fir::ConstantType::IntValue:
      if (target_ty->is_int() || target_ty->is_ptr()) {
        instr->args[arg_id] =
            fir::ValueR{ctx->intern_constant(fir::ConstantValue(
                target_arg->as_apint_resized(target_ty->get_bitwidth()),
                target_ty))};
      } else if (target_ty->is_float()) {
        auto width = target_ty->as_float();
        if (width == 32) {
          instr->args[arg_id] = fir::ValueR{ctx->get_constant_value(
              std::bit_cast<f32>(
                  static_cast<u32>(target_arg->as_apint().to_u64())),
              target_ty)};
        } else if (width == 64) {
          instr->args[arg_id] = fir::ValueR{ctx->get_constant_value(
              std::bit_cast<f64>(target_arg->as_apint().to_u64()), target_ty)};
        } else {
          TODO("UNREACH?");
        }
      }
      return;
    case fir::ConstantType::FloatValue:
      ASSERT(target_ty->is_float());
      instr->args[arg_id] = fir::ValueR{
          ctx->get_constant_value(target_arg->as_float(), target_ty)};
      return;
    case fir::ConstantType::NullPtr:
    case fir::ConstantType::GlobalPtr:
    case fir::ConstantType::FuncPtr:
      return;
    case fir::ConstantType::VectorValue:
      fmt::println("{:cd}  -> {:cd}", instr, target_ty);
      TODO("okak");
      break;
  }
}
// the all ones or zero mask of an i1 compare, as -zext(c) or sext(c)
fir::ValueR mask_of_icmp(fir::ValueR v) {
  if (!v.is_instr()) {
    return {};
  }
  auto m = v.as_instr();
  fir::ValueR cond;
  if (m->is(fir::InstrType::SExt)) {
    cond = m->args[0];
  } else if (m->is(fir::BinaryInstrSubType::IntSub) &&
             m->args[0].is_constant_int() &&
             m->args[0].as_constant()->as_int_sat() == 0 &&
             m->args[1].is_instr() &&
             m->args[1].as_instr()->is(fir::InstrType::ZExt)) {
    cond = m->args[1].as_instr()->args[0];
  } else {
    return {};
  }
  if (!cond.is_instr() || !cond.as_instr()->is(fir::InstrType::ICmp)) {
    return {};
  }
  return cond;
}

// with c = a < b, b + ((a - b) & mask(c)) and b ^ ((a ^ b) & mask(c)) are
// select(c, a, b), a - ((a - b) & mask(c)) and a ^ ((a ^ b) & mask(c)) are
// select(c, b, a), which the select simplification turns into min / max
bool simplify_branchless_select(fir::Instr instr, WorkList &worklist) {
  const bool is_add = instr->is(fir::BinaryInstrSubType::IntAdd);
  const bool is_sub = instr->is(fir::BinaryInstrSubType::IntSub);
  const bool is_xor = instr->is(fir::BinaryInstrSubType::Xor);
  if (!is_add && !is_sub && !is_xor) {
    return false;
  }
  if (!instr->result_type()->is_int()) {
    return false;
  }
  // a sub only has the and as its second operand
  for (u32 bi = 0; bi < (is_sub ? 1U : 2U); bi++) {
    const auto base = instr->args[bi];
    if (!instr->args[1 - bi].is_instr()) {
      continue;
    }
    auto land = instr->args[1 - bi].as_instr();
    if (!land->is(fir::BinaryInstrSubType::And)) {
      continue;
    }
    for (u32 mi = 0; mi < 2; mi++) {
      const auto cmp_val = mask_of_icmp(land->args[mi]);
      if (cmp_val.is_invalid() || !land->args[1 - mi].is_instr()) {
        continue;
      }
      auto diff = land->args[1 - mi].as_instr();
      if (!diff->is(is_xor ? fir::BinaryInstrSubType::Xor
                           : fir::BinaryInstrSubType::IntSub)) {
        continue;
      }
      auto icmp = cmp_val.as_instr();
      const auto a = icmp->args[0];
      const auto b = icmp->args[1];
      if (a.get_type() != b.get_type() ||
          a.get_type() != instr->result_type()) {
        continue;
      }
      const bool diff_ok = diff->args[0] == a && diff->args[1] == b;
      const bool diff_ok_swapped =
          is_xor && diff->args[0] == b && diff->args[1] == a;
      if (!diff_ok && !diff_ok_swapped) {
        continue;
      }
      fir::ValueR if_true;
      fir::ValueR if_false;
      if (base == b && !is_sub) {
        if_true = a;
        if_false = b;
      } else if (base == a && !is_add) {
        if_true = b;
        if_false = a;
      } else {
        continue;
      }
      fir::Builder bld(instr);
      auto sel = bld.build_select(instr->result_type(), icmp.result(), if_true,
                                  if_false);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(sel);
      instr.destroy();
      return true;
    }
  }
  return false;
}
}  // namespace

// `normalized` is set when the instruction was edited in place (operands
// swapped, constant retyped) even if nothing else was simplified: that has to
// be reported as a change.
static bool simplify_binary_impl(fir::Instr instr, fir::BasicBlock /*bb*/,
                                 fir::Context &ctx, WorkList &worklist,
                                 AttributerManager &man, bool &normalized) {
  if (TRACY_DEBUG_INST_SIMPLIFY) {
    ZoneScopedN("SimplifyBinary");
  }
  // since both being constant would be handleded by constant folding we
  // just asume theres one and normalzie by putting it into the secodn arg
  if (instr->is_commutative()) {
    auto swap_const_back = instr->args[0].is_constant() &&
                           (!instr->args[0].as_constant()->is_global() &&
                            !instr->args[0].as_constant()->is_func());
    auto swap_bb_arg_back =
        instr->args[0].is_bb_arg() &&
        (!instr->args[1].is_constant() && !instr->args[1].is_bb_arg());
    // swap so global + dynamic global is always first
    auto swap_global_front = instr->args[1].is_constant() &&
                             (instr->args[1].as_constant()->is_global() ||
                              instr->args[1].as_constant()->is_func());
    if (swap_const_back || swap_bb_arg_back || swap_global_front) {
      swap_args(instr, 0, 1);
      normalized = true;
    }
  }
  if (instr->args[1].is_constant() &&
      instr->args[0].get_type() != instr->args[1].get_type()) {
    const auto const_before = instr->args[1];
    auto t1 = instr->args[0].get_type();
    auto t2 = instr->args[1].get_type();
    // skip converting integer constants to ptr type instead extend to same
    // sized integer
    if (t1->is_ptr() && t2->is_int()) {
      // the offset of a pointer operation stays an integer
      if (t1->get_bitwidth() != t2->get_bitwidth()) {
        promote_constant_type(ctx, instr, 1,
                              ctx->get_int_type(t1->get_bitwidth()));
      }
    } else if (t1->is_vec() && t2->is_vec()) {
      auto v1 = t1->as_vec();
      auto v2 = t2->as_vec();
      if (v1.member_number == v2.member_number && v1.bitwidth > v2.bitwidth) {
        promote_constant_type(ctx, instr, 1,
                              ctx->get_int_type(t1->get_bitwidth()));
      } else if (v1.member_number == v2.member_number &&
                 v1.bitwidth == v2.bitwidth && v1.type != v2.type) {
        TODO("impl");
      }
    } else {
      promote_constant_type(ctx, instr, 1, instr->args[0].get_type());
    }
    // constants of different types may compare equal, look at the type too
    normalized |= instr->args[1] != const_before ||
                  instr->args[1].get_type() != const_before.get_type();
  }

  const fir::ConstantValue *c0_val = nullptr;
  const fir::ConstantValue *c1_val = nullptr;
  if (instr->args[0].is_constant()) {
    c0_val = instr->args[0].as_constant().get_raw_ptr();
  }
  if (instr->args[1].is_constant()) {
    c1_val = instr->args[1].as_constant().get_raw_ptr();
  }
  const bool has_const = (c0_val != nullptr) || (c1_val != nullptr);
  const bool add_like = instr->is_add_like();

  if (add_like && instr->args[0].is_instr()) {
    auto inner = instr->args[0].as_instr();
    // ptradd(ptradd(p, c1), c2) -> ptradd(p, c1 + c2)
    if (instr->is(fir::BinaryInstrSubType::PtrAdd) &&
        inner->is(fir::BinaryInstrSubType::PtrAdd) &&
        inner->args[1].is_constant_int() && instr->args[1].is_constant_int()) {
      const auto bw = inner->args[1].get_type()->get_bitwidth();
      const auto sum = inner->args[1].as_constant()->as_apint_resized(bw) +
                       instr->args[1].as_constant()->as_apint_resized(bw);
      fir::Builder b(instr);
      auto res = b.build_binary_op(inner->args[0],
                                   fir::ValueR{ctx->get_constant_int(sum)},
                                   fir::BinaryInstrSubType::PtrAdd);
      auto resi = res.as_instr();
      resi->NUW = instr->NUW && inner->NUW;
      resi->NSW = instr->NSW && inner->NSW;
      resi->InBounds = instr->InBounds && inner->InBounds;
      push_instr(worklist, res);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
    // (x + c) - c is x, the result only loses possible poison so no flags
    // needed
    if (inner->subtype == instr->subtype && inner->is(instr->instr_type) &&
        inner->args[1].is_constant_int() && instr->args[1].is_constant_int() &&
        inner->args[1].as_constant()->as_apint_resized(
            inner->result_type()->get_bitwidth()) ==
            -instr->args[1].as_constant()->as_apint_resized(
                inner->result_type()->get_bitwidth())) {
      instr->replace_all_uses(inner->args[0]);
      instr.destroy();
      return true;
    }
    if (inner->is(fir::BinaryInstrSubType::IntAdd) &&
        inner->args[1] == instr->args[1]) {
      fir::Builder b(instr);
      auto c2 = int_const_like(ctx, inner->result_type(), 2);
      auto a1 = b.build_binary_op(c2, inner->args[1],
                                  fir::BinaryInstrSubType::IntMul);
      auto a1i = a1.as_instr();
      a1i->NUW = instr->NUW && inner->NUW;
      a1i->NSW = instr->NSW && inner->NSW;
      auto res = b.build_binary_op(inner->args[0], a1,
                                   fir::BinaryInstrSubType::IntAdd);
      auto resi = res.as_instr();
      resi->NUW = instr->NUW && inner->NUW;
      resi->NSW = instr->NSW && inner->NSW;
      push_instr(worklist, a1);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      ASSERT(instr->result_type()->get_bitwidth() ==
             res.get_type()->get_bitwidth());
      instr.destroy();
      return true;
    }
    // if we got add(add(i1, c), i2) -> add(add(i1, i2), c)
    if (inner->is(fir::BinaryInstrSubType::IntAdd) &&
        inner->args[1].is_constant() && !instr->args[1].is_constant()) {
      fir::Builder b(instr);
      auto a1 = b.build_binary_op(inner->args[0], instr->args[1],
                                  fir::BinaryInstrSubType::IntAdd);
      auto a1i = a1.as_instr();
      a1i->NUW = instr->NUW && inner->NUW;
      a1i->NSW = instr->NSW && inner->NSW;
      auto res = b.build_binary_op(a1, inner->args[1],
                                   fir::BinaryInstrSubType::IntAdd);
      auto resi = res.as_instr();
      resi->NUW = instr->NUW && inner->NUW;
      resi->NSW = instr->NSW && inner->NSW;
      push_instr(worklist, a1);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
    // if both inputs are broadcast first add then broadcast
    if (inner->is(fir::VectorISubType::Broadcast) &&
        instr->args[1].is_instr() &&
        instr->args[1].as_instr()->is(fir::VectorISubType::Broadcast)) {
      fir::Builder b(instr);
      auto a1 =
          b.build_binary_op(inner->args[0], instr->args[1].as_instr()->args[0],
                            fir::BinaryInstrSubType::IntAdd);
      auto a1i = a1.as_instr();
      a1i->NUW = instr->NUW && inner->NUW;
      a1i->NSW = instr->NSW && inner->NSW;
      auto res = b.build_vector_op(a1, instr.result_type(),
                                   fir::VectorISubType::Broadcast);
      auto resi = res.as_instr();
      resi->NUW = instr->NUW && inner->NUW;
      resi->NSW = instr->NSW && inner->NSW;
      push_instr(worklist, a1);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
    if (inner->is(fir::BinaryInstrSubType::IntAdd) &&
        inner->args[0] == instr->args[1]) {
      fir::Builder b(instr);
      auto c2 = int_const_like(ctx, inner->result_type(), 2);
      auto a1 = b.build_binary_op(c2, inner->args[0],
                                  fir::BinaryInstrSubType::IntMul);
      auto a1i = a1.as_instr();
      a1i->NUW = instr->NUW && inner->NUW;
      a1i->NSW = instr->NSW && inner->NSW;
      auto res = b.build_binary_op(inner->args[1], a1,
                                   fir::BinaryInstrSubType::IntAdd);
      auto resi = res.as_instr();
      resi->NUW = instr->NUW && inner->NUW;
      resi->NSW = instr->NSW && inner->NSW;
      push_instr(worklist, a1);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
    if (inner->is(fir::BinaryInstrSubType::IntMul) &&
        inner->args[1].is_constant_int() && inner->args[0] == instr->args[1]) {
      fir::Builder b(instr);
      const u32 inner_bw = inner->result_type()->get_bitwidth();
      auto c2 = fir::ValueR{ctx->get_constant_int(
          inner->args[1].as_constant()->as_apint_resized(inner_bw) +
          APInt(inner_bw, u64{1}))};
      auto res = b.build_binary_op(inner->args[0], c2,
                                   fir::BinaryInstrSubType::IntMul);
      push_instr(worklist, res);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
  }

  // (x * c) / c is x when the multiply does not wrap
  if ((instr->is(fir::BinaryInstrSubType::IntSDiv) ||
       instr->is(fir::BinaryInstrSubType::IntUDiv)) &&
      instr->args[1].is_constant_int() && instr->args[0].is_instr()) {
    auto mul = instr->args[0].as_instr();
    const bool is_signed = instr->is(fir::BinaryInstrSubType::IntSDiv);
    if (mul->is(fir::BinaryInstrSubType::IntMul) &&
        (is_signed ? mul->NSW : mul->NUW) && mul->args[1].is_constant_int() &&
        mul->args[1] == instr->args[1] && !instr->args[1].is_constant_int(0)) {
      push_all_uses(worklist, instr);
      instr->replace_all_uses(mul->args[0]);
      instr.destroy();
      return true;
    }
  }

  // x >>s c on i64 where x fits 32 bits and only a narrow result is used is
  // done in 32 bits, the multiplies feeding it become 32 bit too
  if (instr->is(fir::BinaryInstrSubType::AShr) &&
      instr->result_type()->is_int() &&
      instr->result_type()->get_bitwidth() == 64 &&
      instr->args[1].is_constant_int() && instr->args[0].is_instr() &&
      instr->args[1].as_constant()->as_apint_resized(64).ult(
          APInt(64, u64{32})) &&
      num_sign_bits(instr->args[0]) >= 33 && instr->get_n_uses() > 0) {
    bool only_narrow_users = true;
    for (auto &use : *instr.result().get_uses()) {
      only_narrow_users &= use.user->is(fir::InstrType::ITrunc) &&
                           use.user.result_type()->get_bitwidth() <= 32;
    }
    if (only_narrow_users) {
      fir::Builder b{instr};
      auto i32 = ctx->get_int_type(32);
      auto narrow = b.build_itrunc(instr->args[0], i32);
      auto amount = fir::ValueR{ctx->get_constant_int(
          instr->args[1].as_constant()->as_apint_resized(32))};
      auto shifted = b.build_ashr(narrow, amount);
      auto res = b.build_sext(shifted, instr.result_type());
      push_instr(worklist, narrow);
      push_instr(worklist, shifted);
      push_instr(worklist, res);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
  }

  // (x * 2^k) >>s k is x when the multiply does not wrap
  if (instr->is(fir::BinaryInstrSubType::AShr) &&
      instr->args[1].is_constant_int() && instr->args[0].is_instr()) {
    const u32 w = instr->result_type()->get_bitwidth();
    const u64 k = instr->args[1].as_constant()->as_apint_resized(w).to_u64();
    auto mul = instr->args[0].as_instr();
    if (k > 0 && k < w && mul->is(fir::BinaryInstrSubType::IntMul) &&
        mul->NSW && mul->args[1].is_constant_int() &&
        mul->args[1].as_constant()->as_apint_resized(w) ==
            APInt(w, u64{1}).shl(static_cast<u32>(k))) {
      push_all_uses(worklist, instr);
      instr->replace_all_uses(mul->args[0]);
      instr.destroy();
      return true;
    }
  }

  // the lowered signed division (m + ((m >>s w-1) >>u w-k)) >>s k of
  // m = x * 2^k with nsw is x
  if (instr->is(fir::BinaryInstrSubType::AShr) &&
      instr->args[1].is_constant_int() && instr->args[0].is_instr()) {
    const u32 w = instr->result_type()->get_bitwidth();
    const u64 k = instr->args[1].as_constant()->as_apint_resized(w).to_u64();
    auto add = instr->args[0].as_instr();
    if (k > 0 && k < w && add->is(fir::BinaryInstrSubType::IntAdd)) {
      for (size_t side = 0; side < 2; side++) {
        const auto m = add->args[side];
        const auto bias = add->args[1 - side];
        if (!m.is_instr() || !bias.is_instr() ||
            !bias.as_instr()->is(fir::BinaryInstrSubType::Shr)) {
          continue;
        }
        auto sh = bias.as_instr();
        if (!sh->args[1].is_constant_int() || !sh->args[0].is_instr() ||
            sh->args[1].as_constant()->as_apint_resized(w).to_u64() != w - k) {
          continue;
        }
        auto sign = sh->args[0].as_instr();
        if (!sign->is(fir::BinaryInstrSubType::AShr) || sign->args[0] != m ||
            !sign->args[1].is_constant_int()) {
          continue;
        }
        auto mul = m.as_instr();
        if (!mul->is(fir::BinaryInstrSubType::IntMul) || !mul->NSW ||
            !mul->args[1].is_constant_int() ||
            mul->args[1].as_constant()->as_apint_resized(w) !=
                APInt(w, u64{1}).shl(static_cast<u32>(k))) {
          continue;
        }
        push_all_uses(worklist, instr);
        instr->replace_all_uses(mul->args[0]);
        instr.destroy();
        return true;
      }
    }
  }

  if (has_const) {
    // (x &|^<<>> constant1) &|^<<>> constant2
    // x &|^<<>> (constant1 &|^<<>> constant2)
    // ONLY if the operator matches
    if ((instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::And) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::Or) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::Xor) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::Shl) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::Shr) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::IntMul) ||
         instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::IntSDiv) ||
         instr->subtype ==
             static_cast<u32>(fir::BinaryInstrSubType::IntUDiv)) &&
        instr->args[1].is_constant() && instr->args[0].is_instr()) {
      auto inner_add_sub = instr->args[0].as_instr();
      // the combined constant must not leave the type: shift amounts add up
      // to less than the width, divisors multiply without wrapping and are
      // not zero
      const auto combinable = [&](fir::Instr inner) {
        if (!instr->is(fir::BinaryInstrSubType::Shl) &&
            !instr->is(fir::BinaryInstrSubType::Shr) &&
            !instr->is(fir::BinaryInstrSubType::IntSDiv) &&
            !instr->is(fir::BinaryInstrSubType::IntUDiv)) {
          return true;
        }
        if (!inner->args[1].is_constant_int() ||
            !instr->args[1].is_constant_int()) {
          return false;
        }
        const u32 cbw = instr->result_type()->get_bitwidth();
        const APInt c1 = inner->args[1].as_constant()->as_apint_resized(cbw);
        const APInt c2 = instr->args[1].as_constant()->as_apint_resized(cbw);
        if (instr->is(fir::BinaryInstrSubType::Shl) ||
            instr->is(fir::BinaryInstrSubType::Shr)) {
          return (c1.zext(cbw + 1) + c2.zext(cbw + 1))
              .ult(APInt(cbw + 1, u64{cbw}));
        }
        if (c1.is_zero() || c2.is_zero()) {
          return false;
        }
        const bool is_signed = instr->is(fir::BinaryInstrSubType::IntSDiv);
        const APInt wide = is_signed ? c1.sext(2 * cbw) * c2.sext(2 * cbw)
                                     : c1.zext(2 * cbw) * c2.zext(2 * cbw);
        return (is_signed ? wide.trunc(cbw).sext(2 * cbw)
                          : wide.trunc(cbw).zext(2 * cbw)) == wide;
      };
      if (inner_add_sub->is(fir::InstrType::BinaryInstr) &&
          inner_add_sub->subtype == instr->subtype &&
          inner_add_sub->args[1].is_constant() && combinable(inner_add_sub)) {
        auto x = inner_add_sub->args[0];
        auto const1 = inner_add_sub->args[1];
        auto const2 = instr->args[1];
        fir::Builder b(instr);
        if (instr->is(fir::BinaryInstrSubType::IntMul)) {
          auto a1 = b.build_binary_op(const1, const2,
                                      fir::BinaryInstrSubType::IntMul);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::IntMul);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::IntSDiv)) {
          auto a1 = b.build_binary_op(const1, const2,
                                      fir::BinaryInstrSubType::IntMul);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::IntSDiv);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::IntUDiv)) {
          auto a1 = b.build_binary_op(const1, const2,
                                      fir::BinaryInstrSubType::IntMul);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::IntUDiv);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::And)) {
          auto a1 =
              b.build_binary_op(const1, const2, fir::BinaryInstrSubType::And);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::And);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::Or)) {
          auto a1 =
              b.build_binary_op(const1, const2, fir::BinaryInstrSubType::Or);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::Or);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::Xor)) {
          auto a1 =
              b.build_binary_op(const1, const2, fir::BinaryInstrSubType::Xor);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::Xor);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::Shl)) {
          auto a1 = b.build_int_add(const1, const2);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::Shl);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        } else if (instr->is(fir::BinaryInstrSubType::Shr)) {
          auto a1 = b.build_int_add(const1, const2);
          auto res = b.build_binary_op(x, a1, fir::BinaryInstrSubType::Shr);
          push_instr(worklist, a1);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
        }
        instr.destroy();
        return true;
      }
    }
    // (x +- constant1) +- constant2
    // x +- (constant1 +- constant2)
    // and
    // (x +- constant1) +- y
    // x +- y) +- constant1
    if (instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::IntAdd) &&
        instr->args[0] == instr->args[1]) {
      fir::Builder b(instr);
      auto res = b.build_int_mul(instr->args[0],
                                 int_const_like(ctx, instr->result_type(), 2));
      push_instr(worklist, res);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(res);
      instr.destroy();
      return true;
    }
    {
      if ((instr->subtype ==
               static_cast<u32>(fir::BinaryInstrSubType::IntAdd) ||
           instr->subtype ==
               static_cast<u32>(fir::BinaryInstrSubType::IntSub)) &&
          instr->args[0].is_instr()) {
        auto f = [&worklist, &instr](fir::Instr inner_add_sub, fir::ValueR v2) {
          if (inner_add_sub->is(fir::InstrType::BinaryInstr) &&
              (inner_add_sub->subtype ==
                   static_cast<u32>(fir::BinaryInstrSubType::IntAdd) ||
               inner_add_sub->subtype ==
                   static_cast<u32>(fir::BinaryInstrSubType::IntSub)) &&
              inner_add_sub->args[1].is_constant()) {
            fir::Builder b(instr);
            auto x = inner_add_sub->args[0];
            auto const1 = inner_add_sub->args[1];
            if (inner_add_sub->subtype ==
                    static_cast<u32>(fir::BinaryInstrSubType::IntAdd) &&
                instr->subtype ==
                    static_cast<u32>(fir::BinaryInstrSubType::IntAdd)) {
              fir::ValueR res;
              if (v2.is_constant()) {
                auto a1 = b.build_int_add(const1, v2);
                push_instr(worklist, a1);
                res = b.build_int_add(x, a1);
              } else {
                auto a1 = b.build_int_add(x, v2);
                push_instr(worklist, a1);
                res = b.build_int_add(a1, const1);
              }
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            } else if ((inner_add_sub->subtype ==
                            static_cast<u32>(fir::BinaryInstrSubType::IntSub) &&
                        instr->subtype ==
                            static_cast<u32>(
                                fir::BinaryInstrSubType::IntSub))) {
              // (x - c1) - v2 = x - (c1 + v2)
              fir::ValueR res;
              auto a1 = b.build_int_add(const1, v2);
              res = b.build_int_sub(x, a1);
              push_instr(worklist, a1);
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            } else if ((inner_add_sub->subtype ==
                            static_cast<u32>(fir::BinaryInstrSubType::IntAdd) &&
                        instr->subtype ==
                            static_cast<u32>(
                                fir::BinaryInstrSubType::IntSub))) {
              auto a1 = b.build_int_sub(const1, v2);
              auto res = b.build_int_add(x, a1);
              push_instr(worklist, a1);
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            } else if ((inner_add_sub->subtype ==
                            static_cast<u32>(fir::BinaryInstrSubType::IntSub) &&
                        instr->subtype ==
                            static_cast<u32>(
                                fir::BinaryInstrSubType::IntAdd))) {
              auto a1 = b.build_int_sub(v2, const1);
              auto res = b.build_int_add(x, a1);
              push_instr(worklist, a1);
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            } else {
              UNREACH();
            }
            instr.destroy();
            return true;
          }
          return false;
        };
        if (instr->args[0].is_instr()) {
          auto inner_add_sub = instr->args[0].as_instr();
          auto const2 = instr->args[1];
          if (f(inner_add_sub, const2)) {
            return true;
          }
        }
        // v2 - (x +- c1) is not (x +- c1) - v2, only valid for add
        if (instr->subtype ==
                static_cast<u32>(fir::BinaryInstrSubType::IntAdd) &&
            instr->args[1].is_instr()) {
          auto inner_add_sub = instr->args[1].as_instr();
          auto const2 = instr->args[0];
          if (f(inner_add_sub, const2)) {
            return true;
          }
        }
      }
    }
    // (x +- constant1) * constant2
    // (x*constant2 +- constant1*constant2)
    {
      if (instr->is(fir::BinaryInstrSubType::IntMul) &&
          instr->args[1].is_constant() && instr->args[0].is_instr()) {
        auto inner_add_sub = instr->args[0].as_instr();
        if (inner_add_sub->is(fir::InstrType::BinaryInstr) &&
            (inner_add_sub->subtype ==
                 static_cast<u32>(fir::BinaryInstrSubType::IntAdd) ||
             inner_add_sub->subtype ==
                 static_cast<u32>(fir::BinaryInstrSubType::IntSub) ||
             inner_add_sub->subtype ==
                 static_cast<u32>(fir::BinaryInstrSubType::IntMul)) &&
            inner_add_sub->args[1].is_constant()) {
          fir::Builder b(instr);
          auto const2 = instr->args[1];
          auto x = inner_add_sub->args[0];
          auto const1 = inner_add_sub->args[1];
          if (inner_add_sub->subtype ==
              static_cast<u32>(fir::BinaryInstrSubType::IntMul)) {
            auto a1 = b.build_int_mul(const1, const2);
            auto a2 = b.build_int_mul(x, a1);
            push_all_uses(worklist, instr);
            instr->replace_all_uses(a2);
          } else {
            auto a1 = b.build_int_mul(x, const2);
            auto a2 = b.build_int_mul(const1, const2);
            if (inner_add_sub->subtype ==
                static_cast<u32>(fir::BinaryInstrSubType::IntAdd)) {
              auto res = b.build_int_add(a1, a2);
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            } else {
              auto res = b.build_int_sub(a1, a2);
              push_all_uses(worklist, instr);
              instr->replace_all_uses(res);
            }
          }
          instr.destroy();
          return true;
        }
      }
      if ((instr->is(fir::BinaryInstrSubType::And) ||
           instr->is(fir::BinaryInstrSubType::Or)) &&
          instr->args[0].is_instr() && instr->args[1].is_instr()) {
        bool is_base_and = instr->is(fir::BinaryInstrSubType::And);
        auto inner1 = instr->args[0].as_instr();
        auto inner2 = instr->args[1].as_instr();
        if (((!is_base_and && inner1->is(fir::BinaryInstrSubType::And) &&
              inner2->is(fir::BinaryInstrSubType::And)) ||
             (is_base_and && inner1->is(fir::BinaryInstrSubType::Or) &&
              inner2->is(fir::BinaryInstrSubType::Or))) &&
            ((inner1->args[1].is_constant() && inner2->args[1].is_constant()) ||
             inner1->args[0] == inner2->args[0] ||
             inner1->args[1] == inner2->args[1])) {
          fir::Builder b(instr);
          auto i10 = inner1->args[0];
          auto i11 = inner1->args[1];
          auto i20 = inner2->args[0];
          auto i21 = inner2->args[1];
          auto first_op = is_base_and ? fir::BinaryInstrSubType::And
                                      : fir::BinaryInstrSubType::Or;
          auto fin_op = is_base_and ? fir::BinaryInstrSubType::Or
                                    : fir::BinaryInstrSubType::And;
          auto a1 = b.build_binary_op(i10, i20, first_op);
          auto a2 = b.build_binary_op(i11, i21, first_op);
          auto res = b.build_binary_op(a1, a2, fin_op);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
          instr.destroy();
          return true;
        }
      }
    }

    const auto *c_val = (c1_val != nullptr) ? c1_val : c0_val;
    const u32 c_idx = (c0_val != nullptr) ? 0 : 1;
    const u32 v_idx = (c1_val != nullptr) ? 0 : 1;
    // if (c_val->is_int() && c_val->get_type()->is_int() &&
    //     instr.get_type()->is_int() &&
    //     c_val->get_type()->get_bitwidth() !=
    //     instr.get_type()->get_bitwidth()) {
    //   instr->args[c_idx] = fir::ValueR{
    //       ctx->get_constant_value(c_val->as_int(), instr.get_type())};
    //   push_instr(worklist, instr);
    //   return true;
    // }

    // (x+c1) +y => (x+y)+c1
    if (instr->is(fir::BinaryInstrSubType::IntAdd) &&
        instr->args[v_idx].is_instr()) {
      auto sub = instr->args[v_idx].as_instr();
      if (sub->is(fir::BinaryInstrSubType::IntAdd) &&
          (sub->args[1].is_constant() &&
           sub->args[1].as_constant()->is_int())) {
        auto x = instr->args[1 - v_idx];
        auto y = sub->args[0];
        auto consti = sub->args[1];
        fir::Builder bb{instr};

        auto inter = bb.build_binary_op(x, y, fir::BinaryInstrSubType::IntAdd);
        auto res =
            bb.build_binary_op(inter, consti, fir::BinaryInstrSubType::IntAdd);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
    }
    if (instr->subtype == static_cast<u32>(fir::BinaryInstrSubType::Xor) &&
        c_val->is_int() && c_val->as_int_sat() == 1 &&
        instr->args[v_idx].is_instr()) {
      auto arg0 = instr->args[v_idx].as_instr();
      if (arg0->is(fir::InstrType::ZExt) &&
          arg0->args[0].get_type()->is_int() &&
          arg0->args[0].get_type()->as_int() == 1) {
        fir::Builder bu{instr};
        auto r = bu.build_unary_op(arg0->args[0], fir::UnaryInstrSubType::Not);
        auto res = bu.build_zext(r, arg0->result_type());
        push_instr(worklist, r);
        push_instr(worklist, res);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
    }

    // the zero extended bits are all shifted out
    if (instr->is(fir::BinaryInstrSubType::Shr) && instr->args[0].is_instr() &&
        instr->args[0].as_instr()->is(fir::InstrType::ZExt) &&
        instr->args[1].is_constant_int() &&
        instr->args[1].as_constant()->as_int_sat() >=
            instr->args[0].as_instr()->args[0].get_type()->get_bitwidth()) {
      auto zero = fir::ValueR{ctx->get_constant_value(0, instr->result_type())};
      push_all_uses(worklist, instr);
      instr->replace_all_uses(zero);
      instr.destroy();
      return true;
    }

    if ((instr->is(fir::BinaryInstrSubType::Shl) ||
         instr->is(fir::BinaryInstrSubType::Shr) ||
         instr->is(fir::BinaryInstrSubType::AShr)) &&
        instr->args[0].is_instr()) {
      auto argi = instr->args[0].as_instr();
      if (argi->is(fir::InstrType::BinaryInstr) &&
          argi->get_instr_subtype() == instr->get_instr_subtype() &&
          instr->args[1].is_constant_int() && argi->args[1].is_constant_int()) {
        // (x op a) op b is x op (a + b), an overshift gives 0 (-1 or 0 for
        // ashr)
        const u32 bw = instr->result_type()->get_bitwidth();
        const i128 a = argi->args[1].as_constant()->as_int_sat();
        const i128 b = instr->args[1].as_constant()->as_int_sat();
        if (a >= 0 && b >= 0 && a < bw && b < bw) {
          fir::Builder buh{instr};
          fir::ValueR res;
          if (a + b < bw) {
            res = buh.build_binary_op(argi->args[0],
                                      fir::ValueR{ctx->get_constant_value(
                                          a + b, instr->result_type())},
                                      static_cast<fir::BinaryInstrSubType>(
                                          instr->get_instr_subtype()));
          } else if (instr->is(fir::BinaryInstrSubType::AShr)) {
            res = buh.build_binary_op(argi->args[0],
                                      fir::ValueR{ctx->get_constant_value(
                                          bw - 1, instr->result_type())},
                                      fir::BinaryInstrSubType::AShr);
          } else {
            res = fir::ValueR{ctx->get_constant_value(0, instr->result_type())};
          }
          if (res.is_instr()) {
            push_instr(worklist, res);
          }
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
          instr.destroy();
          return true;
        }
      }
      if (instr->is(fir::BinaryInstrSubType::Shr) &&
          argi->is(fir::BinaryInstrSubType::Shl) &&
          instr->args[1].is_constant_int() && argi->args[1].is_constant_int()) {
        const u32 bw = instr->result_type()->get_bitwidth();
        const i128 shiftl_amount = argi->args[1].as_constant()->as_int_sat();
        const i128 shiftr_amount = instr->args[1].as_constant()->as_int_sat();
        if (shiftl_amount < 0 || shiftr_amount < 0 || shiftl_amount >= bw ||
            shiftr_amount >= bw) {
          return false;
        }
        fir::Builder buh{argi};
        fir::ValueR res;
        if (shiftl_amount == shiftr_amount) {
          // (x & ((1 << (bw - n)) - 1))
          res = buh.build_binary_op(
              argi->args[0],
              fir::ValueR{ctx->get_constant_int(
                  APInt::low_bits(bw, bw - static_cast<u32>(shiftr_amount)))},
              fir::BinaryInstrSubType::And);
        } else if (shiftl_amount > shiftr_amount) {
          // ((1 << (32-20)) -1) << 18
          auto new_shift = buh.build_binary_op(
              argi->args[0],
              fir::ValueR{ctx->get_constant_value(shiftl_amount - shiftr_amount,
                                                  instr->result_type())},
              fir::BinaryInstrSubType::Shl);
          res = buh.build_binary_op(
              new_shift,
              fir::ValueR{ctx->get_constant_int(
                  APInt::low_bits(bw, bw - static_cast<u32>(shiftl_amount))
                      .shl(static_cast<u32>(shiftl_amount - shiftr_amount)))},
              fir::BinaryInstrSubType::And);
        } else {
          auto net_rshift = shiftr_amount - shiftl_amount;

          auto rshift_instr =
              buh.build_binary_op(argi->args[0],
                                  fir::ValueR{ctx->get_constant_value(
                                      net_rshift, instr->result_type())},
                                  fir::BinaryInstrSubType::Shr);
          const APInt mask_val =
              APInt::low_bits(bw, bw - static_cast<u32>(shiftl_amount))
                  .lshr(static_cast<u32>(net_rshift));
          res = buh.build_binary_op(
              rshift_instr, fir::ValueR{ctx->get_constant_int(mask_val)},
              fir::BinaryInstrSubType::And);
        }
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
      if (instr->is(fir::BinaryInstrSubType::Shl) &&
          (argi->is(fir::BinaryInstrSubType::Shr) ||
           argi->is(fir::BinaryInstrSubType::AShr))) {
        if (instr->args[1].is_constant_int() &&
            instr->args[1] == argi->args[1]) {
          fir::Builder buh{argi};
          // (x & (-1 << n)) clears the low n bits
          const i128 shift_amount = instr->args[1].as_constant()->as_int_sat();
          const u32 bitwidth = instr->result_type()->get_bitwidth();
          if (shift_amount < 0 || shift_amount >= bitwidth) {
            return false;
          }
          auto res = buh.build_binary_op(
              argi->args[0],
              fir::ValueR{ctx->get_constant_int(APInt::high_bits(
                  bitwidth, bitwidth - static_cast<u32>(shift_amount)))},
              fir::BinaryInstrSubType::And);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
          instr.destroy();
          return true;
        }
        if (argi->is(fir::BinaryInstrSubType::Shr) &&
            instr->args[1].is_constant_int() &&
            argi->args[1].is_constant_int() &&
            instr->args[1] != argi->args[1]) {
          // (x >> a) << b is a single shift and a mask
          const i128 right = argi->args[1].as_constant()->as_int_sat();
          const i128 left = instr->args[1].as_constant()->as_int_sat();
          const u32 bitwidth = instr->result_type()->get_bitwidth();
          if (right >= 0 && left >= 0 && right < bitwidth && left < bitwidth) {
            fir::Builder buh{argi};
            const APInt mask =
                APInt::high_bits(bitwidth, bitwidth - static_cast<u32>(left));
            fir::ValueR shifted;
            if (left > right) {
              shifted =
                  buh.build_binary_op(argi->args[0],
                                      fir::ValueR{ctx->get_constant_value(
                                          left - right, instr->result_type())},
                                      fir::BinaryInstrSubType::Shl);
            } else {
              shifted =
                  buh.build_binary_op(argi->args[0],
                                      fir::ValueR{ctx->get_constant_value(
                                          right - left, instr->result_type())},
                                      fir::BinaryInstrSubType::Shr);
            }
            auto res = buh.build_binary_op(
                shifted, fir::ValueR{ctx->get_constant_int(mask)},
                fir::BinaryInstrSubType::And);
            push_instr(worklist, res);
            push_all_uses(worklist, instr);
            instr->replace_all_uses(res);
            instr.destroy();
            return true;
          }
        }
        if (instr->args[1].is_constant_int() &&
            argi->args[1].is_constant_int() &&
            argi->is(fir::BinaryInstrSubType::AShr)) {
          auto input = argi->args[0];
          auto rightI = argi->args[1].as_constant()->as_int_sat();
          auto leftI = instr->args[1].as_constant()->as_int_sat();
          const u32 bw = instr.result_type()->get_bitwidth();
          if (leftI >= rightI && rightI >= 0 && leftI < bw) {
            fir::Builder buh{argi};
            auto res = buh.build_binary_op(
                input,
                fir::ValueR{ctx->get_constant_int(
                    APInt::high_bits(bw, bw - static_cast<u32>(rightI)))},
                fir::BinaryInstrSubType::And);
            if (leftI != rightI) {
              res = buh.build_shl(
                  res,
                  fir::ValueR{ctx->get_constant_int(
                      leftI - rightI, instr.result_type()->get_bitwidth())});
            }
            return true;
          }
        }
      }
      // with other users the bitwise op would be duplicated
      if (argi->get_n_uses() == 1 && (argi->is(fir::BinaryInstrSubType::And) ||
                                      argi->is(fir::BinaryInstrSubType::Or) ||
                                      argi->is(fir::BinaryInstrSubType::Xor))) {
        fir::Builder buh{argi};
        fir::ValueR arg1Shift;
        fir::ValueR arg2Shift;
        arg1Shift = buh.build_binary_op(
            argi->args[0], instr->args[1],
            static_cast<fir::BinaryInstrSubType>(instr->get_instr_subtype()));
        arg2Shift = buh.build_binary_op(
            argi->args[1], instr->args[1],
            static_cast<fir::BinaryInstrSubType>(instr->get_instr_subtype()));
        auto res = buh.build_binary_op(
            arg1Shift, arg2Shift,
            static_cast<fir::BinaryInstrSubType>(argi->get_instr_subtype()));
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
    }

    if (c_val->is_float() &&
        instr->get_instr_subtype() ==
            static_cast<u32>(fir::BinaryInstrSubType::FloatMul)) {
      fir::Builder bb{instr};
      if (c_val->as_f64() == -1) {
        auto new_neg = bb.build_unary_op(instr->args[v_idx],
                                         fir::UnaryInstrSubType::FloatNeg);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(new_neg);
        instr.destroy();
        return true;
      }
      if (c_val->as_f64() == 1) {
        push_all_uses(worklist, instr);
        instr->replace_all_uses(instr->args[v_idx]);
        instr.destroy();
        return true;
      }
      if (c_val->as_f64() == 0 && ctx.config->optim.fltOpt.no_signed_zeros &&
          ctx.config->optim.fltOpt.no_infinites &&
          ctx.config->optim.fltOpt.no_nans) {
        push_all_uses(worklist, instr);
        instr->replace_all_uses(
            fir::ValueR{ctx->get_constant_value(0.0, c_val->get_type())});
        instr.destroy();
        return true;
      }
      if (c_val->as_f64() == 2) {
        fir::Builder buh{instr};
        auto res = buh.build_binary_op(instr->args[0], instr->args[0],
                                       fir::BinaryInstrSubType::FloatAdd);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
    }
    if (c_val->is_float() &&
        instr->get_instr_subtype() ==
            static_cast<u32>(fir::BinaryInstrSubType::FloatAdd)) {
      fir::Builder bb{instr};
      if (c_val->as_f64() == 0) {
        push_all_uses(worklist, instr);
        instr->replace_all_uses(instr->args[v_idx]);
        instr.destroy();
        return true;
      }
    }
    if (c_idx == 1 && c_val->is_int() &&
        (instr->is(fir::BinaryInstrSubType::IntSDiv) ||
         instr->is(fir::BinaryInstrSubType::IntUDiv) ||
         instr->is(fir::BinaryInstrSubType::IntSRem) ||
         instr->is(fir::BinaryInstrSubType::IntURem))) {
      const APInt val =
          c_val->as_apint_resized(instr->result_type()->get_bitwidth());
      // x sdiv -1 == 0 - x (INT_MIN sdiv -1 is UB so no wrap special case)
      if (instr->is(fir::BinaryInstrSubType::IntSDiv) && val.is_all_ones()) {
        fir::Builder bb{instr};
        auto zero =
            fir::ValueR{ctx->get_constant_value(0, instr->result_type())};
        auto neg = bb.build_binary_op(zero, instr->args[0],
                                      fir::BinaryInstrSubType::IntSub);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(neg);
        instr.destroy();
        return true;
      }
    }
    // division by a power of two is a shift, the signed one rounds towards
    // zero so negative dividends get 2^k - 1 added first
    if (c_idx == 1 && c_val->is_int() && instr->result_type()->is_int() &&
        (instr->is(fir::BinaryInstrSubType::IntSDiv) ||
         instr->is(fir::BinaryInstrSubType::IntUDiv))) {
      const u32 bw = instr->result_type()->get_bitwidth();
      const APInt val = c_val->as_apint_resized(bw);
      const bool is_signed = instr->is(fir::BinaryInstrSubType::IntSDiv);
      if (bw > 1 && val.is_pow2() && !val.is_one() &&
          !(is_signed && val.is_neg())) {
        const u32 k = val.log2();
        fir::Builder bb{instr};
        const auto shift = [&](u32 amount) {
          return fir::ValueR{ctx->get_constant_int(APInt(bw, u64{amount}))};
        };
        fir::ValueR x = instr->args[0];
        fir::ValueR res;
        if (!is_signed) {
          res = bb.build_lshr(x, shift(k));
          res.as_instr()->Exact = instr->Exact;
        } else if (instr->Exact) {
          res = bb.build_ashr(x, shift(k));
          res.as_instr()->Exact = true;
        } else {
          auto sign = bb.build_ashr(x, shift(bw - 1));
          auto bias = bb.build_lshr(sign, shift(bw - k));
          auto biased = bb.build_int_add(x, bias);
          res = bb.build_ashr(biased, shift(k));
        }
        push_all_uses(worklist, instr);
        instr->replace_all_uses(res);
        instr.destroy();
        return true;
      }
    }
    if (c_idx == 1 && c_val->is_int() &&
        instr->get_instr_subtype() ==
            static_cast<u32>(fir::BinaryInstrSubType::IntURem)) {
      const u32 bw = instr->result_type()->get_bitwidth();
      const APInt val = c_val->as_apint_resized(bw);
      if (val.is_pow2()) {
        fir::Builder bb{instr};
        auto new_res = bb.build_binary_op(
            instr->args[1 - c_idx],
            fir::ValueR{ctx->get_constant_int(val - APInt(bw, u64{1}))},
            fir::BinaryInstrSubType::And);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(new_res);
        instr.destroy();
        return true;
      }
    }
    if (c_val->is_int() && instr->get_instr_subtype() ==
                               static_cast<u32>(fir::BinaryInstrSubType::Xor)) {
      const APInt val =
          c_val->as_apint_resized(instr->result_type()->get_bitwidth());
      if (val.is_all_ones()) {
        fir::Builder bb{instr};
        auto new_res = bb.build_unary_op(instr->args[1 - c_idx],
                                         fir::UnaryInstrSubType::Not);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(new_res);
        instr.destroy();
        return true;
      }
    }
    if (c_val->is_int() && instr->is(fir::BinaryInstrSubType::And)) {
      auto other_val = instr->args[v_idx];
      if (other_val.is_instr()) {
        auto other_i = other_val.as_instr();
        // all bits of the zero extended source are kept
        if (other_i->is(fir::InstrType::ZExt) &&
            c_val->as_apint_resized(other_i->result_type()->get_bitwidth())
                .trunc(other_i->args[0].get_type()->get_bitwidth())
                .is_all_ones()) {
          push_all_uses(worklist, instr);
          instr->replace_all_uses(other_i.result());
          instr.destroy();
          return true;
        }
      }
    }
    if (c_val->is_int() &&
        instr->get_instr_subtype() ==
            static_cast<u32>(fir::BinaryInstrSubType::IntMul)) {
      const APInt c_vali =
          c_val->as_apint_resized(instr->result_type()->get_bitwidth());
      if (instr->args[v_idx].is_instr()) {
        auto v_i = instr->args[v_idx].as_instr();
        // (x udiv 2^n) * 2^n == x & -2^n. Not valid for sdiv, it rounds
        // towards zero ((-1 sdiv 8) * 8 == 0 but -1 & -8 == -8) and we have no
        // exact flag.
        if (c_vali.is_pow2() && v_i->is(fir::InstrType::BinaryInstr) &&
            v_i->is(fir::BinaryInstrSubType::IntUDiv) &&
            v_i->args[1].is_constant() &&
            v_i->args[1].as_constant()->eql(*c_val)) {
          fir::Builder b{instr};

          auto magic_constant = ctx->get_constant_int(-c_vali);
          auto res =
              b.build_binary_op(v_i->args[0], fir::ValueR{magic_constant},
                                fir::BinaryInstrSubType::And);
          push_all_uses(worklist, instr);
          instr->replace_all_uses(res);
          instr.destroy();
          return true;
        }
      }
    }
    if (c_val->is_int() && instr->is(fir::BinaryInstrSubType::IntAdd)) {
      if (instr->args[0].is_instr() && c1_val->get_type()->is_int()) {
        ASSERT(c0_val == nullptr);
        auto a0 = instr->args[0].as_instr();
        if (a0->is(fir::InstrType::BinaryInstr) && a0->args[1].is_constant() &&
            a0->args[1].as_constant()->is_int()) {
          const APInt sec_constant = a0->args[1].as_constant()->as_apint();
          // fmt::println("{}", instr);
          // FIXME: fix potential issue with overflow
          auto biggest_bitwidth =
              std::max(a0->args[1].get_type()->get_bitwidth(),
                       c1_val->get_type()->get_bitwidth());

          switch (static_cast<fir::BinaryInstrSubType>(a0->subtype)) {
            case fir::BinaryInstrSubType::INVALID:
            case fir::BinaryInstrSubType::FloatAdd:
            case fir::BinaryInstrSubType::FloatSub:
            case fir::BinaryInstrSubType::FloatMul:
            case fir::BinaryInstrSubType::FloatDiv:
              UNREACH();
            case fir::BinaryInstrSubType::IntSDiv:
            case fir::BinaryInstrSubType::IntUDiv:
            case fir::BinaryInstrSubType::IntMul:
              break;
            case fir::BinaryInstrSubType::IntAdd: {
              auto new_val = ctx->get_constant_int(
                  c1_val->as_apint_resized(biggest_bitwidth) +
                  sec_constant.sext_or_trunc(biggest_bitwidth));
              instr.replace_arg(0, a0->args[0]);
              instr.replace_arg(1, fir::ValueR(new_val));
              instr->clear_poison_flags();
              push_all_uses(worklist, instr);
              return true;
            }
            case fir::BinaryInstrSubType::IntSub: {
              auto new_val = ctx->get_constant_int(
                  c1_val->as_apint_resized(biggest_bitwidth) -
                  sec_constant.sext_or_trunc(biggest_bitwidth));
              instr.replace_arg(0, a0->args[0]);
              instr.replace_arg(1, fir::ValueR(new_val));
              instr->clear_poison_flags();
              push_all_uses(worklist, instr);
              return true;
            }
            default:
              break;
              // fmt::println("Previous op {}", a0);
              // UNREACH();
          }
        }
      }
    }
  }

  // bit patterns
  // if (instr->get_instr_subtype() == (u32)BinaryInstrSubType::IntAdd &&
  //     instr->args[1].is_constant() &&
  //     instr->args[1].as_constant()->is_int())
  //     {
  // const auto *arg0_known =
  //     man.get_or_create_analysis<KnownBits>(instr->args[0]);
  // man.run();
  // TODO: IDK if this is worth it if we do it to early
  //  auto c = instr->args[1].as_constant()->as_int();
  //  if ((arg0_known->known_zero & c) == c) {
  //    fir::Builder bb(instr);
  //    auto new_val = bb.build_binary_op(instr->args[0], instr->args[1],
  //                                      BinaryInstrSubType::Or);
  //    push_all_uses(worklist, instr);
  //    instr->replace_all_uses(ValueR{new_val});
  //    instr.destroy();
  //    return;
  //  }
  // }

  auto res_ty = instr->result_type();
  if ((res_ty->is_int() || res_ty->is_ptr()) &&
      (instr->get_instr_subtype() ==
           static_cast<u32>(fir::BinaryInstrSubType::And) ||
       instr->get_instr_subtype() ==
           static_cast<u32>(fir::BinaryInstrSubType::Or))) {
    const auto *arg0_known =
        man.get_or_create_analysis<KnownBits>(instr->args[0]);
    const auto *arg1_known =
        man.get_or_create_analysis<KnownBits>(instr->args[1]);
    man.run(ctx);

    auto is_redundant0 = false;
    auto is_redundant1 = false;
    switch (static_cast<fir::BinaryInstrSubType>(instr->get_instr_subtype())) {
      case fir::BinaryInstrSubType::And:
        is_redundant0 =
            (~arg0_known->known_zero & ~arg1_known->known_one).is_zero();
        is_redundant1 =
            (~arg1_known->known_zero & ~arg0_known->known_one).is_zero();
        break;
      case fir::BinaryInstrSubType::Or:
        is_redundant0 =
            (~arg0_known->known_one & ~arg1_known->known_zero).is_zero();
        is_redundant1 =
            (~arg1_known->known_one & ~arg0_known->known_zero).is_zero();
        break;
      case fir::BinaryInstrSubType::Xor:
        is_redundant0 = arg1_known->known_zero.is_all_ones();
        is_redundant1 = arg0_known->known_zero.is_all_ones();
        break;
      case fir::BinaryInstrSubType::INVALID:
      case fir::BinaryInstrSubType::PtrAdd:
      case fir::BinaryInstrSubType::IntAdd:
      case fir::BinaryInstrSubType::IntSub:
      case fir::BinaryInstrSubType::IntMul:
      case fir::BinaryInstrSubType::IntSRem:
      case fir::BinaryInstrSubType::IntURem:
      case fir::BinaryInstrSubType::IntSDiv:
      case fir::BinaryInstrSubType::IntUDiv:
      case fir::BinaryInstrSubType::Shl:
      case fir::BinaryInstrSubType::Shr:
      case fir::BinaryInstrSubType::AShr:
      case fir::BinaryInstrSubType::FloatAdd:
      case fir::BinaryInstrSubType::FloatSub:
      case fir::BinaryInstrSubType::FloatMul:
      case fir::BinaryInstrSubType::FloatDiv:
        break;
    }
    if (is_redundant0) {
      push_all_uses(worklist, instr);
      instr->replace_all_uses(instr->args[0]);
      instr.destroy();
      return true;
    }
    if (is_redundant1) {
      push_all_uses(worklist, instr);
      instr->replace_all_uses(instr->args[1]);
      instr.destroy();
      return true;
    }
  }

  if (simplify_branchless_select(instr, worklist) ||
      simplify_range_and(instr, ctx, worklist) ||
      simplify_bitop_reduction(instr, ctx, worklist) ||
      simplify_linear(instr, ctx, worklist)) {
    return true;
  }
  return false;
}

bool simplify_binary(fir::Instr instr, fir::BasicBlock bb, fir::Context &ctx,
                     WorkList &worklist, AttributerManager &man) {
  bool normalized = false;
  const bool simplified =
      simplify_binary_impl(instr, bb, ctx, worklist, man, normalized);
  return simplified || normalized;
}

}  // namespace foptim::optim::InstSimp
