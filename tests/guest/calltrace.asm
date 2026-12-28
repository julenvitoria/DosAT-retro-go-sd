; calltrace.asm -- stays resident and writes down every DOS/BIOS call a program makes,
; with its answer, to \CALLS.LOG. scripts/dosbox_trace.py runs a title behind it in
; DOSBox-X and in DosAT and reads the two logs side by side.
;
; Records of 32 bytes: vector, phase (0 call, 1 answer, 2 its string), call number,
; ax bx cx dx si di ds es flags cs ip, then two 16-bit sums of the data read or
; written and its length. A string record carries 28 characters after the number.
; The first record is ours: phase 3, ax = our segment.
;
; NOT hooked, because being hooked changes what a program finds: INT 67h (the EMS
; driver's name is looked for in the vector's segment) and the exceptions.
        cpu 386
        org 100h
        jmp start

MAXREC  equ 200                         ; the buffer
TOTAL   equ 12000                       ; and the whole log

        align 4
tab:    dd 0, 0x21, 0, 0x10, 0, 0x2F, 0, 0x33, 0, 0x15, 0, 0x20, 0, 0x27
old08   dd 0
target  dd 0
r_ax    dw 0
r_bx    dw 0
r_cx    dw 0
r_dx    dw 0
r_si    dw 0
r_di    dw 0
r_ds    dw 0
r_es    dw 0
r_fl    dw 0
r_cs    dw 0
r_ip    dw 0
r_bp    dw 0
entry   dw 0
seq     dw 0
cseq    dw 0
fn      dw 0
s_sp    dw 0
s_ss    dw 0
n       dw 0
left    dw TOTAL
depth   dw 0
tflush  dw 0
tlog    dw 0
name    db "\CALLS.LOG", 0
l_ax    dw 0
l_ip    dw 0
l_dx    dw 0
same    db 0
busy    db 1

%macro HOOK 2
h%1:    cmp byte [cs:busy], 0
        jne %%p
        push bp
        mov bp, tab + %2 * 8
        jmp hooked
%%p:    jmp far [cs:tab + %2 * 8]
%endmacro
        HOOK 21, 0
        HOOK 10, 1
        HOOK 2F, 2
        HOOK 33, 3
        HOOK 15, 4
        HOOK 20, 5
        HOOK 27, 6

%macro IN_ 0                            ; the caller's registers away, our stack and ds
        mov [cs:s_sp], sp
        mov [cs:s_ss], ss
        push cs
        pop ss
        mov sp, stk
        push cs
        pop ds
        cld
%endmacro
%macro OUT_ 0
        mov ss, [cs:s_ss]
        mov sp, [cs:s_sp]
        mov ax, [cs:r_ax]
        mov bx, [cs:r_bx]
        mov cx, [cs:r_cx]
        mov dx, [cs:r_dx]
        mov si, [cs:r_si]
        mov di, [cs:r_di]
        mov bp, [cs:r_bp]
        mov es, [cs:r_es]
        mov ds, [cs:r_ds]
%endmacro
save:   mov [cs:r_ax], ax
        mov [cs:r_bx], bx
        mov [cs:r_cx], cx
        mov [cs:r_dx], dx
        mov [cs:r_si], si
        mov [cs:r_di], di
        mov [cs:r_bp], bp
        mov [cs:r_ds], ds
        mov [cs:r_es], es
        ret

hooked: mov [cs:entry], bp
        pop bp
        call save
        push bp
        mov bp, sp
        mov ax, [bp+2]
        mov [cs:r_ip], ax
        mov ax, [bp+4]
        mov [cs:r_cs], ax
        mov ax, [bp+6]
        mov [cs:r_fl], ax
        pop bp
        IN_
        mov si, [entry]
        mov eax, [si]
        mov [target], eax
        mov ax, [r_ax]
        mov [fn], ax
        call wanted                     ; al: 0 no, 1 yes, 2 it does not come back
        push ax
        cmp al, 0
        je .out
        call put_call
        pop ax
        push ax
        cmp al, 2
        je .now
        cmp word [n], MAXREC - 6
        jae .now
        call ticks
        sub ax, [tflush]
        cmp ax, 4
        jb .out
.now:   call flush
.out:   pop ax
        cmp al, 1
        je .call
        OUT_
        jmp far [cs:target]
.call:  OUT_
        push word [cs:entry]
        push word [cs:cseq]
        push word [cs:r_ax]
        cmp word [cs:entry], tab
        jne .go
        cmp byte [cs:r_ax+1], 4Bh       ; a child runs inside it
        je .go
        inc word [cs:depth]
.go:    push word [cs:r_fl]
        call far [cs:target]
        pushf
        cli
        call save
        push bp
        mov bp, sp                      ; +2 flags, +4 ax, +6 seq, +8 entry, +10 ip, +12 cs, +14 fl
        mov ax, [bp+2]
        mov [cs:r_fl], ax
        mov [bp+14], al
        mov ax, [bp+4]
        mov [cs:fn], ax
        mov ax, [bp+6]
        mov [cs:cseq], ax
        mov ax, [bp+8]
        mov [cs:entry], ax
        mov ax, [bp+10]
        mov [cs:r_ip], ax
        mov ax, [bp+12]
        mov [cs:r_cs], ax
        cmp word [bp+8], tab
        jne .nd
        cmp byte [bp+5], 4Bh
        je .nd
        dec word [cs:depth]
.nd:    pop bp
        add sp, 8
        cmp byte [cs:busy], 0
        jne .busy
        IN_
        call put_answer
        OUT_
        iret
.busy:  mov ax, [cs:r_ax]
        iret

; which calls are worth a record: not the ones a program spins on
wanted: cmp word [left], 0
        je .no
        mov ax, [fn]
        mov bl, [si+4]
        cmp bl, 20h
        je .end
        cmp bl, 27h
        je .end
        cmp bl, 21h
        jne .n21
        cmp ah, 4Ch
        je .end
        cmp ah, 31h
        je .end
        cmp ah, 0
        je .end
        cmp ah, 0Bh
        je .no
        cmp ah, 2Ch
        je .no
        cmp ah, 2Ah
        je .no
        cmp ah, 6
        jne .f
        cmp byte [r_dx], 0FFh
        je .no
.f:     cmp ah, 3Ch
        jb .same
        cmp ah, 42h
        ja .same
        jmp .yes
.n21:   cmp bl, 10h
        jne .n10
        cmp ah, 0
        je .same
        cmp ah, 5
        je .same
        cmp ah, 0Fh
        je .same
        cmp ah, 11h
        jb .no
        jmp .same
.n10:   cmp bl, 33h
        jne .n33
        cmp ax, 0
        je .same
        cmp ax, 7
        jb .no
        cmp ax, 0Bh
        je .no
        jmp .same
.n33:   cmp bl, 2Fh
        jne .n2f
        cmp ax, 1680h
        je .no
        jmp .same
.n2f:   cmp ah, 4Fh                     ; 15h: the keyboard's own, the joystick, waits
        je .no
        cmp ah, 84h
        je .no
        cmp ah, 86h
        je .no
        cmp ah, 90h
        je .no
        cmp ah, 91h
        je .no
.same:  mov dx, [r_ip]                  ; the same call from the same place: three times
        cmp ax, [l_ax]
        jne .new
        cmp dx, [l_ip]
        jne .new
        mov dx, [r_dx]
        cmp dx, [l_dx]
        jne .new
        cmp byte [same], 3
        jae .no
        inc byte [same]
        jmp .yes
.new:   mov byte [same], 0
        mov [l_ax], ax
        mov dx, [r_ip]
        mov [l_ip], dx
        mov dx, [r_dx]
        mov [l_dx], dx
.yes:   mov al, 1
        ret
.end:   mov al, 2
        ret
.no:    mov al, 0
        ret

ticks:  push ds
        push 40h
        pop ds
        mov ax, [6Ch]
        pop ds
        ret

slot:   mov di, [n]                     ; es:di = the next record
        shl di, 5
        add di, buf
        inc word [n]
        dec word [left]
        push cs
        pop es
        call ticks
        mov [tlog], ax
        ret

regs:   mov ax, [cseq]
        stosw
        mov si, r_ax
        mov cx, 11
        rep movsw
        ret

put_call:
        inc word [seq]
        mov ax, [seq]
        mov [cseq], ax
        call slot
        mov si, [entry]
        mov al, [si+4]
        mov ah, 0
        mov bl, al
        stosw
        push bx
        call regs
        xor eax, eax
        stosd
        stosw
        pop bx
        cmp bl, 21h
        jne .r
        mov ah, [fn+1]
        cmp ah, 40h
        jne .s
        mov cx, [r_cx]
        jmp sum
.s:     mov dx, [r_dx]
        mov si, names
.l:     lodsb
        cmp al, 0
        je .r
        cmp al, ah
        jne .l
        cmp ah, 6Ch
        jne .g
        mov dx, [r_si]
.g:     call slot
        mov ax, 0221h
        stosw
        mov ax, [cseq]
        stosw
        push ds
        mov ds, [r_ds]
        mov si, dx
        mov cx, 28
.c:     lodsb
        stosb
        cmp al, 0
        je .z
        loop .c
        jmp .d
.z:     dec cx
        rep stosb
.d:     pop ds
.r:     ret
names:  db 39h, 3Ah, 3Bh, 3Ch, 3Dh, 41h, 43h, 4Bh, 4Eh, 56h, 5Bh, 6Ch, 0

put_answer:
        cmp word [n], MAXREC            ; an answer always finds room: calls stop at MAXREC-6
        jae .r
        call slot
        mov si, [entry]
        mov al, [si+4]
        mov ah, 1
        push ax
        stosw
        call regs
        xor eax, eax
        stosd
        stosw
        pop ax
        cmp al, 21h
        jne .r
        cmp byte [fn+1], 3Fh
        jne .r
        test byte [r_fl], 1
        jnz .r
        mov cx, [r_ax]
        jmp sum
.r:     ret

sum:    mov [es:di-2], cx               ; two sums of cx bytes at the caller's ds:dx
        jcxz .r
        push ds
        mov si, [r_dx]
        mov ds, [r_ds]
        xor bx, bx
        xor dx, dx
        mov ah, 0
.l:     lodsb
        add bx, ax
        add dx, bx
        loop .l
        pop ds
        mov [es:di-6], bx
        mov [es:di-4], dx
.r:     ret

call21: pushf
        call far [cs:tab]
        ret

flush:  cmp word [n], 0
        je .r
        mov byte [busy], 1
        mov ah, 51h
        call call21
        push bx
        mov ah, 50h
        mov bx, cs
        call call21
        mov ax, 3D02h                   ; opened and closed each time: no handle of
        mov dx, name                    ; ours in the way, and the size is on the disk
        call call21
        jc .no
        mov bx, ax
        mov ax, 4202h
        xor cx, cx
        xor dx, dx
        call call21
        mov ah, 40h
        mov cx, [n]
        shl cx, 5
        mov dx, buf
        call call21
        mov ah, 3Eh
        call call21
.no:    pop bx
        mov ah, 50h
        call call21
        cli
        mov word [n], 0
        call ticks
        mov [tflush], ax
        mov byte [busy], 0
.r:     ret

h08:    pushf                           ; a program that has gone quiet: write what there is
        call far [cs:old08]
        cli
        cmp byte [cs:busy], 0
        jne .r
        cmp word [cs:n], 0
        je .r
        cmp word [cs:depth], 0
        jne .r
        push ax
        call ticks
        sub ax, [cs:tlog]
        cmp ax, 9
        pop ax
        jb .r
        call save
        IN_
        call flush
        OUT_
.r:     iret

stay:   mov byte [busy], 0              ; from here on the buffer is a buffer
        mov ax, 3100h
        int 21h

        times 256 dw 0
stk:
buf:                                    ; MAXREC records, over the start-up code

start:  mov ah, 3Ch
        xor cx, cx
        mov dx, name
        int 21h
        jc .bad
        mov bx, ax
        mov ax, cs
        mov [first+4], ax
        mov ah, 40h
        mov cx, 32
        mov dx, first
        int 21h
        mov ah, 3Eh
        int 21h
        cli
        push 0
        pop es
        mov si, tab
        mov di, where
        mov cx, 7
.v:     mov bx, [si+4]
        shl bx, 2
        mov eax, [es:bx]
        mov [si], eax
        test eax, 0FFFF0000h
        jz .skip
        mov ax, [di]
        mov [es:bx], ax
        mov [es:bx+2], cs
.skip:  add si, 8
        add di, 2
        loop .v
        mov eax, [es:8*4]
        mov [old08], eax
        mov word [es:8*4], h08
        mov [es:8*4+2], cs
        sti
        mov dx, buf + MAXREC * 32 + 15
        shr dx, 4
        jmp stay
.bad:   mov ax, 4C01h
        int 21h
where:  dw h21, h10, h2F, h33, h15, h20, h27
first:  db 0, 3
        times 30 db 0
