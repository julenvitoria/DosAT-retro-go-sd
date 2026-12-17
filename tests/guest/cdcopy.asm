; tests/test_cd_retrogo.py's guest: a .COM that reads the CD the way a game
; does -- MSCDEX for the letter, then plain INT 21h on D: -- and parks with
; its verdict in registers: AX=C0DEh and BX = 16-bit byte sum of what it read,
; or AX=BADxh naming the step that failed. The host reads EAX/EBX off the core.
        bits 16
        org 0x100

start:
        mov ax, 0x1500
        xor bx, bx
        int 0x2f
        mov ax, 0xBAD1
        cmp bx, 1
        jne park
        cmp cx, 3
        jne park
        mov ax, 0x3D00                  ; open D:\DATA\LEVEL1.DAT
        mov dx, n_level
        int 0x21
        mov bp, ax
        mov ax, 0xBAD2
        jc park
        mov bx, bp
        mov ah, 0x3F                    ; read 3000 bytes: across a sector
        mov cx, 3000
        mov dx, buf
        int 0x21
        mov si, ax
        mov ax, 0xBAD3
        jc park
        cmp si, 3000
        jne park
        mov bx, bp
        mov ah, 0x3E
        int 0x21
        mov ah, 0x0E                    ; D: current, then a relative open
        mov dl, 3
        int 0x21
        mov ah, 0x3B
        mov dx, n_data
        int 0x21
        mov ax, 0xBAD4
        jc park
        mov ax, 0x3D00
        mov dx, n_rel
        int 0x21
        mov ax, 0xBAD5
        jc park
        mov si, buf                     ; the verdict: the byte sum
        mov cx, 3000
        xor bx, bx
        xor ah, ah
sum:    lodsb
        add bx, ax
        loop sum
        mov ax, 0xC0DE
park:   sti
        jmp park

n_level: db "D:\DATA\LEVEL1.DAT", 0
n_data:  db "\DATA", 0
n_rel:   db "LEVEL1.DAT", 0
buf:
