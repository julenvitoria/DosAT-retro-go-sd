; tests/test_mod_retrogo.py's guest: two INT 21h calls that only a loadable
; module answers (x86_mod.h; both are in mods/dos21.c). Parks with AX=C0DEh and
; BX = DL from AH=37h ('/'), or AX=BADxh naming the call that failed.
        org 0x100
        mov ah, 0x67                    ; set handle count: module DOS21
        mov bx, 20
        int 0x21
        mov si, 0xBAD1
        jc fail
        mov ax, 0x3700                  ; switch character: same module
        int 0x21
        mov si, 0xBAD2
        cmp al, 0
        jne fail
        cmp dl, '/'
        jne fail
        xor bh, bh
        mov bl, dl
        mov ax, 0xC0DE
park:   sti
        jmp park
fail:   mov ax, si
        jmp park
