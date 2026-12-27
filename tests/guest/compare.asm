; compare.asm -- runs a list of steps and writes what the machine answered to OUT.BIN
; (scripts/dosbox_compare.py makes the list, STEPS.BIN, and reads the answers).
; The same program runs in DosAT and in DOSBox-X, so it knows nothing about either.
; With a parameter it parks at AX=C0DE when done (gwemu); without, it goes back to DOS.
bits 16
cpu 386
org 100h
BUF   equ 7000h                 ; 4 KB for the calls that take or fill a buffer
LOG   equ 8000h
STEPS equ 500h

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
    push cs
    pop es
    cld
    sti
    xor ax,ax
    lodsb
    add ax,ax
    mov bx,ax
    jmp [tab+bx]

tab dw op_end,op_int,op_out8,op_out16,op_in8,op_peek,op_poke,op_fill,op_sum,op_copy,op_flush,op_retrace,op_code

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
