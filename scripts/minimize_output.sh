#!/usr/bin/env bash

SHOW_TIMINGS=0
for arg in "$@"; do
    if [[ "$arg" == "--time" || "$arg" == "-t" ]]; then
        SHOW_TIMINGS=1
        break
    fi
done

time_clang=""
time_foptim=""

print_timings() {
    if [[ "$SHOW_TIMINGS" == "1" ]]; then
        echo "--- Timings ---"
        [[ -n "$time_clang" ]] && echo "clang took ${time_clang} sec"
        [[ -n "$time_foptim" ]] && echo "foptim took ${time_foptim} sec"
    fi
}
trap print_timings EXIT

time_cmd() {
    local var_name=$1
    shift
    if [[ "$SHOW_TIMINGS" == "1" ]]; then
        local start=$(date +%s.%3N)
        "$@"
        local ret=$?
        local end=$(date +%s.%3N)
        local elapsed=$(awk "BEGIN {printf \"%.3f\", $end - $start}")
        eval "$var_name=\$elapsed"
        return $ret
    else
        "$@"
        return $?
    fi
}


TEST_FOLDER="$HOME/programming/foptim_test"
FOLDER="$HOME/programming/foptim"
BUILD_DIR="$FOLDER/build"
TEST_FILE="$BUILD_DIR/min.cpp"
LL_FILE="$BUILD_DIR/min.ll"
OBJ_FILE="$BUILD_DIR/min.o"
OUT_FILE="$BUILD_DIR/min.out"
GCC_FILE="$BUILD_DIR/clang_min.out"
CLANG_FILE="$BUILD_DIR/gcc_min.out"
FOPTIM="$BUILD_DIR/foptim_main"
FLAGS="-U__SIZEOF_INT128__ -std=c++26 -fno-stack-protector"
TEST_LINKDIR="-I$TEST_FOLDER/src/CppPerformanceBenchmarks/ -I$TEST_FOLDER/src/embench/"
COMPILE_OPTIM="-fno-exceptions -O3 -mllvm -disable-llvm-optzns -fno-stack-protector"

UNINTERESTING=1  # cvise discards these
INTERESTING=0    # cvise keeps these

clang++ $COMPILE_OPTIM $FLAGS $TEST_LINKDIR "$TEST_FILE" -o "$LL_FILE" -S -emit-llvm \
  || exit $UNINTERESTING

clang++ -static-libstdc++ -O3 $FLAGS $TEST_LINKDIR "$TEST_FILE" \
  -Werror=return-type -Werror=uninitialized -Wall -Wextra \
  -o "$CLANG_FILE" 2>/dev/null || exit $UNINTERESTING

g++ -static-libstdc++ -O0 $FLAGS $TEST_LINKDIR "$TEST_FILE" \
  -Werror=return-type -Werror=uninitialized -Wall -Wextra \
  -o "$GCC_FILE" 2>/dev/null || exit $UNINTERESTING


echo "CompileClang"
time_cmd time_clang clang++ -O3 $FLAGS "$LL_FILE" -c -o /dev/null 2>/dev/null 

# clang++ -static-libstdc++ -O3 $flags $test_linkdir "$test_file" \
#   -Werror=return-type -Werror=uninitialized -Wall -Wextra \
#   -emit-llvm -S -o -


echo "COMPILE"
time_cmd time_foptim timeout 30s $FOPTIM --cconffile "$FOLDER/src/testconf.toml" "$LL_FILE" "$OBJ_FILE" \
  || exit $INTERESTING

echo "LINK"
clang++ "$OBJ_FILE" -o "$OUT_FILE" -static-libstdc++ \
  || exit $UNINTERESTING


echo "M"
echo "C"
echo "G"
OUT_got=$(timeout 30s "$OUT_FILE" 2>&1); stats_got=$?
OUT_exp=$($CLANG_FILE 2>&1);  stats_exp=$?
OUT_exp2=$($GCC_FILE 2>&1);   stats_exp2=$?

echo $OUT_got
echo $stats_got
echo $OUT_exp
echo $stats_exp
echo $OUT_exp2
echo $stats_exp2

if [[ "$stats_exp" != "$stats_exp2" ]] || [[ "$OUT_exp" != "$OUT_exp2" ]]; then
  echo "Fail1"
  exit $UNINTERESTING
fi

# if [[ "$stats_exp" != "0" ]] || [[ "$OUT_exp" != "33.000000" ]]; then
if [[ "$stats_exp" != "0" ]]; then
  echo "Fail2"
  exit $UNINTERESTING
fi
  
if [[ "$stats_got" != "$stats_exp" ]] || [[ "$OUT_got" != "$OUT_exp" ]]; then
  echo "Good"
  exit $INTERESTING
fi

echo "Boring"
exit $UNINTERESTING
