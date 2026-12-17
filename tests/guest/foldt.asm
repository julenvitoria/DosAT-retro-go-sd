; tests/test_folder_retrogo.py's guest: what a game does with its folder
; (x86_hostfs.c), through INT 21h. Parks with AX=C0DEh, or AX=BADxh naming
; the step that failed:
;   BAD1  open READ.TXT (put on the card by the test)
;   BAD2  read it: the bytes the test wrote
;   BAD3  create OUT.TXT and write to it
;   BAD4  reopen OUT.TXT and read back what was written
;   BAD5  find first *.TXT
;   BAD6  MD SUB, then create SUB\X.TXT and write to it
;   BAD7  the free disk space (AH=36h): clusters of 32 KB or less (the
;         gwemu card is too small to show the 2 GB clamp itself)
;   BAD8  open and read D:\README.TXT: the CD image IN THE TITLE'S FOLDER
;         (C:\CD\FOLDT.ISO, mounted by the launcher's imgmount line)
        org 0x100
        mov si, 0xBAD1
        mov ax, 0x3D00                  ; open READ.TXT, read only
        mov dx, f_read
        int 0x21
        jc fail
        mov bx, ax
        mov si, 0xBAD2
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
        mov si, 0xBAD2
        jne fail
        mov ah, 0x3E
        int 0x21

        mov si, 0xBAD3
        mov ah, 0x3C                    ; create OUT.TXT
        xor cx, cx
        mov dx, f_out
        int 0x21
        jc fail
        mov bx, ax
        mov ah, 0x40
        mov cx, out_len
        mov dx, out_txt
        int 0x21
        jc fail
        cmp ax, out_len
        jne fail
        mov ah, 0x3E
        int 0x21
        jc fail

        mov si, 0xBAD4
        mov ax, 0x3D00
        mov dx, f_out
        int 0x21
        jc fail
        mov bx, ax
        mov ah, 0x3F
        mov cx, 64
        mov dx, buf
        int 0x21
        jc fail
        cmp ax, out_len
        jne fail
        mov cx, out_len
        mov si, out_txt
        mov di, buf
        repe cmpsb
        mov si, 0xBAD4
        jne fail
        mov ah, 0x3E
        int 0x21

        mov si, 0xBAD5
        mov ah, 0x4E                    ; find first *.TXT
        xor cx, cx
        mov dx, f_wild
        int 0x21
        jc fail

        mov si, 0xBAD6
        mov ah, 0x39                    ; MD SUB
        mov dx, f_sub
        int 0x21
        jc fail
        mov ah, 0x3C
        xor cx, cx
        mov dx, f_subx
        int 0x21
        jc fail
        mov bx, ax
        mov ah, 0x40
        mov cx, out_len
        mov dx, out_txt
        int 0x21
        jc fail
        mov ah, 0x3E
        int 0x21
        jc fail

        mov si, 0xBAD7
        mov ah, 0x36                    ; free space on the current drive
        xor dl, dl
        int 0x21
        cmp ax, 0xFFFF
        je fail
        mul cx                          ; DX:AX = bytes per cluster
        or dx, dx
        jnz fail                        ; a cluster past 64 KB
        cmp ax, 0x8000
        ja fail                         ; clusters stop at 32 KB

        mov si, 0xBAD8
        mov ax, 0x3D00                  ; D:\README.TXT, off the CD image
        mov dx, f_cd
        int 0x21
        jc fail
        mov bx, ax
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
        mov si, 0xBAD8
        jne fail
        mov ah, 0x3E
        int 0x21

        mov ax, 0xC0DE
park:   sti
        jmp park
fail:   mov ax, si
        jmp park

f_read: db "READ.TXT", 0
f_out:  db "OUT.TXT", 0
f_wild: db "*.TXT", 0
f_sub:  db "SUB", 0
f_subx: db "SUB\X.TXT", 0
f_cd:   db "D:\README.TXT", 0
cd_txt: db "DosAT CD test", 13, 10
cd_len equ $ - cd_txt
want:   db "DosAT folder test", 13, 10
want_len equ $ - want
out_txt: db "written by the guest", 13, 10
out_len equ $ - out_txt
buf:    times 64 db 0
