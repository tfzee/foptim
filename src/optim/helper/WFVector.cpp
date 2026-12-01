#include "WFVector.hpp"

#include <fmt/base.h>

#include <optional>

#include "ir/builder.hpp"
#include "ir/context.hpp"
#include "ir/helpers.hpp"
#include "ir/instruction.hpp"
#include "ir/instruction_data.hpp"

namespace foptim::optim {

constexpr bool debug_print = false;

std::optional<i64> can_whole_function_vectorize(fir::Function &func, u64 lanes,
                                                bool has_vector_popcnt) {
  // just ignore control flow for now
  // also ignore memory stuff for now
  if (!func.attribs.mem_read_none || func.attribs.variadic ||
      func.attribs.no_return || func.func_ty->as_func().is_multi_return()) {
    return {};
  }
  switch (func.attribs.linkage) {
    case fir::Linkage::Weak:
    case fir::Linkage::WeakODR:
    case fir::Linkage::LinkOnce:
      return {};
    case fir::Linkage::External:
    case fir::Linkage::Internal:
    case fir::Linkage::LinkOnceODR:
      break;
  }
  i64 cost = 0;
  for (auto bb : func.basic_blocks) {
    for (auto instr : bb->instructions) {
      switch (instr->instr_type) {
        case fir::InstrType::CallInstr:
          if (instr->args[0].is_constant_func()) {
            if (!instr->args[0]
                     .as_constant()
                     ->as_func()
                     .func->attribs.maybe_can_wfvec) {
              return {};
            }
          }
          break;
        case fir::InstrType::BinaryInstr:
          switch (static_cast<fir::BinaryInstrSubType>(instr->subtype)) {
            case fir::BinaryInstrSubType::FloatAdd:
            case fir::BinaryInstrSubType::FloatMul:
            case fir::BinaryInstrSubType::PtrAdd:
            case fir::BinaryInstrSubType::IntAdd:
            case fir::BinaryInstrSubType::IntSub:
            case fir::BinaryInstrSubType::IntMul:
            case fir::BinaryInstrSubType::FloatSub:
            case fir::BinaryInstrSubType::And:
            case fir::BinaryInstrSubType::Or:
            case fir::BinaryInstrSubType::Xor:
            case fir::BinaryInstrSubType::FloatDiv:
            case fir::BinaryInstrSubType::Shl:
            case fir::BinaryInstrSubType::Shr:
            case fir::BinaryInstrSubType::AShr:
              cost -= static_cast<i64>(lanes);
              break;
            case fir::BinaryInstrSubType::INVALID:
            case fir::BinaryInstrSubType::IntSRem:
            case fir::BinaryInstrSubType::IntURem:
            case fir::BinaryInstrSubType::IntSDiv:
            case fir::BinaryInstrSubType::IntUDiv:
              if (debug_print) {
                fmt::println("FAILED {}", instr);
              }
              return {};
          }
          break;
        case fir::InstrType::ReturnInstr:
          if (instr->args.size() != 1) {
            return {};
          }
          break;
        case fir::InstrType::Intrinsic:
          switch (static_cast<fir::IntrinsicSubType>(instr->subtype)) {
            case fir::IntrinsicSubType::FAbs:
            case fir::IntrinsicSubType::Abs:
            case fir::IntrinsicSubType::UMin:
            case fir::IntrinsicSubType::UMax:
            case fir::IntrinsicSubType::SMin:
            case fir::IntrinsicSubType::SMax:
            case fir::IntrinsicSubType::FMin:
            case fir::IntrinsicSubType::FMax:
            case fir::IntrinsicSubType::FMinimum:
            case fir::IntrinsicSubType::FMaximum:
            case fir::IntrinsicSubType::FRound:
            case fir::IntrinsicSubType::FCeil:
            case fir::IntrinsicSubType::FFloor:
            case fir::IntrinsicSubType::FTrunc:
              cost -= static_cast<i64>(lanes);
              break;
            case fir::IntrinsicSubType::CTTZ:
            case fir::IntrinsicSubType::CTLZ:
              // TODO: expensive but how expensive
              cost += 10;
              break;
            case fir::IntrinsicSubType::PopCnt:
              // AVX2 has no vector popcnt
              if (!has_vector_popcnt) {
                return {};
              }
              if (instr->args[0].get_type()->get_bitwidth() < 32) {
                return {};
              }
              cost -= static_cast<i64>(lanes);
              break;
            case fir::IntrinsicSubType::Bswap:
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
            case fir::IntrinsicSubType::UAddSat:
            case fir::IntrinsicSubType::USubSat:
            case fir::IntrinsicSubType::SAddSat:
            case fir::IntrinsicSubType::SSubSat:
              return {};
            case fir::IntrinsicSubType::INVALID:
            case fir::IntrinsicSubType::VA_start:
            case fir::IntrinsicSubType::VA_end:
            case fir::IntrinsicSubType::IsConstant:
              // TODO: prob can do them aswell
            case fir::IntrinsicSubType::Memcpy:
            case fir::IntrinsicSubType::Memset:
            case fir::IntrinsicSubType::Memmove:
            case fir::IntrinsicSubType::Memcmp:
            case fir::IntrinsicSubType::MaskedLoad:
            case fir::IntrinsicSubType::Gather:
            case fir::IntrinsicSubType::MaskedStore:
            case fir::IntrinsicSubType::InlineAsm:
            case fir::IntrinsicSubType::InlineAsmPure:
            case fir::IntrinsicSubType::TlsAddress:
            case fir::IntrinsicSubType::FrameAddress:
              return {};
          }
          break;
        case fir::InstrType::UnaryInstr:
          switch (static_cast<fir::UnaryInstrSubType>(instr->subtype)) {
            case fir::UnaryInstrSubType::INVALID:
              return {};
            case fir::UnaryInstrSubType::FloatNeg:
            case fir::UnaryInstrSubType::IntNeg:
            case fir::UnaryInstrSubType::Not:
            case fir::UnaryInstrSubType::FloatSqrt:
              cost -= static_cast<i64>(lanes);
              break;
              fmt::println("{}", instr);
              IMPL("impl wfvector unary");
              return {};
          }
        case fir::InstrType::ZExt:
          break;
        case fir::InstrType::Conversion: {
          switch (static_cast<fir::ConversionSubType>(instr->subtype)) {
            case fir::ConversionSubType::BitCast:
            case fir::ConversionSubType::SITOFP:
            case fir::ConversionSubType::FPTOUI:
            case fir::ConversionSubType::FPTOSI:
            case fir::ConversionSubType::UITOFP:
            case fir::ConversionSubType::FPEXT:
            case fir::ConversionSubType::FPTRUNC:
              cost += 1;
              break;
            case fir::ConversionSubType::PtrToInt:
            case fir::ConversionSubType::IntToPtr:
              break;
            case fir::ConversionSubType::INVALID:
              fmt::println("{}", instr);
              IMPL("impl wfvector conversion");
              return {};
          }
          break;
        }
        case fir::InstrType::SelectInstr:
        case fir::InstrType::ITrunc:
        case fir::InstrType::SExt:
          break;
        case fir::InstrType::ICmp:
        case fir::InstrType::FCmp:
          cost -= static_cast<i64>(lanes);
          break;
        case fir::InstrType::Unreachable:
        case fir::InstrType::BranchInstr:
          break;
        case fir::InstrType::AllocaInstr:
        case fir::InstrType::ExtractElement:
        case fir::InstrType::InsertElement:
        case fir::InstrType::VectorInstr:
        case fir::InstrType::ReduceInstr:
        case fir::InstrType::CondBranchInstr:
        case fir::InstrType::SwitchInstr:
        case fir::InstrType::LoadInstr:
        case fir::InstrType::StoreInstr:
        case fir::InstrType::AtomicRMW:
        case fir::InstrType::Fence:
          if (debug_print) {
            fmt::println("FAILED {}", instr);
          }
          return {};
      }
    }
  }
  (void)func;
  (void)lanes;
  return {cost};
}

static fir::ValueR convert_value(fir::ContextData *ctx, fir::Builder &buh,
                                 fir::ValueR v, u64 n_lanes,
                                 fir::ContextData::V2VMap &subs) {
  if (v.is_constant()) {
    return buh.build_vbroadcast(v, ctx->get_vec_type(v.get_type(), n_lanes));
  }
  // if (!subs.contains(v)) {
  //   if (v.is_instr()) {
  //     fmt::println("Didnt find {:cd}", v.as_instr());
  //   } else {
  //     fmt::println("Didnt find {:cd}", v);
  //   }
  //   ASSERT(false);
  // }
  return subs.at(v);
}

std::optional<fir::FunctionR> whole_function_vectorize(fir::Function &func,
                                                       u64 n_lanes) {
  auto *ctx = func.ctx;
  auto new_name = fmt::format("{}_wfvec_{}", func.getName(), n_lanes);
  if (ctx->has_function(new_name.c_str())) {
    return ctx->get_function(new_name.c_str());
  }

  IRVec<fir::TypeR> new_args;
  for (auto arg : func.func_ty->as_func().arg_types) {
    new_args.push_back(ctx->get_vec_type(arg, n_lanes));
  }

  auto new_func_type = ctx->get_func_ty(
      ctx->get_vec_type(func.func_ty->as_func().return_type(), n_lanes),
      std::move(new_args));

  auto new_f = ctx->create_function(new_name.c_str(), new_func_type);
  new_f.func->attribs = func.attribs;
  new_f.func->attribs.maybe_can_wfvec = false;
  fir::ContextData::V2VMap subs;
  // for now
  ASSERT(func.n_bbs() == 1);
  {
    auto bb = func.basic_blocks[0];
    auto nbb = new_f->basic_blocks[0];
    auto buh = nbb.builder_at_end();
    for (size_t arg_i = 0; arg_i < bb->n_args(); arg_i++) {
      subs.insert(
          {fir::ValueR{bb->args[arg_i]}, fir::ValueR{nbb->args[arg_i]}});
    }
    for (auto instr : bb->instructions) {
      switch (instr->instr_type) {
        case fir::InstrType::BinaryInstr:
          switch (static_cast<fir::BinaryInstrSubType>(instr->subtype)) {
            case fir::BinaryInstrSubType::PtrAdd:
            case fir::BinaryInstrSubType::IntAdd:
            case fir::BinaryInstrSubType::IntSub:
            case fir::BinaryInstrSubType::IntMul:
            case fir::BinaryInstrSubType::FloatSub:
            case fir::BinaryInstrSubType::FloatAdd:
            case fir::BinaryInstrSubType::FloatDiv:
            case fir::BinaryInstrSubType::And:
            case fir::BinaryInstrSubType::Or:
            case fir::BinaryInstrSubType::Xor:
            case fir::BinaryInstrSubType::Shr:
            case fir::BinaryInstrSubType::Shl:
            case fir::BinaryInstrSubType::FloatMul: {
              auto new_i = buh.build_binary_op(
                  convert_value(ctx, buh, instr->args[0], n_lanes, subs),
                  convert_value(ctx, buh, instr->args[1], n_lanes, subs),
                  static_cast<fir::BinaryInstrSubType>(instr->subtype));
              subs.insert({instr.result(), new_i});
              break;
            }
            case fir::BinaryInstrSubType::INVALID:
            case fir::BinaryInstrSubType::IntSRem:
            case fir::BinaryInstrSubType::IntURem:
            case fir::BinaryInstrSubType::IntSDiv:
            case fir::BinaryInstrSubType::IntUDiv:
            case fir::BinaryInstrSubType::AShr:
              fmt::println("{}", instr);
              TODO("impl");
          }
          break;
        case fir::InstrType::ReturnInstr: {
          if (instr->args.size() == 1) {
            buh.build_return(
                convert_value(ctx, buh, instr->args[0], n_lanes, subs));
          } else {
            TODO("impl");
          }
        } break;
        case fir::InstrType::Intrinsic:
          switch (static_cast<fir::IntrinsicSubType>(instr->subtype)) {
            case fir::IntrinsicSubType::Abs:
            case fir::IntrinsicSubType::FAbs: {
              auto new_i = buh.build_intrinsic(
                  convert_value(ctx, buh, instr->args[0], n_lanes, subs),
                  static_cast<fir::IntrinsicSubType>(instr->subtype));
              subs.insert({instr.result(), new_i});
            } break;
            case fir::IntrinsicSubType::UMin:
            case fir::IntrinsicSubType::UMax:
            case fir::IntrinsicSubType::SMin:
            case fir::IntrinsicSubType::SMax:
            case fir::IntrinsicSubType::FMinimum:
            case fir::IntrinsicSubType::FMaximum:
            case fir::IntrinsicSubType::FMin:
            case fir::IntrinsicSubType::FMax: {
              auto new_i = buh.build_intrinsic(
                  convert_value(ctx, buh, instr->args[0], n_lanes, subs),
                  convert_value(ctx, buh, instr->args[1], n_lanes, subs),
                  static_cast<fir::IntrinsicSubType>(instr->subtype));
              subs.insert({instr.result(), new_i});
            } break;
            case fir::IntrinsicSubType::Memcpy:
            case fir::IntrinsicSubType::Memset:
            case fir::IntrinsicSubType::Memmove:
            case fir::IntrinsicSubType::Memcmp:
            case fir::IntrinsicSubType::MaskedLoad:
            case fir::IntrinsicSubType::Gather:
            case fir::IntrinsicSubType::MaskedStore:
            case fir::IntrinsicSubType::InlineAsm:
            case fir::IntrinsicSubType::InlineAsmPure:
            case fir::IntrinsicSubType::TlsAddress:
            case fir::IntrinsicSubType::FrameAddress:
              return {};
            case fir::IntrinsicSubType::INVALID:
            case fir::IntrinsicSubType::CTLZ:
            case fir::IntrinsicSubType::CTTZ:
            case fir::IntrinsicSubType::VA_start:
            case fir::IntrinsicSubType::VA_end:
            case fir::IntrinsicSubType::PopCnt:
            case fir::IntrinsicSubType::Bswap:
            case fir::IntrinsicSubType::FRound:
            case fir::IntrinsicSubType::FCeil:
            case fir::IntrinsicSubType::FFloor:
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
            case fir::IntrinsicSubType::UAddSat:
            case fir::IntrinsicSubType::USubSat:
            case fir::IntrinsicSubType::SAddSat:
            case fir::IntrinsicSubType::SSubSat:
            case fir::IntrinsicSubType::IsConstant:
              fmt::println("{}", instr);
              TODO("impl");
          }
          break;
        case fir::InstrType::FCmp: {
          auto new_i = buh.build_float_cmp(
              convert_value(ctx, buh, instr->args[0], n_lanes, subs),
              convert_value(ctx, buh, instr->args[1], n_lanes, subs),
              static_cast<fir::FCmpInstrSubType>(instr->subtype));
          subs.insert({instr.result(), new_i});
          break;
        }
        case fir::InstrType::SelectInstr: {
          auto cond = convert_value(ctx, buh, instr->args[0], n_lanes, subs);
          auto a = convert_value(ctx, buh, instr->args[1], n_lanes, subs);
          auto b = convert_value(ctx, buh, instr->args[2], n_lanes, subs);
          auto new_i = buh.build_select(a.get_type(), cond, a, b);
          subs.insert({instr.result(), new_i});
          break;
        }
        case fir::InstrType::ICmp:
        case fir::InstrType::UnaryInstr:
        case fir::InstrType::ExtractElement:
        case fir::InstrType::InsertElement:
        case fir::InstrType::VectorInstr:
        case fir::InstrType::ReduceInstr:
        case fir::InstrType::ITrunc:
        case fir::InstrType::ZExt:
        case fir::InstrType::SExt:
        case fir::InstrType::Conversion:
        case fir::InstrType::CallInstr:
        case fir::InstrType::BranchInstr:
        case fir::InstrType::CondBranchInstr:
        case fir::InstrType::SwitchInstr:
        case fir::InstrType::Unreachable:
        case fir::InstrType::AllocaInstr:
        case fir::InstrType::LoadInstr:
        case fir::InstrType::StoreInstr:
        case fir::InstrType::AtomicRMW:
        case fir::InstrType::Fence:
          fmt::println("{}", instr);
          TODO("impl");
      }
    }
  }
  // fmt::println("{:cd}", *new_f.func);
  return {new_f};
}
}  // namespace foptim::optim
