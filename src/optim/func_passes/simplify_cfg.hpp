#pragma once
#include "optim/analysis/analysis_manager.hpp"
#include "optim/analysis/cfg.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/cost_model/machine.hpp"
#include "optim/function_pass.hpp"

namespace foptim::fir {
class Function;
class BasicBlock;
}  // namespace foptim::fir
namespace foptim::optim {
class Dominators;

// + [x] remove bb with no predecessor
// + [x] merge bb with pred if thats only edge
// + [x] eliminate bb if only a single jump
// + [x] eleminate bb args if only 1 pred
// + [x] eliminate bb arg if only one unique incoming value
// + [x] eliminate bb arg if no uses
// + [x] convert conditional branch with the same target into cmove
// + [x] convert nearly duplicate bbs into single with args
// + [x] convert if else into cmove
// + [x] convert branch into lookup table
// + [x] sink common operations of the arms of a join
// + [ ]

// bb args that reach an instruction with an effect, computed on demand
struct LiveBBArgs;

class SimplifyCFG final : public FunctionPass {
 public:
  static constexpr bool debug_print = false;
  enum class Res : u8 {
    // No chagne
    NoChange,
    // changed but dont need to update cfg/dom
    Changed,
    // needs update of cfg + dom
    NeedUpdate,
  };

 private:
  // if we got a select(cond, f1, f2) with f1 and f2 statically known and only
  // being used in a call in the same
  //  BB then we should replace this select + call into a cbranch into 2 bbs
  //  each with the static call allows for better optimziations down the line
  //  like inlining for example.
  Res static_select_call_into_branch(fir::Function &func, CFG::Node &curr);
  // if not jumped to just delete
  Res remove_dead_bb(CFG &cfg, Dominators &dom, CFG::Node &curr,
                     fir::Function &func, size_t bb_id, bool is_entry);
  // pull certain jump related patterns through bbArgs
  Res pull_through_bb_args(CFG &cfg, CFG::Node &curr, size_t bb_id,
                           bool is_entry);
  // conditional block duplication
  // duplicate a block if deemed worthy and a incoming bb determines its own
  // condbranch
  Res conditional_block_duplication(fir::Context &ctx, CFG &cfg,
                                    Dominators &dom, CFG::Node &curr,
                                    size_t bb_id, bool is_entry);
  // if we got a bb arg that got no use remove it
  bool remove_dead_bb_arg(CFG::Node &curr, fir::Function &func, bool is_entry,
                          LiveBBArgs &live);
  // if only 1 pred we can replace all the bb args with just the values of
  // the pred
  bool remove_useless_bb_args(CFG &cfg, CFG::Node &curr);
  // TOOD: idk if if this is necessary if bb1 calls bb2 and bb3 and they have
  // the same initial instructions we can
  // pull them out into bb1
  // bool pullout_instruction(CFG &cfg, CFG::Node &curr);

  // If we got bb args and multiple predecessors. If all incoming edges either
  // have the same value or are the bb arg itsself(a loop in which the bb arg
  // value doesnt change), then we can remove the bb arg and replace all uses
  // with the value itself
  bool remove_constant_bb_args(CFG::Node &curr, bool is_entry);
  bool widen_const_bb_args(fir::Function &func, CFG::Node &curr,
                           bool is_entry);
  // If we got bb args and multiple predecessors. If for 2 bb args
  // all of the incoming got the same for both
  // we can merge them both into 1 bbarg
  bool remove_dup_bb_args(CFG::Node &curr, bool is_entry);
  // if a block only has a single return/unreachable we can move the
  // return/unreachable into all previous blocks that have a single jump
  Res distribute_return_unreach(CFG &cfg, CFG::Node &curr);

  // eliminate bbs that have a unreach terminator and no way to diverge
  // prior(like for example a call)
  bool remove_unreach(CFG &cfg, CFG::Node &curr, bool is_entry);
  // if a block only contains a unconditional jump we can replace it
  // backwards(into pred) if there is no bb args or only 1 pred(secnd is handled
  // by other if)
  Res merge_empty_block_backwards(CFG &cfg, Dominators &dom, CFG::Node &curr,
                                  fir::Function &func, size_t bb_id);
  // if a block only contains a unconditional
  //  jump we can replace it forwards if were not the entry block
  bool merge_empty_block_forwards(CFG &cfg, CFG::Node &curr,
                                  fir::Function &func, size_t bb_id,
                                  bool is_entry);
  // merges every block that is only entered by the unconditional branch of
  // its predecessor into it, without needing the cfg
  bool merge_linear_blocks(fir::Function &func);
  // same for blocks that only hold an unconditional branch: their incoming
  // edges jump to the target directly
  bool forward_empty_blocks(fir::Function &func);
  // if 1 to 1 relation between blocks we can merge them
  // TODO: this should in theory even work with multiple incmoing and then use a
  // heuristic so it can do it for any short enough block
  Res merge_linear_relation(CFG &cfg, Dominators &dom, CFG::Node &curr,
                            fir::Function &func, size_t bb_id);
  // If we got a conditionalbrach with both taking the same target
  // then we can cmove the bbargs and then do a simple branch
  bool conditional_to_cmove(CFG &cfg, Dominators &dom, CFG::Node &curr,
                            const cost_model::Machine &machine);
  // a join that is entered from two blocks with a single jump each, which pass
  // the same integer operation on at most one different operand for one block
  // argument: the operation is done once behind the join on a new block
  // argument, phi(a + c, b + c) is phi(a, b) + c
  bool hoist_common_front(CFG::Node &curr);
  bool sink_into_join(fir::Function &func, CFG &cfg, Dominators &dom,
                      CFG::Node &curr, bool is_entry);
  bool sink_stores_into_join(fir::Function &func, CFG &cfg, Dominators &dom,
                             CFG::Node &curr, bool is_entry);
  // only when the cost model says the select beats the branch
  bool if_convert_arms(CFG &cfg, Dominators &dom, CFG::Node &curr,
                       const cost_model::Machine &machine);
  // If we got 2 blocks that are identical but some constants/vars
  // we could merge them into 1 and replace differences by bb args
  // NOTE: moved to function handling it all for perofmance reasons
  bool dup_bb_to_args(fir::Function &func, CFG &cfg);
  // if we have mustprogress + an infinite loop delete it
  Res eliminate_infinite_loop(CFG &cfg, Dominators &dom, CFG::Node &curr,
                              size_t bb_id, fir::Function &func);
  // a switch whose cases mostly go to one block and only differ in constant
  // arguments of it becomes a range check and a load from a constant table,
  // cases to other blocks stay in a smaller switch in front
  Res select_to_lookup_table(fir::Function &func, CFG::Node &curr, bool bmi2);
  // or merge 2 following conditions and combine them via && or ||
  bool merge_term_cond(CFG &cfg, CFG::Node &curr);
  // if cond(bool1) into another bb with cond(bool1) we can forward the block
  // used to get to second bb there
  bool backpull_term_cond(CFG &cfg, CFG::Node &curr, Dominators &dom);
  // a block that only branches on its own argument is skipped by the edges
  // that pass a constant for it
  bool thread_const_cond_edges(CFG &cfg, CFG::Node &curr);
  // flip conditions which go to 'cold' bb so that the true branch goes to the
  // cold bb and the fallthrough is the 'hot' path
  SimplifyCFG::Res flip_cold_cond(CFG &cfg, CFG::Node &curr);

 public:
  // simplifications on the bbargs which
  Res simplify_bb_args(fir::Context &ctx, CFG &cfg, Dominators &dom,
                       fir::Function &func, size_t bb_id, LiveBBArgs &live);
  Res simplify_cfg(CFG &cfg, Dominators &dom, fir::Function &func, size_t bb_id,
                   bool bmi2, const cost_model::Machine &machine);
  PreservedAnalysis apply(fir::Context &ctx, fir::Function &func) override;
};

}  // namespace foptim::optim
