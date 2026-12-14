; tests/test_folder_retrogo.py's INSTALLER guest (folder core): SETUP.COM on
; a CD image, started from D: by the launcher (`d:` then `SETUP`), with drive
; A: a folder inside C: (`mount a DISCOS\DISCO1`). What a game's installer
; does. Parks with AX=C0DEh, or AX=BADxh naming the step that failed:
;   BAD1  AH=19h says D: -- the launch started on the CD
;   BAD2  the environment's program path is D:\SETUP.COM
;   BAD3  EXEC CHILD.COM, relative, so off the CD; its exit code is 5Ah
;   BAD4  open and read A:\DISK.ID: DISCO1
;   BAD5  select A: (AH=0Eh), AH=19h says A:, DISK.ID relative, AH=47h on A:
;         is the root; select C: again and AH=19h says C:
;   BAD6  MD C:\GAME, write C:\GAME\DISK.ID, read it back
;   BAD7  find first A:\*.ID finds DISK.ID
;   BAD8  AH=43h on "C:\GAME\" (its separator kept) is a directory
;   BAD9  EXEC C:\COMMAND.COM "/C D:\CHILD" runs CHILD.COM (exit 5Ah), and
;         a bare COMMAND.COM "exits" 0 -- there is no COMMAND.COM to run
;   BADA  find first C:\GAME\*.* with the directory bit returns "." -- a
;         subdirectory always holds it on DOS -- while C:\GAME\ finds
;         NOTHING (the name after the separator is empty): Dark Forces'
;         installer tests a directory with both
        org 0x100
        mov sp, stack_top
        mov si, 0xBAD1
        mov ah, 0x19
        int 0x21
        cmp al, 3
        jne fail

        mov si, 0xBAD2                  ; argv[0] after the environment
        mov es, [0x2C]
        xor di, di
.env:   cmp word [es:di], 0
        je .envend
        inc di
        jmp .env
.envend:
        add di, 4                       ; the double NUL, then the count word
        mov si, want_argv
        mov cx, want_argv_len
        repe cmpsb
        mov si, 0xBAD2
        jne fail
        push cs
        pop es

        mov si, 0xBAD3
        mov ah, 0x4A                    ; keep 64 KB, give the rest back
        mov bx, 0x1000
        int 0x21
        jc fail
        mov [pb_tail + 2], cs
        mov [pb_fcb1 + 2], cs
        mov [pb_fcb2 + 2], cs
        mov ax, 0x4B00
        mov dx, f_child
        mov bx, pblock
        int 0x21
        mov si, 0xBAD3
        jc fail
        push cs
        pop ds
        push cs
        pop es
        mov ah, 0x4D
        int 0x21
        cmp al, 0x5A
        jne fail

        mov si, 0xBAD4
        mov dx, f_aid
        call readid
        jc fail

        mov si, 0xBAD5
        mov ah, 0x0E
        mov dl, 0
        int 0x21
        mov ah, 0x19
        int 0x21
        cmp al, 0
        jne fail
        mov dx, f_id
        call readid
        jc fail
        mov ah, 0x47
        mov dl, 0
        mov si, buf
        mov byte [buf], 'X'
        int 0x21
        mov si, 0xBAD5
        jc fail
        cmp byte [buf], 0
        jne fail
        mov ah, 0x0E
        mov dl, 2
        int 0x21
        mov ah, 0x19
        int 0x21
        cmp al, 2
        jne fail

        mov si, 0xBAD6
        mov ah, 0x39
        mov dx, f_game
        int 0x21
        jc fail
        mov ah, 0x3C
        xor cx, cx
        mov dx, f_cid
        int 0x21
        jc fail
        mov bx, ax
        mov ah, 0x40
        mov cx, id_len
        mov dx, id_txt
        int 0x21
        jc fail
        mov ah, 0x3E
        int 0x21
        mov dx, f_cid
        call readid
        jc fail

        mov si, 0xBAD7
        mov ah, 0x4E
        xor cx, cx
        mov dx, f_wild
        int 0x21
        jc fail
        mov cx, 8
        mov si, 0x80 + 0x1E             ; the name in the default DTA
        mov di, want_name
        repe cmpsb
        mov si, 0xBAD7
        jne fail

        mov si, 0xBAD8                  ; an installer's "is it there?"
        mov ax, 0x4300
        mov dx, f_gameslash
        int 0x21
        jc fail
        test cl, 0x10
        jz fail

        mov si, 0xBAD9                  ; system("D:\CHILD")
        mov word [pb_tail], cc_tail
        mov ax, 0x4B00
        mov dx, f_comspec
        mov bx, pblock
        int 0x21
        mov si, 0xBAD9
        jc fail
        push cs
        pop ds
        push cs
        pop es
        mov ah, 0x4D
        int 0x21
        cmp al, 0x5A
        jne fail
        mov word [pb_tail], cmdtail     ; a bare shell
        mov ax, 0x4B00
        mov dx, f_comspec
        mov bx, pblock
        int 0x21
        mov si, 0xBAD9
        jc fail
        push cs
        pop ds
        push cs
        pop es
        mov ah, 0x4D
        int 0x21
        cmp al, 0
        jne fail

        mov si, 0xBADA                 ; "is C:\GAME there?" as DF asks it
        mov ah, 0x1A                    ; the PSP's own DTA again (EXEC moved it)
        mov dx, 0x80
        int 0x21
        mov ah, 0x4E
        mov cx, 0x16
        mov dx, f_gamewild
        int 0x21
        jc fail
        cmp word [0x80 + 0x1E], '.'     ; ".", then a NUL
        jne fail
        mov ah, 0x4E
        mov cx, 0x16
        mov dx, f_gameslash
        int 0x21
        jnc fail

        mov ax, 0xC0DE
park:   sti
        jmp park
fail:   mov ax, si
        jmp park

; Open DS:DX, read it and compare with "DISCO1". CF on any difference.
readid: mov ax, 0x3D00
        int 0x21
        jc .r
        mov bx, ax
        mov ah, 0x3F
        mov cx, 16
        mov dx, buf
        int 0x21
        pushf
        push ax
        mov ah, 0x3E
        int 0x21
        pop ax
        popf
        jc .r
        cmp ax, id_len
        jne .bad
        push si
        mov cx, id_len
        mov si, id_txt
        mov di, buf
        repe cmpsb
        pop si
        jne .bad
        clc
.r:     ret
.bad:   stc
        ret

want_argv:     db "D:\SETUP.COM", 0
want_argv_len  equ $ - want_argv
want_name:     db "DISK.ID", 0
f_child:       db "CHILD.COM", 0
f_aid:         db "A:\DISK.ID", 0
f_id:          db "DISK.ID", 0
f_game:        db "C:\GAME", 0
f_gameslash:   db "C:\GAME\", 0
f_gamewild:    db "C:\GAME\*.*", 0
f_cid:         db "C:\GAME\DISK.ID", 0
f_wild:        db "A:\*.ID", 0
id_txt:        db "DISCO1"
id_len         equ $ - id_txt
cmdtail:       db 0, 13
f_comspec:     db "C:\COMMAND.COM", 0
cc_tail:       db cc_len
cc_txt:        db " /C D:\CHILD"
cc_len         equ $ - cc_txt
               db 13
fcb:           times 16 db 0
pblock:        dw 0                     ; the parent's environment
pb_tail:       dw cmdtail, 0
pb_fcb1:       dw fcb, 0
pb_fcb2:       dw fcb, 0
buf:           times 80 db 0
               times 256 db 0
stack_top:
