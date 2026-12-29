; compare.asm -- runs a list of steps and writes what the machine answered to OUT.BIN
; (scripts/dosbox_compare.py makes the list, STEPS.BIN, and reads the answers).
; The same program runs in DosAT and in DOSBox-X, so it knows nothing about either.
; With a parameter it parks at AX=C0DE when done (gwemu); without, it goes back to DOS.
bits 16
cpu 386
org 100h
BUF   equ 7000h                 ; 4 KB for the calls that take or fill a buffer
LOG   equ 8000h
STEPS equ 1000h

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
;          100h in protected mode, a 32-bit segment   200h the same, a 16-bit one. The
;          selectors are in pgdt; the last 12 bytes of the stack are then the error code
;          and DS ES FS GS as they were left.
op_fuzz:
    lodsw
    mov cx,ax
    mov di,fslot
    rep movsb
    mov [fend],di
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
    mov di,[fend]               ; how it ends: a far jump out of a 32-bit segment,
    test byte [fopt+1],1
    jz .n16
    push si
    mov si,pend32
    mov cx,3
    rep movsw
    pop si
    jmp .mk
.n16:
    mov ax,fdone                ; or a near one, in protected mode to fdonep
    test byte [fopt+1],2
    jz .near
    mov ax,fdonep
.near:
    mov byte [di],0E9h
    sub ax,di
    sub ax,3
    mov [di+1],ax
.mk:
    call pmake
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
    test byte [fopt+1],3
    jnz near pgo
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
fcommon:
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

; The tables, with this program's own base: once for each piece of code.
pmake:
    pushad
    xor eax,eax
    mov ax,cs
    mov [pback+3],ax
    shl eax,4
    mov ebp,eax
    mov si,pdef
    mov di,pgdt0
    mov cx,PN
.d: lodsd                       ; base, limit, access, flags
    mov edx,eax
    lodsw
    stosw                       ; limit 0-15
    lodsw
    mov bx,ax
    test bh,1                   ; not ours: flat, or a gate, whose words are as they are
    jnz .raw
    add edx,ebp
.raw:
    and bh,0F0h
    mov [di],dx
    shr edx,16
    mov [di+2],dl
    mov [di+3],bl
    mov [di+4],bh
    mov [di+5],dh
    add di,6
    loop .d
    mov eax,ebp
    add eax,pgdt
    mov [pgdtr+2],eax
    mov eax,ebp
    add eax,pidt
    mov [pidtr+2],eax
    mov di,pidt                 ; 32 interrupt gates of a 286
    mov ax,pstub
    mov cx,32
.i: mov [di],ax
    mov word [di+2],8
    mov word [di+4],8600h
    mov word [di+6],0
    add di,8
    add ax,4
    loop .i
    popad
    ret

pgo:
    mov si,pgdt0                ; what the last case did to them is undone
    mov di,pgdt
    mov cx,PN*2
    rep movsd
    mov word [ferr],0
    mov eax,[ffl]
    and eax,8D5h
    or  al,2
    mov [ffl],eax
    lgdt [pgdtr]
    lidt [pidtr]
    mov eax,cr0
    or  al,1
    mov cr0,eax
    jmp 8:.in
.in:
    mov ax,10h
    test byte [cs:fopt+1],1
    jnz .s
    mov ax,18h
.s: mov ds,ax
    mov es,ax
    mov ss,ax
    xor ax,ax
    mov fs,ax
    mov gs,ax
    lldt ax
    mov esp,fmon
    push word [ffl]
    mov eax,[fr]
    mov ecx,[fr+4]
    mov edx,[fr+8]
    mov ebx,[fr+12]
    mov ebp,[fr+20]
    mov esi,[fr+24]
    mov edi,[fr+28]
    test byte [fopt+1],1
    jnz .32
    popf
    mov esp,[fr+16]
    jmp near fslot
.32:
    popf
    mov esp,[fr+16]
    jmp 20h:fslot
pend32:
    db 66h,0EAh                 ; from a 32-bit segment, jmp 8:fdonep
    dw fdonep,8

pgate16:
    mov dx,1234h
    retf
bits 32
pgate32:
    mov edx,12345678h
    retf
bits 16

pstub:                          ; four bytes each: vectors 0 to 31
%assign v 0
%rep 32
%if v = 8 || (v >= 10 && v <= 14) || v = 17
    call ptrape
%else
    call ptrap
%endif
    nop
%assign v v+1
%endrep
ptrape:
    pop word [ss:fvec]
    pop word [ss:ferr]
    jmp ptrap.1
ptrap:
    pop word [ss:fvec]
.1: pop word [ss:fip]
    pop word [ss:fdum]
    push word 8
    push word .2                ; out with an IRET: a fault inside a fault is another thing
    iretw
.2:
    mov dword [ss:fstk-4],0
    mov dword [ss:fstk],0
    mov dword [ss:fstk+4],0
    mov dword [ss:fstk+8],0
    mov dword [ss:fstk+12],0
fdonep:
    mov [ss:fr],eax
    mov [ss:fr+4],ecx
    mov [ss:fr+8],edx
    mov [ss:fr+12],ebx
    mov [ss:fr+16],esp
    mov [ss:fr+20],ebp
    mov [ss:fr+24],esi
    mov [ss:fr+28],edi
    mov [ss:fstk+22],ds
    mov [ss:fstk+24],es
    mov [ss:fstk+26],fs
    mov [ss:fstk+28],gs
    mov ax,18h
    mov ss,ax
    mov sp,fmon
    pushf
    pop word [ss:ffl]
    mov ds,ax
    mov es,ax
    mov fs,ax
    mov gs,ax
    mov ax,[ferr]
    mov [fstk+20],ax
    mov word [fstk+30],0
    mov eax,cr0
    and al,0FEh
    mov cr0,eax
pback:
    jmp 0:.r
.r: mov ax,cs
    mov ss,ax
    mov sp,fmon
    mov ds,ax
    xor ax,ax
    mov fs,ax
    mov gs,ax
    lidt [pidtr0]
    mov ax,[ffl]
    jmp fcommon

PN equ 21
; base, limit, access and flags: the high byte is G D/B 0 0 as in the descriptor, +1 when
; the base is not ours to move
%macro PD 4
    dd %1
    dw %2, %3 | (%4) << 8
%endmacro
align 4
pdef:
    PD 0,0,0,1                  ; 00
    PD 0,0FFFFh,9Ah,0           ; 08 code, 16 bits
    PD 0,0FFFFh,92h,40h         ; 10 data, 32-bit stack
    PD 0,0FFFFh,92h,0           ; 18 data, 16-bit stack
    PD 0,0FFFFh,9Ah,40h         ; 20 code, 32 bits
    PD 0,0FFFFh,92h,0C1h        ; 28 flat, but for 000Fh in the limit's top: 256 MB
    PD fbuf,1Fh,92h,0           ; 30 the 32 bytes of memory
    PD fbuf,0FFFFh,90h,0        ; 38 read only
    PD fbuf,0FFFFh,12h,0        ; 40 not present
    PD 0,0FFFFh,98h,40h         ; 48 code that cannot be read
    PD 0,0FFFFh,9Eh,40h         ; 50 conforming code
    PD 0,fbuf+15,96h,0          ; 58 expand down: from fbuf+16 on
    PD pldt,0Fh,82h,0           ; 60 an LDT
    PD ptss,67h,89h,0           ; 68 a free TSS
    PD 8,pgate16,84h,1          ; 70 a call gate of a 286 (its selector is the base's low word)
    PD 20h,pgate32,8Ch,1        ; 78 one of a 386
    PD 0,0FFFFh,0F2h,40h        ; 80 data for ring 3
    PD 0,0FFFFh,0FAh,40h        ; 88 code for ring 3
    PD ptss,67h,8Bh,0           ; 90 a busy TSS
    PD 0,0FFFFh,1Ah,40h         ; 98 code, not present
    PD fbuf,0,92h,80h           ; A0 one page of 4 KB
pldt: dw 0FFFFh,0,9200h,0,0FFFFh,0,1200h,0       ; 04 data at 0, 0C one not present
ptss: times 26 dd 0
pgdtr dw PN*8-1
      dd 0
pidtr dw 32*8-1
      dd 0
pidtr0 dw 3FFh
      dd 0
ferr  dw 0
align 4
pgdt0 times PN*2 dd 0
pgdt  times PN*2 dd 0
pidt  times 64 dd 0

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
fend dw 0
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
