#include "compiler_config.hpp"

#include <fmt/base.h>
#include <fnmatch.h>

#include <iostream>
#include <string_view>
#include <third_party/toml.hpp>

#include "compiler_mir_passes.hpp"
#include "compiler_passes.hpp"
#include "utils/string.hpp"
#include "utils/todo.hpp"
#include "utils/verbosity.hpp"
namespace foptim::conf {

namespace {

bool target_parse(Target &target, toml::node_view<toml::node> cnf) {
  target.name = cnf["name"].value_or(std::string_view{target.name});
  target.tune = cnf["tune"].value_or(std::string_view{target.tune});
  auto features = cnf["features"];
  target.features.avx512f =
      features["avx512f"].value_or(target.features.avx512f);
  target.features.avx512bw =
      features["avx512bw"].value_or(target.features.avx512bw);
  target.features.avx512cd =
      features["avx512cd"].value_or(target.features.avx512cd);
  target.features.avx512dq =
      features["avx512dq"].value_or(target.features.avx512dq);
  target.features.avx512vl =
      features["avx512vl"].value_or(target.features.avx512vl);
  target.features.avx512vpopcntdq =
      features["avx512vpopcntdq"].value_or(target.features.avx512vpopcntdq);
  target.features.avx512bitalg =
      features["avx512bitalg"].value_or(target.features.avx512bitalg);
  target.features.avx512vbmi =
      features["avx512vbmi"].value_or(target.features.avx512vbmi);
  target.features.avx512ifma =
      features["avx512ifma"].value_or(target.features.avx512ifma);
  target.features.avxvnni =
      features["avxvnni"].value_or(target.features.avxvnni);
  target.features.bmi2 = features["bmi2"].value_or(target.features.bmi2);
  return true;
}

bool optimize_float_parse(Optimize::FloatOptions &flt,
                          toml::node_view<toml::node> cnf) {
  flt.no_nans = cnf["no_nans"].value_or(flt.no_nans);
  flt.no_infinites = cnf["no_infinites"].value_or(flt.no_infinites);
  flt.associative_math = cnf["associative_math"].value_or(flt.associative_math);
  flt.reciprocal_math = cnf["reciprocal_math"].value_or(flt.reciprocal_math);
  flt.no_signed_zeros = cnf["no_signed_zeros"].value_or(flt.no_signed_zeros);
  flt.no_math_errno = cnf["no_math_errno"].value_or(flt.no_math_errno);
  flt.no_trapping_math = cnf["no_trapping_math"].value_or(flt.no_trapping_math);
  flt.no_rounding_mode = cnf["no_rounding_mode"].value_or(flt.no_rounding_mode);
  flt.fast_contract = cnf["fast_contract"].value_or(flt.fast_contract);
  flt.approx_func = cnf["approx_func"].value_or(flt.approx_func);
  return true;
}

bool optimize_parse(Optimize &optim, CompConf &conf,
                    toml::node_view<toml::node> cnf) {
  auto v_fir = cnf["fir_pipeline"].value<std::string_view>();
  if (v_fir.has_value()) {
    optim.fir_pipeline = conf.find_pipeline<IRType::FIR>(v_fir.value());
  }
  auto v_mir = cnf["mir_pipeline"].value<std::string_view>();
  if (v_mir.has_value()) {
    optim.mir_pipeline = conf.find_pipeline<IRType::MIR>(v_mir.value());
  }
  optim.all_linkage_internal =
      cnf["all_linkage_internal"].value_or(optim.all_linkage_internal);
  optim.assume_cstdlib_beheaviour = cnf["assume_cstdlib_beheaviour"].value_or(
      optim.assume_cstdlib_beheaviour);
  if (cnf["float"].is_table()) {
    optimize_float_parse(optim.fltOpt, cnf["float"]);
  }
  return true;
}

template <IRType Ty>
std::optional<PassConfig *> setup_pass(std::string_view name, toml::table &cnf,
                                       CompConf &conf) {
  PassConfig *pass = nullptr;
  if (cnf["extends"].is_value()) {
    auto r = cnf["extends"].value_or<std::string_view>("");
    PassRef parent = conf.find_pass<Ty>(r);
    PassConfig *new_pass = (*parent.get_raw_ptr())->clone();
    new_pass->override_name = name;
    new_pass->_pass_parse(&cnf);
    return {new_pass};
  }
  if constexpr (Ty == IRType::FIR) {
    // TODO: cleanup of these
    // TODO: really shouldnt allocate here
    if (name == "Inline") {
      pass = new InlineConf{};
    } else if (name == "DCE") {
      pass = new DCEConf{};
    } else if (name == "DSE") {
      pass = new DSEConf{};
    } else if (name == "LLVMIntrinsicLowering") {
      pass = new LLVMIntrinsicLoweringConf{};
    } else if (name == "SORA") {
      pass = new SORAConf{};
    } else if (name == "Mem2Reg") {
      pass = new Mem2RegConf{};
    } else if (name == "IntrinSimplify") {
      pass = new IntrinSimplifyConf{};
    } else if (name == "InstFold") {
      pass = new InstFoldConf{};
    } else if (name == "InstSimplify") {
      pass = new InstSimplifyConf{};
    } else if (name == "SimplifyCFG") {
      pass = new SimplifyCFGConf{};
    } else if (name == "LVN") {
      pass = new LVNConf{};
    } else if (name == "EarlySheduler") {
      pass = new EarlyShedulerConf{};
    } else if (name == "IntrinConv") {
      pass = new IntrinConvConf{};
    } else if (name == "IntrinExpand") {
      pass = new IntrinExpandConf{};
    } else if (name == "LUTMatch") {
      pass = new LUTMatchConf{};
    } else if (name == "SwitchLower") {
      pass = new SwitchLowerConf{};
    } else if (name == "IntrinLowerCalls") {
      pass = new IntrinLowerCallsConf{};
    } else if (name == "ConstraintProp") {
      pass = new ConstraintPropConf{};
    } else if (name == "CmpKnownValProp") {
      pass = new CmpKnownValPropConf{};
    } else if (name == "TailRecElim") {
      pass = new TailRecElimConf{};
    } else if (name == "LICM") {
      pass = new LICMConf{};
    } else if (name == "LoopRotate") {
      pass = new LoopRotateConf{};
    } else if (name == "LoopSimplify") {
      pass = new LoopSimplifyConf{};
    } else if (name == "LegalizeVecs") {
      pass = new LegalizeVecsConf{};
    } else if (name == "MergeAlloca") {
      pass = new MergeAllocaConf{};
    } else if (name == "SCCP") {
      pass = new SCCPConf{};
    } else if (name == "StackKnownBits") {
      pass = new StackKnownBitsConf{};
    } else if (name == "SLPVectorizer") {
      pass = new SLPVectorizerConf{};
    } else if (name == "ConstLoopEval") {
      pass = new ConstLoopEvalConf{};
    } else if (name == "LegalizeInts") {
      pass = new LegalizeIntsConf{};
    } else if (name == "PartialInlineSplit") {
      pass = new PartialInlineSplitConf{};
    } else if (name == "FuncPropAnnotator") {
      pass = new FuncPropAnnotatorConf{};
    } else if (name == "GlobalPromotion") {
      pass = new GlobalPromotionConf{};
    } else if (name == "GlobalSORA") {
      pass = new GlobalSORAConf{};
    } else if (name == "PrintModule") {
      pass = new PrintModuleConf{};
    } else if (name == "ArgPromotion") {
      pass = new ArgPromotionConf{};
    } else if (name == "GDCE") {
      pass = new GDCEConf{};
    } else if (name == "IPCP") {
      pass = new IPCPConf{};
    } else if (name == "FunctionDedupSame") {
      pass = new FunctionDedupSameConf{};
    } else if (name == "FunctionDedupDiff") {
      pass = new FunctionDedupDiffConf{};
    } else if (name == "LoopUnswitch") {
      pass = new LoopUnswitchConf{};
    } else if (name == "FlagAnnotator") {
      pass = new FlagAnnotatorConf{};
    } else if (name == "NarrowInts") {
      pass = new NarrowIntsConf{};
    } else if (name == "WidenAccum") {
      pass = new WidenAccumConf{};
    } else if (name == "WidenIV") {
      pass = new WidenIVConf{};
    } else if (name == "SplitCondBranch") {
      pass = new SplitCondBranchConf{};
    } else if (name == "LoopHoist") {
      pass = new LoopHoistConf{};
    } else if (name == "LoopUnroll") {
      pass = new LoopUnrollConf{};
    } else if (name == "PrintAnalysis") {
      pass = new PrintAnalysisConf{};
    } else if (name == "PrintFunc") {
      pass = new PrintFuncConf{};
    } else if (name == "PrintCostModel") {
      pass = new PrintCostModelConf{};
    } else if (name == "VerifyFunc") {
      pass = new VerifyFuncConf{};
    } else {
      fmt::println("Dont know any fir pass with the name '{}'", name);
      TODO("Dont know this pass name");
    }
  } else {
    if (name == "DCE") {
      pass = new fmir::DCEConf{};
    } else if (name == "LegalizeBBForm") {
      pass = new fmir::LegalizeBBConf{};
    } else if (name == "BBReordering") {
      pass = new fmir::BBReorderingConf{};
    } else if (name == "CopyPropagation") {
      pass = new fmir::CopyPropagationConf{};
    } else if (name == "LVN") {
      pass = new fmir::LVNConf{};
    } else if (name == "HoistRemat") {
      pass = new fmir::HoistRematConf{};
    } else if (name == "InstSimplifyEarly") {
      pass = new fmir::InstSimplifyEarlyConf{};
    } else if (name == "InstSimplify") {
      pass = new fmir::InstSimplifyConf{};
    } else if (name == "LifetimeShortening") {
      pass = new fmir::LifetimeShorteningConf{};
    } else if (name == "Legalizer") {
      pass = new fmir::LegalizerConf{};
    } else if (name == "RegisterJoining") {
      pass = new fmir::RegisterJoiningConf{};
    } else if (name == "RegAlloc") {
      pass = new fmir::RegAllocConf{};
    } else if (name == "StackOptim") {
      pass = new fmir::StackOptimConf{};
    } else if (name == "CallingConv_FirstStage") {
      pass = new fmir::CallingConfFirstConf{};
    } else if (name == "CallingConv_SecondStage") {
      pass = new fmir::CallingConfSecondConf{};
    } else if (name == "StackSlotCoalesce") {
      pass = new fmir::StackSlotCoalesceConf{};
    } else if (name == "StackSlotLowering") {
      pass = new fmir::StackSlotLoweringConf{};
    } else {
      fmt::println("Dont know any mir pass with the name '{}'", name);
      TODO("Dont know this pass name");
    }
  }
  ASSERT(pass != nullptr);
  pass->_pass_parse(&cnf);
  return pass;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && s.front() == ' ') {
    s.remove_prefix(1);
  }
  while (!s.empty() && s.back() == ' ') {
    s.remove_suffix(1);
  }
  return s;
}

// splits at the commas that are not inside {}, [] or quotes
TVec<std::string_view> split_pass_list(std::string_view list) {
  TVec<std::string_view> out;
  size_t start = 0;
  int depth = 0;
  char quote = 0;
  for (size_t i = 0; i < list.size(); i++) {
    const char c = list[i];
    if (quote != 0) {
      quote = c == quote ? 0 : quote;
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '{' || c == '[') {
      depth++;
    } else if (c == '}' || c == ']') {
      depth--;
    } else if (c == ',' && depth == 0) {
      out.push_back(trim(list.substr(start, i - start)));
      start = i + 1;
    }
  }
  out.push_back(trim(list.substr(start)));
  return out;
}

// A pass name, or a name followed by an inline toml table that overrides the
// options of a copy of the registered pass: Name{key = value, ...}. The copy
// is registered under the whole text, so the same text is the same pass.
template <IRType Ty>
std::optional<PassRef> resolve_pass(CompConf &conf, std::string_view tok) {
  const auto brace = tok.find('{');
  if (brace == std::string_view::npos) {
    return conf.lookup_pass<Ty>(tok);
  }
  if (auto existing = conf.lookup_pass<Ty>(tok)) {
    return existing;
  }
  const auto base_name = trim(tok.substr(0, brace));
  auto base = conf.lookup_pass<Ty>(base_name);
  if (!base) {
    return std::nullopt;
  }
  if (!tok.ends_with('}')) {
    fmt::println(stderr, "Options of pass '{}' do not end with '}}'", tok);
    return std::nullopt;
  }
  toml::table tbl;
  try {
    tbl = toml::parse("o = " + std::string{tok.substr(brace)});
  } catch (const toml::parse_error &err) {
    fmt::println(stderr, "Bad options in pass '{}': {}", tok,
                 err.description());
    return std::nullopt;
  }
  PassConfig *pass = (*base->get_raw_ptr())->clone();
  pass->override_name = tok;
  if (!pass->_pass_parse(tbl["o"].as_table())) {
    return std::nullopt;
  }
  auto &target_arr = Ty == IRType::FIR ? conf.fir_passes : conf.mir_passes;
  target_arr.push_back(pass);
  return conf.lookup_pass<Ty>(tok);
}

// TODO out of order parsing might be an issue here like it was with pipelines
template <IRType Ty>
bool passes_parse(CompConf &conf, toml::table &tbl) {
  auto &target_arr = Ty == IRType::FIR ? conf.fir_passes : conf.mir_passes;
  for (auto &&[name, data] : tbl) {
    auto str_name = name.str();
    auto end = target_arr.end();
    for (auto i = target_arr.begin(); i != end; ++i) {
      auto *pass_ptr = *(*i).get_raw_ptr();
      if (pass_ptr->get_name() == str_name) {
        if (!pass_ptr->_pass_parse(&data)) {
          return false;
        }
      }
    }
    auto p = setup_pass<Ty>(name.str(), *data.as_table(), conf);
    if (!p) {
      return false;
    }
    target_arr.push_back(p.value());
  }
  return true;
}

template <IRType Ty>
bool pipeline_parse(PipelineRef pipeline, CompConf &conf,
                    toml::node_view<toml::node> cnf) {
  if (cnf["passes"].is_array()) {
    pipeline->passes.clear();
    for (auto &&pass_name_val : *cnf["passes"].as_array()) {
      auto maybe_pass_name = pass_name_val.value<std::string_view>();
      ASSERT(maybe_pass_name.has_value());
      auto pass_name = maybe_pass_name.value();
      if (pass_name.starts_with("pipeline:")) {
        auto real_name = pass_name.substr(9);
        auto found_pass = conf.find_pipeline<Ty>(real_name);
        pipeline->passes.push_back({found_pass});
      } else {
        auto found_pass = resolve_pass<Ty>(conf, pass_name);
        if (!found_pass) {
          conf.print_available_passes<Ty>();
          TODO("Failed to find pass with that name");
        }
        pipeline->passes.push_back({*found_pass});
      }
    }
  }
  return true;
}

template <IRType Ty>
bool pipelines_parse(CompConf &conf, toml::table &tbl) {
  TVec<std::pair<std::string_view, toml::node_view<toml::node>>> overwrites;
  auto &target_arr =
      Ty == IRType::FIR ? conf.fir_pipelines : conf.mir_pipelines;
  // first push them all back and make sure there all in
  for (auto &&[name, data] : tbl) {
    auto str_name = name.str();
    auto end = target_arr.end();
    bool found = false;
    for (auto i = target_arr.begin(); i != end; ++i) {
      if (i->name == str_name) {
        found = true;
        break;
      }
    }
    if (found) {
      continue;
    }
    Pipeline p;
    p.name = str_name;
    target_arr.push_back(p);
  }

  for (auto &&[name, data] : tbl) {
    auto str_name = name.str();
    auto end = target_arr.end();
    for (auto i = target_arr.begin(); i != end; ++i) {
      if (i->name == str_name) {
        if (!pipeline_parse<Ty>({*i}, conf, toml::node_view(data))) {
          return false;
        }
        break;
      }
    }
  }
  return true;
}

bool debug_parse(Debug &conf, toml::table &tbl) {
  conf.bisect = tbl["bisect"].value_or(conf.bisect);
  conf.print_color = tbl["print_color"].value_or(conf.print_color);
  conf.print_optimization_failure_reasons =
      tbl["print_optimization_failure_reasons"].value_or(
          conf.print_optimization_failure_reasons);
  conf.print_between_passes =
      tbl["print_between_passes"].value_or(conf.print_between_passes);
  conf.verify_between_passes =
      tbl["verify_between_passes"].value_or(conf.verify_between_passes);
  conf.time_passes = tbl["time_passes"].value_or(conf.time_passes);
  conf.no_reorder_funcs =
      tbl["no_reorder_funcs"].value_or(conf.no_reorder_funcs);
  conf.no_skip_clean = tbl["no_skip_clean"].value_or(conf.no_skip_clean);
  utils::verbosity = tbl["verbosity"].value_or(utils::verbosity);

  return true;
}

bool include_parse(CompConf &conf, toml::array &arr) {
  for (auto &&include : arr) {
    auto maybe_name = include.value<std::string_view>();
    ASSERT(maybe_name.has_value());
    auto name = maybe_name.value();
    conf.parse(name.begin());
  }
  return true;
}

bool config_parse(CompConf &conf, toml::table &tbl) {
  uint64_t version = tbl["config_version"].value_or(1);
  ASSERT(version == 1);
  if (tbl["include"].is_array()) {
    if (!include_parse(conf, *tbl["include"].as_array())) {
      return false;
    }
  }
  // after the includes so this file overrides what they set
  target_parse(conf.target, tbl["target"]);
  if (tbl["pass"]["fir"].is_table()) {
    if (!passes_parse<IRType::FIR>(conf, *tbl["pass"]["fir"].as_table())) {
      return false;
    }
  }
  if (tbl["pass"]["mir"].is_table()) {
    if (!passes_parse<IRType::MIR>(conf, *tbl["pass"]["mir"].as_table())) {
      return false;
    }
  }
  if (tbl["pipeline"]["fir"].is_table()) {
    if (!pipelines_parse<IRType::FIR>(conf,
                                      *tbl["pipeline"]["fir"].as_table())) {
      return false;
    }
  }
  if (tbl["pipeline"]["mir"].is_table()) {
    if (!pipelines_parse<IRType::MIR>(conf,
                                      *tbl["pipeline"]["mir"].as_table())) {
      return false;
    }
  }
  if (tbl["debug"].is_table()) {
    if (!debug_parse(conf.debug, *tbl["debug"].as_table())) {
      return false;
    }
  }
  if (tbl["optimize"].is_table()) {
    if (!optimize_parse(conf.optim, conf, tbl["optimize"])) {
      return false;
    }
  }
  return true;
}

constexpr char default_toml[] = {
#embed "default.toml"
    , 0};
constexpr char fast_math_toml[] = {
#embed "fast_math.toml"
    , 0};

constexpr const char *builtin_configs[] = {
    &default_toml[0],
    &fast_math_toml[0],
};

enum class BuiltinConfig {
  Default = 0,
  FastMath = 1,
};

void setup_builtin(CompConf &conf, BuiltinConfig config) {
  toml::table tbl;
  try {
    const char *config_ptr = builtin_configs[static_cast<u32>(config)];
    auto view = std::string_view{config_ptr};
    tbl = toml::parse(view);
  } catch (const toml::parse_error &err) {
    fmt::println("{};  of default {}", err, static_cast<u32>(config));
    TODO("FAILED PARSE Default {}");
  }
  config_parse(conf, tbl);
  // conf.parse("../src/default.toml");
}

}  // namespace

bool CompConf::set_fir_pass_list(std::string_view list, bool append) {
  constexpr std::string_view pipe_name = "cli_override";
  Pipeline p;
  p.name = pipe_name;
  if (append) {
    p.passes.emplace_back(optim.fir_pipeline);
  }
  for (const auto tok : split_pass_list(list)) {
    if (tok.empty()) {
      continue;
    }
    if (tok.starts_with("pipeline:")) {
      auto found = lookup_pipeline<IRType::FIR>(tok.substr(9));
      if (!found) {
        fmt::println(stderr, "Unknown FIR pipeline '{}'", tok.substr(9));
        print_available_pipelines<IRType::FIR>();
        return false;
      }
      p.passes.emplace_back(*found);
    } else {
      auto found = resolve_pass<IRType::FIR>(*this, tok);
      if (!found) {
        fmt::println(stderr, "Unknown FIR pass '{}'", tok);
        print_available_passes<IRType::FIR>();
        return false;
      }
      p.passes.emplace_back(*found);
    }
  }
  fir_pipelines.push_back(p);
  optim.fir_pipeline = find_pipeline<IRType::FIR>(pipe_name);
  return true;
}

bool CompConf::parse(std::string_view filename) {
  using namespace std::literals;

  toml::table tbl;
  if (filename == "Default") {
    setup_builtin(*this, BuiltinConfig::Default);
    return true;
  }
  if (filename == "FastMath") {
    setup_builtin(*this, BuiltinConfig::FastMath);
    return true;
  }
  try {
    tbl = toml::parse_file(filename);
  } catch (const toml::parse_error &err) {
    std::cerr << "Error parsing config file '" << filename << "':\n"
              << err << "\n";
    TODO("FAILED PARSE");
  }
  config_parse(*this, tbl);

  return true;
}
}  // namespace foptim::conf

bool foptim::conf::Debug::print_matches(std::string_view name) const {
  if (print_filter.empty()) {
    return true;
  }
  const std::string n{name};
  std::string_view rest = print_filter;
  while (!rest.empty()) {
    const auto comma = rest.find(',');
    const std::string pattern{rest.substr(0, comma)};
    if (!pattern.empty() && fnmatch(pattern.c_str(), n.c_str(), 0) == 0) {
      return true;
    }
    rest = comma == std::string_view::npos ? std::string_view{}
                                           : rest.substr(comma + 1);
  }
  return false;
}
