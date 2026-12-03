#include "reg_alloc.hpp"

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <ranges>

#include "mir/analysis/block_info.hpp"
#include "mir/analysis/cfg.hpp"
#include "mir/analysis/live_variables.hpp"
#include "mir/instr.hpp"
#include "mir/optim/calling_conv.hpp"
#include "mir/optim/reg_alloc.hpp"
#include "mir/optim/reg_alloc_solver.hpp"
#include "utils/set.hpp"
#include "utils/todo.hpp"
#include "utils/types.hpp"
#include "utils/verbosity.hpp"

namespace foptim::fmir {
void replace_vargs(FVec<MBB> &bbs, const TMap<u64, CReg> &reg_mapping) {
  for (auto &bb : bbs) {
    for (auto &instr : bb.instrs) {
      replace_vargs(instr, reg_mapping);
    }
  }
}

void replace_vargs(MInstr &instr, const TMap<u64, CReg> &reg_mapping) {
  for (u32 i = 0; i < instr.n_args; i++) {
    switch (instr.args[i].type) {
      case MArgument::ArgumentType::StackSlot:
      case MArgument::ArgumentType::Imm:
      case MArgument::ArgumentType::Label:
      case MArgument::ArgumentType::MemLabel:
      case MArgument::ArgumentType::MemImmLabel:
      case MArgument::ArgumentType::MemImm:
        break;
      case MArgument::ArgumentType::VReg:
      case MArgument::ArgumentType::MemImmVReg:
      case MArgument::ArgumentType::MemVReg: {
        auto reg = instr.args[i].reg;
        if (!reg.is_concrete() && reg_mapping.contains(reg.virt_id())) {
          instr.args[i].reg.rty = VReg::RegType::Concrete;
          instr.args[i].reg.conc.creg = reg_mapping.at(reg.virt_id());
        }
        break;
      }
      case MArgument::ArgumentType::MemVRegVRegScale:
      case MArgument::ArgumentType::MemImmVRegVReg:
      case MArgument::ArgumentType::MemVRegVReg:
      case MArgument::ArgumentType::MemImmVRegVRegScale: {
        auto reg = instr.args[i].reg;
        auto indx = instr.args[i].indx;
        if (!reg.is_concrete() && reg_mapping.contains(reg.virt_id())) {
          instr.args[i].reg.rty = VReg::RegType::Concrete;
          instr.args[i].reg.conc.creg = reg_mapping.at(reg.virt_id());
        }
        if (!indx.is_concrete() && reg_mapping.contains(indx.virt_id())) {
          instr.args[i].indx.rty = VReg::RegType::Concrete;
          instr.args[i].indx.conc.creg = reg_mapping.at(indx.virt_id());
        }
        break;
      }
      case MArgument::ArgumentType::MemLabelVregScale:
      case MArgument::ArgumentType::MemLabelVreg:
      case MArgument::ArgumentType::MemImmVRegScale: {
        auto indx = instr.args[i].indx;
        if (!indx.is_concrete() && reg_mapping.contains(indx.virt_id())) {
          instr.args[i].indx.rty = VReg::RegType::Concrete;
          instr.args[i].indx.conc.creg = reg_mapping.at(indx.virt_id());
        }
        break;
      }
    }
  }
}

void replace_varg(MInstr &instr, u64 from, VReg to, bool keep_type) {
  const auto replace = [from, to, keep_type](VReg &reg) -> void {
    if (!reg.is_concrete() && from == reg.virt_id()) {
      if (keep_type) {
        auto orig_type = reg.ty;
        reg = to;
        reg.ty = orig_type;
      } else {
        reg = to;
      }
    }
  };

  for (u32 i = 0; i < instr.n_args; i++) {
    switch (instr.args[i].type) {
      case MArgument::ArgumentType::StackSlot:
      case MArgument::ArgumentType::Imm:
      case MArgument::ArgumentType::Label:
      case MArgument::ArgumentType::MemLabel:
      case MArgument::ArgumentType::MemImmLabel:
      case MArgument::ArgumentType::MemImm:
        break;
      case MArgument::ArgumentType::VReg:
      case MArgument::ArgumentType::MemImmVReg:
      case MArgument::ArgumentType::MemVReg: {
        replace(instr.args[i].reg);
        break;
      }
      case MArgument::ArgumentType::MemVRegVRegScale:
      case MArgument::ArgumentType::MemImmVRegVReg:
      case MArgument::ArgumentType::MemVRegVReg:
      case MArgument::ArgumentType::MemImmVRegVRegScale: {
        replace(instr.args[i].reg);
        replace(instr.args[i].indx);
        break;
      }
      case MArgument::ArgumentType::MemLabelVregScale:
      case MArgument::ArgumentType::MemLabelVreg:
      case MArgument::ArgumentType::MemImmVRegScale: {
        replace(instr.args[i].indx);
        break;
      }
    }
  }
}

namespace {
// which registers the calling convention saves for the caller / the callee
const std::array<u8, numRegs> &save_classes() {
  static const auto table = CCallHelper.save_classes();
  return table;
}

// What the cost model needs to know about the function
struct CostModelInput {
  // execution weight of every block
  TVec<f32> block_weights;
  // virtual register uid -> weight of the calls it is alive across
  TMap<size_t, f32> call_crossings;
  // virtual registers with a bigger id were created by spilling
  u64 first_spill_temp_id = 0;
};

void setup_costs(const MFunc &func, CostGraph &graph, const RegColl &lifetimes,
                 const CostModelInput &model) {
  graph.node_costs.reserve(lifetimes.size());
  graph.neighbours.reserve(lifetimes.size());
  graph.node_uid.reserve(lifetimes.size());
  graph.active.reserve(lifetimes.size());
  graph.active_pos.reserve(lifetimes.size());
  for (size_t i = 0; i < lifetimes.size(); i++) {
    const VReg reg = lifetimes.reg(i);
    const auto &coll = lifetimes.set(i);
    auto uid = reg_to_uid(reg);
    u32 node = graph.node(uid);
    graph.set_kind(node, kind_of(reg));

    for (auto c : coll) {
      if (c != uid) {
        // every edge is seen from both endpoints, only register it for the
        // first sighting
        u32 other = graph.node(c);
        if (!graph.has_conn(node, other)) {
          // implicit interference matrix, nothing to store
          graph.add_edge(node, other, CostMatrix{});
        }
      }
    }
  }

  // ensure every vreg is represented even the ones without collisions and
  // make cost reductions, while at it count how often (weighted by how often
  // the block runs) every vreg is used
  TVec<f32> use_weight;
  f32 weight = 1.F;
  const auto ensure_node = [&graph, &use_weight, &weight](const VReg &reg) {
    if (reg.is_concrete()) {
      return;
    }
    auto reg_id = reg_to_uid(reg);
    if (!graph.has_node(reg_id)) {
      u32 node = graph.node(reg_id);
      graph.set_kind(node, kind_of(reg));
    }
    u32 node = graph.node(reg_id);
    if (node >= use_weight.size()) {
      use_weight.resize(graph.n_nodes(), 0.F);
    }
    use_weight[node] += weight;
  };
  for (size_t bb_id = 0; bb_id < func.bbs.size(); bb_id++) {
    weight = model.block_weights[bb_id];
    for (const auto &instr : func.bbs[bb_id].instrs) {
      for (size_t i_arg = 0; i_arg < instr.n_args; i_arg++) {
        switch (instr.args[i_arg].type) {
          case MArgument::ArgumentType::StackSlot:
          case MArgument::ArgumentType::Imm:
          case MArgument::ArgumentType::Label:
          case MArgument::ArgumentType::MemLabel:
          case MArgument::ArgumentType::MemImmLabel:
          case MArgument::ArgumentType::MemImm:
            break;
          case MArgument::ArgumentType::VReg:
          case MArgument::ArgumentType::MemImmVReg:
          case MArgument::ArgumentType::MemVReg:
            ensure_node(instr.args[i_arg].reg);
            break;
          case MArgument::ArgumentType::MemVRegVRegScale:
          case MArgument::ArgumentType::MemImmVRegVReg:
          case MArgument::ArgumentType::MemVRegVReg:
          case MArgument::ArgumentType::MemImmVRegVRegScale:
            ensure_node(instr.args[i_arg].reg);
            ensure_node(instr.args[i_arg].indx);
            break;
          case MArgument::ArgumentType::MemLabelVregScale:
          case MArgument::ArgumentType::MemLabelVreg:
          case MArgument::ArgumentType::MemImmVRegScale:
            ensure_node(instr.args[i_arg].indx);
            break;
        }
      }

      // discount move like instructions between registers to keep in same
      // regisrer
      if ((instr.is(GBaseSubtype::mov) || instr.is(GBaseSubtype::ret_setup) ||
           instr.is(GBaseSubtype::arg_setup)) &&
          instr.args[0].isReg() && instr.args[1].isReg()) {
        auto r0_uid = reg_to_uid(instr.args[0].reg);
        auto r1_uid = reg_to_uid(instr.args[1].reg);
        if (r0_uid == r1_uid) {
          continue;
        }
        u32 r0 = graph.node(r0_uid);
        u32 r1 = graph.node(r1_uid);
        graph.add_copy_discount(r0, r1);
      }
    }
  }

  use_weight.resize(graph.n_nodes(), 0.F);
  const auto &save_class = save_classes();
  for (u32 node = 0; node < graph.n_nodes(); node++) {
    if (graph.is_concrete(node)) {
      continue;
    }
    const u64 uid = graph.node_uid[node];
    NodeCostInfo info;
    info.use_weight = use_weight[node];
    if (auto it = model.call_crossings.find(uid);
        it != model.call_crossings.end()) {
      info.call_crossings = it->second;
    }
    info.unspillable = uid_to_reg(uid).virt_id() > model.first_spill_temp_id;
    apply_cost_model(graph.node_costs[node], graph.node_kind[node], info,
                     save_class);
  }
}

// the solver only treats `mov d, s` as a preference, so some copies between
// registers that do not interfere (this includes the copy in front of every two
// address instruction) end up with different registers. After coloring try to
// give one side the register of the other, if that is free among all of its
// neighbours. Hottest copies first.
void coalesce_copies(const MFunc &func, const CostModelInput &model,
                     const RegColl &lifetimes, TMap<u64, CReg> &assignment) {
  struct Copy {
    VReg dst, src;
    f32 weight;
  };
  TVec<Copy> copies;
  for (size_t bb_id = 0; bb_id < func.bbs.size(); bb_id++) {
    for (const auto &instr : func.bbs[bb_id].instrs) {
      if (!instr.is(GBaseSubtype::mov) || instr.n_args != 2 ||
          !instr.args[0].isReg() || !instr.args[1].isReg()) {
        continue;
      }
      const auto d = instr.args[0].reg;
      const auto s = instr.args[1].reg;
      if (d.is_concrete() || s.is_concrete() || d == s ||
          kind_of(d) != kind_of(s) || !assignment.contains(d.virt_id()) ||
          !assignment.contains(s.virt_id())) {
        continue;
      }
      if (!lifetimes.contains(d) || lifetimes.collides(d, reg_to_uid(s))) {
        continue;
      }
      copies.push_back({d, s, model.block_weights[bb_id]});
    }
  }
  if (copies.empty()) {
    return;
  }
  std::stable_sort(
      copies.begin(), copies.end(),
      [](const Copy &a, const Copy &b) { return a.weight > b.weight; });

  const auto &save_class = save_classes();
  const auto try_move = [&](VReg as_vreg, CReg to) {
    const u64 vid = as_vreg.virt_id();
    const auto from = assignment.at(vid);
    const auto &dom = kKinds[kind_of(as_vreg)];
    if (to == CReg::Virtual || dom.local[static_cast<u8>(to)] == kNoLocal) {
      return false;
    }
    // a value that lives across calls must stay in the same kind of register
    if (save_class[static_cast<u8>(to)] != save_class[static_cast<u8>(from)]) {
      auto it = model.call_crossings.find(reg_to_uid(as_vreg));
      if (it != model.call_crossings.end() && it->second > 0) {
        return false;
      }
    }
    for (auto n : lifetimes.at(as_vreg)) {
      const auto other = uid_to_reg(n);
      if (other.is_concrete()) {
        if (other.c_reg() == to) {
          return false;
        }
      } else if (auto it = assignment.find(other.virt_id());
                 it != assignment.end() && it->second == to) {
        return false;
      }
    }
    assignment[vid] = to;
    return true;
  };

  // moving one copy can enable another one
  for (size_t round = 0; round < 2; round++) {
    bool changed = false;
    for (const auto &c : copies) {
      const auto rd = assignment.at(c.dst.virt_id());
      const auto rs = assignment.at(c.src.virt_id());
      if (rd == rs) {
        continue;
      }
      changed |= try_move(c.dst, rs) || try_move(c.src, rd);
    }
    if (!changed) {
      break;
    }
  }
}

bool handle_spill_addr_mode(FVec<MInstr> &bbm, size_t &instr_id,
                            VReg spill_vreg, u64 stack_slot_id) {
  // try to spill by replacing th register usage in the instruction if posssible
  // with a memory address to the spill register
  auto &instr = bbm[instr_id];
  if (instr.is(GBaseSubtype::mov) || instr.is(GBaseSubtype::arg_setup) ||
      instr.is(GArithSubtype::add2) || instr.is(GArithSubtype::lor2) ||
      instr.is(GArithSubtype::lxor2) || instr.is(GArithSubtype::land2) ||
      instr.is(GArithSubtype::mul2) || instr.is(GArithSubtype::sub2) ||
      instr.is(GConvSubtype::itrunc) || instr.is(GBaseSubtype::ret_setup)) {
    auto &a0 = instr.args[0];
    auto &a1 = instr.args[1];
    // TODO: tehcnically if the argument youre modifying is mem you can in some
    // cases update it
    if (a0.isMem() || a1.isMem()) {
      return false;
    }
    if (a0.uses_same_vreg(spill_vreg)) {
      // imul needs a register destination for first
      if (instr.is(GArithSubtype::mul2)) {
        return false;
      }
      // the destination of a truncation is narrower than its source, the slot
      // must only be written with the destination size
      const bool own_type =
          instr.is(GConvSubtype::itrunc) || a1.ty == Type::INVALID;
      // never write more than the destination holds (mov i32, xmm only moves
      // 4 bytes but the source is the whole vector), let the normal spill
      // path insert a correctly sized temp instead
      if (!own_type && a0.ty != Type::INVALID && a1.ty != Type::INVALID &&
          get_size(a1.ty) > get_size(a0.ty)) {
        return false;
      }
      // a 64 bit immediate cannot be stored to memory directly
      if (a1.isImm() && get_size(own_type ? a0.ty : a1.ty) == 8 &&
          (a1.is_fp() || static_cast<i64>(a1.imm) !=
                             static_cast<i64>(static_cast<i32>(a1.imm)))) {
        return false;
      }
      a0 = MArgument::stack_slot(stack_slot_id, own_type ? a0.ty : a1.ty);
      return true;
    }
    if (a1.uses_same_vreg(spill_vreg)) {
      // never read more than the slot holds
      if (a0.ty != Type::INVALID && a1.ty != Type::INVALID &&
          get_size(a0.ty) > get_size(a1.ty)) {
        return false;
      }
      // a narrow register destination is written whole by a zero extending
      // load, a narrow mov would keep its upper bits
      if (instr.is(GBaseSubtype::mov) && a0.isReg() && a0.reg.is_gor_reg() &&
          (a0.ty == Type::Int8 || a0.ty == Type::Int16)) {
        a1 = MArgument::stack_slot(stack_slot_id, a0.ty);
        a0.ty = Type::Int32;
        a0.reg = a0.reg.retype(Type::Int32);
        instr.bop = GOpcode::GConv;
        instr.sop = static_cast<u32>(GConvSubtype::mov_zx);
        return true;
      }
      a1 = MArgument::stack_slot(stack_slot_id,
                                 a0.ty == Type::INVALID ? a1.ty : a0.ty);
      return true;
    }
  } else if (instr.is(GVecSubtype::vadd) || instr.is(GVecSubtype::vsub) ||
             instr.is(GVecSubtype::vmul) || instr.is(GVecSubtype::vdiv) ||
             instr.is(GVecSubtype::fMin) || instr.is(GVecSubtype::fMax)) {
    auto &a2 = instr.args[2];
    // the packed form reads 16 bytes, the slot of a partial vector is smaller
    if (a2.isMem() || !a2.uses_same_vreg(spill_vreg) ||
        (vec_lane_bits(a2.ty) != 0 && get_size(a2.ty) < 16)) {
      return false;
    }
    a2 = MArgument::stack_slot(stack_slot_id, a2.ty);
    return true;
  } else if (instr.is(X86Subtype::vpcmpeq) && instr.n_args == 3) {
    auto &a0 = instr.args[0];
    auto &a1 = instr.args[1];
    auto &a2 = instr.args[2];
    if (a0.isMem() || a1.isMem() || a2.isMem() ||
        a0.uses_same_vreg(spill_vreg) ||
        a1.uses_same_vreg(spill_vreg) == a2.uses_same_vreg(spill_vreg)) {
      return false;
    }
    if (a1.uses_same_vreg(spill_vreg)) {
      std::swap(a1, a2);
    }
    if (vec_lane_bits(a2.ty) != 0 && get_size(a2.ty) < 16) {
      std::swap(a1, a2);
      return false;
    }
    a2 = MArgument::stack_slot(stack_slot_id, a2.ty);
    return true;
  } else if (instr.is(GArithSubtype::udiv) || instr.is(GArithSubtype::idiv) ||
             instr.is(GArithSubtype::umulh) || instr.is(GArithSubtype::smulh)) {
    auto &a3 = instr.args[3];
    if (a3.isMem()) {
      return false;
    }
    ASSERT(a3.uses_same_vreg(spill_vreg));
    a3 = MArgument::stack_slot(stack_slot_id, a3.ty);
    return true;
  } else if (instr.is(GConvSubtype::mov_zx) || instr.is(GConvSubtype::mov_sx)
             //||instr.is(X86Subtype::vpcmpeq)
  ) {
    auto &a1 = instr.args[1];
    // TODO: tehcnically if the argument youre modifying is mem you can in some
    // cases update it
    if (a1.isMem() || !a1.uses_same_vreg(spill_vreg)) {
      return false;
    }
    a1 = MArgument::stack_slot(stack_slot_id, a1.ty);
    return true;
  } else if (instr.is(GJumpSubtype::cjmp_int_slt) ||
             instr.is(GJumpSubtype::cjmp_int_sge) ||
             instr.is(GJumpSubtype::cjmp_int_sle) ||
             instr.is(GJumpSubtype::cjmp_int_sgt) ||
             instr.is(GJumpSubtype::cjmp_int_ult) ||
             instr.is(GJumpSubtype::cjmp_int_ule) ||
             instr.is(GJumpSubtype::cjmp_int_ugt) ||
             instr.is(GJumpSubtype::cjmp_int_uge) ||
             instr.is(GJumpSubtype::cjmp_int_ne) ||
             instr.is(GJumpSubtype::cjmp_int_eq)) {
    // cmp a0, a1: only one of the two may be memory
    auto &a0 = instr.args[0];
    auto &a1 = instr.args[1];
    if (a0.isMem() || a1.isMem()) {
      return false;
    }
    const bool u0 = a0.uses_same_vreg(spill_vreg);
    const bool u1 = a1.uses_same_vreg(spill_vreg);
    if (u0 == u1) {
      // either not used here or used by both (cmp x, x)
      return false;
    }
    auto &spilled = u0 ? a0 : a1;
    auto &other = u0 ? a1 : a0;
    spilled = MArgument::stack_slot(
        stack_slot_id, other.ty == Type::INVALID ? spilled.ty : other.ty);
    return true;
  } else if (instr.is(GJumpSubtype::icmp_slt) ||
             instr.is(GJumpSubtype::icmp_eq) ||
             instr.is(GJumpSubtype::icmp_ult) ||
             instr.is(GJumpSubtype::icmp_ne) ||
             instr.is(GJumpSubtype::icmp_sgt) ||
             instr.is(GJumpSubtype::icmp_ugt) ||
             instr.is(GJumpSubtype::icmp_uge) ||
             instr.is(GJumpSubtype::icmp_ule) ||
             instr.is(GJumpSubtype::icmp_sge) ||
             instr.is(GJumpSubtype::icmp_sle)) {
    // icmp_cc(res, c1, c2) = cmp c1, c2; setcc res
    // res has to stay a register, at most one of c1/c2 may be memory
    auto &res = instr.args[0];
    auto &c1 = instr.args[1];
    auto &c2 = instr.args[2];
    if (res.isMem() || c1.isMem() || c2.isMem() ||
        res.uses_same_vreg(spill_vreg)) {
      return false;
    }
    const bool u1 = c1.uses_same_vreg(spill_vreg);
    const bool u2 = c2.uses_same_vreg(spill_vreg);
    if (u1 == u2) {
      return false;
    }
    auto &spilled = u1 ? c1 : c2;
    auto &other = u1 ? c2 : c1;
    spilled = MArgument::stack_slot(
        stack_slot_id, other.ty == Type::INVALID ? spilled.ty : other.ty);
    return true;
  } else if (instr.is(GJumpSubtype::fcmp_isNaN) ||
             instr.is(GJumpSubtype::fcmp_oeq) ||
             instr.is(GJumpSubtype::fcmp_ogt) ||
             instr.is(GJumpSubtype::fcmp_oge) ||
             instr.is(GJumpSubtype::fcmp_olt) ||
             instr.is(GJumpSubtype::fcmp_ole) ||
             instr.is(GJumpSubtype::fcmp_one) ||
             instr.is(GJumpSubtype::fcmp_ord) ||
             instr.is(GJumpSubtype::fcmp_uno) ||
             instr.is(GJumpSubtype::fcmp_ueq) ||
             instr.is(GJumpSubtype::fcmp_ugt) ||
             instr.is(GJumpSubtype::fcmp_uge) ||
             instr.is(GJumpSubtype::fcmp_ult) ||
             instr.is(GJumpSubtype::fcmp_ule) ||
             instr.is(GJumpSubtype::fcmp_une)) {
    // fcmp_cc(res, c1, c2) = (u)comis c1, c2; setcc res
    // res and c1 have to stay registers, c2 may be memory
    auto &res = instr.args[0];
    auto &c1 = instr.args[1];
    auto &c2 = instr.args[2];
    if (res.isMem() || c1.isMem() || c2.isMem() ||
        res.uses_same_vreg(spill_vreg) || c1.uses_same_vreg(spill_vreg) ||
        !c2.uses_same_vreg(spill_vreg)) {
      return false;
    }
    c2 = MArgument::stack_slot(stack_slot_id, c2.ty);
    return true;
  } else if (instr.is(GCMovSubtype::cmov_ns) ||
             instr.is(GCMovSubtype::cmov_sgt) ||
             instr.is(GCMovSubtype::cmov_slt) ||
             instr.is(GCMovSubtype::cmov_ult) ||
             instr.is(GCMovSubtype::cmov_sge) ||
             instr.is(GCMovSubtype::cmov_sle) ||
             instr.is(GCMovSubtype::cmov_ne) ||
             instr.is(GCMovSubtype::cmov_eq) ||
             instr.is(GCMovSubtype::cmov_ugt) ||
             instr.is(GCMovSubtype::cmov_uge) ||
             instr.is(GCMovSubtype::cmov_ule)) {
    // cmov_cc(target, val, c1, c2) = cmp c1, c2; cmov target, val
    // target has to stay a register, val may be memory and at most one of
    // c1/c2 may be memory
    auto &target = instr.args[0];
    auto &val = instr.args[1];
    auto &c1 = instr.args[2];
    auto &c2 = instr.args[3];
    if (target.isMem() || val.isMem() || c1.isMem() || c2.isMem() ||
        target.uses_same_vreg(spill_vreg)) {
      return false;
    }
    const bool uv = val.uses_same_vreg(spill_vreg);
    const bool u1 = c1.uses_same_vreg(spill_vreg);
    const bool u2 = c2.uses_same_vreg(spill_vreg);
    if (u1 && u2) {
      return false;
    }
    // an i8 cmov is emitted as a 32 bit one, which cannot read the 1 byte slot
    if (uv && target.ty == Type::Int8) {
      return false;
    }
    if (uv) {
      val = MArgument::stack_slot(stack_slot_id, target.ty);
    }
    if (u1) {
      c1 = MArgument::stack_slot(stack_slot_id,
                                 c2.ty == Type::INVALID ? c1.ty : c2.ty);
    }
    if (u2) {
      c2 = MArgument::stack_slot(stack_slot_id,
                                 c1.ty == Type::INVALID ? c2.ty : c1.ty);
    }
    return uv || u1 || u2;
  } else if (instr.is(GConvSubtype::FL2SI) || instr.is(GConvSubtype::FL2UI)) {
    // FL2xI(res, src) = cvttsd2si res, src; res has to stay a register, src
    // may be memory
    auto &res = instr.args[0];
    auto &src = instr.args[1];
    if (res.isMem() || src.isMem() || res.uses_same_vreg(spill_vreg) ||
        !src.uses_same_vreg(spill_vreg)) {
      return false;
    }
    src = MArgument::stack_slot(stack_slot_id, src.ty);
    return true;
  } else if (instr.is(GArithSubtype::shl2) || instr.is(GArithSubtype::shr2) ||
             instr.is(GArithSubtype::sar2) || instr.is(GArithSubtype::rol2) ||
             instr.is(GArithSubtype::ror2)) {
    // shift [mem], imm/cl: only the shifted value may live in memory, the
    // count has to stay an immediate / cl
    auto &a0 = instr.args[0];
    auto &a1 = instr.args[1];
    if (a0.isMem() || a1.isMem() || a1.uses_same_vreg(spill_vreg) ||
        !a0.uses_same_vreg(spill_vreg)) {
      return false;
    }
    a0 = MArgument::stack_slot(stack_slot_id, a0.ty);
    return true;
  } else if (!instr.is(X86Subtype::lea) && !instr.is(GVecSubtype::vXor) &&
             !instr.is(X86Subtype::vpcmpeq)) {
    // lea needs a register destination and has no memory form for the address
    if (utils::verbose()) {
      fmt::println(">> try mem insert spill >> {}", instr);
    }
  }
  return false;
}

bool handle_spill_scavenger() {
  // MFunc &func, u64 spill_reg_uid, StackSlotId stack_slot
  // scavenge for register and try moving into it
  // TODO
  return false;
}

// a register that currently holds the value of a spilled vreg within a block,
// later reads in the same block can use it instead of reloading. Temps are
// unspillable so they must not be kept alive for long (register pressure).
struct SpillCache {
  VReg temp;
  size_t step = 0;
};
// how many instructions a reloaded value may be reused for
constexpr size_t MaxReloadShareDistance = 16;
constexpr size_t MaxSpillRounds = 32;

bool writes_vreg(const MInstr &instr, VReg vreg) {
  TVec<ArgData> args;
  written_args(instr, args);
  for (auto &arg : args) {
    if (arg.arg.uses_same_vreg(vreg) && !arg.arg.isMem()) {
      return true;
    }
  }
  return false;
}

void handle_spill_move(FVec<MInstr> &bbm, size_t &instr_id, VReg spill_vreg,
                       u64 stack_slot_id, Type spill_type,
                       u64 &new_virtual_reg_id, size_t &trailing_inserted,
                       const SpillCache *cached = nullptr,
                       VReg *used_temp = nullptr,
                       const MInstr *remat = nullptr) {
  // Worst case just move into a new vreg and we restart register allocating
  // is not allowed to fail since its used as backup
  ASSERT(!spill_vreg.is_concrete());
  const auto home = MArgument::stack_slot(stack_slot_id, spill_type);
  TVec<ArgData> args;
  auto &instr = bbm[instr_id];

  read_args(instr, args);
  bool read = false;
  bool written = false;
  // a clear (x ^ x) does not depend on the old value, so it needs no reload
  const bool is_clear = instr.is(GVecSubtype::vXor) &&
                        instr.args[0] == instr.args[1] &&
                        instr.args[0] == instr.args[2];
  for (auto &arg : args) {
    if (!is_clear && arg.arg.uses_same_vreg(spill_vreg)) {
      read = true;
    }
  }
  args.clear();
  written_args(instr, args);
  for (auto &arg : args) {
    if (arg.arg.uses_same_vreg(spill_vreg)) {
      if (arg.arg.isMem()) {
        read = true;
      } else {
        written = true;
      }
    }
  }
  ASSERT(read || written);

  VReg new_vreg;
  const bool reuse = cached != nullptr && read;
  if (reuse) {
    new_vreg = cached->temp;
  } else {
    new_virtual_reg_id += 1;
    new_vreg = VReg(new_virtual_reg_id, spill_type);
  }
  if (used_temp != nullptr) {
    *used_temp = new_vreg;
  }
  replace_varg(bbm[instr_id], spill_vreg.virt_id(), new_vreg, true);

  if (read && !reuse) {
    auto insert_loc = instr_id;
    // The first stage of the calling convention puts the stack arguments (no
    // register operand) in front of the register ones, in the order they are
    // pushed. A stack argument keeps its reload right in front of it, the
    // call lowering moves it along with the push. Hoisting all of them in
    // front of the chunk keeps one temp per argument alive. The reload of a
    // register argument goes in front of the first register argument.
    const bool stack_arg =
        bbm[instr_id].is(GBaseSubtype::arg_setup) && bbm[instr_id].n_args == 1;
    const bool reg_arg =
        bbm[instr_id].is(GBaseSubtype::arg_setup) && bbm[instr_id].n_args == 2;
    // anything else (the target of an indirect call) goes in front of all
    while (!stack_arg && insert_loc > 0 &&
           ((bbm[insert_loc - 1].is(GBaseSubtype::arg_setup) &&
             (!reg_arg || bbm[insert_loc - 1].n_args == 2)) ||
            (!reg_arg && bbm[insert_loc - 1].is_arg_reload))) {
      insert_loc--;
    }
    MInstr reload{GBaseSubtype::mov, MArgument{new_vreg, spill_type}, home};
    if (spill_type == Type::Int8 || spill_type == Type::Int16) {
      reload.bop = GOpcode::GConv;
      reload.sop = static_cast<u32>(GConvSubtype::mov_zx);
      reload.args[0] = MArgument{new_vreg.retype(Type::Int32), Type::Int32};
    }
    if (remat != nullptr) {
      reload = *remat;
      for (size_t k = 0; k < reload.n_args; k++) {
        if (reload.args[k].isReg() &&
            reload.args[k].uses_same_vreg(spill_vreg)) {
          reload.args[k] = MArgument{new_vreg, reload.args[k].ty};
        }
      }
    }
    reload.is_arg_reload = bbm[instr_id].is(GBaseSubtype::arg_setup) ? 1U : 0U;
    bbm.insert(bbm.begin() + static_cast<i64>(insert_loc) + 0, reload);
    instr_id++;
  }
  if (written && remat == nullptr) {
    bbm.insert(bbm.begin() + static_cast<i64>(instr_id) + 1,
               MInstr{
                   GBaseSubtype::mov,
                   home,
                   MArgument{new_vreg, spill_type},
               });
    // instr_id keeps pointing at the original instruction, other spilled vregs
    // of the same instruction still have to be handled
    trailing_inserted++;
  }
}

// Figure out the type (and with it the size of the stack slot) of the vregs we
// are about to spill. A vreg can be referenced with different types (for
// example a i64 vreg that is truncated) so we take the biggest one we can find.
TMap<u64, Type> get_spill_types(const MFunc &func,
                                const TVec<u64> &needs_spilling) {
  TMap<u64, Type> types;
  for (auto spill : needs_spilling) {
    types.insert({uid_to_reg(spill).virt_id(), Type::INVALID});
  }
  const auto update = [&types](const VReg &reg) {
    if (reg.is_concrete() || reg.ty == Type::INVALID) {
      return;
    }
    auto it = types.find(reg.virt_id());
    if (it == types.end()) {
      return;
    }
    if (it->second == Type::INVALID ||
        get_size(reg.ty) > get_size(it->second)) {
      it->second = reg.ty;
    }
  };
  for (const auto &bb : func.bbs) {
    for (const auto &instr : bb.instrs) {
      for (size_t arg_id = 0; arg_id < instr.n_args; arg_id++) {
        const auto &arg = instr.args[arg_id];
        if (arg.isReg() || arg.isMem()) {
          update(arg.reg);
        }
        if (arg.isMem()) {
          update(arg.indx);
        }
      }
    }
  }
  for (auto &[id, type] : types) {
    // only happens for registers only used as address and without a type
    if (type == Type::INVALID) {
      type = Type::Int64;
    }
  }
  return types;
}

// a vreg with a single definition that needs no register (lea or mov of a
// symbol address, mov of an integer immediate, a clear) is recomputed in front
// of every use, a spill slot would cost a store and a reload plus an
// unspillable temp at the same place. The definition is removed, do_spilling
// rewrites all uses.
bool is_remat_def(const MInstr &instr, VReg vreg) {
  if (instr.n_args < 2 || !instr.args[0].isReg() ||
      !instr.args[0].uses_same_vreg(vreg)) {
    return false;
  }
  const auto &dst = instr.args[0];
  const auto &src = instr.args[1];
  if (instr.is(X86Subtype::lea) && instr.n_args == 2) {
    return src.type == MArgument::ArgumentType::MemLabel ||
           src.type == MArgument::ArgumentType::MemImmLabel;
  }
  // a read of a generated constant, the global never changes
  if (instr.is(GBaseSubtype::mov) && instr.n_args == 2 &&
      dst.reg.is_vec_reg() && src.type == MArgument::ArgumentType::MemLabel &&
      std::string_view{src.label}.starts_with("const_legalizeVec_")) {
    return true;
  }
  if (instr.is(GBaseSubtype::mov) && instr.n_args == 2) {
    return src.isLabel() ||
           (src.isImm() && !dst.reg.is_vec_reg() && dst.ty != Type::Float32 &&
            dst.ty != Type::Float64);
  }
  if (instr.is(GArithSubtype::lxor2) && instr.n_args == 2) {
    return src == dst;
  }
  if (instr.is(GVecSubtype::vXor) && instr.n_args == 3) {
    return src == dst && instr.args[2] == dst;
  }
  return false;
}

TMap<u64, MInstr> find_rematerializable(MFunc &func,
                                        const TVec<u64> &needs_spilling) {
  struct DefLoc {
    size_t bb;
    size_t instr;
  };
  TMap<u64, MInstr> remat;
  TMap<u64, u32> n_defs;
  TMap<u64, DefLoc> locs;
  for (size_t bb_id = 0; bb_id < func.bbs.size(); bb_id++) {
    const auto &instrs = func.bbs[bb_id].instrs;
    for (size_t instr_id = 0; instr_id < instrs.size(); instr_id++) {
      for (auto spill : needs_spilling) {
        const auto vreg = uid_to_reg(spill);
        if (!instrs[instr_id].uses_vreg(vreg) ||
            !writes_vreg(instrs[instr_id], vreg)) {
          continue;
        }
        n_defs[spill]++;
        if (is_remat_def(instrs[instr_id], vreg)) {
          remat.insert_or_assign(spill, instrs[instr_id]);
          locs[spill] = DefLoc{bb_id, instr_id};
        }
      }
    }
  }
  TVec<DefLoc> to_drop;
  TVec<u64> not_single;
  for (auto &[spill, instr] : remat) {
    if (n_defs[spill] == 1) {
      to_drop.push_back(locs[spill]);
    } else {
      not_single.push_back(spill);
    }
  }
  for (auto spill : not_single) {
    remat.erase(spill);
  }
  // back to front so the positions stay valid
  std::ranges::sort(to_drop, [](const DefLoc &a, const DefLoc &b) {
    return a.bb != b.bb ? a.bb > b.bb : a.instr > b.instr;
  });
  for (auto &loc : to_drop) {
    auto &instrs = func.bbs[loc.bb].instrs;
    instrs.erase(instrs.begin() + static_cast<i64>(loc.instr));
  }
  return remat;
}

// A copy between two spilled vregs that never hold different values at the
// same time can use one slot, the copy then disappears. Without it every block
// argument of a loop with many spilled values copies slot to slot on each
// iteration.
constexpr size_t MaxSlotGroup = 48;

bool is_slot_copy(const MInstr &instr) {
  return instr.is(GBaseSubtype::mov) && instr.n_args == 2 &&
         instr.args[0].isReg() && instr.args[1].isReg() &&
         !instr.args[0].reg.is_concrete() && !instr.args[1].reg.is_concrete() &&
         instr.args[0].reg != instr.args[1].reg &&
         get_size(instr.args[0].ty) >= 4 &&
         get_size(instr.args[0].ty) == get_size(instr.args[1].ty);
}

// returns the group of every spilled vreg that shares its slot, vregs missing
// from the map have a slot of their own
TMap<u64, u32> group_spill_slots(const MFunc &func, const RegColl &lifetimes,
                                 const TVec<u64> &needs_spilling,
                                 const TMap<u64, Type> &spill_types,
                                 const TMap<u64, MInstr> &remat) {
  TMap<u64, u32> group_of;
  TVec<TVec<u64>> members;
  for (auto spill : needs_spilling) {
    if (remat.contains(spill) || !lifetimes.contains(uid_to_reg(spill))) {
      continue;
    }
    group_of.insert({spill, static_cast<u32>(members.size())});
    members.push_back({spill});
  }
  const auto size_of = [&](u64 uid) {
    return get_size(spill_types.at(uid_to_reg(uid).virt_id()));
  };
  for (const auto &bb : func.bbs) {
    for (const auto &instr : bb.instrs) {
      if (!is_slot_copy(instr)) {
        continue;
      }
      const u64 d = reg_to_uid(instr.args[0].reg);
      const u64 sr = reg_to_uid(instr.args[1].reg);
      const auto dit = group_of.find(d);
      const auto sit = group_of.find(sr);
      if (dit == group_of.end() || sit == group_of.end() ||
          dit->second == sit->second || size_of(d) != size_of(sr)) {
        continue;
      }
      auto &gd = members[dit->second];
      auto &gs = members[sit->second];
      if (gd.size() + gs.size() > MaxSlotGroup) {
        continue;
      }
      bool free = true;
      for (auto a : gd) {
        for (auto b : gs) {
          if (size_of(a) != size_of(b) ||
              lifetimes.collides(uid_to_reg(a), b) ||
              lifetimes.collides(uid_to_reg(b), a)) {
            free = false;
            break;
          }
        }
        if (!free) {
          break;
        }
      }
      if (!free) {
        continue;
      }
      const u32 keep = dit->second;
      const u32 gone = sit->second;
      for (auto m : gs) {
        group_of[m] = keep;
        gd.push_back(m);
      }
      members[gone].clear();
    }
  }
  return group_of;
}

bool do_spilling(MFunc &func, TVec<u64> &needs_spilling,
                 u64 &new_virtual_reg_id, const RegColl &lifetimes) {
  if (needs_spilling.empty()) {
    return true;
  }
  const auto spill_types = get_spill_types(func, needs_spilling);

  const auto remat = find_rematerializable(func, needs_spilling);

  const auto group_of =
      group_spill_slots(func, lifetimes, needs_spilling, spill_types, remat);
  TMap<u64, u64> spill_to_stack_slot;
  TMap<u32, u64> group_slot;
  for (auto spill : needs_spilling) {
    if (remat.contains(spill)) {
      continue;
    }
    auto spill_type = spill_types.at(uid_to_reg(spill).virt_id());
    const auto git = group_of.find(spill);
    if (git != group_of.end()) {
      auto sit = group_slot.find(git->second);
      if (sit != group_slot.end()) {
        spill_to_stack_slot.insert({spill, sit->second});
        continue;
      }
    }
    auto stack_slot_id = func.create_stack_slot(get_size(spill_type));
    spill_to_stack_slot.insert({spill, stack_slot_id});
    if (git != group_of.end()) {
      group_slot.insert({git->second, stack_slot_id});
    }
  }
  // the value is already in the shared slot
  for (auto &bb : func.bbs) {
    std::erase_if(bb.instrs, [&](const MInstr &instr) {
      if (!is_slot_copy(instr)) {
        return false;
      }
      const auto d = spill_to_stack_slot.find(reg_to_uid(instr.args[0].reg));
      const auto sr = spill_to_stack_slot.find(reg_to_uid(instr.args[1].reg));
      return d != spill_to_stack_slot.end() &&
             sr != spill_to_stack_slot.end() && d->second == sr->second;
    });
  }
  bool inserted_moves = false;

  TMap<u64, SpillCache> cache;
  for (auto &bb : func.bbs) {
    cache.clear();
    size_t step = 0;
    for (size_t instr_id = 0; instr_id < bb.instrs.size(); instr_id++, step++) {
      if (bb.instrs[instr_id].is(GBaseSubtype::call) ||
          bb.instrs[instr_id].is(GBaseSubtype::invoke)) {
        // a value kept in a temp across a call would need a callee saved reg
        cache.clear();
      }
      // stores inserted behind the instruction by handle_spill_move
      size_t trailing_inserted = 0;
      for (auto spill : needs_spilling) {
        auto spill_vreg = uid_to_reg(spill);
        if (!bb.instrs[instr_id].uses_vreg(spill_vreg)) {
          continue;
        }
        // the new vreg must have the type of the spilled vreg, otherwise a
        // vec vreg ends up being allocated as a GPR
        auto spill_type = spill_types.at(spill_vreg.virt_id());
        if (auto rit = remat.find(spill); rit != remat.end()) {
          auto &cur = bb.instrs[instr_id];
          const auto &def = rit->second;
          const auto &src = def.args[1];
          // a label is an absolute immediate in the encoder, so only plain
          // integer constants can be an operand of the argument
          if (def.is(GBaseSubtype::mov) && src.isImm() &&
              cur.is(GBaseSubtype::arg_setup) && cur.n_args == 2 &&
              cur.args[0].isReg() && cur.args[0].uses_same_vreg(spill_vreg) &&
              get_size(def.args[0].ty) == get_size(cur.args[0].ty)) {
            cur.args[0] = MArgument::Int(src.imm, cur.args[0].ty);
            inserted_moves = true;
            continue;
          }
          VReg unused;
          handle_spill_move(bb.instrs, instr_id, spill_vreg, 0, spill_type,
                            new_virtual_reg_id, trailing_inserted, nullptr,
                            &unused, &rit->second);
          inserted_moves = true;
          continue;
        }
        u64 stack_slot_id = spill_to_stack_slot[spill];

        const SpillCache *cached = nullptr;
        if (auto it = cache.find(spill); it != cache.end()) {
          if (step - it->second.step <= MaxReloadShareDistance) {
            cached = &it->second;
          } else {
            cache.erase(it);
          }
        }
        // a read that can be served by the cached temp, a memory operand is
        // only worth it if we would have to reload otherwise
        if (cached == nullptr || writes_vreg(bb.instrs[instr_id], spill_vreg)) {
          const MInstr before = bb.instrs[instr_id];
          if (handle_spill_addr_mode(bb.instrs, instr_id, spill_vreg,
                                     stack_slot_id)) {
            if (!bb.instrs[instr_id].uses_vreg(spill_vreg)) {
              // the slot may have been modified, the temp is stale
              cache.erase(spill);
              continue;
            }
            // the vreg is used by another operand as well (x + x), a later
            // round would spill the remaining use into a slot nobody writes
            bb.instrs[instr_id] = before;
          }
        }
        if (handle_spill_scavenger()) {
          continue;
        }
        VReg temp;
        handle_spill_move(bb.instrs, instr_id, spill_vreg, stack_slot_id,
                          spill_type, new_virtual_reg_id, trailing_inserted,
                          cached, &temp);
        // reusing a temp does not extend how long it may be shared
        cache[spill] = SpillCache{
            .temp = temp,
            .step = cached != nullptr && cached->temp == temp ? cached->step
                                                              : step};
        inserted_moves = true;
      }
      instr_id += trailing_inserted;
    }
  }
  // TODO("we can reach this unless we implement it");
  return !inserted_moves;
}

// Printed when the spill rounds run out. Spilling does not help any more when
// the nodes that fail are reload temps, they all have to be in registers at the
// same time, so this lists the unspillable nodes with the most neighbours and
// where they are used.
void dump_alloc_failure(const MFunc &func, const CostGraph &graph,
                        const CostModelInput &model) {
  constexpr size_t MaxReported = 4;
  constexpr size_t MaxUses = 6;
  fmt::println(stderr,
               "register allocation of {} did not converge after {} rounds",
               func.name.c_str(), MaxSpillRounds);
  struct Cand {
    u32 node;
    u32 degree;
    u32 unspillable_neigh;
  };
  TVec<Cand> cands;
  const auto is_temp = [&](u32 node) {
    return !graph.is_concrete(node) &&
           uid_to_reg(graph.node_uid[node]).virt_id() >
               model.first_spill_temp_id;
  };
  for (u32 node = 0; node < graph.n_nodes(); node++) {
    if (!is_temp(node)) {
      continue;
    }
    u32 temps = 0;
    for (auto adj : graph.neighbours[node]) {
      temps += is_temp(adj.other) ? 1U : 0U;
    }
    cands.push_back(
        {node, static_cast<u32>(graph.neighbours[node].size()), temps});
  }
  std::ranges::sort(cands, [](const Cand &a, const Cand &b) {
    return a.unspillable_neigh > b.unspillable_neigh;
  });
  fmt::println(stderr,
               "{} reload temps (unspillable) in the graph, the ones with the "
               "most unspillable neighbours:",
               cands.size());
  for (size_t c = 0; c < std::min(cands.size(), MaxReported); c++) {
    const auto reg = uid_to_reg(graph.node_uid[cands[c].node]);
    fmt::println(stderr,
                 "  ${} kind {} degree {} unspillable neighbours {} "
                 "(allocatable registers of the kind: {})",
                 reg.virt_id(), graph.node_kind[cands[c].node], cands[c].degree,
                 cands[c].unspillable_neigh,
                 kKinds[graph.node_kind[cands[c].node]].size - 1);
    fmt::print(stderr, "    neighbours:");
    for (auto adj : graph.neighbours[cands[c].node]) {
      if (graph.is_concrete(adj.other)) {
        fmt::print(stderr, " {}", VReg(uid_to_reg(graph.node_uid[adj.other])));
      } else {
        fmt::print(stderr, " ${}{}",
                   uid_to_reg(graph.node_uid[adj.other]).virt_id(),
                   is_temp(adj.other) ? "*" : "");
      }
    }
    fmt::println(stderr, "  (* = reload temp)");
    size_t shown = 0;
    for (size_t bb_id = 0; bb_id < func.bbs.size() && shown < MaxUses;
         bb_id++) {
      const auto &instrs = func.bbs[bb_id].instrs;
      for (size_t i = 0; i < instrs.size() && shown < MaxUses; i++) {
        if (instrs[i].uses_vreg(reg)) {
          fmt::println(stderr, "    bb{}:{}  {:cd}", bb_id, i, instrs[i]);
          shown++;
        }
      }
    }
  }
}

}  // namespace
}  // namespace foptim::fmir

namespace foptim::fmir {

void RegAlloc2::apply(MFunc &func, const conf::CompConf & /*config*/) {
  ZoneScopedN("reg alloc func");
  // fmt::println("+++++++++++++++++++++++++++++");
  // fmt::println("{:cd}", func);

  size_t new_virtual_reg_id = 0;
  // TODO: can be merged whe nwe construct the graph we iterate anyway
  for (auto &mbb : func.bbs) {
    for (auto &instr : mbb.instrs) {
      for (size_t arg_id = 0; arg_id < instr.n_args; arg_id++) {
        auto &arg = instr.args[arg_id];
        switch (arg.type) {
          case MArgument::ArgumentType::StackSlot:
          case MArgument::ArgumentType::Imm:
          case MArgument::ArgumentType::Label:
          case MArgument::ArgumentType::MemLabel:
          case MArgument::ArgumentType::MemImmLabel:
          case MArgument::ArgumentType::MemImm:
            break;
          case MArgument::ArgumentType::VReg:
          case MArgument::ArgumentType::MemImmVReg:
          case MArgument::ArgumentType::MemVReg:
            if (!arg.reg.is_concrete()) {
              new_virtual_reg_id =
                  std::max(new_virtual_reg_id, arg.reg.virt_id());
            }
            break;
          case MArgument::ArgumentType::MemVRegVRegScale:
          case MArgument::ArgumentType::MemImmVRegVReg:
          case MArgument::ArgumentType::MemVRegVReg:
          case MArgument::ArgumentType::MemImmVRegVRegScale:
            if (!arg.reg.is_concrete()) {
              new_virtual_reg_id =
                  std::max(new_virtual_reg_id, arg.reg.virt_id());
            }
            if (!arg.indx.is_concrete()) {
              new_virtual_reg_id =
                  std::max(new_virtual_reg_id, arg.indx.virt_id());
            }
            break;
          case MArgument::ArgumentType::MemImmVRegScale:
          case MArgument::ArgumentType::MemLabelVreg:
          case MArgument::ArgumentType::MemLabelVregScale:
            if (!arg.indx.is_concrete()) {
              new_virtual_reg_id =
                  std::max(new_virtual_reg_id, arg.indx.virt_id());
            }
            break;
        }
      }
    }
  }
  // spilling only adds instructions, blocks stay the same
  CostModelInput model;
  model.first_spill_temp_id = new_virtual_reg_id;
  {
    const CFG cfg{func};
    const BlockInfo blocks = analyze_blocks(func, cfg);
    model.block_weights.reserve(func.bbs.size());
    for (size_t b = 0; b < func.bbs.size(); b++) {
      model.block_weights.push_back(
          block_weight(blocks.loop_depth[b], blocks.cold[b] != 0));
    }
  }
  size_t i = 0;
  while (true) {
    const auto round_scope = utils::TempAlloc<void *>::scoped();
    // the old table points into rewound memory, so no clear()
    std::destroy_at(&model.call_crossings);
    std::construct_at(&model.call_crossings);
    RegColl lifetimes =
        reg_coll(func, &model.block_weights, &model.call_crossings);
    TVec<StackRecord> allocation_stack;
    TVec<CReg> assignments;
    TVec<u64> needs_spilling;
    CostGraph graph;
    {
      ZoneScopedN("setup costs");
      setup_costs(func, graph, lifetimes, model);
    }
    // fmt::println("============");
    // graph.dump();
    if (i >= MaxSpillRounds) {
      dump_alloc_failure(func, graph, model);
      TODO("register allocation did not converge");
    }
    i++;

    {
      ZoneScopedN("minimize graph");
      minimize_graph(graph, allocation_stack);
    }

    {
      ZoneScopedN("actually allocate");
      actually_allocate(graph, allocation_stack, assignments, needs_spilling);
    }

    // the assignments we get out are per graph node but replace_vargs expects
    // virtual register ids. Concrete nodes are not interesting here
    TMap<u64, CReg> final_vreg_assignments;
    final_vreg_assignments.reserve(graph.n_nodes());
    for (u32 node = 0; node < graph.n_nodes(); node++) {
      if (assignments[node] == CReg::Virtual || graph.is_concrete(node)) {
        continue;
      }
      final_vreg_assignments.insert(
          {uid_to_reg(graph.node_uid[node]).virt_id(), assignments[node]});
    }
    // for (auto [a, b] : final_assignments) {
    //   fmt::println("=== {} -> {}", uid_to_reg(a), VReg(b));
    // }
    // fmt::println("============");
    // for (auto [a, b] : final_vreg_assignments) {
    //   fmt::println("    {} -> {}", VReg(a), VReg(b));
    // }
    // fmt::println("Allocated {} Vars", final_vreg_assignments.size());
    // fmt::println("Spilling {} Vars", needs_spilling.size());

    // if we fail to spill we will insert moves from the stackslot
    // to a helper virtual reg and then retry
    {
      ZoneScopedN("spill and shit");
      if (do_spilling(func, needs_spilling, new_virtual_reg_id, lifetimes)) {
        coalesce_copies(func, model, lifetimes, final_vreg_assignments);
        replace_vargs(func.bbs, final_vreg_assignments);
        break;
      }
    }
  }

  // fmt::println("{:cd}", func);
  // fmt::println("=============================");
  // if (func.name == "_Z11TestOneTypeImEvd") {
  //   fmt::println("{:cd}", func);
  // }
}

}  // namespace foptim::fmir
