#include <fmt/base.h>

#include <string_view>
#include <third_party/toml.hpp>

#include "compiler_config.hpp"
#include "optim/cost_model/print_cost_model.hpp"
#include "optim/func_passes/cmp_known_val_prop.hpp"
#include "optim/func_passes/constant_loop_eval.hpp"
#include "optim/func_passes/constraint_prop.hpp"
#include "optim/func_passes/dce.hpp"
#include "optim/func_passes/dse.hpp"
#include "optim/func_passes/early_sheduler.hpp"
#include "optim/func_passes/inst_fold.hpp"
#include "optim/func_passes/inst_simplify.hpp"
#include "optim/func_passes/intrin_conv.hpp"
#include "optim/func_passes/intrin_expand.hpp"
#include "optim/func_passes/lut_match.hpp"
#include "optim/func_passes/switch_lower.hpp"
#include "optim/func_passes/intrin_simplify.hpp"
#include "optim/func_passes/legalize_vecs.hpp"
#include "optim/func_passes/licm.hpp"
#include "optim/func_passes/llvm_intrin_lowering.hpp"
#include "optim/func_passes/flag_annotator.hpp"
#include "optim/func_passes/narrow_ints.hpp"
#include "optim/func_passes/widen_accum.hpp"
#include "optim/func_passes/widen_iv.hpp"
#include "optim/func_passes/split_cond_branch.hpp"
#include "optim/func_passes/loop_hoist.hpp"
#include "optim/func_passes/loop_rotate.hpp"
#include "optim/func_passes/loop_simplify.hpp"
#include "optim/func_passes/loop_unroll.hpp"
#include "optim/func_passes/loop_unswitch.hpp"
#include "optim/func_passes/lvn.hpp"
#include "optim/func_passes/mem2reg.hpp"
#include "optim/func_passes/merge_alloca.hpp"
#include "optim/func_passes/print.hpp"
#include "optim/func_passes/sccp.hpp"
#include "optim/func_passes/simplify_cfg.hpp"
#include "optim/func_passes/sora.hpp"
#include "optim/func_passes/stack_known_bits.hpp"
#include "optim/func_passes/tail_rec_elim.hpp"
#include "optim/func_passes/vectorizer/vectorizer.hpp"
#include "optim/func_passes/verify_pass.hpp"
#include "optim/function_pass.hpp"
#include "optim/module_pass.hpp"
#include "optim/module_passes/IPCP.hpp"
#include "optim/module_passes/arg_promotion.hpp"
#include "optim/module_passes/func_property_annotator.hpp"
#include "optim/module_passes/function_dedup.hpp"
#include "optim/module_passes/global_dce.hpp"
#include "optim/module_passes/global_sora.hpp"
#include "optim/module_passes/global_promotion.hpp"
#include "optim/module_passes/inline.hpp"
#include "optim/module_passes/legalize_ints.hpp"
#include "optim/module_passes/partial_inline_split.hpp"
#include "optim/module_passes/print_module.hpp"
#include "utils/arena.hpp"

namespace foptim::conf {

template <typename T>
concept has_construct_module_pass_func = requires {
  {
    std::declval<T>().construct_module_pass(std::declval<typename T::Pass &>())
  } -> std::same_as<void>;
};
template <typename T>
concept has_construct_function_pass_func = requires {
  {
    std::declval<T>().construct_function_pass(
        std::declval<typename T::Pass &>())
  } -> std::same_as<void>;
};

template <class T>
struct ModulePassConf : public PassConfig {
 private:
  ModulePassConf() = default;

 public:
  [[nodiscard]] PassConfig *clone() const final {
    return new T(static_cast<const T &>(*this));
  }
  [[nodiscard]] std::string_view get_name() const final {
    if (override_name.empty()) {
      return T::BaseName;
    }
    return override_name;
  }
  [[nodiscard]] PassType pass_type() const final {
    return PassType::FIR_Module;
  }
  bool _pass_parse(void *arg) final {
    return (static_cast<T *>(this))
        ->pass_parse(*static_cast<toml::table *>(arg));
  }
  optim::ModulePass *_construct_module_pass() override {
    static_assert(
        std::is_convertible_v<typename T::Pass *, optim::ModulePass *>,
        "The pass must inherit from module pass from public");
    static_assert(has_construct_module_pass_func<T>,
                  "When inheriting from ModulePassConfig you gotta implement "
                  "the construct_module_pass function");
    auto *alloc = utils::IRAlloc<typename T::Pass>{}.allocate(1);
    new (alloc) T::Pass{};
    (static_cast<T *>(this))->construct_module_pass(*alloc);
    return static_cast<optim::ModulePass *>(alloc);
  };
  friend T;
};

template <class T>
struct FunctionPassConf : public PassConfig {
 private:
  FunctionPassConf() = default;

 public:
  [[nodiscard]] PassConfig *clone() const final {
    return new T(static_cast<const T &>(*this));
  }
  [[nodiscard]] std::string_view get_name() const final {
    if (override_name.empty()) {
      return T::BaseName;
    }
    return override_name;
  }
  [[nodiscard]] PassType pass_type() const final {
    return PassType::FIR_Function;
  }
  [[nodiscard]] bool interprocedural_read() const final {
    if constexpr (requires { T::Pass::InterproceduralRead; }) {
      return T::Pass::InterproceduralRead;
    }
    return false;
  }
  bool _pass_parse(void *arg) final {
    return (static_cast<T *>(this))
        ->pass_parse(*static_cast<toml::table *>(arg));
  }
  optim::FunctionPass *_construct_function_pass() override {
    static_assert(
        std::is_convertible_v<typename T::Pass *, optim::FunctionPass *>,
        "The pass must inherit from module pass with public visibility");
    static_assert(has_construct_function_pass_func<T>,
                  "When inheriting from FunctionPassConfig you gotta implement "
                  "the construct_function_pass function");
    auto *alloc = utils::IRAlloc<typename T::Pass>{}.allocate(1);
    new (alloc) T::Pass{};
    (static_cast<T *>(this))->construct_function_pass(*alloc);
    return static_cast<optim::FunctionPass *>(alloc);
  };
  friend T;
};

struct PrintFuncConf : public FunctionPassConf<PrintFuncConf>,
                       optim::PrintFunc::Config {
  static constexpr const char *BaseName = "PrintFunc";
  using Pass = optim::PrintFunc;
  [[nodiscard]] bool can_skip_when_clean() const override { return false; }
  bool pass_parse(toml::table &tbl) {
    auto view = tbl["name_matching"].value_or<std::string_view>("");
    if (!view.empty()) {
      name_match = view;
    }
    return true;
  }

  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};

struct EarlyShedulerConf : public FunctionPassConf<EarlyShedulerConf>,
                           optim::EarlySheduler::Config {
  static constexpr const char *BaseName = "EarlySheduler";
  using Pass = optim::EarlySheduler;
  bool pass_parse(toml::table & /*tbl*/) { return true; }

  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};
struct DSEConf : public FunctionPassConf<DSEConf>, optim::DSE::Config {
  static constexpr const char *BaseName = "DSE";
  using Pass = optim::DSE;
  bool pass_parse(toml::table & /*tbl*/) { return true; }

  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};

struct VerifyFuncConf : public FunctionPassConf<VerifyFuncConf> {
  static constexpr const char *BaseName = "VerifyFunc";
  using Pass = optim::VerifyFunc;
  [[nodiscard]] bool can_skip_when_clean() const override { return false; }
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct DCEConf : public FunctionPassConf<DCEConf> {
  static constexpr const char *BaseName = "DCE";
  using Pass = optim::DCE;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LLVMIntrinsicLoweringConf
    : public FunctionPassConf<LLVMIntrinsicLoweringConf> {
  static constexpr const char *BaseName = "LLVMIntrinsicLowering";
  using Pass = optim::LLVMInstrinsicLowering;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SORAConf : public FunctionPassConf<SORAConf> {
  static constexpr const char *BaseName = "SORA";
  using Pass = optim::SORA;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct Mem2RegConf : public FunctionPassConf<Mem2RegConf> {
  static constexpr const char *BaseName = "Mem2Reg";
  using Pass = optim::Mem2Reg;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct IntrinSimplifyConf : public FunctionPassConf<IntrinSimplifyConf> {
  static constexpr const char *BaseName = "IntrinSimplify";
  using Pass = optim::IntrinSimplify;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct InstFoldConf : public FunctionPassConf<InstFoldConf> {
  static constexpr const char *BaseName = "InstFold";
  using Pass = optim::InstFoldPass;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct InstSimplifyConf : public FunctionPassConf<InstSimplifyConf> {
  static constexpr const char *BaseName = "InstSimplify";
  using Pass = optim::InstSimplify;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SimplifyCFGConf : public FunctionPassConf<SimplifyCFGConf> {
  static constexpr const char *BaseName = "SimplifyCFG";
  using Pass = optim::SimplifyCFG;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LVNConf : public FunctionPassConf<LVNConf> {
  static constexpr const char *BaseName = "LVN";
  using Pass = optim::LVN;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct ConstraintPropConf : public FunctionPassConf<ConstraintPropConf> {
  static constexpr const char *BaseName = "ConstraintProp";
  using Pass = optim::ConstraintProp;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct CmpKnownValPropConf : public FunctionPassConf<CmpKnownValPropConf> {
  static constexpr const char *BaseName = "CmpKnownValProp";
  using Pass = optim::CmpKnownValProp;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct TailRecElimConf : public FunctionPassConf<TailRecElimConf> {
  static constexpr const char *BaseName = "TailRecElim";
  using Pass = optim::TailRecElim;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct PrintAnalysisConf : public ModulePassConf<PrintAnalysisConf>,
                           optim::PrintAnalysis::Config {
  static constexpr const char *BaseName = "PrintAnalysis";
  using Pass = optim::PrintAnalysis;
  // show = ["memssa", "alias"] or show = "memssa,alias"
  bool pass_parse(toml::table &tbl) {
    const auto add = [](std::string_view name, u8 &mask) {
      if (name == "memssa") {
        mask |= Pass::MemSSA;
      } else if (name == "alias") {
        mask |= Pass::Alias;
      } else if (name == "provenance") {
        mask |= Pass::Provenance;
      } else if (name == "accesses") {
        mask |= Pass::Accesses;
      } else if (name == "loop_alias") {
        mask |= Pass::LoopAlias;
      } else {
        fmt::println(stderr,
                     "PrintAnalysis: unknown analysis '{}' (memssa, alias, "
                     "provenance, accesses, loop_alias)",
                     name);
        return false;
      }
      return true;
    };
    for (auto &&[key, value] : tbl) {
      if (key.str() != "show" && key.str() != "extends") {
        fmt::println(stderr, "PrintAnalysis: unknown option '{}'", key.str());
        return false;
      }
    }
    u8 mask = 0;
    if (auto *arr = tbl["show"].as_array()) {
      for (auto &&el : *arr) {
        if (!add(el.value_or<std::string_view>(""), mask)) {
          return false;
        }
      }
    } else if (auto str = tbl["show"].value<std::string_view>()) {
      std::string_view rest = *str;
      while (!rest.empty()) {
        const auto comma = rest.find(',');
        if (!add(rest.substr(0, comma), mask)) {
          return false;
        }
        rest = comma == std::string_view::npos ? "" : rest.substr(comma + 1);
      }
    }
    if (tbl.contains("show")) {
      show = mask;
    }
    return true;
  }
  void construct_module_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};
struct PrintCostModelConf : public FunctionPassConf<PrintCostModelConf>,
                            optim::PrintCostModel::Config {
  static constexpr const char *BaseName = "PrintCostModel";
  using Pass = optim::PrintCostModel;
  [[nodiscard]] bool can_skip_when_clean() const override { return false; }
  // show = ["instrs", "blocks", "loops"] or show = "instrs,blocks,loops"
  bool pass_parse(toml::table &tbl) {
    const auto add = [](std::string_view name, u8 &mask) {
      if (name == "instrs") {
        mask |= Pass::Instrs;
      } else if (name == "blocks") {
        mask |= Pass::Blocks;
      } else if (name == "loops") {
        mask |= Pass::Loops;
      } else {
        fmt::println(stderr,
                     "PrintCostModel: unknown option '{}' (instrs, blocks, "
                     "loops)",
                     name);
        return false;
      }
      return true;
    };
    for (auto &&[key, value] : tbl) {
      if (key.str() != "show" && key.str() != "extends") {
        fmt::println(stderr, "PrintCostModel: unknown option '{}'", key.str());
        return false;
      }
    }
    u8 mask = 0;
    if (auto *arr = tbl["show"].as_array()) {
      for (auto &&el : *arr) {
        if (!add(el.value_or<std::string_view>(""), mask)) {
          return false;
        }
      }
    } else if (auto str = tbl["show"].value<std::string_view>()) {
      std::string_view rest = *str;
      while (!rest.empty()) {
        const auto comma = rest.find(',');
        if (!add(rest.substr(0, comma), mask)) {
          return false;
        }
        rest = comma == std::string_view::npos ? "" : rest.substr(comma + 1);
      }
    }
    if (tbl.contains("show")) {
      show = mask;
    }
    return true;
  }
  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};
struct LICMConf : public FunctionPassConf<LICMConf> {
  static constexpr const char *BaseName = "LICM";
  using Pass = optim::LICM;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LoopRotateConf : public FunctionPassConf<LoopRotateConf> {
  static constexpr const char *BaseName = "LoopRotate";
  using Pass = optim::LoopRotate;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LoopSimplifyConf : public FunctionPassConf<LoopSimplifyConf> {
  static constexpr const char *BaseName = "LoopSimplify";
  using Pass = optim::LoopSimplify;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SCCPConf : public FunctionPassConf<SCCPConf> {
  static constexpr const char *BaseName = "SCCP";
  using Pass = optim::SCCP;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct StackKnownBitsConf : public FunctionPassConf<StackKnownBitsConf> {
  static constexpr const char *BaseName = "StackKnownBits";
  using Pass = optim::StackKnownBits;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct ConstLoopEvalConf : public FunctionPassConf<ConstLoopEvalConf> {
  static constexpr const char *BaseName = "ConstLoopEval";
  using Pass = optim::ConstLoopEval;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SLPVectorizerConf : public FunctionPassConf<SLPVectorizerConf>,
                           optim::Vectorizer::Config {
  static constexpr const char *BaseName = "SLPVectorizer";
  using Pass = optim::Vectorizer;
  bool pass_parse(toml::table &tbl) {
    reductions = tbl["reductions"].value_or(reductions);
    loops = tbl["loops"].value_or(loops);
    max_vf = tbl["maxVF"].value_or(max_vf);
    assumed_trip = tbl["assumedTrip"].value_or(assumed_trip);
    min_benefit = tbl["minBenefit"].value_or(min_benefit);
    return true;
  }
  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};
struct IntrinConvConf : public FunctionPassConf<IntrinConvConf> {
  static constexpr const char *BaseName = "IntrinConv";
  using Pass = optim::IntrinConv;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct IntrinExpandConf : public FunctionPassConf<IntrinExpandConf> {
  static constexpr const char *BaseName = "IntrinExpand";
  using Pass = optim::IntrinExpand;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LUTMatchConf : public FunctionPassConf<LUTMatchConf> {
  static constexpr const char *BaseName = "LUTMatch";
  using Pass = optim::LUTMatch;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SwitchLowerConf : public FunctionPassConf<SwitchLowerConf> {
  static constexpr const char *BaseName = "SwitchLower";
  using Pass = optim::SwitchLower;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct IntrinLowerCallsConf : public FunctionPassConf<IntrinLowerCallsConf> {
  static constexpr const char *BaseName = "IntrinLowerCalls";
  using Pass = optim::IntrinLowerCalls;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct MergeAllocaConf : public FunctionPassConf<MergeAllocaConf> {
  static constexpr const char *BaseName = "MergeAlloca";
  using Pass = optim::MergeAllocaPass;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LegalizeVecsConf : public FunctionPassConf<LegalizeVecsConf> {
  static constexpr const char *BaseName = "LegalizeVecs";
  using Pass = optim::LegalizeVecs;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LoopUnswitchConf : public FunctionPassConf<LoopUnswitchConf> {
  static constexpr const char *BaseName = "LoopUnswitch";
  using Pass = optim::LoopUnswitch;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct FlagAnnotatorConf : public FunctionPassConf<FlagAnnotatorConf> {
  static constexpr const char *BaseName = "FlagAnnotator";
  using Pass = optim::FlagAnnotator;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct NarrowIntsConf : public FunctionPassConf<NarrowIntsConf> {
  static constexpr const char *BaseName = "NarrowInts";
  using Pass = optim::NarrowInts;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct WidenAccumConf : public FunctionPassConf<WidenAccumConf> {
  static constexpr const char *BaseName = "WidenAccum";
  using Pass = optim::WidenAccum;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct WidenIVConf : public FunctionPassConf<WidenIVConf> {
  static constexpr const char *BaseName = "WidenIV";
  using Pass = optim::WidenIV;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct SplitCondBranchConf : public FunctionPassConf<SplitCondBranchConf> {
  static constexpr const char *BaseName = "SplitCondBranch";
  using Pass = optim::SplitCondBranch;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LoopHoistConf : public FunctionPassConf<LoopHoistConf> {
  static constexpr const char *BaseName = "LoopHoist";
  using Pass = optim::LoopHoist;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};
struct LoopUnrollConf : public FunctionPassConf<LoopUnrollConf>,
                        optim::LoopUnroll::Config {
  static constexpr const char *BaseName = "LoopUnroll";
  using Pass = optim::LoopUnroll;

  bool pass_parse(toml::table &tbl) {
    max_unroll = tbl["maxUnroll"].value_or(max_unroll);
    max_instr = tbl["maxInstr"].value_or(max_instr);
    max_full_unroll = tbl["maxFullUnroll"].value_or(max_full_unroll);
    max_full_instr = tbl["maxFullInstr"].value_or(max_full_instr);
    return true;
  }
  void construct_function_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};

// #########################################################################################

struct InlineConf : public ModulePassConf<InlineConf>, optim::Inline<>::Config {
  static constexpr const char *BaseName = "Inline";
  using Pass = optim::Inline<>;

  bool pass_parse(toml::table &tbl) {
    allow_recursive = tbl["allow_recursive"].value_or(allow_recursive);
    allow_builtins = tbl["allow_builtins"].value_or(allow_builtins);
    arg_gain_max_instrs =
        tbl["arg_gain_max_instrs"].value_or(arg_gain_max_instrs);
    loop_callee_max_instrs =
        tbl["loop_callee_max_instrs"].value_or(loop_callee_max_instrs);
    loop_callee_depth_bonus =
        tbl["loop_callee_depth_bonus"].value_or(loop_callee_depth_bonus);
    return true;
  }

  void construct_module_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};

struct LegalizeIntsConf : public ModulePassConf<LegalizeIntsConf> {
  static constexpr const char *BaseName = "LegalizeInts";
  using Pass = optim::LegalizeInts;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};

struct PartialInlineSplitConf : public ModulePassConf<PartialInlineSplitConf>,
                                optim::PartialInlineSplit::Config {
  static constexpr const char *BaseName = "PartialInlineSplit";
  using Pass = optim::PartialInlineSplit;

  bool pass_parse(toml::table &tbl) {
    rest_min = tbl["rest_min"].value_or(rest_min);
    prefix_max = tbl["prefix_max"].value_or(prefix_max);
    max_live_ins = tbl["max_live_ins"].value_or(max_live_ins);
    return true;
  }

  void construct_module_pass(Pass &p) {
    p.config = *static_cast<Pass::Config *>(this);
  };
};

struct FuncPropAnnotatorConf : public ModulePassConf<FuncPropAnnotatorConf> {
  static constexpr const char *BaseName = "FuncPropAnnotator";
  using Pass = optim::FuncPropAnnotator;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct GlobalPromotionConf : public ModulePassConf<GlobalPromotionConf> {
  static constexpr const char *BaseName = "GlobalPromotion";
  using Pass = optim::GlobalPromotion;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct GlobalSORAConf : public ModulePassConf<GlobalSORAConf> {
  static constexpr const char *BaseName = "GlobalSORA";
  using Pass = optim::GlobalSORA;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct PrintModuleConf : public ModulePassConf<PrintModuleConf> {
  static constexpr const char *BaseName = "PrintModule";
  using Pass = optim::PrintModule;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct ArgPromotionConf : public ModulePassConf<ArgPromotionConf> {
  static constexpr const char *BaseName = "ArgPromotion";
  using Pass = optim::ArgPromotion;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct GDCEConf : public ModulePassConf<GDCEConf> {
  static constexpr const char *BaseName = "GDCE";
  using Pass = optim::GDCE;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct IPCPConf : public ModulePassConf<IPCPConf> {
  static constexpr const char *BaseName = "IPCP";
  using Pass = optim::IPCP;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct FunctionDedupSameConf : public ModulePassConf<FunctionDedupSameConf> {
  static constexpr const char *BaseName = "FunctionDedupSame";
  using Pass = optim::FunctionDeDup<true>;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};
struct FunctionDedupDiffConf : public ModulePassConf<FunctionDedupDiffConf> {
  static constexpr const char *BaseName = "FunctionDedupDiff";
  using Pass = optim::FunctionDeDup<false>;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_module_pass(Pass & /*unused*/) {};
};

}  // namespace foptim::conf
