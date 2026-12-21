; Guest program for tests/dos_compat_tests.py: writes through FCBs and records what
; INT 21h left in the registers.
;
;   FCBOUT.BIN  100 one-byte records in one random block write (AH=28h, CX=100)
;   FCBSEQ.BIN  two 16-byte records, written sequentially (AH=15h) with DX loaded once
;   RES.BIN     AL, CX, DX after AH=28h; CX, DX after the first AH=15h; AL of the
;               second AH=15h; then the offsets of the two FCBs, for comparison
org 100h
    mov dx, fcb
    mov ah, 16h                 ; create
    int 21h
    mov word [fcb+0Eh], 1       ; record size
    mov word [fcb+21h], 0       ; random record number
    mov word [fcb+23h], 0
    mov dx, buf
    mov ah, 1Ah                 ; DTA
    int 21h
    mov dx, fcb
    mov cx, 100
    mov ah, 28h                 ; random block write
    int 21h
    mov [res], al
    mov [res+1], cx
    mov [res+3], dx
    mov dx, fcb
    mov ah, 10h                 ; close
    int 21h

    mov dx, fcb2
    mov ah, 16h
    int 21h
    mov word [fcb2+0Eh], 16
    mov dx, fcb2
    mov cx, 0AAAAh
    mov ah, 15h                 ; sequential write
    int 21h
    mov [res+5], cx
    mov [res+7], dx
    mov ah, 15h                 ; again, with the DX that the first call left
    int 21h
    mov [res+9], al
    mov dx, fcb2
    mov ah, 10h
    int 21h

    mov dx, resname
    xor cx, cx
    mov ah, 3Ch
    int 21h
    mov bx, ax
    mov dx, res
    mov cx, 14
    mov ah, 40h
    int 21h
    mov ah, 3Eh
    int 21h
    mov ax, 4C00h
    int 21h

fcb:    db 0, 'FCBOUT  ', 'BIN'
        times 25 db 0
fcb2:   db 0, 'FCBSEQ  ', 'BIN'
        times 25 db 0
resname db 'RES.BIN', 0
res:    times 10 db 0
        dw fcb, fcb2
buf:    times 256 db 'A'
