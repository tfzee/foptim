#include "config/compiler_config.hpp"
#include "mir/legalize_bb_form.hpp"
#include "mir/optim/bb_reordering.hpp"
#include "mir/optim/calling_conv.hpp"
#include "mir/optim/copy_prop.hpp"
#include "mir/optim/dce.hpp"
#include "mir/optim/function_pass.hpp"
#include "mir/optim/hoist_remat.hpp"
#include "mir/optim/inst_simplify.hpp"
#include "mir/optim/legalization.hpp"
#include "mir/optim/lifetime_shortening.hpp"
#include "mir/optim/lvn.hpp"
#include "mir/optim/reg_alloc.hpp"
#include "mir/optim/register_joining.hpp"
#include "mir/optim/stack_optim.hpp"
#include "mir/optim/stack_slot_coalesce.hpp"
#include "mir/optim/stack_slot_lowering.hpp"
#include "third_party/toml.hpp"

namespace foptim::conf::fmir {
template <typename T>
concept has_construct_function_pass_func = requires {
  {
    std::declval<T>().construct_function_pass(
        std::declval<typename T::Pass &>())
  } -> std::same_as<void>;
};

template <class T>
struct FunctionPassConf : public PassConfig {
 private:
  FunctionPassConf() = default;

 public:
  [[nodiscard]] PassConfig *clone() const final {
    return new T(static_cast<const T &>(*this));
  }
  [[nodiscard]] std::string_view get_name() const final { return T::Name; }
  [[nodiscard]] PassType pass_type() const final { return PassType::MIR_Func; }
  bool _pass_parse(void *arg) final {
    return (static_cast<T *>(this))
        ->pass_parse(*static_cast<toml::table *>(arg));
  }
  ::foptim::fmir::FunctionPass *_construct_mir_func_pass() override {
    static_assert(std::is_convertible_v<typename T::Pass *,
                                        ::foptim::fmir::FunctionPass *>,
                  "The pass must inherit from module pass from public");
    static_assert(has_construct_function_pass_func<T>,
                  "When inheriting from FunctionPassConfig you gotta implement "
                  "the construct_mir_function_pass function");
    auto *alloc = utils::IRAlloc<typename T::Pass>{}.allocate(1);
    new (alloc) T::Pass{};
    (static_cast<T *>(this))->construct_function_pass(*alloc);
    return static_cast<::foptim::fmir::FunctionPass *>(alloc);
  };
  friend T;
};

struct DCEConf : public FunctionPassConf<DCEConf> {
  static constexpr const char *Name = "DCE";
  using Pass = ::foptim::fmir::DeadCodeElim;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct LegalizeBBConf : public FunctionPassConf<LegalizeBBConf> {
  static constexpr const char *Name = "LegalizeBBForm";
  using Pass = ::foptim::fmir::LegalizeBBForm;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct BBReorderingConf : public FunctionPassConf<BBReorderingConf> {
  static constexpr const char *Name = "BBReordering";
  using Pass = ::foptim::fmir::BBReordering;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct CopyPropagationConf : public FunctionPassConf<CopyPropagationConf> {
  static constexpr const char *Name = "CopyPropagation";
  using Pass = ::foptim::fmir::CopyPropagation;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct LVNConf : public FunctionPassConf<LVNConf> {
  static constexpr const char *Name = "LVN";
  using Pass = ::foptim::fmir::LVN;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct HoistRematConf : public FunctionPassConf<HoistRematConf> {
  static constexpr const char *Name = "HoistRemat";
  using Pass = ::foptim::fmir::HoistRemat;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct InstSimplifyConf : public FunctionPassConf<InstSimplifyConf> {
  static constexpr const char *Name = "InstSimplify";
  using Pass = ::foptim::fmir::InstSimplify;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct InstSimplifyEarlyConf : public FunctionPassConf<InstSimplifyEarlyConf> {
  static constexpr const char *Name = "InstSimplifyEarly";
  using Pass = ::foptim::fmir::InstSimplifyEarly;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct LifetimeShorteningConf
    : public FunctionPassConf<LifetimeShorteningConf> {
  static constexpr const char *Name = "LifetimeShortening";
  using Pass = ::foptim::fmir::LifetimeShortening;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct LegalizerConf : public FunctionPassConf<LegalizerConf> {
  static constexpr const char *Name = "Legalizer";
  using Pass = ::foptim::fmir::Legalizer;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct RegisterJoiningConf : public FunctionPassConf<RegisterJoiningConf> {
  static constexpr const char *Name = "RegisterJoining";
  using Pass = ::foptim::fmir::RegisterJoining;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct RegAllocConf : public FunctionPassConf<RegAllocConf> {
  static constexpr const char *Name = "RegAlloc";
  using Pass = ::foptim::fmir::RegAlloc2;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct StackOptimConf : public FunctionPassConf<StackOptimConf> {
  static constexpr const char *Name = "StackOptim";
  using Pass = ::foptim::fmir::StackOptim;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct CallingConfFirstConf : public FunctionPassConf<CallingConfFirstConf> {
  static constexpr const char *Name = "CallingConv_FirstStage";
  using Pass = ::foptim::fmir::CallingConvFirst;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct CallingConfSecondConf : public FunctionPassConf<CallingConfSecondConf> {
  static constexpr const char *Name = "CallingConv_SecondStage";
  using Pass = ::foptim::fmir::CallingConvSecond;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct StackSlotCoalesceConf : public FunctionPassConf<StackSlotCoalesceConf> {
  static constexpr const char *Name = "StackSlotCoalesce";
  using Pass = ::foptim::fmir::StackSlotCoalesce;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

struct StackSlotLoweringConf : public FunctionPassConf<StackSlotLoweringConf> {
  static constexpr const char *Name = "StackSlotLowering";
  using Pass = ::foptim::fmir::StackSlotLowering;
  bool pass_parse(toml::table & /*unused*/) { return true; }
  void construct_function_pass(Pass & /*unused*/) {};
};

}  // namespace foptim::conf::fmir
