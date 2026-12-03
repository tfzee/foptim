; itrunc into a register yields a zero extended value, it is one movzx and not a partial
; mov followed by an and of the upper bits. Handwritten, the MIR does not show the encoding.
; RUN: %foffcc %s %t.o
; RUN: llvm-objdump -d --no-show-raw-insn -M intel %t.o | FileCheck %s --check-prefix=ASM

define i32 @t16(i64 %x, i64 %y) {
; ASM-LABEL: <t16>:
; ASM: movzx eax, di
; ASM-NEXT: movzx ecx, si
  %a = trunc i64 %x to i16
  %b = trunc i64 %y to i16
  %c = sub i16 %a, %b
  %d = zext i16 %c to i32
  ret i32 %d
}

define i32 @t8(i64 %x, i64 %y) {
; ASM-LABEL: <t8>:
; ASM: movzx eax, dil
; ASM-NEXT: movzx ecx, sil
  %a = trunc i64 %x to i8
  %b = trunc i64 %y to i8
  %c = sub i8 %a, %b
  %d = zext i8 %c to i32
  ret i32 %d
}
