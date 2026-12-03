#include <algorithm>

#include "ir/builder.hpp"
#include "ir/context.hpp"
#include "ir/instruction_data.hpp"
#include "optim/func_passes/vectorizer/loop.hpp"
#include "optim/func_passes/vectorizer/recipes.hpp"
#include "optim/helper/helper.hpp"
#include "optim/helper/loop_assumptions.hpp"
#include "optim/helper/scev_expander.hpp"

namespace foptim::optim::vec {

namespace {
using BinSub = fir::BinaryInstrSubType;

// the value that leaves the accumulator unchanged
fir::ValueR reduction_identity(fir::Context &ctx, const PlanNode &n) {
  const auto ty = n.type;
  const u32 bw = ty->get_bitwidth();
  if (ty->is_int()) {
    const i128 smax = (static_cast<i128>(1) << (bw - 1)) - 1;
    i128 v = 0;
    switch (n.red) {
      case RedKind::Mul:
        v = 1;
        break;
      case RedKind::And:
      case RedKind::UMin:
        v = -1;
        break;
      case RedKind::SMax:
        v = -smax - 1;
        break;
      case RedKind::SMin:
        v = smax;
        break;
      default:
        break;
    }
    return fir::ValueR{ctx->get_constant_int(v, bw)};
  }
  const bool mul = n.red == RedKind::Mul;
  if (bw == 32) {
    return fir::ValueR{ctx->get_constant_value(mul ? 1.0F : 0.0F, ty)};
  }
  return fir::ValueR{ctx->get_constant_value(mul ? 1.0 : 0.0, ty)};
}

// the horizontal operation that folds the lanes of an accumulator
fir::ReduceInstrSubType reduction_horizontal(const PlanNode &n) {
  using R = fir::ReduceInstrSubType;
  switch (n.red) {
    case RedKind::Add:
      return R::Add;
    case RedKind::Mul:
      return R::Mul;
    case RedKind::And:
      return R::And;
    case RedKind::Or:
      return R::Or;
    case RedKind::Xor:
      return R::Xor;
    case RedKind::SMin:
      return R::SMin;
    case RedKind::SMax:
      return R::SMax;
    case RedKind::UMin:
      return R::UMin;
    case RedKind::UMax:
      return R::UMax;
  }
  UNREACH();
}

// the accumulator operation applied to two scalars
fir::ValueR reduction_combine(fir::Builder &b, const PlanNode &n, fir::ValueR x,
                              fir::ValueR y) {
  const bool fp = n.type->is_float();
  switch (n.red) {
    case RedKind::Add:
      return b.build_binary_op(x, y, fp ? BinSub::FloatAdd : BinSub::IntAdd);
    case RedKind::Mul:
      return b.build_binary_op(x, y, fp ? BinSub::FloatMul : BinSub::IntMul);
    case RedKind::And:
      return b.build_binary_op(x, y, BinSub::And);
    case RedKind::Or:
      return b.build_binary_op(x, y, BinSub::Or);
    case RedKind::Xor:
      return b.build_binary_op(x, y, BinSub::Xor);
    case RedKind::SMin:
      return b.build_intrinsic(x, y, fir::IntrinsicSubType::SMin);
    case RedKind::SMax:
      return b.build_intrinsic(x, y, fir::IntrinsicSubType::SMax);
    case RedKind::UMin:
      return b.build_intrinsic(x, y, fir::IntrinsicSubType::UMin);
    case RedKind::UMax:
      return b.build_intrinsic(x, y, fir::IntrinsicSubType::UMax);
  }
  UNREACH();
}
}  // namespace

LoopBlocks emit_loop(fir::Context &ctx, Plan &plan) {
  using Parts = TVec<fir::ValueR>;
  ScalarEvo &evo = *plan.evo;
  const auto &l = plan.loop;
  const u32 vf = plan.vf;
  auto hdr = l.header;
  auto term = l.latch->get_terminator();
  auto entry = evo.entry_block();
  const u32 n_args = static_cast<u32>(hdr->args.size());
  const auto &back_args = term->bbs[l.back_edge].args;
  auto exit_bb = term->bbs[l.exit_edge].bb;
  const auto trip_bw = evo.expr(l.trip).bw;

  TVec<u32> pl;
  const FeatureSet feature_set(ctx.config->target);
  const bool parts_ok = assign_part_lanes(plan, vf, feature_set.features, pl);
  ASSERT(parts_ok);

  auto add_arg = [&](fir::BasicBlock bb, fir::TypeR ty) {
    return fir::ValueR{bb.add_arg(ctx->storage.insert_bb_arg(bb, ty))};
  };
  auto vec_ty = [&](fir::TypeR elem, u32 lanes) {
    return ctx->get_vec_type(elem, lanes);
  };
  auto cint = [&](i128 v, u32 bw) {
    return fir::ValueR{ctx->get_constant_int(v, bw)};
  };

  // Add reductions of masks accumulate in the lanes of the mask. Those lanes
  // overflow after 2^bits - 1 additions, so the vector loop runs in strips and
  // the strip block widens them into scalars in between.
  auto narrow_ty = [&](u32 k) {
    return ctx->get_int_type(static_cast<u16>(plan.nodes[k].narrow_bits));
  };
  TVec<u32> narrow;
  u32 strip_iters = ~0U;
  for (u32 k = 0; k < n_args; k++) {
    if (plan.nodes[k].narrow_bits != 0) {
      narrow.push_back(k);
      strip_iters = std::min<u32>(
          strip_iters, ((1U << plan.nodes[k].narrow_bits) - 1) / (vf / pl[k]));
    }
  }
  // a loop with fewer vector iterations than one strip has none
  const bool has_strips =
      !narrow.empty() && !(l.const_trip && *l.const_trip / vf <= strip_iters);
  const u32 strip_lanes = strip_iters * vf;

  // The vector loop tests the exit conditions of a chunk before anything is
  // stored and leaves to the middle block at the start of the chunk, the scalar
  // loop then runs the chunk and takes the exit.
  const bool early = !l.early_exits.empty();
  ASSERT(!early || narrow.empty());

  fir::Builder blocks{hdr};
  auto vpre = blocks.append_bb();
  auto vloop = blocks.append_bb();
  auto vcont =
      early ? blocks.append_bb() : fir::BasicBlock{fir::BasicBlock::invalid()};
  auto vstrip = has_strips ? blocks.append_bb()
                           : fir::BasicBlock{fir::BasicBlock::invalid()};
  auto vmid = blocks.append_bb();

  // the vector loop only reaches addresses the scalar loop reaches, so its
  // pointer steps keep the wrap flags of the scalar step
  auto ptr_add_like_step = [&](fir::Builder &bld, u32 k, fir::ValueR ptr,
                               fir::ValueR off) {
    bool inb = false;
    bool nuw = false;
    bool nsw = false;
    const auto step = back_args[k];
    if (step.is_instr() && step.as_instr()->is(BinSub::PtrAdd)) {
      inb = step.as_instr()->InBounds;
      nuw = step.as_instr()->NUW;
      nsw = step.as_instr()->NSW;
    }
    return bld.build_ptr_add(ptr, off, inb, nuw, nsw);
  };

  // the counter after lanes more scalar iterations
  auto advance_counter = [&](fir::Builder &bd, fir::ValueR cur,
                             fir::ValueR lanes) -> fir::ValueR {
    const auto &cn = plan.nodes[l.counter];
    if (cn.type->is_ptr()) {
      fir::ValueR lanes64 = lanes;
      if (trip_bw < 64) {
        lanes64 = bd.build_zext(lanes, ctx->get_int_type(64));
      }
      return ptr_add_like_step(bd, l.counter, cur,
                               bd.build_int_mul(lanes64, cint(cn.stride, 64)));
    }
    if (cn.stride == 1) {
      return bd.build_int_add(cur, lanes);
    }
    return bd.build_int_add(cur,
                            bd.build_int_mul(lanes, cint(cn.stride, trip_bw)));
  };

  TVec<fir::ValueR> pre_args;
  // an accumulator has one argument per part
  TVec<Parts> vec_args(n_args);
  TVec<Parts> mid_args(n_args);
  TVec<Parts> strip_args(n_args);
  for (u32 k = 0; k < n_args; k++) {
    const auto &n = plan.nodes[k];
    pre_args.push_back(add_arg(vpre, n.type));
    if (n.kind == NodeKind::Reduction) {
      const auto ety = n.narrow_bits != 0 ? narrow_ty(k) : n.type;
      for (u32 p = 0; p < vf / pl[k]; p++) {
        vec_args[k].push_back(add_arg(vloop, vec_ty(ety, pl[k])));
        if (has_strips) {
          strip_args[k].push_back(add_arg(vstrip, vec_ty(ety, pl[k])));
        }
        if (n.narrow_bits == 0 || !has_strips) {
          mid_args[k].push_back(add_arg(vmid, vec_ty(ety, pl[k])));
        }
      }
      if (n.narrow_bits != 0 && has_strips) {
        // the widened sum
        mid_args[k].push_back(add_arg(vmid, n.type));
      }
    } else {
      vec_args[k].push_back(add_arg(vloop, n.type));
      if (has_strips) {
        strip_args[k].push_back(add_arg(vstrip, n.type));
      }
      mid_args[k].push_back(add_arg(vmid, n.type));
    }
  }
  fir::ValueR left_early;
  if (early) {
    left_early = add_arg(vmid, ctx->get_int_type(1));
  }
  // the strips: end of the current strip and the lanes left behind it, the
  // widened sums of the narrow accumulators
  fir::ValueR loop_strip_end;
  fir::ValueR loop_left;
  fir::ValueR strip_left;
  TVec<fir::ValueR> loop_wide;
  TVec<fir::ValueR> strip_wide;
  if (has_strips) {
    loop_strip_end = add_arg(vloop, plan.nodes[l.counter].type);
    loop_left = add_arg(vloop, ctx->get_int_type(static_cast<u16>(trip_bw)));
    strip_left = add_arg(vstrip, ctx->get_int_type(static_cast<u16>(trip_bw)));
    for (u32 k : narrow) {
      loop_wide.push_back(add_arg(vloop, plan.nodes[k].type));
      strip_wide.push_back(add_arg(vstrip, plan.nodes[k].type));
    }
  }

  // header executions, computed in the entry block
  fir::ValueR total_trip;
  // set when an assumption of the plan (LoopAssumptions) fails at run time
  fir::ValueR wrapped;
  bool has_wrapped = false;
  {
    fir::ValueR last_iter;
    {
      SCEVExpander ex{ctx, evo, entry->get_terminator()};
      last_iter = ex.expand(l.trip);
    }
    fir::Builder b{entry->get_terminator()};
    total_trip = b.build_int_add(last_iter, cint(1, trip_bw));
    const auto failed = emit_assumption_failure(
        ctx, evo, entry->get_terminator(), last_iter, l.assumptions);
    if (failed) {
      wrapped = *failed;
      has_wrapped = true;
    }
  }
  entry->get_terminator().replace_bb(hdr, vpre, true);

  // pre block, vtrip is the trip count rounded down to a multiple of vf
  fir::ValueR vtrip;
  fir::ValueR end_counter;
  fir::ValueR first_strip_end;
  fir::ValueR first_left;
  {
    fir::Builder b{vpre};
    b.at_end(vpre);
    vtrip = b.build_binary_op(
        total_trip, cint(~static_cast<i128>(vf - 1), trip_bw), BinSub::And);
    if (has_strips) {
      const auto first = b.build_intrinsic(vtrip, cint(strip_lanes, trip_bw),
                                           fir::IntrinsicSubType::UMin);
      first_strip_end = advance_counter(b, pre_args[l.counter], first);
      first_left = b.build_int_sub(vtrip, first);
    } else {
      end_counter = advance_counter(b, pre_args[l.counter], vtrip);
    }
    auto none =
        b.build_int_cmp(vtrip, cint(0, trip_bw), fir::ICmpInstrSubType::EQ);
    if (has_wrapped) {
      none = b.build_binary_op(none, wrapped, BinSub::Or);
    }
    TVec<Parts> vec_init(n_args);
    for (u32 k = 0; k < n_args; k++) {
      const auto &n = plan.nodes[k];
      if (n.kind == NodeKind::Reduction) {
        auto id = n.narrow_bits != 0 ? cint(0, n.narrow_bits)
                                     : reduction_identity(ctx, n);
        auto bc = b.build_vbroadcast(
            id, vec_ty(n.narrow_bits != 0 ? narrow_ty(k) : n.type, pl[k]));
        vec_init[k].assign(vf / pl[k], bc);
      } else {
        vec_init[k].push_back(pre_args[k]);
      }
    }
    auto br = b.build_cond_branch(none, hdr, vloop);
    for (u32 k = 0; k < n_args; k++) {
      br.add_bb_arg(0, pre_args[k]);
      for (auto v : vec_init[k]) {
        br.add_bb_arg(1, v);
      }
    }
    if (has_strips) {
      br.add_bb_arg(1, first_strip_end);
      br.add_bb_arg(1, first_left);
      for (u32 k : narrow) {
        br.add_bb_arg(1, cint(0, plan.nodes[k].type->get_bitwidth()));
      }
    }
  }

  TVec<Parts> next_vals(n_args);
  {
    fir::Builder b{vloop};
    b.at_end(vloop);
    // stores and the loop branch go behind the exit test
    fir::Builder cont{early ? vcont : vloop};
    cont.at_end(early ? vcont : vloop);
    fir::Builder &cb = early ? cont : b;
    // scalars, and the first lane values of the induction variables
    TMap<fir::ValueR, fir::ValueR> vm;
    // vector values, one entry per register
    TMap<fir::ValueR, Parts> vp;
    struct Splat {
      u32 lanes;
      fir::ValueR value;
    };
    TMap<fir::ValueR, Splat> broadcasts;
    for (u32 k = 0; k < n_args; k++) {
      if (plan.nodes[k].kind == NodeKind::Reduction) {
        vp[plan.nodes[k].value] = vec_args[k];
      } else {
        vm[plan.nodes[k].value] = vec_args[k][0];
      }
    }
    // the parts with part_lanes lanes each of a value
    auto operand = [&](fir::ValueR v, u32 part_lanes) -> Parts {
      auto it = l.node_of.find(v);
      if (it != l.node_of.end() &&
          is_vector_shape(plan.nodes[it->second].shape)) {
        ASSERT(pl[it->second] == part_lanes);
        return vp.at(v);
      }
      const fir::ValueR scalar = it == l.node_of.end() ? v : vm.at(v);
      const bool strided = it != l.node_of.end() &&
                           plan.nodes[it->second].shape == LaneShape::Strided;
      if (auto bc = broadcasts.find(scalar); !strided &&
                                             bc != broadcasts.end() &&
                                             bc->second.lanes == part_lanes) {
        return Parts(vf / part_lanes, bc->second.value);
      }
      const bool in_loop =
          is_cheap_splat_constant(scalar) ||
          (scalar.is_instr() && scalar.as_instr()->get_parent() == vloop) ||
          (scalar.is_bb_arg() && scalar.as_bb_arg()->get_parent() == vloop);
      fir::ValueR res;
      if (in_loop) {
        res = b.build_vbroadcast(scalar, vec_ty(scalar.get_type(), part_lanes));
      } else {
        fir::Builder pb{vpre};
        pb.at_penultimate(vpre);
        res =
            pb.build_vbroadcast(scalar, vec_ty(scalar.get_type(), part_lanes));
      }
      broadcasts[scalar] = {part_lanes, res};
      if (it != l.node_of.end() &&
          plan.nodes[it->second].shape == LaneShape::Strided) {
        // lane i of a strided value is the first lane plus i times the step
        const auto r = evo.get(v);
        const i128 step = evo.expr(evo.expr(r).b).cval_i();
        const auto bw = scalar.get_type()->get_bitwidth();
        Parts parts;
        for (u32 p = 0; p < vf / part_lanes; p++) {
          IRVec<fir::ConstantValueR> lanes;
          for (u32 k = 0; k < part_lanes; k++) {
            lanes.push_back(ctx->get_constant_int(
                static_cast<i128>(p * part_lanes + k) * step, bw));
          }
          const fir::ValueR iota{ctx->get_constant_value(
              std::move(lanes), vec_ty(scalar.get_type(), part_lanes))};
          parts.push_back(b.build_binary_op(res, iota, BinSub::IntAdd));
        }
        return parts;
      }
      return Parts(vf / part_lanes, res);
    };
    // the mask of a block and of an edge, built on first use
    TVec<std::optional<Parts>> block_masks(l.blocks.size());
    TVec<bool> block_mask_done(l.blocks.size(), false);
    auto mask_not = [&](const Parts &m) {
      Parts r;
      for (auto v : m) {
        r.push_back(b.build_unary_op(v, fir::UnaryInstrSubType::Not));
      }
      return r;
    };
    auto mask_op = [&](const Parts &x, const Parts &y, BinSub sub) {
      Parts r;
      for (size_t p = 0; p < x.size(); p++) {
        r.push_back(b.build_binary_op(x[p], y[p], sub));
      }
      return r;
    };
    auto edge_mask_of = [&](const LoopEdge &e, std::optional<Parts> pm) {
      auto pt = l.blocks[e.from].bb->get_terminator();
      std::optional<Parts> em = pm;
      if (pt->is(fir::InstrType::CondBranchInstr)) {
        Parts c = vp.at(pt->args[0]);
        if (e.slot == 1) {
          c = mask_not(c);
        }
        em = pm ? mask_op(*pm, c, BinSub::And) : c;
      }
      return *em;
    };
    auto block_mask = [&](auto &&self, u32 bi) -> std::optional<Parts> {
      if (block_mask_done[bi]) {
        return block_masks[bi];
      }
      const auto &blk = l.blocks[bi];
      std::optional<Parts> res;
      if (blk.always) {
        res = std::nullopt;
      } else if (blk.same_mask_as != ~0U) {
        res = self(self, blk.same_mask_as);
      } else {
        for (const auto &e : blk.in_edges) {
          auto pm = self(self, e.from);
          Parts em = edge_mask_of(e, pm);
          res = res ? mask_op(*res, em, BinSub::Or) : em;
        }
      }
      block_masks[bi] = res;
      block_mask_done[bi] = true;
      return res;
    };
    // mask of the lanes that take the edge
    auto edge_mask = [&](const LoopEdge &e) {
      return edge_mask_of(e, block_mask(block_mask, e.from));
    };
    auto zero_vec = [&](fir::TypeR elem, u32 lanes) {
      const auto vty = vec_ty(elem, lanes);
      IRVec<fir::ConstantValueR> members;
      for (u32 i = 0; i < lanes; i++) {
        members.push_back(elem->is_int()
                              ? ctx->get_constant_int(0, elem->get_bitwidth())
                              : (elem->get_bitwidth() == 32
                                     ? ctx->get_constant_value(0.0F, elem)
                                     : ctx->get_constant_value(0.0, elem)));
      }
      return fir::ValueR{ctx->get_constant_value(std::move(members), vty)};
    };
    // the address of part p of an access that starts at ptr
    auto part_addr = [&](fir::ValueR ptr, u32 p, u32 lanes, u32 elem_bytes) {
      if (p == 0) {
        return ptr;
      }
      return b.build_ptr_add(
          ptr, cint(static_cast<i128>(p) * lanes * elem_bytes, 64), false, true,
          true);
    };
    // lanes [offset, offset + len) of v, which has lanes lanes, the halves of
    // a vector are made once
    struct Halves {
      std::optional<fir::ValueR> low;
      std::optional<fir::ValueR> high;
    };
    TMap<fir::ValueR, Halves> halves;
    auto slice = [&](fir::ValueR v, u32 lanes, u32 offset, u32 len,
                     fir::TypeR elem) {
      while (lanes > len) {
        const u32 half = lanes / 2;
        const auto hty = vec_ty(elem, half);
        auto &h = halves[v];
        if (offset < half) {
          if (!h.low) {
            h.low = b.build_vector_op(v, hty, fir::VectorISubType::ExtractLow);
          }
          v = *h.low;
        } else {
          if (!h.high) {
            h.high =
                b.build_vector_op(v, hty, fir::VectorISubType::ExtractHigh);
          }
          v = *h.high;
          offset -= half;
        }
        lanes = half;
      }
      return v;
    };
    // a mask of narrower lanes as a mask of the lanes of elem, parts of lanes
    auto widen_mask = [&](const Parts &mask, u32 mbits, fir::TypeR elem,
                          u32 lanes) -> Parts {
      const u32 bw = elem->get_bitwidth();
      if (mbits == bw) {
        return mask;
      }
      const u32 mlanes = vf / static_cast<u32>(mask.size());
      const auto mty = ctx->get_int_type(mbits);
      const auto ones =
          b.build_vbroadcast(cint(-1, mbits), vec_ty(mty, mlanes));
      const auto zeros =
          b.build_vbroadcast(cint(0, mbits), vec_ty(mty, mlanes));
      TVec<fir::ValueR> bytes;
      for (auto m : mask) {
        bytes.push_back(b.build_select(vec_ty(mty, mlanes), m, ones, zeros));
      }
      Parts wide;
      const auto zero_w = b.build_vbroadcast(cint(0, bw), vec_ty(elem, lanes));
      for (u32 p = 0; p < vf / lanes; p++) {
        fir::ValueR v = bytes[p * lanes / mlanes];
        if (mlanes != lanes) {
          v = slice(v, mlanes, (p * lanes) % mlanes, lanes, mty);
        }
        const auto ext = b.build_sext(v, vec_ty(elem, lanes));
        wide.push_back(b.build_int_cmp(ext, zero_w, fir::ICmpInstrSubType::NE));
      }
      return wide;
    };
    const auto cond_instr =
        term->args[0].is_instr() && term->args[0].as_instr()->uses.size() == 1
            ? term->args[0].as_instr()
            : fir::Instr{fir::Instr::invalid()};
    for (u32 k = n_args; k < plan.nodes.size(); k++) {
      const auto &n = plan.nodes[k];
      if (n.kind == NodeKind::Phi && !is_vector_shape(n.shape)) {
        // every edge passes the same scalar
        const auto &in = l.blocks[n.block].in_edges;
        auto et = l.blocks[in[0].from].bb->get_terminator();
        const auto v = et->bbs[in[0].slot].args[n.arg_id];
        vm[n.value] = l.node_of.contains(v) ? vm.at(v) : v;
        continue;
      }
      const u32 lanes = pl[k];
      const u32 n_parts = lanes == 0 ? 0 : vf / lanes;
      if (n.kind == NodeKind::Phi) {
        // the value of the edge that was taken, the last edge is the default
        const auto &in = l.blocks[n.block].in_edges;
        auto edge_value = [&](const LoopEdge &e) {
          auto et = l.blocks[e.from].bb->get_terminator();
          return operand(et->bbs[e.slot].args[n.arg_id], lanes);
        };
        Parts acc = edge_value(in.back());
        for (size_t i = in.size() - 1; i > 0; i--) {
          const Parts m = edge_mask(in[i - 1]);
          const Parts v = edge_value(in[i - 1]);
          for (u32 p = 0; p < n_parts; p++) {
            acc[p] = b.build_select(vec_ty(n.type, lanes), m[p], v[p], acc[p]);
          }
        }
        vp[n.value] = acc;
        continue;
      }
      auto instr = n.value.as_instr();
      const auto mask = l.blocks[n.block].always
                            ? std::nullopt
                            : block_mask(block_mask, n.block);
      switch (n.kind) {
        case NodeKind::Scalar: {
          if (instr == cond_instr) {
            break;
          }
          auto c = b.insert_copy(instr, fir::MetaCopy::Types);
          c.substitute(vm);
          vm[n.value] = c.result();
          break;
        }
        case NodeKind::Load: {
          const auto ptr = vm.at(instr->args[0]);
          if (n.group_stride > 1) {
            if (!n.group_first) {
              // the first member emitted the lanes of all of them
              break;
            }
            const u32 stride = n.group_stride;
            const u32 elem = n.type->get_size();
            const auto wide_ty = vec_ty(n.type, lanes * stride);
            // the wide load starts at member 0 of the record
            const auto start = b.build_ptr_add(
                ptr, fir::ValueR{ctx->get_constant_int(
                         -static_cast<i64>(n.group_first_member) * elem, 64)});
            for (u32 p = 0; p < n_parts; p++) {
              const auto wide = b.build_load(
                  wide_ty, part_addr(start, p, lanes * stride, elem), false,
                  false);
              for (u32 j = 0; j < plan.nodes.size(); j++) {
                const auto &m = plan.nodes[j];
                if (m.kind != NodeKind::Load || m.group_stride <= 1 ||
                    m.group_leader != n.group_leader) {
                  continue;
                }
                // lane i of member k is element k + i * stride of the record
                // run
                IRVec<fir::ConstantValueR> mask;
                for (u32 lane = 0; lane < lanes; lane++) {
                  mask.push_back(ctx->get_constant_int(
                      static_cast<i64>(m.group_member + lane * stride), 32));
                }
                const auto mask_v = fir::ValueR{ctx->get_constant_value(
                    std::move(mask),
                    ctx->get_vec_type(ctx->get_int_type(32), lanes))};
                vp[m.value].push_back(
                    b.build_vector_op(wide, wide, mask_v, vec_ty(m.type, lanes),
                                      fir::VectorISubType::Shuffle));
              }
            }
            break;
          }
          Parts res;
          for (u32 p = 0; p < n_parts; p++) {
            const auto addr = part_addr(ptr, p, lanes, n.type->get_size());
            if (mask) {
              res.push_back(b.build_intrinsic(
                  addr, (*mask)[p], zero_vec(n.type, lanes),
                  fir::IntrinsicSubType::MaskedLoad, vec_ty(n.type, lanes)));
              continue;
            }
            const fir::ValueR ops[] = {addr};
            res.push_back(emit_node(ctx, b, n, lanes, ops));
          }
          vp[n.value] = res;
          break;
        }
        case NodeKind::Store: {
          const auto ptr = vm.at(instr->args[0]);
          const auto val_it = l.node_of.find(instr->args[1]);
          const u32 st_lanes =
              val_it != l.node_of.end() &&
                      is_vector_shape(plan.nodes[val_it->second].shape)
                  ? pl[val_it->second]
                  : lanes;
          const Parts vals = operand(instr->args[1], st_lanes);
          for (u32 p = 0; p < vals.size(); p++) {
            const auto addr = part_addr(ptr, p, st_lanes, n.type->get_size());
            if (mask) {
              cb.build_intrinsic(addr, (*mask)[p], vals[p],
                                 fir::IntrinsicSubType::MaskedStore,
                                 ctx->get_void_type());
              continue;
            }
            const fir::ValueR ops[] = {addr, vals[p]};
            emit_node(ctx, cb, n, st_lanes, ops);
          }
          break;
        }
        case NodeKind::Widen: {
          const auto src = instr->args[0];
          const u32 j = l.node_of.at(src);
          if (n.narrow_bits != 0) {
            // folded into the sub of the accumulator
            const Parts same = vp.at(src);
            vp[n.value] = same;
            break;
          }
          Parts sp = vp.at(src);
          const u32 spl = pl[j];
          if (n.sub == 2) {
            // a mask register to the 0 / 1 lanes of its own width
            for (auto &m : sp) {
              m = b.build_zext(m, ctx->get_vec_type(n.op_type, spl));
            }
          }
          Parts res;
          for (u32 d = 0; d < n_parts; d++) {
            fir::ValueR v{};
            if (spl != lanes) {
              ASSERT(spl > lanes && spl % lanes == 0);
              const u32 ratio = spl / lanes;
              v = slice(sp[d / ratio], spl, (d % ratio) * lanes, lanes,
                        n.op_type);
            } else {
              v = sp[d];
            }
            const fir::ValueR ops[] = {v};
            res.push_back(emit_node(ctx, b, n, lanes, ops));
          }
          vp[n.value] = res;
          break;
        }
        case NodeKind::Select: {
          const u32 cj = l.node_of.at(instr->args[0]);
          if (pl[cj] != lanes) {
            Parts res;
            const Parts wide =
                widen_mask(vp.at(instr->args[0]), mask_bits_of(instr->args[0]),
                           n.type, lanes);
            const Parts av = operand(instr->args[1], lanes);
            const Parts bv = operand(instr->args[2], lanes);
            for (u32 p = 0; p < n_parts; p++) {
              const fir::ValueR ops[] = {wide[p], av[p], bv[p]};
              res.push_back(emit_node(ctx, b, n, lanes, ops));
            }
            vp[n.value] = res;
            break;
          }
          [[fallthrough]];
        }
        case NodeKind::ITrunc:
          if (pl[l.node_of.at(instr->args[0])] != lanes) {
            const u32 j = l.node_of.at(instr->args[0]);
            const u32 spl = pl[j];
            const Parts &sp = vp.at(instr->args[0]);
            Parts res;
            const u32 ratio = lanes / spl;
            for (u32 d = 0; d < n_parts; d++) {
              TVec<fir::ValueR> cur;
              for (u32 r = 0; r < ratio; r++) {
                const fir::ValueR ops[] = {sp[d * ratio + r]};
                cur.push_back(emit_node(ctx, b, n, spl, ops));
              }
              u32 cl = spl;
              while (cur.size() > 1) {
                TVec<fir::ValueR> next;
                for (size_t q = 0; q + 1 < cur.size(); q += 2) {
                  next.push_back(b.build_vector_op(
                      cur[q], cur[q + 1], vec_ty(n.type, 2 * cl),
                      fir::VectorISubType::Concat));
                }
                cur = std::move(next);
                cl *= 2;
              }
              res.push_back(cur[0]);
            }
            vp[n.value] = res;
            break;
          }
          [[fallthrough]];
        case NodeKind::Binary:
          if (n.narrow_bits != 0) {
            // acc + zext(mask) is acc - mask, the true lanes of a mask are -1
            const bool acc_first = l.node_of.at(instr->args[0]) < n_args;
            const auto acc = vp.at(instr->args[acc_first ? 0 : 1]);
            const auto mask = vp.at(instr->args[acc_first ? 1 : 0]);
            Parts res;
            for (u32 p = 0; p < n_parts; p++) {
              res.push_back(b.build_binary_op(
                  acc[p],
                  b.build_sext(mask[p],
                               vec_ty(narrow_ty(l.node_of.at(
                                          instr->args[acc_first ? 0 : 1])),
                                      lanes)),
                  BinSub::IntSub));
            }
            vp[n.value] = res;
            break;
          }
          [[fallthrough]];
        case NodeKind::Cmp:
        case NodeKind::Zext:
        case NodeKind::Unary:
        case NodeKind::Intrin: {
          TVec<Parts> args;
          for (auto a : instr->args) {
            args.push_back(operand(a, lanes));
          }
          // lanes that do not run the division get the divisor one
          if (mask && n.kind == NodeKind::Binary &&
              div_needs_safe_divisor(instr)) {
            const auto one = b.build_vbroadcast(cint(1, n.type->get_bitwidth()),
                                                vec_ty(n.type, lanes));
            const Parts wide =
                widen_mask(*mask, l.blocks[n.block].mask_bits, n.type, lanes);
            for (u32 p = 0; p < n_parts; p++) {
              args[1][p] = b.build_select(vec_ty(n.type, lanes), wide[p],
                                          args[1][p], one);
            }
          }
          Parts res;
          for (u32 p = 0; p < n_parts; p++) {
            TVec<fir::ValueR> ops;
            for (const auto &a : args) {
              ops.push_back(a[p]);
            }
            res.push_back(emit_node(ctx, b, n, lanes, ops));
          }
          vp[n.value] = res;
          break;
        }
        default:
          UNREACH();
      }
    }
    for (u32 k = 0; k < n_args; k++) {
      const auto &n = plan.nodes[k];
      if (n.kind == NodeKind::Induction && n.type->is_ptr()) {
        next_vals[k].push_back(ptr_add_like_step(
            b, k, vec_args[k][0], cint(static_cast<i128>(vf) * n.stride, 64)));
      } else if (n.kind == NodeKind::Induction) {
        next_vals[k].push_back(b.build_int_add(
            vec_args[k][0],
            cint(static_cast<i128>(vf) * n.stride, n.type->get_bitwidth())));
      } else {
        next_vals[k] = vp.at(back_args[k]);
      }
    }
    auto cond = b.build_int_cmp(next_vals[l.counter][0],
                                has_strips ? loop_strip_end : end_counter,
                                fir::ICmpInstrSubType::NE);
    if (early) {
      // some lane of the chunk leaves the loop
      std::optional<fir::ValueR> any;
      for (const auto &ee : l.early_exits) {
        Parts m = edge_mask({.from = ee.block, .slot = ee.slot});
        for (size_t p = 1; p < m.size(); p++) {
          m[0] = b.build_binary_op(m[0], m[p], BinSub::Or);
        }
        const auto bits = b.build_intrinsic(
            m[0], fir::IntrinsicSubType::MoveMask, ctx->get_int_type(32));
        const auto hit =
            b.build_int_cmp(bits, cint(0, 32), fir::ICmpInstrSubType::NE);
        any = any ? b.build_binary_op(*any, hit, BinSub::Or) : hit;
      }
      auto eb = b.build_cond_branch(*any, vmid, vcont);
      for (u32 k = 0; k < n_args; k++) {
        for (auto v : vec_args[k]) {
          eb.add_bb_arg(0, v);
        }
      }
      eb.add_bb_arg(0, cint(1, 1));
    }
    auto br = cb.build_cond_branch(cond, vloop, has_strips ? vstrip : vmid);
    // the accumulators of the middle block, the narrow ones are widened in the
    // strip block
    for (u32 k = 0; k < n_args; k++) {
      for (auto v : next_vals[k]) {
        br.add_bb_arg(0, v);
        br.add_bb_arg(1, v);
      }
    }
    if (early) {
      br.add_bb_arg(1, cint(0, 1));
    }
    if (has_strips) {
      br.add_bb_arg(0, loop_strip_end);
      br.add_bb_arg(0, loop_left);
      br.add_bb_arg(1, loop_left);
      for (auto w : loop_wide) {
        br.add_bb_arg(0, w);
        br.add_bb_arg(1, w);
      }
    }
  }

  // the sum of the lanes of a narrow accumulator, its registers added first
  auto widen_lanes = [&](fir::Builder &bd, u32 k, const Parts &parts) {
    fir::ValueR sum = parts[0];
    for (size_t p = 1; p < parts.size(); p++) {
      sum = bd.build_int_add(sum, parts[p]);
    }
    const auto wide = bd.build_zext(sum, vec_ty(plan.nodes[k].type, pl[k]));
    return bd.build_reduce(wide, fir::ReduceInstrSubType::Add);
  };
  // strip block widens the narrow accumulators, then starts the next strip or
  // leaves the vector loop
  if (has_strips) {
    fir::Builder b{vstrip};
    b.at_end(vstrip);
    TVec<fir::ValueR> new_wide;
    for (size_t i = 0; i < narrow.size(); i++) {
      const u32 k = narrow[i];
      new_wide.push_back(
          b.build_int_add(strip_wide[i], widen_lanes(b, k, strip_args[k])));
    }
    const auto len = b.build_intrinsic(strip_left, cint(strip_lanes, trip_bw),
                                       fir::IntrinsicSubType::UMin);
    const auto next_end = advance_counter(b, strip_args[l.counter][0], len);
    const auto next_left = b.build_int_sub(strip_left, len);
    const auto done = b.build_int_cmp(strip_left, cint(0, trip_bw),
                                      fir::ICmpInstrSubType::EQ);
    TVec<fir::ValueR> zeros;
    for (u32 k : narrow) {
      zeros.push_back(b.build_vbroadcast(cint(0, plan.nodes[k].narrow_bits),
                                         vec_ty(narrow_ty(k), pl[k])));
    }
    auto br = b.build_cond_branch(done, vmid, vloop);
    for (u32 k = 0; k < n_args; k++) {
      const auto &n = plan.nodes[k];
      if (n.narrow_bits != 0) {
        const auto i =
            static_cast<size_t>(std::ranges::find(narrow, k) - narrow.begin());
        br.add_bb_arg(0, new_wide[i]);
        const auto zero = zeros[i];
        for (size_t p = 0; p < strip_args[k].size(); p++) {
          br.add_bb_arg(1, zero);
        }
        continue;
      }
      for (auto v : strip_args[k]) {
        br.add_bb_arg(0, v);
        br.add_bb_arg(1, v);
      }
    }
    br.add_bb_arg(1, next_end);
    br.add_bb_arg(1, next_left);
    for (auto w : new_wide) {
      br.add_bb_arg(1, w);
    }
  }

  // middle block reduces, then leaves or runs the remainder
  {
    fir::Builder b{vmid};
    b.at_end(vmid);
    TVec<fir::ValueR> finals;
    for (u32 k = 0; k < n_args; k++) {
      const auto &n = plan.nodes[k];
      if (n.kind != NodeKind::Reduction) {
        finals.push_back(mid_args[k][0]);
        continue;
      }
      if (n.narrow_bits != 0) {
        const auto sum =
            has_strips ? mid_args[k][0] : widen_lanes(b, k, mid_args[k]);
        finals.push_back(reduction_combine(b, n, sum, pre_args[k]));
        continue;
      }
      // the registers of the accumulator are combined first
      fir::ValueR acc = mid_args[k][0];
      for (size_t p = 1; p < mid_args[k].size(); p++) {
        acc = reduction_combine(b, n, acc, mid_args[k][p]);
      }
      auto red = b.build_reduce(acc, reduction_horizontal(n));
      finals.push_back(reduction_combine(b, n, red, pre_args[k]));
    }
    auto done = b.build_int_cmp(vtrip, total_trip, fir::ICmpInstrSubType::EQ);
    if (early) {
      // left early: the scalar loop runs the chunk that holds the exit
      done = b.build_binary_op(
          done, b.build_binary_op(left_early, cint(1, 1), BinSub::Xor),
          BinSub::And);
    }
    auto br = b.build_cond_branch(done, exit_bb, hdr);
    for (const auto &e : term->bbs[l.exit_edge].args) {
      fir::ValueR mapped = e;
      for (u32 k = 0; k < n_args; k++) {
        if (e == back_args[k]) {
          mapped = finals[k];
          break;
        }
      }
      br.add_bb_arg(0, mapped);
    }
    for (u32 k = 0; k < n_args; k++) {
      br.add_bb_arg(1, finals[k]);
    }
  }
  return {vpre, vloop, vmid, vstrip};
}

}  // namespace foptim::optim::vec