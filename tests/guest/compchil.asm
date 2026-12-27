; compchil.asm -- the program compare.asm starts (scripts/dosbox_compare.py, group "program"):
; writes what it was given to the buffer INT 60h's vector points to, and ends as its
; command line says: R near return, I INT 20h, T resident, else AX=4C07.
; -DEXE makes an .EXE of it, with a relocation, a stack of its own and MAXALLOC.
bits 16
cpu 386
%ifdef EXE
org 0
hdr:
    dw 5A4Dh, (fin-hdr) % 512, (fin-hdr+511)/512, 1, 4, 20h, MAXA
    dw (stk-code)/16, 200h, 0, start-code, 0, 1Ch, 0
    dw rlc-code+1, 0                    ; its one relocation: the segment in "mov ax,0"
    times 64-($-hdr) db 0
code:
%define A(x) (x-code)
%else
org 100h
%define A(x) x
%endif
start:
    push es
    push ds
    pushf
    push di
    push si
    push dx
    push cx
    push bx
    push ax
    mov bp,sp
    push ds
    xor ax,ax
    mov ds,ax
    les di,[180h]
    pop ds
    cld
    ; the registers, ax bx cx dx si di bp flags; ds and es against the PSP; sp
    mov ah,62h
    int 21h
    mov cx,6
    mov si,0
.r: mov ax,[bp+si]
    stosw
    add si,2
    loop .r
    mov ax,[bp+12]
    and ax,0FD5h | 0F000h
    stosw
    mov ax,[bp+14]
    sub ax,bx
    stosw
    mov ax,[bp+16]
    sub ax,bx
    stosw
    mov ax,cs
    sub ax,bx
    stosw
    mov ax,ss
    sub ax,bx
    stosw
    lea ax,[bp+18]
    stosw
%ifdef EXE
rlc: mov ax,0                           ; the loader puts our segment here
    mov cx,cs
    sub ax,cx
    stosw
%else
    mov ax,[bp+18]                      ; the word a near return takes
    stosw
%endif
    ; the PSP
    mov ds,bx
    mov ax,[0]
    stosw
    mov ax,[2]                          ; end of our memory against what our block says
    push ds
    mov cx,ds
    dec cx
    mov ds,cx
    sub ax,cx
    dec ax
    sub ax,[3]
    stosw
    mov al,[0]                          ; the block: M or Z, ours, its name
    cmp al,'Z'
    je .z
    mov al,'M'
.z: stosb
    mov ax,[1]
    sub ax,bx
    stosw
    mov si,8
    movsw
    movsw
    movsw
    movsw
    pop ds
    mov al,[5]
    stosb
    mov ax,[32h]
    stosw
    mov ax,[34h]
    stosw
    mov ax,[36h]
    sub ax,bx
    stosw
    mov si,18h
    mov cx,8                            ; the first handles
    rep movsb
    mov ax,[50h]
    stosw
    mov al,[52h]
    stosb
    mov si,5Ch
    mov cx,12
    rep movsb
    mov si,6Ch
    mov cx,12
    rep movsb
    mov si,80h
    mov cx,10
    rep movsb
    ; the terminate address is the parent's: is it the vector too?
    xor ax,ax
    mov fs,ax
    mov ax,[0Ah]
    cmp ax,[fs:22h*4]
    sete al
    stosb
    mov ax,[0Eh]
    cmp ax,[fs:23h*4]
    sete al
    stosb
    ; the environment: after its strings, the count and our own path
    mov ax,[2Ch]
    mov ds,ax
    xor si,si
.e: lodsb
    or al,al
    jnz .e
    cmp byte [si],0
    jne .e
    inc si
    movsw
    mov cx,24
    rep movsb
    ; how it ends
    mov ds,bx
    mov al,[82h]
    cmp al,'R'
    je .ret
    cmp al,'I'
    je .int20
    cmp al,'T'
    je .tsr
    mov ax,4C07h
    int 21h
.int20:
%ifndef EXE
    int 20h
%endif
.tsr:
    mov ax,3109h
    mov dx,40h
    int 21h
.ret:
    mov sp,bp
    add sp,18
    ret
%ifdef EXE
    align 16
stk equ $+10h                           ; past the image: MINALLOC holds it
fin:
%endif
