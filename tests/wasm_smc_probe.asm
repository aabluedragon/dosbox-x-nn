; A frequently patched 16-bit subroutine must keep both its result and flags.
; nasm -f bin tests/wasm_smc_probe.asm -o SMCPROBE.COM
bits 16
org 100h
    mov cx,10000
    xor bx,bx
again:
    mov ax,0ffffh
    call patch
    jz incremented
    add bx,2
    jmp short next
incremented:
    inc bx
next:
    xor byte [patch],8       ; INC AX (40h) <-> DEC AX (48h)
    loop again
    cmp bx,15000
    jne failure
    mov dx,passed
    mov ah,9
    int 21h
    mov ax,4c00h
    int 21h
failure:
    mov dx,failed
    mov ah,9
    int 21h
    mov ax,4c01h
    int 21h
patch:
    inc ax
    ret
passed: db 'NN_SMC_PASS',13,10,'$'
failed: db 'NN_SMC_FAIL',13,10,'$'
