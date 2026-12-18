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

again:  mov word [step], 0xBAD4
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

        inc bp
        sti                             ; wait for the timer, as a game's frame
        hlt                             ; does: an all-HLE loop gives the core
        jmp again                       ; no frame boundary for a minute in gwemu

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
