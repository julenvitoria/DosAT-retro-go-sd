; compare.asm -- runs a list of steps and writes what the machine answered to OUT.BIN
; (scripts/dosbox_compare.py makes the list, STEPS.BIN, and reads the answers).
; The same program runs in DosAT and in DOSBox-X, so it knows nothing about either.
; With a parameter it parks at AX=C0DE when done (gwemu); without, it goes back to DOS.
bits 16
cpu 386
org 100h
BUF   equ 7000h                 ; 4 KB for the calls that take or fill a buffer
LOG   equ 8000h
STEPS equ 800h

start:
    cld
    mov ax,3D00h
    mov dx,fsteps
    int 21h
    jc quit
    mov bx,ax
    mov ah,3Fh
    mov cx,BUF-STEPS
    mov dx,STEPS
    int 21h
    mov ah,3Eh
    int 21h
    mov ah,3Ch
    xor cx,cx
    mov dx,fout
    int 21h
    mov [hout],ax
    mov word [lp],LOG
    mov si,STEPS
next:
    push cs
    pop ds
    xor ax,ax
    mov es,ax
    mov [es:4F0h],si            ; how far it got, for whoever looks from outside
    push cs
    pop es
    cld
    sti
    xor ax,ax
    lodsb
    add ax,ax
    mov bx,ax
    jmp [tab+bx]

tab dw op_end,op_int,op_out8,op_out16,op_in8,op_peek,op_poke,op_fill,op_sum,op_copy,op_flush,op_retrace,op_code,op_fuzz

op_end:
    call flush
    mov bx,[hout]
    mov ah,3Eh
    int 21h
    mov ax,3
    int 10h
    cmp byte [80h],0
    je quit
    mov ax,0C0DEh
park:
    jmp park
quit:
    mov ax,4C00h
    int 21h

flush:
    mov dx,LOG
    mov cx,[lp]
    sub cx,dx
    mov bx,[hout]
    mov ah,40h
    int 21h
    mov ah,68h
    int 21h
    mov word [lp],LOG
    ret
op_flush:
    push si
    call flush
    pop si
    jmp next

op_int:                         ; n, ax bx cx dx si di bp -> ax bx cx dx si di bp flags es==cs
    lodsb
    mov [intn+1],al
    lodsw
    push ax
    lodsw
    mov bx,ax
    lodsw
    mov cx,ax
    lodsw
    mov dx,ax
    lodsw
    push ax
    lodsw
    mov di,ax
    lodsw
    mov bp,ax
    mov [ssi],si
    pop si
    pop ax
    jmp intn                    ; the prefetch: the number was just written
intn:
    int 0
    mov [cs:g0],ax
    pushf
    pop ax
    mov [cs:g7],ax
    mov [cs:g1],bx
    mov [cs:g2],cx
    mov [cs:g3],dx
    mov [cs:g4],si
    mov [cs:g5],di
    mov [cs:g6],bp
    mov ax,es
    mov [cs:g8],ax
    push cs
    pop ds
    push cs
    pop es
    cld
    mov ax,cs
    cmp [g8],ax
    sete al
    mov ah,0
    mov [g8],ax
    mov si,g0
    mov di,[lp]
    mov cx,9
    rep movsw
    mov [lp],di
    mov si,[ssi]
    jmp next

op_out8:
    lodsw
    mov dx,ax
    lodsb
    out dx,al
    jmp next
op_out16:
    lodsw
    mov dx,ax
    lodsw
    out dx,ax
    jmp next
op_in8:
    lodsw
    mov dx,ax
    in al,dx
    mov di,[lp]
    stosb
    mov [lp],di
    jmp next

seg_ax:                         ; FFFF is our own segment
    lodsw
    cmp ax,0FFFFh
    jne .no
    mov ax,cs
.no:
    ret

op_peek:                        ; seg off len
    call seg_ax
    mov fs,ax
    lodsw
    mov bx,ax
    lodsw
    mov cx,ax
    mov di,[lp]
.l: mov al,[fs:bx]
    stosb
    inc bx
    loop .l
    mov [lp],di
    jmp next
op_poke:                        ; seg off len data
    call seg_ax
    mov es,ax
    lodsw
    mov di,ax
    lodsw
    mov cx,ax
    rep movsb
    jmp next
op_fill:                        ; seg off len byte
    call seg_ax
    mov es,ax
    lodsw
    mov di,ax
    lodsw
    mov cx,ax
    lodsb
    rep stosb
    jmp next
op_sum:                         ; seg off len -> two words
    call seg_ax
    mov fs,ax
    lodsw
    mov bx,ax
    lodsw
    mov cx,ax
    xor dx,dx
    xor bp,bp
.l: movzx ax,byte [fs:bx]
    add dx,ax
    rol bp,1
    xor bp,ax
    inc bx
    loop .l
    mov di,[lp]
    mov ax,dx
    stosw
    mov ax,bp
    stosw
    mov [lp],di
    jmp next
op_copy:                        ; from seg off, to seg off, len -- byte by byte, as latched copies need
    call seg_ax
    mov fs,ax
    lodsw
    mov bx,ax
    call seg_ax
    mov es,ax
    lodsw
    mov di,ax
    lodsw
    mov cx,ax
.l: mov al,[fs:bx]
    stosb
    inc bx
    loop .l
    jmp next
op_retrace:
    mov dx,3DAh
.a: in al,dx
    test al,8
    jnz .a
.b: in al,dx
    test al,8
    jz .b
    jmp next

op_code:                        ; len, a routine: ES:DI is where its answers go, it ends in RET
    lodsw
    mov [ssi],si
    add [ssi],ax
    mov di,[lp]
    mov [ssp],sp
    call si
    mov ax,cs
    mov ss,ax
    mov sp,[cs:ssp]
    mov [cs:lp],di
    mov si,[cs:ssi]
    jmp next

;----------------------------------------------------------------------------
; op_fuzz: len, a few instructions; flags kept (dword); how many cases; options; seed (dword).
; Each case starts from registers, flags, 32 bytes of memory and 32 of stack made from the
; seed, runs the instructions and folds all of it, and the exception if any, in two
; numbers: one with the flags asked for, one with all six. Option 80h writes each case
; whole instead: vector, IP, flags, eight registers, 64 bytes (104).
; Options: 1 pointers to the memory in EBX ESI EDI EBP   2 ECX 0-15   4 EDX small   8 EDX the sign of EAX
;          10h EDX 0   20h (E)CX the count of a REP: CX 0-7
op_fuzz:
    lodsw
    mov cx,ax
    mov di,fslot
    rep movsb
    mov al,0E9h
    stosb
    mov ax,fdone-2
    sub ax,di
    stosw
    lodsd
    mov [fmask],eax
    lodsw
    mov [fn],ax
    lodsw
    mov [fopt],ax
    lodsd
    mov [fseed],eax
    mov [ssi],si
    mov [ssp],sp
    cli
    push es
    xor ax,ax
    mov fs,ax
    mov si,0
    mov ax,fstub
.iv: push dword [fs:si]
    mov [fs:si],ax
    mov [fs:si+2],cs
    add ax,4
    add si,4
    cmp si,32
    jb .iv
    mov [fivt],sp
    xor eax,eax
    mov [fh1],eax
    mov [fh2],eax
.case:
    push cs
    pop ds
    push cs
    pop es
    cld
    mov di,fbuf                 ; memory and stack
    mov cx,16
    mov eax,[fseed]
.m: imul eax,eax,41C64E6Dh
    add eax,3039h
    mov edx,eax
    rol edx,13
    xor edx,eax
    mov [di],edx
    add di,4
    loop .m
    mov di,ffl
    mov cx,9                    ; the flags, and the registers
.r: imul eax,eax,41C64E6Dh
    add eax,3039h
    mov edx,eax
    rol edx,13
    xor edx,eax
    mov ebx,edx
    shr ebx,20
    test bl,3
    jnz .p
    and bx,3Ch
    mov edx,[fspec+bx]
.p: mov [di],edx
    add di,4
    loop .r
    mov [fseed],eax
    mov ax,[fopt]
    test al,1
    jz .o2
    mov dword [fr+12],fbuf+8
    mov dword [fr+20],fbuf+8
    mov dword [fr+24],fbuf+16
    mov dword [fr+28],fbuf+4
.o2: test al,2
    jz .o4
    and dword [fr+4],15
.o4: test al,4
    jz .o8
    mov cl,[fr+4]
    shr dword [fr+8],cl
.o8: test al,8
    jz .o10
    mov edx,[fr]
    sar edx,31
    mov [fr+8],edx
.o10: test al,10h
    jz .o20
    mov dword [fr+8],0
.o20: test al,20h
    jz .go
    and dword [fr+4],7
.go:
    mov word [fvec],0FFFFh
    mov word [fip],0
    mov dword [fr+16],fstk+16
    mov sp,fmon
    mov ax,[ffl]
    and ax,8D5h
    or  ax,2
    push ax
    mov eax,[fr]
    mov ecx,[fr+4]
    mov edx,[fr+8]
    mov ebx,[fr+12]
    mov ebp,[fr+20]
    mov esi,[fr+24]
    mov edi,[fr+28]
    popf
    mov esp,[fr+16]
fslot: times 32 nop
fstub:                          ; four bytes each: vectors 0 to 7
%rep 8
    call ftrap
    nop
%endrep
ftrap:
    pop word [cs:fvec]
    pop word [cs:fip]
    pop word [cs:fdum]
    popf
    mov dword [cs:fstk-4],0
    mov dword [cs:fstk],0       ; what an exception leaves under SP is not the
    mov dword [cs:fstk+4],0     ; program's: its CS, and the BIOS's own when it is
    mov dword [cs:fstk+8],0     ; the emulator that delivers it
    mov dword [cs:fstk+12],0
fdone:
    mov [cs:fr],eax
    mov [cs:fr+4],ecx
    mov [cs:fr+8],edx
    mov [cs:fr+12],ebx
    mov [cs:fr+16],esp
    mov [cs:fr+20],ebp
    mov [cs:fr+24],esi
    mov [cs:fr+28],edi
    mov ax,cs
    mov ss,ax
    mov sp,fmon
    pushf
    pop ax
    cli
    cld
    push cs
    pop ds
    push cs
    pop es
    and eax,8D5h
    mov [ffl],eax
    test byte [fopt],80h
    jnz .whole
    mov ebx,[fvec]              ; vector and IP, registers, then 64 bytes
    add ebx,[fh1]
    mov si,fr
    mov cx,24
.h: lodsd
    rol ebx,5
    add ebx,eax
    imul ebx,ebx,01000193h
    loop .h
    mov [fh1],ebx
    mov eax,[ffl]
    mov ebx,[fh2]
    rol ebx,5
    add ebx,eax
    imul ebx,ebx,01000193h
    mov [fh2],ebx
    and eax,[fmask]
    mov ebx,[fh1]
    rol ebx,5
    add ebx,eax
    imul ebx,ebx,01000193h
    mov [fh1],ebx
.n: dec word [fn]
    jnz near op_fuzz.case
    mov sp,[fivt]
    xor ax,ax
    mov fs,ax
    mov si,28
.iv: pop dword [fs:si]
    sub si,4
    jns .iv
    pop es
    mov sp,[ssp]
    sti
    mov si,[ssi]
    test byte [fopt],80h
    jnz near next
    mov di,[lp]
    mov eax,[fh1]
    stosd
    mov eax,[fh2]
    stosd
    mov [lp],di
    jmp next
.whole:
    mov si,fvec
    mov di,[lp]
    mov cx,26
    rep movsd
    mov [lp],di
    jmp .n

align 4
fspec dd 0,1,-1,80000000h,7FFFFFFFh,8000h,7FFFh,0FFFFh,80h,7Fh,0FFh,2,10h,1Fh,20h,0FFFF8000h
fvec dw 0                       ; these stay in this order: they are what is folded
fip  dw 0
ffl  dd 0
fr   times 8 dd 0
fbuf times 8 dd 0
fstk times 8 dd 0
fmask dd 0
fseed dd 0
fh1  dd 0
fh2  dd 0
fn   dw 0
fopt dw 0
fivt dw 0
fdum dw 0
     times 16 dw 0
fmon:

fsteps db "STEPS.BIN",0
fout   db "OUT.BIN",0
hout dw 0
lp   dw 0
ssi  dw 0
ssp  dw 0
g0 dw 0
g1 dw 0
g2 dw 0
g3 dw 0
g4 dw 0
g5 dw 0
g6 dw 0
g7 dw 0
g8 dw 0
times STEPS-256-($-$$) db 0
