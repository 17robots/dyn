// Bare-metal x86-64 runtime for x86_64-none: ring 0, no operating system.
// There is no start runtime (a board's runtime is always "none"): the image
// starts at the board's entry, and the console, exit and panic go through
// the dyn_hook_* symbols, weak defaults here (docs/guide/bare-metal.md,
// "Runtime none"). Nothing here touches FP or SSE registers.
.text
.global dyn_console_write
dyn_console_write:
    jmp dyn_hook_console_write
.weak dyn_hook_console_write
dyn_hook_console_write:
    ret
// dyn_exit(status): after a panic (101) or a stack overflow (104). The
// default halts with interrupts off.
.global dyn_exit
dyn_exit:
    sub $8, %rsp
    call dyn_hook_exit
.Lhalt:
    cli
    hlt
    jmp .Lhalt
.weak dyn_hook_exit
dyn_hook_exit:
    jmp .Lhalt
// dyn_hook_panic(message, size): the default writes the message and, in
// debug builds, the stack trace to the console, then exits with 101.
.weak dyn_hook_panic
dyn_hook_panic:
    sub $8, %rsp
    test %rsi, %rsi
    jz .Lpanic_trace
    call dyn_console_write
    lea .Lnewline(%rip), %rdi
    mov $1, %esi
    call dyn_console_write
.Lpanic_trace:
#ifndef DYN_RELEASE
    call dyn_trace_dump
#endif
    mov $101, %edi
    call dyn_exit
// dyn_panic(message, size): capture the trace from the caller, run the panic
// handler, then the hook.
.global dyn_panic
dyn_panic:
    mov (%rsp), %rax
    push %rdi
    push %rsi
    sub $8, %rsp
    mov %rax, %rdi
    mov %rbp, %rsi
    call dyn_trace_capture
    mov 16(%rsp), %rdi
    mov 8(%rsp), %rsi
    call dyn_unwind_begin
    mov 16(%rsp), %rdi
    mov 8(%rsp), %rsi
    call dyn_hook_panic
    mov $101, %edi
    call dyn_exit
// A stack overflow reports on the board's stack and exits with 104.
.global dyn_stack_overflow
dyn_stack_overflow:
    mov .Lstack_top(%rip), %rsp
    lea .Lstack_overflow(%rip), %rdi
    mov $15, %esi
    call dyn_console_write
    mov $104, %edi
    call dyn_exit
// Arena backing: [dyn_memory_start(), dyn_memory_end()), the board's heap.
// The bounds are absolute: a heap in another region may be out of reach of
// a 32-bit PC-relative displacement.
.global dyn_memory_start
dyn_memory_start:
    mov .Lheap_start(%rip), %rax
    ret
.global dyn_memory_end
dyn_memory_end:
    mov .Lheap_end(%rip), %rax
    ret
.section .rodata
.p2align 3
.Lheap_start: .quad __dyn_heap_start
.Lheap_end: .quad __dyn_heap_end
.Lstack_top: .quad __dyn_stack_top
.Lnewline: .byte 10
.Lstack_overflow: .ascii "stack overflow\n"

// Interrupt and exception entry for core/arch/x86_64: dyn_x86_64_isr_table
// holds the address of a stub for each of the 256 vectors, for the IDT's
// gates. A stub pushes 0 for vectors without an error code, then the vector,
// and the common part saves every integer register so the stack holds an
// InterruptFrame (rax lowest), calls dyn_hook_interrupt(frame) with the
// stack 16-byte aligned, restores the frame (which the hook may have
// rewritten), drops the vector and error code and returns with iretq. No FP
// or SSE state is saved: x86_64-none code uses none.
.macro isr_plain vector
dyn_x86_64_isr_\vector:
    push $0
    push $\vector
    jmp .Lisr_common
.endm
.macro isr_error vector
dyn_x86_64_isr_\vector:
    push $\vector
    jmp .Lisr_common
.endm
.section .text.dyn_isr
    isr_plain 0
    isr_plain 1
    isr_plain 2
    isr_plain 3
    isr_plain 4
    isr_plain 5
    isr_plain 6
    isr_plain 7
    isr_error 8
    isr_plain 9
    isr_error 10
    isr_error 11
    isr_error 12
    isr_error 13
    isr_error 14
    isr_plain 15
    isr_plain 16
    isr_error 17
    isr_plain 18
    isr_plain 19
    isr_plain 20
    isr_error 21
    isr_plain 22
    isr_plain 23
    isr_plain 24
    isr_plain 25
    isr_plain 26
    isr_plain 27
    isr_plain 28
    isr_error 29
    isr_error 30
    isr_plain 31
    isr_plain 32
    isr_plain 33
    isr_plain 34
    isr_plain 35
    isr_plain 36
    isr_plain 37
    isr_plain 38
    isr_plain 39
    isr_plain 40
    isr_plain 41
    isr_plain 42
    isr_plain 43
    isr_plain 44
    isr_plain 45
    isr_plain 46
    isr_plain 47
    isr_plain 48
    isr_plain 49
    isr_plain 50
    isr_plain 51
    isr_plain 52
    isr_plain 53
    isr_plain 54
    isr_plain 55
    isr_plain 56
    isr_plain 57
    isr_plain 58
    isr_plain 59
    isr_plain 60
    isr_plain 61
    isr_plain 62
    isr_plain 63
    isr_plain 64
    isr_plain 65
    isr_plain 66
    isr_plain 67
    isr_plain 68
    isr_plain 69
    isr_plain 70
    isr_plain 71
    isr_plain 72
    isr_plain 73
    isr_plain 74
    isr_plain 75
    isr_plain 76
    isr_plain 77
    isr_plain 78
    isr_plain 79
    isr_plain 80
    isr_plain 81
    isr_plain 82
    isr_plain 83
    isr_plain 84
    isr_plain 85
    isr_plain 86
    isr_plain 87
    isr_plain 88
    isr_plain 89
    isr_plain 90
    isr_plain 91
    isr_plain 92
    isr_plain 93
    isr_plain 94
    isr_plain 95
    isr_plain 96
    isr_plain 97
    isr_plain 98
    isr_plain 99
    isr_plain 100
    isr_plain 101
    isr_plain 102
    isr_plain 103
    isr_plain 104
    isr_plain 105
    isr_plain 106
    isr_plain 107
    isr_plain 108
    isr_plain 109
    isr_plain 110
    isr_plain 111
    isr_plain 112
    isr_plain 113
    isr_plain 114
    isr_plain 115
    isr_plain 116
    isr_plain 117
    isr_plain 118
    isr_plain 119
    isr_plain 120
    isr_plain 121
    isr_plain 122
    isr_plain 123
    isr_plain 124
    isr_plain 125
    isr_plain 126
    isr_plain 127
    isr_plain 128
    isr_plain 129
    isr_plain 130
    isr_plain 131
    isr_plain 132
    isr_plain 133
    isr_plain 134
    isr_plain 135
    isr_plain 136
    isr_plain 137
    isr_plain 138
    isr_plain 139
    isr_plain 140
    isr_plain 141
    isr_plain 142
    isr_plain 143
    isr_plain 144
    isr_plain 145
    isr_plain 146
    isr_plain 147
    isr_plain 148
    isr_plain 149
    isr_plain 150
    isr_plain 151
    isr_plain 152
    isr_plain 153
    isr_plain 154
    isr_plain 155
    isr_plain 156
    isr_plain 157
    isr_plain 158
    isr_plain 159
    isr_plain 160
    isr_plain 161
    isr_plain 162
    isr_plain 163
    isr_plain 164
    isr_plain 165
    isr_plain 166
    isr_plain 167
    isr_plain 168
    isr_plain 169
    isr_plain 170
    isr_plain 171
    isr_plain 172
    isr_plain 173
    isr_plain 174
    isr_plain 175
    isr_plain 176
    isr_plain 177
    isr_plain 178
    isr_plain 179
    isr_plain 180
    isr_plain 181
    isr_plain 182
    isr_plain 183
    isr_plain 184
    isr_plain 185
    isr_plain 186
    isr_plain 187
    isr_plain 188
    isr_plain 189
    isr_plain 190
    isr_plain 191
    isr_plain 192
    isr_plain 193
    isr_plain 194
    isr_plain 195
    isr_plain 196
    isr_plain 197
    isr_plain 198
    isr_plain 199
    isr_plain 200
    isr_plain 201
    isr_plain 202
    isr_plain 203
    isr_plain 204
    isr_plain 205
    isr_plain 206
    isr_plain 207
    isr_plain 208
    isr_plain 209
    isr_plain 210
    isr_plain 211
    isr_plain 212
    isr_plain 213
    isr_plain 214
    isr_plain 215
    isr_plain 216
    isr_plain 217
    isr_plain 218
    isr_plain 219
    isr_plain 220
    isr_plain 221
    isr_plain 222
    isr_plain 223
    isr_plain 224
    isr_plain 225
    isr_plain 226
    isr_plain 227
    isr_plain 228
    isr_plain 229
    isr_plain 230
    isr_plain 231
    isr_plain 232
    isr_plain 233
    isr_plain 234
    isr_plain 235
    isr_plain 236
    isr_plain 237
    isr_plain 238
    isr_plain 239
    isr_plain 240
    isr_plain 241
    isr_plain 242
    isr_plain 243
    isr_plain 244
    isr_plain 245
    isr_plain 246
    isr_plain 247
    isr_plain 248
    isr_plain 249
    isr_plain 250
    isr_plain 251
    isr_plain 252
    isr_plain 253
    isr_plain 254
    isr_plain 255
.Lisr_common:
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rbx
    push %rax
    mov %rsp, %rdi
    cld
    call dyn_hook_interrupt
    pop %rax
    pop %rbx
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rbp
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    add $16, %rsp
    iretq
// The default hook: an unexpected interrupt is fatal (status 102).
.weak dyn_hook_interrupt
dyn_hook_interrupt:
    lea .Linterrupt_unexpected(%rip), %rdi
    mov $21, %esi
    call dyn_console_write
    mov $102, %edi
    call dyn_exit
.section .rodata.dyn_isr
.p2align 3
.global dyn_x86_64_isr_table
dyn_x86_64_isr_table:
    .quad dyn_x86_64_isr_0
    .quad dyn_x86_64_isr_1
    .quad dyn_x86_64_isr_2
    .quad dyn_x86_64_isr_3
    .quad dyn_x86_64_isr_4
    .quad dyn_x86_64_isr_5
    .quad dyn_x86_64_isr_6
    .quad dyn_x86_64_isr_7
    .quad dyn_x86_64_isr_8
    .quad dyn_x86_64_isr_9
    .quad dyn_x86_64_isr_10
    .quad dyn_x86_64_isr_11
    .quad dyn_x86_64_isr_12
    .quad dyn_x86_64_isr_13
    .quad dyn_x86_64_isr_14
    .quad dyn_x86_64_isr_15
    .quad dyn_x86_64_isr_16
    .quad dyn_x86_64_isr_17
    .quad dyn_x86_64_isr_18
    .quad dyn_x86_64_isr_19
    .quad dyn_x86_64_isr_20
    .quad dyn_x86_64_isr_21
    .quad dyn_x86_64_isr_22
    .quad dyn_x86_64_isr_23
    .quad dyn_x86_64_isr_24
    .quad dyn_x86_64_isr_25
    .quad dyn_x86_64_isr_26
    .quad dyn_x86_64_isr_27
    .quad dyn_x86_64_isr_28
    .quad dyn_x86_64_isr_29
    .quad dyn_x86_64_isr_30
    .quad dyn_x86_64_isr_31
    .quad dyn_x86_64_isr_32
    .quad dyn_x86_64_isr_33
    .quad dyn_x86_64_isr_34
    .quad dyn_x86_64_isr_35
    .quad dyn_x86_64_isr_36
    .quad dyn_x86_64_isr_37
    .quad dyn_x86_64_isr_38
    .quad dyn_x86_64_isr_39
    .quad dyn_x86_64_isr_40
    .quad dyn_x86_64_isr_41
    .quad dyn_x86_64_isr_42
    .quad dyn_x86_64_isr_43
    .quad dyn_x86_64_isr_44
    .quad dyn_x86_64_isr_45
    .quad dyn_x86_64_isr_46
    .quad dyn_x86_64_isr_47
    .quad dyn_x86_64_isr_48
    .quad dyn_x86_64_isr_49
    .quad dyn_x86_64_isr_50
    .quad dyn_x86_64_isr_51
    .quad dyn_x86_64_isr_52
    .quad dyn_x86_64_isr_53
    .quad dyn_x86_64_isr_54
    .quad dyn_x86_64_isr_55
    .quad dyn_x86_64_isr_56
    .quad dyn_x86_64_isr_57
    .quad dyn_x86_64_isr_58
    .quad dyn_x86_64_isr_59
    .quad dyn_x86_64_isr_60
    .quad dyn_x86_64_isr_61
    .quad dyn_x86_64_isr_62
    .quad dyn_x86_64_isr_63
    .quad dyn_x86_64_isr_64
    .quad dyn_x86_64_isr_65
    .quad dyn_x86_64_isr_66
    .quad dyn_x86_64_isr_67
    .quad dyn_x86_64_isr_68
    .quad dyn_x86_64_isr_69
    .quad dyn_x86_64_isr_70
    .quad dyn_x86_64_isr_71
    .quad dyn_x86_64_isr_72
    .quad dyn_x86_64_isr_73
    .quad dyn_x86_64_isr_74
    .quad dyn_x86_64_isr_75
    .quad dyn_x86_64_isr_76
    .quad dyn_x86_64_isr_77
    .quad dyn_x86_64_isr_78
    .quad dyn_x86_64_isr_79
    .quad dyn_x86_64_isr_80
    .quad dyn_x86_64_isr_81
    .quad dyn_x86_64_isr_82
    .quad dyn_x86_64_isr_83
    .quad dyn_x86_64_isr_84
    .quad dyn_x86_64_isr_85
    .quad dyn_x86_64_isr_86
    .quad dyn_x86_64_isr_87
    .quad dyn_x86_64_isr_88
    .quad dyn_x86_64_isr_89
    .quad dyn_x86_64_isr_90
    .quad dyn_x86_64_isr_91
    .quad dyn_x86_64_isr_92
    .quad dyn_x86_64_isr_93
    .quad dyn_x86_64_isr_94
    .quad dyn_x86_64_isr_95
    .quad dyn_x86_64_isr_96
    .quad dyn_x86_64_isr_97
    .quad dyn_x86_64_isr_98
    .quad dyn_x86_64_isr_99
    .quad dyn_x86_64_isr_100
    .quad dyn_x86_64_isr_101
    .quad dyn_x86_64_isr_102
    .quad dyn_x86_64_isr_103
    .quad dyn_x86_64_isr_104
    .quad dyn_x86_64_isr_105
    .quad dyn_x86_64_isr_106
    .quad dyn_x86_64_isr_107
    .quad dyn_x86_64_isr_108
    .quad dyn_x86_64_isr_109
    .quad dyn_x86_64_isr_110
    .quad dyn_x86_64_isr_111
    .quad dyn_x86_64_isr_112
    .quad dyn_x86_64_isr_113
    .quad dyn_x86_64_isr_114
    .quad dyn_x86_64_isr_115
    .quad dyn_x86_64_isr_116
    .quad dyn_x86_64_isr_117
    .quad dyn_x86_64_isr_118
    .quad dyn_x86_64_isr_119
    .quad dyn_x86_64_isr_120
    .quad dyn_x86_64_isr_121
    .quad dyn_x86_64_isr_122
    .quad dyn_x86_64_isr_123
    .quad dyn_x86_64_isr_124
    .quad dyn_x86_64_isr_125
    .quad dyn_x86_64_isr_126
    .quad dyn_x86_64_isr_127
    .quad dyn_x86_64_isr_128
    .quad dyn_x86_64_isr_129
    .quad dyn_x86_64_isr_130
    .quad dyn_x86_64_isr_131
    .quad dyn_x86_64_isr_132
    .quad dyn_x86_64_isr_133
    .quad dyn_x86_64_isr_134
    .quad dyn_x86_64_isr_135
    .quad dyn_x86_64_isr_136
    .quad dyn_x86_64_isr_137
    .quad dyn_x86_64_isr_138
    .quad dyn_x86_64_isr_139
    .quad dyn_x86_64_isr_140
    .quad dyn_x86_64_isr_141
    .quad dyn_x86_64_isr_142
    .quad dyn_x86_64_isr_143
    .quad dyn_x86_64_isr_144
    .quad dyn_x86_64_isr_145
    .quad dyn_x86_64_isr_146
    .quad dyn_x86_64_isr_147
    .quad dyn_x86_64_isr_148
    .quad dyn_x86_64_isr_149
    .quad dyn_x86_64_isr_150
    .quad dyn_x86_64_isr_151
    .quad dyn_x86_64_isr_152
    .quad dyn_x86_64_isr_153
    .quad dyn_x86_64_isr_154
    .quad dyn_x86_64_isr_155
    .quad dyn_x86_64_isr_156
    .quad dyn_x86_64_isr_157
    .quad dyn_x86_64_isr_158
    .quad dyn_x86_64_isr_159
    .quad dyn_x86_64_isr_160
    .quad dyn_x86_64_isr_161
    .quad dyn_x86_64_isr_162
    .quad dyn_x86_64_isr_163
    .quad dyn_x86_64_isr_164
    .quad dyn_x86_64_isr_165
    .quad dyn_x86_64_isr_166
    .quad dyn_x86_64_isr_167
    .quad dyn_x86_64_isr_168
    .quad dyn_x86_64_isr_169
    .quad dyn_x86_64_isr_170
    .quad dyn_x86_64_isr_171
    .quad dyn_x86_64_isr_172
    .quad dyn_x86_64_isr_173
    .quad dyn_x86_64_isr_174
    .quad dyn_x86_64_isr_175
    .quad dyn_x86_64_isr_176
    .quad dyn_x86_64_isr_177
    .quad dyn_x86_64_isr_178
    .quad dyn_x86_64_isr_179
    .quad dyn_x86_64_isr_180
    .quad dyn_x86_64_isr_181
    .quad dyn_x86_64_isr_182
    .quad dyn_x86_64_isr_183
    .quad dyn_x86_64_isr_184
    .quad dyn_x86_64_isr_185
    .quad dyn_x86_64_isr_186
    .quad dyn_x86_64_isr_187
    .quad dyn_x86_64_isr_188
    .quad dyn_x86_64_isr_189
    .quad dyn_x86_64_isr_190
    .quad dyn_x86_64_isr_191
    .quad dyn_x86_64_isr_192
    .quad dyn_x86_64_isr_193
    .quad dyn_x86_64_isr_194
    .quad dyn_x86_64_isr_195
    .quad dyn_x86_64_isr_196
    .quad dyn_x86_64_isr_197
    .quad dyn_x86_64_isr_198
    .quad dyn_x86_64_isr_199
    .quad dyn_x86_64_isr_200
    .quad dyn_x86_64_isr_201
    .quad dyn_x86_64_isr_202
    .quad dyn_x86_64_isr_203
    .quad dyn_x86_64_isr_204
    .quad dyn_x86_64_isr_205
    .quad dyn_x86_64_isr_206
    .quad dyn_x86_64_isr_207
    .quad dyn_x86_64_isr_208
    .quad dyn_x86_64_isr_209
    .quad dyn_x86_64_isr_210
    .quad dyn_x86_64_isr_211
    .quad dyn_x86_64_isr_212
    .quad dyn_x86_64_isr_213
    .quad dyn_x86_64_isr_214
    .quad dyn_x86_64_isr_215
    .quad dyn_x86_64_isr_216
    .quad dyn_x86_64_isr_217
    .quad dyn_x86_64_isr_218
    .quad dyn_x86_64_isr_219
    .quad dyn_x86_64_isr_220
    .quad dyn_x86_64_isr_221
    .quad dyn_x86_64_isr_222
    .quad dyn_x86_64_isr_223
    .quad dyn_x86_64_isr_224
    .quad dyn_x86_64_isr_225
    .quad dyn_x86_64_isr_226
    .quad dyn_x86_64_isr_227
    .quad dyn_x86_64_isr_228
    .quad dyn_x86_64_isr_229
    .quad dyn_x86_64_isr_230
    .quad dyn_x86_64_isr_231
    .quad dyn_x86_64_isr_232
    .quad dyn_x86_64_isr_233
    .quad dyn_x86_64_isr_234
    .quad dyn_x86_64_isr_235
    .quad dyn_x86_64_isr_236
    .quad dyn_x86_64_isr_237
    .quad dyn_x86_64_isr_238
    .quad dyn_x86_64_isr_239
    .quad dyn_x86_64_isr_240
    .quad dyn_x86_64_isr_241
    .quad dyn_x86_64_isr_242
    .quad dyn_x86_64_isr_243
    .quad dyn_x86_64_isr_244
    .quad dyn_x86_64_isr_245
    .quad dyn_x86_64_isr_246
    .quad dyn_x86_64_isr_247
    .quad dyn_x86_64_isr_248
    .quad dyn_x86_64_isr_249
    .quad dyn_x86_64_isr_250
    .quad dyn_x86_64_isr_251
    .quad dyn_x86_64_isr_252
    .quad dyn_x86_64_isr_253
    .quad dyn_x86_64_isr_254
    .quad dyn_x86_64_isr_255
.Linterrupt_unexpected: .ascii "unexpected interrupt\n"
