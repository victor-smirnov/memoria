// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Fiber context switch for x86-64, System V ABI.
//
// void memoria_fibers_switch(void** save_sp, void* load_sp);
//
// Saves the callee-saved state of the caller on its own stack, stores the
// stack pointer in *save_sp, switches to load_sp and restores the state found
// there. The frame, from the saved stack pointer upwards:
//
//   +0   x87 control word (2 bytes)
//   +8   MXCSR (4 bytes)
//   +16  r15, r14, r13, r12, rbx, rbp
//   +64  return address
//
// A new fiber's frame (see prepare_frame() in scheduler.cpp) has the fiber's
// control block in r12 and memoria_fibers_trampoline as the return address.

#if defined(__x86_64__)

    .text

    .globl  memoria_fibers_switch
    .type   memoria_fibers_switch, @function
    .p2align 4
memoria_fibers_switch:
    .cfi_startproc
    pushq   %rbp
    .cfi_adjust_cfa_offset 8
    pushq   %rbx
    .cfi_adjust_cfa_offset 8
    pushq   %r12
    .cfi_adjust_cfa_offset 8
    pushq   %r13
    .cfi_adjust_cfa_offset 8
    pushq   %r14
    .cfi_adjust_cfa_offset 8
    pushq   %r15
    .cfi_adjust_cfa_offset 8
    subq    $16, %rsp
    .cfi_adjust_cfa_offset 16
    stmxcsr 8(%rsp)
    fnstcw  (%rsp)

    movq    %rsp, (%rdi)
    movq    %rsi, %rsp

    ldmxcsr 8(%rsp)
    fldcw   (%rsp)
    addq    $16, %rsp
    .cfi_adjust_cfa_offset -16
    popq    %r15
    .cfi_adjust_cfa_offset -8
    popq    %r14
    .cfi_adjust_cfa_offset -8
    popq    %r13
    .cfi_adjust_cfa_offset -8
    popq    %r12
    .cfi_adjust_cfa_offset -8
    popq    %rbx
    .cfi_adjust_cfa_offset -8
    popq    %rbp
    .cfi_adjust_cfa_offset -8
    ret
    .cfi_endproc
    .size   memoria_fibers_switch, .-memoria_fibers_switch


// The first switch into a fiber returns here, with the stack pointer 16-byte
// aligned. The return address is marked undefined so that unwinders and
// debuggers stop at the fiber's first frame.
    .globl  memoria_fibers_trampoline
    .type   memoria_fibers_trampoline, @function
    .p2align 4
memoria_fibers_trampoline:
    .cfi_startproc
    .cfi_undefined rip
    movq    %r12, %rdi
    call    memoria_fibers_entry@PLT
    ud2
    .cfi_endproc
    .size   memoria_fibers_trampoline, .-memoria_fibers_trampoline

#endif

    .section .note.GNU-stack, "", @progbits
