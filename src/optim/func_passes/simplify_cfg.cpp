#include "simplify_cfg.hpp"

#include <fmt/base.h>
#include <fmt/core.h>
#include <fmt/std.h>

#include <algorithm>
#include <array>
#include <optional>

#include "ir/basic_block.hpp"
#include "ir/basic_block_arg.hpp"
#include "ir/basic_block_ref.hpp"
#include "ir/builder.hpp"
#include "ir/context.hpp"
#include "ir/helpers.hpp"
#include "ir/instruction.hpp"
#include "ir/instruction_data.hpp"
#include "ir/use.hpp"
#include "ir/value.hpp"
#include "optim/analysis/analysis_manager.hpp"
#include "optim/analysis/attributer/KnownBits.hpp"
#include "optim/analysis/attributer/attributer.hpp"
#include "optim/analysis/constraint_analysis.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/cost_model/branch_cost.hpp"
#include "optim/helper/helper.hpp"
#include "optim/helper/inline.hpp"
#include "optim/helper/switch_slots.hpp"
#include "utils/bitset.hpp"
#include "utils/set.hpp"
#include "utils/stable_vec_ref.hpp"
#include "utils/stats.hpp"

namespace foptim::optim {
SimplifyCFG::Res SimplifyCFG::flip_cold_cond(CFG &cfg, CFG::Node &curr) {
  (void)cfg;
  auto term = curr.bb->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr)) {
    return SimplifyCFG::Res::NoChange;
  }
  auto &tru_target = term->bbs[0];
  auto &fals_target = term->bbs[1];

  // TODO: could detect other kinds of cold stuff(maybe just apply it on every
  // return for now that atleast in loops shold be correct)
  if (tru_target.bb->get_terminator()->is(fir::InstrType::Unreachable)) {
    return SimplifyCFG::Res::NoChange;
  }
  if (!fals_target.bb->get_terminator()->is(fir::InstrType::Unreachable)) {
    return SimplifyCFG::Res::NoChange;
  }

  flip_cond_branch(term);
  return SimplifyCFG::Res::Changed;
}

SimplifyCFG::Res SimplifyCFG::conditional_block_duplication(
    fir::Context &ctx, CFG &cfg, Dominators &dom, CFG::Node &curr, size_t bb_id,
    bool is_entry) {
  if (is_entry) {
    return Res::NoChange;
  }
  if (cfg.bbrs[bb_id].pred.size() != 2) {
    return Res::NoChange;
  }
  auto term = curr.bb->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr)) {
    return Res::NoChange;
  }
  auto cond = term->args[0];

  auto p1 = cfg.bbrs[bb_id].pred[0];
  auto p2 = cfg.bbrs[bb_id].pred[1];
  if (p1 == p2) {
    return Res::NoChange;
  }
  if (cfg.bbrs[p2].bb->get_instrs().size() > 5) {
    return Res::NoChange;
  }

  bool found_path = false;
  // the known bits analysis sets nsw/nuw on instructions, whatever asked
  bool flags_changed = false;
  fir::Instr false_t;
  u32 false_t_bb_id = 0;
  {
    auto stripped_cond = cond;
    while (stripped_cond.is_instr() &&
           stripped_cond.as_instr()->is(fir::InstrType::ITrunc)) {
      stripped_cond = stripped_cond.as_instr()->args[0];
    }
    if (stripped_cond.is_bb_arg()) {
      auto arg_id = curr.bb->get_arg_id(stripped_cond.as_bb_arg());
      // TODO(PERF): dont recreate everytime
      AttributerManager man;
      auto t1 = cfg.bbrs[p1].bb->get_terminator();
      false_t = cfg.bbrs[p2].bb->get_terminator();
      auto incoming1 = t1->bbs[t1.get_bb_id(curr.bb)].args[arg_id];
      false_t_bb_id = false_t.get_bb_id(curr.bb);
      auto incoming2 = false_t->bbs[false_t_bb_id].args[arg_id];
      const auto *res1 = man.get_or_create_analysis<KnownBits>(incoming1);
      const auto *res2 = man.get_or_create_analysis<KnownBits>(incoming2);

      flags_changed = man.run(ctx);
      // is iether itruncd or 1bit width so we can just steal that lowest bit
      // we only care that both incoming ones are hitting the condition
      // differntly
      if (res1->known_one.bit(0) != res2->known_one.bit(0) &&
          res1->known_zero.bit(0) != res2->known_zero.bit(0)) {
        found_path = true;
      } else if (!res2->known_one.bit(0) && !res2->known_zero.bit(0) &&
                 (res1->known_one.bit(0) || res1->known_zero.bit(0))) {
        false_t = t1;
        false_t_bb_id = t1.get_bb_id(curr.bb);
        found_path = true;
      } else if (!res1->known_one.bit(0) && !res1->known_zero.bit(0) &&
                 (res2->known_one.bit(0) || res2->known_zero.bit(0))) {
        found_path = true;
      }
    }
  }
  if (!found_path) {
    // TODO(PERF): dont rerun everytime
    foptim::optim::ConstraintAnalysis canal(cfg, dom);
    auto term_constr = canal.bb_to_constraints[bb_id].terminator_constraint;
    if (term_constr != 0) {
      const auto inc1 = canal.facts_at(p1);
      const auto inc2 = canal.facts_at(p2);
      // fmt::println("{}", canal.printConstr(term_constr));
      // for (auto c : inc1) {
      //   fmt::println("1 {}", c);
      //   fmt::println("  VS  {}", canal.printConstr(c));
      // }
      // fmt::println("\n{}", canal.printConstr(term_constr));
      // for (auto c : inc2) {
      //   fmt::println("  VS  {}", canal.printConstr(c));
      // }
      if (canal.contradicts(term_constr, inc1)) {
        false_t = cfg.bbrs[p1].bb->get_terminator();
        false_t_bb_id = false_t.get_bb_id(curr.bb);
        found_path = true;
      } else if (canal.contradicts(term_constr, inc2)) {
        false_t = cfg.bbrs[p2].bb->get_terminator();
        false_t_bb_id = false_t.get_bb_id(curr.bb);
        found_path = true;
      }
    }
  }

  if (found_path) {
    // TODO: HEURISTIC
    ASSERT(
        cond_tail_duplication(ctx, cfg, dom, curr.bb, term,
                              {.term = false_t, .inc_bb_id = false_t_bb_id}));
  }
  return flags_changed ? Res::Changed : Res::NoChange;
}

SimplifyCFG::Res SimplifyCFG::pull_through_bb_args(CFG &cfg, CFG::Node &curr,
                                                   size_t bb_id,
                                                   bool is_entry) {
  if (is_entry) {
    return Res::NoChange;
  }

  // auto term = curr.bb->get_terminator();
  // if (!term->is(fir::InstrType::CondBranchInstr)) {
  //   return Res::NoChange;
  // }
  // auto cond = term->args[0];
  // if(cond.is_instr()){

  // }
  size_t arg_id = 0;
  for (auto &arg : curr.bb->args) {
    if (arg->get_n_uses() != 1) {
      continue;
    }
    auto &use = arg->uses[0];

    if (use.user->is(fir::InstrType::ITrunc)) {
      auto target_ty = use.user->result_type();

      for (auto incoming_bb_id : cfg.bbrs[bb_id].pred) {
        auto incoming_bb = cfg.bbrs[incoming_bb_id].bb;
        auto incom_term = incoming_bb->get_terminator();
        fir::Builder bb{incoming_bb};
        bb.at_penultimate(incoming_bb);
        for (size_t target_i = 0; target_i < incom_term->bbs.size();
             target_i++) {
          auto target_bb = incom_term->bbs[target_i];
          if (target_bb.bb != curr.bb) {
            continue;
          }
          auto r = bb.build_itrunc(target_bb.args[arg_id], target_ty);
          incom_term.replace_bb_arg(target_i, arg_id, r);
        }
      }
      arg->_type = target_ty;
      use.user->replace_all_uses(fir::ValueR{arg});
      TODO("impl dodes this work");
      return Res::Changed;
    }
    arg_id++;
  }

  return Res::NoChange;
}

SimplifyCFG::Res SimplifyCFG::static_select_call_into_branch(
    fir::Function &func, CFG::Node &curr) {
  auto *ctx = func.ctx;
  for (auto i : curr.bb->instructions) {
    if (!i->is(fir::InstrType::CallInstr) || !i->args[0].is_instr()) {
      continue;
    }
    auto func_arg = i->args[0].as_instr();
    if (!func_arg->is(fir::InstrType::SelectInstr) ||
        !func_arg->args[1].is_constant() || !func_arg->args[2].is_constant() ||
        func_arg->get_n_uses() != 1) {
      continue;
    }
    auto ptr1 = func_arg->args[1].as_constant();
    auto ptr2 = func_arg->args[2].as_constant();
    if (!ptr1->is_func() || !ptr2->is_func() || ptr1->as_func()->is_decl() ||
        ptr2->as_func()->is_decl()) {
      continue;
    }
    auto call_res_used = i->get_n_uses() > 0;

    fir::Builder buh{i};
    auto start_bb = i->get_parent();
    auto true_bb = buh.append_bb();
    auto false_bb = buh.append_bb();
    auto end_bb = split_block(i);

    if (call_res_used) {
      auto res_arg = ctx->storage.insert_bb_arg(
          fir::BBArgumentData{end_bb, i->result_type()});
      end_bb.add_arg(res_arg);
      i->replace_all_uses(fir::ValueR{res_arg});
    }

    buh.at_end(start_bb);
    buh.build_cond_branch(func_arg->args[0], true_bb, false_bb);

    {
      buh.at_end(true_bb);
      auto call_res = buh.build_call(func_arg->args[1],
                                     ptr1->as_func()->func_ty, i->result_type(),
                                     {i->args.begin() + 1, i->args.end()});
      auto b = buh.build_branch(end_bb);
      if (call_res_used) {
        b.add_bb_arg(0, call_res);
      }
    }

    {
      buh.at_end(false_bb);
      auto call_res = buh.build_call(func_arg->args[2],
                                     ptr1->as_func()->func_ty, i->result_type(),
                                     {i->args.begin() + 1, i->args.end()});
      auto b = buh.build_branch(end_bb);
      if (call_res_used) {
        b.add_bb_arg(0, call_res);
      }
    }

    i.destroy();
    func_arg.destroy();
    return SimplifyCFG::Res::NeedUpdate;
  }
  return SimplifyCFG::Res::NoChange;
}

SimplifyCFG::Res SimplifyCFG::remove_dead_bb(CFG &cfg, Dominators &dom,
                                             CFG::Node &curr,
                                             fir::Function &func, size_t bb_id,
                                             bool is_entry) {
  if (is_entry) {
    return Res::NoChange;
  }

  bool is_dead = false;
  if (curr.pred.empty()) {
    is_dead = true;
  }
  // or all bs that jump into this bb are all dominated by this bb. A back edge
  // from the block to itself counts (a block does not strictly dominate
  // itself): a loop with no other way in is dead as well. If it stays, its
  // block arguments only have the back edge values as incoming values and get
  // replaced by them, which makes instructions use their own result.
  if (!is_dead) {
    is_dead = true;
    for (auto pred : curr.pred) {
      if (pred == bb_id || dom.strict_dominates(bb_id, pred)) {
        continue;
      }
      is_dead = false;
      break;
    }
  }

  if (is_dead) {
    ZoneScopedN("rem dead bb");
    auto *ctx = func.ctx;
    // preds are dominated by this bb so they are dead as well but still
    // target it, detach them so no terminator points to the removed bb
    for (auto pred : curr.pred) {
      if (func.basic_blocks[pred]->get_terminator()->is(
              fir::InstrType::SwitchInstr)) {
        return Res::NoChange;
      }
    }
    for (auto pred : curr.pred) {
      auto pred_bb = func.basic_blocks[pred];
      auto pred_term = pred_bb->get_terminator();
      if (pred_term->is(fir::InstrType::CondBranchInstr) &&
          pred_term->bbs[0].bb != pred_term->bbs[1].bb) {
        const u32 other = 1 - pred_term.get_bb_id(curr.bb);
        fir::Builder buh{pred_bb};
        buh.at_end(pred_bb);
        auto new_term = buh.build_branch(pred_term->bbs[other].bb);
        for (auto bb_arg : pred_term->bbs[other].args) {
          new_term.add_bb_arg(0, bb_arg);
        }
        pred_term.destroy();
      } else if (pred_term->is(fir::InstrType::CondBranchInstr) ||
                 pred_term->is(fir::InstrType::BranchInstr)) {
        fir::Builder buh{pred_bb};
        buh.at_end(pred_bb);
        buh.build_unreach();
        pred_term.destroy();
      }
    }
    for (auto i : func.basic_blocks[bb_id]->args) {
      if (i->get_n_uses() > 0) {
        i->replace_all_uses(fir::ValueR{ctx->get_poisson_value(i->get_type())});
      }
    }
    for (auto i : func.basic_blocks[bb_id]->instructions) {
      for (u32 r = 0; r < i->n_results(); r++) {
        auto res = i.result(r);
        if (res.get_n_uses() > 0) {
          res.replace_all_uses(
              fir::ValueR{ctx->get_poisson_value(i.result_type(r))});
        }
      }
    }
    func.basic_blocks[bb_id]->remove_from_parent(true, true, true, bb_id);
    cfg.update_delete(bb_id);
    dom.update(cfg);
    return Res::Changed;
  }
  return Res::NoChange;
}

// Everything that feeds an instruction with an effect: the operands of such
// instructions, of live instructions and, through the branches into its block,
// the values passed to a live bb arg. A bb arg outside of it only has uses that
// forward it (possibly in a loop of blocks) or compute unused values.
struct LiveBBArgs {
  bool valid = false;
  TSet<fir::Instr> instrs;
  TSet<fir::BBArgument> args;

  void compute(fir::Function &func) {
    instrs.clear();
    args.clear();
    TVec<fir::ValueR> worklist;
    auto mark = [&](fir::ValueR v) {
      if (v.is_instr()) {
        if (instrs.insert(v.as_instr()).second) {
          worklist.push_back(v);
        }
      } else if (v.is_bb_arg()) {
        if (args.insert(v.as_bb_arg()).second) {
          worklist.push_back(v);
        }
      }
    };
    for (auto &bb : func.get_bbs()) {
      for (auto &instr : bb->get_instrs()) {
        if (instr->is_critical() || instr->pot_modifies_mem() ||
            instr->has_pot_sideeffects()) {
          if (instrs.insert(instr).second) {
            for (auto a : instr->get_args()) {
              mark(a);
            }
          }
        }
      }
    }
    while (!worklist.empty()) {
      auto v = worklist.back();
      worklist.pop_back();
      if (v.is_instr()) {
        for (auto a : v.as_instr()->get_args()) {
          mark(a);
        }
      } else {
        auto arg = v.as_bb_arg();
        auto bb = arg->get_parent();
        size_t idx = 0;
        while (bb->args[idx] != arg) {
          idx++;
        }
        for (auto use : bb->get_uses()) {
          mark(use.user->bbs[use.argId].args[idx]);
        }
      }
    }
    valid = true;
  }
};

namespace {
// a use that is a real operand of an instruction with an effect
bool has_direct_true_use(fir::BBArgument v) {
  for (auto use : v->get_uses()) {
    if (use.type == fir::UseType::NormalArg &&
        (use.user->is_critical() || use.user->pot_modifies_mem() ||
         use.user->has_pot_sideeffects())) {
      return true;
    }
  }
  return false;
}
}  // namespace

bool SimplifyCFG::remove_dead_bb_arg(CFG::Node &curr, fir::Function &func,
                                     bool is_entry, LiveBBArgs &live) {
  if (curr.bb->n_args() == 0 || is_entry) {
    return false;
  }
  ZoneScopedN("rem dead bb arg");
  bool changed = false;
  auto n_args = curr.bb->n_args();
  for (u32 ip1 = n_args; ip1 > 0; ip1--) {
    auto i = ip1 - 1;
    auto value = curr.bb->args[i];
    if (value->get_n_uses() != 0) {
      if (has_direct_true_use(value)) {
        continue;
      }
      if (!live.valid) {
        live.compute(func);
      }
      if (live.args.contains(value)) {
        continue;
      }
    }
    // remove from all uses where we jump into this bb
    for (auto use : curr.bb->get_uses()) {
      ASSERT(use.type == fir::UseType::BB);
      use.user.remove_bb_arg(use.argId, i);
    }
    if (value->get_n_uses() != 0) {
      value->replace_all_uses(
          fir::ValueR{func.ctx->get_poisson_value(value->get_type())});
    }
    curr.bb->args.erase(curr.bb->args.begin() + i);
    changed = true;
  }
  return changed;
}

namespace {

struct DiffValues {
  fir::Use use1;
  fir::ValueR old_val;
  fir::Use use2;
};

enum class KeptArg { NotApplicable, Handled, Fail };

// The kept block may already have block arguments from earlier merges. An
// operand that is one of them is matched by recording what the removed block
// has at that position, its incoming edges pass that value for the argument.
KeptArg match_kept_arg(fir::ValueR a1, fir::ValueR a2, fir::BasicBlock kept,
                       fir::BasicBlock removed, TVec<fir::ValueR> &arg_map) {
  if (a2.is_bb_arg() && a2.as_bb_arg()->get_parent() == kept) {
    // not available in the predecessors of the removed block
    return KeptArg::Fail;
  }
  if (!a1.is_bb_arg() || a1.as_bb_arg()->get_parent() != kept) {
    return KeptArg::NotApplicable;
  }
  if (a2.is_instr() && a2.as_instr()->get_parent() == removed) {
    return KeptArg::Fail;
  }
  for (u32 k = 0; k < kept->n_args(); k++) {
    if (kept->args[k] == a1.as_bb_arg()) {
      if (arg_map[k].is_invalid()) {
        if (a1.get_type() != a2.get_type()) {
          return KeptArg::Fail;
        }
        arg_map[k] = a2;
        return KeptArg::Handled;
      }
      return arg_map[k] == a2 ? KeptArg::Handled : KeptArg::Fail;
    }
  }
  return KeptArg::Fail;
}

// lane indices and shuffle masks are immediates of the instruction, a block
// argument cannot stand in for them
bool is_immediate_operand(fir::Instr instr, u32 idx) {
  if (instr->is(fir::InstrType::ExtractElement)) {
    return idx == 1;
  }
  if (instr->is(fir::InstrType::InsertElement)) {
    return idx == 2;
  }
  if (instr->is(fir::VectorISubType::Shuffle)) {
    return idx == 2;
  }
  return false;
}

bool wants_constant_operand(fir::Instr instr, u32 idx) {
  using Sub = fir::BinaryInstrSubType;
  switch (static_cast<Sub>(instr->subtype)) {
    case Sub::IntSDiv:
    case Sub::IntUDiv:
    case Sub::IntSRem:
    case Sub::IntURem:
    case Sub::Shl:
    case Sub::Shr:
    case Sub::AShr:
      return idx == 1;
    case Sub::IntMul:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] bool check_args(fir::Instr i1, fir::Instr i2,
                              TMap<fir::Instr, fir::Instr> &local_value_map,
                              size_t &cost, TVec<DiffValues> &difference_values,
                              TVec<fir::ValueR> &arg_map) {
  for (u32 i = 0; i < i1->args.size(); i++) {
    auto &arg1 = i1->args[i];
    auto &arg2 = i2->args[i];
    if (arg1 != arg2 && is_immediate_operand(i1, i)) {
      return false;
    }
    // different constants would become a block argument, the backend has no
    // cheap form for a divisor, shift amount or multiplier that is not a
    // constant
    if (arg1 != arg2 && arg1.is_constant() && arg2.is_constant() &&
        i1->is(fir::InstrType::BinaryInstr) && wants_constant_operand(i1, i) &&
        !i1->args[1 - i].is_constant()) {
      return false;
    }
    auto kept_res =
        match_kept_arg(arg1, arg2, i1->get_parent(), i2->get_parent(), arg_map);
    if (kept_res == KeptArg::Fail) {
      return false;
    }
    if (kept_res == KeptArg::Handled) {
      continue;
    }
    if (arg1 == arg2) {
      // a value of one of the two blocks is a different execution of the
      // instruction once the blocks are merged
      if (arg1.is_instr() &&
          (arg1.as_instr()->get_parent() == i1->get_parent() ||
           arg1.as_instr()->get_parent() == i2->get_parent())) {
        return false;
      }
      continue;
    }
    // if either is a local arg
    //  then both need to be and both need topoint to the same
    if (arg1.is_instr() && arg2.is_instr()) {
      auto arg1I = arg1.as_instr();
      auto arg2I = arg2.as_instr();
      if (local_value_map.contains(arg1I)) {
        if (local_value_map.at(arg1I) == arg2I) {
          continue;
        }
        return false;
      }
      if (arg2I->get_parent() == i2->get_parent()) {
        return false;
      }
    } else if (arg1.is_instr() && !arg2.is_instr()) {
      auto arg1I = arg1.as_instr();
      if (arg1I->get_parent() == i1->get_parent()) {
        return false;
      }
    } else if (!arg1.is_instr() && arg2.is_instr()) {
      auto arg2I = arg2.as_instr();
      if (arg2I->get_parent() == i2->get_parent()) {
        return false;
      }
    }

    if (arg1.get_type() != arg2.get_type()) {
      // the new block argument could only have one of the types
      return false;
    }
    difference_values.push_back({.use1 = fir::Use::norm(i1, i),
                                 .old_val = i1->args[i],
                                 .use2 = fir::Use::norm(i2, i)});
    cost += 1;
  }
  return true;
}

[[nodiscard]] bool match_term(fir::Instr i1, fir::Instr i2,
                              TMap<fir::Instr, fir::Instr> &local_value_map,
                              size_t &cost, TVec<DiffValues> &difference_values,
                              TVec<fir::ValueR> &arg_map) {
  if (i1 == i2) {
    return true;
  }
  if (i1->instr_type != i2->instr_type || i1->subtype != i2->subtype ||
      i1->args.size() != i2->args.size() || i1->bbs.size() != i2->bbs.size()) {
    return false;
  }
  for (size_t bb_id = 0; bb_id < i1->bbs.size(); bb_id++) {
    auto &bb1 = i1->bbs[bb_id];
    auto &bb2 = i2->bbs[bb_id];
    if (bb1.bb != bb2.bb) {
      // if we jump to different targs abort
      // NOTE: if we wouldnt do this wwe would atleast need to check that they
      // dont jump to eachother (i think)
      return false;
    }
    if (bb1.args.size() != bb2.args.size()) {
      return false;
    }
    for (size_t arg_id = 0; arg_id < bb1.args.size(); arg_id++) {
      auto &a1 = bb1.args[arg_id];
      auto &a2 = bb2.args[arg_id];
      auto kept_res =
          match_kept_arg(a1, a2, i1->get_parent(), i2->get_parent(), arg_map);
      if (kept_res == KeptArg::Fail) {
        return false;
      }
      if (kept_res == KeptArg::Handled) {
        continue;
      }
      if (a1 == a2) {
        if (a1.is_instr() && (a1.as_instr()->get_parent() == i1->parent ||
                              a1.as_instr()->get_parent() == i2->parent)) {
          return false;
        }
        continue;
      }
      if ((!a1.is_constant() &&
           (a1.is_instr() && a1.as_instr()->get_parent() == i1->parent)) ||
          (!a2.is_constant() &&
           (a2.is_instr() && a2.as_instr()->get_parent() == i2->parent))) {
        return false;
      }
      if (a1.is_instr() && a2.is_instr()) {
        auto a1I = a1.as_instr();
        auto a2I = a2.as_instr();
        if (local_value_map.contains(a1I)) {
          if (local_value_map.at(a1I) == a2I) {
            continue;
          }
          return false;
        }
        if (a2I->get_parent() == i2->get_parent()) {
          return false;
        }
      }
      if (a1.get_type() != a2.get_type()) {
        return false;
      }
      difference_values.push_back({fir::Use::bb_arg(i1, bb_id, arg_id), a1,
                                   fir::Use::bb_arg(i2, bb_id, arg_id)});
      cost += 1;
    }
  }
  auto res =
      check_args(i1, i2, local_value_map, cost, difference_values, arg_map);
  if (i1->is(fir::InstrType::ReturnInstr)) {
    cost = std::max(1UL, cost) - 1;
  }
  return res;
}

u64 bb_signature(fir::BasicBlock bb) {
  u64 h = bb->instructions.size();
  for (auto instr : bb->instructions) {
    h = (h * 0x100000001b3ULL) ^ static_cast<u64>(instr->instr_type);
    h = (h * 0x100000001b3ULL) ^ static_cast<u64>(instr->subtype);
    h = (h * 0x100000001b3ULL) ^ instr->args.size();
  }
  return h;
}

bool dup_bb_to_args_per_bb(fir::BasicBlock bb1, fir::Function &func,
                           size_t &bb_id,
                           TMap<u64, TVec<fir::BasicBlock>> &earlier,
                           bool &cfg_dirty, TVec<DiffValues> &difference_values,
                           TMap<fir::Instr, fir::Instr> &local_value_map,
                           TVec<fir::ValueR> &arg_map, CFG &cfg) {
  constexpr u32 N_INSTRS_UPPERBOUND = 20;
  constexpr u32 MAX_COMPARISONS = 32;
  u32 comparisons = 0;
  auto *ctx = func.ctx;
  bool modified = false;
  const auto bb1n_instr = bb1->instructions.size();

  if (bb1->n_instrs() > N_INSTRS_UPPERBOUND) {
    return false;
  }

  // the processed blocks with the same signature, in function order
  auto &candidates = earlier[bb_signature(bb1)];
  for (size_t cand = 0; cand < candidates.size(); cand++) {
    const fir::BasicBlock bb2 = candidates[cand];
    if ((bb1->n_args() != 0 && bb2->n_args() != 0) ||
        bb1->instructions.size() != bb2->instructions.size()) {
      continue;
    }
    // the block with arguments is kept, the other one is removed
    const bool remove_bb1 = bb1->n_args() == 0 && bb2->n_args() != 0;
    const fir::BasicBlock kept = remove_bb1 ? bb2 : bb1;
    const fir::BasicBlock removed = remove_bb1 ? bb1 : bb2;
    bool found = true;
    for (size_t i = 0; i < bb1->instructions.size(); i++) {
      auto i1 = kept->instructions[i];
      auto i2 = removed->instructions[i];
      if (i1->is_multi_result() || i2->is_multi_result() ||
          i1->instr_type != i2->instr_type || i1->subtype != i2->subtype ||
          i1->args.size() != i2->args.size() ||
          i1->result_type() != i2->result_type()) {
        found = false;
        break;
      }
    }
    if (!found) {
      continue;
    }
    if (++comparisons > MAX_COMPARISONS) {
      break;
    }
    // match_term needs identical jump targets, check that before building the
    // value map
    {
      auto t1 = kept->get_terminator();
      auto t2 = removed->get_terminator();
      bool same_targets = t1->bbs.size() == t2->bbs.size();
      for (size_t t = 0; same_targets && t < t1->bbs.size(); t++) {
        same_targets = t1->bbs[t].bb == t2->bbs[t].bb &&
                       t1->bbs[t].args.size() == t2->bbs[t].args.size();
      }
      if (!same_targets) {
        continue;
      }
    }
    size_t cost = 0;
    local_value_map.clear();
    for (size_t i = 0; i < bb1n_instr; i++) {
      local_value_map.insert({kept->instructions[i], removed->instructions[i]});
    }
    // setup local value map this allows us to check if it references the same
    // local instruction
    difference_values.clear();
    arg_map.assign(kept->n_args(), fir::ValueR{});
    auto term1 = kept->get_terminator();
    auto term2 = removed->get_terminator();
    if (!match_term(term1, term2, local_value_map, cost, difference_values,
                    arg_map)) {
      continue;
    }

    for (size_t i = 0; i < bb1n_instr; i++) {
      if (difference_values.size() > 4) {
        found = false;
        break;
      }
      auto i1 = kept->instructions[i];
      auto i2 = removed->instructions[i];
      if (!check_args(i1, i2, local_value_map, cost, difference_values,
                      arg_map)) {
        found = false;
        break;
      }
    }
    // values of the removed block that are used elsewhere would lose their
    // definition
    for (auto instr : removed->instructions) {
      for (auto use : instr->get_uses()) {
        if (use.user->get_parent() != removed) {
          found = false;
          break;
        }
      }
      if (!found) {
        break;
      }
    }
    if (!found) {
      continue;
    }
    if (cfg_dirty) {
      // only needed here, rebuilding after every merge is quadratic
      cfg = CFG{func};
      cfg_dirty = false;
    }
    if (std::ranges::equal(cfg.bbrs[cfg.get_bb_id(kept)].pred,
                           cfg.bbrs[cfg.get_bb_id(removed)].pred)) {
      // TODO: modify costs
      auto p = cfg.bbrs[cfg.get_bb_id(kept)].pred.size() * 2;
      cost = std::max(cost, p) - p;
    }
    if (cost * 4 <= bb1n_instr) {
      fir::BasicBlock res_bb1 = kept;
      fir::BasicBlock res_bb2 = removed;
      const u32 n_old_args = res_bb1->n_args();

      for (auto &diff : difference_values) {
        auto new_arg = ctx->storage.insert_bb_arg(
            fir::BBArgumentData{res_bb1, diff.use1.get_type()});
        res_bb1.add_arg(new_arg);
        diff.use1.replace_use(fir::ValueR{new_arg});
      }

      for (auto u1 : res_bb1->uses) {
        ASSERT(u1.type == fir::UseType::BB);
        for (auto &diff : difference_values) {
          u1.user.add_bb_arg(u1.argId, diff.old_val);
        }
      }
      for (auto u2 : res_bb2->uses) {
        ASSERT(u2.type == fir::UseType::BB);
        // the old arguments of the kept block first, then the new ones
        for (u32 k = 0; k < n_old_args; k++) {
          auto v = !arg_map[k].is_invalid()
                       ? arg_map[k]
                       : fir::ValueR{ctx->get_poisson_value(
                             res_bb1->args[k]->get_type())};
          u2.user.add_bb_arg(u2.argId, v);
        }
        for (auto &diff : difference_values) {
          u2.user.add_bb_arg(u2.argId, diff.use2.get_value());
        }
      }
      res_bb2->replace_all_uses(fir::ValueR(res_bb1));
      ASSERT(res_bb2->get_n_uses() == 0);
      // code that is not reachable anymore may still use values of the block
      for (auto instr : res_bb2->instructions) {
        if (instr->get_n_uses() > 0) {
          instr->replace_all_uses(
              fir::ValueR{ctx->get_poisson_value(instr.result_type())});
        }
      }
      res_bb2->remove_from_parent(true, true, true);
      utils::StatCollector::get().addi(1, "MergedBBBlocks");
      modified = true;
      if (remove_bb1) {
        // the current block is gone, the caller moves on to the block that
        // took its place
        bb_id--;
        return modified;
      }
      candidates.erase(candidates.begin() + static_cast<i64>(cand));
      cand--;
      bb_id--;
    }
  }
  candidates.push_back(bb1);

  return modified;
}
}  // namespace

bool SimplifyCFG::dup_bb_to_args(fir::Function &func, CFG &cfg) {
  ZoneScopedN("dup bb to arg");
  bool modified = false;
  TVec<DiffValues> difference_values;
  TMap<fir::Instr, fir::Instr> local_value_map;
  TVec<fir::ValueR> arg_map;

  bool cfg_dirty = false;
  TMap<u64, TVec<fir::BasicBlock>> earlier;

  for (size_t bb_id = 1; bb_id < func.basic_blocks.size(); bb_id++) {
    bool mod = dup_bb_to_args_per_bb(func.basic_blocks[bb_id], func, bb_id,
                                     earlier, cfg_dirty, difference_values,
                                     local_value_map, arg_map, cfg);
    cfg_dirty |= mod;
    modified |= mod;
  }
  return modified;
}

bool SimplifyCFG::remove_useless_bb_args(CFG &cfg, CFG::Node &curr) {
  if (curr.pred.size() == 1 && curr.bb->n_args() != 0) {
    ZoneScopedN("rem useless bb args");
    auto n_args = curr.bb->n_args();
    auto pred_term = cfg.bbrs[curr.pred[0]].bb->get_terminator();
    auto pred_term_bb_id = pred_term.get_bb_id(curr.bb);
    for (u32 i = 0; i < n_args; i++) {
      curr.bb->args[i]->replace_all_uses(
          pred_term->bbs[pred_term_bb_id].args[i]);
    }
    curr.bb->clear_args();
    pred_term.clear_bb_args(pred_term_bb_id);
    return true;
  }
  return false;
}

bool SimplifyCFG::remove_dup_bb_args(CFG::Node &curr, bool is_entry) {
  if (curr.bb->n_args() < 2 || is_entry || curr.pred.size() == 0) {
    return false;
  }
  ZoneScopedN("rem dup bb args");
  TVec<std::pair<u32, u32>> dup_pairs;
  // go through one of the users and check its args
  //  if there are duplicates, store them into dup_pairs as potential duplicates
  // we first find any dups one one input and then later verify that its true
  // duplicateas
  const auto &use0 = curr.bb->uses[0];
  const auto &args_use0 = use0.user->bbs[use0.argId].args;
  for (u32 arg1_id = 0; arg1_id < args_use0.size(); arg1_id++) {
    u32 latest_dup = 0;
    for (u32 arg2_id = arg1_id + 1; arg2_id < args_use0.size(); arg2_id++) {
      if (args_use0[arg1_id] == args_use0[arg2_id]) {
        latest_dup = arg2_id;
      }
    }
    // we store the latest dup so we have only every dup once in here instead of
    // multiple times
    if (latest_dup != 0) {
      dup_pairs.emplace_back(latest_dup, arg1_id);
    }
  }
  if (dup_pairs.empty()) {
    return false;
  }
  // now we need to verify if these are duplicates in all uses
  for (size_t usei = 1; usei < curr.bb->uses.size(); usei++) {
    auto &use = curr.bb->uses[usei];
    auto &args_use = use.user->bbs[use.argId].args;
    for (size_t ip1 = dup_pairs.size(); ip1 > 0; ip1--) {
      auto &p = dup_pairs[ip1 - 1];
      if (args_use[p.first] != args_use[p.second]) {
        dup_pairs.erase(dup_pairs.begin() + static_cast<i64>(ip1 - 1));
        continue;
      }
    }
  }
  if (dup_pairs.empty()) {
    return false;
  }
  // since the ordering is not really nice since we could have duplicates
  //  that are sorounded by another duplicate pair
  //  we first do cleanup and set the duplicates to only use the second of the
  //  pair then since the first is ordered nicely we can just delete them
  // first cleanup all the uses of the first
  for (auto [a, b] : dup_pairs) {
    curr.bb->args[a]->replace_all_uses(fir::ValueR{curr.bb->args[b]});
  }
  // then cleanup all the inputs and a itself
  // since we can have multiple thingies that we need to remove we need to
  // deduplicate them
  // erase from the back so the indices of the remaining ones stay valid
  TVec<u32> dupls;
  for (auto &[a, _] : dup_pairs) {
    dupls.push_back(a);
  }
  std::ranges::sort(dupls, std::greater<>{});
  dupls.erase(std::unique(dupls.begin(), dupls.end()), dupls.end());
  for (auto &use : curr.bb->uses) {
    for (auto d : dupls) {
      use.user.remove_bb_arg(use.argId, d);
    }
  }
  for (auto d : dupls) {
    curr.bb->remove_arg(d);
  }

  // for (auto [a, b] : dup_pairs) {
  //   fmt::println("{{{}:{}}}", a, b);
  // }
  // for (auto &use : curr.bb->uses) {
  //   fmt::println("{:cd}", use.user->get_parent());
  // }
  // fmt::println("{:cd}", curr.bb);

  // TODO("impl");
  return true;
}
bool SimplifyCFG::remove_constant_bb_args(CFG::Node &curr, bool is_entry) {
  if (curr.bb->n_args() == 0 || is_entry) {
    return false;
  }
  ZoneScopedN("rem const bb args");
  auto n_args = curr.bb->n_args();
  bool modified = false;
  // the uses of the block itself do not change while its args are removed
  TVec<fir::Use> uses{curr.bb->uses.begin(), curr.bb->uses.end()};
  for (u32 ip1 = n_args; ip1 > 0; ip1--) {
    auto i = ip1 - 1;
    fir::ValueR c_value{};
    bool is_c = true;

    for (auto use : uses) {
      ASSERT(use.type == fir::UseType::BB);
      auto pred_term = use.user;
      auto pred_term_bb_id = use.argId;
      auto incoming_arg = pred_term->bbs[pred_term_bb_id].args[i];
      if (c_value.is_invalid() || incoming_arg.eql(c_value)) {
        c_value = incoming_arg;
      } else if (incoming_arg.is_bb_arg() &&
                 incoming_arg.as_bb_arg() == curr.bb->args[i]) {
      } else {
        is_c = false;
        break;
      }
    }
    // all edges are self edges
    if (!is_c || c_value.is_invalid() ||
        (c_value.is_bb_arg() && c_value.as_bb_arg() == curr.bb->args[i])) {
      continue;
    }
    for (auto use : uses) {
      ASSERT(use.type == fir::UseType::BB);
      // a terminator can target the block with both edges
      use.user.remove_bb_arg(use.argId, i);
    }
    curr.bb->args[i]->replace_all_uses(c_value);
    curr.bb->args.erase(curr.bb->args.begin() + i);
    modified = true;
    // return true;
  }
  return modified;
}

bool SimplifyCFG::remove_unreach(CFG &cfg, CFG::Node &curr, bool is_entry) {
  if (is_entry) {
    return false;
  }
  if (!curr.bb->get_terminator()->is(fir::InstrType::Unreachable)) {
    return false;
  }
  ZoneScopedN("rem unreach");
  // TODO: right now if it can diverge we cancel the transformation
  //  but we could instead only delete everything after the last point at which
  //  it could diverge
  for (auto instr : curr.bb->instructions) {
    // just switching to make sure to update this
    switch (instr->instr_type) {
      case fir::InstrType::CallInstr:
        return false;
      case fir::InstrType::Intrinsic:
        switch (static_cast<fir::IntrinsicSubType>(instr->subtype)) {
          case fir::IntrinsicSubType::INVALID:
          case fir::IntrinsicSubType::CTLZ:
          case fir::IntrinsicSubType::CTTZ:
          case fir::IntrinsicSubType::Abs:
          case fir::IntrinsicSubType::FAbs:
          case fir::IntrinsicSubType::VA_end:
          case fir::IntrinsicSubType::VA_start:
          case fir::IntrinsicSubType::UMin:
          case fir::IntrinsicSubType::UMax:
          case fir::IntrinsicSubType::SMin:
          case fir::IntrinsicSubType::SMax:
          case fir::IntrinsicSubType::UAddSat:
          case fir::IntrinsicSubType::USubSat:
          case fir::IntrinsicSubType::SAddSat:
          case fir::IntrinsicSubType::SSubSat:
          case fir::IntrinsicSubType::FMin:
          case fir::IntrinsicSubType::FMax:
          case fir::IntrinsicSubType::FMinimum:
          case fir::IntrinsicSubType::FMaximum:
          case fir::IntrinsicSubType::FRound:
          case fir::IntrinsicSubType::FFloor:
          case fir::IntrinsicSubType::PopCnt:
          case fir::IntrinsicSubType::Bswap:
          case fir::IntrinsicSubType::FCeil:
          case fir::IntrinsicSubType::FTrunc:
          case fir::IntrinsicSubType::Fma:
          case fir::IntrinsicSubType::Clmul:
          case fir::IntrinsicSubType::PackSS:
          case fir::IntrinsicSubType::PackUS:
          case fir::IntrinsicSubType::Pext:
          case fir::IntrinsicSubType::PMulHW:
          case fir::IntrinsicSubType::PMaddWD:
          case fir::IntrinsicSubType::PMaddUBSW:
          case fir::IntrinsicSubType::PermD:
          case fir::IntrinsicSubType::MoveMask:
          case fir::IntrinsicSubType::IsConstant:
          case fir::IntrinsicSubType::Memset:
          case fir::IntrinsicSubType::Memcpy:
          case fir::IntrinsicSubType::Memmove:
          case fir::IntrinsicSubType::Memcmp:
          case fir::IntrinsicSubType::MaskedLoad:
          case fir::IntrinsicSubType::Gather:
          case fir::IntrinsicSubType::MaskedStore:
          case fir::IntrinsicSubType::InlineAsm:
          case fir::IntrinsicSubType::InlineAsmPure:
          case fir::IntrinsicSubType::TlsAddress:
          case fir::IntrinsicSubType::FrameAddress:
            break;
        }
      case fir::InstrType::VectorInstr:
      case fir::InstrType::ReduceInstr:
      case fir::InstrType::ICmp:
      case fir::InstrType::FCmp:
      case fir::InstrType::BinaryInstr:
      case fir::InstrType::UnaryInstr:
      case fir::InstrType::AllocaInstr:
      case fir::InstrType::ExtractElement:
      case fir::InstrType::InsertElement:
      case fir::InstrType::ITrunc:
      case fir::InstrType::ZExt:
      case fir::InstrType::SExt:
      case fir::InstrType::Conversion:
      case fir::InstrType::SelectInstr:
      case fir::InstrType::ReturnInstr:
      case fir::InstrType::BranchInstr:
      case fir::InstrType::CondBranchInstr:
      case fir::InstrType::SwitchInstr:
      case fir::InstrType::Unreachable:
      case fir::InstrType::LoadInstr:
      case fir::InstrType::StoreInstr:
      case fir::InstrType::AtomicRMW:
      case fir::InstrType::Fence:
        break;
    }
  }

  bool applied = false;
  for (auto pred : curr.pred) {
    auto pred_bb = cfg.bbrs[pred].bb;
    auto pred_term = pred_bb->get_terminator();
    if (pred_term->is(fir::InstrType::SwitchInstr)) {
      // TODO: impl
      continue;
    }
    if (pred_term->is(fir::InstrType::CondBranchInstr)) {
      fir::Builder bb(pred_bb);
      bb.at_end(pred_bb);

      u32 target_bb_arg_id = pred_term.get_bb_id(curr.bb);
      ASSERT(target_bb_arg_id == 0 || target_bb_arg_id == 1);
      u32 other_bb_arg_id = 1 - target_bb_arg_id;

      auto new_term = bb.build_branch(pred_term->bbs[other_bb_arg_id].bb);
      for (auto bb_arg : pred_term->bbs[other_bb_arg_id].args) {
        new_term.add_bb_arg(0, bb_arg);
      }
      pred_term.destroy();
      applied = true;
    } else if (pred_term->is(fir::InstrType::BranchInstr)) {
      fir::Builder bb(pred_bb);
      bb.at_end(pred_bb);
      bb.build_unreach();
      pred_term.destroy();
      applied = true;
    }
  }

  return applied;
}

SimplifyCFG::Res SimplifyCFG::distribute_return_unreach(CFG &cfg,
                                                        CFG::Node &curr) {
  if (curr.bb->n_instrs() == 1 &&
      (curr.bb->get_terminator()->is(fir::InstrType::ReturnInstr) ||
       curr.bb->get_terminator()->is(fir::InstrType::Unreachable))) {
    ZoneScopedN("distr ret unreach");
    const auto n_args = curr.bb->n_args();
    const auto return_instr = curr.bb->get_terminator();
    TMap<fir::ValueR, fir::ValueR> subs{};
    bool modified_any = false;
    // bool modified_all = true;
    // TVec<u32> deleted;
    for (auto pred_id : curr.pred) {
      auto &pred = cfg.bbrs[pred_id];
      auto prev_term = pred.bb->get_terminator();
      if (pred.succ.size() != 1) {
        // modified_all = false;
        continue;
      }
      modified_any = true;
      subs.clear();
      for (size_t bb_arg_id = 0; bb_arg_id < n_args; bb_arg_id++) {
        subs.insert({fir::ValueR{curr.bb->args[bb_arg_id]},
                     fir::ValueR{prev_term->bbs[0].args[bb_arg_id]}});
      }

      fir::Builder bb{pred.bb};
      bb.at_end(pred.bb);

      auto new_return = bb.insert_copy(return_instr);
      new_return.substitute(subs);
      prev_term.destroy();
    }
    // if (modified_all) {
    // TODO("okak");
    // }
    if (modified_any) {
      return Res::NeedUpdate;
    }
    return Res::NoChange;
  }
  return Res::NoChange;
}

SimplifyCFG::Res SimplifyCFG::merge_empty_block_backwards(CFG &cfg,
                                                          Dominators &dom,
                                                          CFG::Node &curr,
                                                          fir::Function &func,
                                                          size_t bb_id) {
  if (curr.succ.size() != 1 || curr.succ[0] == bb_id) {
    return Res::NoChange;
  }

  auto &succ = cfg.bbrs[curr.succ[0]];
  // TODO: this setup leads to infinite replcements
  //  0x5591b4d37910():
  //    0x5591b4db2948 : () = Branch<0x5591b4d379c0()>(){}
  //  0x5591b4d37968():
  //    0x5591b4d32ba8 : () = Branch<0x5591b4d379c0()>(){}
  //  0x5591b4d379c0():
  //    0x5591b4d32998 : () = Branch<0x5591b4d37968()>(){}

  // cant call itself
  for (auto sucsuc : succ.succ) {
    if (sucsuc == curr.succ[0]) {
      return Res::NoChange;
    }
  }

  if (succ.bb->n_instrs() != 1 || succ.bb->n_args() != 0) {
    return Res::NoChange;
  }
  ZoneScopedN("merge backw");
  auto old_term = func.basic_blocks[bb_id]->get_terminator();

  fir::Builder bb{curr.bb};
  bb.at_end(curr.bb);
  bb.insert_copy(succ.bb->get_terminator());
  old_term.remove_from_parent();
  if (succ.pred.size() == 1 && succ.bb != curr.bb) {
    succ.bb->remove_from_parent(true, true, true);
    (void)dom;
    // auto succ_id = curr.succ[0];
    // cfg.update_merge_succ(bb_id, succ_id);
    // cfg.update_delete(succ_id);
    // dom.update(cfg);
    return Res::NeedUpdate;
  }
  // cfg.update_delete_term(bb_id);
  // cfg.update_merge_succ(bb_id, curr.succ[0]);
  // dom.update(cfg);
  return Res::NeedUpdate;
}

bool SimplifyCFG::merge_empty_block_forwards(CFG &cfg, CFG::Node &curr,
                                             fir::Function &func, size_t bb_id,
                                             bool is_entry) {
  if (curr.bb->n_instrs() == 1 &&
      curr.bb->get_terminator()->is(fir::InstrType::BranchInstr)) {
    ZoneScopedN("merge forw");
    ASSERT(curr.succ.size() == 1);
    auto succ = cfg.bbrs[curr.succ[0]].bb;
    if (curr.succ[0] == bb_id) {
      return false;
    }
    // if no bb args involved just replace
    if (curr.bb->n_args() == 0 && succ->n_args() == 0 &&
        (!is_entry ||
         (cfg.bbrs[curr.succ[0]].pred.size() == 1 && curr.succ[0] == 1))) {
      curr.bb->replace_all_uses(fir::ValueR(succ));
      curr.bb->remove_from_parent(true, true, true);
      return true;
    }
    // if this block doesnt have bb_args we might be able to replace all
    // incoming edges with the outgoig jump + args
    // TODO: handle entry
    if (curr.bb->n_args() == 0 && !is_entry) {
      const auto &terminator_args = curr.bb->get_terminator()->bbs[0].args;
      TVec<fir::Use> uses(curr.bb->get_uses().begin(),
                          curr.bb->get_uses().end());
      for (const auto &use : uses) {
        ASSERT(use.type == fir::UseType::BB);
        auto bb_id = use.argId;
        auto user = use.user;
        ASSERT(user->bbs[bb_id].args.size() == 0);
        user.replace_bb(bb_id, succ, false);

        // ASSERT(user->bbs[bb_id].args.size() == 0);
        for (auto old_arg : terminator_args) {
          user.add_bb_arg(bb_id, old_arg);
        }
        ASSERT(user->bbs[bb_id].args.size() == terminator_args.size());
      }
      ASSERT(curr.bb->get_n_uses() == 0);
      func.basic_blocks[bb_id]->remove_from_parent(true, true, true);
      return true;
    }
  }
  return false;
}

namespace {
// succ has exactly one incoming edge, the unconditional branch at the end of
// bb. Moves its instructions into bb and deletes it.
// with dead the emptied succ is only collected there, the caller removes the
// blocks from the function in one go
void merge_into_predecessor(fir::Function &func, fir::BasicBlock bb,
                            fir::BasicBlock succ,
                            TVec<fir::BasicBlock> *dead = nullptr,
                            size_t pos_hint = static_cast<size_t>(-1)) {
  auto old_first_term = bb->get_terminator();
  if (succ->n_args() != 0) {
    for (u32 i = 0; i < succ->n_args(); i++) {
      succ->args[i]->replace_all_uses(old_first_term->bbs[0].args[i]);
    }
    succ->clear_args();
  }

  fir::Builder b{bb};
  b.at_end(bb);
  while (!succ->instructions.empty()) {
    b.move_instr(succ->instructions[0]);
  }
  old_first_term.remove_from_parent();
  if (dead != nullptr) {
    succ->release_contents(true, true, true);
    dead->push_back(succ);
  } else {
    succ->remove_from_parent(true, true, true, pos_hint);
  }
  (void)func;
}

// succ is entered from several blocks but short and only used inside itself, so
// it can be copied into bb instead of the branch to it
bool merge_short_successor(fir::BasicBlock bb, fir::BasicBlock succ) {
  if ((succ->n_args() * 1UL) + 1 < succ->instructions.size()) {
    return false;
  }
  // The copy would be a second exit test. For the latch of a loop it makes
  // two back edges, which hides the loop from everything that wants one latch.
  if (succ->get_terminator()->is(fir::InstrType::CondBranchInstr)) {
    return false;
  }
  // a block looping on itself would be copied again and again
  for (const auto &target : succ->get_terminator()->get_bb_args()) {
    if (target.bb == succ) {
      return false;
    }
  }
  // we just check that all the bbargs and values inside the bb are *only*
  // used within this bb to not destroy any indirect usages when copying the
  // instruction
  for (auto arg : succ->args) {
    for (auto use : arg->uses) {
      if (use.user->get_parent() != succ) {
        return false;
      }
    }
  }
  for (auto instr : succ->instructions) {
    for (auto use : instr->uses) {
      if (use.user->get_parent() != succ) {
        return false;
      }
    }
  }
  auto old_first_term = bb->get_terminator();
  fir::ContextData::V2VMap subs;
  for (u32 i = 0; i < succ->n_args(); i++) {
    subs.insert({fir::ValueR{succ->args[i]},
                 fir::ValueR{old_first_term->bbs[0].args[i]}});
  }
  fir::Builder b{bb};
  b.at_end(bb);
  for (auto instr : succ->instructions) {
    auto new_instr = b.insert_copy(instr);
    new_instr.substitute(subs);
    fir::map_results(instr, new_instr, subs);
  }
  old_first_term.destroy();
  utils::StatCollector::get().addi(1, "MergedShort+ManyArgsIntoTerm");
  return true;
}
}  // namespace

bool SimplifyCFG::merge_linear_blocks(fir::Function &func) {
  ZoneScopedN("merge linear blocks");
  bool modified = false;
  // merging removes blocks from the function
  TVec<fir::BasicBlock> blocks{func.get_bbs().begin(), func.get_bbs().end()};
  const auto entry = func.get_entry();
  TVec<fir::BasicBlock> dead;
  for (auto bb : blocks) {
    // a merged away block is only taken out of the function, it stays valid
    // but has no instructions left
    if (!bb.is_valid() || bb->instructions.empty()) {
      continue;
    }
    // follow the whole chain
    while (true) {
      auto term = bb->get_terminator();
      if (!term->is(fir::InstrType::BranchInstr)) {
        break;
      }
      auto succ = term->bbs[0].bb;
      if (succ == bb) {
        break;
      }
      if (succ != entry && succ->uses.size() == 1) {
        merge_into_predecessor(func, bb, succ, &dead);
        modified = true;
        continue;
      }
      // copying can go on forever around a cycle of short blocks, once is
      // enough
      modified |= merge_short_successor(bb, succ);
      break;
    }
  }
  func.remove_blocks(dead);
  return modified;
}

bool SimplifyCFG::forward_empty_blocks(fir::Function &func) {
  ZoneScopedN("forward empty blocks");
  bool modified = false;
  TVec<fir::BasicBlock> blocks{func.get_bbs().begin(), func.get_bbs().end()};
  const auto entry = func.get_entry();
  TVec<fir::BasicBlock> dead;
  for (auto bb : blocks) {
    if (!bb.is_valid() || bb == entry || bb->n_instrs() != 1) {
      continue;
    }
    auto term = bb->get_terminator();
    if (!term->is(fir::InstrType::BranchInstr)) {
      continue;
    }
    // block arguments are replaced by what each edge passes, which only works
    // if nothing but the branch reads them
    bool args_local = true;
    for (auto arg : bb->args) {
      for (auto use : arg->uses) {
        args_local &= use.user == term;
      }
    }
    if (!args_local) {
      continue;
    }
    auto succ = term->bbs[0].bb;
    // a successor that is only entered from here is merged into this block
    // instead, forwarding would hide its block arguments behind several edges
    if (succ == bb || succ == entry || succ->uses.size() == 1) {
      continue;
    }
    // all incoming edges jump to the successor directly
    const TVec<fir::ValueR> terminator_args{term->bbs[0].args.begin(),
                                            term->bbs[0].args.end()};
    TVec<fir::Use> uses(bb->get_uses().begin(), bb->get_uses().end());
    for (const auto &use : uses) {
      ASSERT(use.type == fir::UseType::BB);
      auto user = use.user;
      TVec<fir::ValueR> edge_args{user->bbs[use.argId].args.begin(),
                                  user->bbs[use.argId].args.end()};
      user.replace_bb(use.argId, succ, false);
      for (auto old_arg : terminator_args) {
        if (old_arg.is_bb_arg() && old_arg.as_bb_arg()->get_parent() == bb) {
          for (u32 i = 0; i < bb->n_args(); i++) {
            if (fir::ValueR{bb->args[i]} == old_arg) {
              old_arg = edge_args[i];
            }
          }
        }
        user.add_bb_arg(use.argId, old_arg);
      }
    }
    ASSERT(bb->get_n_uses() == 0);
    bb->release_contents(true, true, true);
    dead.push_back(bb);
    modified = true;
  }
  func.remove_blocks(dead);
  return modified;
}

SimplifyCFG::Res SimplifyCFG::merge_linear_relation(CFG &cfg, Dominators &dom,
                                                    CFG::Node &curr,
                                                    fir::Function &func,
                                                    size_t bb_id) {
  if (curr.succ.size() != 1 || bb_id == curr.succ[0]) {
    return Res::NoChange;
  }
  auto succ_id = curr.succ[0];
  if (!func.basic_blocks[bb_id]->get_terminator()->is(
          fir::InstrType::BranchInstr)) {
    return Res::NoChange;
  }

  if (cfg.bbrs[succ_id].pred.size() == 1) {
    ZoneScopedN("merge linrel basic");
    merge_into_predecessor(func, curr.bb, func.basic_blocks[succ_id], nullptr,
                           succ_id);
    (void)dom;
    return Res::NeedUpdate;
  }
  ZoneScopedN("merge linrel adv");
  if (merge_short_successor(curr.bb, func.basic_blocks[succ_id])) {
    return Res::NeedUpdate;
  }
  return Res::NoChange;
}

namespace {
// the instruction ends up executing on both paths, so it must not trap or
// touch memory (a load behind a null check would fault)
bool safe_to_speculate(fir::Instr instr) {
  if (instr->has_pot_sideeffects() || instr->pot_reads_mem() ||
      instr->pot_modifies_mem()) {
    return false;
  }
  if (instr->is(fir::BinaryInstrSubType::IntSDiv) ||
      instr->is(fir::BinaryInstrSubType::IntUDiv) ||
      instr->is(fir::BinaryInstrSubType::IntSRem) ||
      instr->is(fir::BinaryInstrSubType::IntURem)) {
    return false;
  }
  return true;
}
}  // namespace

namespace {
// number of selects by kind for the values of type
void count_select_kinds(fir::TypeR ty, cost_model::IfConvertInput &in) {
  if (ty->is_float() || ty->is_vec()) {
    in.n_float_selects++;
  } else {
    in.n_int_selects++;
  }
}
}  // namespace

bool SimplifyCFG::conditional_to_cmove(CFG &cfg, Dominators &dom,
                                       CFG::Node &curr,
                                       const cost_model::Machine &machine) {
  auto terminator = curr.bb->get_terminator();
  if (curr.succ.size() == 2 &&
      terminator->is(fir::InstrType::CondBranchInstr) &&
      terminator->bbs[0].args.empty() && terminator->bbs[1].args.empty()) {
    ZoneScopedN("cond to cmove1");
    auto t1 = terminator->bbs[0].bb;
    auto t2 = terminator->bbs[1].bb;
    bool matched = false;
    TVec<fir::Instr> extra_instrs;
    u8 extra_bb = 0;
    // TODO: prob should ignore instrucitons that are part of both so get
    // executed either way? but technically that should already be taken care by
    // redundancy eliminiation or PRE
    if (t1->get_terminator()->is(fir::InstrType::ReturnInstr) &&
        t2->get_terminator()->is(fir::InstrType::ReturnInstr)) {
      // need a return value
      if (t2->get_terminator()->args.empty() ||
          t1->get_terminator()->args.size() !=
              t2->get_terminator()->args.size()) {
        return false;
      }
      if (t1->n_instrs() == 1 && t2->n_instrs() == 1) {
        matched = true;
      } else if (t1->n_instrs() == 1 && t2->n_instrs() <= 3) {
        matched = true;
        for (auto instr : t2->get_instrs()) {
          if (instr->is(fir::InstrType::ReturnInstr)) {
            continue;
          }
          if (!safe_to_speculate(instr)) {
            matched = false;
            break;
          }
          extra_instrs.push_back(instr);
        }
        extra_bb = 1;
      } else if (t2->n_instrs() == 1 && t1->n_instrs() <= 4) {
        matched = true;
        for (auto instr : t1->get_instrs()) {
          if (instr->is(fir::InstrType::ReturnInstr)) {
            continue;
          }
          if (!safe_to_speculate(instr)) {
            matched = false;
            break;
          }
          extra_instrs.push_back(instr);
        }
        extra_bb = 0;
      }
    }
    if (matched && !extra_instrs.empty()) {
      cost_model::IfConvertInput in;
      const auto extra = cost_model::arm_cost(extra_instrs, machine);
      (extra_bb == 0 ? in.arm0 : in.arm1) = extra;
      in.p0 = cost_model::edge_probability(cfg, dom, curr.bb, 0);
      for (const auto &v : t1->get_terminator()->args) {
        count_select_kinds(v.get_type(), in);
      }
      matched = cost_model::cost_if_convert(in, machine).prefer_select();
    }
    if (matched) {
      fir::Builder bb{terminator};
      const auto ret1 = t1->get_terminator();
      const auto ret2 = t2->get_terminator();
      ASSERT(ret1->args.size() == ret2->args.size());
      fir::ContextData::V2VMap subs;
      if (!extra_instrs.empty()) {
        TVec<fir::Instr> new_instr;
        new_instr.reserve(extra_instrs.size());
        for (auto i : extra_instrs) {
          auto r = bb.insert_copy(i);
          new_instr.push_back(r);
          fir::map_results(i, r, subs);
        }
        for (auto i : new_instr) {
          i.substitute(subs);
        }
      }
      TVec<fir::ValueR> selected;
      for (size_t k = 0; k < ret1->args.size(); k++) {
        auto v1 = ret1->args[k];
        auto v2 = ret2->args[k];
        if (extra_bb == 0 && subs.contains(v1)) {
          v1 = subs.at(v1);
        }
        if (extra_bb == 1 && subs.contains(v2)) {
          v2 = subs.at(v2);
        }
        selected.push_back(
            bb.build_select(v1.get_type(), terminator->args[0], v1, v2));
      }
      bb.build_return(selected);
      terminator.destroy();
      // TODO("okak");
      return true;
    }
  }
  if (curr.succ.size() == 2 && terminator->bbs[0].bb == terminator->bbs[1].bb) {
    ZoneScopedN("cond to cmove2");

    auto &args1 = terminator->bbs[0].args;
    auto &args2 = terminator->bbs[1].args;
    auto condition = terminator->get_arg(0);
    auto target = terminator->bbs[0].bb;

    // TODO: prob needs some heursitics if its worth it
    fir::Builder bb{curr.bb};
    bb.at_penultimate(curr.bb);
    TVec<fir::ValueR> new_inputs;
    for (size_t i = 0; i < args1.size(); i++) {
      new_inputs.push_back(
          bb.build_select(args1[i].get_type(), condition, args1[i], args2[i]));
    }
    auto new_branch = bb.build_branch(target);
    for (auto &input : new_inputs) {
      new_branch.add_bb_arg(0, input);
    }
    terminator.remove_from_parent();
    return true;
  }
  if (curr.succ.size() == 2 &&
      terminator->is(fir::InstrType::CondBranchInstr)) {
    return if_convert_arms(cfg, dom, curr, machine);
  }
  return false;
}

namespace {
// most instructions that get executed on both paths by an if conversion, a
// bound on code growth, the cost model decides below it
constexpr size_t IfConvMaxInstrs = 16;

// a shared arm stays for its other predecessors, so the copy is only worth it
// for very short ones
constexpr size_t IfConvMaxSharedArmInstrs = 2;

// the value flows into an argument of a block that dominates at, so it is
// carried around a loop containing at. looks through a few operations only
bool feeds_loop_carry(fir::ValueR start, fir::BasicBlock at, const CFG &cfg,
                      const Dominators &dom) {
  constexpr size_t MaxVisited = 24;
  const u32 at_id = cfg.get_bb_id(at);
  TVec<fir::ValueR> work{start};
  for (size_t i = 0; i < work.size() && i < MaxVisited; i++) {
    const auto *uses = work[i].get_uses();
    if (uses == nullptr) {
      continue;
    }
    for (const auto &use : *uses) {
      if (use.type == fir::UseType::BBArg) {
        const auto target = use.user->bbs[use.argId].bb;
        if (dom.dominates(cfg.get_bb_id(target), at_id)) {
          return true;
        }
        work.push_back(fir::ValueR{target->args[use.bbArgId]});
      } else if (use.type == fir::UseType::NormalArg &&
                 use.user->has_one_result()) {
        work.push_back(use.user.result());
      }
    }
  }
  return false;
}

// a block entered from the branch that jumps on to the join block after a few
// instructions that are fine to run unconditionally
bool is_speculatable_arm(fir::BasicBlock arm, fir::BasicBlock branch_bb,
                         u8 &n_instrs) {
  if (arm == branch_bb || arm->uses.empty() || arm->n_args() != 0 ||
      !arm->get_terminator()->is(fir::InstrType::BranchInstr) ||
      arm->get_terminator()->bbs[0].bb == arm) {
    return false;
  }
  n_instrs = 0;
  for (auto instr : arm->get_instrs()) {
    if (instr->is(fir::InstrType::BranchInstr)) {
      continue;
    }
    if (instr->is(fir::InstrType::AllocaInstr) || !safe_to_speculate(instr) ||
        ++n_instrs > IfConvMaxInstrs) {
      return false;
    }
  }
  return arm->uses.size() == 1 || n_instrs <= IfConvMaxSharedArmInstrs;
}
}  // namespace

// triangle and diamond: the arms are hoisted into the branching block and the
// values they pass to the join block are selected
namespace {
// no instruction with an effect behind instr in its block, so it can be done
// later
bool nothing_with_effect_behind(fir::Instr instr) {
  auto bb = instr->get_parent();
  const auto n = bb->instructions.size();
  for (size_t i = bb->get_instr_id(instr) + 1; i + 1 < n; i++) {
    if (bb->instructions[i]->has_pot_sideeffects()) {
      return false;
    }
  }
  return true;
}
}  // namespace

namespace {
// a plain load can be hoisted too when both arms do it before any write
bool hoistable_common(fir::Instr i) {
  if (i->n_results() != 1 || !i->bbs.empty() ||
      i->is(fir::InstrType::AllocaInstr)) {
    return false;
  }
  if (i->is(fir::InstrType::LoadInstr)) {
    return !i->Volatile && !i->Atomic;
  }
  return safe_to_speculate(i);
}

// number of leading instructions of the arm that run before anything that
// writes memory or has an effect, only those can move in front of the branch
size_t hoist_window(fir::BasicBlock arm) {
  constexpr size_t MaxWindow = 64;
  const size_t n = arm->instructions.size() - 1;
  size_t i = 0;
  while (i < n && i < MaxWindow &&
         !arm->instructions[i]->has_pot_sideeffects() &&
         !arm->instructions[i]->pot_modifies_mem()) {
    i++;
  }
  return i;
}

bool same_computation(fir::Instr i0, fir::Instr i1) {
  if (i0->instr_type != i1->instr_type || i0->subtype != i1->subtype ||
      i0->n_results() != 1 || i1->n_results() != 1 ||
      i0->result_type() != i1->result_type() ||
      i0->args.size() != i1->args.size() || !i1->bbs.empty() ||
      i0->extra_type != i1->extra_type || i0->Volatile != i1->Volatile ||
      i0->Atomic != i1->Atomic || i0->Ordering != i1->Ordering) {
    return false;
  }
  for (size_t a = 0; a < i0->args.size(); a++) {
    if (i0->args[a] != i1->args[a]) {
      return false;
    }
  }
  return true;
}
}  // namespace

bool SimplifyCFG::hoist_common_front(CFG::Node &curr) {
  ZoneScopedN("hoist common front");
  auto term = curr.bb->get_terminator();
  if (!term->is(fir::InstrType::CondBranchInstr) || term->bbs.size() != 2) {
    return false;
  }
  auto s0 = term->bbs[0].bb;
  auto s1 = term->bbs[1].bb;
  if (s0 == s1 || s0 == curr.bb || s1 == curr.bb ||
      s0->get_uses().size() != 1 || s1->get_uses().size() != 1 ||
      s0->instructions.size() < 2 || s1->instructions.size() < 2) {
    return false;
  }
  auto *func = curr.bb->get_parent().func;
  bool changed = false;
  bool progress = true;
  while (progress) {
    progress = false;
    const size_t w0 = hoist_window(s0);
    const size_t w1 = hoist_window(s1);
    for (size_t k0 = 0; k0 < w0 && !progress; k0++) {
      auto i0 = s0->instructions[k0];
      if (!hoistable_common(i0)) {
        continue;
      }
      for (size_t k1 = 0; k1 < w1; k1++) {
        auto i1 = s1->instructions[k1];
        if (!same_computation(i0, i1)) {
          continue;
        }
        fir::Builder b{curr.bb};
        b.at_penultimate(curr.bb);
        auto moved = b.insert_copy(i0);
        moved->intersect_poison_flags(*i1.operator->());
        if (i0->is(fir::InstrType::LoadInstr)) {
          // the load stands for both accesses, keep what holds for both
          const auto *m0 = func->get_access_meta(i0);
          const auto *m1 = func->get_access_meta(i1);
          if (m0 == nullptr || m1 == nullptr || !(*m0 == *m1)) {
            func->erase_access_meta(moved);
          }
        }
        i0.result().replace_all_uses(moved.result());
        i1.result().replace_all_uses(moved.result());
        i0.destroy();
        i1.destroy();
        utils::StatCollector::get().addi(1, "HoistedCommonFront");
        changed = true;
        progress = true;
        break;
      }
    }
  }
  return changed;
}

bool SimplifyCFG::sink_into_join(fir::Function &func, CFG &cfg, Dominators &dom,
                                 CFG::Node &curr, bool is_entry) {
  ZoneScopedN("sink into join");
  auto join = curr.bb;
  if (is_entry || join->n_args() == 0 || join->get_uses().size() != 2) {
    return false;
  }
  const auto use0 = join->get_uses()[0];
  const auto use1 = join->get_uses()[1];
  if (use0.type != fir::UseType::BB || use1.type != fir::UseType::BB) {
    return false;
  }
  auto term0 = use0.user;
  auto term1 = use1.user;
  if (term0 == term1 || !term0->is(fir::InstrType::BranchInstr) ||
      !term1->is(fir::InstrType::BranchInstr)) {
    return false;
  }
  const auto pred0 = term0->get_parent();
  const auto pred1 = term1->get_parent();
  if (pred0 == join || pred1 == join ||
      dom.dominates(cfg.get_bb_id(join), cfg.get_bb_id(pred0)) ||
      dom.dominates(cfg.get_bb_id(join), cfg.get_bb_id(pred1))) {
    return false;
  }
  auto *ctx = func.ctx;
  bool changed = false;
  for (u32 round = 0; round < 8; round++) {
    bool round_changed = false;
    for (u32 ki = join->n_args(); ki > 0 && !round_changed; ki--) {
      const u32 k = ki - 1;
      auto old_arg = join->args[k];
      if (old_arg->get_n_uses() == 0) {
        continue;
      }
      const auto v0 = term0->bbs[use0.argId].args[k];
      const auto v1 = term1->bbs[use1.argId].args[k];
      if (!v0.is_instr() || !v1.is_instr()) {
        continue;
      }
      auto i0 = v0.as_instr();
      auto i1 = v1.as_instr();
      if (i0 == i1 || i0->get_parent() != pred0 || i1->get_parent() != pred1 ||
          !(i0->is(fir::InstrType::BinaryInstr) ||
            i0->is(fir::InstrType::ITrunc) || i0->is(fir::InstrType::SExt) ||
            i0->is(fir::InstrType::ZExt)) ||
          i0->instr_type != i1->instr_type || i0->subtype != i1->subtype ||
          !i0->result_type()->is_int() ||
          i0->result_type() != i1->result_type() || i0->get_n_uses() != 1 ||
          i1->get_n_uses() != 1 || !nothing_with_effect_behind(i0) ||
          !nothing_with_effect_behind(i1)) {
        continue;
      }
      std::optional<u32> diff;
      std::array<fir::ValueR, 2> other{};
      bool matched = false;
      for (u32 swap = 0; swap < (i0->is_commutative() ? 2U : 1U) && !matched;
           swap++) {
        std::optional<u32> d;
        bool ok = true;
        for (u32 p = 0; p < i0->args.size() && ok; p++) {
          const auto a = i0->args[p];
          const auto b = i1->args[swap != 0 ? 1 - p : p];
          if (a == b) {
            continue;
          }
          if (d || a.get_type() != b.get_type() ||
              (i0->is(fir::InstrType::BinaryInstr) && a.is_constant() &&
               b.is_constant() && wants_constant_operand(i0, p))) {
            ok = false;
          }
          d = p;
          other[p] = b;
        }
        if (ok) {
          matched = true;
          diff = d;
        }
      }
      if (!matched) {
        continue;
      }
      fir::ValueR ops[2] = {i0->args[0],
                            i0->args.size() > 1 ? i0->args[1] : i0->args[0]};
      if (diff) {
        auto new_arg = ctx->storage.insert_bb_arg(
            fir::BBArgumentData{join, ops[*diff].get_type()});
        join.add_arg(new_arg);
        term0.add_bb_arg(use0.argId, ops[*diff]);
        term1.add_bb_arg(use1.argId, other[*diff]);
        ops[*diff] = fir::ValueR{new_arg};
      }
      fir::Builder b{join};
      b.at_start(join);
      fir::ValueR res;
      if (i0->is(fir::InstrType::BinaryInstr)) {
        res = b.build_binary_op(
            ops[0], ops[1], static_cast<fir::BinaryInstrSubType>(i0->subtype));
      } else if (i0->is(fir::InstrType::ITrunc)) {
        res = b.build_itrunc(ops[0], i0->result_type());
      } else if (i0->is(fir::InstrType::SExt)) {
        res = b.build_sext(ops[0], i0->result_type());
      } else {
        res = b.build_zext(ops[0], i0->result_type());
      }
      auto sunk = res.as_instr();
      static_cast<fir::InstrAttribs &>(*sunk.operator->()) = *i0.operator->();
      sunk->intersect_poison_flags(*i1.operator->());
      old_arg->replace_all_uses(res);
      for (auto use : join->get_uses()) {
        use.user.remove_bb_arg(use.argId, k);
      }
      join->args.erase(join->args.begin() + k);
      ASSERT(i0->get_n_uses() == 0 && i1->get_n_uses() == 0);
      i0.destroy();
      i1.destroy();
      utils::StatCollector::get().addi(1, "SunkIntoJoin");
      round_changed = true;
    }
    if (!round_changed) {
      break;
    }
    changed = true;
  }
  return changed;
}

bool SimplifyCFG::sink_stores_into_join(fir::Function &func, CFG &cfg,
                                        Dominators &dom, CFG::Node &curr,
                                        bool is_entry) {
  ZoneScopedN("sink stores into join");
  auto join = curr.bb;
  if (is_entry || join->get_uses().size() != 2) {
    return false;
  }
  const auto use0 = join->get_uses()[0];
  const auto use1 = join->get_uses()[1];
  if (use0.type != fir::UseType::BB || use1.type != fir::UseType::BB) {
    return false;
  }
  auto term0 = use0.user;
  auto term1 = use1.user;
  if (term0 == term1 || !term0->is(fir::InstrType::BranchInstr) ||
      !term1->is(fir::InstrType::BranchInstr)) {
    return false;
  }
  const auto pred0 = term0->get_parent();
  const auto pred1 = term1->get_parent();
  if (pred0 == join || pred1 == join ||
      dom.dominates(cfg.get_bb_id(join), cfg.get_bb_id(pred0)) ||
      dom.dominates(cfg.get_bb_id(join), cfg.get_bb_id(pred1))) {
    return false;
  }
  const auto last_store = [](fir::BasicBlock bb) -> std::optional<fir::Instr> {
    for (size_t i = bb->instructions.size() - 1; i > 0; i--) {
      auto instr = bb->instructions[i - 1];
      if (instr->is(fir::InstrType::StoreInstr)) {
        return instr;
      }
      if (instr->has_pot_sideeffects() ||
          instr->is(fir::InstrType::LoadInstr)) {
        return std::nullopt;
      }
    }
    return std::nullopt;
  };
  const auto s0 = last_store(pred0);
  const auto s1 = last_store(pred1);
  if (!s0 || !s1) {
    return false;
  }
  auto i0 = *s0;
  auto i1 = *s1;
  if (i0->Atomic || i1->Atomic || i0->Volatile || i1->Volatile ||
      i0->args[0] != i1->args[0] ||
      i0->args[1].get_type() != i1->args[1].get_type()) {
    return false;
  }
  const auto *m0 = func.get_access_meta(i0);
  const auto *m1 = func.get_access_meta(i1);
  const bool same_meta = (m0 == nullptr && m1 == nullptr) ||
                         (m0 != nullptr && m1 != nullptr && *m0 == *m1);
  auto value = i0->args[1];
  if (i0->args[1] != i1->args[1]) {
    auto new_arg = func.ctx->storage.insert_bb_arg(
        fir::BBArgumentData{join, i0->args[1].get_type()});
    join.add_arg(new_arg);
    term0.add_bb_arg(use0.argId, i0->args[1]);
    term1.add_bb_arg(use1.argId, i1->args[1]);
    value = fir::ValueR{new_arg};
  }
  fir::Builder b{join};
  b.at_start(join);
  b.move_instr(i0);
  i0.replace_arg(1, value);
  if (!same_meta) {
    func.erase_access_meta(i0);
  }
  i1.destroy();
  utils::StatCollector::get().addi(1, "SunkStoreIntoJoin");
  return true;
}

bool SimplifyCFG::if_convert_arms(CFG &cfg, Dominators &dom, CFG::Node &curr,
                                  const cost_model::Machine &machine) {
  ZoneScopedN("cond to cmove3");
  auto terminator = curr.bb->get_terminator();
  auto &edge0 = terminator->bbs[0];
  auto &edge1 = terminator->bbs[1];
  const auto t0 = edge0.bb;
  const auto t1 = edge1.bb;
  u8 n0 = 0;
  u8 n1 = 0;
  const bool arm0 = edge0.args.empty() && is_speculatable_arm(t0, curr.bb, n0);
  const bool arm1 = edge1.args.empty() && is_speculatable_arm(t1, curr.bb, n1);

  bool use_arm0 = false;
  bool use_arm1 = false;
  auto join = t1;
  if (arm0 && arm1 &&
      t0->get_terminator()->bbs[0].bb == t1->get_terminator()->bbs[0].bb) {
    join = t0->get_terminator()->bbs[0].bb;
    use_arm0 = use_arm1 = true;
  } else if (arm0 && t0->get_terminator()->bbs[0].bb == t1) {
    use_arm0 = true;
  } else if (arm1 && t1->get_terminator()->bbs[0].bb == t0) {
    join = t0;
    use_arm1 = true;
  } else {
    return false;
  }
  if (join == curr.bb || n0 + n1 > IfConvMaxInstrs) {
    return false;
  }
  // the values the join block gets from each side
  auto incoming = [&](bool is_arm, fir::BasicBlock arm,
                      const auto &edge) -> std::span<const fir::ValueR> {
    if (is_arm) {
      return arm->get_terminator()->bbs[0].args;
    }
    return edge.args;
  };
  const size_t n_args = join->n_args();
  if (n_args == 0 || incoming(use_arm0, t0, edge0).size() != n_args ||
      incoming(use_arm1, t1, edge1).size() != n_args) {
    return false;
  }

  {
    cost_model::IfConvertInput in;
    TVec<fir::Instr> body0;
    TVec<fir::Instr> body1;
    const auto collect = [](fir::BasicBlock arm, TVec<fir::Instr> &out) {
      for (auto instr : arm->get_instrs()) {
        if (!instr->is(fir::InstrType::BranchInstr)) {
          out.push_back(instr);
        }
      }
    };
    if (use_arm0) {
      collect(t0, body0);
    }
    if (use_arm1) {
      collect(t1, body1);
    }
    in.arm0 = cost_model::arm_cost(body0, machine);
    in.arm1 = cost_model::arm_cost(body1, machine);
    in.p0 = cost_model::edge_probability(cfg, dom, curr.bb, 0);
    for (size_t k = 0; k < n_args; k++) {
      count_select_kinds(join->args[k]->get_type(), in);
      in.carried = in.carried || feeds_loop_carry(fir::ValueR{join->args[k]},
                                                  curr.bb, cfg, dom);
    }
    if (!cost_model::cost_if_convert(in, machine).prefer_select()) {
      return false;
    }
  }

  fir::Builder bb{terminator};
  fir::ContextData::V2VMap subs;
  TVec<fir::Instr> copies;
  TVec<fir::BasicBlock> arms;
  if (use_arm0) {
    arms.push_back(t0);
  }
  if (use_arm1) {
    arms.push_back(t1);
  }
  for (auto arm : arms) {
    for (auto instr : arm->get_instrs()) {
      if (instr->is(fir::InstrType::BranchInstr)) {
        continue;
      }
      auto copy = bb.insert_copy(instr);
      copies.push_back(copy);
      fir::map_results(instr, copy, subs);
    }
  }
  for (auto copy : copies) {
    copy.substitute(subs);
  }
  auto mapped = [&](fir::ValueR v) {
    return subs.contains(v) ? subs.at(v) : v;
  };
  const auto condition = terminator->get_arg(0);
  TVec<fir::ValueR> selected;
  for (size_t k = 0; k < n_args; k++) {
    auto v0 = mapped(incoming(use_arm0, t0, edge0)[k]);
    auto v1 = mapped(incoming(use_arm1, t1, edge1)[k]);
    selected.push_back(bb.build_select(v0.get_type(), condition, v0, v1));
  }
  auto branch = bb.build_branch(join);
  for (auto v : selected) {
    branch.add_bb_arg(0, v);
  }
  terminator.destroy();
  return true;
}

namespace {
// limits of the switch to lookup table conversion
constexpr size_t LutMinCases = 4;
constexpr size_t LutMaxOutliers = 4;

// bytes of one table entry, 0 if the type cannot be tabled
bool lut_constant_ok(fir::ConstantValueR c) {
  return c->is_int() || c->is_float() || c->is_null() || c->is_global() ||
         c->is_func() || c->is_poison();
}

struct LutArg {
  // false if the argument is the same on every table edge
  bool table = false;
  fir::ValueR common;
  fir::TypeR type;
  u32 entry_size = 0;
};
}  // namespace

SimplifyCFG::Res SimplifyCFG::select_to_lookup_table(fir::Function &func,
                                                     CFG::Node &curr,
                                                     bool bmi2) {
  auto term = curr.bb->get_terminator();
  auto sw = SwitchCases::parse(term);
  if (!sw || sw->cases.size() < LutMinCases) {
    return SimplifyCFG::Res::NoChange;
  }
  const auto value = sw->value();

  // the block that most cases go to is the one the table feeds
  u32 target_count = 0;
  const fir::BasicBlock target = sw->dominant_target(target_count);
  if (target_count < LutMinCases || target == curr.bb || target->args.empty()) {
    return SimplifyCFG::Res::NoChange;
  }
  if (sw->cases.size() - target_count > LutMaxOutliers) {
    return SimplifyCFG::Res::NoChange;
  }
  const auto tabled = sw->of_target(target);
  TVec<i128> values;
  TVec<u32> edges;
  for (const auto &c : tabled) {
    values.push_back(c.value);
    edges.push_back(c.edge);
  }
  SlotLimits limits;
  limits.bmi2 = bmi2;
  auto map =
      plan_slots(values, sw->value_bits, limits, !sw->default_unreachable());
  if (!map) {
    return SimplifyCFG::Res::NoChange;
  }
  const i128 n_slots = map->n_slots;

  const size_t n_args = target->args.size();
  TVec<LutArg> plan(n_args);
  bool any_table = false;
  for (size_t k = 0; k < n_args; k++) {
    auto &a = plan[k];
    const auto first = term->bbs[edges[0]].args[k];
    a.common = first;
    a.type = first.get_type();
    bool same = true;
    for (auto e : edges) {
      const auto v = term->bbs[e].args[k];
      same &= v == first;
    }
    if (same) {
      continue;
    }
    a.entry_size = a.type->get_size();
    if (a.entry_size == 0) {
      return SimplifyCFG::Res::NoChange;
    }
    for (auto e : edges) {
      const auto v = term->bbs[e].args[k];
      if (!v.is_constant() || !lut_constant_ok(v.as_constant()) ||
          v.get_type() != a.type) {
        return SimplifyCFG::Res::NoChange;
      }
    }
    a.table = true;
    any_table = true;
  }
  if (!any_table) {
    return SimplifyCFG::Res::NoChange;
  }

  auto *ctx = func.ctx;
  auto make_global = [&](size_t bytes, u32 align) {
    return make_slot_global(func, bytes, align);
  };
  // one global per table argument, slots no case hits stay zero
  TVec<fir::Global> globals(n_args);
  for (size_t k = 0; k < n_args; k++) {
    const auto &a = plan[k];
    if (!a.table) {
      continue;
    }
    auto global =
        make_global(static_cast<size_t>(n_slots) * a.entry_size, a.entry_size);
    for (const auto &i : tabled) {
      auto *out = global->init_value + (map->slot(i.value) * a.entry_size);
      const auto c = term->bbs[i.edge].args[k].as_constant();
      if (c->is_int() && a.type->get_bitwidth() == 1) {
        *out = static_cast<u8>(c->as_int() & 1);
      } else {
        fir::convert_constant_init(out, c, global);
      }
    }
    globals[k] = global;
  }
  const bool miss_possible = !sw->default_unreachable();
  fir::Global keys;
  if (map->needs_keys() && miss_possible) {
    keys = make_global(static_cast<size_t>(n_slots) * map->key_size(),
                       map->key_size());
    map->fill_keys(values, keys->init_value);
  }

  // the edges are rebuilt from copies, the old terminator goes away first
  using OutlierCase = std::pair<fir::ConstantValueR, fir::BBRefWithArgs>;
  TVec<OutlierCase> outliers;
  for (const auto &c : sw->cases) {
    if (term->bbs[c.edge].bb != target) {
      outliers.emplace_back(term->args[c.edge].as_constant(),
                            term->bbs[c.edge]);
    }
  }
  const fir::BBRefWithArgs default_edge = term->bbs.back();
  term.destroy();

  fir::Builder b{curr.bb};
  b.at_end(curr.bb);
  fir::BasicBlock range_bb = curr.bb;
  if (!outliers.empty()) {
    range_bb = b.append_bb();
    TVec<std::pair<fir::ConstantValueR, fir::BasicBlock>> cases;
    for (auto &[c, edge] : outliers) {
      cases.emplace_back(c, edge.bb);
    }
    auto out_sw = b.build_switch(value, cases, range_bb);
    for (size_t i = 0; i < outliers.size(); i++) {
      for (auto arg : outliers[i].second.args) {
        out_sw.add_bb_arg(static_cast<u16>(i), arg);
      }
    }
  }
  const auto [load_bb, slot] =
      map->emit(ctx, b, value, range_bb, default_edge, miss_possible, keys);

  b.at_end(load_bb);
  auto br = b.build_branch(target);
  b.at_penultimate(load_bb);
  for (size_t k = 0; k < n_args; k++) {
    const auto &a = plan[k];
    if (!a.table) {
      br.add_bb_arg(0, a.common);
      continue;
    }
    fir::ValueR off = slot;
    if (a.entry_size > 1) {
      off = b.build_int_mul(
          slot, fir::ValueR{ctx->get_constant_int(a.entry_size, 64)});
    }
    auto addr =
        b.build_ptr_add(fir::ValueR{ctx->get_constant_value(globals[k])}, off);
    if (a.type->is_int() && a.type->get_bitwidth() == 1) {
      auto byte = b.build_load(ctx->get_int_type(8), addr, false, false);
      br.add_bb_arg(0, b.build_itrunc(byte, a.type));
    } else {
      br.add_bb_arg(0, b.build_load(a.type, addr, false, false));
    }
  }
  return SimplifyCFG::Res::NeedUpdate;
}

SimplifyCFG::Res SimplifyCFG::eliminate_infinite_loop(CFG &cfg, Dominators &dom,
                                                      CFG::Node &curr,
                                                      size_t bb_id,
                                                      fir::Function &func) {
  if (!func.attribs.must_progress) {
    return Res::NoChange;
  }
  auto terminator = curr.bb->get_terminator();
  // TODO: implement more complex infinite loop detection
  if (terminator->is(fir::InstrType::BranchInstr) &&
      terminator->bbs[0].bb == curr.bb) {
    ZoneScopedN("elim infinite loop");
    fir::Builder bb{curr.bb};
    bb.at_penultimate(curr.bb);
    bb.build_unreach();
    terminator.destroy();

    cfg.update_delete_term(bb_id);
    dom.update(cfg);
    return Res::Changed;
  }
  return Res::NoChange;
}

namespace {
bool can_merge(const fir::BasicBlock bb1, u32 next_id, bool &sec_neg,
               bool &can_rename, bool &needs_rename, const CFG &cfg) {
  fir::BasicBlock bb2 = bb1->get_terminator()->bbs[next_id].bb;
  auto &exp_other = bb1->get_terminator()->bbs[1 - next_id];
  auto t2 = bb2->get_terminator();
  needs_rename = false;
  // TODO: either we are the only one calling the bb then we can do
  // sbustitution or they are
  //  only used within the same bb then we can just substitue our new
  //  instructions
  can_rename = cfg.bbrs[cfg.get_bb_id(bb2)].pred.size() == 1;
  if (bb2 == bb1) {
    return false;
  }
  if (!t2->is(fir::InstrType::CondBranchInstr)) {
    return false;
  }
  if (t2->bbs[0].bb == exp_other.bb) {
    for (size_t bb_arg_id = 0; bb_arg_id < t2->bbs[0].args.size();
         bb_arg_id++) {
      if (t2->bbs[0].args[bb_arg_id] != exp_other.args[bb_arg_id]) {
        return false;
      }
    }
    sec_neg = next_id != 1;
  } else if (t2->bbs[1].bb == exp_other.bb) {
    for (size_t bb_arg_id = 0; bb_arg_id < t2->bbs[1].args.size();
         bb_arg_id++) {
      if (t2->bbs[1].args[bb_arg_id] != exp_other.args[bb_arg_id]) {
        return false;
      }
    }
    sec_neg = next_id != 0;
  } else {
    return false;
  }
  if (bb2->instructions.size() > 5) {
    return false;
  }
  for (auto i : bb2->args) {
    for (auto u : i->get_uses()) {
      if (u.user->parent != bb2) {
        if (!can_rename) {
          return false;
        }
        needs_rename = true;
      }
    }
  }
  for (auto i : bb2->instructions) {
    for (auto u : i->get_uses()) {
      if (u.user->parent != bb2) {
        if (!can_rename) {
          return false;
        }
        needs_rename = true;
      }
    }
    if (i->has_pot_sideeffects() || i->pot_modifies_mem() ||
        i->pot_reads_mem()) {
      return false;
    }
  }
  return true;
}
}  // namespace

bool SimplifyCFG::merge_term_cond(CFG &cfg, CFG::Node &curr) {
  auto terminator = curr.bb->get_terminator();
  if (!terminator->is(fir::InstrType::CondBranchInstr)) {
    return false;
  }
  u32 merge_num = 0;
  bool sec_negated = false;
  // rename meaning that it only has this incoming edge
  //  and some of the values in the 2nd block are used afterwards
  //  then we can ofcourse just replace them with our newly copied versions in
  //  bb1
  bool can_rename = false;
  bool needs_rename = false;

  fir::BasicBlock merge_target{fir::BasicBlock::invalid()};
  // TODO: would need to check if they are used after
  ZoneScopedN("merge term cond");
  if (can_merge(curr.bb, 0, sec_negated, can_rename, needs_rename, cfg)) {
    merge_target = terminator->bbs[0].bb;
    merge_num = 0;
  } else if (can_merge(curr.bb, 1, sec_negated, can_rename, needs_rename,
                       cfg)) {
    merge_target = terminator->bbs[1].bb;
    merge_num = 1;
  } else {
    return false;
  }

  if (!merge_target->args.empty() && !can_rename) {
    return false;
  }

  // fmt::println("{:cd}", curr.bb);
  // fmt::println("{:cd}", merge_target);
  auto term2 = merge_target->get_terminator();
  fir::Builder buh{terminator};
  TMap<fir::ValueR, fir::ValueR> subs;
  // gotta substitute bbargs if there are any
  if (!merge_target->args.empty()) {
    ASSERT(can_rename);

    for (size_t arg_id = 0; arg_id < merge_target->args.size(); arg_id++) {
      subs.insert({fir::ValueR{merge_target->args[arg_id]},
                   fir::ValueR{terminator->bbs[merge_num].args[arg_id]}});
    }
    // fmt::println("{:cd}", terminator->get_parent());
    // fmt::println("{:cd}", term2->get_parent());
    // fmt::println("{} {}", can_rename, needs_rename);
    // TODO("fail fixme");
  }
  for (size_t merge_i = 0; merge_i < merge_target->instructions.size() - 1;
       merge_i++) {
    auto n_instr = buh.insert_copy(merge_target->instructions[merge_i]);
    fir::map_results(merge_target->instructions[merge_i], n_instr, subs);
    n_instr.substitute(subs);
  }
  auto &out_target =
      sec_negated ? term2->bbs[1 - merge_num] : term2->bbs[merge_num];
  terminator.replace_bb(merge_num, out_target.bb, false, false);
  for (auto new_arg : out_target.args) {
    if (subs.contains(new_arg)) {
      terminator.add_bb_arg(merge_num, subs.at(new_arg));
    } else {
      terminator.add_bb_arg(merge_num, new_arg);
    }
  }
  auto new_cond = term2->args[0];
  if (subs.contains(term2->args[0])) {
    new_cond = subs.at(term2->args[0]);
  }
  if (merge_num == 1) {
    if (sec_negated) {
      new_cond = buh.build_unary_op(new_cond, fir::UnaryInstrSubType::Not);
    }
    auto new_res_cond = buh.build_binary_op(terminator->args[0], new_cond,
                                            fir::BinaryInstrSubType::Or);
    terminator.replace_arg(0, new_res_cond);
  } else if (merge_num == 0) {
    auto c1 = terminator->args[0];
    auto c2 = new_cond;
    if (sec_negated) {
      c2 = buh.build_unary_op(c2, fir::UnaryInstrSubType::Not);
    }
    auto new_res_cond =
        buh.build_binary_op(c1, c2, fir::BinaryInstrSubType::And);
    terminator.replace_arg(0, new_res_cond);
  }

  if (needs_rename) {
    TVec<fir::Use> to_repl_uses;
    for (auto arg : merge_target->args) {
      to_repl_uses.clear();
      for (auto use : arg->get_uses()) {
        if (use.user->get_parent() != merge_target) {
          to_repl_uses.push_back(use);
        }
      }
      if (!to_repl_uses.empty()) {
        auto sub = subs.at(fir::ValueR{arg});
        for (auto use : to_repl_uses) {
          use.replace_use(sub);
        }
      }
    }
    for (auto instr : merge_target->instructions) {
      // a use knows the result it reads from its operand
      to_repl_uses.clear();
      for (auto use : instr->get_uses()) {
        if (use.user->get_parent() != merge_target) {
          to_repl_uses.push_back(use);
        }
      }
      for (auto use : to_repl_uses) {
        use.replace_use(subs.at(use.get_value()));
      }
    }
  }
  return true;
}

bool SimplifyCFG::backpull_term_cond(CFG &cfg, CFG::Node &curr,
                                     Dominators &dom) {
  (void)dom;
  (void)cfg;
  // auto curr_id = cfg.get_bb_id(curr.bb);
  auto term1 = curr.bb->get_terminator();
  if (!term1->is(fir::InstrType::CondBranchInstr)) {
    return false;
  }
  for (u16 ti = 0; ti < 2; ti++) {
    auto target = term1->bbs[ti].bb;
    if (target->n_instrs() != 1 || target == curr.bb) {
      continue;
    }
    auto term2 = target->get_terminator();
    if (!term2->is(fir::InstrType::CondBranchInstr)) {
      continue;
    }
    if (term2->bbs[ti].bb == target) {
      continue;
    }
    if (term1->args[0] != term2->args[0]) {
      continue;
    }
    // so cant do the backwarding iff the arguments of the target block are
    // used after the target block. Since then it would be uninitialized
    //
    // It only matters tho if we actually can reach this code from the branch
    // we will pull backwards
    if (!target->args.empty()) {
      bool any_args_used_later = false;
      auto next_bb = cfg.get_bb_id(term2->bbs[ti].bb);
      utils::BitSet reachable_bbs(cfg.bbrs.size(), false);
      reachable_bbs[next_bb].set(true);
      TVec<u32> worklist;
      worklist.push_back(next_bb);
      while (!worklist.empty()) {
        u32 c = worklist.back();
        worklist.pop_back();
        reachable_bbs[c].set(true);
        for (auto n : cfg.bbrs[c].succ) {
          if (!reachable_bbs[n]) {
            worklist.push_back(n);
          }
        }
      }

      for (auto arg : target->args) {
        for (auto usi : arg->get_uses()) {
          auto user_bb = usi.user->get_parent();
          if (user_bb != target && reachable_bbs[cfg.get_bb_id(user_bb)]) {
            any_args_used_later = true;
            break;
          }
        }
      }
      if (any_args_used_later) {
        continue;
      }
    }
    // replace_bb drops the old args, so the substitution has to be built first
    TVec<fir::ValueR> new_args;
    for (auto arg : term2->bbs[ti].args) {
      if (arg.is_bb_arg() && arg.as_bb_arg()->_parent == target) {
        new_args.push_back(
            term1->bbs[ti].args[target->get_arg_id(arg.as_bb_arg())]);
      } else {
        new_args.push_back(arg);
      }
    }
    term1.replace_bb(ti, term2->bbs[ti].bb, false, false);
    for (auto arg : new_args) {
      term1.add_bb_arg(ti, arg);
    }
    return true;
  }

  return false;
}

bool SimplifyCFG::thread_const_cond_edges(CFG &cfg, CFG::Node &curr) {
  auto term1 = curr.bb->get_terminator();
  if (!term1->is(fir::InstrType::BranchInstr) &&
      !term1->is(fir::InstrType::CondBranchInstr)) {
    return false;
  }
  for (u16 ti = 0; ti < term1->bbs.size(); ti++) {
    auto target = term1->bbs[ti].bb;
    if (target->n_instrs() != 1 || target == curr.bb) {
      continue;
    }
    auto term2 = target->get_terminator();
    if (!term2->is(fir::InstrType::CondBranchInstr) ||
        !term2->args[0].is_bb_arg()) {
      continue;
    }
    auto cond_arg = term2->args[0].as_bb_arg();
    if (cond_arg->_parent != target) {
      continue;
    }
    auto edge_cond = term1->bbs[ti].args[target->get_arg_id(cond_arg)];
    if (!edge_cond.is_constant() || !edge_cond.as_constant()->is_int()) {
      continue;
    }
    const u16 to = edge_cond.as_constant()->as_int() != 0 ? 0 : 1;
    auto next = term2->bbs[to].bb;
    if (next == target) {
      continue;
    }
    // the arguments of the target are gone on this path, so nothing that can
    // be reached from the new target may use them
    bool args_used_later = false;
    if (!target->args.empty()) {
      utils::BitSet reachable_bbs(cfg.bbrs.size(), false);
      TVec<u32> worklist;
      // passing through the target defines its arguments again
      reachable_bbs[cfg.get_bb_id(target)].set(true);
      worklist.push_back(cfg.get_bb_id(next));
      reachable_bbs[worklist.back()].set(true);
      while (!worklist.empty()) {
        u32 c = worklist.back();
        worklist.pop_back();
        for (auto n : cfg.bbrs[c].succ) {
          if (!reachable_bbs[n]) {
            reachable_bbs[n].set(true);
            worklist.push_back(n);
          }
        }
      }
      for (auto arg : target->args) {
        for (auto use : arg->get_uses()) {
          auto user_bb = use.user->get_parent();
          if (user_bb != target && reachable_bbs[cfg.get_bb_id(user_bb)]) {
            args_used_later = true;
          }
        }
      }
    }
    if (args_used_later) {
      continue;
    }
    TVec<fir::ValueR> new_args;
    for (auto arg : term2->bbs[to].args) {
      if (arg.is_bb_arg() && arg.as_bb_arg()->_parent == target) {
        new_args.push_back(
            term1->bbs[ti].args[target->get_arg_id(arg.as_bb_arg())]);
      } else {
        new_args.push_back(arg);
      }
    }
    term1.replace_bb(ti, next, false, false);
    for (auto arg : new_args) {
      term1.add_bb_arg(ti, arg);
    }
    return true;
  }
  return false;
}

bool SimplifyCFG::widen_const_bb_args(fir::Function &func, CFG::Node &curr,
                                      bool is_entry) {
  if (curr.bb->n_args() == 0 || is_entry) {
    return false;
  }
  bool modified = false;
  TVec<fir::Use> uses{curr.bb->uses.begin(), curr.bb->uses.end()};
  for (u32 i = 0; i < curr.bb->n_args(); i++) {
    auto arg = curr.bb->args[i];
    if (arg->get_n_uses() != 1 || !arg->get_type()->is_int()) {
      continue;
    }
    auto ext = arg->uses[0].user;
    if (arg->uses[0].type != fir::UseType::NormalArg ||
        !(ext->is(fir::InstrType::ZExt) || ext->is(fir::InstrType::SExt))) {
      continue;
    }
    bool all_const = !uses.empty();
    for (auto use : uses) {
      const auto v = use.user->bbs[use.argId].args[i];
      all_const = all_const && v.is_constant() && v.as_constant()->is_int();
    }
    if (!all_const) {
      continue;
    }
    auto new_ty = ext->result_type();
    const bool is_zext = ext->is(fir::InstrType::ZExt);
    auto *ctx = func.ctx;
    for (auto use : uses) {
      const auto &a =
          use.user->bbs[use.argId].args[i].as_constant()->as_apint();
      const auto wide = is_zext ? a.zext(new_ty->get_bitwidth())
                                : a.sext(new_ty->get_bitwidth());
      use.user.replace_bb_arg(use.argId, i,
                              fir::ValueR{ctx->get_constant_int(wide)});
    }
    arg->_type = new_ty;
    ext->replace_all_uses(fir::ValueR{arg});
    ext.destroy();
    utils::StatCollector::get().addi(1, "WidenedConstBBArg");
    modified = true;
  }
  return modified;
}

SimplifyCFG::Res SimplifyCFG::simplify_bb_args(fir::Context &ctx, CFG &cfg,
                                               Dominators &dom,
                                               fir::Function &func,
                                               size_t bb_id, LiveBBArgs &live) {
  (void)dom;
  auto &curr = cfg.bbrs[bb_id];
  bool is_entry = bb_id == cfg.entry;
  // removing dead args keeps the liveness valid, anything else may not
  if (remove_dead_bb_arg(curr, func, is_entry, live)) {
    if constexpr (debug_print) {
      fmt::println("2");
    }
    return Res::Changed;
  }
  if (remove_dup_bb_args(curr, is_entry)) {
    if constexpr (debug_print) {
      fmt::println("3");
    }
    live.valid = false;
    return Res::Changed;
  }
  if (remove_constant_bb_args(curr, is_entry)) {
    if constexpr (debug_print) {
      fmt::println("4");
    }
    live.valid = false;
    return Res::Changed;
  }
  if (widen_const_bb_args(func, curr, is_entry)) {
    live.valid = false;
    return Res::Changed;
  }
  if (remove_useless_bb_args(cfg, curr)) {
    if constexpr (debug_print) {
      fmt::println("5");
    }
    live.valid = false;
    return Res::Changed;
  }
  // auto r = conditional_block_duplication(ctx, cfg, dom, curr, bb_id,
  // is_entry); if (r != Res::NoChange) {
  //   if constexpr (debug_print) {
  //     fmt::println("6");
  //   }
  //   return r;
  // }
  // auto r = pull_through_bb_args(cfg, curr, bb_id, is_entry);
  // if (r != Res::NoChange) {
  //   if constexpr (debug_print) {
  //     fmt::println("6");
  //   }
  //   return r;
  // }
  (void)ctx;
  return Res::NoChange;
}

SimplifyCFG::Res SimplifyCFG::simplify_cfg(CFG &cfg, Dominators &dom,
                                           fir::Function &func, size_t bb_id,
                                           bool bmi2,
                                           const cost_model::Machine &machine) {
  auto &curr = cfg.bbrs[bb_id];
  bool is_entry = bb_id == cfg.entry;

  auto r = remove_dead_bb(cfg, dom, curr, func, bb_id, is_entry);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("1");
    }
    return r;
  }

  r = merge_linear_relation(cfg, dom, curr, func, bb_id);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("15");
    }
    return r;
  }

  r = merge_empty_block_backwards(cfg, dom, curr, func, bb_id);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("7");
    }
    return r;
  }

  if (merge_empty_block_forwards(cfg, curr, func, bb_id, is_entry)) {
    if constexpr (debug_print) {
      fmt::println("8");
    }
    return Res::NeedUpdate;
  }

  r = distribute_return_unreach(cfg, curr);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("9");
    }
    return r;
  }

  if (remove_unreach(cfg, curr, is_entry)) {
    if constexpr (debug_print) {
      fmt::println("10");
    }
    return Res::NeedUpdate;
  }

  if (hoist_common_front(curr)) {
    return Res::NeedUpdate;
  }

  if (sink_into_join(func, cfg, dom, curr, is_entry)) {
    return Res::Changed;
  }

  if (sink_stores_into_join(func, cfg, dom, curr, is_entry)) {
    return Res::Changed;
  }

  if (conditional_to_cmove(cfg, dom, curr, machine)) {
    if constexpr (debug_print) {
      fmt::println("11");
    }
    return Res::NeedUpdate;
  }

  r = eliminate_infinite_loop(cfg, dom, curr, bb_id, func);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("12");
    }
    return r;
  }

  if (merge_term_cond(cfg, curr)) {
    if constexpr (debug_print) {
      fmt::println("13");
    }
    return Res::NeedUpdate;
  }

  if (backpull_term_cond(cfg, curr, dom)) {
    if constexpr (debug_print) {
      fmt::println("14");
    }
    return Res::NeedUpdate;
  }

  if (thread_const_cond_edges(cfg, curr)) {
    return Res::NeedUpdate;
  }

  r = flip_cold_cond(cfg, curr);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("16");
    }
    return r;
  }

  r = static_select_call_into_branch(func, curr);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("17");
    }
    return r;
  }

  r = select_to_lookup_table(func, curr, bmi2);
  if (r != Res::NoChange) {
    if constexpr (debug_print) {
      fmt::println("17");
    }
    return r;
  }

  if constexpr (debug_print) {
    fmt::println("nuffin");
  }
  return Res::NoChange;
}

PreservedAnalysis SimplifyCFG::apply(fir::Context &ctx, fir::Function &func) {
  ZoneScopedNC("SimplifyCFG", COLOR_OPTIMF);
  // Cant really simplify the cfg if theres just 1 node
  if (func.basic_blocks.size() == 1) {
    return PreservedAnalysis::all();
  }
  CFG &cfg = AnalysisManager::cfg(func);
  Dominators &dom = AnalysisManager::dom(func);
  const auto machine = cost_model::Machine::from_target(ctx.config->target);

  auto iter = 0;
  bool modified = true;
  bool any_modified = false;
  bool needs_update = true;
  // After a rebuild the sweep goes on at the block that caused it instead of
  // starting over. A sweep that started in the middle is never the last one,
  // so the result is still a fixpoint of a full sweep.
  bool resume_second_phase = false;
  std::optional<fir::BasicBlock> resume_bb;
  size_t resume_id = 0;
  LiveBBArgs live;
  while (modified) {
    modified = false;
    needs_update = false;
    live.valid = false;
    const bool partial_sweep = resume_bb.has_value();
    bool batch_modified = false;
    if (!partial_sweep) {
      // forwarding first, it exposes more linear chains
      batch_modified |= forward_empty_blocks(func);
      batch_modified |= merge_linear_blocks(func);
    }
    if (batch_modified) {
      // the sweep below has to clean up after it
      modified = true;
      any_modified = true;
      cfg.update(func, false);
      dom = Dominators(cfg);
    }
    size_t start_id = 0;
    if (partial_sweep) {
      start_id = std::min(resume_id, cfg.bbrs.size());
      for (size_t id = 0; id < cfg.bbrs.size(); id++) {
        if (cfg.bbrs[id].bb == *resume_bb) {
          start_id = id;
          break;
        }
      }
    }
    if (!resume_second_phase) {
      for (size_t bb_id = start_id + 1; bb_id <= cfg.bbrs.size(); bb_id++) {
        auto r1 = simplify_bb_args(ctx, cfg, dom, func, bb_id - 1, live);
        modified |= (r1 == Res::Changed || r1 == Res::NeedUpdate);
        if (r1 == Res::NeedUpdate) {
          needs_update = true;
          resume_bb = cfg.bbrs[bb_id - 1].bb;
          resume_id = bb_id - 1;
          resume_second_phase = false;
          break;
        }
      }
      start_id = 0;
    }
    if (!needs_update) {
      for (size_t bb_id = start_id + 1; bb_id <= cfg.bbrs.size(); bb_id++) {
        auto r2 = simplify_cfg(cfg, dom, func, bb_id - 1,
                               ctx.config->target.features.bmi2, machine);
        modified |= (r2 == Res::Changed || r2 == Res::NeedUpdate);
        if (r2 == Res::NeedUpdate) {
          needs_update = true;
          resume_bb = cfg.bbrs[bb_id - 1].bb;
          resume_id = bb_id - 1;
          resume_second_phase = true;
          break;
        }
      }
    }
    if (!needs_update) {
      resume_bb.reset();
      resume_second_phase = false;
    }
    if (iter++ > 100) {
      failure(
          {.reason = "Didnt converge fixme\n", .loc = func.basic_blocks[0]});
      break;
    }
    if (!modified && !partial_sweep) {
      break;
    }
    any_modified = true;
    if (needs_update) {
      // cfg/dom reference the cached objects, rebuild them in place (the
      // cache must not be invalidated here, that would free what we hold)
      cfg.update(func, false);
      dom = Dominators(cfg);
    }
    modified = true;
  }
  const bool dup_modified = dup_bb_to_args(func, cfg);
  return any_modified || dup_modified ? PreservedAnalysis::none()
                                      : PreservedAnalysis::all();
}

}  // namespace foptim::optim
