#pragma once
#include <memory>

#include "optim/func_passes/vectorizer/plan.hpp"

namespace foptim::optim::vec {

u32 max_vector_bits(const conf::Target::Features &features);

// Innermost single block countable loops. A seed is one loop, planning picks
// the vector factor with the best benefit over all iterations.
std::unique_ptr<SeedProvider> make_loop_seeds();

// Lanes of one register (part) of every node for the vector factor vf, 0 for
// scalar nodes. Vector values wider than a register have several parts, the
// loads that only feed widenings load the lanes of one part of the wide result
// (an i8 load that is zero extended to i32 loads eight bytes at a time), and a
// truncation keeps the lanes of its source part. False if the nodes do not fit
// together or a part has no register type.
bool assign_part_lanes(const Plan &plan, u32 vf, const Features &features,
                       TVec<u32> &part_lanes);

// Values used behind a single block loop become exit block arguments, so the
// loop skeleton only has to route the next values. Returns true if the IR
// changed.
bool route_exit_uses(fir::Context &ctx, CFG &cfg, LoopInfo &loop);
// The same for loops with several exits that go to one block (an early exit
// next to the latch): values of the loop used there are passed by every exit
// edge, so the vector path that skips the scalar loop still has them.
bool route_early_exit_uses(fir::Context &ctx, CFG &cfg, Dominators &dom,
                           LoopInfo &loop);
bool widen_bool_reductions(fir::Context &ctx, fir::Function &func, CFG &cfg,
                           LoopInfo &loop);

// the blocks the skeleton adds
struct LoopBlocks {
  fir::BasicBlock pre;
  fir::BasicBlock vector;
  fir::BasicBlock middle;
  fir::BasicBlock strip;
};

// Rewrites the loop into a pre block, a vector loop and a middle block that
// falls back to the original loop as the remainder. The plan was costed for
// plan.vf.
LoopBlocks emit_loop(fir::Context &ctx, Plan &plan);

}  // namespace foptim::optim::vec
