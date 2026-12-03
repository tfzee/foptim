
#pragma once
#include <fmt/base.h>

#include <deque>

#include "../function_pass.hpp"
#include "ir/builder.hpp"
#include "optim/analysis/analysis_manager.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/analysis/loop_analysis.hpp"
#include "optim/analysis/mem/alias_query.hpp"
#include "optim/analysis/mem/memory_ssa.hpp"
#include "optim/helper/helper.hpp"

namespace foptim::optim {

class LICM final : public FunctionPass {
  bool split_edges = false;
  LoopInfoAnalysis *loops = nullptr;

 public:
  PreservedAnalysis apply(fir::Context &ctx, fir::Function &func) override {
    ZoneScopedN("LICM");
    CFG &cfg = AnalysisManager::cfg(func);
    Dominators &dom = AnalysisManager::dom(func);
    LoopInfoAnalysis linfo{dom};
    loops = &linfo;

    bool modified = false;
    split_edges = false;
    for (auto &info : linfo.info) {
      modified |= apply(ctx, func, cfg, info);
      if (split_edges) {
        // the cfg is stale now
        modified = true;
        break;
      }
    }
    if (split_edges) {
      return PreservedAnalysis::none();
    }
    // instructions get moved, blocks and edges stay
    return modified ? PreservedAnalysis::cfg_only() : PreservedAnalysis::all();
  }

  // a load of a constant offset into a global that stays in the global's bounds
  // can be executed speculatively
  static bool is_dereferenceable(fir::ValueR ptr, u64 size) {
    i128 offset = 0;
    while (ptr.is_instr() &&
           ptr.as_instr()->is(fir::BinaryInstrSubType::PtrAdd)) {
      auto off = ptr.as_instr()->get_arg(1);
      if (!off.is_constant() || !off.as_constant()->is_int()) {
        return false;
      }
      offset += off.as_constant()->as_int();
      ptr = ptr.as_instr()->get_arg(0);
    }
    if (!ptr.is_constant() || !ptr.as_constant()->is_global()) {
      return false;
    }
    auto glob = ptr.as_constant()->as_global();
    return !glob->is_extern_decl() && offset >= 0 &&
           offset + size <= glob->n_bytes;
  }

  // a load of a constant global in its bounds never faults and never changes
  static bool is_constant_memory(fir::ValueR ptr, u64 size) {
    if (!is_dereferenceable(ptr, size)) {
      return false;
    }
    while (ptr.is_instr()) {
      ptr = ptr.as_instr()->get_arg(0);
    }
    return ptr.as_constant()->as_global()->is_constant;
  }

  // Does the load see the memory the loop was entered with? True if the nearest
  // access that may write what it reads is outside of the loop, nothing in the
  // loop changes the value then.
  static bool sees_memory_of_entry(fir::Function &func, const LoopInfo &info,
                                   fir::Instr load) {
    auto &mssa = AnalysisManager::memory_ssa(func);
    if (mssa.access_of(load) == MemorySSA::None) {
      return false;
    }
    AliasQuery aq{AnalysisManager::provenance(func)};
    MemorySSAWalker walker{mssa, AnalysisManager::mem_accesses(func), aq};
    const u32 c = walker.clobber(load);
    return c == MemorySSA::LiveOnEntry ||
           std::ranges::find(info.body_nodes, mssa[c].block) ==
               info.body_nodes.end();
  }

  // defined outside of the loop or a constant
  static bool defined_outside(const CFG &cfg, const LoopInfo &info,
                              fir::ValueR v) {
    fir::BasicBlock vbb{fir::BasicBlock::invalid()};
    if (v.is_instr()) {
      vbb = v.as_instr()->get_parent();
    } else if (v.is_bb_arg()) {
      vbb = v.as_bb_arg()->get_parent();
    } else {
      return true;
    }
    return std::ranges::find(info.body_nodes, cfg.get_bb_id(vbb)) ==
           info.body_nodes.end();
  }

  // (x op c1) op c2 with invariant c1 and c2 becomes x op (c1 op c2) so the
  // inner operation can leave the loop. Returns whether anything changed.
  bool reassociate(const CFG &cfg, const LoopInfo &info,
                   fir::BasicBlock pre_header) {
    using ST = fir::BinaryInstrSubType;
    auto is_assoc = [](ST t) {
      return t == ST::IntAdd || t == ST::IntMul || t == ST::And ||
             t == ST::Or || t == ST::Xor;
    };
    bool modified = false;
    TVec<fir::Instr> candidates;
    for (auto bb : info.body_nodes) {
      for (auto instr : cfg.bbrs[bb].bb->instructions) {
        if (instr->is(fir::InstrType::BinaryInstr)) {
          candidates.push_back(instr);
        }
      }
    }
    TSet<fir::Instr> destroyed;
    for (auto instr : candidates) {
      if (destroyed.contains(instr)) {
        continue;
      }
      const auto t = static_cast<ST>(instr->subtype);
      if (!is_assoc(t) && t != ST::IntSub) {
        continue;
      }
      if (!instr->result_type()->is_int()) {
        continue;
      }
      // outer operands: j is the inner instruction, c the invariant side
      fir::ValueR c;
      fir::ValueR jv;
      bool j_is_lhs = true;
      if (defined_outside(cfg, info, instr->args[1]) &&
          !defined_outside(cfg, info, instr->args[0])) {
        jv = instr->args[0];
        c = instr->args[1];
      } else if (t != ST::IntSub &&
                 defined_outside(cfg, info, instr->args[0]) &&
                 !defined_outside(cfg, info, instr->args[1])) {
        jv = instr->args[1];
        c = instr->args[0];
        j_is_lhs = false;
      } else {
        continue;
      }
      if (!jv.is_instr() || jv.as_instr()->get_n_uses() != 1 ||
          !jv.as_instr()->is(fir::InstrType::BinaryInstr) ||
          jv.as_instr()->result_type() != instr->result_type()) {
        continue;
      }
      auto j = jv.as_instr();
      const auto jt = static_cast<ST>(j->subtype);
      if (!is_assoc(jt) && jt != ST::IntSub) {
        continue;
      }
      // k is the variant operand of j, d the invariant one
      fir::ValueR k;
      fir::ValueR d;
      bool d_is_rhs = true;
      if (defined_outside(cfg, info, j->args[1]) &&
          !defined_outside(cfg, info, j->args[0])) {
        k = j->args[0];
        d = j->args[1];
      } else if (jt != ST::IntSub && defined_outside(cfg, info, j->args[0]) &&
                 !defined_outside(cfg, info, j->args[1])) {
        k = j->args[1];
        d = j->args[0];
      } else {
        continue;
      }
      (void)d_is_rhs;
      // result = k (+|-) merged, merged is built from d and c
      ST outer;
      ST merge;
      fir::ValueR ma;
      fir::ValueR mb;
      if (t == jt && t != ST::IntSub) {
        outer = t;
        merge = t;
        ma = d;
        mb = c;
      } else if (t == ST::IntSub && jt == ST::IntSub) {
        // (k - d) - c = k - (d + c)
        outer = ST::IntSub;
        merge = ST::IntAdd;
        ma = d;
        mb = c;
      } else if (t == ST::IntAdd && jt == ST::IntSub && j_is_lhs == false) {
        // c + (k - d) = k + (c - d)
        outer = ST::IntAdd;
        merge = ST::IntSub;
        ma = c;
        mb = d;
      } else if (t == ST::IntAdd && jt == ST::IntSub) {
        outer = ST::IntAdd;
        merge = ST::IntSub;
        ma = c;
        mb = d;
      } else if (t == ST::IntSub && jt == ST::IntAdd) {
        // (k + d) - c = k + (d - c)
        outer = ST::IntAdd;
        merge = ST::IntSub;
        ma = d;
        mb = c;
      } else {
        continue;
      }
      // j = d - k (invariant minus variant) is not handled above
      if (jt == ST::IntSub && j->args[0] != k) {
        continue;
      }
      fir::Builder pb{pre_header};
      pb.at_penultimate(pre_header);
      auto merged = pb.build_binary_op(ma, mb, merge);
      fir::Builder ib{instr};
      auto res = ib.build_binary_op(k, merged, outer);
      instr->replace_all_uses(res);
      destroyed.insert(instr);
      destroyed.insert(j);
      instr.destroy();
      j.destroy();
      modified = true;
    }
    return modified;
  }

  // the loop is entered through an unconditional edge from the preheader and
  // the compare of the header (a header argument that starts as a constant
  // against a constant) sends the first iteration into the loop body, so
  // everything that runs on each iteration runs at least once
  static bool body_runs_on_entry(const CFG &cfg, const LoopInfo &info,
                                 fir::BasicBlock pre_header) {
    auto header = cfg.bbrs[info.head].bb;
    auto term = header->get_terminator();
    auto pre_term = pre_header->get_terminator();
    size_t edge = 0;
    size_t edges = 0;
    for (size_t i = 0; i < pre_term->bbs.size(); i++) {
      if (pre_term->bbs[i].bb == header) {
        edge = i;
        edges++;
      }
    }
    if (!term->is(fir::InstrType::CondBranchInstr) || edges != 1 ||
        info.leaving_nodes.size() != 1 || info.leaving_nodes[0] != info.head) {
      return false;
    }
    auto cond = term->get_arg(0);
    if (!cond.is_instr() || !cond.as_instr()->is(fir::InstrType::ICmp) ||
        cond.as_instr()->get_parent() != header) {
      return false;
    }
    auto cmp = cond.as_instr();
    auto start = [&](fir::ValueR v) -> std::optional<i128> {
      if (v.is_constant() && v.as_constant()->is_int()) {
        return v.as_constant()->as_int();
      }
      if (v.is_bb_arg()) {
        for (size_t i = 0; i < header->args.size(); i++) {
          if (header->args[i] != v.as_bb_arg()) {
            continue;
          }
          auto inc = pre_term->bbs[edge].args[i];
          if (inc.is_constant() && inc.as_constant()->is_int()) {
            return inc.as_constant()->as_int();
          }
        }
      }
      return std::nullopt;
    };
    auto a = start(cmp->get_arg(0));
    auto b = start(cmp->get_arg(1));
    if (!a || !b) {
      return false;
    }
    bool taken;
    using ST = fir::ICmpInstrSubType;
    if (cmp->is(ST::SLT)) {
      taken = *a < *b;
    } else if (cmp->is(ST::SLE)) {
      taken = *a <= *b;
    } else if (cmp->is(ST::SGT)) {
      taken = *a > *b;
    } else if (cmp->is(ST::SGE)) {
      taken = *a >= *b;
    } else if (cmp->is(ST::EQ)) {
      taken = *a == *b;
    } else if (cmp->is(ST::NE)) {
      taken = *a != *b;
    } else {
      return false;
    }
    // true target index 0, false target index 1
    auto inside = [&](size_t i) {
      return std::ranges::find(info.body_nodes,
                               cfg.get_bb_id(term->bbs[i].bb)) !=
             info.body_nodes.end();
    };
    return inside(taken ? 0 : 1);
  }

  // The bytes a store, memset, memcpy or the libc call of one of them (or
  // strcpy) writes, nullopt for anything else or if an operand changes in the
  // loop. A length that is not constant gives an unknown size (0). Memmove and
  // strcat are not repeatable, they may read what they wrote the time before.
  static std::optional<MemLoc> hoistable_write_loc(const CFG &cfg,
                                                   const LoopInfo &info,
                                                   fir::Instr instr,
                                                   std::optional<MemLoc> &src) {
    using IT = fir::IntrinsicSubType;
    using LF = fir::LibFunc;
    src = std::nullopt;
    if (instr->Volatile || instr->Atomic) {
      return std::nullopt;
    }
    for (auto arg : instr->args) {
      if (!defined_outside(cfg, info, arg)) {
        return std::nullopt;
      }
    }
    // nullopt for an empty or huge range, 0 if the length is not constant
    auto bytes = [](fir::ValueR len, u64 elem) -> std::optional<u32> {
      if (!len.is_constant() || !len.as_constant()->is_int()) {
        return 0;
      }
      const i128 n = len.as_constant()->as_int();
      if (n <= 0 || n * elem > UINT32_MAX) {
        return std::nullopt;
      }
      return static_cast<u32>(n * elem);
    };
    auto loc_of = [](fir::ValueR ptr, u32 size) {
      return MemLoc{.ptr = decompose_ptr(ptr), .size = size};
    };
    if (instr->is(fir::InstrType::StoreInstr)) {
      const u64 size = instr->args[1].get_type()->get_size();
      if (size == 0 || size > UINT32_MAX) {
        return std::nullopt;
      }
      return loc_of(instr->args[0], static_cast<u32>(size));
    }
    if (instr->is(IT::Memset) || instr->is(IT::Memcpy)) {
      u64 elem = 1;
      if (instr->is(IT::Memset)) {
        elem = instr->args[1].get_type()->get_size();
      } else if (instr->extra_type.is_valid()) {
        elem = instr->extra_type->get_size();
      }
      const auto size = bytes(instr->args[2], elem);
      if (!size) {
        return std::nullopt;
      }
      if (instr->is(IT::Memcpy)) {
        src = loc_of(instr->args[1], *size);
      }
      return loc_of(instr->args[0], *size);
    }
    const LF lf = libfunc_of(instr);
    switch (lf) {
      case LF::Memset:
      case LF::MemsetChk:
      case LF::Memcpy:
      case LF::MemcpyChk: {
        const auto size = bytes(instr->args[3], 1);
        if (!size) {
          return std::nullopt;
        }
        if (lf == LF::Memcpy || lf == LF::MemcpyChk) {
          src = loc_of(instr->args[2], *size);
        }
        return loc_of(instr->args[1], *size);
      }
      case LF::Strcpy:
      case LF::StrcpyChk:
        src = loc_of(instr->args[2], 0);
        return loc_of(instr->args[1], 0);
      default:
        return std::nullopt;
    }
  }

  static fir::LibFunc libfunc_of(fir::Instr instr) {
    if (!instr->is(fir::InstrType::CallInstr) || instr->n_results() != 1) {
      return fir::LibFunc::None;
    }
    auto callee = instr->get_arg(0);
    if (!callee.is_constant() || !callee.as_constant()->is_func()) {
      return fir::LibFunc::None;
    }
    return callee.as_constant()->as_func()->attribs.libfunc;
  }

  // A write of the same bytes on every iteration leaves the loop when it runs
  // in the first iteration whatever path is taken (its block dominates every
  // exit and the loop is entered unconditionally) and nothing else in the loop
  // touches those bytes except reads that come after it. Writes that overlap
  // each other leave together in their order when they are in one block.
  // When the loop is entered through a conditional branch the writes go into a
  // block of its own on the entry edge, made by split_entry.
  template <typename SplitEntry>
  bool hoist_writes(fir::Function &func, const CFG &cfg, const Dominators &dom,
                    const LoopInfo &info, fir::BasicBlock &pre_header,
                    SplitEntry &&split_entry) {
    if (info.leaving_nodes.empty() ||
        !(pre_header->get_terminator()->is(fir::InstrType::BranchInstr) ||
          pre_header->get_terminator()->is(fir::InstrType::CondBranchInstr))) {
      return false;
    }
    struct Candidate {
      fir::Instr instr;
      u32 bb_id;
      u64 pos;
      MemLoc loc;
      std::optional<MemLoc> src;
      bool alive = true;
    };
    TVec<Candidate> cands;
    for (auto bb_id : info.body_nodes) {
      bool dominates_exits = true;
      for (auto leaving : info.leaving_nodes) {
        dominates_exits &= dom.dominates(bb_id, leaving);
      }
      if (!dominates_exits) {
        continue;
      }
      auto bb = cfg.bbrs[bb_id].bb;
      for (auto instr : bb->instructions) {
        std::optional<MemLoc> src;
        const auto loc = hoistable_write_loc(cfg, info, instr, src);
        if (loc) {
          cands.push_back({instr, bb_id, bb->get_instr_id(instr), *loc, src});
        }
      }
    }
    if (cands.empty()) {
      return false;
    }
    AliasQuery aq{AnalysisManager::provenance(func)};
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto &c : cands) {
        if (!c.alive) {
          continue;
        }
        bool ok = true;
        for (auto other_id : info.body_nodes) {
          auto other_bb = cfg.bbrs[other_id].bb;
          for (auto other : other_bb->instructions) {
            if (other == c.instr ||
                !(other->pot_modifies_mem() || other->pot_reads_mem())) {
              continue;
            }
            if (c.src && may_write(aq.mod_ref(other, *c.src))) {
              ok = false;
              break;
            }
            const auto mr = aq.mod_ref(other, c.loc);
            if (mr == ModRef::NoModRef) {
              continue;
            }
            const auto it = std::ranges::find_if(
                cands, [&](const Candidate &o) { return o.instr == other; });
            if (it != cands.end()) {
              if (it->alive && it->bb_id == c.bb_id) {
                continue;
              }
              ok = false;
              break;
            }
            const bool after = other_id == c.bb_id
                                   ? other_bb->get_instr_id(other) > c.pos
                                   : dom.strict_dominates(c.bb_id, other_id);
            if (may_write(mr) || !after) {
              ok = false;
              break;
            }
          }
          if (!ok) {
            break;
          }
        }
        if (!ok) {
          c.alive = false;
          changed = true;
        }
      }
    }
    if (std::ranges::none_of(cands, [](const Candidate &c) { return c.alive; })) {
      return false;
    }
    if (!pre_header->get_terminator()->is(fir::InstrType::BranchInstr)) {
      pre_header = split_entry();
    }
    fir::Builder b{pre_header};
    b.at_penultimate(pre_header);
    bool any = false;
    for (auto &c : cands) {
      if (c.alive) {
        auto copy = b.insert_copy(c.instr);
        // the libc calls return their destination
        if (c.instr->is(fir::InstrType::CallInstr)) {
          c.instr->replace_all_uses(copy.result());
        }
        c.instr.destroy();
        any = true;
      }
    }
    if (any) {
      AnalysisManager::drop_memory(func);
    }
    return any;
  }

  // a call that reads at most memory and returns can be skipped
  static bool is_pure_call(fir::Instr instr) {
    if (!instr->is(fir::InstrType::CallInstr)) {
      return false;
    }
    auto callee = instr->get_arg(0);
    if (!callee.is_constant() || !callee.as_constant()->is_func()) {
      return false;
    }
    const auto &attribs = callee.as_constant()->as_func()->attribs;
    return (attribs.mem_read_none || attribs.mem_read_only) &&
           attribs.must_return;
  }

  // Part of the body that only matters in the last iteration moves behind the
  // loop. The part is entered from one block through an unconditional edge,
  // everything it leaves goes to the single leaving block of the loop, it has
  // no effects and its values are only used on the exit edge. The leaving
  // block has no effects either, so the memory the part reads in the last
  // iteration is the memory the exit sees. The loop then jumps over the part
  // and the exit edge runs it.
  bool sink_to_exit(fir::Function &func, CFG &cfg, Dominators &dom,
                    const LoopInfo &info) {
    if (info.leaving_nodes.size() != 1 || info.leaving_nodes[0] == info.head) {
      return false;
    }
    const u32 s_id = info.leaving_nodes[0];
    auto s_bb = cfg.bbrs[s_id].bb;
    auto s_term = s_bb->get_terminator();
    if (!s_term->is(fir::InstrType::CondBranchInstr) || !s_bb->args.empty()) {
      return false;
    }
    u16 exit_edge = 0;
    u32 n_exit = 0;
    for (u16 i = 0; i < s_term->bbs.size(); i++) {
      if (!info.contains(cfg.get_bb_id(s_term->bbs[i].bb))) {
        exit_edge = i;
        n_exit++;
      }
    }
    if (n_exit != 1) {
      return false;
    }
    for (auto instr : s_bb->instructions) {
      if (instr != s_term &&
          (instr->pot_modifies_mem() || instr->has_pot_sideeffects() ||
           instr->is_critical())) {
        return false;
      }
    }

    for (auto p_id : info.body_nodes) {
      if (p_id == s_id) {
        continue;
      }
      auto p_bb = cfg.bbrs[p_id].bb;
      auto p_term = p_bb->get_terminator();
      if (!p_term->is(fir::InstrType::BranchInstr) || p_term->bbs.size() != 1) {
        continue;
      }
      auto r0_bb = p_term->bbs[0].bb;
      const u32 r0_id = cfg.get_bb_id(r0_bb);
      if (r0_id == s_id || r0_id == info.head || !info.contains(r0_id)) {
        continue;
      }

      TVec<u8> in_r(cfg.bbrs.size(), 0);
      TVec<u32> region{r0_id};
      in_r[r0_id] = 1;
      bool ok = true;
      for (size_t k = 0; k < region.size() && ok; k++) {
        for (auto succ : cfg.bbrs[region[k]].succ) {
          if (succ == s_id || in_r[succ]) {
            continue;
          }
          if (succ == p_id || succ == info.head || !info.contains(succ)) {
            ok = false;
            break;
          }
          in_r[succ] = 1;
          region.push_back(succ);
        }
      }
      if (!ok) {
        continue;
      }
      for (auto b : region) {
        for (auto pred : cfg.bbrs[b].pred) {
          ok &= in_r[pred] || (b == r0_id && pred == p_id);
        }
      }
      for (auto pred : cfg.bbrs[s_id].pred) {
        ok &= in_r[pred];
      }
      if (!ok) {
        continue;
      }

      for (auto b : region) {
        auto term = cfg.bbrs[b].bb->get_terminator();
        if (!term->is(fir::InstrType::BranchInstr) &&
            !term->is(fir::InstrType::CondBranchInstr)) {
          ok = false;
          break;
        }
        for (auto instr : cfg.bbrs[b].bb->instructions) {
          if (instr == term || is_pure_call(instr)) {
            continue;
          }
          if (instr->pot_modifies_mem() || instr->has_pot_sideeffects() ||
              instr->is_critical() || instr->Volatile || instr->Atomic) {
            ok = false;
          }
        }
      }
      if (!ok) {
        continue;
      }

      auto in_region = [&](fir::ValueR v) {
        if (v.is_instr()) {
          return in_r[cfg.get_bb_id(v.as_instr()->get_parent())] != 0;
        }
        if (v.is_bb_arg()) {
          return in_r[cfg.get_bb_id(v.as_bb_arg()->get_parent())] != 0;
        }
        return false;
      };
      for (auto c : info.body_nodes) {
        if (in_r[c]) {
          continue;
        }
        for (auto instr : cfg.bbrs[c].bb->instructions) {
          for (auto arg : instr->args) {
            ok &= !in_region(arg);
          }
          for (u16 i = 0; i < instr->bbs.size(); i++) {
            if (c == s_id && i == exit_edge) {
              continue;
            }
            for (auto arg : instr->bbs[i].args) {
              ok &= !in_region(arg);
            }
          }
        }
      }
      if (!ok) {
        continue;
      }

      if (!func.attribs.must_progress) {
        for (auto &inner : loops->info) {
          if (!in_r[inner.head]) {
            continue;
          }
          ScalarEvo evo{cfg, inner};
          TripCountAnalysis tc;
          if (!tc.update(cfg, dom, inner, evo, true)) {
            ok = false;
            break;
          }
        }
        if (!ok) {
          continue;
        }
      }

      TVec<fir::ValueR> exit_args{s_term->bbs[exit_edge].args.begin(),
                                  s_term->bbs[exit_edge].args.end()};
      TVec<fir::ValueR> entry_args{p_term->bbs[0].args.begin(),
                                   p_term->bbs[0].args.end()};
      auto e_bb = s_term->bbs[exit_edge].bb;
      for (auto b : region) {
        auto term = cfg.bbrs[b].bb->get_terminator();
        for (u16 i = 0; i < term->bbs.size(); i++) {
          if (term->bbs[i].bb == s_bb) {
            term.replace_bb(i, e_bb, false);
            for (auto a : exit_args) {
              term.add_bb_arg(i, a);
            }
          }
        }
      }
      s_term.replace_bb(exit_edge, r0_bb, false);
      for (auto a : entry_args) {
        s_term.add_bb_arg(exit_edge, a);
      }
      p_term.replace_bb(0, s_bb, false);
      AnalysisManager::drop_memory(func);
      return true;
    }
    return false;
  }

  // returns whether anything was hoisted
  bool apply(fir::Context & /*unused*/, fir::Function &func, CFG &cfg,
             LoopInfo &info) {
    if (sink_to_exit(func, cfg, AnalysisManager::dom(func), info)) {
      // blocks are connected differently now
      split_edges = true;
      return true;
    }
    if (cfg.bbrs[info.head].pred.size() != info.tails.size() + 1) {
      failure({.reason = "TODO: Cant apply licm without a preheader\n",
               .loc = cfg.bbrs[info.head].bb});
      return false;
    }

    fir::BasicBlock pre_header{fir::BasicBlock{fir::BasicBlock::invalid()}};
    for (auto i : cfg.bbrs[info.head].pred) {
      if (std::ranges::find(info.body_nodes, i) == info.body_nodes.end()) {
        ASSERT(!pre_header.is_valid());
        pre_header = cfg.bbrs[i].bb;
        // TODO: break
      }
    }
    if (!pre_header.is_valid()) {
      info.dump();
      // print << cfg.bbrs[info.head].pred.size() << "\n";
      // print << cfg.bbrs[info.head].bb->get_parent() << "\n";
      // print << cfg.bbrs[info.head].pred << "\n";
      ASSERT(false);
      failure({.reason = "TODO: Cant apply licm without a preheader\n",
               .loc = cfg.bbrs[info.head].bb});
      return false;
    }

    // the entry edge gets its own block, so what runs there only runs when
    // the loop is entered
    auto split_entry = [&]() {
      auto header = cfg.bbrs[info.head].bb;
      auto pre_term = pre_header->get_terminator();
      u16 edge = pre_term.get_bb_id(header);
      TVec<fir::ValueR> edge_args{pre_term->bbs[edge].args.begin(),
                                  pre_term->bbs[edge].args.end()};
      fir::Builder b{pre_header};
      auto entry = b.append_bb();
      b.at_end(entry);
      auto br = b.build_branch(header);
      for (auto arg : edge_args) {
        br.add_bb_arg(0, arg);
      }
      pre_term.replace_bb(edge, entry, false);
      split_edges = true;
      return entry;
    };

    // a division that runs on every entry of the loop still must not move in
    // front of a guard
    bool split_edge = false;
    if (pre_header->get_terminator()->is(fir::InstrType::CondBranchInstr) &&
        info.body_nodes.size() == 2 &&
        body_runs_on_entry(cfg, info, pre_header)) {
      bool has_div = false;
      for (auto bb : info.body_nodes) {
        for (auto instr : cfg.bbrs[bb].bb->instructions) {
          has_div |= instr->is(fir::BinaryInstrSubType::IntSDiv) ||
                     instr->is(fir::BinaryInstrSubType::IntUDiv) ||
                     instr->is(fir::BinaryInstrSubType::IntSRem) ||
                     instr->is(fir::BinaryInstrSubType::IntURem);
        }
      }
      if (has_div) {
        pre_header = split_entry();
        split_edge = true;
      }
    }
    split_edges |= split_edge;

    const bool split_before = split_edges;
    const bool hoisted_writes = hoist_writes(
        func, cfg, AnalysisManager::dom(func), info, pre_header, split_entry);
    if (split_edges && !split_before) {
      return true;
    }
    const bool reassociated = reassociate(cfg, info, pre_header);
    if (reassociated) {
      AnalysisManager::drop_memory(func);
    }

    std::deque<fir::Instr, utils::TempAlloc<fir::Instr>> worklist;
    TVec<fir::ValueR> invariant;

    // a memcmp can only be hoisted if nothing in the loop writes memory
    bool loop_writes_mem = false;
    for (auto bb : info.body_nodes) {
      for (auto instr : cfg.bbrs[bb].bb->instructions) {
        loop_writes_mem |= instr->pot_modifies_mem();
      }
    }

    // a direct call to a function that only reads memory, it can leave the
    // loop like a load when nothing in the loop changes what it reads
    auto is_readonly_call = [](fir::Instr instr) {
      if (!instr->is(fir::InstrType::CallInstr) || instr->n_results() != 1) {
        return false;
      }
      auto callee = instr->get_arg(0);
      if (!callee.is_constant() || !callee.as_constant()->is_func()) {
        return false;
      }
      const auto &attribs = callee.as_constant()->as_func()->attribs;
      return attribs.mem_read_only && !attribs.mem_read_none;
    };

    // Reads can fault, so they only leave the loop if they run on every entry
    // anyway: in the header, behind an unconditional edge from the
    // preheader, with nothing before them that has an effect other than a
    // plain store.
    TSet<fir::Instr> runs_on_entry;
    if (pre_header->get_terminator()->is(fir::InstrType::BranchInstr)) {
      for (auto instr : cfg.bbrs[info.head].bb->instructions) {
        if (is_readonly_call(instr)) {
          runs_on_entry.insert(instr);
          // it may not return, then nothing behind it runs on entry
          if (!instr->get_arg(0)
                   .as_constant()
                   ->as_func()
                   ->attribs.must_return) {
            break;
          }
          continue;
        }
        // a plain store does not change whether the code behind it runs, if
        // it faults the program is gone either way
        if (instr->is(fir::InstrType::StoreInstr) && !instr->Volatile &&
            !instr->Atomic) {
          continue;
        }
        if (instr->has_pot_sideeffects() || instr->is_critical()) {
          break;
        }
        runs_on_entry.insert(instr);
      }
    }
    // division traps on a zero divisor (and on INT_MIN / -1), so it only
    // leaves the loop if the divisor is a constant that rules both out or if
    // it runs on every entry anyway
    // with a header and a single body block, the body is the only way on
    const bool body_entered = info.body_nodes.size() == 2 &&
                              body_runs_on_entry(cfg, info, pre_header);
    auto may_trap = [&](fir::Instr instr) {
      using ST = fir::BinaryInstrSubType;
      if (!instr->is(ST::IntSDiv) && !instr->is(ST::IntUDiv) &&
          !instr->is(ST::IntSRem) && !instr->is(ST::IntURem)) {
        return false;
      }
      if (runs_on_entry.contains(instr)) {
        return false;
      }
      if (body_entered) {
        return false;
      }
      auto d = instr->get_arg(1);
      if (!d.is_constant() || !d.as_constant()->is_int()) {
        return true;
      }
      auto v = d.as_constant()->as_int();
      return v == 0 || v == -1;
    };
    TMap<fir::Instr, bool> unchanged_in_loop;
    auto is_hoistable_read = [&](fir::Instr instr) {
      if (instr->Volatile || instr->Atomic) {
        return false;
      }
      if (instr->is(fir::InstrType::LoadInstr)) {
        if (is_constant_memory(instr->get_arg(0),
                               instr->result_type()->get_size())) {
          return true;
        }
        auto [it, fresh] = unchanged_in_loop.try_emplace(instr, false);
        if (fresh) {
          it->second = sees_memory_of_entry(func, info, instr);
        }
        if (!it->second) {
          return false;
        }
        if (is_dereferenceable(instr->get_arg(0),
                               instr->result_type()->get_size())) {
          return true;
        }
      } else if (is_readonly_call(instr)) {
        auto [it, fresh] = unchanged_in_loop.try_emplace(instr, false);
        if (fresh) {
          it->second = sees_memory_of_entry(func, info, instr);
        }
        if (!it->second) {
          return false;
        }
      } else if (loop_writes_mem) {
        return false;
      }
      return runs_on_entry.contains(instr);
    };

    for (auto bb : info.body_nodes) {
      for (auto instr : cfg.bbrs[bb].bb->instructions) {
        const bool ro_call = is_readonly_call(instr);
        if (!ro_call &&
            (instr->pot_modifies_mem() || instr->has_pot_sideeffects() ||
             instr->is_critical())) {
          continue;
        }
        if (ro_call || instr->pot_reads_mem()) {
          const bool is_load = instr->is(fir::InstrType::LoadInstr);
          const bool is_memcmp = instr->is(fir::IntrinsicSubType::Memcmp);
          if ((!is_load && !is_memcmp && !ro_call) ||
              !is_hoistable_read(instr)) {
            continue;
          }
        }
        if (is_cheap_to_rematerialize(instr) || may_trap(instr)) {
          continue;
        }
        worklist.push_back(instr);
      }
    }

    while (!worklist.empty()) {
      auto instr = worklist.front();
      worklist.pop_front();
      const bool ro_call = is_readonly_call(instr);
      if ((!ro_call &&
           (instr->pot_modifies_mem() || instr->has_pot_sideeffects() ||
            instr->is_critical())) ||
          ((ro_call || instr->pot_reads_mem()) && !is_hoistable_read(instr)) ||
          may_trap(instr)) {
        continue;
      }

      bool all_args_are_invariant = true;
      for (auto arg : instr->args) {
        fir::BasicBlock arg_bb{fir::BasicBlock{fir::BasicBlock::invalid()}};
        if (arg.is_instr()) {
          arg_bb = arg.as_instr()->get_parent();
        } else if (arg.is_bb_arg()) {
          arg_bb = arg.as_bb_arg()->get_parent();
        } else if (arg.is_constant()) {
          continue;
        } else {
          UNREACH();
        }
        auto arg_bb_id = cfg.get_bb_id(arg_bb);

        if (std::ranges::find(invariant, arg) == invariant.end() &&
            std::ranges::find(info.body_nodes, arg_bb_id) !=
                info.body_nodes.end()) {
          all_args_are_invariant = false;
          break;
        }
      }
      if (all_args_are_invariant) {
        invariant.push_back(instr.result());
        // TODO: push uses into worklist but only if they are still in teh loop
      }
    }
    if (invariant.empty()) {
      return reassociated || split_edge || hoisted_writes;
    }

    fir::Builder bb{pre_header};
    bb.at_penultimate(pre_header);
    for (auto inv : invariant) {
      auto old = inv.as_instr();
      auto copy = bb.insert_copy(old);
      old->replace_all_uses(copy.result());
    }

    for (auto inv : invariant) {
      inv.as_instr().destroy();
    }
    // the hoisted instructions are new ones, and the cached accesses name the
    // values they replace
    AnalysisManager::drop_memory(func);
    hoist_writes(func, cfg, AnalysisManager::dom(func), info, pre_header,
                 split_entry);
    return true;
  }
};

}  // namespace foptim::optim
