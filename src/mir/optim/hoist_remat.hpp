#pragma once
#include "../func.hpp"
#include "config/compiler_config.hpp"
#include "mir/optim/function_pass.hpp"

namespace foptim::fmir {

class HoistRemat : public FunctionPass {
 public:
  void apply(MFunc &func, const conf::CompConf &config) final override;
};

}  // namespace foptim::fmir
