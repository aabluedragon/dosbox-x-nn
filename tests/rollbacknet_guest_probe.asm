; SPDX-License-Identifier: GPL-2.0-or-later
; Deterministic VGA/RAM/keyboard workload for native/WASM RollbackNet.
; RBPASS.BIN contains three little-endian words: value, keys read, BIOS ticks.
bits 16
org 100h
mov ax,13h
int 10h
mov ax,0a000h
mov es,ax
mov ah,0
int 1ah
mov [lasttick],dx
mov cx,200
frame:
push cx
mov ah,0
int 1ah
cmp dx,[lasttick]
je framewait
mov [lasttick],dx
inc word [ticks]
add word [value],101
mov ah,1
int 16h
jz nokey
mov ah,0
int 16h
xor [value],ax
inc word [keys]
nokey:
mov ax,[value]
xor di,di
mov cx,32000
rep stosw
pop cx
loop frame
mov dx,name
xor cx,cx
mov ah,3ch
int 21h
mov bx,ax
mov dx,value
mov cx,6
mov ah,40h
int 21h
mov ah,3eh
int 21h
mov ax,3
int 10h
mov ax,4c00h
int 21h
framewait:
sti
hlt
pop cx
jmp frame
value: dw 1234
keys: dw 0
ticks: dw 0
lasttick: dw 0
name: db 'RBPASS.BIN',0
