#pragma once
#include "../func.hpp"
#include "config/compiler_config.hpp"
#include "mir/instr.hpp"
#include "mir/optim/function_pass.hpp"
#include "utils/vec.hpp"

namespace foptim::fmir {

class LifetimeShortening : public FunctionPass {
  void apply(MBB &bb) {
    TMap<VReg, VReg> mappings;
    // width of the copy, a wider read of the source has bits the copy lacks
    TMap<VReg, Type> copy_ty;
    TVec<ArgData> temp;

    for (auto &instr : bb.instrs) {
      if (instr.bop == GOpcode::GBase) {
        switch (static_cast<GBaseSubtype>(instr.sop)) {
          case GBaseSubtype::mov:
            if (instr.args[0].isReg()) {
              // the destination gets a new value, mappings to or from it are
              // stale now
              const auto dst = instr.args[0].reg;
              mappings.erase(dst);
              for (auto it = mappings.begin(); it != mappings.end();) {
                it = it->second == dst ? mappings.erase(it) : std::next(it);
              }
            }
            if (instr.args[0].isReg() && instr.args[1].isReg() &&
                instr.args[0] != instr.args[1] &&
                instr.args[0].ty == instr.args[1].ty) {
              mappings[instr.args[1].reg] = instr.args[0].reg;
              copy_ty[instr.args[1].reg] = instr.args[0].ty;
            }
            continue;
          case GBaseSubtype::call:
          case GBaseSubtype::invoke:
            mappings.clear();
            continue;
          default:
            break;
        }
      }
      {
        temp.clear();
        written_args(instr, temp);
        for (auto [_, written] : temp) {
          switch (written.type) {
            case MArgument::ArgumentType::StackSlot:
            case MArgument::ArgumentType::Imm:
            case MArgument::ArgumentType::MemImm:
            case MArgument::ArgumentType::Label:
            case MArgument::ArgumentType::MemLabel:
            case MArgument::ArgumentType::MemImmLabel:
              break;
            case MArgument::ArgumentType::MemLabelVregScale:
            case MArgument::ArgumentType::MemLabelVreg:
            case MArgument::ArgumentType::MemImmVRegScale:
              mappings.erase(written.indx);
              for (auto it = mappings.begin(); it != mappings.end();) {
                if (it->second == written.indx) {
                  it = mappings.erase(it);
                  break;
                }
                ++it;
              }
              break;
            case MArgument::ArgumentType::MemVRegVReg:
            case MArgument::ArgumentType::MemImmVRegVReg:
            case MArgument::ArgumentType::MemVRegVRegScale:
            case MArgument::ArgumentType::MemImmVRegVRegScale:
              mappings.erase(written.indx);
              for (auto it = mappings.begin(); it != mappings.end();) {
                if (it->second == written.indx) {
                  it = mappings.erase(it);
                  break;
                }
                ++it;
              }
              mappings.erase(written.reg);
              for (auto it = mappings.begin(); it != mappings.end();) {
                if (it->second == written.reg) {
                  it = mappings.erase(it);
                  break;
                }
                ++it;
              }
              break;
            case MArgument::ArgumentType::VReg:
            case MArgument::ArgumentType::MemVReg:
            case MArgument::ArgumentType::MemImmVReg:
              mappings.erase(written.reg);
              for (auto it = mappings.begin(); it != mappings.end();) {
                if (it->second == written.reg) {
                  it = mappings.erase(it);
                  break;
                }
                ++it;
              }
              break;
          }
        }
        temp.clear();
        read_args(instr, temp);
        for (auto [id, read] : temp) {
          switch (read.type) {
            case MArgument::ArgumentType::StackSlot:
            case MArgument::ArgumentType::Imm:
            case MArgument::ArgumentType::MemImm:
            case MArgument::ArgumentType::Label:
            case MArgument::ArgumentType::MemLabel:
            case MArgument::ArgumentType::MemImmLabel:
              break;
            case MArgument::ArgumentType::VReg:
              if (mappings.contains(read.reg) &&
                  !instr.args[id].reg.is_concrete() &&
                  get_size(instr.args[id].ty) <=
                      get_size(copy_ty.at(read.reg))) {
                instr.args[id] =
                    MArgument{mappings.at(read.reg), instr.args[id].ty};
              }
              break;
            case MArgument::ArgumentType::MemLabelVregScale:
            case MArgument::ArgumentType::MemLabelVreg:
            case MArgument::ArgumentType::MemVReg:
            case MArgument::ArgumentType::MemImmVReg:
            case MArgument::ArgumentType::MemImmVRegScale:
            case MArgument::ArgumentType::MemVRegVReg:
            case MArgument::ArgumentType::MemImmVRegVReg:
            case MArgument::ArgumentType::MemVRegVRegScale:
            case MArgument::ArgumentType::MemImmVRegVRegScale:
              // TODO: some of these might be able to be fixed
              break;
          }
        }
      }
    }
  }

 public:
  void apply(MFunc &func, const conf::CompConf &) final override {
    for (auto &bb : func.bbs) {
      apply(bb);
    }
  }
};

}  // namespace foptim::fmir
