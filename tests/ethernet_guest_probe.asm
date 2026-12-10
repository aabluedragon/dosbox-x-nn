; Exercise the actual NE2000 transmitter and receiver with a maximum-size frame.
bits 16
org 100h
%macro reg 2
 mov dx,300h+%1
 mov al,%2
 out dx,al
%endmacro
start:
 reg 0,21h
 reg 0eh,48h
 reg 0ah,0
 reg 0bh,0
 reg 0ch,4
 reg 0dh,2
 reg 4,40h
 reg 1,46h
 reg 2,80h
 reg 3,46h
 reg 7,0ffh
 reg 0fh,0
 reg 0,61h
 mov si,mac
 mov dx,301h
 mov cx,6
.mac: lodsb
 out dx,al
 inc dx
 loop .mac
 reg 7,47h
 reg 0,22h
 reg 0dh,0
 ; Give the external UDP peer time to register.
 mov ah,0
 int 1ah
 mov bx,dx
.wait: mov ah,0
 int 1ah
 sub dx,bx
 cmp dx,36
 jb .wait
 reg 8,0
 reg 9,40h
 reg 0ah,0eah
 reg 0bh,5
 reg 0,12h
 mov dx,310h
 mov si,frame
 mov cx,1514
.tx: lodsb
 out dx,al
 loop .tx
 reg 4,40h
 reg 5,0eah
 reg 6,5
 reg 7,0ffh
 reg 0,26h
 mov ah,0
 int 1ah
 mov bx,dx
.poll:
 mov dx,307h
 in al,dx
 test al,1
 jnz .receive
 mov ah,0
 int 1ah
 sub dx,bx
 cmp dx,182
 jb .poll
 mov ax,4c01h
 int 21h
.receive:
 reg 8,0
 reg 9,47h
 reg 0ah,0eeh
 reg 0bh,5
 reg 0,0ah
 mov dx,310h
 mov di,received
 mov cx,1518
.rx: in al,dx
 stosb
 loop .rx
 mov dx,filename
 xor cx,cx
 mov ah,3ch
 int 21h
 jc .fail
 mov bx,ax
 mov dx,received+4
 mov cx,1514
 mov ah,40h
 int 21h
 mov ah,3eh
 int 21h
 mov ax,4c00h
 int 21h
.fail: mov ax,4c02h
 int 21h
mac: db 2,0,0,0,0,10
frame:
 db 2,0,0,0,0,1
 db 2,0,0,0,0,10
 db 8,0
 times 1500 db 42
received: times 1518 db 0
filename: db 'ETHER.RX',0
