cmake_minimum_required(VERSION 3.16.3)
project(foptim
        LANGUAGES CXX C)
set(CMAKE_EXPERIMENTAL_CXX_MODULE_DYNDEP 1)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_C_EXTENSIONS ON)

set(CMAKE_CXX_COMPILER "clang++")
set(CMAKE_C_COMPILER "clang")

if(CMAKE_EXPORT_COMPILE_COMMANDS)
  set(CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES 
      ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
endif()

add_compile_options(-fvisibility=hidden -ggdb
  -Wall -Wextra -Werror -Wno-c23-extensions -Wno-unused-const-variable
  -Wno-unused-function -Wno-unused-private-field -Wno-implicit-fallthrough)

# The compiler is built for the same baseline it generates code for (x86-64-v3).
if(host_v3)
  add_compile_options(-march=x86-64-v3)
endif()

include(FetchContent)

################################################
#threads
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

################################################
#llvm
find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")
option(LINK_STATIC_LLVM "Link against individual LLVM static libraries" OFF)
#cause different linux distros handle it differently
if(LINK_STATIC_LLVM)
    link_directories(${LLVM_LIBRARY_DIRS})
    llvm_map_components_to_libnames(llvm_libs support core irreader)
else()
    set(LLVM_LINK_LLVM_DYLIB ON)
    set(llvm_libs LLVM)
endif()

include_directories(${LLVM_INCLUDE_DIRS})
add_definitions(${LLVM_DEFINITIONS})

###############################################
find_package(unordered_dense CONFIG REQUIRED)


################################################
#FOPTIM lib

# validation done on every SRef dereference: 0 = none, 1 = null + slot in use,
# 2 = additionally generation check (also adds the generation field to slots)
# default: generation checks for Debug (and unset build type), cheap checks otherwise
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "")
  set(slot_check_default 2)
else()
  set(slot_check_default 1)
endif()
set(slot_check_level ${slot_check_default} CACHE STRING "SRef deref checks: 0 none, 1 null/used, 2 generation")
set_property(CACHE slot_check_level PROPERTY STRINGS 0 1 2)
option(tracy_perf "tracy" OFF)
option(optim_stats "optimization stats" OFF)
option(assert_check "Assertion Checks" ON)
# hashing every function around every pass (and every function around module
# passes) to check that passes report their changes truthfully, expensive
option(hash_checks "Hash checks of the pass change reporting (slow)" OFF)
# checks that the alias set relations and the access metadata are consistent,
# after every pass in assert builds. Switch off to save compile time
option(alias_checks "Verify alias set relations and access metadata after every pass" ON)
option(fail_on_impl "Abort when impl gets hit" ON)
if(fail_on_impl)
  add_definitions(-DIMPL_ABORT)
else()
  remove_definitions(-DIMPL_ABORT)
endif()
add_definitions(-DSLOT_CHECK_LEVEL=${slot_check_level})
if(optim_stats)
  add_definitions(-DOPTIM_STATS)
else()
  remove_definitions(-DOPTIM_STATS)
endif()
if(tracy_perf)
  link_libraries(TracyClient)
  add_definitions(-DTRACY_ENABLE)
else()
  remove_definitions(-DTRACY_ENABLE)
endif()
if(assert_check)
  add_definitions(-DASSERT_ENABLED)
else()
  remove_definitions(-DASSERT_ENABLED)
endif()
if(hash_checks)
  add_definitions(-DHASH_CHECKS_ENABLED)
else()
  remove_definitions(-DHASH_CHECKS_ENABLED)
endif()


if(alias_checks)
  add_definitions(-DALIAS_CHECKS_ENABLED)
else()
  remove_definitions(-DALIAS_CHECKS_ENABLED)
endif()

link_libraries(fmt)
# the linker is a big part of an incremental rebuild, use mold or lld when installed
if(FOPTIM_FAST_LINKER AND NOT EXISTS ${FOPTIM_FAST_LINKER})
  unset(FOPTIM_FAST_LINKER CACHE)
endif()
find_program(FOPTIM_FAST_LINKER NAMES mold ld.lld)
if(FOPTIM_FAST_LINKER)
  add_link_options(-fuse-ld=${FOPTIM_FAST_LINKER})
endif()
# add_link_options(-fsanitize=thread -fPIE -pie)

# cost model table, generated from the csv into the build directory
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(COST_TABLE_DIR ${CMAKE_BINARY_DIR}/generated/cost_model)
set(COST_TABLE_INC ${COST_TABLE_DIR}/x86_cost_tables.inc)
# one entry per microarchitecture, <MicroArch enumerator>=<csv>
# Generic has to come first, it is the fallback of the others
set(COST_MICROARCHS
    Generic=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/generic.csv
    Zen4=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/zen4.csv
    GoldenCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/goldencove.csv
    LionCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/lioncove.csv)
# cache hierarchy of the same microarchitectures
set(COST_CACHE_MICROARCHS
    cache:Generic=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/generic_cache.csv
    cache:Zen4=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/zen4_cache.csv
    cache:GoldenCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/goldencove_cache.csv
    cache:LionCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/lioncove_cache.csv)
# core parameters and tuning knobs, a profile may leave keys or the file out
set(COST_CORE_MICROARCHS
    core:Generic=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/generic_core.csv
    core:Zen4=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/zen4_core.csv
    core:GoldenCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/goldencove_core.csv
    core:LionCove=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/lioncove_core.csv
    tune:Generic=${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/generic_tune.csv)
set(COST_CSVS)
set(COST_REAL_CSVS)
foreach(entry ${COST_MICROARCHS})
  string(REGEX REPLACE "^[^=]*=" "" csv ${entry})
  if(NOT entry MATCHES "^Generic=")
    list(APPEND COST_REAL_CSVS ${csv})
  endif()
endforeach()
foreach(entry ${COST_MICROARCHS} ${COST_CACHE_MICROARCHS} ${COST_CORE_MICROARCHS})
  string(REGEX REPLACE "^[^=]*=" "" csv ${entry})
  list(APPEND COST_CSVS ${csv})
endforeach()
add_custom_command(
  OUTPUT ${COST_TABLE_INC}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${COST_TABLE_DIR}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/scripts/make_generic_profile.py
          --check ${CMAKE_SOURCE_DIR}/src/optim/cost_model/data/generic.csv ${COST_REAL_CSVS}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/scripts/gen_cost_tables.py
          ${COST_TABLE_INC} ${COST_MICROARCHS} ${COST_CACHE_MICROARCHS}
          ${COST_CORE_MICROARCHS}
  DEPENDS ${CMAKE_SOURCE_DIR}/scripts/gen_cost_tables.py
          ${CMAKE_SOURCE_DIR}/scripts/make_generic_profile.py ${COST_CSVS}
          ${CMAKE_SOURCE_DIR}/src/optim/cost_model/x86_op_class.hpp
  VERBATIM)
set_source_files_properties(./src/optim/cost_model/machine.cpp
  PROPERTIES OBJECT_DEPENDS ${COST_TABLE_INC})

add_library (foptim OBJECT
                #loading
                ./src/llvm/llir_loader.cpp
                ./src/llvm/alias_metadata.cpp
                ./src/llvm/inline_asm.cpp

                #ir
                ./src/ir/context.cpp
                ./src/ir/function.cpp
                ./src/ir/basic_block.cpp
                ./src/ir/basic_block_ref.cpp
                ./src/ir/basic_block_arg.cpp
                ./src/ir/instruction_data.cpp
                ./src/ir/instruction.cpp
                ./src/ir/global.cpp
                ./src/ir/types.cpp
                ./src/ir/value.cpp
                ./src/ir/use.cpp
                ./src/ir/attributable.cpp
                ./src/ir/constant_value.cpp
                ./src/ir/helpers.cpp
                ./src/ir/builder.cpp
                ./src/ir/interpreter/interpreter.cpp

                #optim
                ./src/optim/fir_pipeline.cpp
                ./src/mir/func_order.cpp
                ./src/optim/analysis/live_variables.cpp
                ./src/optim/analysis/loop_analysis.cpp
                ./src/optim/analysis/cfg.cpp
                ./src/optim/analysis/analysis_manager.cpp
                ./src/optim/pass_skipping.cpp
                ./src/optim/analysis/mem/alias_query.cpp
                ./src/optim/analysis/mem/basic_alias_test.cpp
                ./src/optim/analysis/mem/block_mem_access.cpp
                ./src/optim/analysis/mem/mem_access.cpp
                ./src/optim/analysis/mem/memory_ssa.cpp
                ./src/optim/analysis/mem/alias_sets.cpp
                ./src/optim/analysis/mem/alias_verify.cpp
                ./src/optim/analysis/mem/global_escape.cpp
                ./src/optim/analysis/mem/provenance.cpp
                ./src/optim/analysis/constraint_analysis.cpp
                ./src/optim/analysis/attributer/KnownBits.cpp

                #cost_model
                ./src/optim/cost_model/machine.cpp
                ./src/optim/cost_model/fir_lowering_estimate.cpp
                ./src/optim/cost_model/cost.cpp
                ./src/optim/cost_model/branch_cost.cpp
                ./src/optim/cost_model/seq_cost.cpp
                ./src/optim/cost_model/op_desc.cpp
                ./src/optim/cost_model/aggregators.cpp
                ./src/optim/func_passes/mem2reg.cpp
                ./src/optim/func_passes/loop_unroll.cpp
                ./src/optim/func_passes/flag_annotator.cpp
                ./src/optim/func_passes/narrow_ints.cpp
                ./src/optim/func_passes/widen_accum.cpp
                ./src/optim/func_passes/widen_iv.cpp
                ./src/optim/func_passes/split_cond_branch.cpp
                ./src/optim/func_passes/loop_hoist.cpp
                ./src/optim/func_passes/loop_unswitch.cpp
                ./src/optim/func_passes/loop_rotate.cpp
                ./src/optim/func_passes/vectorizer/vectorizer.cpp
                ./src/optim/func_passes/vectorizer/recipes.cpp
                ./src/optim/func_passes/vectorizer/bundle.cpp
                ./src/optim/func_passes/vectorizer/seeds.cpp
                ./src/optim/func_passes/vectorizer/loop_plan.cpp
                ./src/optim/func_passes/vectorizer/loop_skeleton.cpp
                ./src/optim/func_passes/vectorizer/region.cpp
                ./src/optim/func_passes/simplify_cfg.cpp
                ./src/optim/func_passes/dse.cpp
                ./src/optim/func_passes/intrin_simplify.cpp
                ./src/optim/func_passes/intrin_expand.cpp
                ./src/optim/func_passes/switch_lower.cpp
                ./src/optim/func_passes/lut_match.cpp
                ./src/optim/func_passes/intrin_conv.cpp
                ./src/optim/func_passes/inst_simplify.cpp
                ./src/optim/func_passes/inst_fold.cpp
                ./src/optim/func_passes/lvn.cpp
                ./src/optim/func_passes/sccp.cpp
                ./src/optim/func_passes/stack_known_bits.cpp
                ./src/optim/func_passes/simple_vectorize.cpp
                ./src/optim/func_passes/inst_simplify/simplify_binary.cpp
                ./src/optim/func_passes/inst_simplify/simplify_icmp.cpp
                ./src/optim/func_passes/inst_simplify/simplify_fcmp.cpp
                ./src/optim/module_passes/function_dedup.cpp
                ./src/optim/module_passes/arg_promotion.cpp
                ./src/optim/module_passes/IPCP.cpp
                ./src/optim/helper/inline.cpp
                ./src/optim/helper/arg_gain.cpp
                ./src/optim/helper/region_extractor.cpp
                ./src/optim/module_passes/partial_inline_split.cpp
                ./src/optim/module_passes/legalize_ints.cpp
                ./src/optim/module_passes/global_sora.cpp
                ./src/optim/helper/scev_expander.cpp
                ./src/optim/helper/WFVector.cpp
                ./src/optim/helper/helper.cpp
                ./src/optim/helper/switch_slots.cpp
                ./src/optim/helper/bit_windows.cpp

                #mir
                ./src/mir/instr.cpp
                ./src/mir/reg_alloc.cpp
                ./src/mir/matcher.cpp
                ./src/mir/matcher_patterns.cpp
                ./src/mir/matcher_helpers.cpp
                ./src/mir/matcher_const_div.cpp
                ./src/mir/analysis/live_variables.cpp
                ./src/mir/optim/mir_pipeline.cpp
                ./src/mir/optim/reg_alloc.cpp
                ./src/mir/optim/lvn.cpp
                ./src/mir/optim/hoist_remat.cpp
                ./src/mir/optim/dce.cpp
                ./src/mir/optim/stack_slot_coalesce.cpp
                ./src/mir/optim/calling_conv.cpp
                ./src/mir/optim/bb_reordering.cpp
                ./src/mir/optim/inst_simplify.cpp
                ./src/mir/optim/legalization.cpp
                ./src/mir/optim/register_joining.cpp

                #codegen
                ./src/x86_codegen/backend3.cpp
                ./src/x86_codegen/backend3_instr_gen.cpp
                ./src/x86_codegen/backend3_print.cpp
                ./src/x86_codegen/att_assembler.cpp
                ./src/x86_codegen/inline_asm_emit.cpp

                #utils
                ./src/utils/job_system.cpp
                ./src/utils/arena.cpp
                ./src/utils/APInt.cpp

               )

target_compile_options(foptim PRIVATE -fno-exceptions)
target_include_directories(foptim PUBLIC ./src/)
target_include_directories(foptim PRIVATE ${COST_TABLE_DIR})
target_include_directories(foptim SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
target_link_libraries(foptim PUBLIC ${llvm_libs} Threads::Threads unordered_dense::unordered_dense)


###############################################
#zydis assembling libary
add_library(zydis STATIC ./src/third_party/Zydis.c)
target_include_directories(zydis PUBLIC ./src/)
target_compile_options(zydis PRIVATE -w)
target_link_libraries(foptim PUBLIC zydis)




set(FOPTIM_PCH
  <fmt/base.h> <fmt/core.h> <fmt/format.h> <fmt/color.h>
  <ankerl/unordered_dense.h>
  <algorithm> <vector> <string> <string_view> <optional> <span> <ranges>
  <memory> <functional> <unordered_map> <deque> <atomic> <mutex>
  <type_traits> <limits> <bit> <cstring> <cstdint>)
target_precompile_headers(foptim PRIVATE ${FOPTIM_PCH})

###############################################
#foptim unit test
add_executable (foptim_unit_test
                ./src/test/test_main.cpp
                ./src/config/compiler_config.cpp
               )
target_compile_options(foptim_unit_test PRIVATE -fno-exceptions)
# the toml parser needs exceptions
set_source_files_properties(./src/config/compiler_config.cpp PROPERTIES COMPILE_OPTIONS -fexceptions SKIP_PRECOMPILE_HEADERS ON)
target_link_libraries(foptim_unit_test PRIVATE foptim gtest)
target_include_directories(foptim_unit_test PRIVATE ./src/)


################################################
#foptim main
add_executable (foptim_main
                ./src/main.cpp
                #arg parsing
                ./src/arg_parsing/parser.cpp
                #config parsing
                ./src/config/compiler_config.cpp
               )

target_link_libraries(foptim_main PRIVATE foptim)
target_include_directories(foptim_main PRIVATE ./src/)



target_precompile_headers(foptim_unit_test REUSE_FROM foptim)
target_precompile_headers(foptim_main PRIVATE ${FOPTIM_PCH})

###############################################
#foptim lit test
set_property(GLOBAL PROPERTY GLOBAL_LIT_TARGETS)
set_property(GLOBAL PROPERTY GLOBAL_LIT_DIRS)
function(add_my_lit_suite target_name test_dir dependency_target)
    add_custom_target(${target_name}
        COMMAND lit "${test_dir}" -v
        DEPENDS ${dependency_target}
        COMMENT "Running lit test suite: ${target_name}"
        USES_TERMINAL
    )   
    set_property(GLOBAL APPEND PROPERTY GLOBAL_LIT_TARGETS ${target_name})
    set_property(GLOBAL APPEND PROPERTY GLOBAL_LIT_DIRS "${test_dir}")
endfunction()
add_subdirectory(test)
get_property(ALL_LIT_TESTS GLOBAL PROPERTY GLOBAL_LIT_TARGETS)
get_property(ALL_LIT_DIRS GLOBAL PROPERTY GLOBAL_LIT_DIRS)
add_custom_target(check-unit
    COMMAND foptim_unit_test
    DEPENDS foptim_unit_test
    COMMENT "Running unit tests"
    USES_TERMINAL
)
add_custom_target(check-all
    COMMAND lit ${ALL_LIT_DIRS} -v
    DEPENDS foptim_unit_test foptim_main
    COMMENT "Running all registered test suites..."
    USES_TERMINAL
)
