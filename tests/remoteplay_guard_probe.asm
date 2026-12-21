; Remote play guard probe: creates READY.TXT, then reads keys through the BIOS
; until Enter is pressed and ends. See tests/remoteplay_guard_tests.py.
org 0x100
    mov ah,0x3c
    xor cx,cx
    mov dx,ready
    int 0x21
    jc again
    mov bx,ax
    mov ah,0x3e
    int 0x21
again:
    xor ah,ah
    int 0x16
    cmp ah,0x1c
    jne again
    mov ax,0x4c00
    int 0x21
ready db 'READY.TXT',0
