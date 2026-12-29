; tests/test_folder_retrogo.py's "sleep" guest: files HELD OPEN while the
; console sleeps (POWER in a game, x86_sleep_flush/x86_sleep_wake in
; src/main.c). It opens three handles once and never closes them, then loops
; for ever: read READ.TXT from 0, write the loop count into OUT.TXT and read it
; back, read D:\README.TXT off the CD image in the folder. BP counts the loops.
; On a failure it parks with AX = the step:
;   BAD1  open READ.TXT          BAD4  read READ.TXT through the held handle
;   BAD2  create OUT.TXT         BAD5  write/read back OUT.TXT
;   BAD3  open D:\README.TXT     BAD6  read D:\README.TXT
; A core that does not reopen its files after the sleep fails BAD4..BAD6 on
; the first loop after waking.
;
; The "savestate" scenario boots it twice. The first boot runs as above and,
; once its three handles are open, leaves MARK.TXT on the card. The second
; boot finds MARK.TXT and does NOT run the loop: it holds MARK.TXT and three
; more READ.TXT handles open -- so this session's open-file table is laid out
; differently from the saved one -- and parks with AX=5A5Ah until the test
; loads the state the first boot saved. A core that does not save the folder's
; open files then reads and writes the wrong files and fails BAD4..BAD6.
;
; Memory too, with "M" in the command tail (the savestate scenario; 2026-12-19, when the state went to the card in 32 KB pieces):
; before the files, the first boot fills conventional memory from the first
; 64 KB line above the program up to A000h with a pattern -- some 512 KB, more
; dirty pages -- copies the first 128 KB of it into an XMS block, which
; reaches the state as the XMS store, and writes 768 KB of EMS, whose pages are
; pager pages too: with the 512 KB, more than the pager has frames (210 at
; most), so part of it is in the pagefile and reaches the state as pagefile
; records. Every 64 loops it reads all three back and compares every word; a
; mismatch parks with
;   BAD7  XMS missing / allocate / move     BAD8  memory, XMS or EMS differs
;   BAD9  EMS frame / allocate / map
;
; And the x87 (2026-12-29): the first boot leaves in it a control word that is not the
; default, a 64-bit integer no double holds, pi, a zero, -1/3 and three empty registers,
; and keeps the FNSAVE of that. Every loop saves and restores it and compares: BADA. The
; second boot never touches it, so what is there after the load is the state's.
        org 0x100
        mov ax, 0x3D00                  ; second boot?
        mov dx, f_mark
        int 0x21
        jc first
        mov cx, 3
.more:  push cx
        mov ax, 0x3D00
        mov dx, f_read
        int 0x21
        pop cx
        loop .more
        mov ax, 0x5A5A
.wait:  sti
        hlt
        jmp .wait

first:  xor bp, bp
        fninit
        fldcw [xcw]
        fild qword [xbig]
        fldpi
        fldz
        fld1
        fidiv word [xm3]
        fnsave [x87_0]
        frstor [x87_0]
        cmp byte [0x80], 0              ; "M" in the command tail: the memory part
        je .nomem
        mov byte [mem], 1
        call fill
.nomem:
        mov word [step], 0xBAD1
        mov ax, 0x3D00
        mov dx, f_read
        int 0x21
        jc fail
        mov [h_read], ax
        mov word [step], 0xBAD2
        mov ah, 0x3C
        xor cx, cx
        mov dx, f_out
        int 0x21
        jc fail
        mov [h_out], ax
        mov word [step], 0xBAD3
        mov ax, 0x3D00
        mov dx, f_cd
        int 0x21
        jc fail
        mov [h_cd], ax
        mov ah, 0x3C                    ; MARK.TXT: the next boot is the second
        xor cx, cx
        mov dx, f_mark
        int 0x21
        jc fail
        mov bx, ax
        mov ah, 0x3E
        int 0x21

again:  mov word [step], 0xBADA
        fnsave [x87_1]
        frstor [x87_1]
        mov si, x87_0
        mov di, x87_1
        mov cx, 3                       ; control, status, tags; then the registers: the
        repe cmpsw                      ; rest is where the last instruction was
        jne fail
        add si, 8
        add di, 8
        mov cx, 40
        repe cmpsw
        jne fail

        mov word [step], 0xBAD4
        mov bx, [h_read]
        call rewind
        jc fail
        mov ah, 0x3F
        mov cx, 64
        mov dx, buf
        int 0x21
        jc fail
        cmp ax, want_len
        jne fail
        mov cx, want_len
        mov si, want
        mov di, buf
        repe cmpsb
        jne fail

        mov word [step], 0xBAD5
        mov bx, [h_out]
        call rewind
        jc fail
        mov [cnt], bp
        mov ah, 0x40
        mov cx, 2
        mov dx, cnt
        int 0x21
        jc fail
        cmp ax, 2
        jne fail
        call rewind
        jc fail
        mov word [buf], 0
        mov ah, 0x3F
        mov cx, 2
        mov dx, buf
        int 0x21
        jc fail
        cmp ax, 2
        jne fail
        cmp [buf], bp
        jne fail

        mov word [step], 0xBAD6
        mov bx, [h_cd]
        call rewind
        jc fail
        mov ah, 0x3F
        mov cx, 64
        mov dx, buf
        int 0x21
        jc fail
        cmp ax, cd_len
        jne fail
        mov cx, cd_len
        mov si, cd_txt
        mov di, buf
        repe cmpsb
        jne fail

        cmp byte [mem], 0
        je .nochk
        test bp, 63
        jnz .nochk
        call check
.nochk: inc bp
        sti                             ; wait for the timer, as a game's frame
        hlt                             ; does: an all-HLE loop gives the core
        jmp again                       ; no frame boundary for a minute in gwemu

; The pattern word at SEG:OFF is OFF ^ SEG ^ 5AA5h.
fill:   mov ax, cs                      ; the first 64 KB line above us
        add ax, 0x1FFF
        and ax, 0xF000
        mov [pseg], ax
        mov dx, ax
        cld
.fseg:  mov es, dx
        xor di, di
.fw:    mov ax, di
        xor ax, dx
        xor ax, 0x5AA5
        stosw
        test di, di
        jnz .fw
        add dx, 0x1000
        cmp dx, 0xA000
        jb .fseg
        push ds
        pop es
        mov word [step], 0xBAD7         ; XMS: detect, 128 KB, two 64 KB moves in
        mov ax, 0x4300
        int 0x2F
        cmp al, 0x80
        jne fail
        mov ax, 0x4310
        int 0x2F
        mov [xms], bx
        mov [xms+2], es
        push ds
        pop es
        mov ah, 0x09
        mov dx, XMS_KB
        call far [xms]
        cmp ax, 1
        jne fail
        mov [xh], dx
        mov word [mv_len], 0            ; 65536 bytes
        mov word [mv_len+2], 1
        mov word [mv_sh], 0             ; from conventional memory
        mov word [mv_so], 0
        mov ax, [pseg]
        mov [mv_so+2], ax
        mov ax, [xh]
        mov [mv_dh], ax
        mov word [mv_do], 0
        mov word [mv_do+2], 0
        mov cx, XMS_KB / 64
.xin:   push cx
        mov si, mv
        mov ah, 0x0B
        call far [xms]
        pop cx
        cmp ax, 1
        jne fail
        add word [mv_so+2], 0x1000
        inc word [mv_do+2]
        loop .xin
        mov word [step], 0xBAD9         ; EMS: frame, EMS_PAGES pages, fill
        mov ah, 0x41
        int 0x67
        test ah, ah
        jnz fail
        mov [eseg], bx
        mov ah, 0x43
        mov bx, EMS_PAGES
        int 0x67
        test ah, ah
        jnz fail
        mov [eh], dx
        xor cx, cx
.el:    call emap
        mov es, [eseg]
        xor di, di
        mov bx, cx                      ; the word at page L, OFF: OFF ^ (8000h+L) ^ 5AA5h
        add bx, 0x8000
.ew:    mov ax, di
        xor ax, bx
        xor ax, 0x5AA5
        stosw
        cmp di, 0x4000
        jb .ew
        inc cx
        cmp cx, EMS_PAGES
        jb .el
        push ds
        pop es
        ret

emap:   push cx                         ; logical page CX at physical page 0
        mov ax, 0x4400
        mov bx, cx
        mov dx, [eh]
        int 0x67
        pop cx
        test ah, ah
        jnz fail
        ret

check:  mov word [step], 0xBAD8
        mov dx, [pseg]
        cld
.cseg:  mov es, dx
        xor di, di
.cw:    mov ax, di
        xor ax, dx
        xor ax, 0x5AA5
        scasw
        jne fail
        test di, di
        jnz .cw
        add dx, 0x1000
        cmp dx, 0xA000
        jb .cseg
        push ds
        pop es
        xor cx, cx                      ; the XMS block, 4 KB at a time
.xc:    mov word [mv_len], 4096
        mov word [mv_len+2], 0
        mov ax, [xh]
        mov [mv_sh], ax
        mov ax, cx
        mov dx, 4096
        mul dx                          ; DX:AX = the offset in the block
        mov [mv_so], ax
        mov [mv_so+2], dx
        mov word [mv_dh], 0
        mov word [mv_do], xbuf
        mov [mv_do+2], ds
        push ax
        push dx
        push cx
        mov si, mv
        mov ah, 0x0B
        call far [xms]
        pop cx
        pop bx                          ; the 64 KB line it came from
        pop si                          ; and the offset in it
        cmp ax, 1
        jne fail
        shl bx, 12
        add bx, [pseg]
        mov di, xbuf
        push cx
        mov cx, 2048
.xw:    mov ax, si
        xor ax, bx
        xor ax, 0x5AA5
        scasw
        jne fail
        add si, 2
        loop .xw
        pop cx
        inc cx
        cmp cx, XMS_KB / 4
        jb .xc
        xor cx, cx                      ; the EMS pages
.ec:    call emap
        mov es, [eseg]
        xor di, di
        mov bx, cx
        add bx, 0x8000
.ecw:   mov ax, di
        xor ax, bx
        xor ax, 0x5AA5
        scasw
        jne fail
        cmp di, 0x4000
        jb .ecw
        inc cx
        cmp cx, EMS_PAGES
        jb .ec
        push ds
        pop es
        ret

rewind: mov ax, 0x4200                  ; BX to offset 0
        xor cx, cx
        xor dx, dx
        int 0x21
        ret

fail:   mov ax, [step]
park:   sti
        jmp park

step:   dw 0
cnt:    dw 0
h_read: dw 0
h_out:  dw 0
h_cd:   dw 0
f_read: db "READ.TXT", 0
f_out:  db "OUT.TXT", 0
f_mark: db "MARK.TXT", 0
f_cd:   db "D:\README.TXT", 0
cd_txt: db "DosAT CD test", 13, 10
cd_len equ $ - cd_txt
want:   db "DosAT folder test", 13, 10
want_len equ $ - want
buf:    times 64 db 0
xcw:    dw 0x0B7F                       ; round up, 64-bit mantissa, all masked
xbig:   dq 0x7123456789ABCDEF
xm3:    dw -3
x87_0:  times 94 db 0
x87_1:  times 94 db 0
XMS_KB  equ 128
mem:    db 0
EMS_PAGES equ 48
eseg:   dw 0
eh:     dw 0
pseg:   dw 0
xms:    dd 0
xh:     dw 0
mv:                                     ; the XMS move structure
mv_len: dd 0
mv_sh:  dw 0
mv_so:  dd 0
mv_dh:  dw 0
mv_do:  dd 0
        align 2
xbuf:                                   ; 4 KB past the end of the file
