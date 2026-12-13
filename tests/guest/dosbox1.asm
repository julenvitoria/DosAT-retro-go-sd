; tests/test_dosbox_p1.py's guest: the INT 21h / INT 10h calls added from the
; DOSBox-X coverage audit (docs/auditoria-dosbox.md, priority 1), made the way
; a DOS program makes them. Assembled by the test with nasm and run by the CD
; arm's harness (tests/main.c cdtest_run) at 0000:3000 with a FAT12 floppy and
; no CD. Every result is a word appended at RES (0x6000), in the order the
; test's RESULTS names them.
        bits 16
        org 0x3000

RES     equ 0x6000
BUF     equ 0x7000

%macro PUTW 1                   ; DI is the scratch: no result is ever in DI
        push di
        mov di, [cs:rp]
        mov [cs:di], %1
        add word [cs:rp], 2
        pop di
%endmacro
%macro CALLR 0                  ; AX and FLAGS of the INT just made
        pushf
        PUTW ax
        pop ax
        PUTW ax
%endmacro
%macro DOS 1
        mov ah, %1
        int 0x21
%endmacro

start:
        xor ax, ax
        mov ds, ax
        mov es, ax
        cld
        ; ---- directories ------------------------------------------------
        mov dx, s_dir
        DOS 0x39
        CALLR                           ; mkdir
        mov dx, s_dir
        DOS 0x39
        CALLR                           ; mkdir again: 05
        ; ---- create new, write, stamp, commit -------------------------
        mov dx, s_new
        xor cx, cx
        DOS 0x5B
        mov bp, ax                      ; CALLR leaves FLAGS in AX
        CALLR                           ; create new
        mov bx, bp
        mov dx, s_new
        mov cx, 10
        DOS 0x40
        mov ax, 0x5700
        int 0x21
        pushf
        PUTW dx                         ; date
        pop ax
        PUTW ax                         ; flags
        DOS 0x68
        CALLR                           ; commit
        DOS 0x3E
        mov dx, s_new
        xor cx, cx
        DOS 0x5B
        CALLR                           ; create new on an existing name: 50h
        ; ---- extended open ---------------------------------------------
        mov si, s_new
        mov bx, 2
        xor cx, cx
        mov dx, 0x0001                  ; open if it exists, fail if not
        DOS 0x6C
        mov bp, ax
        CALLR
        PUTW cx                         ; 1 = opened
        mov bx, bp
        DOS 0x3E
        mov si, s_made
        mov bx, 2
        xor cx, cx
        mov dx, 0x0010                  ; create if missing, fail if it exists
        DOS 0x6C
        mov bp, ax
        CALLR
        PUTW cx                         ; 2 = created
        mov bx, bp
        DOS 0x3E
        mov si, s_none
        mov bx, 0
        xor cx, cx
        mov dx, 0x0001
        DOS 0x6C
        CALLR                           ; missing: 02
        ; ---- temporary file --------------------------------------------
        mov dx, s_tmp
        xor cx, cx
        DOS 0x5A
        mov bp, ax
        CALLR
        mov bx, bp
        DOS 0x3E
        ; ---- remove the directory, twice; then 59h --------------------
        mov dx, s_dir
        DOS 0x3A
        CALLR                           ; rmdir
        mov dx, s_dir
        DOS 0x3A
        CALLR                           ; rmdir again: 03
        xor bx, bx
        DOS 0x59
        PUTW ax                         ; extended error: 03
        PUTW bx                         ; class / action
        ; ---- drive information -----------------------------------------
        push ds
        mov dl, 0
        DOS 0x1C
        PUTW ax                         ; AL = sectors per cluster
        PUTW cx                         ; 512
        mov al, [bx]
        xor ah, ah
        PUTW ax                         ; media byte
        pop ds
        push ds
        mov dl, 0
        DOS 0x32
        PUTW ax                         ; AL = 0
        mov ax, [bx+2]
        PUTW ax                         ; bytes per sector in the DPB
        pop ds
        ; ---- switch char, country, code page, canonical name ----------
        mov al, 0
        DOS 0x37
        PUTW dx                         ; DL = '/'
        mov al, 0x20
        mov dl, 'a'
        DOS 0x65
        PUTW dx                         ; DL = 'A'
        mov al, 0x23
        mov dl, 'y'
        DOS 0x65
        PUTW ax                         ; 1 = yes
        mov al, 1
        DOS 0x66
        PUTW bx                         ; 437
        mov si, s_canon
        mov di, BUF
        DOS 0x60
        CALLR
        ; ---- IOCTL 08h, verify flag -----------------------------------
        mov ax, 0x4408
        mov bl, 1
        int 0x21
        CALLR                           ; A: is removable: AX = 0
        mov al, 1
        DOS 0x2E
        DOS 0x54
        PUTW ax                         ; AL = 1
        ; ---- video BIOS ------------------------------------------------
        push es
        mov ax, 0x1130
        mov bh, 3
        int 0x10
        PUTW cx                         ; 8 bytes a character
        mov ax, es
        PUTW ax                         ; F000
        pop es
        mov ax, 0x1200
        mov bl, 0x36
        int 0x10
        PUTW ax                         ; AL = 12h
        ; ---- the VBIOS module: read a pixel, grey-scale the DAC ---------
        mov ax, 0x0013
        int 0x10
        push es
        mov ax, 0xA000
        mov es, ax
        mov byte [es:5*320+7], 0x2A
        pop es
        mov ah, 0x0D
        mov cx, 7
        mov dx, 5
        int 0x10
        PUTW ax                         ; AL = 2Ah
        mov ax, 0x1010                  ; DAC 1 = pure red
        mov bx, 1
        mov dh, 63
        xor cx, cx
        int 0x10
        mov ax, 0x101B                  ; grey-sum DAC 1
        mov bx, 1
        mov cx, 1
        int 0x10
        mov ax, 0x1015                  ; read DAC 1 back
        mov bx, 1
        int 0x10
        PUTW dx                         ; DH = 19
        PUTW cx                         ; CH = CL = 19
        ; ---- mouse: the MOUSE2 module, and AX=0014h in the core ---------
        xor ax, ax
        int 0x33
        PUTW ax                         ; FFFFh, driver present
        mov ax, 7
        mov cx, 10
        mov dx, 300
        int 0x33
        mov ax, 8
        mov cx, 20
        mov dx, 150
        int 0x33
        mov ax, 0x31                    ; current limits
        int 0x33
        PUTW ax                         ; 10
        PUTW bx                         ; 20
        PUTW cx                         ; 300
        PUTW dx                         ; 150
        mov ax, 0x26                    ; maximum: BX=0 (enabled), CX=300
        int 0x33
        PUTW bx
        PUTW cx
        mov ax, 0x1D
        mov bx, 3
        int 0x33
        mov ax, 0x1E
        xor bx, bx
        int 0x33
        PUTW bx                         ; 3
        mov ax, 0x16                    ; save state to 0:BUF+20h
        mov dx, BUF+0x20
        int 0x33
        mov ax, 4                       ; move the pointer
        mov cx, 50
        mov dx, 60
        int 0x33
        mov ax, 0x17                    ; restore: the old position again
        mov dx, BUF+0x20
        int 0x33
        mov ax, 3
        int 0x33
        PUTW cx                         ; 300 (320 clamped by AX=0007h)
        PUTW dx                         ; 100
        mov ax, 0x2A
        int 0x33
        PUTW ax                         ; AL = 1, hidden once
        mov ax, 0x1234                  ; a handler at 1234:5678, mask 1Fh
        mov es, ax
        mov dx, 0x5678
        mov cx, 0x1F
        mov ax, 0x0C
        int 0x33
        xor ax, ax                      ; exchange it for none
        mov es, ax
        xor dx, dx
        xor cx, cx
        mov ax, 0x14
        int 0x33
        PUTW cx                         ; 1Fh
        PUTW dx                         ; 5678h
        mov ax, es
        PUTW ax                         ; 1234h
        xor ax, ax
        mov es, ax
        ; ---- INT 2Fh: the MUX module ----------------------------------
        mov ax, 0x4A01
        mov bx, 0x1234
        xor di, di
        int 0x2F
        PUTW bx                         ; 0: no HMA kept by DOS
        mov ax, di
        PUTW ax                         ; FFFFh
        mov ax, es
        PUTW ax                         ; FFFFh
        xor ax, ax
        mov es, ax
        mov ax, 0x1680
        int 0x2F
        PUTW ax                         ; AL = 0
        ; ---- priority 2b: MOUSE2 11h, 1Ah/1Bh, 22h/23h ---------------
        mov ax, 0x11
        int 0x33
        PUTW ax                         ; 574Dh, "WM"
        PUTW cx                         ; 1, a wheel
        mov ax, 0x1B
        int 0x33
        PUTW bx                         ; 50, the default
        mov ax, 0x1A
        mov bx, 30
        mov cx, 40
        mov dx, 60
        int 0x33
        xor bx, bx
        xor cx, cx
        xor dx, dx
        mov ax, 0x1B
        int 0x33
        PUTW bx                         ; 30
        PUTW cx                         ; 40
        PUTW dx                         ; 60
        mov ax, 0x22
        mov bx, 6
        int 0x33
        xor bx, bx
        mov ax, 0x23
        int 0x33
        PUTW bx                         ; 6
        ; ---- the SYS15 module -----------------------------------------
        mov ax, 0x8412
        xor dx, dx
        clc
        int 0x15
        CALLR                           ; AX=00F0h, CF=1
        PUTW dx                         ; 0201h
        mov ah, 0x8A
        mov dx, 0x5555
        stc
        int 0x15
        CALLR                           ; AX=64, CF=0
        PUTW dx                         ; 0
        mov ax, 0x4F1E
        clc
        int 0x15
        CALLR                           ; AX=4F1Eh, CF=1
        ; ---- INT 21h: a null function, 69h, IOCTL 0Dh/11h --------------
        mov ax, 0x1DFF
        clc
        int 0x21
        CALLR                           ; AL=0, CF=0
        mov ax, 0x6900
        mov bx, 3
        mov dx, BUF+0x40
        int 0x21
        CALLR                           ; CF=0
        mov ax, [BUF+0x42]
        PUTW ax                 ; serial 1234h
        mov ax, [BUF+0x46]
        PUTW ax                 ; "NO"
        mov ax, [BUF+0x54]
        PUTW ax                 ; "12" of "FAT12"
        mov ax, 0x440D
        mov bx, 3
        mov cx, 0x0860
        mov dx, BUF+0x80
        int 0x21
        CALLR                           ; CF=0
        mov ax, [BUF+0x81]
        PUTW ax                 ; 05h hard disk, 01h fixed
        mov ax, [BUF+0x87]
        PUTW ax                 ; 512
        mov ax, 0x4411
        mov bx, 3
        mov cx, 0x0866
        int 0x21
        CALLR                           ; supported: CF=0
        mov ax, 0x4411
        mov bx, 3
        mov cx, 0x0867
        int 0x21
        CALLR                           ; not: CF=1, AX=1
        mov ax, 0x440D
        mov bx, 1
        mov cx, 0x0860
        int 0x21
        CALLR                           ; A: CF=1, AX=5
        mov dx, s_canon                 ; IOCTL 4402h on a FILE: refused
        mov ax, 0x3D00
        int 0x21
        mov bx, ax
        mov ax, 0x4402
        mov cx, 6
        mov dx, BUF+0xC0
        int 0x21
        CALLR                           ; CF=1, AX=1
        mov ah, 0x3E
        int 0x21
        ; ---- the small batch: 05h, 26h, FCB rename 17h, INT 10h 1Ch -----
        mov ax, 0x0577
        mov dl, 'x'
        int 0x21
        CALLR                           ; printer out: nothing, AX kept
        mov dx, 0x0500
        mov ah, 0x26
        int 0x21
        CALLR                           ; AL=F0h
        mov ax, [0x5000]
        PUTW ax                         ; INT 20h
        mov ax, [0x5050]
        PUTW ax                         ; INT 21h
        mov ax, [0x5032]
        PUTW ax                         ; 20 handles
        mov ax, [0x5016]
        PUTW ax                         ; parent = the current PSP
        mov ah, 0x62
        int 0x21
        PUTW bx                         ; which AH=62h still reports
        mov dx, fcb_ren
        DOS 0x17
        CALLR                           ; TES?.INI -> REN.*: AL=0
        mov dx, s_ren
        mov ax, 0x3D00
        int 0x21
        CALLR                           ; REN.INI opens
        mov bx, ax
        mov ah, 0x3E
        int 0x21
        mov dx, fcb_ren
        DOS 0x17
        CALLR                           ; nothing left to match: AL=FFh
        mov ax, 0x1C00
        mov cx, 7
        int 0x10
        CALLR                           ; AL=1Ch
        PUTW bx                         ; 15 blocks of 64
        mov ax, 0x1C01
        mov cx, 6
        mov bx, BUF+0x200
        int 0x10
        CALLR                           ; AL=1Ch
        mov dx, 0x3C8                   ; overwrite DAC entry 1
        mov al, 1
        out dx, al
        inc dx
        mov al, 0x11
        out dx, al
        mov al, 0x22
        out dx, al
        mov al, 0x33
        out dx, al
        mov ax, 0x1C02
        mov cx, 6
        mov bx, BUF+0x200
        int 0x10
        CALLR                           ; AL=1Ch
        mov al, [BUF+0x221]
        mov ah, [0x449]
        PUTW ax                         ; saved video mode, live video mode
        mov ax, [BUF+0x260]
        PUTW ax                         ; saved DAC 1, red and green
        mov dx, 0x3C7
        mov al, 1
        out dx, al
        mov dx, 0x3C9
        in al, dx
        mov ah, al
        in al, dx
        xchg al, ah
        PUTW ax                         ; DAC 1 after the restore
        hlt

rp      dw RES
s_dir   db "NEWDIR", 0
s_new   db "NEW.DAT", 0
s_made  db "MADE.DAT", 0
s_none  db "NONE.DAT", 0
s_canon db "test.ini", 0
s_tmp   db "\", 0
        times 16 db 0           ; AH=5Ah appends the name here
s_ren   db "REN.INI", 0
fcb_ren db 0, "TES?    INI", 0, 0, 0, 0, 0
        db "REN     *  "
        times 24 db 0
