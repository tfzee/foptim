#include "global_sora.hpp"

#include <algorithm>
#include <numeric>

#include "ir/builder.hpp"
#include "ir/global.hpp"
#include "ir/use.hpp"
#include "optim/analysis/analysis_manager.hpp"
#include "optim/analysis/dominators.hpp"
#include "optim/analysis/loop_analysis.hpp"
#include "optim/analysis/mem/global_escape.hpp"
#include "optim/analysis/mem/mem_access.hpp"
#include "utils/map.hpp"
#include "utils/set.hpp"

namespace foptim::optim {
namespace {

constexpr bool DebugGlobalSORA = false;

i64 floor_div(i64 a, i64 b) {
  i64 q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) {
    q--;
  }
  return q;
}

struct Access {
  fir::Instr instr;
  u64 size = 0;
  i64 slot_off = 0;
};

struct Cmp {
  fir::Instr instr;
  i64 ra = 0;
  i64 rb = 0;
};

struct Edge {
  fir::Instr term;
  u16 edge = 0;
  u16 pos = 0;
};

struct ArgInfo {
  fir::BBArgument arg;
  fir::BasicBlock bb;
  u16 pos = 0;
  TVec<Edge> edges;
  std::optional<i64> res;
};

struct Piece {
  i64 lo = 0;
  i64 hi = 0;
  bool written = false;
};

class Splitter {
  fir::Context &ctx;
  AnalysisManager &analyMan;
  fir::Global g;
  fir::ValueR addr;

  TVec<Access> accs;
  TVec<Cmp> cmps;
  TVec<ArgInfo> args;
  TMap<fir::ValueR, u32> arg_idx;
  i64 S = 0;
  i64 N = 0;
  TVec<Piece> pieces;
  TVec<fir::Global> pglobs;
  // [arg][piece]
  TVec<TVec<fir::ValueR>> new_args;

  bool fail(int line) const {
    if (DebugGlobalSORA) {
      fmt::println(stderr, "GlobalSORA {} fail at line {}", g->name.c_str(),
                   line);
    }
    return false;
  }

  [[nodiscard]] bool is_root(fir::ValueR v) const {
    return v.is_constant() && v.as_constant()->is_global() &&
           v.as_constant()->as_global() == g;
  }

  // walks the uses of the address, false if anything but loads, stores, plain
  // pointer arithmetic and block arguments carrying it on shows up
  bool collect() {
    TSet<fir::ValueR> derived;
    TVec<fir::ValueR> work{addr};
    derived.insert(addr);
    while (!work.empty()) {
      auto v = work.back();
      work.pop_back();
      for (const auto &use : *std::as_const(v).get_uses()) {
        if (use.type == fir::UseType::BBArg) {
          const auto &target = use.user->bbs[use.argId];
          if (!(target.args[use.bbArgId] == v)) {
            continue;
          }
          fir::ValueR a{target.bb->args[use.bbArgId]};
          if (derived.insert(a).second) {
            arg_idx[a] = static_cast<u32>(args.size());
            args.push_back({.arg = target.bb->args[use.bbArgId],
                            .bb = target.bb,
                            .pos = use.bbArgId,
                            .edges = {},
                            .res = std::nullopt});
            work.push_back(a);
          }
          continue;
        }
        if (use.type != fir::UseType::NormalArg) {
          return fail(__LINE__);
        }
        auto user = use.user;
        if (!(user->args[use.argId] == v)) {
          continue;
        }
        if (user->is(fir::InstrType::LoadInstr) ||
            user->is(fir::InstrType::StoreInstr)) {
          if (use.argId != 0 || user->Volatile || user->Atomic) {
            return fail(__LINE__);
          }
          const u64 size = user->is(fir::InstrType::LoadInstr)
                               ? user->result_type()->get_size()
                               : user->args[1].get_type()->get_size();
          accs.push_back({.instr = user, .size = size});
        } else if (user->is(fir::InstrType::ICmp)) {
          if (std::ranges::none_of(
                  cmps, [&](const Cmp &c) { return c.instr == user; })) {
            cmps.push_back({.instr = user});
          }
        } else if (user->is(fir::BinaryInstrSubType::PtrAdd) &&
                   use.argId == 0) {
          fir::ValueR r = user.result();
          if (derived.insert(r).second) {
            work.push_back(r);
          }
        } else {
          return fail(__LINE__);
        }
      }
    }
    // every edge into a block argument has to carry the address
    for (auto &a : args) {
      for (const auto &use : a.bb->get_uses()) {
        if (use.type != fir::UseType::BB) {
          return fail(__LINE__);
        }
        const auto &edge = use.user->bbs[use.argId];
        if (a.pos >= edge.args.size() || !derived.contains(edge.args[a.pos])) {
          return fail(__LINE__);
        }
        a.edges.push_back({.term = use.user, .edge = use.argId, .pos = a.pos});
      }
      if (a.edges.empty()) {
        return fail(__LINE__);
      }
    }
    return true;
  }

  struct Base {
    bool ok = false;
    i64 arg = -1;
  };
  Base base_of(const PtrShape &sh) const {
    if (is_root(sh.base)) {
      return {.ok = true, .arg = -1};
    }
    if (sh.base.is_bb_arg()) {
      auto it = arg_idx.find(sh.base);
      if (it != arg_idx.end()) {
        return {.ok = true, .arg = it->second};
      }
    }
    return {};
  }

  struct FuncLoops {
    CFG *cfg = nullptr;
    Dominators *dom = nullptr;
    std::unique_ptr<LoopInfoAnalysis> linfo;
  };
  TMap<fir::Function *, FuncLoops> func_loops;
  TMap<fir::ValueR, std::optional<std::pair<i64, i64>>> idx_range;

  // an upper bound of a recurrence in the block def_id from a compare of
  // another recurrence with the same step that has to hold to get there
  static std::optional<i128> guard_upper(CFG &cfg, Dominators &dom,
                                         LoopInfo &loop, ScalarEvo &evo,
                                         u32 def_id, i128 start, i128 step) {
    using ST = fir::ICmpInstrSubType;
    u32 cur = def_id;
    while (true) {
      const u32 d = dom.idom(cur);
      if (d == cur || !loop.contains(d)) {
        return std::nullopt;
      }
      auto term = cfg.bbrs[d].bb->get_terminator();
      if (term->is(fir::InstrType::CondBranchInstr) &&
          term->get_arg(0).is_instr() &&
          term->get_arg(0).as_instr()->is(fir::InstrType::ICmp)) {
        auto cmp = term->get_arg(0).as_instr();
        auto x = cmp->get_arg(0);
        auto k = cmp->get_arg(1);
        for (u16 edge = 0;
             edge < 2 && k.is_constant() && k.as_constant()->is_int(); edge++) {
          const u32 target = cfg.get_bb_id(term->bbs[edge].bb);
          if (!dom.dominates(target, def_id) ||
              cfg.bbrs[target].pred.size() != 1) {
            continue;
          }
          // the compare as `x < k` or `x <= k` on this edge
          bool strict = false;
          bool ok = false;
          const bool t = edge == 0;
          if ((t && cmp->is(ST::SLT)) || (t && cmp->is(ST::ULT)) ||
              (!t && cmp->is(ST::SGE)) || (!t && cmp->is(ST::UGE))) {
            strict = true;
            ok = true;
          } else if ((t && cmp->is(ST::SLE)) || (t && cmp->is(ST::ULE)) ||
                     (!t && cmp->is(ST::SGT)) || (!t && cmp->is(ST::UGT))) {
            ok = true;
          }
          if (!ok) {
            continue;
          }
          const auto xr = evo.get(x);
          if (!evo.is_const_addrec(xr) ||
              evo.expr(evo.expr(xr).b).cval_i() != step) {
            continue;
          }
          const i128 xs = evo.expr(evo.expr(xr).a).cval_i();
          const i128 kv = k.as_constant()->as_int();
          const i128 bound = (strict ? kv - 1 : kv) + (start - xs);
          return bound >= start ? std::optional<i128>{bound} : std::nullopt;
        }
      }
      cur = d;
    }
  }

  // the smallest and largest value an index takes, when it is a counter of a
  // loop with a constant trip count
  std::optional<std::pair<i64, i64>> range_of(fir::ValueR idx,
                                              fir::Function *func) {
    auto it = idx_range.find(idx);
    if (it != idx_range.end()) {
      return it->second;
    }
    std::optional<std::pair<i64, i64>> res;
    fir::BasicBlock def{fir::BasicBlock::invalid()};
    if (idx.is_instr()) {
      def = idx.as_instr()->get_parent();
    } else if (idx.is_bb_arg()) {
      def = idx.as_bb_arg()->get_parent();
    }
    if (def.is_valid()) {
      auto &fl = func_loops[func];
      if (fl.cfg == nullptr) {
        fl.cfg = &AnalysisManager::cfg(*func);
        fl.dom = &AnalysisManager::dom(*func);
        fl.linfo = std::make_unique<LoopInfoAnalysis>(*fl.dom);
      }
      const u32 def_id = fl.cfg->get_bb_id(def);
      for (auto &loop : fl.linfo->info) {
        if (!loop.contains(def_id)) {
          continue;
        }
        ScalarEvo evo{*fl.cfg, loop};
        bool widened = false;
        auto inner = idx;
        while (inner.is_instr() &&
               (inner.as_instr()->is(fir::InstrType::SExt) ||
                inner.as_instr()->is(fir::InstrType::ZExt))) {
          inner = inner.as_instr()->get_arg(0);
          widened = true;
        }
        auto rec = evo.get(inner);
        if (!evo.is_const_addrec(rec)) {
          continue;
        }
        const i128 start = evo.expr(evo.expr(rec).a).cval_i();
        const i128 step = evo.expr(evo.expr(rec).b).cval_i();
        std::optional<i128> last;
        TripCountAnalysis tc;
        if (tc.update(*fl.cfg, *fl.dom, loop, evo, true, nullptr, false,
                      true) &&
            tc.const_exit_iter) {
          last = start + step * *tc.const_exit_iter;
        } else if (step > 0) {
          last = guard_upper(*fl.cfg, *fl.dom, loop, evo, def_id, start, step);
        }
        if (!last) {
          continue;
        }
        const i128 lo = std::min(start, *last);
        const i128 hi = std::max(start, *last);
        if (lo < -(1 << 30) || hi > (1 << 30)) {
          continue;
        }
        // an extension of a narrow counter only keeps the values while they
        // are not negative and fit the narrow signed type
        if (widened && (lo < 0 || hi >= (static_cast<i128>(1)
                                         << (evo.expr(rec).bw - 1)))) {
          continue;
        }
        res = std::pair<i64, i64>{static_cast<i64>(lo), static_cast<i64>(hi)};
        break;
      }
    }
    idx_range[idx] = res;
    return res;
  }

  // the part of the offset that the indices of small scale add, nullopt if
  // one of them is not bounded
  std::optional<std::pair<i64, i64>> small_extent(const PtrShape &sh) const {
    i64 tmin = 0;
    i64 tmax = 0;
    for (const auto &t : sh.terms()) {
      if (t.scale % S == 0) {
        continue;
      }
      auto it = idx_range.find(t.index);
      if (it == idx_range.end() || !it->second) {
        return std::nullopt;
      }
      const i64 x = t.scale * it->second->first;
      const i64 y = t.scale * it->second->second;
      tmin += std::min(x, y);
      tmax += std::max(x, y);
    }
    return std::pair<i64, i64>{tmin, tmax};
  }

  bool analyse(TVec<std::pair<i64, i64>> &ranges) {
    // scales of indices that are not bounded have to be records strides
    i64 unbounded = 0;
    i64 bounded_max = 0;
    auto scan = [&](const PtrShape &sh, fir::Function *func) {
      for (const auto &t : sh.terms()) {
        const i64 sc = t.scale < 0 ? -t.scale : t.scale;
        if (range_of(t.index, func)) {
          bounded_max = std::max(bounded_max, sc);
        } else {
          unbounded = std::gcd(unbounded, sc);
        }
      }
    };
    TVec<PtrShape> acc_shapes;
    for (auto &a : accs) {
      acc_shapes.push_back(decompose_ptr(a.instr->args[0]));
      scan(acc_shapes.back(), a.instr->get_parent()->get_parent().func);
      if (!base_of(acc_shapes.back()).ok) {
        return fail(__LINE__);
      }
    }
    TVec<TVec<PtrShape>> edge_shapes(args.size());
    for (u32 i = 0; i < args.size(); i++) {
      for (auto &e : args[i].edges) {
        edge_shapes[i].push_back(
            decompose_ptr(e.term->bbs[e.edge].args[e.pos]));
        const auto &sh = edge_shapes[i].back();
        scan(sh, e.term->get_parent()->get_parent().func);
        auto b = base_of(sh);
        if (!b.ok) {
          return fail(__LINE__);
        }
        if (b.arg == static_cast<i64>(i)) {
          unbounded =
              std::gcd(unbounded, sh.offset < 0 ? -sh.offset : sh.offset);
        }
      }
    }
    S = unbounded != 0
            ? unbounded
            : (bounded_max != 0 ? bounded_max : static_cast<i64>(g->n_bytes));
    if (S <= 0 || S > (1 << 20)) {
      return fail(__LINE__);
    }
    N = (static_cast<i64>(g->n_bytes) + S - 1) / S;

    // residues of the block arguments
    bool changed = true;
    while (changed) {
      changed = false;
      for (u32 i = 0; i < args.size(); i++) {
        if (args[i].res) {
          continue;
        }
        for (const auto &sh : edge_shapes[i]) {
          auto b = base_of(sh);
          i64 rb = 0;
          if (b.arg >= 0) {
            if (!args[static_cast<size_t>(b.arg)].res) {
              continue;
            }
            rb = *args[static_cast<size_t>(b.arg)].res;
          }
          args[i].res = ((rb + sh.offset) % S + S) % S;
          changed = true;
          break;
        }
      }
    }
    auto residue = [&](const PtrShape &sh) {
      auto b = base_of(sh);
      i64 rb = b.arg >= 0 ? *args[static_cast<size_t>(b.arg)].res : 0;
      return rb + sh.offset;
    };
    for (u32 i = 0; i < args.size(); i++) {
      if (!args[i].res) {
        return fail(__LINE__);
      }
      for (const auto &sh : edge_shapes[i]) {
        auto b = base_of(sh);
        if (b.arg >= 0 && !args[static_cast<size_t>(b.arg)].res) {
          return fail(__LINE__);
        }
        if (((residue(sh) - *args[i].res) % S) != 0) {
          return fail(__LINE__);
        }
        for (const auto &t : sh.terms()) {
          if (t.scale % S != 0) {
            return fail(__LINE__);
          }
        }
      }
    }
    for (size_t i = 0; i < accs.size(); i++) {
      const auto &sh = acc_shapes[i];
      const auto ext = small_extent(sh);
      if (!ext) {
        return fail(__LINE__);
      }
      const i64 r = residue(sh);
      const i64 s0 = floor_div(r + ext->first, S);
      const i64 lo = r + ext->first - s0 * S;
      const i64 hi = r + ext->second + static_cast<i64>(accs[i].size) - s0 * S;
      if (hi > S) {
        return fail(__LINE__);
      }
      accs[i].slot_off = lo;
      ranges.emplace_back(lo, hi);
    }
    // both sides of an address compare have to be addresses of the global,
    // the order of two of them is the order of the record, then the offset in
    // it
    for (auto &c : cmps) {
      const auto a = decompose_ptr(c.instr->args[0]);
      const auto b = decompose_ptr(c.instr->args[1]);
      if (!base_of(a).ok || !base_of(b).ok) {
        return fail(__LINE__);
      }
      for (const auto *sh : {&a, &b}) {
        for (const auto &t : sh->terms()) {
          if (t.scale % S != 0) {
            return fail(__LINE__);
          }
        }
      }
      c.ra = ((residue(a) % S) + S) % S;
      c.rb = ((residue(b) % S) + S) % S;
    }
    return true;
  }

  [[nodiscard]] u32 piece_of(i64 rm) const {
    for (u32 i = 0; i < pieces.size(); i++) {
      if (rm >= pieces[i].lo && rm < pieces[i].hi) {
        return i;
      }
    }
    UNREACH();
  }

  fir::ValueR cint(i64 v) {
    return fir::ValueR{ctx->get_constant_int(static_cast<i128>(v), 64)};
  }

  // the pointer to the same element of piece f, built in front of the builder
  fir::ValueR mirror(fir::Builder &b, fir::ValueR x, u32 f,
                     bool at_start = false) {
    const auto sh = decompose_ptr(x);
    const auto base = base_of(sh);
    const i64 e = pieces[f].hi - pieces[f].lo;
    fir::ValueR ptr;
    i64 rb = 0;
    i64 pre = 0;
    if (base.arg < 0) {
      ptr = fir::ValueR{ctx->get_constant_value(pglobs[f])};
      pre = -pieces[f].lo;
    } else {
      ptr = new_args[static_cast<size_t>(base.arg)][f];
      rb = *args[static_cast<size_t>(base.arg)].res;
    }
    const i64 r = rb + sh.offset;
    const auto ext = small_extent(sh);
    const i64 s = floor_div(r + ext->first, S);
    const i64 rm = r - s * S;
    const i64 delta = s * e + (at_start ? pieces[f].lo : rm) - rb + pre;
    if (delta != 0) {
      ptr = b.build_ptr_add(ptr, cint(delta));
    }
    for (const auto &t : sh.terms()) {
      const i64 ns = t.scale % S == 0 ? t.scale / S * e : t.scale;
      auto idx = t.index;
      if (ns != 1) {
        idx = b.build_int_mul(idx, cint(ns));
      }
      ptr = b.build_ptr_add(ptr, idx);
    }
    return ptr;
  }

 public:
  Splitter(fir::Context &ctx, AnalysisManager &analyMan, fir::Global g)
      : ctx(ctx),
        analyMan(analyMan),
        g(g),
        addr(fir::ValueR{ctx->get_constant_value(g)}) {}

  bool run() {
    if (!collect() || accs.empty()) {
      return fail(__LINE__);
    }
    TVec<std::pair<i64, i64>> ranges;
    if (!analyse(ranges)) {
      return fail(__LINE__);
    }
    std::ranges::sort(ranges);
    for (auto [lo, hi] : ranges) {
      if (!pieces.empty() && lo < pieces.back().hi) {
        pieces.back().hi = std::max(pieces.back().hi, hi);
      } else {
        pieces.push_back({.lo = lo, .hi = hi, .written = false});
      }
    }
    if (pieces.size() == 1 && pieces[0].hi - pieces[0].lo == S) {
      return fail(__LINE__);
    }
    if (pieces.size() > 64) {
      return fail(__LINE__);
    }
    for (size_t i = 0; i < accs.size(); i++) {
      auto &p = pieces[piece_of(accs[i].slot_off)];
      p.written |= accs[i].instr->is(fir::InstrType::StoreInstr);
    }

    for (auto &p : pieces) {
      const i64 e = p.hi - p.lo;
      IRString name;
      fmt::format_to(std::back_inserter(name), "{}.sora{}", g->name.c_str(),
                     p.lo);
      pglobs.push_back(
          ctx->insert_global(std::move(name), static_cast<size_t>(N * e)));
      auto ng = pglobs.back();
      ng->linkage = fir::Linkage::Internal;
      ng->min_align = std::max<u32>(g->min_align, 16);
      ng->is_constant = !p.written;
      ng->init_value = foptim::utils::IRAlloc<uint8_t>{}.allocate(
          static_cast<size_t>(N * e));
      std::memset(ng->init_value, 0, static_cast<size_t>(N * e));
      for (i64 t = 0; t < N; t++) {
        for (i64 k = 0; k < e; k++) {
          const i64 src = t * S + p.lo + k;
          if (src < static_cast<i64>(g->n_bytes)) {
            ng->init_value[t * e + k] = g->init_value[src];
          }
        }
      }
      analyMan.touched_global(ng);
    }

    new_args.assign(args.size(), TVec<fir::ValueR>(pieces.size()));
    TVec<TVec<u8>> need(args.size(), TVec<u8>(pieces.size(), 0));
    TVec<std::pair<u32, u32>> todo;
    auto want = [&](i64 a, u32 f) {
      if (a >= 0 && !need[static_cast<size_t>(a)][f]) {
        need[static_cast<size_t>(a)][f] = 1;
        todo.emplace_back(static_cast<u32>(a), f);
      }
    };
    for (auto &a : accs) {
      want(base_of(decompose_ptr(a.instr->args[0])).arg, piece_of(a.slot_off));
    }
    // a compare goes to the first field its pointers already have, else to 0
    TVec<u32> cmp_piece;
    for (auto &c : cmps) {
      i64 ba[2];
      for (int k = 0; k < 2; k++) {
        ba[k] = base_of(decompose_ptr(c.instr->args[k])).arg;
      }
      u32 pick = 0;
      for (u32 f = 0; f < pieces.size(); f++) {
        bool all = true;
        for (auto a : ba) {
          all &= a < 0 || need[static_cast<size_t>(a)][f];
        }
        if (all) {
          pick = f;
          break;
        }
      }
      cmp_piece.push_back(pick);
      want(ba[0], pick);
      want(ba[1], pick);
    }
    while (!todo.empty()) {
      auto [a, f] = todo.back();
      todo.pop_back();
      for (auto &e : args[a].edges) {
        want(base_of(decompose_ptr(e.term->bbs[e.edge].args[e.pos])).arg, f);
      }
    }
    const auto ptr_ty = ctx->get_ptr_type();
    TVec<std::pair<u32, u32>> created;
    for (u32 a = 0; a < args.size(); a++) {
      for (u32 f = 0; f < pieces.size(); f++) {
        if (need[a][f]) {
          new_args[a][f] = fir::ValueR{args[a].bb.add_arg(
              ctx->storage.insert_bb_arg(args[a].bb, ptr_ty))};
          created.emplace_back(a, f);
        }
      }
    }
    TSet<fir::Function *> touched;
    // fill the edges block by block in the order the arguments were added
    for (auto [a, f] : created) {
      for (auto &e : args[a].edges) {
        fir::Builder b{e.term};
        auto v = mirror(b, e.term->bbs[e.edge].args[e.pos], f);
        e.term.add_bb_arg(e.edge, v);
        touched.insert(e.term->get_parent()->get_parent().func);
      }
    }
    for (auto &a : accs) {
      fir::Builder b{a.instr};
      auto p = mirror(b, a.instr->args[0], piece_of(a.slot_off));
      a.instr.replace_arg(0, p);
      touched.insert(a.instr->get_parent()->get_parent().func);
    }
    for (size_t i = 0; i < cmps.size(); i++) {
      auto &c = cmps[i];
      using T = fir::ICmpInstrSubType;
      auto pred = static_cast<T>(c.instr->subtype);
      const bool lt = c.ra < c.rb;
      const bool le = c.ra <= c.rb;
      const bool gt = c.ra > c.rb;
      const bool ge = c.ra >= c.rb;
      T np = pred;
      std::optional<bool> constant;
      switch (pred) {
        case T::ULT:
          np = lt ? T::ULE : T::ULT;
          break;
        case T::SLT:
          np = lt ? T::SLE : T::SLT;
          break;
        case T::ULE:
          np = le ? T::ULE : T::ULT;
          break;
        case T::SLE:
          np = le ? T::SLE : T::SLT;
          break;
        case T::UGT:
          np = gt ? T::UGE : T::UGT;
          break;
        case T::SGT:
          np = gt ? T::SGE : T::SGT;
          break;
        case T::UGE:
          np = ge ? T::UGE : T::UGT;
          break;
        case T::SGE:
          np = ge ? T::SGE : T::SGT;
          break;
        case T::EQ:
          if (c.ra != c.rb) {
            constant = false;
          }
          break;
        case T::NE:
          if (c.ra != c.rb) {
            constant = true;
          }
          break;
        default:
          UNREACH();
      }
      touched.insert(c.instr->get_parent()->get_parent().func);
      if (constant) {
        c.instr->replace_all_uses(
            fir::ValueR{ctx->get_constant_int(*constant ? 1 : 0, 1)});
        c.instr.destroy();
        continue;
      }
      fir::Builder b{c.instr};
      auto x = mirror(b, c.instr->args[0], cmp_piece[i], true);
      auto y = mirror(b, c.instr->args[1], cmp_piece[i], true);
      c.instr.replace_arg(0, x);
      c.instr.replace_arg(1, y);
      c.instr->subtype = static_cast<u16>(np);
    }
    for (auto *f : touched) {
      analyMan.touched_body(*f);
    }
    analyMan.touched_global(g);
    return true;
  }
};

}  // namespace

PreservedAnalysis GlobalSORA::apply(fir::Context &ctx, JobSheduler * /*shed*/,
                                    AnalysisManager &analyMan) {
  ZoneScopedNC("GlobalSORA", COLOR_OPTIMF);
  update_private_globals(ctx, analyMan);
  TVec<fir::Global> cands;
  auto *slab = ctx->storage.storage_global._slot_start.load();
  while (slab != nullptr) {
    for (auto &slot : slab->data) {
      if (!slot.is_used()) {
        continue;
      }
#if SLOT_CHECK_LEVEL >= 2
      auto sref = utils::SRef<std::unique_ptr<fir::GlobalData>>{
          const_cast<utils::Slot<std::unique_ptr<fir::GlobalData>> *>(&slot),
          slot.generation()};
#else
      auto sref = utils::SRef<std::unique_ptr<fir::GlobalData>>{
          const_cast<utils::Slot<std::unique_ptr<fir::GlobalData>> *>(&slot),
          0};
#endif
      fir::Global g{std::move(sref)};
      if (g->addr_private && g->linkage == fir::Linkage::Internal &&
          !g->is_constant && !g->is_thread_local && !g->has_alias &&
          g->init_value != nullptr && g->reloc_info.empty() && g->n_bytes > 0) {
        cands.push_back(g);
      }
    }
    slab = slab->next;
  }
  bool any = false;
  for (auto g : cands) {
    Splitter s{ctx, analyMan, g};
    any |= s.run();
  }
  if (any) {
    update_private_globals(ctx, analyMan);
  }
  return PreservedAnalysis::all();
}

}  // namespace foptim::optim
