#pragma once
#include "optim/module_pass.hpp"

namespace foptim::optim {

// Splits a private global into one global per field, the accesses of a global
// that is used as an array of records go to one dense array per field.
class GlobalSORA final : public ModulePass {
 public:
  PreservedAnalysis apply(fir::Context &ctx, JobSheduler *shed,
                          AnalysisManager &analyMan) override;
};
}  // namespace foptim::optim
