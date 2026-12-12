; tests/test_mod_retrogo.py's guest: INT 21h / INT 10h calls that only a
; loadable module answers (x86_mod.h), from THREE modules, then the first
; module again -- all three must end up resident side by side and the last
; call must not reread anything. Parks with AX=C0DEh and BX = DL from AH=37h
; ('/'), or AX=BADxh naming the call that failed.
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
        push dx
        mov dx, fcb                     ; FCB open of a missing file: module FCB
        mov ah, 0x0F
        int 0x21
        pop dx
        mov si, 0xBAD3
        cmp al, 0xFF                    ; "not found" (no module: AL=01h)
        jne fail
        push dx
        mov ax, 0x0DFF                  ; read pixel 0,0 in text mode: VBIOS
        xor cx, cx
        xor dx, dx
        int 0x10
        pop dx
        mov si, 0xBAD4
        cmp al, 0                       ; answered (unanswered: AL stays FFh)
        jne fail
        mov ax, 0x3700                  ; DOS21 again: still resident
        int 0x21
        mov si, 0xBAD5
        cmp dl, '/'
        jne fail
        xor bh, bh
        mov bl, dl
        mov ax, 0xC0DE
park:   sti
        jmp park
fail:   mov ax, si
        jmp park
fcb:    db 0, "NOFILE  XYZ"
        times 25 db 0
