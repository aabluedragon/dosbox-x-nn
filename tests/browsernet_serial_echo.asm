; SPDX-License-Identifier: GPL-2.0-or-later
; COM1 115200 8N1 byte echo for native/browser nullmodem integration.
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
again:
mov dx,3fdh
in al,dx
test al,1
jz again
mov dx,3f8h
in al,dx
mov bl,al
ready:
mov dx,3fdh
in al,dx
test al,20h
jz ready
mov dx,3f8h
mov al,bl
out dx,al
jmp again
