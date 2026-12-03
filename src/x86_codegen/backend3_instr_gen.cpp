#include "backend3_instr_gen.hpp"

#include <fmt/base.h>

#include "backend3.hpp"
#include "config/compiler_config.hpp"
#include "mir/instr.hpp"
#include "mir/matcher_helpers.hpp"
#include "third_party/Zydis.h"
#include "utils/stats.hpp"
#include "utils/todo.hpp"
#include "utils/types.hpp"

namespace foptim::codegen {
namespace {

ZydisRegister get_reg_sized_gpr(const ZydisRegister *regs, u32 size) {
  switch (size) {
    case 1:
      return regs[0];
    case 2:
      return regs[1];
    case 4:
      return regs[2];
    case 8:
      return regs[3];
    default:
  }
  fmt::println("Got size: {} but only 1,2,4,8 is valid\n", size);
  ASSERT_M(false, "Tried to get invalid reg size");
  std::abort();
}

ZydisRegister get_reg_sized_vec(const ZydisRegister *regs, u32 size) {
  switch (size) {
    case 1:
    case 2:
    case 4:
    case 8:
    case 16:
      return regs[0];
    case 32:
      return regs[1];
    case 64:
      // TODO: i think avx512f is always included
      // ASSERT_M(utils::enable_avx512f,
      //          "Tried using avx512 types but didn't enable avx512 support");
      return regs[2];
    default:
  }
  fmt::println("Got size: {} but only 1,2,4,8,16,32,64 is valid\n", size);
  ASSERT_M(false, "Tried to get invalid reg size");
  std::abort();
}

ZydisRegister convert_reg(const fmir::VReg &reg) {
  constexpr ZydisRegister a_regs[] = {ZYDIS_REGISTER_AL, ZYDIS_REGISTER_AX,
                                      ZYDIS_REGISTER_EAX, ZYDIS_REGISTER_RAX};
  constexpr ZydisRegister b_regs[] = {ZYDIS_REGISTER_BL, ZYDIS_REGISTER_BX,
                                      ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_RBX};
  constexpr ZydisRegister c_regs[] = {ZYDIS_REGISTER_CL, ZYDIS_REGISTER_CX,
                                      ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_RCX};
  constexpr ZydisRegister d_regs[] = {ZYDIS_REGISTER_DL, ZYDIS_REGISTER_DX,
                                      ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_RDX};
  constexpr ZydisRegister di_regs[] = {ZYDIS_REGISTER_DIL, ZYDIS_REGISTER_DI,
                                       ZYDIS_REGISTER_EDI, ZYDIS_REGISTER_RDI};
  constexpr ZydisRegister si_regs[] = {ZYDIS_REGISTER_SIL, ZYDIS_REGISTER_SI,
                                       ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_RSI};
  constexpr ZydisRegister sp_regs[] = {ZYDIS_REGISTER_SPL, ZYDIS_REGISTER_SP,
                                       ZYDIS_REGISTER_ESP, ZYDIS_REGISTER_RSP};
  constexpr ZydisRegister bp_regs[] = {ZYDIS_REGISTER_BPL, ZYDIS_REGISTER_BP,
                                       ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_RBP};
  constexpr ZydisRegister r8_regs[] = {ZYDIS_REGISTER_R8B, ZYDIS_REGISTER_R8W,
                                       ZYDIS_REGISTER_R8D, ZYDIS_REGISTER_R8};
  constexpr ZydisRegister r9_regs[] = {ZYDIS_REGISTER_R9B, ZYDIS_REGISTER_R9W,
                                       ZYDIS_REGISTER_R9D, ZYDIS_REGISTER_R9};
  constexpr ZydisRegister r10_regs[] = {
      ZYDIS_REGISTER_R10B, ZYDIS_REGISTER_R10W, ZYDIS_REGISTER_R10D,
      ZYDIS_REGISTER_R10};
  constexpr ZydisRegister r11_regs[] = {
      ZYDIS_REGISTER_R11B, ZYDIS_REGISTER_R11W, ZYDIS_REGISTER_R11D,
      ZYDIS_REGISTER_R11};
  constexpr ZydisRegister r12_regs[] = {
      ZYDIS_REGISTER_R12B, ZYDIS_REGISTER_R12W, ZYDIS_REGISTER_R12D,
      ZYDIS_REGISTER_R12};
  constexpr ZydisRegister r13_regs[] = {
      ZYDIS_REGISTER_R13B, ZYDIS_REGISTER_R13W, ZYDIS_REGISTER_R13D,
      ZYDIS_REGISTER_R13};
  constexpr ZydisRegister r14_regs[] = {
      ZYDIS_REGISTER_R14B, ZYDIS_REGISTER_R14W, ZYDIS_REGISTER_R14D,
      ZYDIS_REGISTER_R14};
  constexpr ZydisRegister r15_regs[] = {
      ZYDIS_REGISTER_R15B, ZYDIS_REGISTER_R15W, ZYDIS_REGISTER_R15D,
      ZYDIS_REGISTER_R15};
  constexpr ZydisRegister xmm0_regs[] = {
      ZYDIS_REGISTER_XMM0, ZYDIS_REGISTER_YMM0, ZYDIS_REGISTER_ZMM0};
  constexpr ZydisRegister xmm1_regs[] = {
      ZYDIS_REGISTER_XMM1, ZYDIS_REGISTER_YMM1, ZYDIS_REGISTER_ZMM1};
  constexpr ZydisRegister xmm2_regs[] = {
      ZYDIS_REGISTER_XMM2, ZYDIS_REGISTER_YMM2, ZYDIS_REGISTER_ZMM2};
  constexpr ZydisRegister xmm3_regs[] = {
      ZYDIS_REGISTER_XMM3, ZYDIS_REGISTER_YMM3, ZYDIS_REGISTER_ZMM3};
  constexpr ZydisRegister xmm4_regs[] = {
      ZYDIS_REGISTER_XMM4, ZYDIS_REGISTER_YMM4, ZYDIS_REGISTER_ZMM4};
  constexpr ZydisRegister xmm5_regs[] = {
      ZYDIS_REGISTER_XMM5, ZYDIS_REGISTER_YMM5, ZYDIS_REGISTER_ZMM5};
  constexpr ZydisRegister xmm6_regs[] = {
      ZYDIS_REGISTER_XMM6, ZYDIS_REGISTER_YMM6, ZYDIS_REGISTER_ZMM6};
  constexpr ZydisRegister xmm7_regs[] = {
      ZYDIS_REGISTER_XMM7, ZYDIS_REGISTER_YMM7, ZYDIS_REGISTER_ZMM7};
  constexpr ZydisRegister xmm8_regs[] = {
      ZYDIS_REGISTER_XMM8, ZYDIS_REGISTER_YMM8, ZYDIS_REGISTER_ZMM8};
  constexpr ZydisRegister xmm9_regs[] = {
      ZYDIS_REGISTER_XMM9, ZYDIS_REGISTER_YMM9, ZYDIS_REGISTER_ZMM9};
  constexpr ZydisRegister xmm10_regs[] = {
      ZYDIS_REGISTER_XMM10, ZYDIS_REGISTER_YMM10, ZYDIS_REGISTER_ZMM10};
  constexpr ZydisRegister xmm11_regs[] = {
      ZYDIS_REGISTER_XMM11, ZYDIS_REGISTER_YMM11, ZYDIS_REGISTER_ZMM11};
  constexpr ZydisRegister xmm12_regs[] = {
      ZYDIS_REGISTER_XMM12, ZYDIS_REGISTER_YMM12, ZYDIS_REGISTER_ZMM12};
  constexpr ZydisRegister xmm13_regs[] = {
      ZYDIS_REGISTER_XMM13, ZYDIS_REGISTER_YMM13, ZYDIS_REGISTER_ZMM13};
  constexpr ZydisRegister xmm14_regs[] = {
      ZYDIS_REGISTER_XMM14, ZYDIS_REGISTER_YMM14, ZYDIS_REGISTER_ZMM14};
  constexpr ZydisRegister xmm15_regs[] = {
      ZYDIS_REGISTER_XMM15, ZYDIS_REGISTER_YMM15, ZYDIS_REGISTER_ZMM15};

  switch (reg.c_reg()) {
    case fmir::CReg::A:
      return get_reg_sized_gpr(a_regs, reg.size());
    case fmir::CReg::B:
      return get_reg_sized_gpr(b_regs, reg.size());
    case fmir::CReg::C:
      return get_reg_sized_gpr(c_regs, reg.size());
    case fmir::CReg::D:
      return get_reg_sized_gpr(d_regs, reg.size());
    case fmir::CReg::DI:
      return get_reg_sized_gpr(di_regs, reg.size());
    case fmir::CReg::SI:
      return get_reg_sized_gpr(si_regs, reg.size());
    case fmir::CReg::SP:
      return get_reg_sized_gpr(sp_regs, reg.size());
    case fmir::CReg::BP:
      return get_reg_sized_gpr(bp_regs, reg.size());
    case fmir::CReg::R8:
      return get_reg_sized_gpr(r8_regs, reg.size());
    case fmir::CReg::R9:
      return get_reg_sized_gpr(r9_regs, reg.size());
    case fmir::CReg::R10:
      return get_reg_sized_gpr(r10_regs, reg.size());
    case fmir::CReg::R11:
      return get_reg_sized_gpr(r11_regs, reg.size());
    case fmir::CReg::R12:
      return get_reg_sized_gpr(r12_regs, reg.size());
    case fmir::CReg::R13:
      return get_reg_sized_gpr(r13_regs, reg.size());
    case fmir::CReg::R14:
      return get_reg_sized_gpr(r14_regs, reg.size());
    case fmir::CReg::R15:
      return get_reg_sized_gpr(r15_regs, reg.size());
    case fmir::CReg::mm0:
      return get_reg_sized_vec(xmm0_regs, reg.size());
    case fmir::CReg::mm1:
      return get_reg_sized_vec(xmm1_regs, reg.size());
    case fmir::CReg::mm2:
      return get_reg_sized_vec(xmm2_regs, reg.size());
    case fmir::CReg::mm3:
      return get_reg_sized_vec(xmm3_regs, reg.size());
    case fmir::CReg::mm4:
      return get_reg_sized_vec(xmm4_regs, reg.size());
    case fmir::CReg::mm5:
      return get_reg_sized_vec(xmm5_regs, reg.size());
    case fmir::CReg::mm6:
      return get_reg_sized_vec(xmm6_regs, reg.size());
    case fmir::CReg::mm7:
      return get_reg_sized_vec(xmm7_regs, reg.size());
    case fmir::CReg::mm8:
      return get_reg_sized_vec(xmm8_regs, reg.size());
    case fmir::CReg::mm9:
      return get_reg_sized_vec(xmm9_regs, reg.size());
    case fmir::CReg::mm10:
      return get_reg_sized_vec(xmm10_regs, reg.size());
    case fmir::CReg::mm11:
      return get_reg_sized_vec(xmm11_regs, reg.size());
    case fmir::CReg::mm12:
      return get_reg_sized_vec(xmm12_regs, reg.size());
    case fmir::CReg::mm13:
      return get_reg_sized_vec(xmm13_regs, reg.size());
    case fmir::CReg::mm14:
      return get_reg_sized_vec(xmm14_regs, reg.size());
    case fmir::CReg::mm15:
      return get_reg_sized_vec(xmm15_regs, reg.size());
    case fmir::CReg::N_REGS:
    case fmir::CReg::Virtual:
      UNREACH();
  }
}

ZydisRegister reg_with_type(fmir::VReg reg, fmir::Type new_type) {
  reg.ty = new_type;
  return convert_reg(reg);
}

void emit_operand(const fmir::MArgument &arg, ZydisEncoderOperand &operand,
                  TLabelUsageMap &reloc_map, u8 *instr_ptr, u8 arg_id) {
  switch (arg.type) {
    case fmir::MArgument::ArgumentType::Imm:
      operand.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      switch (arg.ty) {
        case fmir::Type::INVALID:
        case fmir::Type::Int8:
        case fmir::Type::Int16:
        case fmir::Type::Int32:
        case fmir::Type::Int64:
          operand.imm.s = std::bit_cast<i64>(arg.imm);
          // fmt::println("{} => {} {}", arg, operand.imm.u, operand.imm.s);
          // operand.imm.s = (i32)arg.imm;
          break;
        case fmir::Type::Float32: {
          f32 v = std::bit_cast<f32>(
              static_cast<u32>(std::bit_cast<u64>(arg.immf)));
          int i;
          memcpy(&i, &v, sizeof i);
          operand.imm.s = i;
          break;
        }
        case fmir::Type::Float64: {
          int64_t i;
          memcpy(&i, &arg.immf, sizeof i);
          operand.imm.s = i;
          break;
        }
        default:
          fmt::println("{}", arg);
          TODO("invalid");
          break;
      }
      return;
    case fmir::MArgument::ArgumentType::VReg:
      operand.type = ZYDIS_OPERAND_TYPE_REGISTER;
      operand.reg.value = convert_reg(arg.reg);
      // TODO?
      // operand.reg.is4 = arg_id == 3 ? 1U : 0U;
      operand.reg.is4 = 0U;
      return;
    case fmir::MArgument::ArgumentType::Label:
      reloc_map.insert_label_ref(arg.label, instr_ptr, arg_id,
                                 RelocSection::Text);
      operand.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      operand.imm.s = 0;
      return;
    case fmir::MArgument::ArgumentType::MemLabel:
      // the displacement of a jump table is patched when the table is placed
      if (!reloc_map.jump_table_ids.contains(arg.label)) {
        reloc_map.insert_label_ref(arg.label, instr_ptr, arg_id,
                                   RelocSection::Text);
      }
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_RIP;
      operand.mem.displacement = 0;
      operand.mem.index = ZYDIS_REGISTER_NONE;
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemImmLabel:
      reloc_map.insert_label_ref(arg.label, instr_ptr, arg_id,
                                 RelocSection::Text);
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_RIP;
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = ZYDIS_REGISTER_NONE;
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemVRegVReg:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = 0;
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemVRegVRegScale:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = 0;
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1 << arg.scale;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemVReg:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = 0;
      operand.mem.index = ZYDIS_REGISTER_NONE;
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::StackSlot:
      TODO("these should be gone hmmmm");
    case fmir::MArgument::ArgumentType::MemImmVReg:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = ZYDIS_REGISTER_NONE;
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemImm:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_NONE;
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = ZYDIS_REGISTER_NONE;
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemImmVRegVReg:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemImmVRegVRegScale:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = convert_reg(arg.reg);
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1 << arg.scale;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemImmVRegScale:
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_NONE;
      operand.mem.displacement = static_cast<i64>(arg.imm);
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1 << arg.scale;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemLabelVreg:
      reloc_map.insert_label_ref(arg.label, instr_ptr, arg_id,
                                 RelocSection::Text);
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_RIP;
      operand.mem.displacement = 0;
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 0;
      operand.mem.size = get_size(arg.ty);
      return;
    case fmir::MArgument::ArgumentType::MemLabelVregScale:
      reloc_map.insert_label_ref(arg.label, instr_ptr, arg_id,
                                 RelocSection::Text);
      operand.type = ZYDIS_OPERAND_TYPE_MEMORY;
      operand.mem.base = ZYDIS_REGISTER_RIP;
      operand.mem.displacement = 0;
      operand.mem.index = convert_reg(arg.indx);
      operand.mem.scale = 1 << arg.scale;
      operand.mem.size = get_size(arg.ty);
      return;
  }
}

// VEX scalar converts and sqrt merge into the destination: dst, dst, src
static void three_operand_form(ZydisEncoderRequest &req) {
  req.operands[2] = req.operands[1];
  req.operands[1] = req.operands[0];
  req.operand_count = 3;
}

static size_t emit_dep_broken(ZydisEncoderRequest &req, u8 *const out_buff) {
  three_operand_form(req);
  const auto dst = req.operands[0];
  const auto src = req.operands[2];
  size_t off = 0;
  if (src.type != ZYDIS_OPERAND_TYPE_REGISTER ||
      src.reg.value != dst.reg.value) {
    const auto mnemonic = req.mnemonic;
    req.mnemonic = ZYDIS_MNEMONIC_VXORPS;
    req.operands[1] = dst;
    req.operands[2] = dst;
    off = emit(out_buff, off, &req);
    req.mnemonic = mnemonic;
    req.operands[2] = src;
  }
  return emit(out_buff, off, &req);
}

size_t emit_move(const fmir::MInstr &instr, ZydisEncoderRequest &req,
                 u8 *const out_buff) {
  bool input_is_fp_reg =
      instr.args[1].isReg() && instr.args[1].reg.is_vec_reg();
  bool target_is_fp_reg =
      instr.args[0].isReg() && instr.args[0].reg.is_vec_reg();
  bool target_isfloat64 = target_is_fp_reg && instr.args[0].reg.size() == 8;
  bool target_isfloat32 = target_is_fp_reg && instr.args[0].reg.size() == 4;
  bool target_is_vec =
      target_is_fp_reg && instr.args[0].ty > fmir::Type::Float64;
  bool input_isfloat64 = input_is_fp_reg && instr.args[1].reg.size() == 8;
  bool input_isfloat32 = input_is_fp_reg && instr.args[1].reg.size() == 4;
  bool input_is_vec = input_is_fp_reg && instr.args[1].ty > fmir::Type::Float64;
  req.mnemonic = ZYDIS_MNEMONIC_MOV;

  bool target_isscalarfp = target_isfloat64 || target_isfloat32;
  bool input_isscalarfp = input_isfloat64 || input_isfloat32;
  if ((input_is_vec && target_is_vec) ||
      (target_is_vec && instr.args[1].isMem() && !input_isscalarfp) ||
      (input_is_vec && instr.args[0].isMem() && !target_isscalarfp)) {
    // narrowing reg to reg move (ymm -> xmm): read the low half of the source
    if (instr.args[0].isReg() && instr.args[1].isReg() &&
        instr.args[0].reg.size() == 16 && instr.args[1].reg.size() == 32) {
      req.operands[1].reg.value =
          reg_with_type(instr.args[1].reg, fmir::Type::Int64x2);
    }
    auto arg_index = input_is_vec ? 1 : 0;
    switch (instr.args[arg_index].ty) {
        // TODO: aligned??
      case fmir::Type::Float32x2:
        req.mnemonic = target_is_fp_reg && input_is_fp_reg
                           ? ZYDIS_MNEMONIC_VMOVUPS
                           : ZYDIS_MNEMONIC_VMOVQ;
        break;
      case fmir::Type::Int8x8:
      case fmir::Type::Int16x4:
      case fmir::Type::Int32x2:
        req.mnemonic = target_is_fp_reg && input_is_fp_reg
                           ? ZYDIS_MNEMONIC_VMOVUPS
                           : ZYDIS_MNEMONIC_VMOVQ;
        break;
      case fmir::Type::Int8x4:
        req.mnemonic = target_is_fp_reg && input_is_fp_reg
                           ? ZYDIS_MNEMONIC_VMOVUPS
                           : ZYDIS_MNEMONIC_VMOVD;
        break;
      case fmir::Type::Int8x16:
      case fmir::Type::Int16x8:
      case fmir::Type::Int8x32:
      case fmir::Type::Int16x16:
      case fmir::Type::Float32x4:
      case fmir::Type::Int32x4:
      case fmir::Type::Float32x8:
      case fmir::Type::Int32x8:
      case fmir::Type::Float32x16:
      case fmir::Type::Int32x16:
        req.mnemonic = ZYDIS_MNEMONIC_VMOVUPS;
        break;
      case fmir::Type::Int64x2:
      case fmir::Type::Float64x2:
      case fmir::Type::Int64x4:
      case fmir::Type::Float64x4:
      case fmir::Type::Int64x8:
      case fmir::Type::Float64x8:
        req.mnemonic = ZYDIS_MNEMONIC_VMOVUPD;
        break;
      default:
        TODO("UNREACH?");
    }
  } else if ((instr.args[1].isMem() && target_isfloat64) ||
             (instr.args[0].isMem() && input_isfloat64)) {
    req.mnemonic = ZYDIS_MNEMONIC_VMOVSD;
  } else if ((instr.args[1].isMem() && target_isfloat32) ||
             (instr.args[0].isMem() && input_isfloat32)) {
    req.mnemonic = ZYDIS_MNEMONIC_VMOVSS;
  } else if ((!input_is_fp_reg && target_is_fp_reg &&
              instr.args[0].reg.size() == 4) ||
             (!target_is_fp_reg && input_is_fp_reg &&
              instr.args[0].reg.size() == 4)) {
    req.mnemonic = ZYDIS_MNEMONIC_VMOVD;
  } else if ((!input_is_fp_reg && target_is_fp_reg &&
              instr.args[0].reg.size() == 8) ||
             (!target_is_fp_reg && input_is_fp_reg &&
              instr.args[0].reg.size() == 8)) {
    if (instr.args[1].isReg() && instr.args[1].reg.size() < 8) {
      req.operands[1].reg.value =
          reg_with_type(instr.args[1].reg, fmir::Type::Int64);
    }
    req.mnemonic = ZYDIS_MNEMONIC_VMOVQ;
  } else if (target_isfloat32) {
    req.mnemonic = ZYDIS_MNEMONIC_VMOVAPS;
  } else if (target_isfloat64) {
    req.mnemonic = ZYDIS_MNEMONIC_VMOVAPD;
  } else if (instr.args[0].isReg() && instr.args[1].isReg() &&
             instr.args[0].reg.size() == 8 && instr.args[1].reg.size() == 4) {
    req.operands[1].reg.value =
        reg_with_type(instr.args[1].reg, fmir::Type::Int64);
  } else if (instr.args[0].isReg() && instr.args[1].isReg() &&
             instr.args[0].reg.size() == 2 && instr.args[1].reg.size() > 2) {
    req.operands[1].reg.value =
        reg_with_type(instr.args[1].reg, fmir::Type::Int16);
  } else if (instr.args[0].isReg() && instr.args[1].isReg() &&
             instr.args[0].reg.size() == 1 && instr.args[1].reg.size() > 1) {
    req.operands[1].reg.value =
        reg_with_type(instr.args[1].reg, fmir::Type::Int8);
  }
  return emit(out_buff, 0, &req);
}

size_t emit_div(const fmir::MInstr &instr, ZydisEncoderRequest &req,
                u8 *const out_buff) {
  size_t length = 9999;
  req.mnemonic = ZYDIS_MNEMONIC_IDIV;
  req.operand_count = 1;

  bool collision_in_reg = req.operands[3].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                          (req.operands[3].reg.value == ZYDIS_REGISTER_DL ||
                           req.operands[3].reg.value == ZYDIS_REGISTER_DH ||
                           req.operands[3].reg.value == ZYDIS_REGISTER_DX ||
                           req.operands[3].reg.value == ZYDIS_REGISTER_EDX ||
                           req.operands[3].reg.value == ZYDIS_REGISTER_RDX);

  size_t out_len = 0;
  // since edx needs to be free for expanding the eax value we will push it
  // onto the stack and use a mem operand
  if (collision_in_reg) {
    size_t len2 = 9999;
    req.mnemonic = ZYDIS_MNEMONIC_MOV;
    req.operand_count = 2;
    req.operands[0].type = ZYDIS_OPERAND_TYPE_MEMORY;
    req.operands[0].mem.base = ZYDIS_REGISTER_RSP;
    req.operands[0].mem.displacement = -8;
    req.operands[0].mem.index = ZYDIS_REGISTER_NONE;
    req.operands[0].mem.scale = 0;
    req.operands[0].mem.size = get_size(instr.args[3].ty);
    req.operands[1] = req.operands[3];
    ZY_ASS(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &len2));
    out_len += len2;
  }
  bool is_udiv = instr.is(fmir::GArithSubtype::udiv);
  if (is_udiv) {
    size_t len2 = 9999;
    req.mnemonic = ZYDIS_MNEMONIC_XOR;
    req.operand_count = 2;
    req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
    req.operands[0].reg.value = ZYDIS_REGISTER_RDX;
    req.operands[1].type = ZYDIS_OPERAND_TYPE_REGISTER;
    req.operands[1].reg.value = ZYDIS_REGISTER_RDX;
    ZY_ASS(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &len2));
    out_len += len2;
  } else if (req.operands[2].reg.value == ZYDIS_REGISTER_RAX) {
    // need to sign extend rax into rdx
    size_t len2 = 9999;
    req.mnemonic = ZYDIS_MNEMONIC_CQO;
    req.operand_count = 0;
    ZY_ASS(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &len2));
    out_len += len2;
  } else if (req.operands[2].reg.value == ZYDIS_REGISTER_EAX) {
    // need to sign extend eax into edx
    size_t len2 = 9999;
    req.mnemonic = ZYDIS_MNEMONIC_CDQ;
    req.operand_count = 0;
    ZY_ASS(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &len2));
    out_len += len2;
  } else if (req.operands[2].reg.value == ZYDIS_REGISTER_AX) {
    // need to sign extend ax into dx
    size_t len2 = 9999;
    req.mnemonic = ZYDIS_MNEMONIC_CWD;
    req.operand_count = 0;
    ZY_ASS(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &len2));
    out_len += len2;
  } else {
    TODO("");
  }

  if (collision_in_reg) {
    req.mnemonic = is_udiv ? ZYDIS_MNEMONIC_DIV : ZYDIS_MNEMONIC_IDIV;
    req.operand_count = 1;
    req.operands[0].type = ZYDIS_OPERAND_TYPE_MEMORY;
    req.operands[0].mem.base = ZYDIS_REGISTER_RSP;
    req.operands[0].mem.displacement = -8;
    req.operands[0].mem.index = ZYDIS_REGISTER_NONE;
    req.operands[0].mem.scale = 0;
    req.operands[0].mem.size = get_size(instr.args[3].ty);
    ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &length),
               req);
  } else {
    req.mnemonic = is_udiv ? ZYDIS_MNEMONIC_DIV : ZYDIS_MNEMONIC_IDIV;
    req.operand_count = 1;
    req.operands[0] = req.operands[3];
    ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff + out_len, &length),
               req);
  }
  return length + out_len;
}

size_t emit_gbase(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                  u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                  ProEpilogueType proepiloguetype) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  // size_t length = 9999;
  switch (static_cast<fmir::GBaseSubtype>(instr.sop)) {
    case fmir::GBaseSubtype::unreach: {
      return 0;
    }
    case fmir::GBaseSubtype::push: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 1);
      if (instr.args[0].isReg() && instr.args[0].reg.is_vec_reg()) {
        u64 off = 0;
        auto real_arg = req.operands[0];
        auto size = get_size(instr.args[0].ty);
        ASSERT(size == 4 || size == 8 || size == 16 || size == 32);
        req.mnemonic = ZYDIS_MNEMONIC_SUB;
        req.operand_count = 2;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
        req.operands[0].reg.value = ZYDIS_REGISTER_RSP;
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = std::max(size, 8U);
        off = emit(out_buff, off, &req);

        if (size == 32 || size == 16) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVUPD;
        } else if (size == 8) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVSD;
        } else if (size == 4) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVSS;
        } else {
          TODO("okak");
        }
        req.operands[0].type = ZYDIS_OPERAND_TYPE_MEMORY;
        req.operands[0].mem.base = ZYDIS_REGISTER_RSP;
        req.operands[0].mem.size = size;
        req.operands[1] = real_arg;
        return emit(out_buff, off, &req);
      } else if (instr.args[0].isReg() &&
                 instr.args[0].reg.ty == fmir::Type::Int8) {
        u64 off = 0;
        auto real_arg = req.operands[0];
        req.mnemonic = ZYDIS_MNEMONIC_SUB;
        req.operand_count = 2;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
        req.operands[0].reg.value = ZYDIS_REGISTER_RSP;
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = 8;
        off = emit(out_buff, off, &req);

        req.mnemonic = ZYDIS_MNEMONIC_MOV;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_MEMORY;
        req.operands[0].mem.base = ZYDIS_REGISTER_RSP;
        req.operands[0].mem.size = 1;
        req.operands[1] = real_arg;
        return emit(out_buff, off, &req);
      }
      req.operand_count = 1;
      req.mnemonic = ZYDIS_MNEMONIC_PUSH;
      // cant emit 32bit push
      if (instr.args[0].isReg() && instr.args[0].ty == fmir::Type::Int32) {
        ASSERT_M(false, "Cant emit 32bit push")
        // auto copied_arg = instr.args[0];
        // copied_arg.ty = fmir::Type::Int64;
        // copied_arg.reg = copied_arg.reg.retype(fmir::Type::Int64);
        // emit_operand(copied_arg, req.operands[0], reloc_map, out_buff, 0);
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GBaseSubtype::mov:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      return emit_move(instr, req, out_buff);
    case fmir::GBaseSubtype::call:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_CALL;
      return emit(out_buff, 0, &req);
    case fmir::GBaseSubtype::ret: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      u64 off = 0;
      // TODO: kinda sus
      ZydisEncoderRequest req;
      memset(&req, 0, sizeof(req));
      if (proepiloguetype == ProEpilogueType::Full) {
        req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
        req.operands[1].type = ZYDIS_OPERAND_TYPE_REGISTER;

        req.mnemonic = ZYDIS_MNEMONIC_MOV;
        req.operand_count = 2;
        req.operands[0].reg.value = ZYDIS_REGISTER_RSP;
        req.operands[1].reg.value = ZYDIS_REGISTER_RBP;
        off = emit(out_buff, off, &req);

        req.mnemonic = ZYDIS_MNEMONIC_POP;
        req.operand_count = 1;
        req.operands[0].reg.value = ZYDIS_REGISTER_RBP;
        off = emit(out_buff, off, &req);
      } else if (proepiloguetype == ProEpilogueType::Align) {
        req.mnemonic = ZYDIS_MNEMONIC_POP;
        req.operand_count = 1;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
        req.operands[0].reg.value = ZYDIS_REGISTER_RBP;
        off = emit(out_buff, off, &req);
      }
      req.mnemonic = ZYDIS_MNEMONIC_RET;
      req.operand_count = 0;
      return emit(out_buff, off, &req);
    }
    case fmir::GBaseSubtype::pop:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 1);
      if (instr.args[0].isReg() && instr.args[0].reg.is_vec_reg()) {
        u64 off = 0;
        auto real_arg = req.operands[0];
        auto size = get_size(instr.args[0].ty);
        ASSERT(size == 4 || size == 8 || size == 16 || size == 32)

        if (size == 32 || size == 16) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVUPD;
        } else if (size == 8) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVSD;
        } else if (size == 4) {
          req.mnemonic = ZYDIS_MNEMONIC_VMOVSS;
        } else {
          TODO("oka");
        }
        req.operand_count = 2;
        req.operands[0] = real_arg;
        req.operands[1].type = ZYDIS_OPERAND_TYPE_MEMORY;
        req.operands[1].mem.base = ZYDIS_REGISTER_RSP;
        req.operands[1].mem.size = size;
        off = emit(out_buff, off, &req);

        req.mnemonic = ZYDIS_MNEMONIC_ADD;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
        req.operands[0].reg.value = ZYDIS_REGISTER_RSP;
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = std::max(size, 8U);
        return emit(out_buff, off, &req);
      }
      req.mnemonic = ZYDIS_MNEMONIC_POP;
      // cant emit 32bit pop
      if (instr.args[0].isReg() && instr.args[0].ty == fmir::Type::Int32) {
        ASSERT_M(false, "Cant emit 32bit pop")
        // auto copied_arg = instr.args[0];
        // copied_arg.ty = fmir::Type::Int64;
        // copied_arg.reg = copied_arg.reg.retype(fmir::Type::Int64);
        // emit_operand(copied_arg, req.operands[0], reloc_map, out_buff, 0);
      }
      return emit(out_buff, 0, &req);
    case fmir::GBaseSubtype::arg_setup:
    case fmir::GBaseSubtype::ret_setup:
    case fmir::GBaseSubtype::invoke:
    case fmir::GBaseSubtype::asm_in:
    case fmir::GBaseSubtype::inline_asm:
    case fmir::GBaseSubtype::asm_out:
    case fmir::GBaseSubtype::stack_arg_load:
    case fmir::GBaseSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}

size_t emit_gjmp(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                 u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                 ProEpilogueType proepiloguetype) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  size_t length = 9999;
  switch (static_cast<fmir::GJumpSubtype>(instr.sop)) {
    case fmir::GJumpSubtype::icmp_slt:
    case fmir::GJumpSubtype::icmp_eq:
    case fmir::GJumpSubtype::icmp_ult:
    case fmir::GJumpSubtype::icmp_ne:
    case fmir::GJumpSubtype::icmp_sgt:
    case fmir::GJumpSubtype::icmp_ugt:
    case fmir::GJumpSubtype::icmp_uge:
    case fmir::GJumpSubtype::icmp_ule:
    case fmir::GJumpSubtype::icmp_sge:
    case fmir::GJumpSubtype::icmp_sle: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff,
                     i == 0 ? 0 : i - 1);
      }
      auto targ = req.operands[0];
      auto a = req.operands[1];
      auto b = req.operands[2];
      // we need to clear the full reg if we want to be safe
      const auto full =
          ZydisRegisterGetLargestEnclosing(req.machine_mode, targ.reg.value);
      // a compare that does not read the register may have the clearing xor in
      // front (shorter than a mov, breaks the dependency), else a mov goes
      // behind it, it keeps the flags. A relocation of the compare expects it
      // at the start of the buffer, so those keep the mov.
      auto blocks_xor = [&](const ZydisEncoderOperand &op) {
        auto same = [&](ZydisRegister r) {
          return r != ZYDIS_REGISTER_NONE &&
                 ZydisRegisterGetLargestEnclosing(req.machine_mode, r) == full;
        };
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
          return same(op.reg.value);
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
          return same(op.mem.base) || same(op.mem.index) ||
                 op.mem.base == ZYDIS_REGISTER_RIP ||
                 op.mem.base == ZYDIS_REGISTER_NONE;
        }
        return false;
      };
      const bool xor_first = !blocks_xor(a) && !blocks_xor(b);
      u64 off = 0;
      if (xor_first) {
        req.mnemonic = ZYDIS_MNEMONIC_XOR;
        req.operands[0] = targ;
        req.operands[0].reg.value = full;
        req.operands[1] = req.operands[0];
        req.operand_count = 2;
        off = emit(out_buff, off, &req);
      }
      req.mnemonic = ZYDIS_MNEMONIC_CMP;
      req.operands[0] = a;
      req.operands[1] = b;
      req.operand_count = 2;
      off = emit(out_buff, off, &req);
      length = off;

      if (!xor_first) {
        req.mnemonic = ZYDIS_MNEMONIC_MOV;
        req.operands[0] = targ;
        req.operands[0].reg.value = full;
        req.operands[1] = {};
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = 0;
        req.operand_count = 2;
        length = emit(out_buff, length, &req);
      }
      req.mnemonic = ZYDIS_MNEMONIC_INVALID;

      switch (static_cast<fmir::GJumpSubtype>(instr.sop)) {
        case fmir::GJumpSubtype::icmp_slt:
          req.mnemonic = ZYDIS_MNEMONIC_SETL;
          break;
        case fmir::GJumpSubtype::icmp_ult:
          req.mnemonic = ZYDIS_MNEMONIC_SETB;
          break;
        case fmir::GJumpSubtype::icmp_ne:
          req.mnemonic = ZYDIS_MNEMONIC_SETNZ;
          break;
        case fmir::GJumpSubtype::icmp_uge:
          req.mnemonic = ZYDIS_MNEMONIC_SETNB;
          break;
        case fmir::GJumpSubtype::icmp_ule:
          req.mnemonic = ZYDIS_MNEMONIC_SETBE;
          break;
        case fmir::GJumpSubtype::icmp_sgt:
          req.mnemonic = ZYDIS_MNEMONIC_SETNLE;
          break;
        case fmir::GJumpSubtype::icmp_sge:
          req.mnemonic = ZYDIS_MNEMONIC_SETNL;
          break;
        case fmir::GJumpSubtype::icmp_sle:
          req.mnemonic = ZYDIS_MNEMONIC_SETLE;
          break;
        case fmir::GJumpSubtype::icmp_ugt:
          req.mnemonic = ZYDIS_MNEMONIC_SETNBE;
          break;
        case fmir::GJumpSubtype::icmp_eq:
          req.mnemonic = ZYDIS_MNEMONIC_SETZ;
          break;
        default:
          UNREACH();
      }
      req.operands[0] = targ;
      req.operand_count = 1;
      return emit(out_buff, length, &req);
    }
    case fmir::GJumpSubtype::cjmp_and: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_TEST;
      req.operand_count = 2;
      u64 off = 0;
      off = emit(out_buff, off, &req);
      ASSERT(instr.has_bb_ref);
      req.mnemonic = ZYDIS_MNEMONIC_JNZ;
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off, 0,
                              RelocSection::Text);
      return emit(out_buff, off, &req);
    }
    case fmir::GJumpSubtype::cjmp_or: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_OR;
      req.operand_count = 2;
      u64 off = 0;
      off = emit(out_buff, off, &req);
      ASSERT(instr.has_bb_ref);
      req.mnemonic = ZYDIS_MNEMONIC_JNZ;
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off, 0,
                              RelocSection::Text);
      return emit(out_buff, off, &req);
    }
    case fmir::GJumpSubtype::cjmp_int_slt:
    case fmir::GJumpSubtype::cjmp_int_sge:
    case fmir::GJumpSubtype::cjmp_int_sle:
    case fmir::GJumpSubtype::cjmp_int_sgt:
    case fmir::GJumpSubtype::cjmp_int_ult:
    case fmir::GJumpSubtype::cjmp_int_ule:
    case fmir::GJumpSubtype::cjmp_int_ugt:
    case fmir::GJumpSubtype::cjmp_int_uge:
    case fmir::GJumpSubtype::cjmp_int_ne:
    case fmir::GJumpSubtype::cjmp_int_eq: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if ((instr.is(fmir::GJumpSubtype::cjmp_int_eq) ||
           instr.is(fmir::GJumpSubtype::cjmp_int_ne)) &&
          (req.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
           req.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
           req.operands[1].imm.s == 0)) {
        // Assembly/Compiler Coding Rule 18. (M impact, ML generality)
        // Software
        // can enable macro fusion when it can be logically determined that a
        // variable is non-negative at the time of comparison; use TEST
        // appropriately to enable macrofusion when comparing a variable with 0.
        req.mnemonic = ZYDIS_MNEMONIC_TEST;
        req.operands[1] = req.operands[0];
        ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      } else {
        req.mnemonic = ZYDIS_MNEMONIC_CMP;
        ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      }
      size_t len2 = 999;
      switch (static_cast<fmir::GJumpSubtype>(instr.sop)) {
        case fmir::GJumpSubtype::cjmp_int_slt:
          req.mnemonic = ZYDIS_MNEMONIC_JL;
          break;
        case fmir::GJumpSubtype::cjmp_int_ule:
          req.mnemonic = ZYDIS_MNEMONIC_JBE;
          break;
        case fmir::GJumpSubtype::cjmp_int_sge:
          req.mnemonic = ZYDIS_MNEMONIC_JNL;
          break;
        case fmir::GJumpSubtype::cjmp_int_sle:
          req.mnemonic = ZYDIS_MNEMONIC_JLE;
          break;
        case fmir::GJumpSubtype::cjmp_int_sgt:
          req.mnemonic = ZYDIS_MNEMONIC_JNLE;
          break;
        case fmir::GJumpSubtype::cjmp_int_ult:
          req.mnemonic = ZYDIS_MNEMONIC_JB;
          break;
        case fmir::GJumpSubtype::cjmp_int_ugt:
          req.mnemonic = ZYDIS_MNEMONIC_JNBE;
          break;
        case fmir::GJumpSubtype::cjmp_int_uge:
          req.mnemonic = ZYDIS_MNEMONIC_JNB;
          break;
        case fmir::GJumpSubtype::cjmp_int_ne:
          req.mnemonic = ZYDIS_MNEMONIC_JNZ;
          break;
        case fmir::GJumpSubtype::cjmp_int_eq:
          req.mnemonic = ZYDIS_MNEMONIC_JZ;
          break;
        default:
          UNREACH();
      }
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      ASSERT(instr.has_bb_ref);
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff + length, 0,
                              RelocSection::Text);
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff + length, &len2),
                 req);
      return length + len2;
    }
    case fmir::GJumpSubtype::cjmp: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_TEST;
      req.operands[1] = req.operands[0];
      req.operand_count = 2;
      u64 off = 0;
      off = emit(out_buff, off, &req);

      ASSERT(instr.has_bb_ref);
      req.mnemonic = ZYDIS_MNEMONIC_JNZ;
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off, 0,
                              RelocSection::Text);
      return emit(out_buff, off, &req);
    }
    case fmir::GJumpSubtype::jmp_indirect:
      emit_operand(instr.args[0], req.operands[0], reloc_map, out_buff, 0);
      req.mnemonic = ZYDIS_MNEMONIC_JMP;
      req.operand_count = 1;
      return emit(out_buff, 0, &req);
    case fmir::GJumpSubtype::jmp:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_JMP;
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      ASSERT(instr.has_bb_ref);
      if (instr.bb_ref == curr_bb_id + 1) {
        return 0;
      }
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff, 0, RelocSection::Text);
      return emit(out_buff, 0, &req);
    case fmir::GJumpSubtype::fcmp_isNaN:
    case fmir::GJumpSubtype::fcmp_ogt:
    case fmir::GJumpSubtype::fcmp_oeq:
    case fmir::GJumpSubtype::fcmp_oge:
    case fmir::GJumpSubtype::fcmp_olt:
    case fmir::GJumpSubtype::fcmp_ole:
    case fmir::GJumpSubtype::fcmp_one:
    case fmir::GJumpSubtype::fcmp_ord:
    case fmir::GJumpSubtype::fcmp_uno:
    case fmir::GJumpSubtype::fcmp_ueq:
    case fmir::GJumpSubtype::fcmp_ugt:
    case fmir::GJumpSubtype::fcmp_uge:
    case fmir::GJumpSubtype::fcmp_ult:
    case fmir::GJumpSubtype::fcmp_ule:
    case fmir::GJumpSubtype::fcmp_une: {
      bool ordered = true;
      ZydisMnemonic mem = ZYDIS_MNEMONIC_INVALID;

      switch (static_cast<fmir::GJumpSubtype>(instr.sop)) {
        case fmir::GJumpSubtype::fcmp_isNaN:
          ordered = false;
          mem = ZYDIS_MNEMONIC_SETP;
          break;
        case fmir::GJumpSubtype::fcmp_ueq:
          ordered = false;
        case fmir::GJumpSubtype::fcmp_oeq:
          mem = ZYDIS_MNEMONIC_SETZ;
          break;
        case fmir::GJumpSubtype::fcmp_ogt:
          mem = ZYDIS_MNEMONIC_SETNBE;
          break;
        case fmir::GJumpSubtype::fcmp_oge:
          mem = ZYDIS_MNEMONIC_SETNB;
          break;
        case fmir::GJumpSubtype::fcmp_ult:
          ordered = false;
          mem = ZYDIS_MNEMONIC_SETB;
          break;
        case fmir::GJumpSubtype::fcmp_ule:
          ordered = false;
          mem = ZYDIS_MNEMONIC_SETBE;
          break;
        // zf is set for unordered too, parity is fixed up below
        case fmir::GJumpSubtype::fcmp_une:
          ordered = false;
          mem = ZYDIS_MNEMONIC_SETNZ;
          break;
        case fmir::GJumpSubtype::fcmp_one:
          mem = ZYDIS_MNEMONIC_SETNZ;
          break;
        // olt / ole / ugt / uge are swapped by the matcher
        case fmir::GJumpSubtype::fcmp_olt:
        case fmir::GJumpSubtype::fcmp_ole:
        case fmir::GJumpSubtype::fcmp_ugt:
        case fmir::GJumpSubtype::fcmp_uge:
          TODO("mirrored by the matcher");
        case fmir::GJumpSubtype::fcmp_ord:
          mem = ZYDIS_MNEMONIC_SETNP;
          break;
        case fmir::GJumpSubtype::fcmp_uno:
          ordered = false;
          mem = ZYDIS_MNEMONIC_SETP;
          break;
        default:
          UNREACH();
      }

      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      if (ordered) {
        req.mnemonic = is_f32 ? ZYDIS_MNEMONIC_VCOMISS : ZYDIS_MNEMONIC_VCOMISD;
      } else {
        req.mnemonic =
            is_f32 ? ZYDIS_MNEMONIC_VUCOMISS : ZYDIS_MNEMONIC_VUCOMISD;
      }
      emit_operand(instr.args[1], req.operands[0], reloc_map, out_buff, 0);
      emit_operand(instr.args[2], req.operands[1], reloc_map, out_buff, 1);
      req.operand_count = 2;
      u64 off = 0;
      off = emit(out_buff, off, &req);
      req.mnemonic = mem;
      emit_operand(instr.args[0], req.operands[0], reloc_map, out_buff, 0);
      req.operand_count = 1;
      off = emit(out_buff, off, &req);
      const bool is_oeq = instr.is(fmir::GJumpSubtype::fcmp_oeq);
      if (is_oeq || instr.is(fmir::GJumpSubtype::fcmp_une)) {
        // oeq: result of setz is wrong when parity is set (clear it),
        // une: result of setnz is wrong when parity is set (set it)
        // short jnp over the mov, the flags are untouched by setcc
        ZydisEncoderRequest mov{};
        mov.machine_mode = req.machine_mode;
        mov.mnemonic = ZYDIS_MNEMONIC_MOV;
        mov.operand_count = 2;
        emit_operand(instr.args[0], mov.operands[0], reloc_map, out_buff, 0);
        mov.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        mov.operands[1].imm.s = is_oeq ? 0 : 1;
        const u64 mov_end = emit(out_buff, off + 2, &mov);
        ZydisEncoderRequest jnp{};
        jnp.machine_mode = req.machine_mode;
        jnp.mnemonic = ZYDIS_MNEMONIC_JNP;
        jnp.branch_type = ZYDIS_BRANCH_TYPE_SHORT;
        jnp.operand_count = 1;
        jnp.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        jnp.operands[0].imm.s = static_cast<i64>(mov_end - (off + 2));
        const u64 jnp_end = emit(out_buff, off, &jnp);
        ASSERT(jnp_end == off + 2);
        off = mov_end;
      }
      return off;
    }
    case fmir::GJumpSubtype::cjmp_flt_oeq:
    case fmir::GJumpSubtype::cjmp_flt_ogt:
    case fmir::GJumpSubtype::cjmp_flt_oge:
    case fmir::GJumpSubtype::cjmp_flt_olt:
    case fmir::GJumpSubtype::cjmp_flt_ole:
    case fmir::GJumpSubtype::cjmp_flt_one:
    case fmir::GJumpSubtype::cjmp_flt_ord:
    case fmir::GJumpSubtype::cjmp_flt_uno:
    case fmir::GJumpSubtype::cjmp_flt_ueq:
    case fmir::GJumpSubtype::cjmp_flt_ugt:
    case fmir::GJumpSubtype::cjmp_flt_uge:
    case fmir::GJumpSubtype::cjmp_flt_ult:
    case fmir::GJumpSubtype::cjmp_flt_ule:
    case fmir::GJumpSubtype::cjmp_flt_une: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      bool ordered = true;
      ZydisMnemonic mem = ZYDIS_MNEMONIC_INVALID;

      switch (static_cast<fmir::GJumpSubtype>(instr.sop)) {
        case fmir::GJumpSubtype::cjmp_flt_ueq:
          ordered = false;
        case fmir::GJumpSubtype::cjmp_flt_oeq:
          mem = ZYDIS_MNEMONIC_JZ;
          break;
        case fmir::GJumpSubtype::cjmp_flt_ogt:
          mem = ZYDIS_MNEMONIC_JNBE;
          break;
        case fmir::GJumpSubtype::cjmp_flt_oge:
          mem = ZYDIS_MNEMONIC_JNB;
          break;
        case fmir::GJumpSubtype::cjmp_flt_ult:
          ordered = false;
          mem = ZYDIS_MNEMONIC_JB;
          break;
        case fmir::GJumpSubtype::cjmp_flt_ule:
          ordered = false;
          mem = ZYDIS_MNEMONIC_JBE;
          break;
        case fmir::GJumpSubtype::cjmp_flt_une:
          ordered = false;
        case fmir::GJumpSubtype::cjmp_flt_one:
          mem = ZYDIS_MNEMONIC_JNZ;
          break;
        // olt / ole / ugt / uge are swapped by the matcher
        case fmir::GJumpSubtype::cjmp_flt_olt:
        case fmir::GJumpSubtype::cjmp_flt_ole:
        case fmir::GJumpSubtype::cjmp_flt_ugt:
        case fmir::GJumpSubtype::cjmp_flt_uge:
          TODO("mirrored by the matcher");
        case fmir::GJumpSubtype::cjmp_flt_ord:
          mem = ZYDIS_MNEMONIC_JNP;
          break;
        case fmir::GJumpSubtype::cjmp_flt_uno:
          mem = ZYDIS_MNEMONIC_JP;
          break;
        default:
          UNREACH();
      }

      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      if (ordered) {
        req.mnemonic = is_f32 ? ZYDIS_MNEMONIC_VCOMISS : ZYDIS_MNEMONIC_VCOMISD;
      } else {
        req.mnemonic =
            is_f32 ? ZYDIS_MNEMONIC_VUCOMISS : ZYDIS_MNEMONIC_VUCOMISD;
      }
      req.operand_count = 2;
      u64 off = 0;
      off = emit(out_buff, off, &req);
      req.mnemonic = mem;
      req.branch_type = ZYDIS_BRANCH_TYPE_NEAR;
      req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
      req.operands[0].imm.s = 0;
      req.operand_count = 1;
      ASSERT(instr.has_bb_ref);
      const auto sub = static_cast<fmir::GJumpSubtype>(instr.sop);
      if (sub == fmir::GJumpSubtype::cjmp_flt_une) {
        // unordered sets parity, zf alone misses it
        ZydisEncoderRequest jp = req;
        jp.mnemonic = ZYDIS_MNEMONIC_JP;
        reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off, 0,
                                RelocSection::Text);
        off = emit(out_buff, off, &jp);
      } else if (sub == fmir::GJumpSubtype::cjmp_flt_oeq) {
        // unordered sets zf too, skip the jz when parity is set
        const u64 jz_end = emit(out_buff, off + 2, &req);
        ZydisEncoderRequest jp{};
        jp.machine_mode = req.machine_mode;
        jp.mnemonic = ZYDIS_MNEMONIC_JP;
        jp.branch_type = ZYDIS_BRANCH_TYPE_SHORT;
        jp.operand_count = 1;
        jp.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        jp.operands[0].imm.s = static_cast<i64>(jz_end - (off + 2));
        ASSERT(emit(out_buff, off, &jp) == off + 2);
        reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off + 2, 0,
                                RelocSection::Text);
        return jz_end;
      }
      reloc_map.insert_bb_ref(instr.bb_ref, out_buff + off, 0,
                              RelocSection::Text);
      return emit(out_buff, off, &req);
    }
    case fmir::GJumpSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}

// vpmovzx / vpmovsx from the low lanes of the source to the lanes of the
// destination, both have the same number of lanes
static ZydisMnemonic vector_extend_mnemonic(fmir::Type src, fmir::Type dst,
                                            bool sign) {
  const auto sb = fmir::vec_lane_bits(src);
  const auto db = fmir::vec_lane_bits(dst);
  if (sb == 0 || db <= sb) {
    return ZYDIS_MNEMONIC_INVALID;
  }
  if (sb == 8 && db == 16) {
    return sign ? ZYDIS_MNEMONIC_VPMOVSXBW : ZYDIS_MNEMONIC_VPMOVZXBW;
  }
  if (sb == 8 && db == 32) {
    return sign ? ZYDIS_MNEMONIC_VPMOVSXBD : ZYDIS_MNEMONIC_VPMOVZXBD;
  }
  if (sb == 8 && db == 64) {
    return sign ? ZYDIS_MNEMONIC_VPMOVSXBQ : ZYDIS_MNEMONIC_VPMOVZXBQ;
  }
  if (sb == 16 && db == 32) {
    return sign ? ZYDIS_MNEMONIC_VPMOVSXWD : ZYDIS_MNEMONIC_VPMOVZXWD;
  }
  if (sb == 16 && db == 64) {
    return sign ? ZYDIS_MNEMONIC_VPMOVSXWQ : ZYDIS_MNEMONIC_VPMOVZXWQ;
  }
  return sign ? ZYDIS_MNEMONIC_VPMOVSXDQ : ZYDIS_MNEMONIC_VPMOVZXDQ;
}

size_t emit_gconv(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                  u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                  ProEpilogueType proepiloguetype, const conf::CompConf &conf) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  size_t length = 9999;
  switch (static_cast<fmir::GConvSubtype>(instr.sop)) {
    case fmir::GConvSubtype::mov_zx:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (instr.args[0].ty == instr.args[1].ty) {
        req.mnemonic = ZYDIS_MNEMONIC_MOV;
      } else if (fmir::vec_lane_bits(instr.args[0].ty) != 0) {
        req.mnemonic =
            vector_extend_mnemonic(instr.args[1].ty, instr.args[0].ty, false);
        ASSERT(req.mnemonic != ZYDIS_MNEMONIC_INVALID);
      } else if (instr.args[0].isReg() &&
                 instr.args[0].ty == fmir::Type::Int64 &&
                 instr.args[1].ty == fmir::Type::Int32) {
        req.mnemonic = ZYDIS_MNEMONIC_MOV;
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int32);
        // auto increased_reg = instr.args[1].reg;
        // increased_reg.size() = 8;
        // req.operands[1].reg.value = convert_reg(increased_reg);
      } else {
        req.mnemonic = ZYDIS_MNEMONIC_MOVZX;
      }
      return emit(out_buff, 0, &req);
    case fmir::GConvSubtype::itrunc: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_MOV;
      if (instr.args[1].isReg() && instr.args[0].ty == fmir::Type::Int64) {
        req.operands[1].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int64);
        return emit(out_buff, 0, &req);
      }
      if (instr.args[1].isReg() && instr.args[0].ty == fmir::Type::Int32) {
        req.operands[1].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int32);
        return emit(out_buff, 0, &req);
      }
      if (instr.args[1].isReg() && instr.args[0].ty == fmir::Type::Int16) {
        req.operands[1].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int16);
        if (instr.args[0].isReg()) {
          req.mnemonic = ZYDIS_MNEMONIC_MOVZX;
          req.operands[0].reg.value =
              reg_with_type(instr.args[0].reg, fmir::Type::Int32);
          return emit(out_buff, 0, &req);
        }
        size_t off = 0;
        off = emit(out_buff, off, &req);
        // a memory destination has no higher bits to mask
        if (instr.args[0].isMem()) {
          return off;
        }
        // mask out the higher bits since it doesnt do this for 16 and 8 bit
        req.mnemonic = ZYDIS_MNEMONIC_AND;
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int32);
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = 0xFFFF;
        return emit(out_buff, off, &req);
      }
      if (instr.args[1].isReg() && instr.args[0].ty == fmir::Type::Int8) {
        // TODO: could move this into the matcher that would allow for
        // optimizations if known bits are there
        req.operands[1].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int8);
        if (instr.args[0].isReg()) {
          req.mnemonic = ZYDIS_MNEMONIC_MOVZX;
          req.operands[0].reg.value =
              reg_with_type(instr.args[0].reg, fmir::Type::Int32);
          return emit(out_buff, 0, &req);
        }
        size_t off = 0;
        off = emit(out_buff, off, &req);
        // a memory destination has no higher bits to mask
        if (instr.args[0].isMem()) {
          return off;
        }
        // mask out the higher bits since it doesnt do this for 16 and 8 bit
        //  NOTE: In 64-bit mode, r/m8 can not be encoded to access the
        // following
        //  byte registers if a REX prefix is used: AH, BH, CH, DH.
        //  https://www.felixcloutier.com/x86/and
        req.mnemonic = ZYDIS_MNEMONIC_AND;
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int16);
        req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[1].imm.u = 0xFF;
        return emit(out_buff, off, &req);
      }
      fmt::println("implit {}", instr);
      TODO("UNREACH");
    }
    case fmir::GConvSubtype::mov_sx:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (instr.args[0].ty == instr.args[1].ty) {
        req.mnemonic = ZYDIS_MNEMONIC_MOV;
      } else if (fmir::vec_lane_bits(instr.args[0].ty) != 0) {
        req.mnemonic =
            vector_extend_mnemonic(instr.args[1].ty, instr.args[0].ty, true);
        ASSERT(req.mnemonic != ZYDIS_MNEMONIC_INVALID);
      } else if (4 == get_size(instr.args[1].ty)) {
        req.mnemonic = ZYDIS_MNEMONIC_MOVSXD;
      } else {
        req.mnemonic = ZYDIS_MNEMONIC_MOVSX;
      }
      return emit(out_buff, 0, &req);
    case fmir::GConvSubtype::SI2FL:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (fmir::vec_lane_bits(instr.args[0].ty) != 0) {
        // packed i32 lanes to f32 lanes or to the same number of f64 lanes
        ASSERT(fmir::vec_lane_bits(instr.args[1].ty) == 32);
        req.mnemonic = fmir::vec_lane_bits(instr.args[0].ty) == 32
                           ? ZYDIS_MNEMONIC_VCVTDQ2PS
                           : ZYDIS_MNEMONIC_VCVTDQ2PD;
        return emit(out_buff, 0, &req);
      }
      req.mnemonic = instr.args[0].ty == fmir::Type::Float32
                         ? ZYDIS_MNEMONIC_VCVTSI2SS
                         : ZYDIS_MNEMONIC_VCVTSI2SD;
      return emit_dep_broken(req, out_buff);
    case fmir::GConvSubtype::F64_ext:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(instr.args[1].ty == fmir::Type::Float32);
      req.mnemonic = ZYDIS_MNEMONIC_VCVTSS2SD;
      return emit_dep_broken(req, out_buff);
    case fmir::GConvSubtype::F32_trunc:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(instr.args[1].ty == fmir::Type::Float64);
      req.mnemonic = ZYDIS_MNEMONIC_VCVTSD2SS;
      return emit_dep_broken(req, out_buff);
    case fmir::GConvSubtype::FL2UI:
    case fmir::GConvSubtype::FL2SI: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (fmir::vec_lane_bits(instr.args[0].ty) != 0) {
        // packed truncating conversion to i32 lanes, from f32 lanes or from
        // the same number of f64 lanes
        ASSERT(!instr.is(fmir::GConvSubtype::FL2UI));
        ASSERT(fmir::vec_lane_bits(instr.args[0].ty) == 32);
        req.mnemonic = fmir::vec_lane_bits(instr.args[1].ty) == 32
                           ? ZYDIS_MNEMONIC_VCVTTPS2DQ
                           : ZYDIS_MNEMONIC_VCVTTPD2DQ;
        return emit(out_buff, 0, &req);
      }
      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      bool out_64 = instr.args[0].ty == fmir::Type::Int64;
      bool out_32 = instr.args[0].ty == fmir::Type::Int32;
      bool is_unsigned = instr.is(fmir::GConvSubtype::FL2UI);
      ASSERT(req.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER);

      req.mnemonic =
          is_f32 ? ZYDIS_MNEMONIC_VCVTTSS2SI : ZYDIS_MNEMONIC_VCVTTSD2SI;
      if (out_32 && is_unsigned) {
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int64);
      } else if (!out_64) {
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int32);
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GConvSubtype::UI2FL: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (conf.target.features.avx512f) {
        bool is_f32 = instr.args[0].ty == fmir::Type::Float32;
        req.mnemonic =
            is_f32 ? ZYDIS_MNEMONIC_VCVTUSI2SS : ZYDIS_MNEMONIC_VCVTUSI2SD;
        ASSERT(req.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER);
        ASSERT(req.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER);
        ASSERT(get_size(instr.args[1].ty) == 4 ||
               get_size(instr.args[1].ty) == 8);
        // Weird instruction just gonna do this
        req.operand_count = 3;
        req.operands[2] = req.operands[1];
        req.operands[1] = req.operands[0];
        ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
        return length;
      }
      if (instr.args[0].ty == fmir::Type::Float64 &&
          instr.args[1].ty == fmir::Type::Int32) {
        auto out_arg = req.operands[0];
        auto inp_arg = req.operands[1];
        u32 off = 0;
        req.mnemonic = ZYDIS_MNEMONIC_VXORPD;
        req.operand_count = 3;
        req.operands[0] = out_arg;
        req.operands[1] = out_arg;
        req.operands[2] = out_arg;
        off = emit(out_buff, off, &req);
        req.mnemonic = ZYDIS_MNEMONIC_VCVTSI2SD;
        req.operand_count = 3;
        req.operands[0] = out_arg;
        req.operands[1] = out_arg;
        req.operands[2] = inp_arg;
        return emit(out_buff, off, &req);
      } else if (instr.args[0].ty == fmir::Type::Float32 &&
                 instr.args[1].ty == fmir::Type::Int32) {
        auto inp_arg = req.operands[1];
        auto out_arg = req.operands[0];

        // zero extend
        ZydisEncoderRequest req_mov;
        memset(&req_mov, 0, sizeof(req_mov));
        req_mov.mnemonic = ZYDIS_MNEMONIC_MOV;
        req_mov.operand_count = 2;
        req_mov.operands[0] = inp_arg;
        req_mov.operands[0].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int32);
        req_mov.operands[1] = inp_arg;
        req_mov.operands[1].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int32);

        ZydisEncoderRequest req_vcvt;
        memset(&req_vcvt, 0, sizeof(req_vcvt));
        req_vcvt.mnemonic = ZYDIS_MNEMONIC_VCVTSI2SS;
        req_vcvt.operand_count = 3;
        req_vcvt.operands[0] = out_arg;
        req_vcvt.operands[1] = out_arg;
        req_vcvt.operands[2] = inp_arg;
        req_vcvt.operands[2].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int64);

        u32 off = 0;
        off = emit(out_buff, off, &req_mov);
        off = emit(out_buff, off, &req_vcvt);
        return off;
      } else if (instr.args[0].ty == fmir::Type::Float32 &&
                 instr.args[1].ty == fmir::Type::Int64) {
        auto inp_arg = req.operands[1];
        auto out_arg = req.operands[0];

        ZydisEncoderRequest req_vcvt;
        memset(&req_vcvt, 0, sizeof(req_vcvt));
        req_vcvt.mnemonic = ZYDIS_MNEMONIC_VCVTSI2SS;
        req_vcvt.operand_count = 3;
        req_vcvt.operands[0] = out_arg;
        req_vcvt.operands[1] = out_arg;
        req_vcvt.operands[2] = inp_arg;
        req_vcvt.operands[2].reg.value =
            reg_with_type(instr.args[1].reg, fmir::Type::Int64);

        u32 off = 0;
        off = emit(out_buff, off, &req_vcvt);
        return off;
      } else if (instr.args[1].ty == fmir::Type::Int64) {
        auto inp_arg = req.operands[1];
        auto out_arg = req.operands[0];

        ZydisEncoderRequest req_shr;
        memset(&req_shr, 0, sizeof(req_shr));
        req_shr.mnemonic = ZYDIS_MNEMONIC_SHR;
        req_shr.operand_count = 2;
        req_shr.operands[0] = inp_arg;
        req_shr.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req_shr.operands[1].imm.u = 1;

        ZydisEncoderRequest req_adc;
        memset(&req_adc, 0, sizeof(req_adc));
        req_adc.mnemonic = ZYDIS_MNEMONIC_ADC;
        req_adc.operand_count = 2;
        req_adc.operands[0] = inp_arg;
        req_adc.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req_adc.operands[1].imm.u = 0;

        ZydisEncoderRequest req_vcvt;
        memset(&req_vcvt, 0, sizeof(req_vcvt));
        req_vcvt.mnemonic = ZYDIS_MNEMONIC_VCVTSI2SD;
        req_vcvt.operand_count = 3;
        req_vcvt.operands[0] = out_arg;
        req_vcvt.operands[1] = out_arg;
        req_vcvt.operands[2] = inp_arg;

        ZydisEncoderRequest req_vadd;
        memset(&req_vadd, 0, sizeof(req_vadd));
        req_vadd.mnemonic = ZYDIS_MNEMONIC_VADDSD;
        req_vadd.operand_count = 3;
        req_vadd.operands[0] = out_arg;
        req_vadd.operands[1] = out_arg;
        req_vadd.operands[2] = out_arg;

        // 2. Measure lengths
        ZyanU8 tmp[15];
        ZyanUSize len_shr, len_adc, len_vcvt, len_vadd;
        ZydisEncoderEncodeInstruction(&req_shr, tmp, &(len_shr = sizeof(tmp)));
        ZydisEncoderEncodeInstruction(&req_adc, tmp, &(len_adc = sizeof(tmp)));
        ZydisEncoderEncodeInstruction(&req_vcvt, tmp,
                                      &(len_vcvt = sizeof(tmp)));
        ZydisEncoderEncodeInstruction(&req_vadd, tmp,
                                      &(len_vadd = sizeof(tmp)));
        const ZyanU8 len_jmp = 2;
        // TEST inp, inp
        req.mnemonic = ZYDIS_MNEMONIC_TEST;
        req.operand_count = 2;
        req.operands[0] = inp_arg;
        req.operands[1] = inp_arg;
        u32 off = 0;
        off = emit(out_buff, off, &req);

        // JNS (Jump to the "Fits Signed" VCVT)
        // Offset = Length of (SHR + ADC + VCVT + VADD + JMP)
        req.mnemonic = ZYDIS_MNEMONIC_JNS;
        req.operand_count = 1;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[0].imm.s =
            len_shr + len_adc + len_vcvt + len_vadd + len_jmp;
        off = emit(out_buff, off, &req);
        // SHR inp, 1
        off = emit(out_buff, off, &req_shr);
        // ADC inp, 0 (Round-to-odd)
        off = emit(out_buff, off, &req_adc);
        // VCVTSI2SD out, out, inp
        off = emit(out_buff, off, &req_vcvt);
        // VADDSD out, out, out (Scale back)
        off = emit(out_buff, off, &req_vadd);
        // JMP (Jump over the alternative VCVT)
        // Offset = Length of (Single VCVT)
        req.mnemonic = ZYDIS_MNEMONIC_JMP;
        req.operand_count = 1;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[0].imm.s = len_vcvt;
        off = emit(out_buff, off, &req);
        // VCVTSI2SD out, out, inp (The "Fits Signed" Path)
        off = emit(out_buff, off, &req_vcvt);
        // fmt::println("{:cd}", instr);
        // TODO("impl ");
        return off;
      }
    }
    case fmir::GConvSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}

size_t emit_garith(ZydisEncoderRequest &req, const fmir::MInstr &orig_instr,
                   u8 *const out_buff, u32 curr_bb_id,
                   TLabelUsageMap &reloc_map, ProEpilogueType proepiloguetype) {
  size_t length = 9999;
  // 8bit operations only accept immediates that are sign extended from 8 bits
  // (so gotta us -1 instead of 255)
  fmir::MInstr instr = orig_instr;
  if (instr.n_args == 2 && instr.args[1].isImm() &&
      instr.args[0].ty != fmir::Type::INVALID &&
      fmir::get_size(instr.args[0].ty) == 1) {
    instr.args[1].imm = static_cast<u64>(
        static_cast<i64>(static_cast<i8>(static_cast<i64>(instr.args[1].imm))));
  }
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  switch (static_cast<fmir::GArithSubtype>(instr.sop)) {
    case fmir::GArithSubtype::sub2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_SUB;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::udiv:
    case fmir::GArithSubtype::idiv:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      return emit_div(instr, req, out_buff);
    case fmir::GArithSubtype::umulh:
    case fmir::GArithSubtype::smulh: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // rdx:rax = rax * src
      req.mnemonic = instr.is(fmir::GArithSubtype::umulh) ? ZYDIS_MNEMONIC_MUL
                                                          : ZYDIS_MNEMONIC_IMUL;
      req.operand_count = 1;
      req.operands[0] = req.operands[3];
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::GArithSubtype::add2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_ADD;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::land2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_AND;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::lor2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_OR;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::lxor2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_XOR;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::not1:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_NOT;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::neg1:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_NEG;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    case fmir::GArithSubtype::mul2: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_IMUL;
      // TODO: need to check if its fits correclty
      i32 val_casted = static_cast<i32>(static_cast<i64>(instr.args[1].imm));
      if (req.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
          val_casted >= std::numeric_limits<i32>::min() &&
          val_casted <= std::numeric_limits<i32>::max()) {
        req.operands[2] = req.operands[1];
        req.operands[1] = req.operands[0];
        req.operand_count = 3;
      } else if (req.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        TODO("cant do this big of a constant");
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GArithSubtype::smul3: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_IMUL;
      // TODO: need to check if its fits correclty
      i64 val_casted = static_cast<i64>(instr.args[1].imm);
      if (req.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
          (val_casted <= std::numeric_limits<i32>::min() ||
           val_casted >= std::numeric_limits<i32>::max())) {
        TODO("cant do this big of a constant");
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GArithSubtype::sar2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      req.mnemonic = ZYDIS_MNEMONIC_SAR;
      return emit(out_buff, 0, &req);
    case fmir::GArithSubtype::shl2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      req.mnemonic = ZYDIS_MNEMONIC_SHL;
      return emit(out_buff, 0, &req);
    case fmir::GArithSubtype::rol2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      req.mnemonic = ZYDIS_MNEMONIC_ROL;
      return emit(out_buff, 0, &req);
    case fmir::GArithSubtype::ror2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      req.mnemonic = ZYDIS_MNEMONIC_ROR;
      return emit(out_buff, 0, &req);
    case fmir::GArithSubtype::shr2:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      req.mnemonic = ZYDIS_MNEMONIC_SHR;
      return emit(out_buff, 0, &req);
    case fmir::GArithSubtype::abs: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      u64 off = 0;
      //  mov     eax, edi
      //  neg     eax
      //  cmovs   eax, edi
      //  ret
      ASSERT(instr.args[0] != instr.args[1]);
      req.operand_count = 2;
      req.mnemonic = ZYDIS_MNEMONIC_MOV;
      off = emit(out_buff, off, &req);
      req.mnemonic = ZYDIS_MNEMONIC_NEG;
      req.operand_count = 1;
      off = emit(out_buff, off, &req);
      req.mnemonic = ZYDIS_MNEMONIC_CMOVS;
      req.operand_count = 2;
      off = emit(out_buff, off, &req);
      return off;
    }
    case fmir::GArithSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}
size_t emit_gcmov(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                  u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                  ProEpilogueType proepiloguetype) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  switch (static_cast<fmir::GCMovSubtype>(instr.sop)) {
    case fmir::GCMovSubtype::cmov_sgt:
    case fmir::GCMovSubtype::cmov_slt:
    case fmir::GCMovSubtype::cmov_ult:
    case fmir::GCMovSubtype::cmov_sge:
    case fmir::GCMovSubtype::cmov_sle:
    case fmir::GCMovSubtype::cmov_ne:
    case fmir::GCMovSubtype::cmov_eq:
    case fmir::GCMovSubtype::cmov_ugt:
    case fmir::GCMovSubtype::cmov_uge:
    case fmir::GCMovSubtype::cmov_ule:
    case fmir::GCMovSubtype::cmov_ns: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      ASSERT(!instr.args[0].is_vec_reg());
      ASSERT(!instr.args[1].is_vec_reg());
      ASSERT(!instr.args[2].is_vec_reg());
      ASSERT(!instr.args[3].is_vec_reg());

      auto targ = req.operands[0];
      auto val = req.operands[1];
      auto c1 = req.operands[2];
      auto c2 = req.operands[3];
      u64 off = 0;

      {  // test
        req.operand_count = 2;
        req.operands[0] = c1;
        req.operands[1] = c2;
        switch (static_cast<fmir::GCMovSubtype>(instr.sop)) {
          case fmir::GCMovSubtype::cmov_ns:
            req.mnemonic = ZYDIS_MNEMONIC_TEST;
            break;
          case fmir::GCMovSubtype::cmov_slt:
          case fmir::GCMovSubtype::cmov_sgt:
          case fmir::GCMovSubtype::cmov_ult:
          case fmir::GCMovSubtype::cmov_sge:
          case fmir::GCMovSubtype::cmov_sle:
          case fmir::GCMovSubtype::cmov_ugt:
          case fmir::GCMovSubtype::cmov_uge:
          case fmir::GCMovSubtype::cmov_ne:
          case fmir::GCMovSubtype::cmov_eq:
          case fmir::GCMovSubtype::cmov_ule:
            req.mnemonic = ZYDIS_MNEMONIC_CMP;
            break;
          default:
            fmt::println("{}", instr);
            TODO("impl");
        }
        off = emit(out_buff, off, &req);
      }

      {  // cmov
        req.operand_count = 2;
        req.operands[0] = targ;
        req.operands[1] = val;
        if (instr.args[0].isReg() && instr.args[0].ty == fmir::Type::Int8) {
          // there is no 8 bit cmov, use the 32 bit registers (the unused upper
          // bits of an i8 are don't care)
          ASSERT(instr.args[1].isReg());
          for (auto *op : {&req.operands[0], &req.operands[1]}) {
            auto id = ZydisRegisterGetId(ZydisRegisterGetLargestEnclosing(
                req.machine_mode, op->reg.value));
            op->reg.value = ZydisRegisterEncode(ZYDIS_REGCLASS_GPR32, id);
          }
        }
        switch (static_cast<fmir::GCMovSubtype>(instr.sop)) {
          case fmir::GCMovSubtype::cmov_ns:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNS;
            break;
          case fmir::GCMovSubtype::cmov_sgt:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNLE;
            break;
          case fmir::GCMovSubtype::cmov_uge:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNB;
            break;
          case fmir::GCMovSubtype::cmov_ne:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNZ;
            break;
          case fmir::GCMovSubtype::cmov_eq:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVZ;
            break;
          case fmir::GCMovSubtype::cmov_ult:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVB;
            break;
          case fmir::GCMovSubtype::cmov_slt:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVL;
            break;
          case fmir::GCMovSubtype::cmov_sge:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNL;
            break;
          case fmir::GCMovSubtype::cmov_sle:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVLE;
            break;
          case fmir::GCMovSubtype::cmov_ugt:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVNBE;
            break;
          case fmir::GCMovSubtype::cmov_ule:
            req.mnemonic = ZYDIS_MNEMONIC_CMOVBE;
            break;
          default:
            UNREACH();
        }
      }
      return emit(out_buff, off, &req);
    }
    case fmir::GCMovSubtype::cmov: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      auto targ = req.operands[0];
      auto cond = req.operands[1];
      auto value = req.operands[2];
      if (instr.args[0].ty == fmir::Type::Float32 ||
          instr.args[0].ty == fmir::Type::Float64) {
        bool isf32 = instr.args[0].ty == fmir::Type::Float32;
        req.mnemonic = ZYDIS_MNEMONIC_TEST;
        req.operand_count = 2;
        req.operands[0] = cond;
        req.operands[1] = cond;
        u64 off = 0;
        off = emit(out_buff, off, &req);
        auto off_start_jmp = off;
        req.mnemonic = ZYDIS_MNEMONIC_JZ;
        req.operand_count = 1;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[0].imm.s = 16;
        off = emit(out_buff, off, &req);
        auto old_jmp_end = off;
        req.mnemonic = isf32 ? ZYDIS_MNEMONIC_VMOVAPS : ZYDIS_MNEMONIC_VMOVAPD;
        req.operand_count = 2;
        req.operands[0] = targ;
        req.operands[1] = value;
        auto last_instr_off = emit(out_buff, off, &req);
        auto last_instr_size = last_instr_off - off;
        ASSERT(last_instr_size <= 16);

        req.mnemonic = ZYDIS_MNEMONIC_JZ;
        req.operand_count = 1;
        req.operands[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[0].imm.s = static_cast<i64>(last_instr_size);
        u64 new_jmp_end = emit(out_buff, off_start_jmp, &req);
        ASSERT(new_jmp_end == old_jmp_end);

        return last_instr_off;
      }
      req.mnemonic = ZYDIS_MNEMONIC_TEST;
      req.operand_count = 2;
      req.operands[0] = cond;
      req.operands[1] = cond;
      u64 off = 0;
      off = emit(out_buff, off, &req);
      req.mnemonic = ZYDIS_MNEMONIC_CMOVNZ;
      req.operand_count = 2;
      req.operands[0] = targ;
      req.operands[1] = value;
      if (get_size(instr.args[0].ty) == 1 &&
          value.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        req.operands[0].reg.value =
            reg_with_type(instr.args[0].reg, fmir::Type::Int64);
        req.operands[1].reg.value =
            reg_with_type(instr.args[2].reg, fmir::Type::Int64);
      }
      return emit(out_buff, off, &req);
    }
    case fmir::GCMovSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}
size_t emit_gvec(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                 u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                 ProEpilogueType proepiloguetype) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  switch (static_cast<fmir::GVecSubtype>(instr.sop)) {
    case fmir::GVecSubtype::vmul:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VMULSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VMULSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VMULPS;
          break;
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VMULPD;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPMULLW;
          break;
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Int32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPMULLD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Int64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPMULLQ;
          break;
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vdiv:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VDIVSS;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VDIVPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VDIVPD;
          break;
        default:
          req.mnemonic = ZYDIS_MNEMONIC_VDIVSD;
          break;
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vadd:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VADDSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VADDSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VADDPS;
          break;
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VADDPD;
          break;
        case fmir::Type::Int8x4:
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDW;
          break;
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Int32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Int64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDQ;
          break;
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vsub:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VSUBSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VSUBSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VSUBPS;
          break;
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VSUBPD;
          break;
        case fmir::Type::Int8x4:
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPSUBB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSUBW;
          break;
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Int32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSUBD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Int64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPSUBQ;
          break;
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vOr:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // the float forms of zmm need avx512dq
      if (instr.args[0].reg.size() == 64) {
        req.mnemonic = ZYDIS_MNEMONIC_VPORQ;
        return emit(out_buff, 0, &req);
      }
      req.mnemonic = instr.args[0].ty == fmir::Type::Float32
                         ? ZYDIS_MNEMONIC_VORPS
                         : ZYDIS_MNEMONIC_VORPD;
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vAnd:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // the float forms of zmm need avx512dq
      if (instr.args[0].reg.size() == 64) {
        req.mnemonic = ZYDIS_MNEMONIC_VPANDQ;
        return emit(out_buff, 0, &req);
      }
      req.mnemonic = instr.args[0].ty == fmir::Type::Float32
                         ? ZYDIS_MNEMONIC_VANDPS
                         : ZYDIS_MNEMONIC_VANDPD;
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vXor:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // the float forms of zmm xor need avx512dq
      if (instr.args[0].reg.size() == 64) {
        req.mnemonic = ZYDIS_MNEMONIC_VPXORQ;
        return emit(out_buff, 0, &req);
      }
      req.mnemonic = instr.args[0].ty == fmir::Type::Float32
                         ? ZYDIS_MNEMONIC_VXORPS
                         : ZYDIS_MNEMONIC_VXORPD;
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vShl:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Int32x16:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSLLVD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Float64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x4:
        case fmir::Type::Int64x8:
        case fmir::Type::Float64x8:
          // TOdO: idk if this is avx512 some sources list it there but most
          // under avx2
          req.mnemonic = ZYDIS_MNEMONIC_VPSLLVQ;
          break;
        default:
          fmt::println("{}", instr);
          TODO("Impl");
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vShr:
    case fmir::GVecSubtype::vSar:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Int32x16:
        case fmir::Type::Float32x16:
          req.mnemonic = instr.is(fmir::GVecSubtype::vShr)
                             ? ZYDIS_MNEMONIC_VPSRLVD
                             : ZYDIS_MNEMONIC_VPSRAVD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Float64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x4:
          // no avx2 arithmetic right shift for 64 bit lanes, the matcher only
          // emits it with avx512vl
          req.mnemonic = instr.is(fmir::GVecSubtype::vShr)
                             ? ZYDIS_MNEMONIC_VPSRLVQ
                             : ZYDIS_MNEMONIC_VPSRAVQ;
          break;
        case fmir::Type::Int64x8:
        case fmir::Type::Float64x8:
          req.mnemonic = instr.is(fmir::GVecSubtype::vShr)
                             ? ZYDIS_MNEMONIC_VPSRLVQ
                             : ZYDIS_MNEMONIC_VPSRAVQ;
          break;
        default:
          fmt::println("{}", instr);
          TODO("Impl");
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::ffmadd:
    case fmir::GVecSubtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
    case fmir::GVecSubtype::fMax:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          fmt::println("{}", instr);
          TODO("Impl");
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VMAXSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VMAXSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VMAXPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VMAXPD;
          break;
      }
      return emit(out_buff, 0, &req);
    case fmir::GVecSubtype::vSMin:
    case fmir::GVecSubtype::vSMax:
    case fmir::GVecSubtype::vUMin:
    case fmir::GVecSubtype::vUMax: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      const bool is_min = instr.is(fmir::GVecSubtype::vSMin) ||
                          instr.is(fmir::GVecSubtype::vUMin);
      const bool is_signed = instr.is(fmir::GVecSubtype::vSMin) ||
                             instr.is(fmir::GVecSubtype::vSMax);
      auto pick = [&](ZydisMnemonic smin, ZydisMnemonic smax,
                      ZydisMnemonic umin, ZydisMnemonic umax) {
        return is_signed ? (is_min ? smin : smax) : (is_min ? umin : umax);
      };
      switch (instr.args[0].ty) {
        default:
          fmt::println("{}", instr);
          TODO("Impl");
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = pick(ZYDIS_MNEMONIC_VPMINSB, ZYDIS_MNEMONIC_VPMAXSB,
                              ZYDIS_MNEMONIC_VPMINUB, ZYDIS_MNEMONIC_VPMAXUB);
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = pick(ZYDIS_MNEMONIC_VPMINSW, ZYDIS_MNEMONIC_VPMAXSW,
                              ZYDIS_MNEMONIC_VPMINUW, ZYDIS_MNEMONIC_VPMAXUW);
          break;
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Int32x16:
          req.mnemonic = pick(ZYDIS_MNEMONIC_VPMINSD, ZYDIS_MNEMONIC_VPMAXSD,
                              ZYDIS_MNEMONIC_VPMINUD, ZYDIS_MNEMONIC_VPMAXUD);
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Int64x8:
          req.mnemonic = pick(ZYDIS_MNEMONIC_VPMINSQ, ZYDIS_MNEMONIC_VPMAXSQ,
                              ZYDIS_MNEMONIC_VPMINUQ, ZYDIS_MNEMONIC_VPMAXUQ);
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GVecSubtype::vUAddSat:
    case fmir::GVecSubtype::vUSubSat:
    case fmir::GVecSubtype::vSAddSat:
    case fmir::GVecSubtype::vSSubSat: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      const bool bytes = fmir::vec_lane_bits(instr.args[0].ty) == 8;
      ASSERT(bytes || fmir::vec_lane_bits(instr.args[0].ty) == 16);
      switch (static_cast<fmir::GVecSubtype>(instr.sop)) {
        case fmir::GVecSubtype::vUAddSat:
          req.mnemonic =
              bytes ? ZYDIS_MNEMONIC_VPADDUSB : ZYDIS_MNEMONIC_VPADDUSW;
          break;
        case fmir::GVecSubtype::vUSubSat:
          req.mnemonic =
              bytes ? ZYDIS_MNEMONIC_VPSUBUSB : ZYDIS_MNEMONIC_VPSUBUSW;
          break;
        case fmir::GVecSubtype::vSAddSat:
          req.mnemonic =
              bytes ? ZYDIS_MNEMONIC_VPADDSB : ZYDIS_MNEMONIC_VPADDSW;
          break;
        default:
          req.mnemonic =
              bytes ? ZYDIS_MNEMONIC_VPSUBSB : ZYDIS_MNEMONIC_VPSUBSW;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::GVecSubtype::fMin:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          fmt::println("{}", instr);
          TODO("Impl");
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VMINSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VMINSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VMINPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VMINPD;
          break;
      }
      return emit(out_buff, 0, &req);
  }
}
size_t emit_x86(ZydisEncoderRequest &req, const fmir::MInstr &instr,
                u8 *const out_buff, u32 curr_bb_id, TLabelUsageMap &reloc_map,
                ProEpilogueType proepiloguetype,
                const foptim::conf::CompConf &conf) {
  (void)req;
  (void)instr;
  (void)out_buff;
  (void)curr_bb_id;
  (void)reloc_map;
  (void)proepiloguetype;
  size_t length = 9999;
  switch (static_cast<fmir::X86Subtype>(instr.sop)) {
    case fmir::X86Subtype::vpabs: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Int32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPABSD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Int64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPABSQ;
          break;
        case fmir::Type::Int8x4:
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPABSB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPABSW;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::sqrt: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VSQRTPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VSQRTPD;
          break;
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VSQRTSS;
          return emit_dep_broken(req, out_buff);
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VSQRTSD;
          return emit_dep_broken(req, out_buff);
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::psrl: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
        case fmir::Type::INVALID:
          UNREACH();
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPSRLD;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSRLW;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPSRLQ;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::psll: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
        case fmir::Type::INVALID:
          UNREACH();
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPSLLD;
          break;
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSLLW;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPSLLQ;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::psra: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          UNREACH();
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPSRAD;
          break;
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPSRAW;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::pmuludq: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VPMULUDQ;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::padd: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
        case fmir::Type::INVALID:
          UNREACH();
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDW;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPADDQ;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vround: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
        case fmir::Type::INVALID:
          UNREACH();
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VROUNDSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VROUNDSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VROUNDPS;
          break;
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x8:
        case fmir::Type::Float64x2:
          req.mnemonic = ZYDIS_MNEMONIC_VROUNDPD;
          break;
      }
      if (fmir::vec_lane_bits(instr.args[0].ty) != 0) {
        // the packed forms have no operand that supplies the upper bits
        req.operand_count = 3;
        req.operands[1] = req.operands[2];
        req.operands[2] = req.operands[3];
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::tls_base: {
      // mov dst, fs:[0]
      req.mnemonic = ZYDIS_MNEMONIC_MOV;
      req.operand_count = 2;
      emit_operand(instr.args[0], req.operands[0], reloc_map, out_buff, 0);
      req.operands[1].type = ZYDIS_OPERAND_TYPE_MEMORY;
      req.operands[1].mem.base = ZYDIS_REGISTER_NONE;
      req.operands[1].mem.index = ZYDIS_REGISTER_NONE;
      req.operands[1].mem.scale = 0;
      req.operands[1].mem.displacement = 0;
      req.operands[1].mem.size = 8;
      req.prefixes |= ZYDIS_ATTRIB_HAS_SEGMENT_FS;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::mfence:
    case fmir::X86Subtype::vzeroupper: {
      req.mnemonic =
          static_cast<fmir::X86Subtype>(instr.sop) == fmir::X86Subtype::mfence
              ? ZYDIS_MNEMONIC_MFENCE
              : ZYDIS_MNEMONIC_VZEROUPPER;
      req.operand_count = 0;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::LockXAdd2:
    case fmir::X86Subtype::Xchg2:
    case fmir::X86Subtype::LockAdd2:
    case fmir::X86Subtype::LockSub2:
    case fmir::X86Subtype::LockAnd2:
    case fmir::X86Subtype::LockOr2:
    case fmir::X86Subtype::LockXor2:
    case fmir::X86Subtype::LockCmpXchg3: {
      // rax of the cmpxchg is implicit
      if (instr.is(fmir::X86Subtype::LockCmpXchg3)) {
        req.operand_count = 2;
      }
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (static_cast<fmir::X86Subtype>(instr.sop)) {
        case fmir::X86Subtype::LockXAdd2:
          req.mnemonic = ZYDIS_MNEMONIC_XADD;
          break;
        case fmir::X86Subtype::LockAdd2:
          req.mnemonic = ZYDIS_MNEMONIC_ADD;
          break;
        case fmir::X86Subtype::LockSub2:
          req.mnemonic = ZYDIS_MNEMONIC_SUB;
          break;
        case fmir::X86Subtype::LockAnd2:
          req.mnemonic = ZYDIS_MNEMONIC_AND;
          break;
        case fmir::X86Subtype::LockOr2:
          req.mnemonic = ZYDIS_MNEMONIC_OR;
          break;
        case fmir::X86Subtype::LockXor2:
          req.mnemonic = ZYDIS_MNEMONIC_XOR;
          break;
        case fmir::X86Subtype::LockCmpXchg3:
          req.mnemonic = ZYDIS_MNEMONIC_CMPXCHG;
          break;
        default:
          // xchg locks on its own
          req.mnemonic = ZYDIS_MNEMONIC_XCHG;
          ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length),
                     req);
          return length;
      }
      req.prefixes |= ZYDIS_ATTRIB_HAS_LOCK;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vextract128: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // the 128 bit forms only take a ymm source
      const bool from_zmm = get_size(instr.args[1].ty) == 64;
      if (instr.args[0].is_int()) {
        req.mnemonic = from_zmm ? ZYDIS_MNEMONIC_VEXTRACTI32X4
                                : ZYDIS_MNEMONIC_VEXTRACTI128;
      } else {
        req.mnemonic = from_zmm ? ZYDIS_MNEMONIC_VEXTRACTF32X4
                                : ZYDIS_MNEMONIC_VEXTRACTF128;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vextractf64x4: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VEXTRACTF64X4;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vextractf64x2: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VEXTRACTF64X2;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpcmpeq: {
      if (get_size(instr.args[0].ty) == 64 && instr.args[0].isReg() &&
          instr.args[0] == instr.args[1] && instr.args[0] == instr.args[2]) {
        req.operand_count = 4;
        emit_operand(instr.args[0], req.operands[0], reloc_map, out_buff, 0);
        emit_operand(instr.args[0], req.operands[1], reloc_map, out_buff, 1);
        emit_operand(instr.args[0], req.operands[2], reloc_map, out_buff, 2);
        req.operands[3].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        req.operands[3].imm.u = 0xFF;
        req.mnemonic = ZYDIS_MNEMONIC_VPTERNLOGD;
        return emit(out_buff, 0, &req);
      }
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          fmt::println("{}", instr);
          TODO("UNREACH");
        case fmir::Type::Int8x4:
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPEQB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPEQW;
          break;
        case fmir::Type::Float32:
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPEQD;
          break;
        case fmir::Type::Float64:
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPEQQ;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vpcmpgt: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          fmt::println("{}", instr);
          TODO("UNREACH");
        case fmir::Type::Int8x4:
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPGTB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPGTW;
          break;
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPGTD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPCMPGTQ;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vmaskload:
    case fmir::X86Subtype::vmaskstore: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      const auto vec_ty = instr.is(fmir::X86Subtype::vmaskload)
                              ? instr.args[0].ty
                              : instr.args[2].ty;
      switch (vec_ty) {
        default:
          fmt::println("{}", instr);
          TODO("masked access of this vector type");
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPMASKMOVD;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPMASKMOVQ;
          break;
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VMASKMOVPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VMASKMOVPD;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vgatherq: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[0].ty) {
        default:
          TODO("UNREACH");
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VGATHERQPS;
          req.operands[1].mem.size = 4;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VGATHERQPD;
          req.operands[1].mem.size = 8;
          break;
      }
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vgather: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      const bool is_fp = instr.args[0].is_fp();
      const bool wide_idx = instr.args[1].indx.ty == fmir::Type::Int64x2 ||
                            instr.args[1].indx.ty == fmir::Type::Int64x4;
      const auto elem_size = instr.args[1].scale == 3 ? 8 : 4;
      if (elem_size == 4) {
        req.mnemonic = wide_idx ? (is_fp ? ZYDIS_MNEMONIC_VGATHERQPS
                                         : ZYDIS_MNEMONIC_VPGATHERQD)
                                : (is_fp ? ZYDIS_MNEMONIC_VGATHERDPS
                                         : ZYDIS_MNEMONIC_VPGATHERDD);
      } else {
        req.mnemonic = wide_idx ? (is_fp ? ZYDIS_MNEMONIC_VGATHERQPD
                                         : ZYDIS_MNEMONIC_VPGATHERQQ)
                                : (is_fp ? ZYDIS_MNEMONIC_VGATHERDPD
                                         : ZYDIS_MNEMONIC_VPGATHERDQ);
      }
      req.operands[1].mem.size = elem_size;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::movlhps: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VMOVLHPS;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vinsertps: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VINSERTPS;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vinsert128: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      // the 128 bit forms only take a ymm destination
      const bool to_zmm = get_size(instr.args[0].ty) == 64;
      if (!instr.args[0].is_int()) {
        req.mnemonic =
            to_zmm ? ZYDIS_MNEMONIC_VINSERTF32X4 : ZYDIS_MNEMONIC_VINSERTF128;
      } else {
        req.mnemonic =
            to_zmm ? ZYDIS_MNEMONIC_VINSERTI32X4 : ZYDIS_MNEMONIC_VINSERTI128;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::movhlps: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VMOVHLPS;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vpermil: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      req.mnemonic =
          is_f32 ? ZYDIS_MNEMONIC_VPERMILPS : ZYDIS_MNEMONIC_VPERMILPD;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::vmovshdup:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_VMOVSHDUP;
      return emit(out_buff, 0, &req);
    case fmir::X86Subtype::lea:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_LEA;
      {
        const u64 len = emit(out_buff, 0, &req);
        if (instr.args[1].type == fmir::MArgument::ArgumentType::MemLabel) {
          if (auto it = reloc_map.jump_table_ids.find(instr.args[1].label);
              it != reloc_map.jump_table_ids.end()) {
            reloc_map.table_refs.push_back(
                {out_buff + len - 4, out_buff + len, it->second});
          }
        }
        return len;
      }
    case fmir::X86Subtype::HAdd:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      switch (instr.args[1].ty) {
        default:
          TODO("unreach?");
        case fmir::Type::Float64x4:
        case fmir::Type::Float64x2: {
          req.mnemonic = ZYDIS_MNEMONIC_VHADDPD;
          req.operand_count = 3;
          req.operands[2] = req.operands[1];
          return emit(out_buff, 0, &req);
        }
        case fmir::Type::Float32x8:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x2: {
          req.mnemonic = ZYDIS_MNEMONIC_VHADDPS;
          req.operand_count = 3;
          req.operands[2] = req.operands[1];
          return emit(out_buff, 0, &req);
        }
      }
    case fmir::X86Subtype::tzcnt:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_TZCNT;
      return emit(out_buff, 0, &req);
    case fmir::X86Subtype::lzcnt:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_LZCNT;
      return emit(out_buff, 0, &req);
    case fmir::X86Subtype::bswap: {
      // bswap works in place, a 16 bit swap is a rotate
      ASSERT(instr.args[0].isReg());
      const auto dst = convert_reg(instr.args[0].reg);
      u64 off = 0;
      if (instr.args[1].isReg() && convert_reg(instr.args[1].reg) == dst) {
        // already in place
      } else {
        ZydisEncoderRequest mov_req;
        memset(&mov_req, 0, sizeof(mov_req));
        mov_req.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
        mov_req.operand_count = 2;
        emit_operand(instr.args[0], mov_req.operands[0], reloc_map, out_buff,
                     0);
        emit_operand(instr.args[1], mov_req.operands[1], reloc_map, out_buff,
                     1);
        mov_req.mnemonic = ZYDIS_MNEMONIC_MOV;
        off = emit(out_buff, 0, &mov_req);
      }
      ZydisEncoderRequest swap_req;
      memset(&swap_req, 0, sizeof(swap_req));
      swap_req.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
      swap_req.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
      swap_req.operands[0].reg.value = dst;
      if (instr.args[0].reg.size() == 2) {
        swap_req.mnemonic = ZYDIS_MNEMONIC_ROL;
        swap_req.operand_count = 2;
        swap_req.operands[1].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
        swap_req.operands[1].imm.s = 8;
      } else {
        swap_req.mnemonic = ZYDIS_MNEMONIC_BSWAP;
        swap_req.operand_count = 1;
      }
      return emit(out_buff, off, &swap_req);
    }
    case fmir::X86Subtype::popcnt:
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      req.mnemonic = ZYDIS_MNEMONIC_POPCNT;
      return emit(out_buff, 0, &req);
    case fmir::X86Subtype::ffmadd132: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      req.mnemonic =
          is_f32 ? ZYDIS_MNEMONIC_VFMADD132SS : ZYDIS_MNEMONIC_VFMADD132SD;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::ffmadd213: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      bool is_f32 = instr.args[1].ty == fmir::Type::Float32;
      req.mnemonic =
          is_f32 ? ZYDIS_MNEMONIC_VFMADD213SS : ZYDIS_MNEMONIC_VFMADD213SD;
      ZY_ASS_REQ(ZydisEncoderEncodeInstruction(&req, out_buff, &length), req);
      return length;
    }
    case fmir::X86Subtype::punpckl: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      ASSERT(instr.args[0].isReg());
      switch (instr.args[0].ty) {
        default:
          TODO("TODO");
          // req.mnemonic = ZYDIS_MNEMONIC_VPUNPCKLBW;
          // req.mnemonic = ZYDIS_MNEMONIC_VPUNPCKLWD;
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPUNPCKLDQ;
          break;
        case fmir::Type::Int64x2:
        case fmir::Type::Float64x2:
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPUNPCKLQDQ;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpshuf: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      ASSERT(instr.args[0].isReg());
      switch (instr.args[0].ty) {
        case fmir::Type::Int32x4:
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VPSHUFD;
          break;
        default:
          TODO("impl");
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpshufb: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      req.mnemonic = ZYDIS_MNEMONIC_VPSHUFB;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpextr: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      if (instr.args[0].is_fp() && instr.args[0].ty == fmir::Type::Float32 &&
          instr.args[1].is_vec_reg()) {
        req.mnemonic = ZYDIS_MNEMONIC_VINSERTPS;
        req.operand_count = 4;
        req.operands[3] = req.operands[2];
        req.operands[2] = req.operands[1];
        req.operands[1] = req.operands[0];
        auto inp_off = req.operands[3].imm.u;
        auto out_off = 0;
        req.operands[3].imm.u = (inp_off << 6) | (out_off << 4) | (0b1110);
      } else if (instr.args[0].is_fp() &&
                 instr.args[0].ty == fmir::Type::Float64 &&
                 instr.args[1].is_vec_reg()) {
        // vpextrq cannot write an xmm, the upper lane to the low lane of an
        // xmm is vunpckhpd dst, src, src
        ASSERT(instr.args[2].isImm() && instr.args[2].imm == 1);
        req.mnemonic = ZYDIS_MNEMONIC_VUNPCKHPD;
        req.operands[2] = req.operands[1];
      } else {
        switch (instr.args[1].ty) {
          default:
            fmt::println("{:cd}", instr);
            TODO("impl");
          case fmir::Type::Int8x16:
            req.mnemonic = ZYDIS_MNEMONIC_VPEXTRB;
            break;
          case fmir::Type::Int16x8:
            req.mnemonic = ZYDIS_MNEMONIC_VPEXTRW;
            break;
          case fmir::Type::Int32x8: {
            auto arg = instr.args[1];
            arg.ty = fmir::Type::Int32x4;
            arg.reg.ty = fmir::Type::Int32x4;
            emit_operand(arg, req.operands[1], reloc_map, out_buff, 1);
          }
          /* fall through */
          case fmir::Type::Int32x4:
            req.mnemonic = ZYDIS_MNEMONIC_VPEXTRD;
            break;
          case fmir::Type::Float32x8: {
            auto arg = instr.args[1];
            arg.ty = fmir::Type::Float32x4;
            arg.reg.ty = fmir::Type::Float32x4;
            emit_operand(arg, req.operands[1], reloc_map, out_buff, 1);
          }
          /* fall through */
          case fmir::Type::Float32x4:
          case fmir::Type::Float32x2:
            req.mnemonic = ZYDIS_MNEMONIC_VEXTRACTPS;
            break;
          case fmir::Type::Int64x4: {
            auto arg = instr.args[1];
            arg.ty = fmir::Type::Int64x2;
            arg.reg.ty = fmir::Type::Int64x2;
            emit_operand(arg, req.operands[1], reloc_map, out_buff, 1);
          }
          /* fall through */
          case fmir::Type::Int64x2:
            req.mnemonic = ZYDIS_MNEMONIC_VPEXTRQ;
            break;
          case fmir::Type::Float64x4: {
            auto arg = instr.args[1];
            arg.ty = fmir::Type::Float64x2;
            arg.reg.ty = fmir::Type::Float64x2;
            emit_operand(arg, req.operands[1], reloc_map, out_buff, 1);
          }
          /* fall through */
          case fmir::Type::Float64x2:
            req.mnemonic = ZYDIS_MNEMONIC_VPEXTRQ;
            break;
        }
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpinsr: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      if (!instr.args[2].is_vec_reg()) {
        // integer lane from a general purpose register
        ASSERT(instr.args[3].isImm());
        // the byte and word forms read a 32 bit register
        switch (instr.args[0].ty) {
          case fmir::Type::Int8x4:
          case fmir::Type::Int8x8:
          case fmir::Type::Int8x16:
          case fmir::Type::Int8x32:
            req.mnemonic = ZYDIS_MNEMONIC_VPINSRB;
            break;
          case fmir::Type::Int16x4:
          case fmir::Type::Int16x8:
          case fmir::Type::Int16x16:
            req.mnemonic = ZYDIS_MNEMONIC_VPINSRW;
            break;
          case fmir::Type::Int32x2:
          case fmir::Type::Int32x4:
          case fmir::Type::Int32x8:
            req.mnemonic = ZYDIS_MNEMONIC_VPINSRD;
            break;
          default:
            ASSERT(instr.args[3].imm <= 1);
            req.mnemonic = ZYDIS_MNEMONIC_VPINSRQ;
            break;
        }
        return emit(out_buff, 0, &req);
      }
      // the matcher only inserts a scalar that already lives in an xmm into
      // one of the two 64bit lanes: lane 1 dst = [src.lo, scalar.lo],
      // lane 0 dst = [scalar.lo, src.hi]
      ASSERT(instr.args[2].is_vec_reg() && instr.args[3].isImm() &&
             instr.args[3].imm <= 1);
      req.mnemonic = instr.args[3].imm == 1 ? ZYDIS_MNEMONIC_VMOVLHPS
                                            : ZYDIS_MNEMONIC_VMOVSD;
      req.operand_count = 3;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vblendv: {
      // for (auto i = 0; i < req.operand_count; i++) {
      //   emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      // }
      assert(req.operand_count == 4);
      emit_operand(instr.args[0], req.operands[0], reloc_map, out_buff, 0);
      emit_operand(instr.args[1], req.operands[1], reloc_map, out_buff, 1);
      emit_operand(instr.args[2], req.operands[2], reloc_map, out_buff, 2);
      req.operands[3].type = ZYDIS_OPERAND_TYPE_REGISTER;
      req.operands[3].reg.is4 = 1U;
      req.operands[3].reg.value =
          reg_with_type(instr.args[3].reg, instr.args[0].ty);
      switch (instr.args[0].ty) {
        case fmir::Type::Float32:
        case fmir::Type::Float32x2:
        case fmir::Type::Int32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
        case fmir::Type::Int32x4:
        case fmir::Type::Int32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VBLENDVPS;
          break;
        case fmir::Type::Float64:
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
        case fmir::Type::Int64x2:
        case fmir::Type::Int64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VBLENDVPD;
          break;
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPBLENDVB;
          break;
        default:
          fmt::println("{}", instr);
          TODO("IMPL");
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpack: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      const auto bits = fmir::vec_lane_bits(instr.args[1].ty);
      ASSERT(bits == 16 || bits == 32);
      req.mnemonic =
          bits == 32 ? ZYDIS_MNEMONIC_VPACKUSDW : ZYDIS_MNEMONIC_VPACKUSWB;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpacks: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      const auto bits = fmir::vec_lane_bits(instr.args[1].ty);
      ASSERT(bits == 16 || bits == 32);
      req.mnemonic =
          bits == 32 ? ZYDIS_MNEMONIC_VPACKSSDW : ZYDIS_MNEMONIC_VPACKSSWB;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::pext:
    case fmir::X86Subtype::shlx:
    case fmir::X86Subtype::shrx:
    case fmir::X86Subtype::sarx: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      switch (static_cast<fmir::X86Subtype>(instr.sop)) {
        case fmir::X86Subtype::shlx:
          req.mnemonic = ZYDIS_MNEMONIC_SHLX;
          break;
        case fmir::X86Subtype::shrx:
          req.mnemonic = ZYDIS_MNEMONIC_SHRX;
          break;
        case fmir::X86Subtype::sarx:
          req.mnemonic = ZYDIS_MNEMONIC_SARX;
          break;
        default:
          req.mnemonic = ZYDIS_MNEMONIC_PEXT;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpmulhw:
    case fmir::X86Subtype::vpmaddwd:
    case fmir::X86Subtype::vpmaddubsw:
    case fmir::X86Subtype::vpermd: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      switch (static_cast<fmir::X86Subtype>(instr.sop)) {
        case fmir::X86Subtype::vpmulhw:
          req.mnemonic = ZYDIS_MNEMONIC_VPMULHW;
          break;
        case fmir::X86Subtype::vpmaddwd:
          req.mnemonic = ZYDIS_MNEMONIC_VPMADDWD;
          break;
        case fmir::X86Subtype::vpmaddubsw:
          req.mnemonic = ZYDIS_MNEMONIC_VPMADDUBSW;
          break;
        default:
          req.mnemonic = ZYDIS_MNEMONIC_VPERMD;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vmovmsk: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 2);
      switch (fmir::vec_lane_bits(instr.args[1].ty)) {
        case 8:
          req.mnemonic = ZYDIS_MNEMONIC_VPMOVMSKB;
          break;
        case 32:
          req.mnemonic = ZYDIS_MNEMONIC_VMOVMSKPS;
          break;
        case 64:
          req.mnemonic = ZYDIS_MNEMONIC_VMOVMSKPD;
          break;
        default:
          TODO("movemask lane width");
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::ffmadd231: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 3);
      switch (instr.args[0].ty) {
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VFMADD231SS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VFMADD231SD;
          break;
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VFMADD231PS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VFMADD231PD;
          break;
        default:
          fmt::println("{}", instr);
          TODO("IMPL");
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vshufps: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 4);
      req.mnemonic = ZYDIS_MNEMONIC_VSHUFPS;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vpclmul: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 4);
      req.mnemonic = ZYDIS_MNEMONIC_VPCLMULQDQ;
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vcmp: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 4);
      switch (instr.args[1].ty) {
        case fmir::Type::Float32:
          req.mnemonic = ZYDIS_MNEMONIC_VCMPSS;
          break;
        case fmir::Type::Float64:
          req.mnemonic = ZYDIS_MNEMONIC_VCMPSD;
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Float32x8:
          req.mnemonic = ZYDIS_MNEMONIC_VCMPPS;
          break;
        case fmir::Type::Float64x2:
        case fmir::Type::Float64x4:
          req.mnemonic = ZYDIS_MNEMONIC_VCMPPD;
          break;
        default:
          fmt::println("{}", instr);
          TODO("UNREACH?");
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::vbroadcast: {
      for (auto i = 0; i < req.operand_count; i++) {
        emit_operand(instr.args[i], req.operands[i], reloc_map, out_buff, i);
      }
      assert(req.operand_count == 2);
      ASSERT(instr.args[0].isReg());
      switch (instr.args[0].ty) {
        default:
          TODO("TODO");
        case fmir::Type::Int32x2:
        case fmir::Type::Int32x4:
          req.mnemonic = ZYDIS_MNEMONIC_VPBROADCASTD;
          if (conf.target.features.avx512f || conf.target.features.avx512vl) {
            req.operand_count = 3;
            req.operands[2] = req.operands[1];
            req.operands[1].type = ZYDIS_OPERAND_TYPE_REGISTER;
            req.operands[1].reg.value = ZYDIS_REGISTER_K0;
          }
          break;
        case fmir::Type::Int8x8:
        case fmir::Type::Int8x16:
        case fmir::Type::Int8x32:
          req.mnemonic = ZYDIS_MNEMONIC_VPBROADCASTB;
          break;
        case fmir::Type::Int16x4:
        case fmir::Type::Int16x8:
        case fmir::Type::Int16x16:
          req.mnemonic = ZYDIS_MNEMONIC_VPBROADCASTW;
          break;
        case fmir::Type::Int64x2:
          req.mnemonic = ZYDIS_MNEMONIC_VPBROADCASTQ;
          if (conf.target.features.avx512f || conf.target.features.avx512vl) {
            req.operand_count = 3;
            req.operands[2] = req.operands[1];
            req.operands[1].type = ZYDIS_OPERAND_TYPE_REGISTER;
            req.operands[1].reg.value = ZYDIS_REGISTER_K0;
          }
          break;
        case fmir::Type::Float32x2:
        case fmir::Type::Float32x4:
        case fmir::Type::Int32x8:
        case fmir::Type::Float32x8:
        case fmir::Type::Int32x16:
        case fmir::Type::Float32x16:
          req.mnemonic = ZYDIS_MNEMONIC_VBROADCASTSS;
          break;
        case fmir::Type::Float64x2:
          // vbroadcastsd has no xmm form, the ymm one would leave dirty
          // uppers that the vzeroupper placement does not know about
          req.mnemonic = ZYDIS_MNEMONIC_VMOVDDUP;
          break;
        case fmir::Type::Int64x4:
        case fmir::Type::Float64x4:
        case fmir::Type::Int64x8:
        case fmir::Type::Float64x8:
          req.mnemonic = ZYDIS_MNEMONIC_VBROADCASTSD;
          break;
      }
      return emit(out_buff, 0, &req);
    }
    case fmir::X86Subtype::INVALID:
      fmt::println("{:cd}", instr);
      TODO("impl");
  }
}

}  // namespace

size_t emit_instr(const fmir::MInstr &instr, u8 *const out_buff, u32 curr_bb_id,
                  TLabelUsageMap &reloc_map, ProEpilogueType proepiloguetype,
                  const foptim::conf::CompConf &conf) {
  // size_t length = 999;
  ZydisEncoderRequest req;
  memset(&req, 0, sizeof(req));
  req.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
  req.operand_count = instr.n_args;

  utils::StatCollector::get().addi(1, "NUserInstrEmitted");
  switch (instr.bop) {
    case fmir::GOpcode::GBase:
      return emit_gbase(req, instr, out_buff, curr_bb_id, reloc_map,
                        proepiloguetype);
    case fmir::GOpcode::GJmp:
      return emit_gjmp(req, instr, out_buff, curr_bb_id, reloc_map,
                       proepiloguetype);
    case fmir::GOpcode::GConv:
      return emit_gconv(req, instr, out_buff, curr_bb_id, reloc_map,
                        proepiloguetype, conf);
    case fmir::GOpcode::GArith:
      return emit_garith(req, instr, out_buff, curr_bb_id, reloc_map,
                         proepiloguetype);
    case fmir::GOpcode::GCMov:
      return emit_gcmov(req, instr, out_buff, curr_bb_id, reloc_map,
                        proepiloguetype);
    case fmir::GOpcode::GVec:
      return emit_gvec(req, instr, out_buff, curr_bb_id, reloc_map,
                       proepiloguetype);
    case fmir::GOpcode::X86:
      return emit_x86(req, instr, out_buff, curr_bb_id, reloc_map,
                      proepiloguetype, conf);
      break;
  }
}

}  // namespace foptim::codegen
