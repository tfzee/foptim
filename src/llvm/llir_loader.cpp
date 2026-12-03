#include "llir_loader.hpp"

#include <fmt/base.h>
#include <fmt/color.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/AtomicOrdering.h>
#include <llvm/Support/SourceMgr.h>

#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>

#include "config/compiler_config.hpp"
#include "ir/basic_block_ref.hpp"
#include "ir/builder.hpp"
#include "ir/constant_value_ref.hpp"
#include "ir/context.hpp"
#include "ir/function.hpp"
#include "ir/function_ref.hpp"
#include "ir/global.hpp"
#include "ir/helpers.hpp"
#include "ir/instruction_data.hpp"
#include "ir/libfunc.hpp"
#include "ir/types.hpp"
#include "ir/types_ref.hpp"
#include "ir/value.hpp"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"
#include "llvm/alias_metadata.hpp"
#include "llvm/inline_asm.hpp"
#include "utils/APInt.hpp"
#include "utils/arena.hpp"
#include "utils/job_system.hpp"
#include "utils/set.hpp"
#include "utils/vec.hpp"
#include "utils/verbosity.hpp"

namespace {
// set while a module is converted
const foptim::AliasMetaReader *alias_meta = nullptr;
// id of every inline asm of the module, set by convert before the jobs run
const std::unordered_map<const llvm::InlineAsm *, foptim::u32> *asm_ids =
    nullptr;

void attach_access_meta(const llvm::Instruction *from, foptim::fir::ValueR to,
                        foptim::fir::FunctionR func) {
  if (alias_meta == nullptr || !to.is_instr()) {
    return;
  }
  if (const auto *m = alias_meta->lookup(*from)) {
    func->set_access_meta(to.as_instr(), *m);
  }
}

foptim::APInt to_apint(const llvm::APInt &v) {
  return foptim::APInt::from_words(v.getBitWidth(), v.getRawData(),
                                   v.getNumWords());
}

// keep track of which warnings we have done so we dont spam them too much
bool warned_f16_ty = false;
bool warned_f80_ty = false;
bool warned_f16_const = false;
bool warned_f80_const = false;
bool warned_f80_intrinsic = false;
bool warned_landing_pad = false;
bool warned_invoke = false;
bool warned_resume = false;
bool warned_fastcc = false;

#define WARN_UNSUPPORTED_O(name, warning)               \
  if (!(name)) {                                        \
    (name) = true;                                      \
    if (foptim::utils::verbose()) {                     \
      fmt::print(stderr, fg(fmt::color::red), warning); \
    }                                                   \
  }

using foptim::u32;
using foptim::u64;

// The values of the globals are shared, every function adds its own values on
// top of them.
class V2VMap {
  using Map = foptim::TMap<const llvm::Value *, foptim::fir::ValueR>;
  const V2VMap *parent = nullptr;
  Map local;
  // aggregates (structs and arrays) are never a value in FIR, they are the
  // list of their scalar leaves in LLVM order
  foptim::TMap<const llvm::Value *, foptim::TVec<foptim::fir::ValueR>> aggs;

 public:
  V2VMap() = default;
  explicit V2VMap(const V2VMap &shared) : parent(&shared) {}

  [[nodiscard]] bool contains_agg(const llvm::Value *key) const {
    return aggs.contains(key);
  }

  [[nodiscard]] const foptim::TVec<foptim::fir::ValueR> &agg_at(
      const llvm::Value *key) const {
    return aggs.at(key);
  }

  void insert_agg(const llvm::Value *key,
                  foptim::TVec<foptim::fir::ValueR> leaves) {
    aggs.insert_or_assign(key, std::move(leaves));
  }

  [[nodiscard]] bool contains(const llvm::Value *key) const {
    return local.contains(key) || (parent != nullptr && parent->contains(key));
  }

  [[nodiscard]] const foptim::fir::ValueR &at(const llvm::Value *key) const {
    if (auto it = local.find(key); it != local.end()) {
      return it->second;
    }
    ASSERT(parent != nullptr);
    return parent->at(key);
  }

  std::pair<Map::iterator, bool> insert(
      std::pair<const llvm::Value *, foptim::fir::ValueR> kv) {
    if (parent != nullptr && parent->contains(kv.first)) {
      return {local.end(), false};
    }
    return local.insert(kv);
  }
};
using B2BMap = foptim::TMap<llvm::BasicBlock *, foptim::fir::BasicBlock>;

inline void convert(llvm::Instruction *any_instr, foptim::fir::Context &fctx,
                    foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
                    V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b);
foptim::fir::TypeR convert_type(llvm::Type *any_ty, foptim::fir::Context &ctx,
                                llvm::Module &module);

foptim::fir::TypeR convert_func_type(const llvm::FunctionType *v,
                                     const llvm::AttributeList *attrs_a,
                                     const llvm::AttributeList *attrs_b,
                                     foptim::fir::Context &ctx,
                                     llvm::Module &module);

// The scalar leaves of an aggregate in LLVM order, nested structs and arrays
// are flattened.
struct Leaf {
  foptim::fir::TypeR ty;
  u64 offset;
};

void collect_leaves(llvm::Type *ty, u64 base, foptim::fir::Context &ctx,
                    llvm::Module &module, foptim::TVec<Leaf> &out) {
  const auto &layout = module.getDataLayout();
  if (auto *stru = llvm::dyn_cast<llvm::StructType>(ty)) {
    const auto *sl = layout.getStructLayout(stru);
    for (u32 i = 0; i < stru->getNumElements(); i++) {
      collect_leaves(stru->getElementType(i), base + sl->getElementOffset(i),
                     ctx, module, out);
    }
    return;
  }
  if (auto *arr = llvm::dyn_cast<llvm::ArrayType>(ty)) {
    auto stride =
        layout.getTypeAllocSize(arr->getElementType()).getFixedValue();
    for (u64 i = 0; i < arr->getNumElements(); i++) {
      collect_leaves(arr->getElementType(), base + (i * stride), ctx, module,
                     out);
    }
    return;
  }
  out.push_back({.ty = convert_type(ty, ctx, module), .offset = base});
}

u32 count_leaves(const llvm::Type *ty) {
  if (const auto *stru = llvm::dyn_cast<llvm::StructType>(ty)) {
    u32 n = 0;
    for (const auto *elem : stru->elements()) {
      n += count_leaves(elem);
    }
    return n;
  }
  if (const auto *arr = llvm::dyn_cast<llvm::ArrayType>(ty)) {
    return arr->getNumElements() * count_leaves(arr->getElementType());
  }
  return 1;
}

// First leaf and number of leaves of the member at the given index path.
std::pair<u32, u32> leaf_range(const llvm::Type *ty,
                               llvm::ArrayRef<unsigned> path) {
  u32 first = 0;
  for (auto idx : path) {
    if (const auto *stru = llvm::dyn_cast<llvm::StructType>(ty)) {
      for (u32 i = 0; i < idx; i++) {
        first += count_leaves(stru->getElementType(i));
      }
      ty = stru->getElementType(idx);
    } else {
      const auto *arr = llvm::cast<llvm::ArrayType>(ty);
      first += idx * count_leaves(arr->getElementType());
      ty = arr->getElementType();
    }
  }
  return {first, count_leaves(ty)};
}

foptim::IRVec<foptim::fir::TypeR> convert_ret_types(llvm::Type *ret,
                                                    foptim::fir::Context &ctx,
                                                    llvm::Module &module,
                                                    bool fit_ret_regs = true);

constexpr foptim::fir::Ordering convert_ordering(
    llvm::AtomicOrdering ordering) {
  switch (ordering) {
    case llvm::AtomicOrdering::NotAtomic:
      return foptim::fir::Ordering::NonAtomic;
    case llvm::AtomicOrdering::Unordered:
      return foptim::fir::Ordering::Unorderd;
    case llvm::AtomicOrdering::Monotonic:
      return foptim::fir::Ordering::Monotone;
    case llvm::AtomicOrdering::Acquire:
      return foptim::fir::Ordering::Acquire;
    case llvm::AtomicOrdering::Release:
      return foptim::fir::Ordering::Release;
    case llvm::AtomicOrdering::AcquireRelease:
      return foptim::fir::Ordering::Acq_Rel;
    case llvm::AtomicOrdering::SequentiallyConsistent:
      return foptim::fir::Ordering::Seq_Cst;
  }
  UNREACH();
}

// long double is f64 in FIR, so its libm calls must use the double versions
const char *double_libm_name(const llvm::Function &func) {
  if (!func.empty()) {
    return nullptr;
  }
  const auto *fty = func.getFunctionType();
  bool has_f80 = fty->getReturnType()->isX86_FP80Ty();
  for (const auto *param : fty->params()) {
    has_f80 |= param->isX86_FP80Ty();
  }
  if (!has_f80) {
    return nullptr;
  }
  const auto name = func.getName();
  const auto info = foptim::fir::lookup_libfunc(name.str());
  if (!info || name.size() != info->name.size() + 1 || !name.ends_with("l")) {
    return nullptr;
  }
  return info->name.data();
}

// signature of the C library function on x86-64 (size_t is i64)
bool libfunc_shape_matches(foptim::fir::LibFunc f,
                           const llvm::FunctionType &fty) {
  auto &lctx = fty.getContext();
  auto *ptr = llvm::PointerType::getUnqual(lctx);
  auto *i32 = llvm::Type::getInt32Ty(lctx);
  auto *i64 = llvm::Type::getInt64Ty(lctx);
  const auto sig = [&](llvm::Type *ret,
                       std::initializer_list<llvm::Type *> params) {
    return fty.getReturnType() == ret &&
           std::ranges::equal(fty.params(), params);
  };
  using foptim::fir::LibFunc;
  switch (f) {
    case LibFunc::None:
      return false;
    case LibFunc::Strlen:
      return sig(i64, {ptr});
    case LibFunc::Strcmp:
      return sig(i32, {ptr, ptr});
    case LibFunc::Memcpy:
    case LibFunc::Memmove:
      return sig(ptr, {ptr, ptr, i64});
    case LibFunc::Memset:
      return sig(ptr, {ptr, i32, i64});
    case LibFunc::Memcmp:
      return sig(i32, {ptr, ptr, i64});
    case LibFunc::MemcpyChk:
      return sig(ptr, {ptr, ptr, i64, i64});
    case LibFunc::MemsetChk:
      return sig(ptr, {ptr, i32, i64, i64});
    case LibFunc::StrcpyChk:
      return sig(ptr, {ptr, ptr, i64});
    case LibFunc::Strcpy:
    case LibFunc::Strcat:
      return sig(ptr, {ptr, ptr});
    case LibFunc::PosixMemalign:
      return sig(i32, {ptr, i64, i64});
    case LibFunc::Malloc:
      return sig(ptr, {i64});
    case LibFunc::Calloc:
      return sig(ptr, {i64, i64});
    case LibFunc::Free:
      return sig(llvm::Type::getVoidTy(lctx), {ptr});
    default:
      // floating point functions, all parameters have the result type
      return fty.getReturnType()->isFloatingPointTy() &&
             std::ranges::all_of(fty.params(), [&](const llvm::Type *param) {
               return param == fty.getReturnType();
             });
  }
}

// name and shape of a C library function, if cstdlib is assumed or builtin
foptim::fir::LibFunc detect_libfunc(const llvm::Function &func,
                                    bool assume_cstdlib) {
  if (!func.empty() || func.hasFnAttribute(llvm::Attribute::NoBuiltin)) {
    return foptim::fir::LibFunc::None;
  }
  const auto info = foptim::fir::lookup_libfunc(func.getName().str());
  if (!info || func.arg_size() != info->n_args ||
      !libfunc_shape_matches(info->func, *func.getFunctionType())) {
    return foptim::fir::LibFunc::None;
  }
  bool builtin = assume_cstdlib;
  for (const auto *user : func.users()) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
      if (call->isNoBuiltin()) {
        return foptim::fir::LibFunc::None;
      }
      builtin |= call->hasFnAttr(llvm::Attribute::Builtin);
    }
  }
  return builtin ? info->func : foptim::fir::LibFunc::None;
}

// long double is f64 in FIR, so the f80 overloads of llvm intrinsics are the
// f64 ones
std::string double_intrinsic_name(const llvm::Function &func) {
  std::string name = func.getName().str();
  if (!func.empty() || !name.starts_with("llvm.")) {
    return name;
  }
  // the type suffixes can appear several times (llvm.powi.f80.i32)
  bool renamed = false;
  for (auto pos = name.find(".f80"); pos != std::string::npos;
       pos = name.find(".f80")) {
    name.replace(pos, 4, ".f64");
    renamed = true;
  }
  if (renamed) {
    WARN_UNSUPPORTED_O(
        warned_f80_intrinsic,
        "[WARNING] Unsupported x86_fp80 intrinsic will still try to run with "
        "the f64 intrinsic instead\n");
  }
  return name;
}

std::string fir_function_name(const llvm::Function &func) {
  if (const char *mapped = double_libm_name(func)) {
    return mapped;
  }
  return double_intrinsic_name(func);
}

inline foptim::fir::ValueR convert_instr_arg(const llvm::Value *value,
                                             foptim::fir::Context &fctx,
                                             foptim::fir::FunctionR ffunc,
                                             foptim::fir::Builder &builder,
                                             V2VMap &valueToValue,
                                             llvm::Module &mod, B2BMap &b2b) {
  (void)ffunc;
  (void)builder;
  if (const auto *const_value = dyn_cast_or_null<llvm::ConstantExpr>(value)) {
    auto *instr = const_value->getAsInstruction();
    ASSERT(instr != nullptr);
    convert(instr, fctx, ffunc, builder, valueToValue, mod, b2b);
    return valueToValue.at(instr);
  }
  if (valueToValue.contains(value)) {
    return valueToValue.at(value);
  }

  // an int or float constant of vector type is a splat
  if (llvm::isa<llvm::ConstantInt>(value) ||
      llvm::isa<llvm::ConstantFP>(value)) {
    if (const auto *vec_ty =
            llvm::dyn_cast<llvm::FixedVectorType>(value->getType())) {
      auto *elem = llvm::cast<llvm::Constant>(value)->getSplatValue();
      auto scalar =
          convert_instr_arg(elem, fctx, ffunc, builder, valueToValue, mod, b2b);
      foptim::IRVec<foptim::fir::ConstantValueR> vals;
      for (size_t i = 0; i < vec_ty->getNumElements(); i++) {
        vals.push_back(scalar.as_constant());
      }
      auto elem_ty = convert_type(vec_ty->getElementType(), fctx, mod);
      return foptim::fir::ValueR(fctx->get_constant_value(
          std::move(vals),
          fctx->get_vec_type(elem_ty, vec_ty->getNumElements())));
    }
  }
  if (const auto *int_constant =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(value)) {
    return foptim::fir::ValueR(
        fctx->get_constant_int(to_apint(int_constant->getValue())));
  }
  if (nullptr != llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(value)) {
    return foptim::fir::ValueR(fctx->get_constant_null());
  }
  if (const auto *float_constant =
          llvm::dyn_cast_or_null<llvm::ConstantFP>(value)) {
    auto value = float_constant->getValue();
    auto *ty = float_constant->getType();

    if (ty->isFloatTy()) {
      return foptim::fir::ValueR(fctx->get_constant_value(
          value.convertToFloat(), fctx->get_float_type(32)));
    }
    if (ty->isDoubleTy()) {
      return foptim::fir::ValueR(fctx->get_constant_value(
          value.convertToDouble(), fctx->get_float_type(64)));
    }
    if (ty->isHalfTy()) {
      WARN_UNSUPPORTED_O(
          warned_f16_const,
          "[WARNING] Unsupported f16 const will still try to run with "
          "f32 const instead\n");
      return foptim::fir::ValueR(fctx->get_constant_value(
          value.convertToFloat(), fctx->get_float_type(32)));
    }
    if (ty->isX86_FP80Ty()) {
      WARN_UNSUPPORTED_O(
          warned_f80_const,
          "[WARNING] Unsupported x86_fp80 const will still try to run with "
          "f64 const instead\n");
      return foptim::fir::ValueR(fctx->get_constant_value(
          value.convertToDouble(), fctx->get_float_type(64)));
    }
  }
  if (nullptr != llvm::dyn_cast_or_null<llvm::Function>(value)) {
    return foptim::fir::ValueR(fctx->get_constant_value(fctx->get_function(
        fir_function_name(*llvm::cast<llvm::Function>(value)).c_str())));
  }
  if (const auto *vec_const =
          llvm::dyn_cast_or_null<llvm::ConstantDataVector>(value)) {
    auto num_elem = vec_const->getNumElements();
    auto *elemty = vec_const->getElementType();
    if (elemty->isFloatTy()) {
      foptim::IRVec<foptim::fir::ConstantValueR> vals;
      for (size_t i = 0; i < num_elem; i++) {
        vals.push_back(fctx->get_constant_value(vec_const->getElementAsFloat(i),
                                                fctx->get_float_type(32)));
      }
      return foptim::fir::ValueR(fctx->get_constant_value(
          std::move(vals),
          fctx->get_vec_type(foptim::fir::VectorType::SubType::Floating, 32,
                             num_elem)));
    }
    if (elemty->isDoubleTy()) {
      foptim::IRVec<foptim::fir::ConstantValueR> vals;
      for (size_t i = 0; i < num_elem; i++) {
        vals.push_back(fctx->get_constant_value(
            vec_const->getElementAsDouble(i), fctx->get_float_type(64)));
      }
      return foptim::fir::ValueR(fctx->get_constant_value(
          std::move(vals),
          fctx->get_vec_type(foptim::fir::VectorType::SubType::Floating, 64,
                             num_elem)));
    }
    if (elemty->isIntegerTy()) {
      auto width = elemty->getIntegerBitWidth();
      foptim::IRVec<foptim::fir::ConstantValueR> vals;
      for (size_t i = 0; i < num_elem; i++) {
        vals.push_back(fctx->get_constant_value(
            vec_const->getElementAsAPInt(i).getSExtValue(),
            fctx->get_int_type(width)));
      }
      return foptim::fir::ValueR(fctx->get_constant_value(
          std::move(vals),
          fctx->get_vec_type(foptim::fir::VectorType::SubType::Integer, width,
                             num_elem)));
    }
    llvm::errs() << *vec_const << "\n";
    TODO("impl");
  }
  if (const auto *constant =
          llvm::dyn_cast_or_null<llvm::ConstantAggregateZero>(value)) {
    // vectors
    if (auto *vec_ty =
            llvm::dyn_cast<llvm::FixedVectorType>(constant->getType())) {
      auto num_elem = vec_ty->getNumElements();
      auto *llvm_elem_ty = vec_ty->getElementType();
      auto *zero_elem = llvm::Constant::getNullValue(llvm_elem_ty);
      auto v_zero = convert_instr_arg(zero_elem, fctx, ffunc, builder,
                                      valueToValue, mod, b2b);

      foptim::IRVec<foptim::fir::ConstantValueR> vals;
      for (size_t i = 0; i < num_elem; i++) {
        vals.push_back(v_zero.as_constant());
      }

      foptim::fir::VectorType::SubType sub_ty =
          llvm_elem_ty->isFloatingPointTy()
              ? foptim::fir::VectorType::SubType::Floating
              : foptim::fir::VectorType::SubType::Integer;

      u32 width = llvm_elem_ty->isFloatingPointTy()
                      ? (llvm_elem_ty->isFloatTy() ? 32 : 64)
                      : llvm_elem_ty->getIntegerBitWidth();

      return foptim::fir::ValueR(fctx->get_constant_value(
          std::move(vals), fctx->get_vec_type(sub_ty, width, num_elem)));
    }

    llvm::errs() << constant << " " << typeid(constant).name() << "\n";
    llvm::errs() << *constant << "\n";
    (void)constant;
    TODO("impl const aggr zero");
  }
  if (llvm::isa<llvm::UndefValue>(value) ||
      llvm::isa<llvm::PoisonValue>(value)) {
    if (value->getType()->isFloatTy()) {
      return foptim::fir::ValueR(
          fctx->get_poisson_value(fctx->get_float_type(32)));
    }
    if (value->getType()->isDoubleTy()) {
      return foptim::fir::ValueR(
          fctx->get_poisson_value(fctx->get_float_type(64)));
    }
    if (auto *v = dyn_cast_or_null<llvm::VectorType>(value->getType())) {
      auto t = convert_type(v->getElementType(), fctx, mod);
      ASSERT(v->getElementCount().isFixed());
      return foptim::fir::ValueR(fctx->get_poisson_value(
          fctx->get_vec_type(t, v->getElementCount().getFixedValue())));
    }
    if (auto *v = dyn_cast_or_null<llvm::IntegerType>(value->getType())) {
      return foptim::fir::ValueR(
          fctx->get_poisson_value(fctx->get_int_type(v->getBitWidth())));
    }
    if (llvm::isa<llvm::PointerType>(value->getType())) {
      return foptim::fir::ValueR(fctx->get_poisson_value(fctx->get_ptr_type()));
    }
    llvm::errs() << value << " " << typeid(value).name() << "\n";
    llvm::errs() << *value << "\n";
    TODO("impl poision");
  }

  llvm::errs() << value << " " << typeid(value).name() << "\n";
  llvm::errs() << *value << "\n";
  TODO("IDK HOW TO HANDLE THIS ARG");
}

foptim::fir::TypeR convert_func_type(const llvm::FunctionType *v,
                                     const llvm::AttributeList *attrs_a,
                                     const llvm::AttributeList *attrs_b,
                                     foptim::fir::Context &ctx,
                                     llvm::Module &module) {
  auto rets = convert_ret_types(v->getReturnType(), ctx, module);

  foptim::IRVec<foptim::fir::TypeR> args;
  foptim::IRVec<foptim::fir::FunctionType::ByVal> byval;
  args.reserve(v->getNumParams());
  const auto &dl = module.getDataLayout();
  for (size_t i = 0; i < v->getNumParams(); i++) {
    auto *param = v->getParamType(i);
    if (param->isAggregateType()) {
      foptim::TVec<Leaf> leaves;
      collect_leaves(param, 0, ctx, module, leaves);
      for (const auto &leaf : leaves) {
        args.push_back(leaf.ty);
        byval.push_back({});
      }
      continue;
    }
    args.push_back(convert_type(param, ctx, module));
    foptim::fir::FunctionType::ByVal bv{};
    for (const auto *attrs : {attrs_a, attrs_b}) {
      if (attrs == nullptr || bv.size != 0 ||
          !attrs->hasParamAttr(i, llvm::Attribute::ByVal)) {
        continue;
      }
      auto *bty = attrs->getParamByValType(i);
      if (bty == nullptr) {
        continue;
      }
      bv.size =
          static_cast<foptim::u32>(dl.getTypeAllocSize(bty).getFixedValue());
      const auto given = attrs->getParamAlignment(i);
      bv.align = std::max<foptim::u32>(
          8, given ? given->value() : dl.getABITypeAlign(bty).value());
    }
    byval.push_back(bv);
  }
  return ctx->get_func_ty(std::span<const foptim::fir::TypeR>{rets}, args,
                          byval);
}

foptim::fir::TypeR convert_type(llvm::Type *any_ty, foptim::fir::Context &ctx,
                                llvm::Module &module) {
  if (auto *v = llvm::dyn_cast_or_null<llvm::IntegerType>(any_ty)) {
    return ctx->get_int_type(v->getBitWidth());
  }
  if (any_ty->isFloatTy()) {
    return ctx->get_float_type(32);
  }
  if (any_ty->isDoubleTy()) {
    return ctx->get_float_type(64);
  }
  if (any_ty->isHalfTy()) {
    WARN_UNSUPPORTED_O(
        warned_f16_ty,
        "[WARNING] Unsupported f16 ty will still try to run with "
        "f32 type instead\n");
    return ctx->get_float_type(32);
  }
  if (any_ty->isX86_FP80Ty()) {
    WARN_UNSUPPORTED_O(
        warned_f80_ty,
        "[WARNING] Unsupported f16 ty will still try to run with "
        "f32 type instead\n");
    return ctx->get_float_type(64);
  }
  if (llvm::dyn_cast_or_null<llvm::PointerType>(any_ty) != nullptr) {
    return ctx->get_ptr_type();
  }
  if (any_ty->isVoidTy()) {
    return ctx->get_void_type();
  }
  if (auto *v = llvm::dyn_cast_or_null<llvm::FunctionType>(any_ty)) {
    return convert_func_type(v, nullptr, nullptr, ctx, module);
  }
  if (auto *v = llvm::dyn_cast_or_null<llvm::VectorType>(any_ty)) {
    auto sub_type = convert_type(v->getElementType(), ctx, module);
    auto maybe_num = v->getElementCount();
    ASSERT(maybe_num.isFixed());
    auto num = maybe_num.getFixedValue();

    ASSERT(sub_type->is_float() || sub_type->is_int() || sub_type->is_ptr());
    return ctx->get_vec_type(sub_type, num);
  }

  llvm::errs() << "FAILED TO CONVERT LLVM IR TYPE TO NORMAL TYPE TODO\n";
  llvm::errs() << *any_ty << "\n" << "TODO\n";
  std::abort();
}

foptim::IRVec<foptim::fir::TypeR> convert_ret_types(llvm::Type *ret,
                                                    foptim::fir::Context &ctx,
                                                    llvm::Module &module,
                                                    bool fit_ret_regs) {
  foptim::IRVec<foptim::fir::TypeR> res;
  if (ret->isAggregateType()) {
    foptim::TVec<Leaf> leaves;
    collect_leaves(ret, 0, ctx, module, leaves);
    u32 n_int = 0;
    u32 n_sse = 0;
    for (const auto &leaf : leaves) {
      res.push_back(leaf.ty);
      (leaf.ty->is_float() || leaf.ty->is_vec() ? n_sse : n_int)++;
    }
    if (fit_ret_regs && (n_int > 2 || n_sse > 2)) {
      IMPL("aggregate result that does not fit the return registers");
    }
    if (res.empty()) {
      res.push_back(ctx->get_void_type());
    }
  } else {
    res.push_back(convert_type(ret, ctx, module));
  }
  return res;
}

// Scalar leaves of any LLVM value of aggregate type.
foptim::TVec<foptim::fir::ValueR> agg_leaves(const llvm::Value *value,
                                             foptim::fir::Context &fctx,
                                             foptim::fir::FunctionR ffunc,
                                             foptim::fir::Builder &builder,
                                             V2VMap &valueToValue,
                                             llvm::Module &mod, B2BMap &b2b) {
  if (valueToValue.contains_agg(value)) {
    return valueToValue.agg_at(value);
  }
  foptim::TVec<foptim::fir::ValueR> res;
  if (const auto *c = llvm::dyn_cast<llvm::Constant>(value)) {
    auto *ty = value->getType();
    u32 n = ty->isStructTy() ? ty->getStructNumElements()
                             : ty->getArrayNumElements();
    for (u32 i = 0; i < n; i++) {
      const auto *sub = c->getAggregateElement(i);
      if (sub->getType()->isAggregateType()) {
        for (auto v :
             agg_leaves(sub, fctx, ffunc, builder, valueToValue, mod, b2b)) {
          res.push_back(v);
        }
      } else {
        res.push_back(convert_instr_arg(sub, fctx, ffunc, builder, valueToValue,
                                        mod, b2b));
      }
    }
    return res;
  }
  llvm::errs() << *value << "\n";
  TODO("unhandled aggregate value");
}

// Address of a leaf at a byte offset from the base pointer.
foptim::fir::ValueR leaf_addr(foptim::fir::ValueR ptr, u64 offset,
                              foptim::fir::Context &fctx,
                              foptim::fir::Builder &builder) {
  if (offset == 0) {
    return ptr;
  }
  return builder.build_ptr_add(
      ptr, foptim::fir::ValueR{fctx->get_constant_int(offset, 64)});
}

// Builds the call. An aggregate result is one result per leaf, they are put
// into leaves and the returned value is not meaningful.
foptim::fir::ValueR emit_call(const llvm::CallBase *call,
                              foptim::fir::ValueR function_ptr,
                              foptim::TVec<foptim::fir::ValueR> &args,
                              foptim::TVec<foptim::fir::ValueR> &leaves,
                              foptim::fir::Context &fctx,
                              foptim::fir::Builder &builder,
                              llvm::Module &mod) {
  auto *ret_type = call->getFunctionType()->getReturnType();
  const auto call_attrs = call->getAttributes();
  const llvm::Function *callee_fn = call->getCalledFunction();
  const auto callee_attrs =
      callee_fn != nullptr ? callee_fn->getAttributes() : llvm::AttributeList{};
  auto func_type_foptim = convert_func_type(
      call->getFunctionType(), &call_attrs, &callee_attrs, fctx, mod);
  if (!ret_type->isAggregateType()) {
    return builder.build_call(function_ptr, func_type_foptim,
                              convert_type(ret_type, fctx, mod), args);
  }
  auto rets = convert_ret_types(ret_type, fctx, mod);
  auto instr =
      builder.build_call(function_ptr, func_type_foptim,
                         std::span<const foptim::fir::TypeR>{rets}, args);
  if (count_leaves(ret_type) != 0) {
    for (foptim::u32 i = 0; i < rets.size(); i++) {
      leaves.push_back(instr.result(i));
    }
  }
  return foptim::fir::ValueR{fctx->get_poisson_value(fctx->get_void_type())};
}

// An aggregate argument is passed as its leaves.
void push_call_arg(const llvm::Value *arg,
                   foptim::TVec<foptim::fir::ValueR> &args,
                   foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                   foptim::fir::Builder &builder, V2VMap &valueToValue,
                   llvm::Module &mod, B2BMap &b2b) {
  if (arg->getType()->isAggregateType()) {
    for (auto v :
         agg_leaves(arg, fctx, ffunc, builder, valueToValue, mod, b2b)) {
      args.push_back(v);
    }
    return;
  }
  args.push_back(
      convert_instr_arg(arg, fctx, ffunc, builder, valueToValue, mod, b2b));
}

// GEP indices are sign extended to pointer width, so narrower indices must be
// extended before they are multiplied and added to the pointer
// what an alias finally points at, through alias chains (a D1 destructor alias
// of a D2 alias of the base class destructor)
const llvm::Constant *resolve_alias_chain(const llvm::GlobalAlias *a) {
  const llvm::Constant *c = a->getAliasee();
  while (const auto *next = llvm::dyn_cast<llvm::GlobalAlias>(c)) {
    c = next->getAliasee();
  }
  return c;
}

foptim::fir::ValueR convert_gep_index(const llvm::Value *index,
                                      foptim::fir::Context &fctx,
                                      foptim::fir::FunctionR ffunc,
                                      foptim::fir::Builder &builder,
                                      V2VMap &valueToValue, llvm::Module &mod,
                                      B2BMap &b2b) {
  auto *int_ty = llvm::dyn_cast<llvm::IntegerType>(index->getType());
  if (int_ty == nullptr || int_ty->getBitWidth() >= 64) {
    return convert_instr_arg(index, fctx, ffunc, builder, valueToValue, mod,
                             b2b);
  }
  if (const auto *c = llvm::dyn_cast<llvm::ConstantInt>(index)) {
    return foptim::fir::ValueR{fctx->get_constant_int(c->getSExtValue(), 64)};
  }
  auto arg =
      convert_instr_arg(index, fctx, ffunc, builder, valueToValue, mod, b2b);
  return builder.build_sext(arg, fctx->get_int_type(64));
}

void convert_alloca(const llvm::Instruction *any_instr,
                    const llvm::AllocaInst *alloca_instr,
                    foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                    foptim::fir::Builder &builder, V2VMap &valueToValue,
                    llvm::Module &mod, B2BMap &b2b) {
  // auto mod = instr->getModule();
  auto datalayout = mod.getDataLayout();

  auto *llvm_type = alloca_instr->getAllocatedType();
  auto alloc_size = datalayout.getTypeAllocSize(llvm_type);
  ASSERT(!alloc_size.isScalable());
  auto type_size = alloc_size.getFixedValue();

  const auto *array_size = alloca_instr->getArraySize();
  const auto *count = llvm::dyn_cast<llvm::ConstantInt>(array_size);
  foptim::fir::ValueR size_value;
  if (count != nullptr) {
    size_value = foptim::fir::ValueR(
        fctx->get_constant_int(type_size * count->getZExtValue(), 32));
  } else {
    auto n_elems = convert_gep_index(array_size, fctx, ffunc, builder,
                                     valueToValue, mod, b2b);
    size_value = builder.build_int_mul(
        n_elems, foptim::fir::ValueR(fctx->get_constant_int(type_size, 64)));
  }
  auto alloca = builder.build_alloca(size_value);

  if (!llvm_type->isAggregateType() && count != nullptr && count->isOne()) {
    auto type = convert_type(llvm_type, fctx, mod);
    alloca.as_instr()->extra_type = type;
  }
  valueToValue.insert({any_instr, alloca});
}

void convert_gep(const llvm::Instruction *any_instr,
                 const llvm::GetElementPtrInst *gep_instr,
                 foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                 foptim::fir::Builder &builder, V2VMap &valueToValue,
                 llvm::Module &mod, B2BMap &b2b) {
  auto ptr = convert_instr_arg(gep_instr->getPointerOperand(), fctx, ffunc,
                               builder, valueToValue, mod, b2b);
  foptim::TVec<llvm::Value *> args = {};
  auto datalayout = mod.getDataLayout();
  auto result_value = ptr;
  auto *indexed_type = llvm::GetElementPtrInst::getIndexedType(
      gep_instr->getSourceElementType(), args);

  if (indexed_type->isStructTy() || indexed_type->isArrayTy()) {
    ASSERT(gep_instr->getNumIndices() >= 1);
    {  // first the index into the struct*
      auto offset_struct_ptr_foptim =
          convert_gep_index(gep_instr->indices().begin()->get(), fctx, ffunc,
                            builder, valueToValue, mod, b2b);

      auto arg_mul_ptr = datalayout.getTypeAllocSize(indexed_type);

      ASSERT(arg_mul_ptr.isFixed())
      auto arg_mul_ptr_value =
          fctx->get_constant_int(arg_mul_ptr.getFixedValue(), 32);
      auto mul = builder.build_int_mul(offset_struct_ptr_foptim,
                                       foptim::fir::ValueR(arg_mul_ptr_value),
                                       true, true);
      result_value = builder.build_ptr_add(
          result_value, mul, gep_instr->isInBounds(),
          gep_instr->hasNoUnsignedWrap(), gep_instr->hasNoUnsignedSignedWrap());
    }
    for (const auto *index_it = gep_instr->indices().begin() + 1;
         index_it != gep_instr->indices().end(); index_it++) {
      if (indexed_type->isStructTy()) {  // index into strut
        auto *struct_type =
            llvm::dyn_cast_or_null<llvm::StructType>(indexed_type);
        ASSERT(struct_type);

        auto offset_struct =
            llvm::dyn_cast_or_null<llvm::ConstantInt>(index_it->get())
                ->getZExtValue();
        auto arg_offset = datalayout.getStructLayout(struct_type)
                              ->getElementOffset(offset_struct);
        auto arg_offset_foptim =
            fctx->get_constant_int(arg_offset.getFixedValue(), 32);
        result_value = builder.build_ptr_add(
            result_value, foptim::fir::ValueR{arg_offset_foptim},
            gep_instr->isInBounds(), gep_instr->hasNoUnsignedWrap(),
            gep_instr->hasNoUnsignedSignedWrap());
        indexed_type = struct_type->getElementType(offset_struct);
      } else if (indexed_type->isArrayTy()) {  // index into array
        auto *array_type =
            llvm::dyn_cast_or_null<llvm::ArrayType>(indexed_type);
        ASSERT(array_type);
        auto offset_struct_ptr_foptim = convert_gep_index(
            index_it->get(), fctx, ffunc, builder, valueToValue, mod, b2b);
        auto arg_mul_ptr =
            datalayout.getTypeAllocSize(array_type->getElementType());
        ASSERT(arg_mul_ptr.isFixed())
        auto arg_mul_ptr_value =
            fctx->get_constant_int(arg_mul_ptr.getFixedValue(), 32);
        auto mul = builder.build_int_mul(offset_struct_ptr_foptim,
                                         foptim::fir::ValueR(arg_mul_ptr_value),
                                         true, true);
        result_value =
            builder.build_ptr_add(result_value, mul, gep_instr->isInBounds(),
                                  gep_instr->hasNoUnsignedWrap(),
                                  gep_instr->hasNoUnsignedSignedWrap());
        indexed_type = array_type->getElementType();
      }
    }
  } else {
    ASSERT(gep_instr->getNumIndices() == 1);
    auto arg_foptim =
        convert_gep_index(gep_instr->indices().begin()->get(), fctx, ffunc,
                          builder, valueToValue, mod, b2b);
    auto arg_mul = datalayout.getTypeAllocSize(indexed_type);
    ASSERT(arg_mul.isFixed())
    auto arg_mul_value = fctx->get_constant_int(arg_mul.getFixedValue(), 32);
    auto mul = builder.build_int_mul(
        arg_foptim, foptim::fir::ValueR(arg_mul_value), true, true);
    result_value = builder.build_ptr_add(
        result_value, mul, gep_instr->isInBounds(),
        gep_instr->hasNoUnsignedWrap(), gep_instr->hasNoUnsignedSignedWrap());
  }

  valueToValue.insert({any_instr, result_value});
}

void convert_branch(const llvm::Instruction *branch_instr,
                    foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                    foptim::fir::Builder &builder, V2VMap &valueToValue,
                    llvm::Module &mod, B2BMap &b2b) {
  if (const auto *c = llvm::dyn_cast<llvm::UncondBrInst>(branch_instr)) {
    auto target = b2b.at(c->getSuccessor(0));
    builder.build_branch(target);
    return;
  }
  if (branch_instr->getNumSuccessors() == 2) {
    auto cond = convert_instr_arg(branch_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto target1 = b2b.at(branch_instr->getSuccessor(0));
    auto target2 = b2b.at(branch_instr->getSuccessor(1));
    builder.build_cond_branch(cond, target1, target2);
    return;
  }
  // UNREACH
}

void convert_switch(llvm::SwitchInst *switch_instr, foptim::fir::Context &fctx,
                    foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
                    V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b) {
#if LLVM_VERSION_MAJOR < 21
  auto defaultDest =
      foptim::fir::BasicBlock{foptim::fir::BasicBlock::invalid()};
  if (!switch_instr->defaultDestUndefined()) {
    defaultDest = b2b.at(switch_instr->getDefaultDest());
  }
#else
  auto defaultDest = b2b.at(switch_instr->getDefaultDest());
#endif

  foptim::TVec<std::pair<foptim::fir::ConstantValueR, foptim::fir::BasicBlock>>
      cases;
  for (auto cass : switch_instr->cases()) {
    const auto *case_llvm_value = cass.getCaseValue();
    auto target_bb = b2b.at(cass.getCaseSuccessor());
    cases.emplace_back(
        fctx->get_constant_int(to_apint(case_llvm_value->getValue())),
        target_bb);
  }

  auto value = convert_instr_arg(switch_instr->getCondition(), fctx, ffunc,
                                 builder, valueToValue, mod, b2b);

  builder.build_switch(value, cases, defaultDest);
}

void convert_call(const llvm::Instruction *any_instr,
                  const llvm::CallInst *call_instr, foptim::fir::Context &fctx,
                  foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
                  V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b) {
  foptim::TVec<foptim::fir::ValueR> args = {};
  if (call_instr->isInlineAsm()) {
    const auto *as =
        llvm::cast<llvm::InlineAsm>(call_instr->getCalledOperand());
    const foptim::u32 asm_entry = asm_ids->at(as);
    const auto &info = fctx->asm_info(asm_entry);
    bool pure = !info.sideeffect && !info.mem_clobber &&
                !call_instr->getType()->isVoidTy();
    for (const auto &op : info.operands) {
      pure = pure && op.cls != foptim::fir::AsmOperandClass::Mem;
    }
    const auto asm_id = foptim::fir::ValueR{
        fctx->get_constant_int(static_cast<foptim::i128>(asm_entry), 32)};
    for (size_t i = 0; i < call_instr->arg_size(); i++) {
      push_call_arg(call_instr->getArgOperand(i), args, fctx, ffunc, builder,
                    valueToValue, mod, b2b);
    }
    auto *ret_type = call_instr->getType();
    foptim::IRVec<foptim::fir::TypeR> rets;
    if (ret_type->isAggregateType()) {
      // outputs are not return registers, any number is fine
      rets = convert_ret_types(ret_type, fctx, mod, false);
    } else {
      rets.push_back(convert_type(ret_type, fctx, mod));
    }
    auto instr = builder.build_inline_asm(
        asm_id, args, std::span<const foptim::fir::TypeR>{rets}, pure);
    if (ret_type->isVoidTy() || count_leaves(ret_type) == 0) {
      return;
    }
    if (ret_type->isAggregateType()) {
      foptim::TVec<foptim::fir::ValueR> leaves;
      for (foptim::u32 i = 0; i < rets.size(); i++) {
        leaves.push_back(instr.result(i));
      }
      valueToValue.insert_agg(any_instr, std::move(leaves));
    } else {
      valueToValue.insert({any_instr, instr.result()});
    }
    return;
  }
  if (const auto *c = call_instr->getCalledFunction()) {
    if (c->getName().starts_with("llvm.experimental.noalias.scope.decl") ||
        c->getName().starts_with("llvm.assume") ||
        c->getName().starts_with("llvm.prefetch") ||
        c->getName().starts_with("llvm.invariant.start") ||
        c->getName().starts_with("llvm.invariant.end")) {
      return;
    }
    if (c->getName().starts_with("llvm.ptrmask")) {
      if (call_instr->getArgOperand(1)->getType()->getIntegerBitWidth() != 64) {
        IMPL("llvm.ptrmask with a mask that is not 64 bit");
      }
      auto ptr = convert_instr_arg(call_instr->getArgOperand(0), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);
      auto mask = convert_instr_arg(call_instr->getArgOperand(1), fctx, ffunc,
                                    builder, valueToValue, mod, b2b);
      auto addr =
          builder.build_conversion_op(ptr, fctx->get_int_type(64),
                                      foptim::fir::ConversionSubType::PtrToInt);
      auto masked = builder.build_binary_op(
          addr, mask, foptim::fir::BinaryInstrSubType::And);
      valueToValue.insert(
          {any_instr, builder.build_conversion_op(
                          masked, fctx->get_ptr_type(),
                          foptim::fir::ConversionSubType::IntToPtr)});
      return;
    }
    // dynamic allocas are only freed on return
    if (c->getName().starts_with("llvm.stackrestore")) {
      return;
    }
    if (c->getName().starts_with("llvm.stacksave")) {
      valueToValue.insert(
          {any_instr, foptim::fir::ValueR(fctx->get_constant_null())});
      return;
    }
    // the frames of callers are not walked, LangRef allows null for them
    if (c->getName().starts_with("llvm.frameaddress")) {
      const auto *level =
          llvm::dyn_cast<llvm::ConstantInt>(call_instr->getArgOperand(0));
      if (level != nullptr && level->isZero()) {
        valueToValue.insert(
            {any_instr, builder.build_intrinsic(
                            foptim::fir::IntrinsicSubType::FrameAddress,
                            fctx->get_ptr_type())});
      } else {
        valueToValue.insert(
            {any_instr, foptim::fir::ValueR(fctx->get_constant_null())});
      }
      return;
    }
    if (c->getName().starts_with("llvm.sqrt.")) {
      auto res = builder.build_unary_op(
          convert_instr_arg(call_instr->getOperand(0), fctx, ffunc, builder,
                            valueToValue, mod, b2b),
          foptim::fir::UnaryInstrSubType::FloatSqrt);
      valueToValue.insert({any_instr, res});
      return;
    }
    if (detect_libfunc(*c, fctx.config->optim.assume_cstdlib_beheaviour) ==
            foptim::fir::LibFunc::PosixMemalign &&
        fctx->has_function(foptim::fir::PosixMemalignHelper)) {
      // the out pointer keeps its old value on failure
      auto helper = fctx->get_function(foptim::fir::PosixMemalignHelper);
      auto out = convert_instr_arg(call_instr->getOperand(0), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);
      foptim::fir::ValueR args[] = {
          convert_instr_arg(call_instr->getOperand(1), fctx, ffunc, builder,
                            valueToValue, mod, b2b),
          convert_instr_arg(call_instr->getOperand(2), fctx, ffunc, builder,
                            valueToValue, mod, b2b),
      };
      auto ptr_ty = fctx->get_ptr_type();
      auto i32 = fctx->get_int_type(32);
      auto old = builder.build_load(ptr_ty, out, false, false);
      const foptim::fir::TypeR rets[] = {ptr_ty, i32};
      auto call = builder.build_call(
          foptim::fir::ValueR{fctx->get_constant_value(helper)},
          helper->func_ty, rets, args);
      auto ok = builder.build_int_cmp(
          call.result(1),
          foptim::fir::ValueR{fctx->get_constant_value(foptim::i128{0}, i32)},
          foptim::fir::ICmpInstrSubType::EQ);
      builder.build_store(out,
                          builder.build_select(ptr_ty, ok, call.result(0), old),
                          false, false);
      valueToValue.insert({any_instr, call.result(1)});
      return;
    }
    if (detect_libfunc(*c, fctx.config->optim.assume_cstdlib_beheaviour) ==
        foptim::fir::LibFunc::Sqrt) {
      auto res = builder.build_unary_op(
          convert_instr_arg(call_instr->getOperand(0), fctx, ffunc, builder,
                            valueToValue, mod, b2b),
          foptim::fir::UnaryInstrSubType::FloatSqrt);
      valueToValue.insert({any_instr, res});
      return;
    }
  }
  for (size_t i = 0; i < call_instr->getNumOperands() - 1; i++) {
    push_call_arg(call_instr->getOperand(i), args, fctx, ffunc, builder,
                  valueToValue, mod, b2b);
  }

  auto function_ptr = convert_instr_arg(call_instr->getCalledOperand(), fctx,
                                        ffunc, builder, valueToValue, mod, b2b);
  foptim::TVec<foptim::fir::ValueR> leaves;
  auto res =
      emit_call(call_instr, function_ptr, args, leaves, fctx, builder, mod);
  if (call_instr->getType()->isAggregateType()) {
    valueToValue.insert_agg(any_instr, std::move(leaves));
  } else {
    valueToValue.insert({any_instr, res});
  }
}

void convert_shuffle(const llvm::Instruction *any_instr,
                     const llvm::ShuffleVectorInst *shuffle_instr,
                     foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                     foptim::fir::Builder &builder, V2VMap &valueToValue,
                     llvm::Module &mod, B2BMap &b2b) {
  (void)any_instr;
  (void)fctx;
  (void)ffunc;
  (void)builder;
  (void)valueToValue;
  (void)mod;
  (void)b2b;

  ASSERT(shuffle_instr->getNumOperands() == 2);
  auto res_type = convert_type(shuffle_instr->getType(), fctx, mod);

  auto v1 = convert_instr_arg(shuffle_instr->getOperand(0), fctx, ffunc,
                              builder, valueToValue, mod, b2b);
  auto v2 = convert_instr_arg(shuffle_instr->getOperand(1), fctx, ffunc,
                              builder, valueToValue, mod, b2b);
  auto mask_ref = shuffle_instr->getShuffleMask();
  foptim::IRVec<foptim::fir::ConstantValueR> mask_data;
  mask_data.reserve(mask_ref.size());
  for (auto mask_val : mask_ref) {
    mask_data.push_back(fctx->get_constant_int(mask_val, 32));
  }
  auto mask = foptim::fir::ValueR{fctx->get_constant_value(
      std::move(mask_data),
      fctx->get_vec_type(foptim::fir::VectorType::SubType::Integer, 32,
                         res_type->as_vec().member_number))};
  auto res = builder.build_vector_op(v1, v2, mask, res_type,
                                     foptim::fir::VectorISubType::Shuffle);
  valueToValue.insert({any_instr, res});
}

void convert_invoke(const llvm::Instruction *any_instr,
                    const llvm::InvokeInst *invoke_instr,
                    foptim::fir::Context &fctx, foptim::fir::FunctionR ffunc,
                    foptim::fir::Builder &builder, V2VMap &valueToValue,
                    llvm::Module &mod, B2BMap &b2b) {
  foptim::TVec<foptim::fir::ValueR> args = {};
  for (size_t i = 0; i < invoke_instr->getNumOperands() - 3; i++) {
    push_call_arg(invoke_instr->getOperand(i), args, fctx, ffunc, builder,
                  valueToValue, mod, b2b);
  }

  auto function_ptr = convert_instr_arg(invoke_instr->getCalledOperand(), fctx,
                                        ffunc, builder, valueToValue, mod, b2b);
  WARN_UNSUPPORTED_O(warned_invoke,
                     "[WARNING] Unsupported invoke instruction will try to run "
                     "with it as normal call\n");
  foptim::TVec<foptim::fir::ValueR> leaves;
  auto res =
      emit_call(invoke_instr, function_ptr, args, leaves, fctx, builder, mod);
  if (invoke_instr->getType()->isAggregateType()) {
    valueToValue.insert_agg(any_instr, std::move(leaves));
  } else {
    valueToValue.insert({any_instr, res});
  }
  auto cond = foptim::fir::ValueR{fctx->get_constant_int(1, 1)};
  auto targNorm = b2b.at(invoke_instr->getNormalDest());
  auto targExc = b2b.at(invoke_instr->getUnwindDest());
  // we generate a conditional branch here since this simplifies some other
  // stuff in which we assume that the terminator of this block jumps to all
  // actual successors of this block as they are defined in llvm
  builder.build_cond_branch(cond, targNorm, targExc);
}

void convert_landingpad(const llvm::Instruction *any_instr,
                        const llvm::LandingPadInst *instr,
                        foptim::fir::Context &fctx,
                        foptim::fir::Builder &builder, V2VMap &valueToValue,
                        llvm::Module &mod) {
  generate_trap(fctx);
  auto target_func = fctx->get_function("abort");
  WARN_UNSUPPORTED_O(
      warned_landing_pad,
      "[WARNING] Unsupported landingpad instruction will try to run "
      "with just aborting\n");
  auto ret_type = target_func->func_ty->as_func().return_type();
  builder.build_call(foptim::fir::ValueR{fctx->get_constant_value(target_func)},
                     target_func->func_ty, ret_type, {});

  foptim::TVec<Leaf> info;
  collect_leaves(instr->getType(), 0, fctx, mod, info);
  foptim::TVec<foptim::fir::ValueR> leaves;
  for (const auto &leaf : info) {
    leaves.emplace_back(fctx->get_poisson_value(leaf.ty));
  }
  valueToValue.insert_agg(any_instr, std::move(leaves));
}

bool module_has_eh_instr(const llvm::Module &mod) {
  for (const auto &func : mod) {
    for (const auto &bb : func) {
      for (const auto &instr : bb) {
        if (llvm::isa<llvm::LandingPadInst>(instr) ||
            llvm::isa<llvm::ResumeInst>(instr)) {
          return true;
        }
      }
    }
  }
  return false;
}

bool module_has_frem(const llvm::Module &mod) {
  for (const auto &func : mod) {
    for (const auto &bb : func) {
      for (const auto &instr : bb) {
        if (instr.getOpcode() == llvm::Instruction::FRem) {
          return true;
        }
      }
    }
  }
  return false;
}

void convert_resume(foptim::fir::Context &fctx, foptim::fir::Builder &builder) {
  generate_trap(fctx);
  auto target_func = fctx->get_function("abort");
  WARN_UNSUPPORTED_O(warned_resume,
                     "[WARNING] Unsupported resume instruction will try to run "
                     "with just aborting\n");
  builder.build_call(foptim::fir::ValueR{fctx->get_constant_value(target_func)},
                     target_func->func_ty,
                     target_func->func_ty->as_func().return_type(), {});
  builder.build_unreach();
}

bool convert_fcmp(const llvm::Instruction *any_instr,
                  const llvm::FCmpInst *cmp_inst, foptim::fir::Context &fctx,
                  foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
                  V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b) {
  auto a = convert_instr_arg(cmp_inst->getOperand(0), fctx, ffunc, builder,
                             valueToValue, mod, b2b);
  auto b = convert_instr_arg(cmp_inst->getOperand(1), fctx, ffunc, builder,
                             valueToValue, mod, b2b);

  foptim::fir::FCmpInstrSubType pred = foptim::fir::FCmpInstrSubType::AlwTrue;
  switch (cmp_inst->getPredicate()) {
    case llvm::CmpInst::FCMP_FALSE:
      pred = foptim::fir::FCmpInstrSubType::AlwFalse;
      break;
    case llvm::CmpInst::FCMP_OEQ:
      pred = foptim::fir::FCmpInstrSubType::OEQ;
      break;
    case llvm::CmpInst::FCMP_OGT:
      pred = foptim::fir::FCmpInstrSubType::OGT;
      break;
    case llvm::CmpInst::FCMP_OGE:
      pred = foptim::fir::FCmpInstrSubType::OGE;
      break;
    case llvm::CmpInst::FCMP_OLT:
      pred = foptim::fir::FCmpInstrSubType::OLT;
      break;
    case llvm::CmpInst::FCMP_OLE:
      pred = foptim::fir::FCmpInstrSubType::OLE;
      break;
    case llvm::CmpInst::FCMP_ONE:
      pred = foptim::fir::FCmpInstrSubType::ONE;
      break;
    case llvm::CmpInst::FCMP_ORD:
      pred = foptim::fir::FCmpInstrSubType::ORD;
      break;
    case llvm::CmpInst::FCMP_UNO:
      pred = foptim::fir::FCmpInstrSubType::UNO;
      break;
    case llvm::CmpInst::FCMP_UEQ:
      pred = foptim::fir::FCmpInstrSubType::UEQ;
      break;
    case llvm::CmpInst::FCMP_UGT:
      pred = foptim::fir::FCmpInstrSubType::UGT;
      break;
    case llvm::CmpInst::FCMP_UGE:
      pred = foptim::fir::FCmpInstrSubType::UGE;
      break;
    case llvm::CmpInst::FCMP_ULT:
      pred = foptim::fir::FCmpInstrSubType::ULT;
      break;
    case llvm::CmpInst::FCMP_ULE:
      pred = foptim::fir::FCmpInstrSubType::ULE;
      break;
    case llvm::CmpInst::FCMP_UNE:
      pred = foptim::fir::FCmpInstrSubType::UNE;
      break;
    case llvm::CmpInst::FCMP_TRUE:
      pred = foptim::fir::FCmpInstrSubType::AlwTrue;
      break;
    case llvm::CmpInst::BAD_FCMP_PREDICATE: {
    }
    default:
      UNREACH();
  }
  auto res = builder.build_float_cmp(a, b, pred);
  valueToValue.insert({any_instr, res});
  return true;
}

bool convert_icmp(const llvm::Instruction *any_instr,
                  const llvm::ICmpInst *cmp_inst, foptim::fir::Context &fctx,
                  foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
                  V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b) {
  auto a = convert_instr_arg(cmp_inst->getOperand(0), fctx, ffunc, builder,
                             valueToValue, mod, b2b);
  auto b = convert_instr_arg(cmp_inst->getOperand(1), fctx, ffunc, builder,
                             valueToValue, mod, b2b);
  foptim::fir::ICmpInstrSubType pred = foptim::fir::ICmpInstrSubType::EQ;
  switch (cmp_inst->getPredicate()) {
    case llvm::CmpInst::ICMP_UGE:
      pred = foptim::fir::ICmpInstrSubType::UGE;
      break;
    case llvm::CmpInst::ICMP_SLE:
      pred = foptim::fir::ICmpInstrSubType::SLE;
      break;
    case llvm::CmpInst::ICMP_ULE:
      pred = foptim::fir::ICmpInstrSubType::ULE;
      break;
    case llvm::CmpInst::ICMP_SGE:
      pred = foptim::fir::ICmpInstrSubType::SGE;
      break;
    case llvm::CmpInst::ICMP_EQ:
      pred = foptim::fir::ICmpInstrSubType::EQ;
      break;
    case llvm::CmpInst::ICMP_NE:
      pred = foptim::fir::ICmpInstrSubType::NE;
      break;
    case llvm::CmpInst::ICMP_UGT:
      pred = foptim::fir::ICmpInstrSubType::UGT;
      break;
    case llvm::CmpInst::ICMP_SGT:
      pred = foptim::fir::ICmpInstrSubType::SGT;
      break;
    case llvm::CmpInst::ICMP_ULT:
      pred = foptim::fir::ICmpInstrSubType::ULT;
      break;
    case llvm::CmpInst::ICMP_SLT:
      pred = foptim::fir::ICmpInstrSubType::SLT;
      break;
    default:
      UNREACH();
  }
  auto res = builder.build_int_cmp(a, b, pred);
  res.as_instr()->SameSign = cmp_inst->hasSameSign();
  valueToValue.insert({any_instr, res});
  return true;
}

void convert(llvm::Instruction *any_instr, foptim::fir::Context &fctx,
             foptim::fir::FunctionR ffunc, foptim::fir::Builder &builder,
             V2VMap &valueToValue, llvm::Module &mod, B2BMap &b2b) {
  auto op_code = any_instr->getOpcode();
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::ReturnInst>(any_instr)) {
    if (auto *v = instr->getReturnValue()) {
      if (v->getType()->isAggregateType()) {
        auto leaves =
            agg_leaves(v, fctx, ffunc, builder, valueToValue, mod, b2b);
        if (leaves.empty()) {
          builder.build_return();
        } else {
          builder.build_return(leaves);
        }
      } else {
        builder.build_return(
            convert_instr_arg(v, fctx, ffunc, builder, valueToValue, mod, b2b));
      }
    } else {
      builder.build_return();
    }
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::StoreInst>(any_instr)) {
    assert(instr->getNumOperands() == 2);
    if (instr->getOperand(0)->getType()->isAggregateType()) {
      auto leaves = agg_leaves(instr->getOperand(0), fctx, ffunc, builder,
                               valueToValue, mod, b2b);
      auto ptr = convert_instr_arg(instr->getOperand(1), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
      foptim::TVec<Leaf> info;
      collect_leaves(instr->getOperand(0)->getType(), 0, fctx, mod, info);
      for (size_t i = 0; i < leaves.size(); i++) {
        auto addr = leaf_addr(ptr, info[i].offset, fctx, builder);
        builder.build_store(addr, leaves[i], instr->isAtomic(),
                            instr->isVolatile());
      }
      return;
    }
    auto value = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    auto ptr = convert_instr_arg(instr->getOperand(1), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto store =
        builder.build_store(ptr, value, instr->isAtomic(), instr->isVolatile());
    attach_access_meta(any_instr, store, ffunc);
    valueToValue.insert({any_instr, store});
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::FPExtInst>(any_instr)) {
    assert(instr->getNumOperands() == 1);
    auto value = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    auto *dest_type = instr->getDestTy();
    auto fir_dest = convert_type(dest_type, fctx, mod);
    if (value.get_type() == fir_dest) {
      // long double is f64, so f80 <-> f64 is no conversion
      valueToValue.insert({any_instr, value});
      return;
    }
    auto conver = builder.build_conversion_op(
        value, fir_dest, foptim::fir::ConversionSubType::FPEXT);
    valueToValue.insert({any_instr, conver});
    return;
  }
  if (const auto *instr =
          llvm::dyn_cast_or_null<llvm::FPTruncInst>(any_instr)) {
    assert(instr->getNumOperands() == 1);
    auto value = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    auto *dest_type = instr->getDestTy();
    auto fir_dest = convert_type(dest_type, fctx, mod);
    if (value.get_type() == fir_dest) {
      // long double is f64, so f80 <-> f64 is no conversion
      valueToValue.insert({any_instr, value});
      return;
    }
    auto conver = builder.build_conversion_op(
        value, fir_dest, foptim::fir::ConversionSubType::FPTRUNC);
    valueToValue.insert({any_instr, conver});
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::LoadInst>(any_instr)) {
    assert(instr->getNumOperands() == 1);
    auto value = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    if (instr->getAccessType()->isAggregateType()) {
      foptim::TVec<Leaf> info;
      collect_leaves(instr->getAccessType(), 0, fctx, mod, info);
      foptim::TVec<foptim::fir::ValueR> leaves;
      for (const auto &leaf : info) {
        auto addr = leaf_addr(value, leaf.offset, fctx, builder);
        leaves.push_back(builder.build_load(leaf.ty, addr, instr->isAtomic(),
                                            instr->isVolatile()));
      }
      valueToValue.insert_agg(any_instr, std::move(leaves));
      return;
    }
    auto type = convert_type(instr->getAccessType(), fctx, mod);
    auto load =
        builder.build_load(type, value, instr->isAtomic(), instr->isVolatile());
    attach_access_meta(any_instr, load, ffunc);
    ASSERT(std::get<1>(valueToValue.insert({any_instr, load})));
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::SelectInst>(any_instr)) {
    assert(instr->getNumOperands() == 3);
    auto cond = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                  valueToValue, mod, b2b);
    if (instr->getType()->isAggregateType()) {
      auto l1 = agg_leaves(instr->getOperand(1), fctx, ffunc, builder,
                           valueToValue, mod, b2b);
      auto l2 = agg_leaves(instr->getOperand(2), fctx, ffunc, builder,
                           valueToValue, mod, b2b);
      foptim::TVec<Leaf> info;
      collect_leaves(instr->getType(), 0, fctx, mod, info);
      foptim::TVec<foptim::fir::ValueR> leaves;
      for (size_t i = 0; i < info.size(); i++) {
        leaves.push_back(builder.build_select(info[i].ty, cond, l1[i], l2[i]));
      }
      valueToValue.insert_agg(any_instr, std::move(leaves));
      return;
    }
    auto v1 = convert_instr_arg(instr->getOperand(1), fctx, ffunc, builder,
                                valueToValue, mod, b2b);
    auto v2 = convert_instr_arg(instr->getOperand(2), fctx, ffunc, builder,
                                valueToValue, mod, b2b);
    auto type = convert_type(instr->getType(), fctx, mod);
    auto select = builder.build_select(type, cond, v1, v2);
    valueToValue.insert({any_instr, select});
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::AllocaInst>(any_instr)) {
    convert_alloca(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                   b2b);
    return;
  }
  if (llvm::isa<llvm::CondBrInst>(any_instr) ||
      llvm::isa<llvm::UncondBrInst>(any_instr)) {
    convert_branch(any_instr, fctx, ffunc, builder, valueToValue, mod, b2b);
    return;
  }
  if (auto *instr = llvm::dyn_cast_or_null<llvm::SwitchInst>(any_instr)) {
    convert_switch(instr, fctx, ffunc, builder, valueToValue, mod, b2b);
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::InvokeInst>(any_instr)) {
    convert_invoke(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                   b2b);
    return;
  }
  if (const auto *instr =
          llvm::dyn_cast_or_null<llvm::LandingPadInst>(any_instr)) {
    convert_landingpad(any_instr, instr, fctx, builder, valueToValue, mod);
    return;
  }
  if (const auto *_ = llvm::dyn_cast_or_null<llvm::ResumeInst>(any_instr)) {
    convert_resume(fctx, builder);
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::CallInst>(any_instr)) {
    convert_call(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                 b2b);
    return;
  }
  if (const auto *instr =
          llvm::dyn_cast_or_null<llvm::ShuffleVectorInst>(any_instr)) {
    convert_shuffle(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                    b2b);
    return;
  }
  if (const auto *instr =
          llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(any_instr)) {
    convert_gep(any_instr, instr, fctx, ffunc, builder, valueToValue, mod, b2b);
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::BitCastInst>(any_instr)) {
    auto arg = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto dest_ty = convert_type(instr->getDestTy(), fctx, mod);
    auto res = builder.build_conversion_op(
        arg, dest_ty, foptim::fir::ConversionSubType::BitCast);
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::TruncInst>(any_instr)) {
    auto arg = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto dest_ty = convert_type(instr->getDestTy(), fctx, mod);
    auto res = builder.build_itrunc(arg, dest_ty, instr->hasNoUnsignedWrap(),
                                    instr->hasNoSignedWrap());
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::SExtInst>(any_instr)) {
    auto arg = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto dest_ty = convert_type(instr->getDestTy(), fctx, mod);
    auto res = builder.build_sext(arg, dest_ty);
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::ZExtInst>(any_instr)) {
    auto arg = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto dest_ty = convert_type(instr->getDestTy(), fctx, mod);
    auto res = builder.build_zext(arg, dest_ty, instr->hasNonNeg());
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::FenceInst>(any_instr)) {
    foptim::fir::Ordering ordering = convert_ordering(instr->getOrdering());
    builder.build_fence(ordering);
    return;
  }
  if (const auto *instr = dyn_cast_or_null<llvm::AtomicRMWInst>(any_instr)) {
    auto target_ptr = convert_instr_arg(instr->getOperand(0), fctx, ffunc,
                                        builder, valueToValue, mod, b2b);
    auto value = convert_instr_arg(instr->getOperand(1), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    foptim::fir::AtomicRMWSubType op;
    switch (instr->getOperation()) {
      case llvm::AtomicRMWInst::Add:
        op = foptim::fir::AtomicRMWSubType::Add;
        break;
      case llvm::AtomicRMWInst::Xchg:
        op = foptim::fir::AtomicRMWSubType::Xchg;
        break;
      case llvm::AtomicRMWInst::Or:
        op = foptim::fir::AtomicRMWSubType::Or;
        break;
      case llvm::AtomicRMWInst::Sub:
        op = foptim::fir::AtomicRMWSubType::Sub;
        break;
      case llvm::AtomicRMWInst::And:
        op = foptim::fir::AtomicRMWSubType::And;
        break;
      case llvm::AtomicRMWInst::Nand:
        op = foptim::fir::AtomicRMWSubType::Nand;
        break;
      case llvm::AtomicRMWInst::Xor:
        op = foptim::fir::AtomicRMWSubType::Xor;
        break;
      case llvm::AtomicRMWInst::Max:
        op = foptim::fir::AtomicRMWSubType::Max;
        break;
      case llvm::AtomicRMWInst::Min:
        op = foptim::fir::AtomicRMWSubType::Min;
        break;
      case llvm::AtomicRMWInst::UMax:
        op = foptim::fir::AtomicRMWSubType::UMax;
        break;
      case llvm::AtomicRMWInst::UMin:
        op = foptim::fir::AtomicRMWSubType::UMin;
        break;
      case llvm::AtomicRMWInst::FAdd:
      case llvm::AtomicRMWInst::FSub:
      case llvm::AtomicRMWInst::FMax:
      case llvm::AtomicRMWInst::FMin:
      case llvm::AtomicRMWInst::FMaximum:
      case llvm::AtomicRMWInst::FMinimum:
      case llvm::AtomicRMWInst::UIncWrap:
      case llvm::AtomicRMWInst::UDecWrap:
      case llvm::AtomicRMWInst::USubCond:
      case llvm::AtomicRMWInst::USubSat:
      case llvm::AtomicRMWInst::FMaximumNum:
      case llvm::AtomicRMWInst::FMinimumNum:
      case llvm::AtomicRMWInst::BAD_BINOP:
        llvm::errs() << *instr << "\n";
        TODO("IMPL operand for AtomicRMW");
        break;
        break;
    }
    foptim::fir::Ordering ordering = convert_ordering(instr->getOrdering());

    auto res = builder.build_atomic_rmw(target_ptr, value, op, ordering);
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr =
          dyn_cast_or_null<llvm::AtomicCmpXchgInst>(any_instr)) {
    auto target_ptr = convert_instr_arg(instr->getPointerOperand(), fctx, ffunc,
                                        builder, valueToValue, mod, b2b);
    auto expected = convert_instr_arg(instr->getCompareOperand(), fctx, ffunc,
                                      builder, valueToValue, mod, b2b);
    auto new_val = convert_instr_arg(instr->getNewValOperand(), fctx, ffunc,
                                     builder, valueToValue, mod, b2b);
    // weak never has to fail spuriously, lock cmpxchg is seq_cst anyway
    auto old = builder.build_atomic_cmpxchg(
        target_ptr, expected, new_val,
        convert_ordering(instr->getSuccessOrdering()), instr->isVolatile());
    auto success =
        builder.build_int_cmp(old, expected, foptim::fir::ICmpInstrSubType::EQ);
    foptim::TVec<foptim::fir::ValueR> leaves;
    leaves.push_back(old);
    leaves.push_back(success);
    valueToValue.insert_agg(any_instr, std::move(leaves));
    return;
  }
  if (op_code == llvm::Instruction::SIToFP ||
      op_code == llvm::Instruction::UIToFP ||
      op_code == llvm::Instruction::FPToSI ||
      op_code == llvm::Instruction::FPToUI) {
    auto arg = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc, builder,
                                 valueToValue, mod, b2b);
    auto dest_ty = convert_type(any_instr->getType(), fctx, mod);
    auto conversion = foptim::fir::ConversionSubType::SITOFP;
    if (op_code == llvm::Instruction::SIToFP) {
      conversion = foptim::fir::ConversionSubType::SITOFP;
    } else if (op_code == llvm::Instruction::UIToFP) {
      conversion = foptim::fir::ConversionSubType::UITOFP;
    } else if (op_code == llvm::Instruction::FPToSI) {
      conversion = foptim::fir::ConversionSubType::FPTOSI;
    } else if (op_code == llvm::Instruction::FPToUI) {
      conversion = foptim::fir::ConversionSubType::FPTOUI;
    } else {
      UNREACH();
    }
    auto res = builder.build_conversion_op(arg, dest_ty, conversion);
    valueToValue.insert({any_instr, res});
    return;
  }
  if (const auto *instr = llvm::dyn_cast_or_null<llvm::ICmpInst>(any_instr)) {
    if (convert_icmp(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                     b2b)) {
      return;
    }
  } else if (const auto *instr =
                 llvm::dyn_cast_or_null<llvm::FCmpInst>(any_instr)) {
    if (convert_fcmp(any_instr, instr, fctx, ffunc, builder, valueToValue, mod,
                     b2b)) {
      return;
    }
  } else if (op_code == llvm::Instruction::SRem) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    if (any_instr->getType()->isIntegerTy() ||
        any_instr->getType()->isVectorTy()) {
      auto add = builder.build_int_srem(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::URem) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    if (any_instr->getType()->isIntegerTy() ||
        any_instr->getType()->isVectorTy()) {
      auto add = builder.build_int_urem(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::Add) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto add =
          builder.build_int_add(left, right, any_instr->hasNoUnsignedWrap(),
                                any_instr->hasNoSignedWrap());
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::SDiv) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    if (any_instr->getType()->isIntegerTy() ||
        any_instr->getType()->isVectorTy()) {
      auto add = builder.build_binary_op(
          left, right, foptim::fir::BinaryInstrSubType::IntSDiv);
      add.as_instr()->Exact = any_instr->isExact();
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::UDiv) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    if (any_instr->getType()->isIntegerTy() ||
        any_instr->getType()->isVectorTy()) {
      auto add = builder.build_binary_op(
          left, right, foptim::fir::BinaryInstrSubType::IntUDiv);
      add.as_instr()->Exact = any_instr->isExact();
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::Shl) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto add = builder.build_shl(left, right, any_instr->hasNoUnsignedWrap(),
                                   any_instr->hasNoSignedWrap());
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::AShr) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto add = builder.build_ashr(left, right);
      add.as_instr()->Exact = any_instr->isExact();
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::LShr) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto add = builder.build_lshr(left, right);
      add.as_instr()->Exact = any_instr->isExact();
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::Sub) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto sub =
          builder.build_int_sub(left, right, any_instr->hasNoUnsignedWrap(),
                                any_instr->hasNoSignedWrap());
      valueToValue.insert({any_instr, sub});
      return;
    }
  } else if (op_code == llvm::Instruction::Mul) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy()) {
      auto mul =
          builder.build_int_mul(left, right, any_instr->hasNoUnsignedWrap(),
                                any_instr->hasNoSignedWrap());
      valueToValue.insert({any_instr, mul});
      return;
    }
  } else if (op_code == llvm::Instruction::And) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy() ||
        res_type->isFloatTy()) {
      auto add = builder.build_binary_op(left, right,
                                         foptim::fir::BinaryInstrSubType::And);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::Or) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy() ||
        res_type->isFloatTy()) {
      auto add = builder.build_binary_op(left, right,
                                         foptim::fir::BinaryInstrSubType::Or);
      if (add.is_instr()) {
        add.as_instr()->Disjoint =
            llvm::cast<llvm::PossiblyDisjointInst>(any_instr)->isDisjoint();
      }
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::Xor) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isIntegerTy() || res_type->isVectorTy() ||
        res_type->isFloatTy()) {
      auto add = builder.build_binary_op(left, right,
                                         foptim::fir::BinaryInstrSubType::Xor);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::FAdd) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isFloatingPointTy() || res_type->isVectorTy()) {
      auto add = builder.build_float_add(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::FSub) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isFloatingPointTy() || res_type->isVectorTy()) {
      auto add = builder.build_float_sub(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::FMul) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isFloatingPointTy() || res_type->isVectorTy()) {
      auto add = builder.build_float_mul(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::FDiv) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);

    auto *res_type = any_instr->getType();
    if (res_type->isFloatingPointTy() || res_type->isVectorTy()) {
      auto add = builder.build_float_div(left, right);
      valueToValue.insert({any_instr, add});
      return;
    }
  } else if (op_code == llvm::Instruction::FRem) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto right = convert_instr_arg(any_instr->getOperand(1), fctx, ffunc,
                                   builder, valueToValue, mod, b2b);
    auto *res_type = any_instr->getType();
    if (!res_type->isFloatTy() && !res_type->isDoubleTy() &&
        !res_type->isX86_FP80Ty()) {
      IMPL("frem on vectors or fp128 / half");
    }
    // x86 has no instruction, clang calls fmod too
    auto callee = fctx->get_function(res_type->isFloatTy() ? "fmodf" : "fmod");
    auto ret_type = callee->func_ty->as_func().return_type();
    foptim::fir::ValueR call_args[] = {left, right};
    auto res = builder.build_call(
        foptim::fir::ValueR{fctx->get_constant_value(callee)}, callee->func_ty,
        ret_type, call_args);
    valueToValue.insert({any_instr, res});
    return;
  } else if (op_code == llvm::Instruction::FNeg) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    ASSERT(any_instr->getType()->isFPOrFPVectorTy());
    auto add =
        builder.build_unary_op(left, foptim::fir::UnaryInstrSubType::FloatNeg);
    valueToValue.insert({any_instr, add});
    return;
  } else if (op_code == llvm::Instruction::Freeze) {
    valueToValue.insert(
        {any_instr, valueToValue.at(any_instr->operands().begin()->get())});
    return;
  } else if (op_code == llvm::Instruction::PHI) {
    auto curr_bb = builder.get_curr_bb();
    if (any_instr->getType()->isAggregateType()) {
      foptim::TVec<Leaf> info;
      collect_leaves(any_instr->getType(), 0, fctx, mod, info);
      foptim::TVec<foptim::fir::ValueR> leaves;
      for (const auto &leaf : info) {
        auto arg =
            curr_bb.add_arg(fctx->storage.insert_bb_arg(curr_bb, leaf.ty));
        leaves.emplace_back(arg);
      }
      valueToValue.insert_agg(any_instr, std::move(leaves));
      return;
    }
    auto ftype = convert_type(any_instr->getType(), fctx, mod);
    auto new_arg = curr_bb.add_arg(fctx->storage.insert_bb_arg(curr_bb, ftype));
    valueToValue.insert({any_instr, foptim::fir::ValueR{new_arg}});
    return;
  } else if (op_code == llvm::Instruction::PtrToInt) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto add = builder.build_conversion_op(
        left, fctx->get_int_type(64), foptim::fir::ConversionSubType::PtrToInt);
    valueToValue.insert({any_instr, add});
    return;
  } else if (op_code == llvm::Instruction::IntToPtr) {
    auto left = convert_instr_arg(any_instr->getOperand(0), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto add = builder.build_conversion_op(
        left, fctx->get_ptr_type(), foptim::fir::ConversionSubType::IntToPtr);
    valueToValue.insert({any_instr, add});
    return;
  } else if (auto *instr =
                 llvm::dyn_cast_or_null<llvm::ExtractValueInst>(any_instr)) {
    auto leaves = agg_leaves(instr->getAggregateOperand(), fctx, ffunc, builder,
                             valueToValue, mod, b2b);
    auto [first, count] = leaf_range(instr->getAggregateOperand()->getType(),
                                     instr->getIndices());
    if (instr->getType()->isAggregateType()) {
      valueToValue.insert_agg(any_instr, foptim::TVec<foptim::fir::ValueR>(
                                             leaves.begin() + first,
                                             leaves.begin() + first + count));
    } else {
      valueToValue.insert({any_instr, leaves[first]});
    }
    return;
  } else if (auto *instr =
                 llvm::dyn_cast_or_null<llvm::ExtractElementInst>(any_instr)) {
    auto indx = convert_instr_arg(instr->getIndexOperand(), fctx, ffunc,
                                  builder, valueToValue, mod, b2b);
    auto val = convert_instr_arg(instr->getVectorOperand(), fctx, ffunc,
                                 builder, valueToValue, mod, b2b);
    auto *out_type = instr->getType();
    auto fir_out_type = convert_type(out_type, fctx, mod);
    if (!indx.is_constant_int()) {
      // the backend only extracts constant lanes, pick the lane with selects
      const auto lanes = llvm::cast<llvm::FixedVectorType>(
                             instr->getVectorOperand()->getType())
                             ->getNumElements();
      const auto idx_bits = indx.get_type()->get_bitwidth();
      foptim::fir::ValueR res;
      for (u32 lane = 0; lane < lanes; lane++) {
        foptim::fir::ValueR lane_idx[1] = {
            foptim::fir::ValueR(fctx->get_constant_int(lane, 32)),
        };
        auto elem = builder.build_extract_element(val, lane_idx, fir_out_type);
        if (lane == 0) {
          res = elem;
          continue;
        }
        auto is_lane = builder.build_int_cmp(
            indx, foptim::fir::ValueR(fctx->get_constant_int(lane, idx_bits)),
            foptim::fir::ICmpInstrSubType::EQ);
        res = builder.build_select(fir_out_type, is_lane, elem, res);
      }
      valueToValue.insert({any_instr, res});
      return;
    }
    foptim::TVec<foptim::fir::ValueR> args;
    args.emplace_back(indx);
    auto add = builder.build_extract_element(val, args, fir_out_type);
    valueToValue.insert({any_instr, add});
    return;
  } else if (auto *instr =
                 llvm::dyn_cast_or_null<llvm::InsertValueInst>(any_instr)) {
    auto leaves = agg_leaves(instr->getAggregateOperand(), fctx, ffunc, builder,
                             valueToValue, mod, b2b);
    auto [first, count] = leaf_range(instr->getAggregateOperand()->getType(),
                                     instr->getIndices());
    if (instr->getInsertedValueOperand()->getType()->isAggregateType()) {
      auto sub = agg_leaves(instr->getInsertedValueOperand(), fctx, ffunc,
                            builder, valueToValue, mod, b2b);
      for (u32 i = 0; i < count; i++) {
        leaves[first + i] = sub[i];
      }
    } else {
      leaves[first] = convert_instr_arg(instr->getInsertedValueOperand(), fctx,
                                        ffunc, builder, valueToValue, mod, b2b);
    }
    valueToValue.insert_agg(any_instr, std::move(leaves));
    return;
  } else if (auto *instr =
                 llvm::dyn_cast_or_null<llvm::InsertElementInst>(any_instr)) {
    ASSERT(instr->getNumOperands() == 3);
    auto stru = convert_instr_arg(instr->getOperand(0), fctx, ffunc, builder,
                                  valueToValue, mod, b2b);
    auto v = convert_instr_arg(instr->getOperand(1), fctx, ffunc, builder,
                               valueToValue, mod, b2b);
    auto index = convert_instr_arg(instr->getOperand(2), fctx, ffunc, builder,
                                   valueToValue, mod, b2b);
    foptim::fir::ValueR indices[1] = {index};

    auto *out_type = instr->getType();
    auto fir_out_type = convert_type(out_type, fctx, mod);
    if (!index.is_constant_int()) {
      // the backend only inserts into constant lanes, rewrite every lane
      const auto lanes =
          llvm::cast<llvm::FixedVectorType>(out_type)->getNumElements();
      const auto idx_bits = index.get_type()->get_bitwidth();
      auto elem_type = convert_type(out_type->getScalarType(), fctx, mod);
      auto res = stru;
      for (u32 lane = 0; lane < lanes; lane++) {
        foptim::fir::ValueR lane_idx[1] = {
            foptim::fir::ValueR(fctx->get_constant_int(lane, 32)),
        };
        auto old_elem =
            builder.build_extract_element(stru, lane_idx, elem_type);
        auto is_lane = builder.build_int_cmp(
            index, foptim::fir::ValueR(fctx->get_constant_int(lane, idx_bits)),
            foptim::fir::ICmpInstrSubType::EQ);
        auto new_elem = builder.build_select(elem_type, is_lane, v, old_elem);
        res =
            builder.build_insert_element(res, new_elem, lane_idx, fir_out_type);
      }
      valueToValue.insert({any_instr, res});
      return;
    }
    auto add = builder.build_insert_element(stru, v, indices, fir_out_type);
    valueToValue.insert({any_instr, add});
    return;
  } else if (op_code == llvm::Instruction::Unreachable) {
    // TODO: unraech instr?
    builder.build_unreach();
    return;
  }
  llvm::errs() << *any_instr << "\n" << "TODO\n";
  TODO("");
  std::abort();
}

foptim::fir::TypeR convert_decl_type(llvm::Function &func,
                                     foptim::fir::Context &fctx,
                                     llvm::Module &mod) {
  const auto attrs = func.getAttributes();
  return convert_func_type(func.getFunctionType(), &attrs, nullptr, fctx, mod);
}

bool convert_decl(llvm::Function &func, foptim::fir::Context &fctx,
                  V2VMap &valueToValue, llvm::Module &mod) {
  if (func.getName().starts_with("llvm.trap")) {
    generate_trap(fctx);
  } else if (func.getName().starts_with("llvm.fabs") ||
             func.getName().starts_with("llvm.abs")) {
  } else if (!foptim::fir::intrinsic_libm_name(func.getName()).empty()) {
    generate_libm_for_intrinsic(fctx, func.getName());
  } else if (func.getName().starts_with("llvm.memmove")) {
    generate_memmove(fctx);
  } else if (func.getName().starts_with(
                 "llvm.experimental.noalias.scope.decl")) {
    return false;
  }
  foptim::IRString func_name = fir_function_name(func).c_str();
  if (!fctx->has_function(func_name.c_str())) {
    fctx.data->storage.functions.insert(
        func_name,
        std::make_unique<foptim::fir::Function>(
            fctx.operator->(), func_name, convert_decl_type(func, fctx, mod)));
  }

  const auto foff_func = fctx->get_function(func_name.c_str());
  const auto func_ptr = fctx->get_constant_value(foff_func);
  valueToValue.insert({&func, foptim::fir::ValueR{func_ptr}});
  return true;
}

void setup_function(llvm::Function &func, foptim::fir::Context &fctx,
                    V2VMap &valueToValue, llvm::Module &mod) {
  if (!func.hasName()) {
    return;
  }

  foptim::IRString func_name = func.getName().str().c_str();

  if (func.empty()) {
    if (!convert_decl(func, fctx, valueToValue, mod)) {
      return;
    }
  } else {
    auto foff_ftype = convert_decl_type(func, fctx, mod);
    auto foff_func = fctx->create_function(func_name, foff_ftype);
    auto func_ptr = fctx->get_constant_value(foff_func);
    valueToValue.insert({&func, foptim::fir::ValueR{func_ptr}});
    {
      auto entry = foff_func->get_entry();
      size_t fir_idx = 0;
      for (size_t i = 0; i < func.arg_size(); i++) {
        auto *const la = func.getArg(i);
        if (la->getType()->isAggregateType()) {
          fir_idx += count_leaves(la->getType());
          continue;
        }
        auto fa = entry->args[fir_idx++];
        if (la->hasNoAliasAttr() || la->hasByValAttr()) {
          // a byval argument is a private copy
          fa->noalias = true;
        }
        if (la->getType()->isPointerTy() &&
            (la->hasNonNullAttr() || la->getDereferenceableBytes() > 0)) {
          fa->nonnull = true;
        }
        if (la->getType()->isPointerTy()) {
          fa->nocapture = la->hasNoCaptureAttr();
          fa->readonly = la->onlyReadsMemory();
        }
      }
    }
  }

  const auto foff_func = fctx->get_function(fir_function_name(func).c_str());
  if (func.isVarArg()) {
    foff_func->attribs.variadic = true;
  }

  foff_func.func->attribs.min_align =
      func.getAlign().value_or(llvm::Align(16UL)).value();

  switch (func.getCallingConv()) {
    case llvm::CallingConv::Fast:
      WARN_UNSUPPORTED_O(
          warned_fastcc,
          "[WARNING] Unsupported cc fast cc will still try to run "
          "with C cc\n");
    case llvm::CallingConv::C:
      foff_func->attribs.cc = foptim::fir::Function::CallingConv::C;
      break;
    default:
      llvm::errs() << "Not supporting calling convention:"
                   << func.getCallingConv() << "\n";
      TODO("");
  }

  switch (func.getLinkage()) {
    case llvm::GlobalValue::InternalLinkage:
    case llvm::GlobalValue::PrivateLinkage:
    case llvm::GlobalValue::AvailableExternallyLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::Internal;
      break;
    case llvm::GlobalValue::LinkOnceAnyLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::LinkOnce;
      break;
    case llvm::GlobalValue::LinkOnceODRLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::LinkOnceODR;
      break;
    case llvm::GlobalValue::WeakAnyLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::Weak;
      break;
    case llvm::GlobalValue::WeakODRLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::WeakODR;
      break;
    case llvm::GlobalValue::ExternalLinkage:
    case llvm::GlobalValue::AppendingLinkage:
    case llvm::GlobalValue::ExternalWeakLinkage:
    case llvm::GlobalValue::CommonLinkage:
      foff_func->attribs.linkage = foptim::fir::Linkage::External;
      break;
  }
  switch (func.getVisibility()) {
    case llvm::GlobalValue::DefaultVisibility:
      foff_func->attribs.linkvis = foptim::fir::LinkVisibility::Default;
      break;
    case llvm::GlobalValue::HiddenVisibility:
      foff_func->attribs.linkvis = foptim::fir::LinkVisibility::Hidden;
      break;
    case llvm::GlobalValue::ProtectedVisibility:
      foff_func->attribs.linkvis = foptim::fir::LinkVisibility::Protected;
      break;
  }
  if (fctx.config->optim.all_linkage_internal && func_name != "main" &&
      !func.empty()) {
    foff_func->attribs.linkage = foptim::fir::Linkage::Internal;
  }

  foff_func->attribs.no_inline =
      func.hasFnAttribute(llvm::Attribute::AttrKind::NoInline);
  foff_func->attribs.must_inline =
      func.hasFnAttribute(llvm::Attribute::AttrKind::AlwaysInline);
  foff_func->attribs.must_progress = func.mustProgress();
  foff_func->attribs.must_return = func.willReturn();
  // readNone: 0, readOnly: 0,
  // noInline: 0, alwaysInline:
  foff_func->attribs.no_recurse = func.doesNotRecurse();
  foff_func->attribs.no_return =
      func.hasFnAttribute(llvm::Attribute::AttrKind::NoReturn);
  foff_func->attribs.cold =
      func.hasFnAttribute(llvm::Attribute::AttrKind::Cold);

  if (const auto lf =
          detect_libfunc(func, fctx.config->optim.assume_cstdlib_beheaviour);
      lf != foptim::fir::LibFunc::None) {
    foff_func->attribs.libfunc = lf;
  }

  if (func.getReturnType()->isPointerTy()) {
    const auto &ret = func.getAttributes().getRetAttrs();
    // a plain declaration of malloc carries no attributes
    const bool fresh =
        ret.hasAttribute(llvm::Attribute::NoAlias) ||
        foff_func->attribs.libfunc == foptim::fir::LibFunc::Malloc ||
        foff_func->attribs.libfunc == foptim::fir::LibFunc::Calloc;
    foff_func->set_result_attribs(fresh ? 1 : 0,
                                  ret.hasAttribute(llvm::Attribute::NonNull) ||
                                          ret.getDereferenceableBytes() > 0
                                      ? 1
                                      : 0);
  }

  if (func.doesNotAccessMemory()) {
    foff_func->attribs.mem_read_none = true;
  } else if (func.onlyReadsMemory()) {
    foff_func->attribs.mem_read_only = true;
  }
}

void convert(llvm::Function &func, foptim::fir::Context &fctx,
             V2VMap &valueToValue) {
  ZoneScopedN("Convert Func");
  if (!func.hasName() || func.empty()) {
    return;
  }
  // if () {
  //   return convert_decl(func, fctx);
  // }

  auto ffunc = fctx->get_function(fir_function_name(func).c_str());

  // func.getMemoryEffects()
  // func.isConvergent()

  auto fbuilder = ffunc.builder();

  llvm::BasicBlock &entry_bb = func.getEntryBlock();

  foptim::TSet<llvm::BasicBlock *> visited_bbs;
  std::deque<std::pair<llvm::BasicBlock *, foptim::fir::BasicBlock>> worklist{
      {&entry_bb, ffunc->get_entry()},
  };

  B2BMap b2b{};
  auto fentry_bb = ffunc->get_entry();
  b2b.insert({&entry_bb, fentry_bb});

  size_t fir_arg_idx = 0;
  for (size_t arg_idx = 0; arg_idx < func.arg_size(); arg_idx++) {
    auto *larg = func.getArg(arg_idx);
    if (larg->getType()->isAggregateType()) {
      foptim::TVec<foptim::fir::ValueR> leaves;
      for (u32 i = 0; i < count_leaves(larg->getType()); i++) {
        leaves.emplace_back(fentry_bb->args[fir_arg_idx++]);
      }
      valueToValue.insert_agg(larg, std::move(leaves));
      continue;
    }
    valueToValue.insert(
        {larg, foptim::fir::ValueR(fentry_bb->args[fir_arg_idx++])});
  }

  ASSERT(entry_bb.phis().empty());

  while (!worklist.empty()) {
    auto [bb_llvm, bb_foptim] = worklist.front();
    worklist.pop_front();
    // if(visited_bbs.contains(bb_llvm)){
    //   //added it twice to q
    //   continue;
    // }

    fbuilder.at_end(bb_foptim);
    bb_foptim->instructions.reserve(bb_llvm->size());

    for (auto &instr : *bb_llvm) {
      // if its the terminator we need to first create the new bbs
      //  it might branch to and also add them to the worklist before
      //  actually handling it
      if (instr.isTerminator()) {
        auto n_sucs = instr.getNumSuccessors();
        for (u32 i = 0; i < n_sucs; i++) {
          auto *succ = instr.getSuccessor(i);
          if (!visited_bbs.contains(succ)) {
            auto new_bb = fbuilder.append_bb();
            b2b.insert({succ, new_bb});
            worklist.emplace_back(succ, new_bb);
            visited_bbs.insert(succ);
          }
        }
      }
      convert(&instr, fctx, ffunc, fbuilder, valueToValue, *func.getParent(),
              b2b);
    }
  }

  // now we already generated all bbs and their arguments but not the actual
  // phi arguments -> to branch arguments so we need to fix em up
  {
    // so we iterate over all phis and their arguments find their
    // corresponding fbb and there insert as bb arg
    //  the phi arg
    foptim::fir::Builder build{ffunc.func->basic_blocks[0]};
    for (auto &bb : func) {
      if (!b2b.contains(&bb)) {
        continue;
      }
      // NOTE: for some reason sometimes llvmir can contain a phi with duplicate
      // incoming bbs this seems to be legal aslong as they all take the same
      // incoming value as such we will just ignore the duplicates
      // TODO(PERF): idk if set makes sense here it only should be a max of like
      // a dozen bbs so maybe better if we would use a TVec
      foptim::TSet<llvm::BasicBlock *> already_seen_bbs;
      auto to_fbb = b2b.at(&bb);
      for (auto &phi : bb.phis()) {
        already_seen_bbs.clear();
        for (size_t phi_arg_id = 0; phi_arg_id < phi.getNumIncomingValues();
             ++phi_arg_id) {
          auto *incoming_llvm_bb = phi.getIncomingBlock(phi_arg_id);
          if (already_seen_bbs.contains(incoming_llvm_bb)) {
            continue;
          }
          already_seen_bbs.insert(incoming_llvm_bb);
          // blocks not reachable from the entry were never created
          if (!b2b.contains(incoming_llvm_bb)) {
            continue;
          }

          auto from_fbb = b2b.at(incoming_llvm_bb);
          build.at_penultimate(from_fbb);

          foptim::TVec<foptim::fir::ValueR> values;
          push_call_arg(phi.getIncomingValue(phi_arg_id), values, fctx, ffunc,
                        build, valueToValue, *func.getParent(), b2b);

          auto term = from_fbb->get_terminator();
          for (size_t i = 0; i < term->bbs.size(); i++) {
            if (term->bbs[i].bb == to_fbb) {
              for (auto value : values) {
                term.add_bb_arg(i, value);
              }
            }
          }
        }
      }
    }
  }
}

void convert_constant_init(const uint8_t *output, const llvm::Constant *val,
                           foptim::fir::Context &fctx, foptim::fir::Global glob,
                           llvm::DataLayout &layout, V2VMap &valueToValue) {
  if ((llvm::dyn_cast_or_null<llvm::ConstantAggregateZero>(val) != nullptr) ||
      (llvm::dyn_cast_or_null<llvm::UndefValue>(val) != nullptr) ||
      (llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(val) != nullptr)) {
    // Dont need to do anything here
    return;
  }
  if (const auto *d =
          llvm::dyn_cast_or_null<llvm::ConstantDataSequential>(val)) {
    size_t offset = 0;
    for (size_t i = 0; i < d->getNumElements(); i++) {
      auto *sub_value = d->getElementAsConstant(i);
      convert_constant_init(&output[offset], sub_value, fctx, glob, layout,
                            valueToValue);
      // TODO: this offset might be wrong?
      offset += d->getElementByteSize();
    }
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::ConstantInt>(val)) {
    switch (d->getBitWidth()) {
      case 1:
      case 8:
        *(const_cast<uint8_t *>(output)) =
            static_cast<uint8_t>(d->getZExtValue());
        break;
        *(const_cast<uint8_t *>(output)) =
            static_cast<uint8_t>(d->getZExtValue());
        break;
      case 16:
        *(reinterpret_cast<uint16_t *>(const_cast<uint8_t *>(output))) =
            static_cast<uint16_t>(d->getZExtValue());
        break;
      case 32:
        *(reinterpret_cast<uint32_t *>(const_cast<uint8_t *>(output))) =
            static_cast<uint32_t>(d->getZExtValue());
        break;
      case 64:
        *(reinterpret_cast<uint64_t *>(const_cast<uint8_t *>(output))) =
            d->getZExtValue();
        break;
      default: {
        // any other width, little endian, padded to whole bytes
        u32 n_bytes = (d->getBitWidth() + 7) / 8;
        llvm::APInt v = d->getValue().zext(n_bytes * 8);
        for (u32 i = 0; i < n_bytes; i++) {
          *(const_cast<uint8_t *>(output) + i) =
              static_cast<uint8_t>(v.extractBitsAsZExtValue(8, i * 8));
        }
      }
    }
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::ConstantFP>(val)) {
    auto ty_id = d->getType()->getTypeID();
    if (ty_id == llvm::Type::FloatTyID) {
      auto val =
          static_cast<u32>(d->getValue().bitcastToAPInt().getZExtValue());
      *(reinterpret_cast<uint32_t *>(const_cast<uint8_t *>(output))) =
          static_cast<uint32_t>(val);
    } else if (ty_id == llvm::Type::DoubleTyID) {
      auto val =
          static_cast<u64>(d->getValue().bitcastToAPInt().getZExtValue());
      *(reinterpret_cast<u64 *>(const_cast<uint8_t *>(output))) = val;
    } else if (ty_id == llvm::Type::X86_FP80TyID) {
      WARN_UNSUPPORTED_O(
          warned_f80_const,
          "[WARNING] Unsupported x86_fp80 const will still try to run with "
          "f64 const instead\n");
      const double as_double = d->getValue().convertToDouble();
      std::memcpy(const_cast<uint8_t *>(output), &as_double, sizeof(double));
    } else {
      llvm::errs() << "TODO: handle global init\n";
      llvm::errs() << "constant fp " << *d << "\n";
      TODO("IMPL");
    }
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::ConstantStruct>(val)) {
    auto *struct_ty = d->getType();
    const auto *str_layout = layout.getStructLayout(struct_ty);

    for (size_t m = 0; m < d->getNumOperands(); m++) {
      auto *sub_value = d->getOperand(m);
      auto offset = str_layout->getElementOffset(m);
      convert_constant_init(&output[offset], sub_value, fctx, glob, layout,
                            valueToValue);
    }
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::ConstantArray>(val)) {
    auto member_size = layout.getTypeAllocSize(d->getType()->getElementType());

    size_t offset = 0;
    for (size_t m = 0; m < d->getNumOperands(); m++) {
      auto *sub_value = d->getOperand(m);
      convert_constant_init(&output[offset], sub_value, fctx, glob, layout,
                            valueToValue);
      offset += member_size;
    }
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::GlobalVariable>(val)) {
    size_t reloc_off = output - glob->init_value;
    foptim::fir::ConstantValueR reloc_ref = valueToValue.at(d).as_constant();
    glob->reloc_info.push_back({.insert_offset = reloc_off, .ref = reloc_ref});
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::ConstantExpr>(val)) {
    if (const auto *ptrToI =
            llvm::dyn_cast_or_null<llvm::PtrToIntInst>(d->getAsInstruction())) {
      const auto *inp = ptrToI->getPointerOperand();
      if (const auto *inp_const = llvm::dyn_cast_or_null<llvm::Constant>(inp)) {
        convert_constant_init(output, inp_const, fctx, glob, layout,
                              valueToValue);
        return;
      }
    } else if (const auto *iToPtr = llvm::dyn_cast_or_null<llvm::IntToPtrInst>(
                   d->getAsInstruction())) {
      const auto *inp = iToPtr->getOperand(0);
      if (const auto *inp_const = llvm::dyn_cast_or_null<llvm::Constant>(inp)) {
        convert_constant_init(output, inp_const, fctx, glob, layout,
                              valueToValue);
        return;
      }
    } else if (const auto *gep =
                   llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(
                       d->getAsInstruction())) {
      foptim::TVec<llvm::Value *> args = {};
      auto *indexed_type = llvm::GetElementPtrInst::getIndexedType(
          gep->getSourceElementType(), args);
      if (indexed_type->isStructTy() || indexed_type->isArrayTy()) {
        ASSERT(gep->getNumIndices() >= 1);
        auto *offset_struct_ptr = llvm::dyn_cast_or_null<llvm::ConstantInt>(
            gep->indices().begin()->get());
        ASSERT(offset_struct_ptr);
        auto arg_mul_ptr = layout.getTypeAllocSize(indexed_type);
        ASSERT(arg_mul_ptr.isFixed())
        u64 stru_off =
            offset_struct_ptr->getZExtValue() * arg_mul_ptr.getFixedValue();

        for (const auto *index_it = gep->indices().begin() + 1;
             index_it != gep->indices().end(); index_it++) {
          if (indexed_type->isStructTy()) {  // index into strut
            auto *struct_type =
                llvm::dyn_cast_or_null<llvm::StructType>(indexed_type);
            ASSERT(struct_type);

            auto *offset_struct =
                llvm::dyn_cast_or_null<llvm::ConstantInt>(index_it->get());
            ASSERT(offset_struct);
            auto arg_offset =
                layout.getStructLayout(struct_type)
                    ->getElementOffset(offset_struct->getZExtValue());
            stru_off += arg_offset.getFixedValue();
            indexed_type =
                struct_type->getElementType(offset_struct->getZExtValue());
          } else if (indexed_type->isArrayTy()) {  // index into array
            auto *array_type =
                llvm::dyn_cast_or_null<llvm::ArrayType>(indexed_type);
            ASSERT(array_type);
            auto *arg_offset =
                llvm::dyn_cast_or_null<llvm::ConstantInt>(index_it->get());
            ASSERT(arg_offset);
            auto arg_mul_ptr =
                layout.getTypeAllocSize(array_type->getElementType());
            ASSERT(arg_mul_ptr.isFixed())
            stru_off +=
                arg_offset->getZExtValue() * arg_mul_ptr.getFixedValue();
            indexed_type = array_type->getElementType();
          }
        }

        size_t reloc_off = output - glob->init_value;
        foptim::fir::ConstantValueR reloc_ref =
            foptim::fir::ConstantValueR{foptim::fir::ConstantValueR::invalid()};
        if (valueToValue.contains(gep->getPointerOperand())) {
          reloc_ref = valueToValue.at(gep->getPointerOperand()).as_constant();
        } else if (const auto *func = llvm::dyn_cast_or_null<llvm::Function>(
                       gep->getPointerOperand())) {
          reloc_ref = fctx->get_constant_value(
              fctx->get_function(fir_function_name(*func).c_str()));
        } else if (const auto *alias =
                       llvm::dyn_cast_or_null<llvm::GlobalAlias>(
                           gep->getPointerOperand());
                   alias != nullptr &&
                   valueToValue.contains(alias->getAliaseeObject())) {
          // aliases are set up after the initializers
          reloc_ref = valueToValue.at(alias->getAliaseeObject()).as_constant();
        } else {
          TODO("impl");
        }
        glob->reloc_info.push_back({
            .insert_offset = reloc_off,
            .ref = reloc_ref,
            .reloc_offset = stru_off,
        });
        return;
      } else {
        ASSERT(gep->getNumIndices() == 1);
        ASSERT(!gep->getSourceElementType()->isIntegerTy() ||
               gep->getSourceElementType()->getIntegerBitWidth() == 8);
        ASSERT((gep->getSourceElementType()->isPointerTy() ||
                gep->getSourceElementType()->isIntegerTy()));

        auto *const index = gep->indices().begin()->get();
        if (const auto *int_constant =
                llvm::dyn_cast_or_null<llvm::ConstantInt>(index)) {
          u32 bitwidth = int_constant->getBitWidth();
          auto value = int_constant->getValue();
          foptim::i128 off_val = 0;

          if (value.isNegative() && bitwidth != 1) {
            off_val = value.getSExtValue();
          } else {
            off_val = value.getZExtValue();
          }
          ASSERT(off_val > 0 &&
                 static_cast<u64>(off_val) < std::numeric_limits<u64>::max());

          size_t reloc_off = output - glob->init_value;
          foptim::fir::ConstantValueR reloc_ref = foptim::fir::ConstantValueR{
              foptim::fir::ConstantValueR::invalid()};
          if (valueToValue.contains(gep->getPointerOperand())) {
            reloc_ref = valueToValue.at(gep->getPointerOperand()).as_constant();
          } else if (const auto *func = llvm::dyn_cast_or_null<llvm::Function>(
                         gep->getPointerOperand())) {
            reloc_ref = fctx->get_constant_value(
                fctx->get_function(fir_function_name(*func).c_str()));
          } else if (const auto *alias =
                         llvm::dyn_cast_or_null<llvm::GlobalAlias>(
                             gep->getPointerOperand());
                     alias != nullptr &&
                     valueToValue.contains(alias->getAliaseeObject())) {
            reloc_ref =
                valueToValue.at(alias->getAliaseeObject()).as_constant();
          } else {
            TODO("impl");
          }
          glob->reloc_info.push_back({
              .insert_offset = reloc_off,
              .ref = reloc_ref,
              .reloc_offset = static_cast<u64>(off_val),
          });
          return;
        }
      }

      llvm::errs() << *d << "\n";
      TODO("OKAK");
    }
    llvm::errs() << *d << "\n";
    TODO("IMPL CONSTANT EXPR");
    // size_t reloc_off = output - glob->init_value;
    // foptim::fir::ConstantValueR reloc_ref =
    // valueToValue.at(d).as_constant();
    // glob->reloc_info.push_back({reloc_off, reloc_ref});
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::Function>(val)) {
    size_t reloc_off = output - glob->init_value;
    // llvm::errs() << "getting func" << (int)valueToValue.contains(d) << " "
    //              << d->getName() << "\n";
    foptim::fir::ConstantValueR reloc_ref = valueToValue.at(d).as_constant();
    glob->reloc_info.push_back({.insert_offset = reloc_off, .ref = reloc_ref});
    return;
  }
  if (const auto *d = llvm::dyn_cast_or_null<llvm::GlobalAlias>(val)) {
    // aliases are set up after the initializers, a plain alias of a global
    // object (the C1 / D1 constructor aliases) points at the object itself
    const llvm::Constant *target = resolve_alias_chain(d);
    if (llvm::isa<llvm::GlobalObject>(target) &&
        valueToValue.contains(target)) {
      size_t reloc_off = output - glob->init_value;
      glob->reloc_info.push_back({
          .insert_offset = reloc_off,
          .ref = valueToValue.at(target).as_constant(),
      });
      return;
    }
    llvm::errs() << "TODO: handle global init\n";
    llvm::errs() << "idk " << *val << "\n";
    llvm::errs() << "idk " << *d->getAliasee() << "\n";
    llvm::errs() << "idk " << *d->getAliaseeObject() << "\n";
    TODO("im");
  }
  llvm::errs() << "TODO: handle global init\n";
  llvm::errs() << "idk " << *val << "\n";
  llvm::errs() << "isConstantData: "
               << static_cast<int>(llvm::dyn_cast_or_null<llvm::ConstantData>(
                                       val) != nullptr)
               << "\n";
  llvm::errs() << "isConstantExpr: "
               << static_cast<int>(llvm::dyn_cast_or_null<llvm::ConstantExpr>(
                                       val) != nullptr)
               << "\n";
  llvm::errs() << "isGlobalValue: "
               << static_cast<int>(
                      llvm::dyn_cast_or_null<llvm::GlobalValue>(val) != nullptr)
               << "\n";
  llvm::errs() << "isConstantAggregate: "
               << static_cast<int>(
                      llvm::dyn_cast_or_null<llvm::ConstantAggregate>(val) !=
                      nullptr)
               << "\n";
  TODO("IMPL");
}

inline void setup_globals(llvm::Module &mod, foptim::fir::Context &fctx,
                          V2VMap &valueToValue) {
  for (const auto &gval : mod.global_values()) {
    if (const auto *val = dyn_cast_or_null<llvm::GlobalVariable>(&gval)) {
      auto data_layout = mod.getDataLayout();

      foptim::IRString name;
      if (gval.hasName()) {
        name = gval.getName().str().c_str();
      } else {
        name = "it didnt have a name??";
      }

      size_t actual_size = 0;
      if (val->getValueType()->isSized()) {
        auto global_size = data_layout.getTypeAllocSize(val->getValueType());
        ASSERT(!global_size.isScalable());
        actual_size = global_size.getFixedValue();
      }

      auto global = fctx->insert_global(name, actual_size);
      auto as_global = fctx->get_constant_value(global);

      switch (val->getLinkage()) {
        case llvm::GlobalValue::ExternalLinkage:
        case llvm::GlobalValue::AvailableExternallyLinkage:
        case llvm::GlobalValue::AppendingLinkage:
        case llvm::GlobalValue::CommonLinkage:
          global->linkage = foptim::fir::Linkage::External;
          break;
        case llvm::GlobalValue::LinkOnceAnyLinkage:
          global->linkage = foptim::fir::Linkage::LinkOnce;
          break;
        case llvm::GlobalValue::LinkOnceODRLinkage:
          global->linkage = foptim::fir::Linkage::LinkOnceODR;
          break;
        case llvm::GlobalValue::ExternalWeakLinkage:
        case llvm::GlobalValue::WeakAnyLinkage:
          global->linkage = foptim::fir::Linkage::Weak;
          break;
        case llvm::GlobalValue::WeakODRLinkage:
          global->linkage = foptim::fir::Linkage::WeakODR;
          break;
        case llvm::GlobalValue::InternalLinkage:
        case llvm::GlobalValue::PrivateLinkage:
          global->linkage = foptim::fir::Linkage::Internal;
          break;
      }
      switch (val->getVisibility()) {
        case llvm::GlobalValue::DefaultVisibility:
          global->linkvis = foptim::fir::LinkVisibility::Default;
          break;
        case llvm::GlobalValue::HiddenVisibility:
          global->linkvis = foptim::fir::LinkVisibility::Hidden;
          break;
        case llvm::GlobalValue::ProtectedVisibility:
          global->linkvis = foptim::fir::LinkVisibility::Protected;
          break;
      }
      global->is_constant = val->isConstant();
      global->is_thread_local = val->isThreadLocal();
      if (!val->isDeclaration()) {
        global->init_value =
            foptim::utils::IRAlloc<uint8_t>{}.allocate(actual_size);
        memset(global->init_value, 0, actual_size);
      }
      valueToValue.insert({static_cast<const llvm::Value *>(&gval),
                           foptim::fir::ValueR(as_global)});
    }
  }
}

void convert(llvm::Module &mod, llvm::GlobalValue &gval,
             foptim::fir::Context &fctx, V2VMap &valueToValue) {
  if (const auto *val = dyn_cast_or_null<llvm::GlobalVariable>(&gval)) {
    ZoneScopedN("Initializing Global Variable");
    auto layout = mod.getDataLayout();
    auto global = valueToValue.at(val).as_constant()->as_global();
    if (val->hasInitializer()) {
      convert_constant_init(global->init_value, val->getInitializer(), fctx,
                            global, layout, valueToValue);
    }
    global->min_align = val->getPointerAlignment(mod.getDataLayout()).value();
  } else if (const auto *val = dyn_cast_or_null<llvm::GlobalAlias>(&gval)) {
    // setup the aliases afterwards since then we can be sure that the
    // originals are already setup
    // TODO: if we keep this we need to potentially update the linkage
    //  and visiblity of the original since the alias might have more general
    //  one
    valueToValue.insert({static_cast<llvm::Value *>(&gval),
                         valueToValue.at(resolve_alias_chain(val))});
    auto aliased = valueToValue.at(val).as_constant();
    if (aliased->is_global()) {
      aliased->as_global()->has_alias = true;
      aliased->as_global()->min_align =
          val->getPointerAlignment(mod.getDataLayout()).value();
    }
  } else {
    // llvm::errs() << "Not handling global " << gval;
  }
}

void convert(llvm::Module &mod, foptim::fir::Context &fctx,
             foptim::JobSheduler &shed) {
  V2VMap valueToValue;
  foptim::AliasMetaReader meta_reader{fctx->alias_sets()};
  meta_reader.scan(mod);
  alias_meta = &meta_reader;
  // interned serially so the ids do not depend on the job order
  std::unordered_map<const llvm::InlineAsm *, foptim::u32> asm_id_map;
  for (const auto &func : mod) {
    for (const auto &bb : func) {
      for (const auto &inst : bb) {
        const auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr || !call->isInlineAsm()) {
          continue;
        }
        const auto *as = llvm::cast<llvm::InlineAsm>(call->getCalledOperand());
        if (!asm_id_map.contains(as)) {
          asm_id_map[as] =
              fctx->intern_asm(foptim::parse_inline_asm(*as, func.getName()));
        }
      }
    }
  }
  asm_ids = &asm_id_map;
  {
    ZoneScopedN("Initializing Globals + Functions");
    setup_globals(mod, fctx, valueToValue);

    for (auto &func : mod.functions()) {
      setup_function(func, fctx, valueToValue, mod);
    }
    // IntrinLowerCalls turns the copy and fill intrinsics into these calls,
    // unless the module defines them itself
    generate_memcpy(fctx);
    generate_memset(fctx);
    generate_memmove(fctx);
    // landingpad and resume become calls to abort, the function bodies are
    // converted in parallel so it has to exist before
    if (module_has_eh_instr(mod)) {
      generate_trap(fctx);
    }
    // frem is a call to fmod
    if (module_has_frem(mod)) {
      generate_fmod(fctx);
    }
    // the fold of strcat with a literal calls strlen
    if (fctx->has_function("strcat") &&
        fctx->get_function("strcat")->attribs.libfunc ==
            foptim::fir::LibFunc::Strcat) {
      foptim::fir::generate_strlen(fctx);
    }
    if (fctx->has_function("posix_memalign") &&
        fctx->get_function("posix_memalign")->attribs.libfunc ==
            foptim::fir::LibFunc::PosixMemalign) {
      foptim::fir::generate_posix_memalign_helper(fctx);
    }
  }
  {
    ZoneScopedN("Populating Globals + Functions");
    for (auto &globals : mod.global_values()) {
      convert(mod, globals, fctx, valueToValue);
    }
    for (auto &func : mod.functions()) {
      shed.push(nullptr, [&func, &fctx, &valueToValue]() {
        auto v = foptim::utils::TempAlloc<void *>::save();
        V2VMap func_values{valueToValue};
        convert(func, fctx, func_values);
        foptim::utils::TempAlloc<void *>::restore(v);
      });
      // convert(func, fctx, valueToValue);
    }
    shed.wait_till_done();
  }
  alias_meta = nullptr;
  asm_ids = nullptr;
}

}  // namespace

void load_llvm_ir(const char *filename, foptim::fir::Context &fctx,
                  foptim::JobSheduler &shed) {
  llvm::LLVMContext context;
  llvm::SMDiagnostic error;
  std::unique_ptr<llvm::Module> module;

  {
    ZoneScopedN("LLVM");
    llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer_or_err =
        llvm::MemoryBuffer::getFileOrSTDIN(filename);
    if (std::error_code ec = buffer_or_err.getError()) {
      llvm::errs() << "FAILED TO OPEN: '" << filename << "' - " << ec.message()
                   << "\n";
      std::abort();
    }
    // 2. Parse the LLVM IR from the memory buffer
    module =
        llvm::parseIR(buffer_or_err.get()->getMemBufferRef(), error, context);
  }

  if (module) {
    convert(*module, fctx, shed);
  } else {
    // error.print can sometimes offer better formatting than getMessage()
    llvm::errs() << "FAILED TO PARSE: '" << filename << "' - "
                 << error.getMessage() << "\n";
    std::abort();
  }
}
