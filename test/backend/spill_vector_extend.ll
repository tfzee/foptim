; A vector extension whose source is spilled reads the slot with its lane type (the slot
; lowering used to type every 16 byte slot access as f64x2, which has no extension form).
; Handwritten, the check is on the encoding.
; RUN: %foffcc %s %t.o
; RUN: llvm-objdump -d --no-show-raw-insn -M intel %t.o | FileCheck %s --check-prefix=ASM

define void @spill_ext(ptr %p, ptr %out) {
; ASM-LABEL: <spill_ext>:
; ASM: vpmovsxwd ymm{{[0-9]+}}, xmmword ptr [rbp - {{[0-9a-fx]+}}]
  %q0 = getelementptr <8 x i16>, ptr %p, i64 0
  %v0 = load <8 x i16>, ptr %q0
  %q1 = getelementptr <8 x i16>, ptr %p, i64 1
  %v1 = load <8 x i16>, ptr %q1
  %q2 = getelementptr <8 x i16>, ptr %p, i64 2
  %v2 = load <8 x i16>, ptr %q2
  %q3 = getelementptr <8 x i16>, ptr %p, i64 3
  %v3 = load <8 x i16>, ptr %q3
  %q4 = getelementptr <8 x i16>, ptr %p, i64 4
  %v4 = load <8 x i16>, ptr %q4
  %q5 = getelementptr <8 x i16>, ptr %p, i64 5
  %v5 = load <8 x i16>, ptr %q5
  %q6 = getelementptr <8 x i16>, ptr %p, i64 6
  %v6 = load <8 x i16>, ptr %q6
  %q7 = getelementptr <8 x i16>, ptr %p, i64 7
  %v7 = load <8 x i16>, ptr %q7
  %q8 = getelementptr <8 x i16>, ptr %p, i64 8
  %v8 = load <8 x i16>, ptr %q8
  %q9 = getelementptr <8 x i16>, ptr %p, i64 9
  %v9 = load <8 x i16>, ptr %q9
  %q10 = getelementptr <8 x i16>, ptr %p, i64 10
  %v10 = load <8 x i16>, ptr %q10
  %q11 = getelementptr <8 x i16>, ptr %p, i64 11
  %v11 = load <8 x i16>, ptr %q11
  %q12 = getelementptr <8 x i16>, ptr %p, i64 12
  %v12 = load <8 x i16>, ptr %q12
  %q13 = getelementptr <8 x i16>, ptr %p, i64 13
  %v13 = load <8 x i16>, ptr %q13
  %q14 = getelementptr <8 x i16>, ptr %p, i64 14
  %v14 = load <8 x i16>, ptr %q14
  %q15 = getelementptr <8 x i16>, ptr %p, i64 15
  %v15 = load <8 x i16>, ptr %q15
  %q16 = getelementptr <8 x i16>, ptr %p, i64 16
  %v16 = load <8 x i16>, ptr %q16
  %q17 = getelementptr <8 x i16>, ptr %p, i64 17
  %v17 = load <8 x i16>, ptr %q17
  %q18 = getelementptr <8 x i16>, ptr %p, i64 18
  %v18 = load <8 x i16>, ptr %q18
  %q19 = getelementptr <8 x i16>, ptr %p, i64 19
  %v19 = load <8 x i16>, ptr %q19
  %acc0 = add <8 x i16> %v0, %v1
  %acc1 = add <8 x i16> %acc0, %v2
  %acc2 = add <8 x i16> %acc1, %v3
  %acc3 = add <8 x i16> %acc2, %v4
  %acc4 = add <8 x i16> %acc3, %v5
  %acc5 = add <8 x i16> %acc4, %v6
  %acc6 = add <8 x i16> %acc5, %v7
  %acc7 = add <8 x i16> %acc6, %v8
  %acc8 = add <8 x i16> %acc7, %v9
  %acc9 = add <8 x i16> %acc8, %v10
  %acc10 = add <8 x i16> %acc9, %v11
  %acc11 = add <8 x i16> %acc10, %v12
  %acc12 = add <8 x i16> %acc11, %v13
  %acc13 = add <8 x i16> %acc12, %v14
  %acc14 = add <8 x i16> %acc13, %v15
  %acc15 = add <8 x i16> %acc14, %v16
  %acc16 = add <8 x i16> %acc15, %v17
  %acc17 = add <8 x i16> %acc16, %v18
  %acc18 = add <8 x i16> %acc17, %v19
  store <8 x i16> %acc18, ptr %out
  %e0 = sext <8 x i16> %v0 to <8 x i32>
  %o0 = getelementptr <8 x i32>, ptr %out, i64 1
  store <8 x i32> %e0, ptr %o0
  %e1 = sext <8 x i16> %v1 to <8 x i32>
  %o1 = getelementptr <8 x i32>, ptr %out, i64 2
  store <8 x i32> %e1, ptr %o1
  %e2 = sext <8 x i16> %v2 to <8 x i32>
  %o2 = getelementptr <8 x i32>, ptr %out, i64 3
  store <8 x i32> %e2, ptr %o2
  %e3 = sext <8 x i16> %v3 to <8 x i32>
  %o3 = getelementptr <8 x i32>, ptr %out, i64 4
  store <8 x i32> %e3, ptr %o3
  %e4 = sext <8 x i16> %v4 to <8 x i32>
  %o4 = getelementptr <8 x i32>, ptr %out, i64 5
  store <8 x i32> %e4, ptr %o4
  %e5 = sext <8 x i16> %v5 to <8 x i32>
  %o5 = getelementptr <8 x i32>, ptr %out, i64 6
  store <8 x i32> %e5, ptr %o5
  %e6 = sext <8 x i16> %v6 to <8 x i32>
  %o6 = getelementptr <8 x i32>, ptr %out, i64 7
  store <8 x i32> %e6, ptr %o6
  %e7 = sext <8 x i16> %v7 to <8 x i32>
  %o7 = getelementptr <8 x i32>, ptr %out, i64 8
  store <8 x i32> %e7, ptr %o7
  %e8 = sext <8 x i16> %v8 to <8 x i32>
  %o8 = getelementptr <8 x i32>, ptr %out, i64 9
  store <8 x i32> %e8, ptr %o8
  %e9 = sext <8 x i16> %v9 to <8 x i32>
  %o9 = getelementptr <8 x i32>, ptr %out, i64 10
  store <8 x i32> %e9, ptr %o9
  %e10 = sext <8 x i16> %v10 to <8 x i32>
  %o10 = getelementptr <8 x i32>, ptr %out, i64 11
  store <8 x i32> %e10, ptr %o10
  %e11 = sext <8 x i16> %v11 to <8 x i32>
  %o11 = getelementptr <8 x i32>, ptr %out, i64 12
  store <8 x i32> %e11, ptr %o11
  %e12 = sext <8 x i16> %v12 to <8 x i32>
  %o12 = getelementptr <8 x i32>, ptr %out, i64 13
  store <8 x i32> %e12, ptr %o12
  %e13 = sext <8 x i16> %v13 to <8 x i32>
  %o13 = getelementptr <8 x i32>, ptr %out, i64 14
  store <8 x i32> %e13, ptr %o13
  %e14 = sext <8 x i16> %v14 to <8 x i32>
  %o14 = getelementptr <8 x i32>, ptr %out, i64 15
  store <8 x i32> %e14, ptr %o14
  %e15 = sext <8 x i16> %v15 to <8 x i32>
  %o15 = getelementptr <8 x i32>, ptr %out, i64 16
  store <8 x i32> %e15, ptr %o15
  %e16 = sext <8 x i16> %v16 to <8 x i32>
  %o16 = getelementptr <8 x i32>, ptr %out, i64 17
  store <8 x i32> %e16, ptr %o16
  %e17 = sext <8 x i16> %v17 to <8 x i32>
  %o17 = getelementptr <8 x i32>, ptr %out, i64 18
  store <8 x i32> %e17, ptr %o17
  %e18 = sext <8 x i16> %v18 to <8 x i32>
  %o18 = getelementptr <8 x i32>, ptr %out, i64 19
  store <8 x i32> %e18, ptr %o18
  %e19 = sext <8 x i16> %v19 to <8 x i32>
  %o19 = getelementptr <8 x i32>, ptr %out, i64 20
  store <8 x i32> %e19, ptr %o19
  ret void
}
