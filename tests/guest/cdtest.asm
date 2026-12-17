; tests/test_cd.py's guest: drive D: and MSCDEX, exactly as a DOS program
; reaches them. Assembled by the test with nasm and loaded at 0000:3000.
; Every result is a word appended at RES (0x6000), in the order the test
; names them -- PUTW stores a register, CALLR stores AX and then FLAGS.
        bits 16
        org 0x3000

RES     equ 0x6000
BUF     equ 0x7000

%macro PUTW 1                   ; DI is the scratch: no result is ever in DI
        push di
        mov di, [rp]
        mov [di], %1
        add word [rp], 2
        pop di
%endmacro
%macro CALLR 0                  ; AX and FLAGS of the INT just made
        pushf
        PUTW ax
        pop ax
        PUTW ax
%endmacro

start:
        xor ax, ax
        mov ds, ax
        mov es, ax
        cld
        ; ---- MSCDEX ----------------------------------------------------
        mov ax, 0x1500                  ; installed?
        xor bx, bx
        int 0x2f
        PUTW bx                         ; 0: drives (1)
        PUTW cx                         ; 1: first letter (3 = D:)
        mov ax, 0x150B
        mov cx, 3
        int 0x2f
        PUTW ax                         ; 2: nonzero for D:
        PUTW bx                         ; 3: ADADh
        mov ax, 0x150C
        int 0x2f
        PUTW bx                         ; 4: version 0215h
        mov ax, 0x150D
        mov bx, BUF + 0x3F0
        int 0x2f
        mov al, [BUF + 0x3F0]
        xor ah, ah
        PUTW ax                         ; 5: drive list: 3
        ; ---- open / read / seek / close on D: ---------------------------
        mov ax, 0x3D00
        mov dx, n_readme
        int 0x21
        mov si, ax
        CALLR                           ; 6,7: handle, flags
        mov bx, si
        mov ah, 0x3F
        mov cx, 0x400
        mov dx, BUF
        int 0x21
        CALLR                           ; 8,9: bytes read
        mov bx, si
        mov ax, 0x4200
        xor cx, cx
        mov dx, 5
        int 0x21
        CALLR                           ; 10,11: new position 5
        mov bx, si
        mov ah, 0x3F
        mov cx, 4
        mov dx, BUF + 0x400
        int 0x21
        CALLR                           ; 12,13: 4
        mov bx, si
        mov ax, 0x4202
        xor cx, cx
        xor dx, dx
        int 0x21
        CALLR                           ; 14,15: size
        mov bx, si
        mov ah, 0x3E
        int 0x21
        CALLR                           ; 16,17: close
        ; a read that crosses a 2,048-byte sector
        mov ax, 0x3D00
        mov dx, n_level
        int 0x21
        mov si, ax
        CALLR                           ; 18,19
        mov bx, si
        mov ah, 0x3F
        mov cx, 3000
        mov dx, BUF + 0x1000
        int 0x21
        CALLR                           ; 20,21: 3000
        mov bx, si
        mov ah, 0x3E
        int 0x21
        ; errors
        mov ax, 0x3D00
        mov dx, n_nope
        int 0x21
        CALLR                           ; 22,23: 2, CF
        mov ax, 0x3D02
        mov dx, n_readme
        int 0x21
        CALLR                           ; 24,25: 5, CF (read-only)
        mov ah, 0x3C
        xor cx, cx
        mov dx, n_new
        int 0x21
        CALLR                           ; 26,27: 5, CF
        ; ---- FindFirst / FindNext ----------------------------------------
        mov ah, 0x1A
        mov dx, BUF + 0x800
        int 0x21
        mov ah, 0x4E
        mov cx, 0x10
        mov dx, n_all
        int 0x21
        CALLR                           ; 28,29
        mov si, BUF + 0x800 + 0x1E
        mov di, BUF + 0x900
        mov cx, 13
        rep movsb
        mov ah, 0x4F
        int 0x21
        CALLR                           ; 30,31
        mov si, BUF + 0x800 + 0x1E
        mov di, BUF + 0x910
        mov cx, 13
        rep movsb
        mov ah, 0x4F
        int 0x21
        CALLR                           ; 32,33: 12h, CF -- only two entries
        mov ah, 0x4E
        xor cx, cx
        mov dx, n_dat
        int 0x21
        CALLR                           ; 34,35
        mov si, BUF + 0x800 + 0x1E
        mov di, BUF + 0x920
        mov cx, 13
        rep movsb
        mov al, [BUF + 0x800 + 0x15]
        xor ah, ah
        PUTW ax                         ; 36: attribute of LEVEL1.DAT (01h)
        mov ax, [BUF + 0x800 + 0x1A]
        PUTW ax                         ; 37: its size, low word
        ; ---- current drive and directory ---------------------------------
        mov ah, 0x0E
        mov dl, 3
        int 0x21
        xor ah, ah
        PUTW ax                         ; 38: LASTDRIVE
        mov ah, 0x19
        int 0x21
        xor ah, ah
        PUTW ax                         ; 39: 3
        mov ah, 0x3B
        mov dx, n_data
        int 0x21
        CALLR                           ; 40,41
        mov ah, 0x47
        xor dl, dl
        mov si, BUF + 0x940
        int 0x21
        CALLR                           ; 42,43: cwd "DATA" at BUF+940h
        mov ax, 0x3D00
        mov dx, n_level_rel
        int 0x21
        mov si, ax
        CALLR                           ; 44,45: relative open, on D:
        mov bx, si
        mov ah, 0x3E
        int 0x21
        mov ax, 0x3D00
        mov dx, n_test_c
        int 0x21
        mov si, ax
        CALLR                           ; 46,47: C:\TEST.INI while D: is current
        mov bx, si
        mov ah, 0x3E
        int 0x21
        mov ah, 0x3B
        mov dx, n_up
        int 0x21
        CALLR                           ; 48,49: back to the root
        mov ah, 0x47
        xor dl, dl
        mov si, BUF + 0x960
        int 0x21
        mov al, [BUF + 0x960]
        xor ah, ah
        PUTW ax                         ; 50: 0, the root
        mov ah, 0x0E
        mov dl, 2
        int 0x21
        mov ah, 0x19
        int 0x21
        xor ah, ah
        PUTW ax                         ; 51: no longer 3
        mov ax, 0x3D00
        mov dx, n_readme_rel
        int 0x21
        CALLR                           ; 52,53: README.TXT is NOT on C:
        ; ---- MSCDEX reads ------------------------------------------------
        mov ax, 0x1508                  ; absolute read: sector 16, one
        mov cx, 3
        mov dx, 1
        xor si, si
        mov di, 16
        mov bx, BUF + 0x2000
        int 0x2f
        CALLR                           ; 54,55
        mov word [rq + 3], 0
        mov ax, 0x1510                  ; IOCTL input 8: volume size
        mov cx, 3
        mov bx, rq
        int 0x2f
        mov ax, [rq + 3]
        PUTW ax                         ; 56: status 0100h
        mov ax, [cb + 1]
        PUTW ax                         ; 57: sectors, low word
        mov ah, 0x36
        mov dl, 4
        int 0x21
        PUTW ax                         ; 58: sectors per cluster
        PUTW bx                         ; 59: free clusters: 0
        PUTW cx                         ; 60: 2048
        mov ax, 0x4409
        mov bl, 4
        int 0x21
        PUTW dx                         ; 61: 1000h, remote
        hlt

rp:     dw RES
n_readme:     db "D:\README.TXT", 0
n_level:      db "d:\data\level1.dat", 0
n_nope:       db "D:\NOPE.TXT", 0
n_new:        db "D:\NEW.TXT", 0
n_all:        db "D:\*.*", 0
n_dat:        db "D:\DATA\*.DAT", 0
n_data:       db "D:DATA", 0
n_level_rel:  db "LEVEL1.DAT", 0
n_test_c:     db "C:\TEST.INI", 0
n_up:         db "D:..", 0
n_readme_rel: db "README.TXT", 0
rq:     db 0x1A, 0, 3               ; length, subunit, command 3 = IOCTL input
        dw 0                        ; status
        times 8 db 0
        db 0                        ; media
        dw cb, 0                    ; transfer address
        dw 5                        ; bytes
        dw 0, 0
cb:     db 8                        ; volume size
        dd 0
