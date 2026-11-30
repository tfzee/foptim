#include "optim/func_passes/vectorizer/vectorizer.hpp"

#include <algorithm>

#include "optim/analysis/dominators.hpp"
#include "optim/func_passes/vectorizer/bundle.hpp"
#include "optim/func_passes/vectorizer/loop.hpp"
#include "optim/func_passes/vectorizer/region.hpp"
#include "optim/func_passes/vectorizer/seeds.hpp"
#include "utils/arena.hpp"
#include "utils/job_system.hpp"
#include "utils/stats.hpp"

namespace foptim::optim {

using namespace vec;

namespace {
// the straight line providers of one block, the seeds point into them
struct BlockSeeds {
  std::unique_ptr<SeedProvider> stores = make_store_seeds();
  std::unique_ptr<SeedProvider> builds = make_build_seeds();
  std::unique_ptr<SeedProvider> reductions = make_reduction_seeds();
  std::unique_ptr<SeedProvider> carried = make_carried_seeds();
};

void find_seeds(const conf::CompConf &conf, const Config &config,
                BlockInfo &info, AliasAnalyis &aa, BlockSeeds &out) {
  SeedProvider *providers[] = {out.stores.get(), out.builds.get(),
                               out.reductions.get(), out.carried.get()};
  const char *seen_names[] = {"SLPSeedsStore", "SLPSeedsBuild",
                              "SLPSeedsReduction", "SLPSeedsCarried"};
  const char *rejected_names[] = {
      "SLPSeedsRejectedStore", "SLPSeedsRejectedBuild",
      "SLPSeedsRejectedReduction", "SLPSeedsRejectedCarried"};
  SeedRegion region{
      .info = &info, .loop = nullptr, .aa = aa, .conf = conf, .config = config};
  auto &stats = utils::StatCollector::get();
  size_t idx = 0;
  for (auto *p : providers) {
    p->scan(region);
    auto found = p->seeds.size();
    p->finalize(conf);
    stats.addi(static_cast<i64>(found), seen_names[idx],
               utils::StatCollector::StatFOptim);
    stats.addi(static_cast<i64>(found - std::min(found, p->seeds.size())),
               rejected_names[idx], utils::StatCollector::StatFOptim);
    idx++;
  }
}

// instructions that a plan took, no other plan may use them as a seed
class ClaimSet {
 public:
  [[nodiscard]] bool overlaps(const Seed &s) const {
    for (const auto &d : s.data) {
      if (!d.instr.is_valid() || claimed.contains(d.instr.result())) {
        return true;
      }
    }
    return false;
  }
  void claim(const Seed &s) {
    for (const auto &d : s.data) {
      claimed.insert(d.instr.result());
    }
  }

 private:
  // grows inside the temp arena windows of the bundles, so not a TSet
  FDSet<fir::ValueR> claimed;
};
}  // namespace

i64 Vectorizer::slp_benefit(fir::Context &ctx, AliasAnalyis &aa,
                            fir::BasicBlock bb) {
  const FeatureSet feature_set(ctx.config->target);
  const auto &features = feature_set.features;
  BlockInfo info{bb};
  BlockSeeds seeds;
  find_seeds(*ctx.config, config, info, aa, seeds);
  // these live in the temp arena and are used by the plans, so they must not
  // be (re)built inside the windows below
  info.order.ensure();
  info.mem();
  ClaimSet claims;
  i64 total = 0;
  for (auto [provider, reduction] : {std::pair{seeds.stores.get(), false},
                                     std::pair{seeds.builds.get(), false},
                                     std::pair{seeds.carried.get(), false},
                                     std::pair{seeds.reductions.get(), true}}) {
    for (auto &s : provider->seeds) {
      if (claims.overlaps(s)) {
        continue;
      }
      auto window = utils::TempAlloc<void *>::save();
      Plan plan;
      if (plan_bundle(ctx, features, s, reduction, plan) &&
          plan.benefit > min_benefit_units(config)) {
        total += plan.benefit;
        claims.claim(s);
      }
      utils::TempAlloc<void *>::restore(window);
    }
  }
  return total;
}

bool Vectorizer::vectorize_loops(fir::Context &ctx, fir::Function &func,
                                 AliasAnalyis &aa, Claimed &claimed) {
  ZoneScopedN("LoopVectorize");
  bool changed = false;
  {
    CFG &cfg0 = AnalysisManager::cfg(func);
    Dominators &dom0 = AnalysisManager::dom(func);
    LoopInfoAnalysis linfo0{dom0};
    bool widened = false;
    for (auto &loop : linfo0.info) {
      widened |= widen_bool_reductions(ctx, func, cfg0, loop);
    }
    if (widened) {
      AnalysisManager::invalidate(func, PreservedAnalysis::none());
      changed = true;
    }
  }
  CFG &cfg = AnalysisManager::cfg(func);
  Dominators &dom = AnalysisManager::dom(func);
  LoopInfoAnalysis linfo{dom};

  // The vector loop (vector types) and the remainder (two entries) are never
  // candidates again. Plans of different loops are independent, so all are
  // planned and selected once and then every chosen plan is applied.
  for (auto &loop : linfo.info) {
    changed |= route_exit_uses(ctx, cfg, loop);
    changed |= route_early_exit_uses(ctx, cfg, dom, loop);
  }
  auto provider = make_loop_seeds();
  for (auto &loop : linfo.info) {
    SeedRegion region{.info = nullptr,
                      .loop = &loop,
                      .aa = aa,
                      .conf = *ctx.config,
                      .config = config};
    provider->scan(region);
  }
  provider->finalize(*ctx.config);
  PlanEnv env{.ctx = ctx,
              .func = func,
              .cfg = &cfg,
              .dom = &dom,
              .aa = aa,
              .config = config};
  LoopNesting nest{cfg, linfo.info};
  // one plan per loop of the nesting, null until a seed of that loop planned
  TVec<Plan *> loop_plans(linfo.info.size(), nullptr);
  auto &stats = utils::StatCollector::get();
  stats.addi(static_cast<i64>(provider->seeds.size()), "LoopSeeds",
             utils::StatCollector::StatFOptim);
  // seeds are planned on several threads, a plan lives in the arena of its
  // seed because the temp arena of a worker is rewound after its job
  struct SlotArenas {
    std::vector<Arena> arenas;
    ~SlotArenas() {
      for (auto &a : arenas) {
        arena_free(&a);
      }
    }
  };
  const size_t n_seeds = provider->seeds.size();
  SlotArenas slots;
  slots.arenas.resize(n_seeds);
  TVec<Plan> plans(n_seeds);
  TVec<char> planned(n_seeds, 0);
  auto *shed = JobSheduler::current;
  const bool threaded = shed != nullptr && shed->n_threads > 0 && n_seeds > 1;
  auto plan_seed = [&](u32 i) {
    if (!threaded) {
      planned[i] = provider->plan_pure(env, provider->seeds[i], plans[i]);
      return;
    }
    const auto size = ::temp_arena_size;
    std::swap(::temp_arena, slots.arenas[i]);
    planned[i] = provider->plan_pure(env, provider->seeds[i], plans[i]);
    std::swap(::temp_arena, slots.arenas[i]);
    ::temp_arena_size = size;
  };
  if (threaded) {
    shed->parallel_for(static_cast<u32>(n_seeds), plan_seed);
  } else {
    for (u32 i = 0; i < n_seeds; i++) {
      plan_seed(i);
    }
  }
  for (size_t i = 0; i < n_seeds; i++) {
    if (planned[i]) {
      planned[i] = provider->plan_finish(env, provider->seeds[i], plans[i]);
    }
  }
  size_t n_plans = 0;
  for (size_t i = 0; i < provider->seeds.size(); i++) {
    if (!planned[i]) {
      stats.addi(1, "LoopRejectedNoPlan", utils::StatCollector::StatFOptim);
      continue;
    }
    n_plans++;
    loop_plans[static_cast<u32>(provider->seeds[i].loop - linfo.info.data())] =
        &plans[i];
  }
  if (n_plans == 0) {
    return changed;
  }
  const auto chosen = select_plans(
      nest, loop_plans, config.assumed_trip,
      [&](u32 bb_id) { return slp_benefit(ctx, aa, cfg.bbrs[bb_id].bb); });
  stats.addi(static_cast<i64>(n_plans - std::min(n_plans, chosen.size())),
             "LoopRejectedSelector", utils::StatCollector::StatFOptim);
  if (chosen.empty()) {
    return changed;
  }
  for (auto id : chosen) {
    auto &plan = *loop_plans[id];
    // the entry is the remainder of an earlier loop, now a second path in
    if (std::ranges::find(claimed, plan.evo->entry_block()) != claimed.end()) {
      stats.addi(1, "LoopRejectedSelector", utils::StatCollector::StatFOptim);
      continue;
    }
    const auto header = plan.loop.header;
    const auto blocks = emit_loop(ctx, plan);
    claimed.push_back(header);
    claimed.push_back(blocks.pre);
    claimed.push_back(blocks.vector);
    claimed.push_back(blocks.middle);
    if (blocks.strip.is_valid()) {
      claimed.push_back(blocks.strip);
    }
    stats.addi(1, "loopVectorized", utils::StatCollector::StatFOptim);
    changed = true;
  }
  return changed;
}

PreservedAnalysis Vectorizer::apply(fir::Context &ctx, fir::Function &func) {
  ZoneScopedN("Vectorizer");
  AliasAnalyis aa{};
  Claimed claimed;
  const bool loops_changed =
      config.loops && vectorize_loops(ctx, func, aa, claimed);

  // one entry per block, must not move once seeds point into it
  TVec<BlockInfo> blocks;
  for (auto bb : func.basic_blocks) {
    if (std::ranges::find(claimed, bb) == claimed.end()) {
      blocks.emplace_back(bb);
    }
  }
  // seeds of all blocks, the stores first
  std::vector<BlockSeeds> block_seeds(blocks.size());
  {
    ZoneScopedN("Find Seeds");
    size_t n_seeds = 0;
    for (size_t i = 0; i < blocks.size(); i++) {
      find_seeds(*ctx.config, config, blocks[i], aa, block_seeds[i]);
      n_seeds += block_seeds[i].stores->seeds.size() +
                 block_seeds[i].builds->seeds.size() +
                 block_seeds[i].reductions->seeds.size() +
                 block_seeds[i].carried->seeds.size();
    }
    if (n_seeds == 0) {
      return loops_changed ? PreservedAnalysis::none()
                           : PreservedAnalysis::all();
    }
  }

  auto &stats = utils::StatCollector::get();
  bool modified = false;
  bool cfg_changed = false;
  ClaimSet claims;
  PlanEnv env{.ctx = ctx,
              .func = func,
              .cfg = nullptr,
              .dom = nullptr,
              .aa = aa,
              .config = config};
  auto run = [&](std::unique_ptr<SeedProvider> BlockSeeds::*member,
                 bool reduction) {
    for (auto &bs : block_seeds) {
      auto *provider = (bs.*member).get();
      for (auto &s : provider->seeds) {
        if (claims.overlaps(s)) {
          continue;
        }
        // these live in the temp arena and are used by the plan, so they must
        // not be (re)built inside the window below
        s.block->order.ensure();
        s.block->mem();
        auto window = utils::TempAlloc<void *>::save();
        Plan plan;
        if (!provider->plan(env, s, plan)) {
          stats.addi(1, "SLPRejectedNoPlan", utils::StatCollector::StatFOptim);
          continue;
        }
        if (plan.nodes.empty() || plan.benefit <= min_benefit_units(config)) {
          stats.addi(1, "SLPRejectedCost", utils::StatCollector::StatFOptim);
          utils::TempAlloc<void *>::restore(window);
          continue;
        }
        claims.claim(s);
        apply_bundle(ctx, plan, s, reduction);
        // carried seeds move exit edges into new blocks
        cfg_changed |= s.kind == SeedKind::Carried;
        stats.addi(1, "SLPVectorized", utils::StatCollector::StatFOptim);
        modified = true;
        s.block->invalidate();
        utils::TempAlloc<void *>::restore(window);
      }
    }
  };
  {
    ZoneScopedN("Run");
    run(&BlockSeeds::stores, false);
    run(&BlockSeeds::builds, false);
    run(&BlockSeeds::carried, false);
    run(&BlockSeeds::reductions, true);
  }

  if (loops_changed || cfg_changed) {
    return PreservedAnalysis::none();
  }
  // the other seeds only change instructions, never blocks or edges
  return modified ? PreservedAnalysis::cfg_only() : PreservedAnalysis::all();
}

}  // namespace foptim::optim
