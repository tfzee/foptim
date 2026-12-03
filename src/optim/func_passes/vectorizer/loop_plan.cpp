#include <algorithm>
#include <bit>

#include "ir/context.hpp"
#include "ir/instruction_data.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/analysis/mem/block_mem_access.hpp"
#include "optim/cost_model/cost.hpp"
#include "optim/cost_model/fir_lowering_estimate.hpp"
#include "optim/cost_model/op_desc.hpp"
#include "optim/func_passes/vectorizer/loop.hpp"
#include "optim/func_passes/vectorizer/recipes.hpp"

namespace foptim::optim::vec {

namespace {
using BinSub = fir::BinaryInstrSubType;

// prints the line of every rejection of the loop planner
constexpr bool DebugLoopRejects = false;

bool reject(int line) {
  if constexpr (DebugLoopRejects) {
    fmt::println("rej {}", line);
  }
  return false;
}

bool reject(int line, fir::Instr instr) {
  if constexpr (DebugLoopRejects) {
    fmt::println("rej {} {}", line, instr);
  }
  return false;
}

// with DebugLoopRejects: the loop about to be planned, the rejections that
// follow belong to it
void debug_loop(const PlanEnv &env, const LoopInfo &loop) {
  if constexpr (DebugLoopRejects) {
    size_t n_instr = 0;
    for (const u32 bb : loop.body_nodes) {
      n_instr += env.cfg->bbrs[bb].bb->instructions.size();
    }
    fmt::println("loop head bb{} nbody {} ninstr {}", loop.head,
                 loop.body_nodes.size(), n_instr);
  }
}

// with DebugLoopRejects: how the address of a load or store that no recipe
// takes evolves (a loop invariant one has no addrec)
void debug_mem_reject(const LoopCtx &mc, fir::Instr instr) {
  if constexpr (DebugLoopRejects) {
    const auto r = mc.evo.get(instr->args[0]);
    const bool addrec = mc.evo.is_addrec(r);
    fmt::println("  address {} addrec {} step const {} invariant {}",
                 instr->args[0], addrec,
                 addrec && mc.evo.is_const(mc.evo.expr(r).b),
                 mc.evo.expr(r).invariant);
  }
}

bool is_reduction_sub(BinSub sub, bool assoc_float) {
  switch (sub) {
    case BinSub::IntAdd:
    case BinSub::IntMul:
    case BinSub::And:
    case BinSub::Or:
    case BinSub::Xor:
      return true;
    case BinSub::FloatAdd:
    case BinSub::FloatMul:
      return assoc_float;
    default:
      return false;
  }
}

bool is_int_minmax(fir::IntrinsicSubType sub) {
  return sub == fir::IntrinsicSubType::SMin ||
         sub == fir::IntrinsicSubType::SMax ||
         sub == fir::IntrinsicSubType::UMin ||
         sub == fir::IntrinsicSubType::UMax;
}

// The backend has no horizontal multiply (and no 512 bit integer add). The
// other operations are lowered by halving the vector, which exists for all
// lane widths in 128 and 256 bit vectors.
bool reduction_legal(const PlanNode &n, u32 bits, const Features &features) {
  const u32 elem = n.type->get_bitwidth();
  const bool halving = bits >= 128 && bits <= 256;
  switch (n.red) {
    case RedKind::Add:
      return !(n.type->is_int() && bits > 256);
    case RedKind::And:
    case RedKind::Or:
    case RedKind::Xor:
      return halving;
    case RedKind::SMin:
    case RedKind::SMax:
    case RedKind::UMin:
    case RedKind::UMax:
      // 64 bit integer min and max need avx512vl
      return halving && (elem != 64 || (features.avx512f && features.avx512vl));
    case RedKind::Mul:
      return false;
  }
  return false;
}

// A register of the backend: 128 or 256 bit, or a partial xmm that holds
// 4 or 8 bytes (extend sources, truncate results).
bool partial_vec_ok(u32 bits, u32 lanes) {
  const u32 bytes = bits * lanes / 8;
  if (bytes == 16 || bytes == 32) {
    return true;
  }
  // the partial types are i8x4, i8x8, i16x4 and i32x2
  return (bytes == 8 && bits <= 32) || (bytes == 4 && bits == 8);
}

// the lane width that decides the register type of the value of a node
u32 node_lane_bits(const PlanNode &n) {
  if (n.narrow_bits != 0) {
    return n.narrow_bits;
  }
  if (n.kind == NodeKind::Cmp) {
    return n.op_type->get_bitwidth();
  }
  if (n.type->is_int() && n.type->get_bitwidth() == 1) {
    return n.value.is_instr() ? mask_bits_of(n.value) : 0;
  }
  return n.type->get_bitwidth();
}

bool loop_legal(const Plan &plan, u32 vf, const Features &features) {
  const auto &l = plan.loop;
  const u32 min_bits = l.min_bits;
  const u32 max_bits = l.max_bits;
  for (u32 bits : {min_bits, max_bits}) {
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64) {
      return false;
    }
  }
  if (!std::has_single_bit(vf) || vf < 2) {
    return false;
  }
  if (min_bits == max_bits) {
    const u32 bits = vf * min_bits;
    // no 512 bit byte or word vectors, InstSimplify widens byte vectors <= 16
    if (min_bits < 32 && bits > 256) {
      return false;
    }
    if (min_bits == 8 && vf < 32) {
      return false;
    }
    if (bits < 128 || bits > max_vector_bits(features)) {
      return false;
    }
  } else {
    // vectors of several registers: at most four of the widest lanes
    if (vf * max_bits > 1024 || vf * min_bits > 256) {
      return false;
    }
  }
  TVec<u32> pl;
  if (!assign_part_lanes(plan, vf, features, pl)) {
    return false;
  }
  if (min_bits != max_bits) {
    // Masks keep the lane width of their compare. Only the divisions widen
    // them, the blends of a block argument need the width of the edge.
    for (u32 i = 0; i < plan.nodes.size(); i++) {
      const auto &n = plan.nodes[i];
      if (!is_vector_shape(n.shape) || l.blocks[n.block].always) {
        if (!(is_vector_shape(n.shape) && n.kind == NodeKind::Phi)) {
          continue;
        }
      }
      if (n.kind == NodeKind::Binary &&
          div_needs_safe_divisor(n.value.as_instr())) {
        continue;
      }
      const auto &blk = l.blocks[n.block];
      if (n.kind == NodeKind::Phi && &blk != &l.blocks[0]) {
        for (const auto &e : blk.in_edges) {
          const auto &from = l.blocks[e.from];
          auto t = from.bb->get_terminator();
          const u32 bits = t->is(fir::InstrType::CondBranchInstr)
                               ? mask_bits_of(t->args[0])
                               : from.mask_bits;
          if (bits != 0 && bits != node_lane_bits(n)) {
            return false;
          }
        }
      } else if (blk.mask_bits != 0 && n.kind != NodeKind::Phi &&
                 blk.mask_bits != n.type->get_bitwidth() &&
                 (n.kind == NodeKind::Load || n.kind == NodeKind::Store)) {
        return false;
      }
    }
  }
  for (u32 i = 0; i < plan.nodes.size(); i++) {
    const auto &n = plan.nodes[i];
    if (!is_vector_shape(n.shape)) {
      continue;
    }
    if (n.kind == NodeKind::Reduction) {
      if (!reduction_legal(n, pl[i] * node_lane_bits(n), features)) {
        return false;
      }
      continue;
    }
    if (n.narrow_bits == 0 &&
        !node_legal(n, LaneSpace::LoopIter, pl[i], features)) {
      return false;
    }
    if (n.kind == NodeKind::Phi && !mask_width_ok(node_lane_bits(n), pl[i])) {
      return false;
    }
    if ((n.kind == NodeKind::Load || n.kind == NodeKind::Store) &&
        l.blocks[n.block].mask_bits != 0 &&
        !mask_width_ok(l.blocks[n.block].mask_bits, pl[i])) {
      return false;
    }
    if (n.kind == NodeKind::Binary && l.blocks[n.block].mask_bits != 0 &&
        div_needs_safe_divisor(n.value.as_instr()) &&
        (l.blocks[n.block].mask_bits > n.type->get_bitwidth() ||
         !mask_width_ok(l.blocks[n.block].mask_bits, vf) ||
         !mask_width_ok(n.type->get_bitwidth(), pl[i]))) {
      return false;
    }
  }
  return true;
}

// Estimated saving of the whole loop for vf lanes (scalar cost of all
// iterations minus the vector loop, the setup and the scalar remainder).
i64 loop_benefit(const Plan &plan, u32 vf, const Features &features,
                 u32 assumed_trip, u32 n_range_checks = 0) {
  namespace cm = cost_model;
  const auto &l = plan.loop;
  const auto tput = [&](cm::OpKind kind, u32 bits, u32 lanes) {
    return cm::cost(cm::OpDesc{.kind = kind, .elem_bits = bits, .lanes = lanes},
                    cm::CostKind::Throughput, *features.machine)
        .value;
  };
  TVec<u32> pl;
  const bool parts_ok = assign_part_lanes(plan, vf, features, pl);
  ASSERT(parts_ok);
  const i64 trip =
      l.const_trip ? static_cast<i64>(*l.const_trip) : assumed_trip;
  const double s = l.scalar_cost;
  const double scalar_total = static_cast<double>(trip) * s;
  double body = 0;
  u32 max_parts = 1;
  for (u32 i = 0; i < plan.nodes.size(); i++) {
    const auto &n = plan.nodes[i];
    if (!is_vector_shape(n.shape)) {
      body += node_vec_cost(n, vf, features);
      continue;
    }
    const i64 parts = vf / pl[i];
    max_parts = std::max<u32>(max_parts, static_cast<u32>(parts));
    if (n.narrow_bits != 0) {
      // the zext folds into a vector sub of the mask, the sub has the lanes of
      // the mask
      if (n.kind == NodeKind::Binary) {
        body += static_cast<double>(parts) *
                tput(cm::OpKind::IntAlu, n.narrow_bits, pl[i]);
      }
      continue;
    }
    const bool masked =
        (n.kind == NodeKind::Load || n.kind == NodeKind::Store) &&
        l.blocks[n.block].mask_bits != 0;
    double c = masked ? masked_access_cost(n, pl[i], features)
                      : node_vec_cost(n, pl[i], features);
    if (n.kind == NodeKind::Load && n.group_stride > 1) {
      c = tput(cm::OpKind::CrossShuffle, n.type->get_bitwidth(), vf);
      if (n.group_first) {
        c +=
            tput(cm::OpKind::Load, n.type->get_bitwidth(), vf * n.group_stride);
      }
    }
    // a part of a wide source that is not loaded in parts needs a shuffle
    if (n.kind == NodeKind::Widen) {
      const u32 src = l.node_of.at(n.value.as_instr()->args[0]);
      if (pl[src] > pl[i]) {
        c += tput(cm::OpKind::Shuffle, 32, 4);
      }
    }
    body += static_cast<double>(parts) * c;
    if (n.kind == NodeKind::Binary && l.blocks[n.block].mask_bits != 0 &&
        div_needs_safe_divisor(n.value.as_instr())) {
      body += parts;
      if (l.blocks[n.block].mask_bits != n.type->get_bitwidth()) {
        // blend, slice, extend and compare to widen the mask
        body += 4 * parts;
      }
    }
  }
  // induction step and the fused compare and branch, then the mask arithmetic
  body +=
      tput(cm::OpKind::IntAlu, 64, 1) +
      features.machine->table(cm::X86OpClass::CMP_JCC_FUSED).recip_throughput +
      l.mask_ops * tput(cm::OpKind::IntAlu, 32, vf);
  // per early exit the parts of the exit mask are or-ed, moved to a scalar
  // register, tested and branched on
  const double n_exits = static_cast<double>(l.early_exits.size());
  body +=
      n_exits *
      (static_cast<double>(max_parts) * tput(cm::OpKind::IntAlu, 32, vf) +
       tput(cm::OpKind::IntAlu, 32, 1) +
       features.machine->table(cm::X86OpClass::CMP_JCC_FUSED).recip_throughput);
  const i64 vtrip = trip / vf * vf;
  const i64 rest = trip - vtrip;
  // trip count check and the setup in front of the vector loop, and per
  // reduction the horizontal step
  const double hred = std::countr_zero(vf) * (tput(cm::OpKind::Shuffle, 32, 4) +
                                              tput(cm::OpKind::IntAlu, 32, 4)) +
                      (max_parts - 1) * tput(cm::OpKind::IntAlu, 32, vf);
  // the chunk that holds the exit runs again in the scalar loop
  // a range check is the ends of two ranges (multiply and two adds each), two
  // compares, an and and an or
  const double overhead =
      (8 + 10 * n_range_checks) * tput(cm::OpKind::IntAlu, 64, 1) +
      l.n_reductions * hred + (l.early_exits.empty() ? 0.0 : vf * s);
  const double vector_total = overhead +
                              static_cast<double>(vtrip / vf) * body +
                              static_cast<double>(rest) * s;
  return to_benefit_units(scalar_total - vector_total);
}

constexpr size_t MaxLoopBlocks = 16;

// Two values that compute the same thing: the same value or instructions of
// the same kind on the same operands (both paths of a branch computed i + 1).
bool same_scalar(fir::ValueR a, fir::ValueR b, u32 depth) {
  if (a == b) {
    return true;
  }
  if (depth == 0 || !a.is_instr() || !b.is_instr()) {
    return false;
  }
  auto x = a.as_instr();
  auto y = b.as_instr();
  if (x->instr_type != y->instr_type || x->subtype != y->subtype ||
      x->args.size() != y->args.size() || x.is_multi_result() ||
      x->has_pot_sideeffects() || x->pot_reads_mem() ||
      x->result_type() != y->result_type()) {
    return false;
  }
  for (size_t i = 0; i < x->args.size(); i++) {
    if (!same_scalar(x->args[i], y->args[i], depth - 1)) {
      return false;
    }
  }
  return true;
}

// The body blocks in reverse post order with the edges between them. The body
// has to be acyclic apart from the back edge. The latch closes the loop and
// leaves it, other blocks may only leave it by a conditional branch with one
// successor in the body (early exits).
bool collect_blocks(CFG &cfg, const LoopInfo &loop, LoopData &l) {
  if (loop.tails.size() != 1 || loop.body_nodes.size() > MaxLoopBlocks) {
    return false;
  }
  const u32 head = loop.head;
  const u32 tail = loop.tails[0];
  auto in_body = [&](u32 node) {
    return std::ranges::find(loop.body_nodes, node) != loop.body_nodes.end();
  };
  TVec<u32> order;
  TMap<u32, u8> state;
  bool ok = true;
  auto visit = [&](auto &&self, u32 node) -> void {
    state[node] = 1;
    for (u32 succ : cfg.bbrs[node].succ) {
      if (succ == head) {
        // only the latch may close the loop
        ok &= node == tail;
        continue;
      }
      if (!in_body(succ)) {
        continue;
      }
      const auto it = state.find(succ);
      if (it == state.end()) {
        self(self, succ);
      } else if (it->second == 1) {
        ok = false;
      }
    }
    state[node] = 2;
    order.push_back(node);
  };
  visit(visit, head);
  if (!ok || order.size() != loop.body_nodes.size() || order.back() != head) {
    return false;
  }
  std::ranges::reverse(order);
  if (order.back() != tail) {
    return false;
  }
  TMap<u32, u32> idx_of;
  for (u32 i = 0; i < order.size(); i++) {
    idx_of[order[i]] = i;
    l.blocks.emplace_back();
    l.blocks.back().bb = cfg.bbrs[order[i]].bb;
  }
  l.header = l.blocks.front().bb;
  l.latch = l.blocks.back().bb;

  const u32 n = static_cast<u32>(order.size());
  TVec<u32> succ_mask(n, 0);
  for (u32 p = 0; p < n; p++) {
    auto term = l.blocks[p].bb->get_terminator();
    if (!term->is(fir::InstrType::BranchInstr) &&
        !term->is(fir::InstrType::CondBranchInstr)) {
      return false;
    }
    u32 in_body_succs = 0;
    bool leaves = false;
    for (u32 slot = 0; slot < term->bbs.size(); slot++) {
      const auto target = term->bbs[slot].bb;
      const u32 id = cfg.get_bb_id(target);
      if (id == head) {
        continue;
      }
      if (!in_body(id)) {
        if (p + 1 != n) {
          l.early_exits.push_back({.block = p, .slot = slot});
          leaves = true;
        }
        continue;
      }
      in_body_succs++;
      const u32 t = idx_of.at(id);
      l.blocks[t].in_edges.push_back({.from = p, .slot = slot});
      succ_mask[p] |= 1U << t;
    }
    // an early exit block continues in the body on its other edge
    if (leaves && (in_body_succs != 1 || term->bbs.size() != 2 ||
                   !term->is(fir::InstrType::CondBranchInstr))) {
      return false;
    }
  }

  // dominators and post dominators of the acyclic body
  TVec<u32> dom(n, 0);
  TVec<u32> pdom(n, 0);
  dom[0] = 1U;
  l.blocks[0].always = true;
  for (u32 b = 1; b < n; b++) {
    u32 d = ~0U;
    for (const auto &e : l.blocks[b].in_edges) {
      d &= dom[e.from];
    }
    dom[b] = d | (1U << b);
  }
  pdom[n - 1] = 1U << (n - 1);
  for (u32 b = n - 1; b > 0; b--) {
    const u32 i = b - 1;
    u32 d = ~0U;
    for (u32 t = 0; t < n; t++) {
      if ((succ_mask[i] >> t) & 1U) {
        d &= pdom[t];
      }
    }
    pdom[i] = d | (1U << i);
  }
  for (u32 b = 1; b < n; b++) {
    // closest dominator, the one with the most dominators itself
    u32 idom = 0;
    for (u32 d = 0; d < b; d++) {
      if (((dom[b] >> d) & 1U) != 0 &&
          std::popcount(dom[d]) >= std::popcount(dom[idom])) {
        idom = d;
      }
    }
    if (((pdom[idom] >> b) & 1U) != 0) {
      l.blocks[b].same_mask_as = idom;
      l.blocks[b].always = l.blocks[idom].always;
    }
  }
  return true;
}

// scalar_cost of the body in cycles of throughput: blocks that do not run in
// every iteration count half
void count_scalar_cost(LoopData &l, const Features &features) {
  double cost = 0.0;
  for (const auto &b : l.blocks) {
    double block = 0.0;
    for (auto instr : b.bb->instructions) {
      cost_model::CostCtx cc;
      cc.m = features.machine;
      cost_model::detect_fold_context(instr, cc);
      block +=
          cost_model::cost(instr, cost_model::CostKind::Throughput, cc).value;
    }
    cost += b.mask_bits != 0 ? block / 2 : block;
  }
  l.scalar_cost = cost;
}

// The object a pointer points into: its size and the offset of the pointer from
// its start, for globals and allocas of constant size.
struct ObjectBounds {
  i128 offset = 0;
  i128 size = 0;
};
std::optional<ObjectBounds> object_bounds(fir::ValueR ptr) {
  i128 offset = 0;
  while (ptr.is_instr() && ptr.as_instr()->is(BinSub::PtrAdd)) {
    const auto off = ptr.as_instr()->get_arg(1);
    if (!off.is_constant() || !off.as_constant()->is_int()) {
      return std::nullopt;
    }
    offset += off.as_constant()->as_int();
    ptr = ptr.as_instr()->get_arg(0);
  }
  if (ptr.is_constant() && ptr.as_constant()->is_global()) {
    const auto glob = ptr.as_constant()->as_global();
    if (glob->is_extern_decl()) {
      return std::nullopt;
    }
    return ObjectBounds{.offset = offset,
                        .size = static_cast<i128>(glob->n_bytes)};
  }
  if (ptr.is_instr() && ptr.as_instr()->is(fir::InstrType::AllocaInstr)) {
    const auto size = ptr.as_instr()->get_arg(0);
    if (size.is_constant() && size.as_constant()->is_int()) {
      return ObjectBounds{.offset = offset,
                          .size = size.as_constant()->as_int()};
    }
  }
  return std::nullopt;
}

// start = object + constant
std::optional<ObjectBounds> start_bounds(ScalarEvo &evo, SCEVRef start) {
  const auto &e = evo.expr(start);
  if (e.t == SCEVExpr::Type::Invariant) {
    return object_bounds(e.val);
  }
  if (e.t != SCEVExpr::Type::Add) {
    return std::nullopt;
  }
  for (const auto [other, c] : {std::pair{e.a, e.b}, std::pair{e.b, e.a}}) {
    if (evo.is_const(c)) {
      if (auto r = start_bounds(evo, other)) {
        r->offset += evo.expr(c).cval_i();
        return r;
      }
    }
  }
  return std::nullopt;
}

// Does the load stay inside one object in every iteration of the loop. The
// vector loop reads the iterations behind an early exit too, which the scalar
// loop never runs, so those reads have to be known not to fault. Needs a
// constant trip count.
bool load_in_object(ScalarEvo &evo, const LoopData &l, fir::Instr load) {
  if (!l.const_trip || *l.const_trip < 1) {
    return false;
  }
  const auto r = evo.get(load->args[0]);
  if (!evo.is_addrec(r) || !evo.is_const(evo.expr(r).b)) {
    return false;
  }
  const auto bounds = start_bounds(evo, evo.expr(r).a);
  const i128 step = evo.expr(evo.expr(r).b).cval_i();
  if (!bounds || step <= 0) {
    return false;
  }
  const i128 last = bounds->offset + (*l.const_trip - 1) * step +
                    static_cast<i128>(load->result_type()->get_size());
  return bounds->offset >= 0 && last <= bounds->size;
}

// Loads that step over records of several elements are read by one wide load
// per record (PlanNode::group_stride). A group has to read every element of
// the record, sit in a block that runs every iteration, and nothing may write
// memory between its first and its last load, so the wide load can stand where
// the first member is. The group is one access over the whole record for the
// dependence checks.
bool form_load_groups(Plan &plan, LoopData &l, ScalarEvo &evo) {
  const u32 n_nodes = static_cast<u32>(plan.nodes.size());
  TVec<bool> done(n_nodes, false);
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &first = plan.nodes[i];
    if (first.kind != NodeKind::Load || first.group_stride <= 1 || done[i]) {
      continue;
    }
    const u32 stride = first.group_stride;
    const u32 size = first.type->get_size();
    const auto shape0 = decompose_ptr(first.value.as_instr()->args[0]);
    TVec<u32> members;
    TVec<i64> offsets;
    for (u32 j = i; j < n_nodes; j++) {
      const auto &m = plan.nodes[j];
      if (m.kind != NodeKind::Load || m.group_stride != stride ||
          m.type != first.type || m.block != first.block) {
        continue;
      }
      const auto shape = decompose_ptr(m.value.as_instr()->args[0]);
      if (!shape.same_base(shape0) || !shape.same_terms(shape0)) {
        continue;
      }
      members.push_back(j);
      offsets.push_back(shape.offset);
    }
    if (members.size() != stride || !l.early_exits.empty() ||
        !l.blocks[first.block].always) {
      return false;
    }
    const i64 lo_off = *std::ranges::min_element(offsets);
    TVec<bool> seen(stride, false);
    u32 base_member = 0;
    for (u32 k = 0; k < stride; k++) {
      const i64 d = offsets[k] - lo_off;
      if (d % size != 0 || d / size >= stride ||
          seen[static_cast<size_t>(d / size)]) {
        return false;
      }
      seen[static_cast<size_t>(d / size)] = true;
      plan.nodes[members[k]].group_member = static_cast<u32>(d / size);
      if (d == 0) {
        base_member = k;
      }
    }
    auto bb = l.blocks[first.block].bb;
    const u64 first_pos = bb->get_instr_id(first.value.as_instr());
    u64 last_pos = first_pos;
    for (const u32 m : members) {
      last_pos =
          std::max(last_pos, bb->get_instr_id(plan.nodes[m].value.as_instr()));
    }
    // TODO: ask the alias analysis instead of rejecting every write
    for (u64 k = first_pos; k <= last_pos; k++) {
      const auto instr = bb->instructions[k];
      if (instr->has_pot_sideeffects() || instr->pot_modifies_mem()) {
        return false;
      }
    }
    for (const u32 m : members) {
      done[m] = true;
      plan.nodes[m].group_leader = i;
    }
    plan.nodes[i].group_first = true;
    plan.nodes[i].group_first_member = plan.nodes[i].group_member;
    l.accesses.push_back(
        {.instr = first.value.as_instr(),
         .addr = evo.get(
             plan.nodes[members[base_member]].value.as_instr()->args[0]),
         .size = size * stride,
         .is_store = false});
  }
  return true;
}

bool build_loop_plan(PlanEnv &env, LoopInfo &loop, ScalarEvo &evo, Plan &plan) {
  auto &ctx = env.ctx;
  auto &cfg = *env.cfg;
  auto &l = plan.loop;
  if (!collect_blocks(cfg, loop, l)) {
    return reject(__LINE__);
  }
  auto hdr = l.header;
  auto latch = l.latch;
  auto term = latch->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr) || term->bbs.size() != 2) {
    return reject(__LINE__);
  }
  if (term->bbs[0].bb == hdr && term->bbs[1].bb == hdr) {
    return reject(__LINE__);
  }
  l.back_edge = term->bbs[0].bb == hdr ? 0 : 1;
  l.exit_edge = 1 - l.back_edge;
  if (term->bbs[l.back_edge].bb != hdr) {
    return reject(__LINE__);
  }
  const auto &back_args = term->bbs[l.back_edge].args;
  const auto &exit_args = term->bbs[l.exit_edge].args;

  TripCountAnalysis tc;
  if (!tc.update(cfg, *env.dom, loop, evo, false, nullptr, true,
                 !l.early_exits.empty()) ||
      tc.exit_iter == InvalidSCEV || tc.from_bb != latch ||
      !evo.is_expandable(tc.exit_iter)) {
    return reject(__LINE__);
  }
  auto entry = evo.entry_block();
  if (!entry.is_valid()) {
    return reject(__LINE__);
  }
  if (tc.cmp_rec != InvalidSCEV && (tc.cmp_signed || tc.cmp_unsigned)) {
    evo.assume_no_wrap(tc.cmp_rec, tc.cmp_signed, std::nullopt, tc.cmp_limit);
  }
  {
    auto eterm = entry->get_terminator();
    u32 edges = 0;
    for (const auto &e : eterm->bbs) {
      edges += e.bb == hdr ? 1 : 0;
    }
    if (edges != 1) {
      return reject(__LINE__);
    }
  }
  l.trip = tc.exit_iter;
  if (tc.const_exit_iter) {
    l.const_trip = *tc.const_exit_iter + 1;
  }
  const u32 trip_bw = evo.expr(tc.exit_iter).bw;

  LoopCtx mc{plan, evo, ctx};
  const bool assoc_float = ctx.config->optim.fltOpt.associative_math;

  auto block_of = [&](fir::BasicBlock bb) -> std::optional<u32> {
    for (u32 i = 0; i < l.blocks.size(); i++) {
      if (l.blocks[i].bb == bb) {
        return i;
      }
    }
    return std::nullopt;
  };

  // An early exit edge may pass any scalar value of the loop, the vector loop
  // never takes it and the scalar loop that runs the exit has the value.
  auto early_use = [&](const fir::Use &u) {
    if (u.type != fir::UseType::BBArg) {
      return false;
    }
    for (const auto &ee : l.early_exits) {
      if (u.user == l.blocks[ee.block].bb->get_terminator() &&
          u.argId == ee.slot) {
        return true;
      }
    }
    return false;
  };

  // header arguments are induction variables or reductions
  bool have_counter = false;
  for (u32 k = 0; k < hdr->args.size(); k++) {
    fir::ValueR av{hdr->args[k]};
    const auto ty = av.get_type();
    if (!elem_type_ok(ty) && !ty->is_ptr()) {
      return reject(__LINE__);
    }
    PlanNode n;
    n.value = av;
    n.type = ty;
    n.arg_id = k;
    const auto r = evo.get(av);
    if ((ty->is_int() || ty->is_ptr()) && evo.is_addrec(r) &&
        evo.is_const(evo.expr(r).b)) {
      n.kind = NodeKind::Induction;
      n.shape = LaneShape::Strided;
      n.stride = static_cast<i64>(evo.expr(evo.expr(r).b).cval_i());
      if (n.stride != 0 && !have_counter && ty->is_int() &&
          ty->get_bitwidth() == trip_bw) {
        have_counter = true;
        l.counter = k;
      }
    } else {
      // A reduction is acc2 = acc op x and nothing else touches acc or acc2.
      // The update may be conditional: a select of acc2 and acc, or a block
      // argument that takes either one of them.
      if (!env.config.reductions) {
        return reject(__LINE__);
      }
      auto update_of = [&](fir::ValueR v) -> fir::Instr {
        if (!v.is_instr() || !block_of(v.as_instr()->get_parent())) {
          return fir::Instr{fir::Instr::invalid()};
        }
        auto i = v.as_instr();
        bool ok = false;
        if (i->is(fir::InstrType::BinaryInstr)) {
          ok = is_reduction_sub(static_cast<BinSub>(i->subtype), assoc_float);
        } else if (i->is(fir::InstrType::Intrinsic)) {
          ok = is_int_minmax(static_cast<fir::IntrinsicSubType>(i->subtype));
        }
        if (!ok || i->args.size() != 2 ||
            (i->args[0] == av) == (i->args[1] == av)) {
          return fir::Instr{fir::Instr::invalid()};
        }
        return i;
      };
      auto only_term_edge = [&](const auto &u, fir::BasicBlock dest, u32 arg) {
        const auto t = u.user;
        return u.type == fir::UseType::BBArg &&
               (t->is(fir::InstrType::BranchInstr) ||
                t->is(fir::InstrType::CondBranchInstr)) &&
               t->bbs[u.argId].bb == dest && u.bbArgId == arg;
      };
      // Whether x is greater or smaller than the accumulator decides if the
      // accumulator takes x, which makes it a minimum or a maximum
      auto minmax_kind_of = [&](fir::Instr c, fir::ValueR x,
                                bool x_on_true) -> std::optional<RedKind> {
        if (!c->is(fir::InstrType::ICmp)) {
          return std::nullopt;
        }
        using P = fir::ICmpInstrSubType;
        auto pred = static_cast<P>(c->subtype);
        const bool x_first = c->args[0] == x && c->args[1] == av;
        const bool acc_first = c->args[0] == av && c->args[1] == x;
        if (!x_first && !acc_first) {
          return std::nullopt;
        }
        auto swap = [](P p) {
          switch (p) {
            case P::SGT:
              return P::SLT;
            case P::SGE:
              return P::SLE;
            case P::SLT:
              return P::SGT;
            case P::SLE:
              return P::SGE;
            case P::UGT:
              return P::ULT;
            case P::UGE:
              return P::ULE;
            case P::ULT:
              return P::UGT;
            case P::ULE:
              return P::UGE;
            default:
              return p;
          }
        };
        auto negate = [](P p) {
          switch (p) {
            case P::SGT:
              return P::SLE;
            case P::SGE:
              return P::SLT;
            case P::SLT:
              return P::SGE;
            case P::SLE:
              return P::SGT;
            case P::UGT:
              return P::ULE;
            case P::UGE:
              return P::ULT;
            case P::ULT:
              return P::UGE;
            case P::ULE:
              return P::UGT;
            default:
              return p;
          }
        };
        if (acc_first) {
          pred = swap(pred);
        }
        if (!x_on_true) {
          pred = negate(pred);
        }
        switch (pred) {
          case P::SGT:
          case P::SGE:
            return RedKind::SMax;
          case P::SLT:
          case P::SLE:
            return RedKind::SMin;
          case P::UGT:
          case P::UGE:
            return RedKind::UMax;
          case P::ULT:
          case P::ULE:
            return RedKind::UMin;
          default:
            return std::nullopt;
        }
      };
      enum class Form { Direct, Select, Phi, PhiMinMax, SelectMinMax };
      Form form = Form::Direct;
      auto next = fir::Instr{fir::Instr::invalid()};
      fir::Instr sel{fir::Instr::invalid()};
      fir::BasicBlock join{fir::BasicBlock::invalid()};
      u32 join_arg = 0;
      fir::Instr minmax_cmp{fir::Instr::invalid()};
      RedKind minmax_kind = RedKind::Add;
      const auto back = back_args[k];
      if (back.is_instr() && back.as_instr()->is(fir::InstrType::SelectInstr)) {
        sel = back.as_instr();
        const auto sb = block_of(sel->get_parent());
        if (!sb || !l.blocks[*sb].always) {
          return reject(__LINE__);
        }
        if (sel->args[2] == av) {
          next = update_of(sel->args[1]);
        } else if (sel->args[1] == av) {
          next = update_of(sel->args[2]);
        }
        form = Form::Select;
        if (!next.is_valid() && sel->args[0].is_instr() &&
            (sel->args[1] == av || sel->args[2] == av)) {
          const auto other = sel->args[1] == av ? sel->args[2] : sel->args[1];
          if (const auto kind = minmax_kind_of(sel->args[0].as_instr(), other,
                                               sel->args[1] == other)) {
            form = Form::SelectMinMax;
            minmax_cmp = sel->args[0].as_instr();
            minmax_kind = *kind;
          }
        }
      } else if (back.is_bb_arg()) {
        join = back.as_bb_arg()->get_parent();
        const auto jb = block_of(join);
        if (!jb || *jb == 0 || !l.blocks[*jb].always ||
            l.blocks[*jb].in_edges.size() != 2) {
          return reject(__LINE__);
        }
        for (u32 j = 0; j < join->args.size(); j++) {
          if (fir::ValueR{join->args[j]} == back) {
            join_arg = j;
          }
        }
        const auto &in = l.blocks[*jb].in_edges;
        const auto v0 = l.blocks[in[0].from]
                            .bb->get_terminator()
                            ->bbs[in[0].slot]
                            .args[join_arg];
        const auto v1 = l.blocks[in[1].from]
                            .bb->get_terminator()
                            ->bbs[in[1].slot]
                            .args[join_arg];
        if (v0 == av) {
          next = update_of(v1);
        } else if (v1 == av) {
          next = update_of(v0);
        }
        form = Form::Phi;
        if (!next.is_valid()) {
          // m = x > m ? x : m, the edge that passes x is the one that is taken
          // when x compares greater (or smaller) than the accumulator
          const auto other = v0 == av ? v1 : v0;
          const auto &edge_x = v0 == av ? in[1] : in[0];
          const auto &edge_acc = v0 == av ? in[0] : in[1];
          if (v0 == av || v1 == av) {
            auto controlling = [&](LoopEdge e) -> std::optional<LoopEdge> {
              for (u32 hops = 0; hops < 3; hops++) {
                const auto &from = l.blocks[e.from];
                if (from.bb->get_terminator()->is(
                        fir::InstrType::CondBranchInstr)) {
                  return e;
                }
                if (from.in_edges.size() != 1) {
                  return std::nullopt;
                }
                e = from.in_edges[0];
              }
              return std::nullopt;
            };
            const auto cx = controlling(edge_x);
            const auto ca = controlling(edge_acc);
            if (cx && ca && cx->from == ca->from && cx->slot != ca->slot &&
                l.blocks[cx->from].always) {
              auto ct = l.blocks[cx->from].bb->get_terminator();
              if (ct->args[0].is_instr() &&
                  ct->args[0].as_instr()->is(fir::InstrType::ICmp)) {
                auto c = ct->args[0].as_instr();
                if (const auto kind = minmax_kind_of(c, other, cx->slot == 0)) {
                  form = Form::PhiMinMax;
                  minmax_cmp = c;
                  minmax_kind = *kind;
                }
              }
            }
          }
        }
      } else {
        next = update_of(back);
        const auto nb =
            next.is_valid() ? block_of(next->get_parent()) : std::nullopt;
        if (!nb || !l.blocks[*nb].always) {
          return reject(__LINE__);
        }
      }
      if (!next.is_valid() && form != Form::PhiMinMax &&
          form != Form::SelectMinMax) {
        return reject(__LINE__);
      }
      for (const auto &u : av.as_bb_arg()->uses) {
        const bool ok =
            early_use(u) || (next.is_valid() && u.user == next) ||
            ((form == Form::Select || form == Form::SelectMinMax) &&
             u.user == sel) ||
            ((form == Form::PhiMinMax || form == Form::SelectMinMax) &&
             u.user == minmax_cmp) ||
            ((form == Form::Phi || form == Form::PhiMinMax) &&
             only_term_edge(u, join, join_arg));
        if (!ok) {
          return reject(__LINE__);
        }
      }
      // the users of the combined value
      TVec<fir::Use> next_uses;
      if (next.is_valid()) {
        next_uses.assign(next->uses.begin(), next->uses.end());
      }
      for (const auto &u : next_uses) {
        bool ok = early_use(u);
        switch (form) {
          case Form::Direct:
            // back edge: only into the argument it is the accumulator of
            ok = ok || (u.user == term && u.type == fir::UseType::BBArg &&
                        !(u.argId == l.back_edge && u.bbArgId != k));
            break;
          case Form::Select:
          case Form::SelectMinMax:
            ok = ok || u.user == sel;
            break;
          case Form::Phi:
          case Form::PhiMinMax:
            ok = ok || only_term_edge(u, join, join_arg);
            break;
        }
        if (!ok) {
          return reject(__LINE__);
        }
      }
      if (form != Form::Direct) {
        // the new accumulator goes around the loop and out of it
        const auto &uses = form == Form::Select || form == Form::SelectMinMax
                               ? sel->uses
                               : back.as_bb_arg()->uses;
        for (const auto &u : uses) {
          if (early_use(u)) {
            continue;
          }
          if (u.user != term || u.type != fir::UseType::BBArg ||
              (u.argId == l.back_edge && u.bbArgId != k)) {
            return reject(__LINE__);
          }
        }
      }
      n.kind = NodeKind::Reduction;
      n.shape = LaneShape::Recurrence;
      if (form == Form::PhiMinMax || form == Form::SelectMinMax) {
        n.red = minmax_kind;
      } else if (next->is(fir::InstrType::Intrinsic)) {
        switch (static_cast<fir::IntrinsicSubType>(next->subtype)) {
          case fir::IntrinsicSubType::SMin:
            n.red = RedKind::SMin;
            break;
          case fir::IntrinsicSubType::SMax:
            n.red = RedKind::SMax;
            break;
          case fir::IntrinsicSubType::UMin:
            n.red = RedKind::UMin;
            break;
          default:
            n.red = RedKind::UMax;
            break;
        }
      } else {
        switch (static_cast<BinSub>(next->subtype)) {
          case BinSub::IntMul:
          case BinSub::FloatMul:
            n.red = RedKind::Mul;
            break;
          case BinSub::And:
            n.red = RedKind::And;
            break;
          case BinSub::Or:
            n.red = RedKind::Or;
            break;
          case BinSub::Xor:
            n.red = RedKind::Xor;
            break;
          default:
            n.red = RedKind::Add;
            break;
        }
      }
      l.n_reductions++;
    }
    l.node_of[av] = static_cast<u32>(plan.nodes.size());
    plan.nodes.push_back(std::move(n));
  }
  if (!have_counter) {
    // pointer style loop: the pointer that steps forward counts the iterations
    for (u32 k = 0; k < hdr->args.size(); k++) {
      const auto &n = plan.nodes[k];
      if (n.kind == NodeKind::Induction && n.type->is_ptr() && n.stride > 0) {
        have_counter = true;
        l.counter = k;
        break;
      }
    }
  }
  if (!have_counter) {
    return reject(__LINE__);
  }

  // the lane width of the compares that the condition of an edge is made of
  auto edge_cond_bits = [&](const LoopBlock &from) -> std::optional<u32> {
    auto t = from.bb->get_terminator();
    if (!t->is(fir::InstrType::CondBranchInstr)) {
      return from.mask_bits;
    }
    const auto c = t->args[0];
    const u32 cb = mask_bits_of(c);
    if (cb == 0 || !is_vector_shape(shape_of(mc, c)) ||
        (from.mask_bits != 0 && from.mask_bits != cb)) {
      return std::nullopt;
    }
    return cb;
  };

  u32 n_instrs_total = 0;
  for (u32 bi = 0; bi < l.blocks.size(); bi++) {
    auto &blk = l.blocks[bi];
    auto bb = blk.bb;
    // the mask of the block
    if (!blk.always && blk.same_mask_as != ~0U) {
      blk.mask_bits = l.blocks[blk.same_mask_as].mask_bits;
    } else if (!blk.always) {
      u32 bits = 0;
      for (const auto &e : blk.in_edges) {
        const auto eb = edge_cond_bits(l.blocks[e.from]);
        // an edge that takes every lane would make the block unmasked
        if (!eb || *eb == 0 || (bits != 0 && bits != *eb)) {
          return reject(__LINE__);
        }
        bits = *eb;
      }
      if (bits == 0) {
        return reject(__LINE__);
      }
      blk.mask_bits = bits;
      l.mask_ops += 2 * static_cast<u32>(blk.in_edges.size());
    }
    // Block arguments of the blocks behind a branch. All edges passing the
    // same scalar (an induction step both paths computed) leave it a scalar,
    // otherwise the lanes are blended per edge.
    if (bi != 0) {
      for (u32 k = 0; k < bb->args.size(); k++) {
        fir::ValueR av{bb->args[k]};
        const auto ty = av.get_type();
        if (blk.in_edges.size() < 2) {
          return reject(__LINE__);
        }
        auto edge_arg = [&](const LoopEdge &e) {
          return l.blocks[e.from].bb->get_terminator()->bbs[e.slot].args[k];
        };
        const auto first = edge_arg(blk.in_edges[0]);
        bool same = shape_of(mc, first) != LaneShape::Varying &&
                    shape_of(mc, first) != LaneShape::Recurrence;
        for (const auto &e : blk.in_edges) {
          same = same && shape_of(mc, edge_arg(e)) != LaneShape::Varying &&
                 shape_of(mc, edge_arg(e)) != LaneShape::Recurrence &&
                 same_scalar(edge_arg(e), first, 3);
        }
        PlanNode n;
        n.kind = NodeKind::Phi;
        n.value = av;
        n.type = ty;
        n.arg_id = k;
        n.block = bi;
        if (same) {
          n.shape = shape_of(mc, first);
          if (n.shape == LaneShape::Uniform &&
              !evo.is_invariant(evo.get(first))) {
            n.shape = LaneShape::Strided;
          }
        } else {
          if (!elem_type_ok(ty)) {
            return reject(__LINE__);
          }
          for (const auto &e : blk.in_edges) {
            if (shape_of(mc, edge_arg(e)) == LaneShape::Strided) {
              return reject(__LINE__);
            }
            // every edge but the last needs a mask of the width of the data
            const auto eb = edge_cond_bits(l.blocks[e.from]);
            if (!eb || *eb != ty->get_bitwidth()) {
              return reject(__LINE__);
            }
          }
          n.shape = LaneShape::Varying;
        }
        l.node_of[av] = static_cast<u32>(plan.nodes.size());
        plan.nodes.push_back(std::move(n));
      }
    }
    BlockMemAccesses mem{bb};
    if (mem.n_barriers() != 0) {
      return reject(__LINE__);
    }
    const auto n_instrs = bb->instructions.size();
    n_instrs_total += static_cast<u32>(n_instrs) - 1;
    for (size_t idx = 0; idx + 1 < n_instrs; idx++) {
      auto instr = bb->instructions[idx];
      if (instr->is_multi_result()) {
        return reject(__LINE__);
      }
      fir::ValueR iv = instr.result();
      PlanNode n;
      n.value = iv;
      n.block = bi;
      const Recipe *recipe = find_recipe(instr->instr_type);
      const bool has_loop_recipe = recipe != nullptr && recipe->match_loop;
      bool vector_operand = false;
      for (auto a : instr->args) {
        vector_operand |= is_vector_shape(shape_of(mc, a));
      }
      if (instr->is(fir::InstrType::LoadInstr) ||
          instr->is(fir::InstrType::StoreInstr)) {
        if (!has_loop_recipe || !recipe->match_loop(mc, instr, n)) {
          debug_mem_reject(mc, instr);
          return reject(__LINE__, instr);
        }
        auto a = mem.index_of(instr);
        if (!a) {
          return reject(__LINE__);
        }
        if (blk.mask_bits != 0 &&
            (blk.mask_bits != n.type->get_bitwidth() ||
             (blk.mask_bits != 32 && blk.mask_bits != 64))) {
          // only 32 and 64 bit lanes have masked loads and stores
          return reject(__LINE__);
        }
        if (!l.early_exits.empty() && instr->is(fir::InstrType::LoadInstr) &&
            !load_in_object(evo, l, instr)) {
          return reject(__LINE__, instr);
        }
        // a group is one access over the whole record, see form_load_groups
        if (n.group_stride == 1) {
          l.accesses.push_back(
              {.instr = instr,
               .addr = evo.get(instr->args[0]),
               .size = n.type->get_size(),
               .is_store = instr->is(fir::InstrType::StoreInstr)});
        }
        l.n_vector_ops++;
      } else if (vector_operand) {
        if (!has_loop_recipe || !recipe->match_loop(mc, instr, n)) {
          return reject(__LINE__, instr);
        }
        l.n_vector_ops++;
      } else {
        // computes the value of lane 0 (addresses, induction math), copied
        if (instr->has_pot_sideeffects() || instr->pot_reads_mem() ||
            instr->result_type()->is_vec()) {
          return reject(__LINE__, instr);
        }
        n.kind = NodeKind::Scalar;
        n.type = instr->result_type();
        n.shape = evo.is_invariant(evo.get(iv)) ? LaneShape::Uniform
                                                : LaneShape::Strided;
        for (size_t i = instr->args.size(); i > 0; i--) {
          const u32 o = shape_node(mc, instr->args[i - 1]);
          if (o != ~0U) {
            n.children.push_back(o);
          }
        }
        l.n_scalar_ops++;
      }
      l.node_of[iv] = static_cast<u32>(plan.nodes.size());
      plan.nodes.push_back(std::move(n));
    }
  }
  (void)n_instrs_total;
  if (!form_load_groups(plan, l, evo)) {
    return reject(__LINE__);
  }
  for (const auto &ee : l.early_exits) {
    // the exit condition has to be a mask of the lanes that leave
    const auto eb = edge_cond_bits(l.blocks[ee.block]);
    // vmovmsk has no form for 16 bit lanes
    if (!eb || *eb == 0 || *eb == 16) {
      return reject(__LINE__);
    }
  }
  {
    const FeatureSet feature_set(env.ctx.config->target);
    count_scalar_cost(l, feature_set.features);
  }
  if (l.n_vector_ops == 0 || l.accesses.empty()) {
    return reject(__LINE__);
  }

  // an add of zext(mask) accumulates in the lanes of the mask, the lanes are
  // widened every few iterations (strips of the vector loop)
  if (trip_bw >= 32 && l.early_exits.empty()) {
    for (u32 k = 0; k < back_args.size(); k++) {
      auto &acc = plan.nodes[k];
      const auto next = back_args[k];
      if (acc.kind != NodeKind::Reduction || acc.red != RedKind::Add ||
          !acc.type->is_int() || !next.is_instr() ||
          !l.node_of.contains(next) ||
          !next.as_instr()->is(fir::BinaryInstrSubType::IntAdd) ||
          acc.value.as_bb_arg()->uses.size() != 1) {
        continue;
      }
      bool only_term = true;
      for (const auto &u : next.as_instr()->uses) {
        only_term &= u.user == term;
      }
      auto &add = plan.nodes[l.node_of.at(next)];
      const auto ai = next.as_instr();
      const auto x = ai->args[0] == acc.value ? ai->args[1] : ai->args[0];
      if (!only_term || add.kind != NodeKind::Binary ||
          !l.blocks[add.block].always || !x.is_instr() ||
          !l.node_of.contains(x) || x.as_instr()->uses.size() != 1) {
        continue;
      }
      auto &w = plan.nodes[l.node_of.at(x)];
      if (w.kind != NodeKind::Widen || w.sub != 2 ||
          !l.blocks[w.block].always || w.type != acc.type) {
        continue;
      }
      const u32 mbits = w.op_type->get_bitwidth();
      if (mbits != 8 && mbits != 16) {
        continue;
      }
      acc.narrow_bits = add.narrow_bits = w.narrow_bits = mbits;
    }
  }

  // the lane widths of the vector values
  for (const auto &n : plan.nodes) {
    if (!is_vector_shape(n.shape)) {
      continue;
    }
    // a mask has the width of the lanes that were compared
    if (n.kind != NodeKind::Cmp && n.type->is_int() &&
        n.type->get_bitwidth() == 1) {
      continue;
    }
    const u32 bits = n.kind == NodeKind::Cmp ? n.op_type->get_bitwidth()
                     : n.narrow_bits != 0    ? n.narrow_bits
                                             : n.type->get_bitwidth();
    l.min_bits = l.min_bits == 0 ? bits : std::min(l.min_bits, bits);
    l.max_bits = std::max(l.max_bits, bits);
  }
  if (l.min_bits == 0) {
    return reject(__LINE__);
  }

  // Blocks that the vector loop can reach behind the loop. Values of the loop
  // used in other blocks behind an early exit stay valid, only the scalar loop
  // gets there.
  TVec<bool> after_loop(cfg.bbrs.size(), false);
  if (!l.early_exits.empty()) {
    TVec<u32> work{cfg.get_bb_id(term->bbs[l.exit_edge].bb)};
    while (!work.empty()) {
      const u32 b = work.back();
      work.pop_back();
      if (after_loop[b]) {
        continue;
      }
      after_loop[b] = true;
      for (u32 succ : cfg.bbrs[b].succ) {
        work.push_back(succ);
      }
    }
  }
  // check the uses outside of the loop and of the vector values
  auto check_uses = [&](fir::ValueR v, const PlanNode *n) {
    const auto &uses = v.is_instr() ? v.as_instr()->uses : v.as_bb_arg()->uses;
    const bool vec = n != nullptr && is_vector_shape(n->shape) &&
                     n->kind != NodeKind::Reduction;
    for (const auto &u : uses) {
      if (early_use(u)) {
        continue;
      }
      if (!block_of(u.user->get_parent())) {
        if (l.early_exits.empty() ||
            after_loop[cfg.get_bb_id(u.user->get_parent())]) {
          return reject(__LINE__);
        }
        continue;
      }
      if (u.user->get_parent() != latch || u.user != term) {
        if (!vec || !(u.user->is(fir::InstrType::BranchInstr) ||
                      u.user->is(fir::InstrType::CondBranchInstr))) {
          continue;
        }
        // a vector value that is passed on by a branch has to end up in a
        // blended block argument, or be the condition (a mask)
        if (u.type == fir::UseType::BBArg) {
          const auto dest = u.user->bbs[u.argId].bb;
          const auto di = block_of(dest);
          if (!di || *di == 0) {
            return reject(__LINE__);
          }
        }
        continue;
      }
      if (vec) {
        // vectors leave the latch only as the next value of a reduction
        bool is_next = false;
        for (u32 k = 0; k < back_args.size(); k++) {
          is_next |=
              plan.nodes[k].kind == NodeKind::Reduction && back_args[k] == v;
        }
        if (!is_next && u.type == fir::UseType::BBArg) {
          return reject(__LINE__);
        }
      }
    }
    return true;
  };
  for (const auto &blk : l.blocks) {
    for (auto a : blk.bb->args) {
      const auto it = l.node_of.find(fir::ValueR{a});
      if (!check_uses(fir::ValueR{a}, it == l.node_of.end()
                                          ? nullptr
                                          : &plan.nodes[it->second])) {
        return reject(__LINE__);
      }
    }
    const auto n_instrs = blk.bb->instructions.size();
    for (size_t idx = 0; idx + 1 < n_instrs; idx++) {
      auto instr = blk.bb->instructions[idx];
      if (!check_uses(instr.result(),
                      &plan.nodes[l.node_of.at(instr.result())])) {
        return reject(__LINE__);
      }
    }
  }
  // values passed to the code after the loop are loop invariant or the next
  // value of an induction variable or reduction
  for (const auto &e : exit_args) {
    bool ok = !(e.is_instr() && block_of(e.as_instr()->get_parent())) &&
              !(e.is_bb_arg() && block_of(e.as_bb_arg()->get_parent()));
    for (u32 k = 0; k < back_args.size() && !ok; k++) {
      const auto &kn = plan.nodes[k];
      ok = e == back_args[k] &&
           (kn.kind == NodeKind::Induction || kn.kind == NodeKind::Reduction);
    }
    if (!ok) {
      return reject(__LINE__);
    }
  }
  for (u32 k = 0; k < back_args.size(); k++) {
    if (plan.nodes[k].kind == NodeKind::Reduction &&
        !l.node_of.contains(back_args[k])) {
      return reject(__LINE__);
    }
  }
  return true;
}

class LoopSeedProvider final : public SeedProvider {
 public:
  void scan(SeedRegion &r) final {
    if (r.loop == nullptr || !r.config.loops) {
      return;
    }
    // cheap precheck, the planner looks at the shape again
    if (r.loop->body_nodes.size() > MaxLoopBlocks ||
        r.loop->tails.size() != 1) {
      return;
    }
    Seed s;
    s.kind = SeedKind::Loop;
    s.loop = r.loop;
    seeds.push_back(std::move(s));
  }
  void finalize(const conf::CompConf & /*conf*/) final {}

  bool plan(PlanEnv &env, Seed &seed, Plan &plan) final {
    return plan_pure(env, seed, plan) && plan_finish(env, seed, plan);
  }

  bool plan_pure(PlanEnv &env, Seed &seed, Plan &plan) final {
    debug_loop(env, *seed.loop);
    const FeatureSet feature_set(env.ctx.config->target);
    const auto &features = feature_set.features;
    plan.space = LaneSpace::LoopIter;
    plan.evo_owner = std::make_unique<ScalarEvo>(*env.cfg, *seed.loop, true);
    ScalarEvo &evo = *plan.evo_owner;
    plan.evo = &evo;
    if (!build_loop_plan(env, *seed.loop, evo, plan)) {
      return reject(__LINE__);
    }
    u32 max_vf =
        plan.loop.min_bits == plan.loop.max_bits
            ? max_vector_bits(features) / plan.loop.min_bits
            : std::min(256 / plan.loop.min_bits, 1024 / plan.loop.max_bits);
    if (env.config.max_vf != 0) {
      max_vf = std::min(max_vf, env.config.max_vf);
    }
    for (u32 vf = max_vf; vf >= 2; vf /= 2) {
      if (!loop_legal(plan, vf, features)) {
        continue;
      }
      const i64 benefit =
          loop_benefit(plan, vf, features, env.config.assumed_trip);
      if (benefit <= 0) {
        continue;
      }
      plan.loop.vf_options.emplace_back(vf, benefit);
    }
    if (plan.loop.vf_options.empty()) {
      return reject(__LINE__);
    }
    return true;
  }

  bool plan_finish(PlanEnv &env, Seed &seed, Plan &plan) final {
    LoopMemDep dep{*plan.evo, env.aa, IterSpan{env.cfg, seed.loop}};
    const FeatureSet feature_set(env.ctx.config->target);
    const auto &acc = plan.loop.accesses;
    u32 best_vf = 0;
    i64 best_benefit = 0;
    TVec<LoopMemDep::RangeCheck> best_checks;
    constexpr size_t MaxRangeChecks = 4;
    for (const auto &[vf, plan_benefit] : plan.loop.vf_options) {
      if (best_vf != 0 && plan_benefit <= best_benefit) {
        continue;
      }
      i64 benefit = plan_benefit;
      bool deps_ok = true;
      TVec<LoopMemDep::RangeCheck> checks;
      for (size_t i = 0; i < acc.size() && deps_ok; i++) {
        for (size_t j = i + 1; j < acc.size() && deps_ok; j++) {
          LoopMemDep::RangeCheck rc;
          deps_ok = dep.query(acc[i], acc[j], vf, &rc) == MemDep::Independent;
          if (!deps_ok && rc.start_a != InvalidSCEV &&
              checks.size() < MaxRangeChecks) {
            checks.push_back(rc);
            deps_ok = true;
          }
          if constexpr (DebugLoopRejects) {
            if (!deps_ok) {
              fmt::println("  vf {} accesses {} and {} may overlap", vf, i, j);
            }
          }
        }
      }
      if (deps_ok && !checks.empty()) {
        benefit = loop_benefit(plan, vf, feature_set.features,
                               env.config.assumed_trip,
                               static_cast<u32>(checks.size()));
        deps_ok = benefit > 0 && (best_vf == 0 || benefit > best_benefit);
      }
      if (deps_ok) {
        best_vf = vf;
        best_benefit = benefit;
        best_checks = std::move(checks);
      }
    }
    if (best_vf == 0) {
      return reject(__LINE__);
    }
    plan.loop.assumptions.disjoint = std::move(best_checks);
    // the widened recurrences that were assumed not to wrap are checked in the
    // entry block, in 64 bit with a trip count of at most 32 bits
    for (const auto &nw : plan.evo->assumed_no_wrap()) {
      const auto rec = plan.evo->expr(nw.rec);
      if (plan.evo->expr(plan.loop.trip).bw > 32 ||
          !plan.evo->is_expandable(rec.a)) {
        return reject(__LINE__);
      }
    }
    plan.vf = best_vf;
    plan.benefit = best_benefit;
    return true;
  }
};
}  // namespace

bool assign_part_lanes(const Plan &plan, u32 vf, const Features &features,
                       TVec<u32> &pl) {
  const auto &l = plan.loop;
  const u32 reg_bits =
      l.min_bits == l.max_bits ? max_vector_bits(features) : 256;
  const auto natural = [&](u32 bits) { return std::min(vf, reg_bits / bits); };
  const u32 n_nodes = static_cast<u32>(plan.nodes.size());
  pl.assign(n_nodes, 0);
  auto node_of = [&](fir::ValueR v) -> u32 {
    const auto it = l.node_of.find(v);
    return it == l.node_of.end() ? ~0U : it->second;
  };
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &n = plan.nodes[i];
    if (!is_vector_shape(n.shape)) {
      continue;
    }
    const u32 bits = node_lane_bits(n);
    if (bits == 0) {
      return false;
    }
    pl[i] = natural(bits);
    if (n.kind == NodeKind::Load && n.group_stride > 1 &&
        (pl[i] != vf || vf * n.group_stride * bits > reg_bits)) {
      return false;
    }
    const bool instr = n.value.is_instr();
    if (n.kind == NodeKind::Store) {
      // the parts of the stored value
      const u32 v = node_of(n.value.as_instr()->args[1]);
      if (v != ~0U && is_vector_shape(plan.nodes[v].shape)) {
        pl[i] = pl[v];
      }
    } else if (n.kind == NodeKind::ITrunc) {
      pl[i] = pl[node_of(n.value.as_instr()->args[0])];
      // the parts of a truncation that something else than a store uses are
      // joined into full registers
      for (const auto &u : n.value.as_instr()->uses) {
        if (!u.user->is(fir::InstrType::StoreInstr) ||
            u.type != fir::UseType::NormalArg || u.argId != 1) {
          pl[i] = std::max(pl[i], natural(bits));
          break;
        }
      }
    } else if (n.kind == NodeKind::Load && instr &&
               l.blocks[n.block].mask_bits == 0) {
      // only widened: load the lanes of one part of the wide result
      u32 want = 0;
      bool all_widen = n.value.as_instr()->get_n_uses() != 0;
      for (const auto &u : n.value.as_instr()->uses) {
        const u32 w = u.user->is_multi_result() || !u.user->has_result()
                          ? ~0U
                          : node_of(u.user.result());
        if (w == ~0U || plan.nodes[w].kind != NodeKind::Widen) {
          all_widen = false;
          break;
        }
        const u32 wb = natural(plan.nodes[w].type->get_bitwidth());
        if (want != 0 && want != wb) {
          all_widen = false;
          break;
        }
        want = wb;
      }
      if (all_widen && want < pl[i]) {
        pl[i] = want;
      }
    }
  }
  // the parts have to be registers
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &n = plan.nodes[i];
    if (!is_vector_shape(n.shape)) {
      continue;
    }
    if (n.kind == NodeKind::Store) {
      // a stored uniform or strided value is broadcast (plus iota) in the parts
      // of the store, which have to be full registers
      const u32 v = node_of(n.value.as_instr()->args[1]);
      const u32 sbits = node_lane_bits(n);
      if ((v == ~0U || !is_vector_shape(plan.nodes[v].shape)) &&
          sbits * pl[i] != 128 && sbits * pl[i] != 256 &&
          !(reg_bits == 512 && sbits * pl[i] == 512)) {
        return false;
      }
      continue;
    }
    const u32 bits = node_lane_bits(n);
    const bool partial_ok = n.kind == NodeKind::ITrunc ||
                            (n.kind == NodeKind::Load && pl[i] < natural(bits));
    if (partial_ok ? !partial_vec_ok(bits, pl[i])
                   : (bits * pl[i] != 128 && bits * pl[i] != 256 &&
                      !(reg_bits == 512 && bits * pl[i] == 512))) {
      return false;
    }
  }
  // operands and users agree on the parts
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &n = plan.nodes[i];
    if (!is_vector_shape(n.shape)) {
      continue;
    }
    if (n.kind == NodeKind::Reduction) {
      continue;
    }
    if (!n.value.is_instr()) {
      continue;
    }
    const auto instr = n.value.as_instr();
    for (size_t a = 0; a < instr->args.size(); a++) {
      const u32 j = node_of(instr->args[a]);
      if (j == ~0U || !is_vector_shape(plan.nodes[j].shape)) {
        continue;
      }
      if (n.kind == NodeKind::Store && a == 0) {
        continue;
      }
      if (n.kind == NodeKind::Widen) {
        if (pl[j] < pl[i] || pl[j] % pl[i] != 0) {
          return false;
        }
      } else if (n.kind == NodeKind::ITrunc) {
        if (pl[i] < pl[j] || pl[i] % pl[j] != 0) {
          return false;
        }
      } else if (n.kind == NodeKind::Select && a == 0) {
        // a mask of narrower lanes is widened
        if (pl[j] < pl[i] || pl[j] % pl[i] != 0) {
          return false;
        }
      } else if (n.kind == NodeKind::Store) {
        // stores take any parts
      } else if (pl[j] != pl[i]) {
        return false;
      }
    }
  }
  // a truncation that is more than one part only feeds stores, anything else
  // would have to combine its partial results
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &n = plan.nodes[i];
    if (n.kind != NodeKind::ITrunc ||
        pl[i] != pl[node_of(n.value.as_instr()->args[0])] || pl[i] == vf) {
      continue;
    }
    for (const auto &u : n.value.as_instr()->uses) {
      if (!u.user->is(fir::InstrType::StoreInstr) ||
          u.type != fir::UseType::NormalArg || u.argId != 1) {
        return false;
      }
    }
  }
  // accumulators and phis take the parts of the values they are fed
  const auto &back_args = l.latch->get_terminator()->bbs[l.back_edge].args;
  for (u32 k = 0; k < back_args.size(); k++) {
    if (plan.nodes[k].kind != NodeKind::Reduction) {
      continue;
    }
    const u32 j = node_of(back_args[k]);
    if (j == ~0U || pl[j] != pl[k]) {
      return false;
    }
  }
  for (u32 i = 0; i < n_nodes; i++) {
    const auto &n = plan.nodes[i];
    if (n.kind != NodeKind::Phi || !is_vector_shape(n.shape)) {
      continue;
    }
    for (const auto &e : l.blocks[n.block].in_edges) {
      const auto v =
          l.blocks[e.from].bb->get_terminator()->bbs[e.slot].args[n.arg_id];
      const u32 j = node_of(v);
      if (j != ~0U && is_vector_shape(plan.nodes[j].shape) && pl[j] != pl[i]) {
        return false;
      }
    }
  }
  return true;
}

u32 max_vector_bits(const conf::Target::Features &features) {
  return features.avx512f ? 512 : 256;
}

std::unique_ptr<SeedProvider> make_loop_seeds() {
  return std::make_unique<LoopSeedProvider>();
}

bool route_exit_uses(fir::Context &ctx, CFG &cfg, LoopInfo &loop) {
  if (loop.body_nodes.size() != 1 || loop.tails.size() != 1 ||
      loop.head != loop.tails[0]) {
    return false;
  }
  auto hdr = cfg.bbrs[loop.head].bb;
  auto term = hdr->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr) || term->bbs.size() != 2) {
    return false;
  }
  const u16 exit_edge = term->bbs[0].bb == hdr ? 1 : 0;
  auto exit_bb = term->bbs[exit_edge].bb;
  if (exit_bb == hdr || term->bbs[1 - exit_edge].bb != hdr ||
      cfg.bbrs[cfg.get_bb_id(exit_bb)].pred.size() != 1) {
    return false;
  }
  bool changed = false;
  const size_t n_instrs = hdr->instructions.size();
  for (size_t idx = 0; idx + 1 < n_instrs; idx++) {
    auto instr = hdr->instructions[idx];
    if (instr.is_multi_result() || instr.result_type()->is_void()) {
      continue;
    }
    bool used_outside = false;
    for (const auto &u : instr->uses) {
      used_outside |= u.user->get_parent() != hdr;
    }
    if (!used_outside) {
      continue;
    }
    auto arg = ctx->storage.insert_bb_arg(
        fir::BBArgumentData{exit_bb, instr.result_type()});
    exit_bb.add_arg(arg);
    term.add_bb_arg(exit_edge, instr.result());
    instr.result().replace_uses_outside_block(hdr, fir::ValueR{arg});
    changed = true;
  }
  return changed;
}

bool route_early_exit_uses(fir::Context &ctx, CFG &cfg, Dominators &dom,
                           LoopInfo &loop) {
  if (loop.tails.size() != 1) {
    return false;
  }
  // every exit edge goes to one block that only the loop reaches
  struct ExitEdge {
    fir::BasicBlock from;
    u32 from_node;
    u16 slot;
  };
  TVec<ExitEdge> edges;
  auto exit_bb = fir::BasicBlock{fir::BasicBlock::invalid()};
  for (u32 node : loop.body_nodes) {
    auto t = cfg.bbrs[node].bb->get_terminator();
    for (u16 slot = 0; slot < t->bbs.size(); slot++) {
      const auto target = t->bbs[slot].bb;
      if (loop.contains(cfg.get_bb_id(target))) {
        continue;
      }
      if (exit_bb.is_valid() && exit_bb != target) {
        return false;
      }
      exit_bb = target;
      edges.push_back(
          {.from = cfg.bbrs[node].bb, .from_node = node, .slot = slot});
    }
  }
  if (edges.size() < 2) {
    return false;
  }
  for (u32 pred : cfg.bbrs[cfg.get_bb_id(exit_bb)].pred) {
    if (!loop.contains(pred)) {
      return false;
    }
  }
  auto route = [&](fir::ValueR v, u32 def_node) {
    TVec<fir::Use> outside;
    const auto &uses = v.is_instr() ? v.as_instr()->uses : v.as_bb_arg()->uses;
    for (const auto &u : uses) {
      if (!loop.contains(cfg.get_bb_id(u.user->get_parent()))) {
        outside.push_back(u);
      }
    }
    if (outside.empty()) {
      return false;
    }
    for (const auto &e : edges) {
      if (!dom.dominates(def_node, e.from_node)) {
        return false;
      }
    }
    auto arg =
        ctx->storage.insert_bb_arg(fir::BBArgumentData{exit_bb, v.get_type()});
    exit_bb.add_arg(arg);
    for (const auto &e : edges) {
      e.from->get_terminator().add_bb_arg(e.slot, v);
    }
    for (auto &u : outside) {
      u.replace_use(fir::ValueR{arg});
    }
    return true;
  };
  bool changed = false;
  for (u32 node : loop.body_nodes) {
    auto bb = cfg.bbrs[node].bb;
    for (auto a : bb->args) {
      changed |= route(fir::ValueR{a}, node);
    }
    const size_t n_instrs = bb->instructions.size();
    for (size_t idx = 0; idx + 1 < n_instrs; idx++) {
      auto instr = bb->instructions[idx];
      if (instr.is_multi_result() || instr.result_type()->is_void()) {
        continue;
      }
      changed |= route(instr.result(), node);
    }
  }
  return changed;
}

bool widen_bool_reductions(fir::Context &ctx, fir::Function &func, CFG &cfg,
                           LoopInfo &loop) {
  if (loop.body_nodes.size() != 1 || loop.tails.size() != 1 ||
      loop.head != loop.tails[0]) {
    return false;
  }
  auto hdr = cfg.bbrs[loop.head].bb;
  auto term = hdr->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr) || term->bbs.size() != 2 ||
      term->bbs[0].bb == term->bbs[1].bb) {
    return false;
  }
  const u16 back_edge = term->bbs[0].bb == hdr ? 0 : 1;
  const u16 exit_edge = 1 - back_edge;
  if (term->bbs[back_edge].bb != hdr) {
    return false;
  }
  using BS = fir::BinaryInstrSubType;
  const auto i8 = ctx->get_int_type(8);
  auto is_const_bool = [](fir::ValueR v, bool val) {
    return v.is_constant() && v.as_constant()->is_int() &&
           (v.as_constant()->as_int_sat() != 0) == val;
  };
  auto is_cmp_here = [&](fir::ValueR v) {
    return v.is_instr() && v.as_instr()->is(fir::InstrType::ICmp) &&
           v.as_instr()->get_parent() == hdr;
  };
  // value known to be 0 or 1
  auto is_bool8 = [&](fir::ValueR v) {
    if (v.is_constant()) {
      return v.is_constant_int(0) || v.is_constant_int(1);
    }
    if (!v.is_instr()) {
      return false;
    }
    auto i = v.as_instr();
    if (i->is(fir::InstrType::ZExt)) {
      return i->args[0].get_type()->get_bitwidth() == 1;
    }
    return i->is(fir::InstrType::BinaryInstr) &&
           static_cast<BS>(i->subtype) == BS::And &&
           (i->args[0].is_constant_int(1) || i->args[1].is_constant_int(1));
  };
  // one step of the accumulator chain: the compare, the operation and the
  // previous value
  struct Link {
    fir::Instr instr;
    fir::ValueR cmp;
    BS sub;
    fir::ValueR prev;
  };
  auto match_link = [&](fir::ValueR v, std::optional<Link> &out) {
    out.reset();
    if (!v.is_instr() || v.as_instr()->get_parent() != hdr) {
      return;
    }
    auto i = v.as_instr();
    if (i->is(fir::InstrType::BinaryInstr) && i->args.size() == 2) {
      const auto sub = static_cast<BS>(i->subtype);
      if (sub != BS::Or && sub != BS::And) {
        return;
      }
      if (is_cmp_here(i->args[1]) && !is_cmp_here(i->args[0])) {
        out = Link{i, i->args[1], sub, i->args[0]};
      } else if (is_cmp_here(i->args[0]) && !is_cmp_here(i->args[1])) {
        out = Link{i, i->args[0], sub, i->args[1]};
      }
    } else if (i->is(fir::InstrType::SelectInstr) && is_cmp_here(i->args[0])) {
      if (is_const_bool(i->args[1], true) && !i->args[2].is_constant()) {
        out = Link{i, i->args[0], BS::Or, i->args[2]};
      } else if (is_const_bool(i->args[2], false) &&
                 !i->args[1].is_constant()) {
        out = Link{i, i->args[0], BS::And, i->args[1]};
      }
    }
  };
  bool changed = false;
  for (u32 k = 0; k < hdr->args.size(); k++) {
    const fir::ValueR acc{hdr->args[k]};
    const auto ty = acc.get_type();
    const bool narrow = ty->is_int() && ty->get_bitwidth() == 1;
    const bool byte = ty->is_int() && ty->get_bitwidth() == 8;
    if ((!narrow && !byte) || acc.get_n_uses() != 1) {
      continue;
    }
    // the chain from the back edge value down to the accumulator
    TVec<Link> chain;
    fir::ValueR cur = term->bbs[back_edge].args[k];
    bool ok = true;
    while (ok && cur != acc) {
      std::optional<Link> l;
      match_link(cur, l);
      ok = l && chain.size() < 8 &&
           (chain.empty() ||
            (l->sub == chain[0].sub && l->instr.result().get_n_uses() == 1));
      if (ok) {
        chain.push_back(*l);
        cur = l->prev;
      }
    }
    if (!ok || chain.empty()) {
      continue;
    }
    // chain[0] is the last link, the one the back edge takes
    const auto upd = chain[0].instr;
    const BS sub = chain[0].sub;
    // the update only leaves through the latch, a byte accumulator may also
    // be truncated to a bool for the exit
    bool uses_ok = true;
    TVec<fir::Instr> truncs;
    for (const auto &u : *upd.result().get_uses()) {
      if (u.user == term && u.type == fir::UseType::BBArg) {
        uses_ok &= u.argId != back_edge || u.bbArgId == k;
      } else if (byte && u.type == fir::UseType::NormalArg &&
                 u.user->is(fir::InstrType::ITrunc) &&
                 u.user->get_parent() == hdr &&
                 u.user.result_type()->get_bitwidth() == 1 &&
                 u.user.result().get_n_uses() == 1 &&
                 (*u.user.result().get_uses())[0].user == term &&
                 (*u.user.result().get_uses())[0].argId == exit_edge) {
        truncs.push_back(u.user);
      } else {
        uses_ok = false;
      }
    }
    if (!uses_ok) {
      continue;
    }
    if (byte) {
      // the byte has to be a bool for or / and of masks to be the same
      for (const auto p : cfg.bbrs[loop.head].pred) {
        if (cfg.bbrs[p].bb == hdr) {
          continue;
        }
        auto pterm = cfg.bbrs[p].bb->get_terminator();
        for (const auto &e : pterm->bbs) {
          uses_ok &= e.bb != hdr || is_bool8(e.args[k]);
        }
      }
      if (!uses_ok) {
        continue;
      }
    }
    if (narrow) {
      for (const auto p : cfg.bbrs[loop.head].pred) {
        if (cfg.bbrs[p].bb == hdr) {
          continue;
        }
        auto pterm = cfg.bbrs[p].bb->get_terminator();
        for (u16 e = 0; e < pterm->bbs.size(); e++) {
          if (pterm->bbs[e].bb != hdr) {
            continue;
          }
          fir::Builder pb(pterm);
          pterm.replace_bb_arg(e, k, pb.build_zext(pterm->bbs[e].args[k], i8));
        }
      }
      hdr->args[k]->_type = i8;
    }
    // the chain again, from the accumulator to the last link
    fir::Builder b(upd);
    fir::ValueR wide = acc;
    for (size_t i = chain.size(); i-- > 0;) {
      wide = b.build_binary_op(wide, b.build_zext(chain[i].cmp, i8), sub);
    }
    // the exit edge goes through a new block when the exit does not take the
    // wide value as it is
    const auto old_args = term->bbs[exit_edge].args;
    bool through_block = !truncs.empty();
    for (const auto &a : old_args) {
      through_block |= narrow && a == fir::ValueR{upd.result()};
    }
    term.replace_bb_arg(back_edge, k, wide);
    if (through_block) {
      auto exit_bb = term->bbs[exit_edge].bb;
      auto mid = ctx->storage.insert_bb(fir::BasicBlockData{&func});
      auto marg = fir::ValueR{mid.add_arg(ctx->storage.insert_bb_arg(mid, i8))};
      fir::Builder mb{mid};
      auto br_args = old_args;
      for (auto &a : br_args) {
        for (const auto &t : truncs) {
          if (a == t.result()) {
            a = mb.build_itrunc(marg, ctx->get_int_type(1));
          }
        }
        if (a == upd.result()) {
          a = narrow ? mb.build_int_cmp(
                           marg, fir::ValueR{ctx->get_constant_value(0, i8)},
                           fir::ICmpInstrSubType::NE)
                     : marg;
        }
      }
      auto br = mb.build_branch(exit_bb);
      for (const auto &a : br_args) {
        br.add_bb_arg(0, a);
      }
      term.replace_bb(exit_edge, mid, false);
      term.add_bb_arg(exit_edge, wide);
      func.basic_blocks.push_back(mid);
    } else {
      upd.result().replace_all_uses(wide);
    }
    for (auto t : truncs) {
      t.destroy();
    }
    for (auto &l : chain) {
      l.instr.destroy();
    }
    changed = true;
  }
  return changed;
}

}  // namespace foptim::optim::vec
