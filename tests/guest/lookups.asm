; tests/test_lookups.py's guest: names asked for again and again, and every way
; the answer changes in between (x86_hostfs.c, seen[] and the GHOST). A word a
; result at RES, in the order of the test's RESULTS. Run as dosbox1.asm is.
        bits 16
        org 0x3000
RES     equ 0x6000
BUF     equ 0x7000

%macro PUTW 1
        push di
        mov di, [cs:rp]
        mov [cs:di], %1
        add word [cs:rp], 2
        pop di
%endmacro
%macro ATTR 1                   ; 43h: the attributes, or FFxx with the error
        mov dx, %1
        call attr
%endmacro
%macro OPEN 2                   ; 3Dh, mode AL: BX the handle, or FFxx
        mov dx, %1
        mov ax, 0x3D00 | %2
        call open
%endmacro
%macro CLOSE 0
        mov ah, 0x3E
        int 0x21
%endmacro
%macro READ2 0                  ; the next two bytes
        call read2
%endmacro
%macro WRITE2 1
        mov dx, %1
        mov cx, 2
        mov ah, 0x40
        int 0x21
%endmacro
%macro SIZE 0                   ; 4202h
        xor cx, cx
        xor dx, dx
        mov ax, 0x4202
        int 0x21
        PUTW ax
%endmacro

start:  xor ax, ax
        mov ds, ax
        mov es, ax
        cld
        ; ---- a name that is not there, and then is -----------------------
        ATTR s_none
        ATTR s_none
        OPEN s_none, 0
        mov dx, s_none
        xor cx, cx
        mov ah, 0x3C
        int 0x21
        mov bx, ax
        WRITE2 s_ab
        CLOSE
        ATTR s_none
        OPEN s_none, 0
        READ2
        SIZE
        CLOSE
        ; ---- Duke Nukem 2's loop: 20 pictures out of a pack --------------
        mov si, 20
        xor bp, bp
.pic:   mov dx, s_loose
        mov ax, 0x4300
        int 0x21
        adc bp, 0
        mov dx, s_loose
        mov ax, 0x3D02
        int 0x21
        adc bp, 0
        mov dx, s_pack
        mov ax, 0x4300
        int 0x21
        mov dx, s_pack
        mov ax, 0x3D02
        int 0x21
        jc .bad
        mov bx, ax
        mov dx, si                      ; picture SI is at SI * 2
        shl dx, 1
        xor cx, cx
        mov ax, 0x4200
        int 0x21
        mov dx, BUF
        mov cx, 2
        mov ah, 0x3F
        int 0x21
        mov ax, si                      ; and holds its number twice
        mov ah, al
        cmp ax, [BUF]
        jne .bad
        inc bp
        CLOSE
.bad:   dec si
        jnz .pic
        PUTW bp                         ; 60
        ; ---- written to after it was kept open ---------------------------
        OPEN s_pack, 2
        WRITE2 s_ab
        CLOSE
        OPEN s_pack, 0
        READ2
        xor cx, cx                      ; grown at its end, by another open
        xor dx, dx
        CLOSE
        OPEN s_pack, 2
        SIZE
        WRITE2 s_ab
        CLOSE
        OPEN s_pack, 0
        SIZE
        CLOSE
        ; ---- renamed, truncated, deleted under the kept file -------------
        mov dx, s_pack
        mov di, s_new
        mov ah, 0x56
        int 0x21
        OPEN s_pack, 0
        OPEN s_new, 0
        READ2
        CLOSE
        mov dx, s_new
        xor cx, cx
        mov ah, 0x3C
        int 0x21
        mov bx, ax
        CLOSE
        OPEN s_new, 0
        SIZE
        CLOSE
        mov dx, s_new
        mov ah, 0x41
        int 0x21
        ATTR s_new
        OPEN s_new, 0
        ; ---- a folder made and removed -----------------------------------
        ATTR s_dir
        mov dx, s_dir
        mov ah, 0x39
        int 0x21
        ATTR s_dir
        mov dx, s_dir
        mov ah, 0x3A
        int 0x21
        ATTR s_dir
        ; ---- a kept file beside others: three open, closed in turn -------
        OPEN s_none, 0
        mov si, bx
        OPEN s_ini, 0
        READ2
        CLOSE
        mov bx, si
        READ2
        CLOSE
        OPEN s_ini, 0
        READ2
        CLOSE
        ; ---- saved over, as a game saves: asked for, made again, closed.
        ; The power may go at the HLT: the test reads the card itself -----
        OPEN s_none, 2
        CLOSE
        ATTR s_none
        mov dx, s_none
        xor cx, cx
        mov ah, 0x3C
        int 0x21
        mov bx, ax
        WRITE2 s_save
        WRITE2 s_save
        WRITE2 s_save
        CLOSE
        OPEN s_ini, 2                   ; and one written in place
        WRITE2 s_save
        CLOSE
        hlt

attr:   mov ax, 0x4300
        int 0x21
        jnc .ok
        mov cx, ax
        mov ch, 0xFF
.ok:    PUTW cx
        ret
open:   int 0x21
        mov bx, ax
        jnc .ok
        mov bh, 0xFF
        PUTW bx
        ret
.ok:    mov ax, 1
        PUTW ax
        ret
read2:  mov word [BUF], 0
        mov dx, BUF
        mov cx, 2
        mov ah, 0x3F
        int 0x21
        mov ax, [BUF]
        PUTW ax
        ret

rp      dw RES
s_none  db "NONE.DAT", 0
s_loose db "ACTORS.MNI", 0
s_pack  db "PACK.CMP", 0
s_new   db "NEW.CMP", 0
s_dir   db "SUB", 0
s_ini   db "TEST.INI", 0
s_ab    db "AB"
s_save  db "SV"
