#pragma once
#include <fmt/base.h>
#include <fmt/core.h>

#include <limits>
#include <optional>

#include "config/compiler_config.hpp"
#include "ir/builder.hpp"
#include "ir/constant_value_ref.hpp"
#include "ir/function.hpp"
#include "ir/helpers.hpp"
#include "ir/instruction_data.hpp"
#include "optim/analysis/analysis_manager.hpp"
#include "optim/function_pass.hpp"
#include "optim/helper/sat_expand.hpp"
#include "utils/string.hpp"

namespace foptim::optim {

class LegalizeVecs final : public FunctionPass {
  // one global per distinct scalar float constant of a function
  using FloatPool = TMap<std::pair<u32, u64>, fir::Global>;

  // loads the constant from a new global right before instr
  fir::ValueR load_constant_global(fir::Context &ctx, fir::Instr instr,
                                   fir::ConstantValueR constant) {
    const auto size = (constant->type->get_bitwidth() + 7) / 8;
    // numbered per function so the name does not depend on the job order
    auto func = instr->get_parent()->get_parent();
    IRString name;
    fmt::format_to(std::back_inserter(name), "const_legalizeVec_{}_{}",
                   func->name.c_str(), func->n_vec_constants++);
    auto global = ctx->insert_global(std::move(name), size);
    global->is_constant = true;
    global->linkage = fir::Linkage::Internal;
    global->init_value = foptim::utils::IRAlloc<uint8_t>{}.allocate(size);
    memset(global->init_value, 0, size);

    convert_constant_init(global->init_value, constant, global);

    fir::Builder bb{instr};
    return bb.build_load(constant->type,
                         fir::ValueR{ctx->get_constant_value(global)}, false,
                         false);
  }

  // scalar float constants are read from memory, the alternative is a movabs
  // and a move into the vector register for every use
  bool make_scalar_float_global(fir::Context &ctx, fir::Instr instr,
                                u32 arg_indx, FloatPool &pool) {
    auto constant = instr->args[arg_indx].as_constant();
    const u32 bits = constant->type->get_bitwidth();
    const u64 pattern = bits == 32 ? std::bit_cast<u32>(constant->as_f32())
                                   : std::bit_cast<u64>(constant->as_f64());
    // zero and all ones are made in the register (vxor, vpcmpeq)
    if (pattern == 0 ||
        pattern == (bits == 32 ? std::numeric_limits<u32>::max()
                               : std::numeric_limits<u64>::max())) {
      return false;
    }
    auto &global = pool[{bits, pattern}];
    if (global == nullptr) {
      const auto size = bits / 8;
      auto func = instr->get_parent()->get_parent();
      IRString name;
      fmt::format_to(std::back_inserter(name), "const_legalizeVec_{}_{}",
                     func->name.c_str(), func->n_vec_constants++);
      global = ctx->insert_global(std::move(name), size);
      global->is_constant = true;
      global->linkage = fir::Linkage::Internal;
      global->init_value = foptim::utils::IRAlloc<uint8_t>{}.allocate(size);
      memset(global->init_value, 0, size);
      convert_constant_init(global->init_value, constant, global);
    }
    fir::Builder bb{instr};
    auto load = bb.build_load(constant->type,
                              fir::ValueR{ctx->get_constant_value(global)},
                              false, false);
    instr.replace_arg(arg_indx, load);
    return true;
  }

  void make_constant_global(fir::Context &ctx, fir::Instr instr, u32 arg_indx) {
    auto load_val =
        load_constant_global(ctx, instr, instr->args[arg_indx].as_constant());
    instr.replace_arg(arg_indx, load_val);
  }

  // the matcher builds these with a vxor, no load from a constant needed
  static bool is_zero_vec(fir::ConstantValueR c) {
    for (const auto &m : c->as_vec().members) {
      const bool zero =
          (m->is_int() && m->as_int() == 0) ||
          (m->is_float() && m->as_f64() == 0.0 && !std::signbit(m->as_f64())) ||
          m->is_null();
      if (!zero) {
        return false;
      }
    }
    return true;
  }

  // A splat of an integer constant is one load from a constant global, the
  // alternative is a move to a register, to an xmm and the broadcast. A load of
  // a constant is rematerialized under register pressure, the three
  // instructions are not. Zero and all ones are made in the register, and the
  // shifts read their amount from the broadcast.
  bool legalize_int_splat_constant(fir::Context &ctx, fir::Instr instr) {
    if (!instr->args[0].is_constant() ||
        !instr->args[0].as_constant()->is_int()) {
      return false;
    }
    const auto ty = instr->result_type();
    const u32 total_bits = ty->get_bitwidth();
    if (!ty->is_vec() || (total_bits != 128 && total_bits != 256)) {
      return false;
    }
    const auto vec = ty->as_vec();
    const i128 value = instr->args[0].as_constant()->as_int();
    const u32 bw = vec.bitwidth;
    const i128 mask = bw >= 64 ? static_cast<i128>(~0ULL)
                               : ((static_cast<i128>(1) << bw) - 1);
    if ((value & mask) == 0 || (value & mask) == mask) {
      return false;
    }
    for (auto u : instr->get_uses()) {
      const auto user = u.user;
      if (user->is(fir::BinaryInstrSubType::Shl) ||
          user->is(fir::BinaryInstrSubType::Shr) ||
          user->is(fir::BinaryInstrSubType::AShr)) {
        return false;
      }
    }
    IRVec<fir::ConstantValueR> members;
    for (u32 i = 0; i < vec.member_number; i++) {
      members.push_back(ctx->get_constant_int(value, bw));
    }
    const auto splat = ctx->get_constant_value(std::move(members), ty);
    const auto load = load_constant_global(ctx, instr, splat);
    instr->replace_all_uses(load);
    instr.destroy();
    return true;
  }

  static void push_all_uses(TVec<fir::Instr> &worklist, fir::Instr instr) {
    for (auto u : instr->get_uses()) {
      worklist.push_back(u.user);
    }
  }

  // shift amount when every lane of a vector shifts by the same constant
  static std::optional<u64> splat_shift_amount(fir::ValueR v) {
    if (v.is_instr() && v.as_instr()->is(fir::VectorISubType::Broadcast)) {
      v = v.as_instr()->args[0];
    }
    if (v.is_constant() && v.as_constant()->is_int()) {
      return static_cast<u64>(v.as_constant()->as_int());
    }
    if (v.is_constant() && v.as_constant()->is_vec()) {
      const auto &members = v.as_constant()->as_vec().members;
      if (members.empty() || !members[0]->is_int()) {
        return std::nullopt;
      }
      for (const auto &m : members) {
        if (!m->is_int() || m->as_int() != members[0]->as_int()) {
          return std::nullopt;
        }
      }
      return static_cast<u64>(members[0]->as_int());
    }
    return std::nullopt;
  }

  // there are no byte shifts: shift the words and clear the bits that came
  // from the neighbouring byte, an arithmetic shift fills them with the sign
  // by xor and sub of the moved sign bit
  bool legalize_byte_shift(fir::Context &ctx, fir::Instr instr,
                           TVec<fir::Instr> &worklist) {
    using Sub = fir::BinaryInstrSubType;
    if (!(instr->is(Sub::Shl) || instr->is(Sub::Shr) || instr->is(Sub::AShr)) ||
        !instr->result_type()->is_vec()) {
      return false;
    }
    const auto vt = instr->result_type()->as_vec();
    const auto amount = splat_shift_amount(instr->args[1]);
    if (vt.bitwidth == 16 && amount && *amount < 16 &&
        instr->args[1].is_constant()) {
      // the matcher takes the amount as an immediate, a constant vector
      // would be moved into a global
      fir::Builder wb{instr};
      instr.replace_arg(
          1, wb.build_vbroadcast(fir::ValueR{ctx->get_constant_int(
                                     static_cast<i128>(*amount), 16)},
                                 instr->args[1].get_type()));
      return true;
    }
    if (vt.bitwidth != 8 || vt.member_number % 2 != 0) {
      return false;
    }
    // one value in a register for all lanes, the masks are made from it
    fir::ValueR var_amount;
    bool has_var_amount = false;
    if (!amount && instr->args[1].is_instr() &&
        instr->args[1].as_instr()->is(fir::VectorISubType::Broadcast) &&
        !instr->args[1].as_instr()->args[0].is_constant()) {
      var_amount = instr->args[1].as_instr()->args[0];
      has_var_amount = true;
    } else if (!amount || *amount >= 8) {
      return false;
    }
    fir::Builder b{instr};
    if (!has_var_amount && *amount == 0) {
      push_all_uses(worklist, instr);
      instr->replace_all_uses(instr->args[0]);
      instr.destroy();
      return true;
    }
    const auto byte_ty = instr->result_type();
    const auto word_ty =
        ctx->get_vec_type(vt.type, 16, static_cast<u16>(vt.member_number / 2));
    const auto i16_ty = ctx->get_int_type(16);
    const auto i8_ty = ctx->get_int_type(8);
    const auto splat = [&](u64 value, u32 bits, fir::TypeR ty) {
      return b.build_vbroadcast(
          fir::ValueR{ctx->get_constant_int(static_cast<i128>(value), bits)},
          ty);
    };
    const bool left = instr->is(Sub::Shl);
    // amount for the word shift and the byte masks as a vector each
    fir::ValueR word_amount;
    fir::ValueR keep_mask;
    fir::ValueR sign_mask;
    if (has_var_amount) {
      auto wide = b.build_zext(var_amount, i16_ty);
      word_amount = b.build_vbroadcast(wide, word_ty);
      const auto scalar_mask = [&](u64 base, bool shift_left) {
        auto c =
            fir::ValueR{ctx->get_constant_int(static_cast<i128>(base), 16)};
        auto m = shift_left ? b.build_shl(c, wide) : b.build_lshr(c, wide);
        return b.build_vbroadcast(b.build_itrunc(m, i8_ty), byte_ty);
      };
      keep_mask = scalar_mask(0xFF, left);
      if (instr->is(Sub::AShr)) {
        sign_mask = scalar_mask(0x80, false);
      }
    } else {
      word_amount = splat(*amount, 16, word_ty);
      keep_mask = splat(left ? (0xFFu << *amount) & 0xFFu : 0xFFu >> *amount, 8,
                        byte_ty);
      if (instr->is(Sub::AShr)) {
        sign_mask = splat(0x80u >> *amount, 8, byte_ty);
      }
    }
    auto words = b.build_conversion_op(instr->args[0], word_ty,
                                       fir::ConversionSubType::BitCast);
    auto shifted_words = left ? b.build_shl(words, word_amount)
                              : b.build_lshr(words, word_amount);
    auto bytes = b.build_conversion_op(shifted_words, byte_ty,
                                       fir::ConversionSubType::BitCast);
    auto res = b.build_binary_op(bytes, keep_mask, Sub::And);
    if (instr->is(Sub::AShr)) {
      auto flipped = b.build_binary_op(res, sign_mask, Sub::Xor);
      res = b.build_int_sub(flipped, sign_mask);
    }
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // there is no byte multiply: the even bytes are the low byte of the word
  // product, the odd bytes are the low byte of the product of the shifted
  // down words moved back up
  bool legalize_byte_mul(fir::Context &ctx, fir::Instr instr,
                         TVec<fir::Instr> &worklist) {
    using Sub = fir::BinaryInstrSubType;
    if (!instr->is(Sub::IntMul) || !instr->result_type()->is_vec()) {
      return false;
    }
    const auto vt = instr->result_type()->as_vec();
    if (vt.bitwidth != 8 || vt.member_number % 2 != 0) {
      return false;
    }
    fir::Builder b{instr};
    if (vt.member_number == 4 || vt.member_number == 8) {
      // partial vectors are multiplied in the lanes of a full xmm
      const auto wide_ty =
          ctx->get_vec_type(ctx->get_int_type(vt.member_number == 8 ? 16 : 32),
                            static_cast<u16>(vt.member_number));
      auto prod = b.build_int_mul(b.build_zext(instr->args[0], wide_ty),
                                  b.build_zext(instr->args[1], wide_ty));
      auto narrow = b.build_itrunc(prod, instr->result_type());
      push_all_uses(worklist, instr);
      instr->replace_all_uses(narrow);
      instr.destroy();
      return true;
    }
    if (vt.member_number != 16 && vt.member_number != 32) {
      return false;
    }
    const auto byte_ty = instr->result_type();
    const auto word_ty =
        ctx->get_vec_type(vt.type, 16, static_cast<u16>(vt.member_number / 2));
    const auto splat = [&](u64 value) {
      return b.build_vbroadcast(
          fir::ValueR{ctx->get_constant_int(static_cast<i128>(value), 16)},
          word_ty);
    };
    const auto to_words = [&](fir::ValueR v) {
      return b.build_conversion_op(v, word_ty, fir::ConversionSubType::BitCast);
    };
    auto x = to_words(instr->args[0]);
    auto y = to_words(instr->args[1]);
    auto even = b.build_binary_op(b.build_int_mul(x, y), splat(0xFF), Sub::And);
    auto odd = b.build_shl(
        b.build_int_mul(b.build_lshr(x, splat(8)), b.build_lshr(y, splat(8))),
        splat(8));
    auto res = b.build_conversion_op(b.build_binary_op(even, odd, Sub::Or),
                                     byte_ty, fir::ConversionSubType::BitCast);
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // x86 has no vector integer division. 8 and 16 bit lanes are widened to 32
  // bit and divided as f32 (exact for 16 bit operands, the truncating convert
  // gives the quotient), 32 bit lanes are divided as f64 in groups of four
  // (unsigned ones are moved into the signed range first), 64 bit lanes are
  // divided one by one. The remainder is x - (x / y) * y. A lane that divides
  // by zero gives garbage instead of a trap, the vectorizer only divides in
  // lanes that run the division in the scalar code.
  fir::ValueR lower_vec_int_div(fir::Context &ctx, fir::Builder &b,
                                fir::BinaryInstrSubType sub, fir::ValueR x,
                                fir::ValueR y, u32 bits, u32 n) {
    using Sub = fir::BinaryInstrSubType;
    const auto elem = ctx->get_int_type(static_cast<u16>(bits));
    const auto vty = ctx->get_vec_type(elem, static_cast<u16>(n));
    const bool is_signed = sub == Sub::IntSDiv || sub == Sub::IntSRem;
    const bool is_rem = sub == Sub::IntSRem || sub == Sub::IntURem;
    if (bits == 64) {
      fir::ValueR acc = x;
      for (u32 i = 0; i < n; i++) {
        fir::ValueR idx[1] = {fir::ValueR{ctx->get_constant_int(i, 32)}};
        auto a = b.build_extract_element(x, idx, elem);
        auto c = b.build_extract_element(y, idx, elem);
        acc =
            b.build_insert_element(acc, b.build_binary_op(a, c, sub), idx, vty);
      }
      return acc;
    }
    const u32 max_lanes = bits <= 16 ? 8 : 4;
    if (n > max_lanes) {
      const auto half = ctx->get_vec_type(elem, static_cast<u16>(n / 2));
      const auto lo = lower_vec_int_div(
          ctx, b, sub,
          b.build_vector_op(x, half, fir::VectorISubType::ExtractLow),
          b.build_vector_op(y, half, fir::VectorISubType::ExtractLow), bits,
          n / 2);
      const auto hi = lower_vec_int_div(
          ctx, b, sub,
          b.build_vector_op(x, half, fir::VectorISubType::ExtractHigh),
          b.build_vector_op(y, half, fir::VectorISubType::ExtractHigh), bits,
          n / 2);
      return b.build_vector_op(lo, hi, vty, fir::VectorISubType::Concat);
    }
    const auto i32_ty = ctx->get_int_type(32);
    const auto wide = ctx->get_vec_type(i32_ty, static_cast<u16>(n));
    const auto splat_int = [&](u64 v) {
      return b.build_vbroadcast(
          fir::ValueR{ctx->get_constant_int(static_cast<i128>(v), 32)}, wide);
    };
    fir::ValueR xi = x;
    fir::ValueR yi = y;
    fir::ValueR q;
    if (bits <= 16) {
      xi = is_signed ? b.build_sext(x, wide) : b.build_zext(x, wide);
      yi = is_signed ? b.build_sext(y, wide) : b.build_zext(y, wide);
      const auto fty =
          ctx->get_vec_type(ctx->get_float_type(32), static_cast<u16>(n));
      const auto xf =
          b.build_conversion_op(xi, fty, fir::ConversionSubType::SITOFP);
      const auto yf =
          b.build_conversion_op(yi, fty, fir::ConversionSubType::SITOFP);
      q = b.build_conversion_op(b.build_float_div(xf, yf), wide,
                                fir::ConversionSubType::FPTOSI);
    } else {
      const auto f64_ty = ctx->get_float_type(64);
      const auto fty = ctx->get_vec_type(f64_ty, static_cast<u16>(n));
      const auto splat_f64 = [&](f64 v) {
        return b.build_vbroadcast(
            fir::ValueR{ctx->get_constant_value(v, f64_ty)}, fty);
      };
      if (is_signed) {
        const auto xf =
            b.build_conversion_op(x, fty, fir::ConversionSubType::SITOFP);
        const auto yf =
            b.build_conversion_op(y, fty, fir::ConversionSubType::SITOFP);
        q = b.build_conversion_op(b.build_float_div(xf, yf), wide,
                                  fir::ConversionSubType::FPTOSI);
      } else {
        const auto flip = splat_int(0x80000000U);
        const auto bias = splat_f64(2147483648.0);
        const auto to_f64 = [&](fir::ValueR v) {
          auto s = b.build_binary_op(v, flip, Sub::Xor);
          return b.build_float_add(
              b.build_conversion_op(s, fty, fir::ConversionSubType::SITOFP),
              bias);
        };
        auto qf = b.build_float_div(to_f64(x), to_f64(y));
        // the convert only truncates inside the signed range
        qf = b.build_intrinsic(qf, fir::IntrinsicSubType::FTrunc, fty);
        auto qs = b.build_conversion_op(b.build_float_sub(qf, bias), wide,
                                        fir::ConversionSubType::FPTOSI);
        q = b.build_binary_op(qs, flip, Sub::Xor);
      }
    }
    fir::ValueR res = q;
    if (is_rem) {
      res = b.build_int_sub(xi, b.build_int_mul(q, yi));
    }
    return bits < 32 ? b.build_itrunc(res, vty) : res;
  }

  bool legalize_vec_int_div(fir::Context &ctx, fir::Instr instr,
                            TVec<fir::Instr> &worklist) {
    using Sub = fir::BinaryInstrSubType;
    if (!(instr->is(Sub::IntSDiv) || instr->is(Sub::IntUDiv) ||
          instr->is(Sub::IntSRem) || instr->is(Sub::IntURem)) ||
        !instr->result_type()->is_vec()) {
      return false;
    }
    const auto vt = instr->result_type()->as_vec();
    fir::Builder b{instr};
    const auto res = lower_vec_int_div(ctx, b, static_cast<Sub>(instr->subtype),
                                       instr->args[0], instr->args[1],
                                       vt.bitwidth, vt.member_number);
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // saturating add / subtract without a single instruction (everything but
  // full byte and word vectors) is written with min / max, compares and selects
  bool legalize_vec_sat(fir::Context &ctx, fir::Instr instr,
                        TVec<fir::Instr> &worklist) {
    if (!instr->is(fir::InstrType::Intrinsic) ||
        !is_sat_intrinsic(static_cast<fir::IntrinsicSubType>(instr->subtype)) ||
        !instr->result_type()->is_vec() ||
        sat_is_native(instr->result_type())) {
      return false;
    }
    fir::Builder b{instr};
    const auto res =
        expand_sat(ctx, b, static_cast<fir::IntrinsicSubType>(instr->subtype),
                   instr->args[0], instr->args[1]);
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // shuffles of byte and word lanes with a constant mask become one pshufb per
  // source (zeroing the lanes that come from the other one) and an or. pshufb
  // stays inside its 128 bit lane, a mask that crosses lanes is left alone
  bool legalize_narrow_shuffle(fir::Context &ctx, fir::Instr instr,
                               TVec<fir::Instr> &worklist) {
    if (!instr->is(fir::VectorISubType::Shuffle) ||
        !instr->args[2].is_constant() ||
        !instr->args[2].as_constant()->is_vec()) {
      return false;
    }
    const auto res_ty = instr->result_type()->as_vec();
    const auto src_ty = instr->args[0].get_type()->as_vec();
    if (res_ty.type != fir::VectorType::SubType::Integer ||
        (res_ty.bitwidth != 8 && res_ty.bitwidth != 16)) {
      return false;
    }
    const u32 lane_bytes = res_ty.bitwidth / 8;
    const u32 src_bytes = src_ty.member_number * lane_bytes;
    const u32 res_bytes = res_ty.member_number * lane_bytes;
    if ((src_bytes != 16 && src_bytes != 32) || res_bytes > src_bytes) {
      return false;
    }
    const auto &mask = instr->args[2].as_constant()->as_vec().members;
    constexpr i128 Zero = 0x80;
    TVec<i128> ctrl_a(src_bytes, Zero);
    TVec<i128> ctrl_b(src_bytes, Zero);
    bool use_a = false;
    bool use_b = false;
    for (u32 j = 0; j < mask.size(); j++) {
      const i128 m = mask[j]->as_int();
      if (m < 0) {
        continue;
      }
      const bool second = m >= src_ty.member_number;
      const u32 lane = static_cast<u32>(m) % src_ty.member_number;
      for (u32 t = 0; t < lane_bytes; t++) {
        const u32 pos = j * lane_bytes + t;
        const u32 idx = lane * lane_bytes + t;
        if (idx / 16 != pos / 16) {
          return false;
        }
        (second ? ctrl_b : ctrl_a)[pos] = idx % 16;
      }
      (second ? use_b : use_a) = true;
    }
    use_a |= !use_b;

    fir::Builder b{instr};
    const auto byte_ty = ctx->get_vec_type(fir::VectorType::SubType::Integer, 8,
                                           static_cast<u16>(src_bytes));
    const auto shuffle_with = [&](fir::ValueR src, const TVec<i128> &ctrl) {
      IRVec<fir::ConstantValueR> members;
      for (const i128 c : ctrl) {
        members.push_back(ctx->get_constant_int(c, 8));
      }
      auto bytes = lane_bytes == 1
                       ? src
                       : b.build_conversion_op(src, byte_ty,
                                               fir::ConversionSubType::BitCast);
      auto ctrl_vec =
          fir::ValueR{ctx->get_constant_value(std::move(members), byte_ty)};
      return b.build_vector_op(bytes, ctrl_vec, byte_ty,
                               fir::VectorISubType::ByteShuffle);
    };
    fir::ValueR res;
    if (use_a) {
      res = shuffle_with(instr->args[0], ctrl_a);
    }
    if (use_b) {
      auto from_b = shuffle_with(instr->args[1], ctrl_b);
      res = use_a ? b.build_binary_op(res, from_b, fir::BinaryInstrSubType::Or)
                  : from_b;
    }
    if (res_bytes == src_bytes) {
      if (lane_bytes != 1) {
        res = b.build_conversion_op(res, instr->result_type(),
                                    fir::ConversionSubType::BitCast);
      }
    } else {
      auto wide_ty = instr->args[0].get_type();
      if (lane_bytes != 1) {
        res = b.build_conversion_op(res, wide_ty,
                                    fir::ConversionSubType::BitCast);
      }
      res = b.build_vector_op(res, instr->result_type(),
                              fir::VectorISubType::ExtractLow);
    }
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // A shuffle of one 256 bit source that moves lanes across the two 128 bit
  // halves (or narrows to something other than a half) becomes a vpermd on
  // dwords. Lanes narrower than a dword first go through a pshufb that packs
  // the bytes of every result dword next to each other inside the half they
  // come from, so every result dword has to read one half only.
  bool legalize_cross_lane_shuffle(fir::Context &ctx, fir::Instr instr,
                                   TVec<fir::Instr> &worklist) {
    if (!instr->is(fir::VectorISubType::Shuffle) ||
        !instr->args[2].is_constant() ||
        !instr->args[2].as_constant()->is_vec()) {
      return false;
    }
    const auto res_ty = instr->result_type()->as_vec();
    const auto src_ty = instr->args[0].get_type()->as_vec();
    if (res_ty.type != fir::VectorType::SubType::Integer) {
      return false;
    }
    const u32 lane_bytes = res_ty.bitwidth / 8;
    const u32 n_src = src_ty.member_number;
    const u32 src_bytes = n_src * lane_bytes;
    const u32 res_bytes = res_ty.member_number * lane_bytes;
    if (lane_bytes == 0 || lane_bytes > 8 || src_bytes != 32 ||
        (res_bytes != 16 && res_bytes != 32) ||
        (instr->args[1] != instr->args[0] && !instr->args[1].is_poison())) {
      return false;
    }
    const auto &mask = instr->args[2].as_constant()->as_vec().members;
    TVec<i32> src_byte(res_bytes, -1);
    for (u32 j = 0; j < mask.size(); j++) {
      const i128 m = mask[j]->as_int();
      if (m < 0) {
        continue;
      }
      const u32 lane = static_cast<u32>(m) % n_src;
      for (u32 t = 0; t < lane_bytes; t++) {
        src_byte[j * lane_bytes + t] = static_cast<i32>(lane * lane_bytes + t);
      }
    }
    {
      bool half_lo = res_bytes == 16;
      bool half_hi = res_bytes == 16;
      bool in_lane_same = lane_bytes >= 4 && res_bytes == 32;
      bool splat = lane_bytes >= 4 && res_bytes == 32;
      for (u32 pos = 0; pos < res_bytes; pos++) {
        const i32 sb = src_byte[pos];
        if (sb < 0) {
          continue;
        }
        half_lo = half_lo && sb == static_cast<i32>(pos);
        half_hi = half_hi && sb == static_cast<i32>(pos + 16);
        splat = splat && sb == static_cast<i32>(pos % lane_bytes);
        in_lane_same = in_lane_same && sb / 16 == static_cast<i32>(pos / 16) &&
                       sb % 16 == src_byte[pos % 16] % 16;
      }
      if (half_lo || half_hi || in_lane_same || splat) {
        return false;
      }
    }
    const u32 n_dst_dwords = res_bytes / 4;
    TVec<i128> perm(8, 0);
    TVec<i128> ctrl(32, 0x80);
    bool need_pshufb = false;
    if (lane_bytes >= 4) {
      for (u32 d = 0; d < n_dst_dwords; d++) {
        if (src_byte[d * 4] >= 0) {
          perm[d] = src_byte[d * 4] / 4;
        }
      }
    } else {
      need_pshufb = true;
      u32 next_slot[2] = {0, 4};
      for (u32 d = 0; d < n_dst_dwords; d++) {
        i32 half = -1;
        for (u32 t = 0; t < 4; t++) {
          const i32 sb = src_byte[d * 4 + t];
          if (sb < 0) {
            continue;
          }
          if (half >= 0 && half != sb / 16) {
            return false;
          }
          half = sb / 16;
        }
        if (half < 0) {
          continue;
        }
        const u32 slot = next_slot[half]++;
        if (slot >= (half == 0 ? 4U : 8U)) {
          return false;
        }
        perm[d] = slot;
        for (u32 t = 0; t < 4; t++) {
          const i32 sb = src_byte[d * 4 + t];
          if (sb >= 0) {
            // the control indexes inside the half of the byte it fills
            ctrl[(slot / 4) * 16 + (slot % 4) * 4 + t] = sb % 16;
          }
        }
      }
    }
    fir::Builder b{instr};
    const auto i8_ty = ctx->get_vec_type(fir::VectorType::SubType::Integer, 8,
                                         static_cast<u16>(32));
    const auto i32_ty = ctx->get_vec_type(fir::VectorType::SubType::Integer, 32,
                                          static_cast<u16>(8));
    const auto const_vec = [&](const TVec<i128> &vals, u32 bits,
                               fir::TypeR ty) {
      IRVec<fir::ConstantValueR> members;
      for (const i128 v : vals) {
        members.push_back(ctx->get_constant_int(v, bits));
      }
      return fir::ValueR{ctx->get_constant_value(std::move(members), ty)};
    };
    fir::ValueR cur = instr->args[0];
    if (need_pshufb) {
      const auto bytes = lane_bytes == 1
                             ? cur
                             : b.build_conversion_op(
                                   cur, i8_ty, fir::ConversionSubType::BitCast);
      cur = b.build_vector_op(bytes, const_vec(ctrl, 8, i8_ty), i8_ty,
                              fir::VectorISubType::ByteShuffle);
    }
    const auto dwords =
        b.build_conversion_op(cur, i32_ty, fir::ConversionSubType::BitCast);
    auto permuted = b.build_intrinsic(dwords, const_vec(perm, 32, i32_ty),
                                      fir::IntrinsicSubType::PermD);
    fir::ValueR res = permuted;
    if (res_bytes == 16) {
      const auto xmm_ty = ctx->get_vec_type(fir::VectorType::SubType::Integer,
                                            32, static_cast<u16>(4));
      res = b.build_vector_op(res, xmm_ty, fir::VectorISubType::ExtractLow);
    }
    res = b.build_conversion_op(res, instr->result_type(),
                                fir::ConversionSubType::BitCast);
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  // a byte swap of the lanes of a 128 or 256 bit vector is one pshufb, the
  // control reverses the bytes inside every lane
  bool legalize_vec_bswap(fir::Context &ctx, fir::Instr instr,
                          TVec<fir::Instr> &worklist) {
    if (!instr->is(fir::IntrinsicSubType::Bswap) ||
        !instr->result_type()->is_vec()) {
      return false;
    }
    const auto vec_ty = instr->result_type()->as_vec();
    if (vec_ty.type != fir::VectorType::SubType::Integer ||
        vec_ty.bitwidth < 16 || vec_ty.bitwidth > 64) {
      return false;
    }
    const u32 lane_bytes = vec_ty.bitwidth / 8;
    const u32 bytes = vec_ty.member_number * lane_bytes;
    if (bytes != 16 && bytes != 32) {
      return false;
    }
    fir::Builder b{instr};
    const auto byte_ty = ctx->get_vec_type(fir::VectorType::SubType::Integer, 8,
                                           static_cast<u16>(bytes));
    IRVec<fir::ConstantValueR> members;
    for (u32 pos = 0; pos < bytes; pos++) {
      const u32 lane_start = pos / lane_bytes * lane_bytes;
      members.push_back(ctx->get_constant_int(
          lane_bytes - 1 - (pos - lane_start) + (lane_start % 16), 8));
    }
    auto ctrl_vec =
        fir::ValueR{ctx->get_constant_value(std::move(members), byte_ty)};
    auto src = b.build_conversion_op(instr->args[0], byte_ty,
                                     fir::ConversionSubType::BitCast);
    auto shuf = b.build_vector_op(src, ctrl_vec, byte_ty,
                                  fir::VectorISubType::ByteShuffle);
    auto res = b.build_conversion_op(shuf, instr->result_type(),
                                     fir::ConversionSubType::BitCast);
    push_all_uses(worklist, instr);
    instr->replace_all_uses(res);
    instr.destroy();
    return true;
  }

  bool legalize(fir::Context &ctx, fir::Instr instr, TVec<fir::Instr> &worklist,
                FloatPool &pool) {
    if (legalize_vec_bswap(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_byte_shift(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_byte_mul(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_vec_int_div(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_vec_sat(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_narrow_shuffle(ctx, instr, worklist)) {
      return true;
    }
    if (legalize_cross_lane_shuffle(ctx, instr, worklist)) {
      return true;
    }
    // constant vector operands get moved into globals, whatever else happens
    bool changed = false;
    if ((instr->is(fir::BinaryInstrSubType::FloatAdd) ||
         instr->is(fir::BinaryInstrSubType::FloatSub) ||
         instr->is(fir::BinaryInstrSubType::FloatMul) ||
         instr->is(fir::BinaryInstrSubType::FloatDiv) ||
         instr->is(fir::InstrType::FCmp)) &&
        !instr->result_type()->is_vec()) {
      for (u32 arg_indx = 0; arg_indx < 2; arg_indx++) {
        if (instr->args[arg_indx].is_constant_float()) {
          changed |= make_scalar_float_global(ctx, instr, arg_indx, pool);
        }
      }
    }
    for (size_t arg_indx = 0; arg_indx < instr->args.size(); arg_indx++) {
      auto arg = instr->args[arg_indx];
      // the matcher reads the mask of a shuffle as an immediate
      if (arg_indx == 2 && instr->is(fir::VectorISubType::Shuffle)) {
        continue;
      }
      // replace vec with reference to global variable
      if (arg.is_constant() && arg.as_constant()->is_vec() &&
          !is_zero_vec(arg.as_constant())) {
        make_constant_global(ctx, instr, arg_indx);
        changed = true;
      }
    }

    // the same for constants passed as block arguments of a branch
    for (size_t bb_id = 0; bb_id < instr->bbs.size(); bb_id++) {
      for (size_t i = 0; i < instr->bbs[bb_id].args.size(); i++) {
        auto arg = instr->bbs[bb_id].args[i];
        if (arg.is_constant() && arg.as_constant()->is_vec() &&
            !is_zero_vec(arg.as_constant())) {
          auto load_val = load_constant_global(ctx, instr, arg.as_constant());
          instr.replace_bb_arg(bb_id, i, load_val);
          changed = true;
        }
      }
    }

    // fmax can never take immediate even for singular values
    if (instr->is(fir::IntrinsicSubType::FMax) ||
        instr->is(fir::IntrinsicSubType::FMin)) {
      if (instr->args[0].is_constant_float()) {
        make_constant_global(ctx, instr, 0);
        return true;
      }
      if (instr->args[1].is_constant_float()) {
        make_constant_global(ctx, instr, 1);
        return true;
      }
    }

    if ((instr->is(fir::BinaryInstrSubType::FloatAdd) ||
         instr->is(fir::BinaryInstrSubType::FloatSub) ||
         instr->is(fir::BinaryInstrSubType::FloatMul) ||
         instr->is(fir::BinaryInstrSubType::FloatDiv) ||
         instr->is(fir::InstrType::FCmp)) &&
        instr->result_type()->is_vec()) {
      if (instr->args[0].is_constant_float()) {
        make_constant_global(ctx, instr, 0);
        return true;
      }
      if (instr->args[1].is_constant_float()) {
        make_constant_global(ctx, instr, 1);
        return true;
      }
    }

    if (instr->is(fir::IntrinsicSubType::FAbs) &&
        instr->result_type()->is_vec()) {
      fir::Builder b{instr};
      auto width = instr->result_type()->as_vec().bitwidth;
      auto f_type = ctx->get_float_type(width);
      ASSERT(width == 64 || width == 32);
      fir::ValueR broad{};
      if (width == 64) {
        broad = b.build_vbroadcast(
            fir::ValueR{ctx->get_constant_value(
                std::bit_cast<f64>(static_cast<u64>(0x7fffffffffffffff)),
                f_type)},
            instr->result_type());
      } else {
        broad = b.build_vbroadcast(
            fir::ValueR{ctx->get_constant_value(
                std::bit_cast<f32>(static_cast<u32>(0x7fffffff)), f_type)},
            instr->result_type());
      }
      auto r = b.build_binary_op(instr->args[0], broad,
                                 fir::BinaryInstrSubType::And);
      push_all_uses(worklist, instr);
      instr->replace_all_uses(r);
      instr.destroy();
      return true;
    }
    // TODO: is this check for avx512 sufficient/correct?
    if (instr->is(fir::VectorISubType::Broadcast)) {
      // TODO: this shouldnt realy be a thing ??
      if (instr->args[0].is_constant_float()) {
        make_constant_global(ctx, instr, 0);
        return true;
      }
      if (legalize_int_splat_constant(ctx, instr)) {
        return true;
      }
      if (!ctx.config->target.features.avx512f &&
          instr->result_type()->get_bitwidth() >= 512) {
        // auto funcy = instr->get_parent()->get_parent().func;
        // fmt::println("{:cd}", *funcy);
        // fmt::println("{}", instr);
        fir::Builder buh{instr};
        auto old_type = instr->result_type()->as_vec();
        auto new_type = ctx->get_vec_type(old_type.type, old_type.bitwidth,
                                          old_type.member_number / 2);
        auto a1 = buh.build_vbroadcast(instr->args[0], new_type);
        auto a2 = buh.build_vbroadcast(instr->args[0], new_type);
        auto r = buh.build_vector_op(a1, a2, instr->result_type(),
                                     fir::VectorISubType::Concat);
        push_all_uses(worklist, instr);
        instr->replace_all_uses(r);
        instr.destroy();
        // fmt::println("{:cd}", *funcy);
        // TODO("split");
        return true;
      }
    }
    // An integer add reduction of more than one register adds the registers as
    // vectors and reduces the sum once, an extend feeding it is split along so
    // the wide extend never exists. The float add keeps its order.
    if (instr->is(fir::ReduceInstrSubType::Add) &&
        instr->args[0].get_type()->get_bitwidth() >
            (ctx.config->target.features.avx512f ? 512U : 256U)) {
      fir::Builder buh{instr};
      const u32 max_bits = ctx.config->target.features.avx512f ? 512U : 256U;
      const auto src = instr->args[0];
      auto half_ty = [&](fir::TypeR t) {
        const auto v = t->as_vec();
        return ctx->get_vec_type(v.type, v.bitwidth, v.member_number / 2);
      };
      auto halves = [&](fir::ValueR v) {
        const auto ty = half_ty(v.get_type());
        return std::pair{
            buh.build_vector_op(v, ty, fir::VectorISubType::ExtractLow),
            buh.build_vector_op(v, ty, fir::VectorISubType::ExtractHigh)};
      };
      fir::ValueR r;
      if (instr->result_type()->is_float()) {
        const auto [lo, hi] = halves(src);
        r = buh.build_float_add(
            buh.build_reduce(lo, fir::ReduceInstrSubType::Add),
            buh.build_reduce(hi, fir::ReduceInstrSubType::Add));
        worklist.push_back(r.as_instr()->args[0].as_instr());
        worklist.push_back(r.as_instr()->args[1].as_instr());
      } else {
        const bool is_ext = src.is_instr() &&
                            src.as_instr()->get_n_uses() == 1 &&
                            (src.as_instr()->is(fir::InstrType::ZExt) ||
                             src.as_instr()->is(fir::InstrType::SExt));
        const bool sign = is_ext && src.as_instr()->is(fir::InstrType::SExt);
        // the sum of the registers of v, or of the extend of v to wide
        auto fold = [&](auto &&self, fir::ValueR v,
                        fir::TypeR wide) -> fir::ValueR {
          if (wide->get_bitwidth() <= max_bits) {
            if (!is_ext) {
              return v;
            }
            return sign ? buh.build_sext(v, wide) : buh.build_zext(v, wide);
          }
          const auto [lo, hi] = halves(v);
          const auto wh = half_ty(wide);
          return buh.build_int_add(self(self, lo, wh), self(self, hi, wh));
        };
        const auto inner = is_ext ? src.as_instr()->args[0] : src;
        r = buh.build_reduce(fold(fold, inner, src.get_type()),
                             fir::ReduceInstrSubType::Add);
      }
      push_all_uses(worklist, instr);
      instr->replace_all_uses(r);
      instr.destroy();
      return true;
    }
    return changed;
  }

 public:
  PreservedAnalysis apply(fir::Context &ctx, fir::Function &func) override {
    TVec<fir::Instr> worklist;
    FloatPool pool;
    // TODO(PERF): do prefiltering
    for (auto bb : func.basic_blocks) {
      for (auto instruction : bb->instructions) {
        worklist.push_back(instruction);
      }
    }

    bool modified = false;
    while (!worklist.empty()) {
      auto curr = worklist.back();
      worklist.pop_back();
      // an instruction can be queued several times and destroyed by the first
      if (!curr.is_valid()) {
        continue;
      }
      modified |= legalize(ctx, curr, worklist, pool);
    }
    return modified ? PreservedAnalysis::none() : PreservedAnalysis::all();
  }
};
}  // namespace foptim::optim
