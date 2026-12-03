
#pragma once
#include <fmt/base.h>

#include <algorithm>

#include "config/compiler_config.hpp"
#include "mir/func.hpp"
#include "mir/instr.hpp"
#include "mir/optim/function_pass.hpp"
#include "utils/stats.hpp"

namespace foptim::fmir {

class StackSlotLowering : public FunctionPass {
 public:
  void apply(MFunc &func, const conf::CompConf & /*config*/) override {
    u64 stack_slots_size = 0;
    // biggest slots first, sizes are powers of two so every slot ends up
    // naturally aligned (the area below rbp is 16 byte aligned)
    TVec<u64> order(func.extra_stack_slots.size());
    for (u64 i = 0; i < order.size(); i++) {
      order[i] = i;
    }
    std::ranges::stable_sort(order, [&](u64 a, u64 b) {
      return func.extra_stack_slots[a].size > func.extra_stack_slots[b].size;
    });
    TVec<u64> index_to_mem_off(order.size());
    for (auto idx : order) {
      index_to_mem_off[idx] = stack_slots_size;
      stack_slots_size += func.extra_stack_slots[idx].size;
    }
    if (stack_slots_size == 0) {
      return;
    }

    // TODO: gotta handle generic CC
    stack_slots_size = (stack_slots_size + 15) / 16 * 16;
    ASSERT(stack_slots_size % 16 == 0);
    utils::StatCollector::get().addi(
        static_cast<i64>(func.extra_stack_slots.size()), "StackSlotsEmitted");
    utils::StatCollector::get().addi(static_cast<i64>(stack_slots_size),
                                     "StackSlotsSize");

    auto stack_ptr = MArgument{VReg::RSP(), Type::Int64};

    // the register save area must stay directly below rbp, slots go below it
    u64 above_slots = 0;
    auto slots_pos = func.bbs[0].instrs.begin();
    if (func.needs_register_save_area) {
      ASSERT(slots_pos->is(GArithSubtype::sub2) &&
             slots_pos->args[0].reg == VReg::RSP() &&
             slots_pos->args[1].isImm());
      above_slots = slots_pos->args[1].imm;
      ++slots_pos;
    }
    func.bbs[0].instrs.insert(
        slots_pos, MInstr{GArithSubtype::sub2, stack_ptr, stack_slots_size});
    for (auto &bb : func.bbs) {
      auto r = bb.instrs.back();
      if (!r.is(GBaseSubtype::ret)) {
        continue;
      }
      bb.instrs.insert(
          bb.instrs.end() - 1,
          MInstr{GArithSubtype::add2, stack_ptr, stack_slots_size});
    }

    for (auto &bb : func.bbs) {
      for (auto &i : bb.instrs) {
        for (size_t arg_id = 0; arg_id < i.n_args; arg_id++) {
          auto &arg = i.args[arg_id];
          if (arg.isStackSlot()) {
            // TOOD: support other types
            // the slots live below rbp, in the area reserved by the
            // `sub rsp, stack_slots_size` in the prologue
            // a push of a narrow spilled value (argument shuffling in the
            // calling convention) has to read 8 bytes, the extra bytes
            // are inside the frame and ignored by the later pop of the low part
            ASSERT_M(arg.scale <= func.extra_stack_slots.at(arg.imm - 1).size ||
                         i.is(GBaseSubtype::push),
                     "stack slot access wider than the slot");
            auto off = static_cast<u64>(
                static_cast<i64>(index_to_mem_off.at(arg.imm - 1)) -
                static_cast<i64>(stack_slots_size + above_slots));
            // an extension reads a partial vector slot with its lane width
            const auto keep_ty =
                arg.ty == Type::Int8x8 || arg.ty == Type::Int16x4 ||
                arg.ty == Type::Int32x2 || arg.ty == Type::Int8x4;
            const bool ext_src =
                arg_id == 1 &&
                (i.is(GConvSubtype::mov_sx) || i.is(GConvSubtype::mov_zx)) &&
                vec_lane_bits(arg.ty) != 0 && get_size(arg.ty) == arg.scale;
            if ((keep_ty && (arg.scale == 8 || arg.scale == 4)) || ext_src) {
              arg = MArgument::MemOB(off, VReg::RBP(), arg.ty);
            } else if (arg.scale == 64) {
              arg = MArgument::MemOB(off, VReg::RBP(), Type::Float64x8);
            } else if (arg.scale == 32) {
              arg = MArgument::MemOB(off, VReg::RBP(), Type::Float64x4);
            } else if (arg.scale == 16) {
              arg = MArgument::MemOB(off, VReg::RBP(), Type::Float64x2);
            } else if (arg.scale == 8) {
              // float slots keep their type, FL2SI/FL2UI pick the encoding
              // from the type of a memory source
              arg = MArgument::MemOB(
                  off, VReg::RBP(),
                  arg.ty == Type::Float64 ? Type::Float64 : Type::Int64);
            } else if (arg.scale == 4) {
              arg = MArgument::MemOB(
                  off, VReg::RBP(),
                  arg.ty == Type::Float32 ? Type::Float32 : Type::Int32);
            } else if (arg.scale == 2) {
              arg = MArgument::MemOB(off, VReg::RBP(), Type::Int16);
            } else if (arg.scale == 1) {
              arg = MArgument::MemOB(off, VReg::RBP(), Type::Int8);
            } else {
              fmt::println("{}", i);
              fmt::println("{}", arg);
              ASSERT(false);
            }
          }
        }
      }
    }
    // fmt::println("{:cd}", func.bbs[0]);

    // fmt::println("{}", func);
    // fmt::println("{}", func.extra_stack_slots.size());
    // fmt::println("{}", stack_slots_size);

    // for (auto &bb : func.bbs) {
    //   for (size_t i_id = 0; i_id < bb.instrs.size(); i_id++) {
    //     auto &i = bb.instrs[i_id];
    //   }
    // }
    // TODO("impl");
  }
};
}  // namespace foptim::fmir
