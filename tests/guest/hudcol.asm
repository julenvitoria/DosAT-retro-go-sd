; tests/test_hud_retrogo.py's guest: every colour of a 256-colour table on the
; screen, in cells of 8x8 spread so that each one is in four places, through every
; path the core paints such a picture by. SPACE = the next screen; the number of
; the one that is up is at 0040:00F0, FFh while it is being drawn.
;
;   1  mode 13h, one straight copy          4  Mode Y, two pages, flipping
;   2  mode 13h, display start at row 8     5  Mode X, 240 rows
;   3  Mode Y, one page                     6  mode 12h, DAC 64..79 by Colour Select
;
; HUDCOL n starts at screen n. pal.bin is the test's: 768 bytes, 6 bits each.
        org 0x100
        mov al, [0x82]                  ; "HUDCOL n"
        sub al, '1'
        cmp al, 6
        jb .first
        xor al, al
.first: mov [scr], al

next:   mov ax, 0x40
        mov fs, ax
        mov byte [fs:0xF0], 0xFF
        mov byte [flips], 0
        movzx bx, byte [scr]
        add bx, bx
        call [table+bx]
        call palette
        mov al, [scr]
        inc al
        mov [fs:0xF0], al

wait_key:
        mov dx, 0x3DA                   ; once a refresh
.in:    in al, dx
        test al, 8
        jnz .in
.out:   in al, dx
        test al, 8
        jz .out
        inc word [frames]
        cmp byte [flips], 0
        je .key
        test word [frames], 7
        jnz .key
        xor byte [page], 0x40           ; pages at 0 and 4000h, as Doom's
        mov dx, 0x3D4
        mov al, 0x0C
        mov ah, [page]
        out dx, ax
.key:   mov ah, 1
        int 0x16
        jz wait_key
        xor ah, ah
        int 0x16
        cmp al, ' '                     ; the volume keys reach the guest too
        jne wait_key
        mov al, [scr]
        inc al
        cmp al, 6
        jb .set
        xor al, al
.set:   mov [scr], al
        jmp next

; Two other palettes first, a few refreshes each: from the third on the core
; sends one by its short way (clut_push256(), src/main.c).
palette:
        mov bl, 2
.next:  mov dx, 0x3C8
        xor al, al
        out dx, al
        inc dx
        mov si, pal
        mov cx, 768
.p:     lodsb
        xor al, bl
        out dx, al
        loop .p
        dec bl
        js .done
        mov cx, 12
        mov dx, 0x3DA
.in:    in al, dx
        test al, 8
        jnz .in
.out:   in al, dx
        test al, 8
        jz .out
        loop .in
        jmp .next
.done:  ret

; ---- the picture, linear: ES:DI, CX rows
cells:  xor dx, dx
.row:   push cx
        mov ax, dx
        shr ax, 3
        mov bl, 40
        mul bl
        mov bh, 40
.cell:  mov ah, al
        mov cx, [words]
        rep stosw
        inc al
        dec bh
        jnz .cell
        pop cx
        inc dx
        loop .row
        ret

s13:    mov ax, 0x13
        int 0x10
        mov ax, 0xA000
        mov es, ax
        mov word [words], 4             ; 8 pixels
        xor di, di
        mov cx, 200
        jmp cells

s13pan: call s13
        mov dx, 0x3D4                   ; 8 rows of 80 plane offsets
        mov ax, 0x020C
        out dx, ax
        mov ax, 0x800D
        out dx, ax
        ret

unchain:
        mov ax, 0x13
        int 0x10
        mov ax, 0xA000
        mov es, ax
        mov dx, 0x3C4
        mov ax, 0x0604                  ; chain 4 off
        out dx, ax
        mov ax, 0x0F02                  ; all four planes
        out dx, ax
        mov dx, 0x3D4
        mov ax, 0x0014
        out dx, ax
        mov ax, 0xE317
        out dx, ax
        mov word [words], 1             ; 2 bytes, 8 pixels
        ret

sy:     call unchain
        xor di, di
        mov cx, 200
        jmp cells

syflip: call unchain
        mov byte [flips], 1
        mov byte [page], 0
        xor di, di
        mov cx, 200
        call cells
        mov di, 0x4000
        mov cx, 200
        jmp cells

sx:     call unchain
        mov dx, 0x3C4
        mov ax, 0x0100
        out dx, ax
        mov dx, 0x3C2
        mov al, 0xE3
        out dx, al
        mov dx, 0x3C4
        mov ax, 0x0300
        out dx, ax
        mov dx, 0x3D4
        mov al, 0x11
        out dx, al
        inc dx
        in al, dx
        and al, 0x7F
        out dx, al
        dec dx
        mov si, crtc240
        mov cx, 8
.c:     lodsw
        out dx, ax
        loop .c
        xor di, di
        mov cx, 240
        jmp cells

s12:    mov ax, 0x12
        int 0x10
        mov ax, 0xA000
        mov es, ax
        mov dx, 0x3DA
        in al, dx
        mov dx, 0x3C0
        xor cx, cx
.a:     mov al, cl                      ; colour n -> n
        out dx, al
        out dx, al
        inc cx
        cmp cl, 16
        jb .a
        mov al, 0x14                    ; Colour Select: bits 7-6 of the entry = 01
        out dx, al
        mov al, 4
        out dx, al
        mov al, 0x20
        out dx, al
        mov dx, 0x3CE
        mov ax, 0x0205                  ; write mode 2: the byte is the colour
        out dx, ax
        mov ax, 0xFF08
        out dx, ax
        xor di, di
        xor dx, dx
.row:   xor cx, cx
.byte:  mov ax, dx
        shr ax, 4
        mov bx, cx
        shr bx, 1
        add ax, bx
        and al, 15
        stosb
        inc cx
        cmp cx, 80
        jb .byte
        inc dx
        cmp dx, 480
        jb .row
        ret

crtc240 dw 0x0D06, 0x3E07, 0x4109, 0xEA10, 0xAC11, 0xDF12, 0xE715, 0x0616
table   dw s13, s13pan, sy, syflip, sx, s12
words   dw 4
frames  dw 0
scr     db 0
flips   db 0
page    db 0
pal     incbin "pal.bin"
