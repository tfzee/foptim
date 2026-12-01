#include "hoist_remat.hpp"

#include <algorithm>

#include "mir/analysis/block_info.hpp"
#include "mir/analysis/cfg.hpp"
#include "mir/instr.hpp"

namespace foptim::fmir {

namespace {
// lea of a label (plus offset): no inputs, no side effects, and the register
// allocator recomputes it in front of the uses instead of spilling it
bool is_hoistable(const MInstr &instr) {
  if (!instr.is(X86Subtype::lea) || instr.n_args != 2 ||
      !instr.args[0].isReg() || instr.args[0].reg.is_concrete()) {
    return false;
  }
  const auto type = instr.args[1].type;
  return type == MArgument::ArgumentType::MemLabel ||
         type == MArgument::ArgumentType::MemImmLabel;
}

bool is_terminator(const MInstr &instr) {
  return instr.has_bb_ref || instr.is(GJumpSubtype::jmp_indirect) ||
         instr.is(GBaseSubtype::ret) || instr.is(GBaseSubtype::unreach);
}

void rename_in_arg(MArgument &arg, const TMap<u64, VReg> &renames) {
  auto fix = [&](VReg &reg) {
    if (reg.is_concrete()) {
      return;
    }
    const auto it = renames.find(reg.virt_id());
    if (it != renames.end()) {
      VReg target = it->second;
      reg = target.retype(reg.ty);
    }
  };
  switch (arg.type) {
    case MArgument::ArgumentType::Imm:
    case MArgument::ArgumentType::MemImm:
    case MArgument::ArgumentType::Label:
    case MArgument::ArgumentType::MemLabel:
    case MArgument::ArgumentType::MemImmLabel:
    case MArgument::ArgumentType::StackSlot:
      break;
    case MArgument::ArgumentType::VReg:
    case MArgument::ArgumentType::MemVReg:
    case MArgument::ArgumentType::MemImmVReg:
      fix(arg.reg);
      break;
    case MArgument::ArgumentType::MemImmVRegScale:
    case MArgument::ArgumentType::MemLabelVreg:
    case MArgument::ArgumentType::MemLabelVregScale:
      fix(arg.indx);
      break;
    case MArgument::ArgumentType::MemImmVRegVReg:
    case MArgument::ArgumentType::MemVRegVRegScale:
    case MArgument::ArgumentType::MemVRegVReg:
    case MArgument::ArgumentType::MemImmVRegVRegScale:
      fix(arg.reg);
      fix(arg.indx);
      break;
  }
}
}  // namespace

void HoistRemat::apply(MFunc &func, const conf::CompConf & /*config*/) {
  bool any = false;
  for (const auto &bb : func.bbs) {
    for (const auto &instr : bb.instrs) {
      any |= is_hoistable(instr);
    }
  }
  if (!any) {
    return;
  }

  CFG cfg(func);
  auto info = analyze_blocks(func, cfg);
  if (info.loops.empty()) {
    return;
  }

  TMap<u64, u32> n_defs;
  TVec<ArgData> written;
  for (const auto &bb : func.bbs) {
    for (const auto &instr : bb.instrs) {
      written.clear();
      written_args(instr, written);
      for (const auto &w : written) {
        if (w.arg.isReg() && !w.arg.reg.is_concrete()) {
          n_defs[w.arg.reg.virt_id()]++;
        }
      }
    }
  }

  // inner loops first, their hoisted definitions then sit in the body of the
  // outer loop and move on
  std::ranges::stable_sort(info.loops, [](const auto &a, const auto &b) {
    return a.blocks.size() < b.blocks.size();
  });

  TMap<u64, VReg> renames;
  TVec<u8> in_loop;
  struct Group {
    MArgument src;
    VReg reg;
  };
  TVec<Group> groups;
  TVec<MInstr> hoisted;
  for (size_t loop_id = 0; loop_id < info.loops.size(); loop_id++) {
    const auto loop = info.loops[loop_id];
    bool has_candidate = false;
    for (auto b : loop.blocks) {
      for (const auto &instr : func.bbs[b].instrs) {
        has_candidate |=
            is_hoistable(instr) && n_defs[instr.args[0].reg.virt_id()] == 1;
      }
    }
    if (!has_candidate) {
      continue;
    }

    // the blocks outside the loop that enter it
    in_loop.assign(func.bbs.size(), 0);
    for (auto b : loop.blocks) {
      in_loop[b] = 1;
    }
    TVec<u32> outside;
    for (auto p : cfg.bbrs[loop.header].pred) {
      if (!in_loop[p] && std::ranges::find(outside, p) == outside.end()) {
        outside.push_back(p);
      }
    }
    if (outside.empty() || loop.header == 0) {
      continue;
    }
    // the preheader only dominates a natural loop: a block that can be entered
    // from outside without passing the header (the entry block inside a loop,
    // irreducible control flow) would read the hoisted value undefined
    bool natural = true;
    for (auto b : loop.blocks) {
      if (b == loop.header) {
        continue;
      }
      natural &= b != 0;
      for (auto p : cfg.bbrs[b].pred) {
        natural &= in_loop[p] != 0;
      }
    }
    if (!natural) {
      continue;
    }
    u32 pre = outside[0];
    if (outside.size() != 1 || cfg.bbrs[pre].succ.size() != 1) {
      // a block of its own that only jumps to the header, not possible when an
      // indirect jump enters the loop
      bool indirect = false;
      for (auto p : outside) {
        for (const auto &instr : func.bbs[p].instrs) {
          indirect |= instr.is(GJumpSubtype::jmp_indirect);
        }
      }
      if (indirect) {
        continue;
      }
      pre = static_cast<u32>(func.bbs.size());
      func.bbs.emplace_back();
      func.bbs[pre].instrs.push_back(MInstr::jmp(loop.header));
      for (auto p : outside) {
        for (auto &instr : func.bbs[p].instrs) {
          if (instr.has_bb_ref && instr.bb_ref == loop.header) {
            instr.bb_ref = pre;
          }
        }
        for (auto &succ : cfg.bbrs[p].succ) {
          if (succ == loop.header) {
            succ = pre;
          }
        }
      }
      auto &header_pred = cfg.bbrs[loop.header].pred;
      std::erase_if(header_pred, [&](u32 p) {
        return std::ranges::find(outside, p) != outside.end();
      });
      header_pred.push_back(pre);
      cfg.bbrs.push_back(CFG::Node{.pred = outside, .succ = {loop.header}});
      // the new block is part of every loop that contains this one
      for (auto &other : info.loops) {
        if (std::ranges::find(other.blocks, loop.header) !=
                other.blocks.end() &&
            other.header != loop.header) {
          other.blocks.push_back(pre);
        }
      }
    }

    groups.clear();
    hoisted.clear();
    for (auto b : loop.blocks) {
      auto &instrs = func.bbs[b].instrs;
      std::erase_if(instrs, [&](const MInstr &instr) {
        if (!is_hoistable(instr) || n_defs[instr.args[0].reg.virt_id()] != 1) {
          return false;
        }
        for (const auto &group : groups) {
          if (group.src == instr.args[1] && group.reg.ty == instr.args[0].ty) {
            renames.insert_or_assign(instr.args[0].reg.virt_id(), group.reg);
            return true;
          }
        }
        groups.push_back({instr.args[1], instr.args[0].reg});
        hoisted.push_back(instr);
        return true;
      });
    }
    if (hoisted.empty()) {
      continue;
    }
    auto &pre_instrs = func.bbs[pre].instrs;
    size_t pos = pre_instrs.size();
    while (pos > 0 && is_terminator(pre_instrs[pos - 1])) {
      pos--;
    }
    pre_instrs.insert(pre_instrs.begin() + static_cast<i64>(pos),
                      hoisted.begin(), hoisted.end());
  }

  if (renames.empty()) {
    return;
  }
  for (auto &[from, to] : renames) {
    auto it = renames.find(to.virt_id());
    while (it != renames.end()) {
      VReg target = it->second;
      to = target.retype(to.ty);
      it = renames.find(to.virt_id());
    }
  }
  for (auto &bb : func.bbs) {
    for (auto &instr : bb.instrs) {
      for (u32 i = 0; i < instr.n_args; i++) {
        rename_in_arg(instr.args[i], renames);
      }
    }
  }
}

}  // namespace foptim::fmir
