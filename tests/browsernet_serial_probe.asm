; SPDX-License-Identifier: GPL-2.0-or-later
; Verify all 256 COM1 byte values against browsernet_serial_echo.asm.
bits 16
org 100h
mov dx,3fbh
mov al,80h
out dx,al
mov dx,3f8h
mov al,1
out dx,al
inc dx
xor al,al
out dx,al
mov dx,3fbh
mov al,3
out dx,al
mov dx,3fch
mov al,3
out dx,al
; Wait for the peer's modem lines before testing payload bytes. A listening
; nullmodem has no connected transport when this DOS program first starts.
wait_peer:
mov dx,3feh
in al,dx
test al,20h
jz wait_peer
mov si,bytes
mov cx,256
next:
lodsb
mov bl,al
push cx
ready:
mov dx,3fdh
in al,dx
test al,20h
jz ready
mov dx,3f8h
mov al,bl
out dx,al
wait_rx:
mov dx,3fdh
in al,dx
test al,1
jz wait_rx
mov dx,3f8h
in al,dx
pop cx
cmp al,bl
jne fail
loop next
mov dx,pass
mov cx,21
jmp result
fail:
mov dx,bad
mov cx,21
result:
push dx
push cx
mov dx,filename
xor cx,cx
mov ah,3ch
int 21h
mov bx,ax
pop cx
pop dx
mov ah,40h
int 21h
mov ah,3eh
int 21h
mov dx,pass
mov ah,9
int 21h
mov ax,4c00h
int 21h
bytes:
%assign byte_value 0
%rep 256
db byte_value
%assign byte_value byte_value+1
%endrep
pass: db 'SERIAL CROSSPLAY PASS',13,10,'$'
bad: db 'SERIAL CROSSPLAY FAIL',13,10,'$'

filename: db 'SERPASS.TXT',0
