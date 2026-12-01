; A <2 x double> broadcast must stay a 128 bit instruction. vbroadcastsd has no
; xmm form, encoding it as the ymm one left dirty uppers that the vzeroupper
; placement does not know about (legacy SSE code in libc is slow afterwards on
; some Intel cores).
; RUN: %foffcc %s %t.o
; RUN: llvm-objdump -d --no-show-raw-insn -M intel %t.o | FileCheck %s --check-prefix=ASM
; RUN: llvm-objdump -d --no-show-raw-insn -M intel %t.o | not grep -E 'ymm|vbroadcastsd'

define void @splat_mem(ptr noalias %p, ptr noalias %x, ptr noalias %c) {
; ASM-LABEL: <splat_mem>:
; ASM: vmovddup xmm0, qword ptr [rdx]
  %cv = load double, ptr %c, align 8
  %x1 = getelementptr inbounds i8, ptr %x, i64 8
  %a = load double, ptr %x, align 8
  %b = load double, ptr %x1, align 8
  %m0 = fmul double %a, %cv
  %m1 = fmul double %b, %cv
  %p1 = getelementptr inbounds i8, ptr %p, i64 8
  store double %m0, ptr %p, align 8
  store double %m1, ptr %p1, align 8
  ret void
}
