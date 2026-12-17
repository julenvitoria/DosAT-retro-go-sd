; CHILD.COM for instt.asm: exits with code 5Ah. Padded past the 28-byte MZ
; header the loader reads first (a shorter file is refused as a read fault).
        org 0x100
        mov ax, 0x4C5A
        int 0x21
        times 64 db 0
