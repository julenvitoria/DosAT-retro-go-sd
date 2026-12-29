; tests/test_oneshot_retrogo.py's guest: a chain of mode 0 counts on channel 0,
; each loaded by the INT 08h of the last one -- how Pinball Fantasies runs its
; music and its raster split -- with keys arriving all along. The main loop holds
; interrupts off for longer than the count, so a key is often the one waiting when
; it runs out. (Then on for longer: the core looks for a waiting interrupt at the
; end of a run, not at the STI.) The timer interrupt then has to come
; after the key's: nothing else will ever load the next count.
; Parks with AX=C0DEh when it has read the 24 keys the host types, or AX=BAD1h
; when the chain has stopped (BX = keys read, CX = timer interrupts).
KEYS    equ 24
COUNT   equ 1193 * 8            ; 8 ms
        org 0x100
        xor ax, ax
        mov es, ax
        cli
        mov word [es:8*4], tick
        mov [es:8*4+2], cs
        call load
        sti
        xor bx, bx              ; keys read
        xor dx, dx              ; the last count of ticks seen
        mov bp, 12              ; rounds without a tick
round:  cli
        mov cx, 20000           ; 10 ms at cycles = 2000
        loop $
        sti
        mov cx, 40000
        loop $
        mov ah, 1
        int 0x16
        jz nokey
        xor ax, ax
        int 0x16
        cmp al, 'a'             ; the launcher's own keys are not counted
        jne nokey
        inc bx
nokey:  mov ax, [ticks]
        cmp ax, dx
        mov dx, ax
        jne alive
        dec bp
        jnz round
        mov ax, 0xBAD1
        jmp park
alive:  mov bp, 12
        cmp bx, KEYS
        jb round
        mov ax, 0xC0DE
park:   mov cx, [ticks]
        cli
        jmp $
load:   mov al, 0x30            ; channel 0, both bytes, mode 0
        out 0x43, al
        mov al, COUNT & 255
        out 0x40, al
        mov al, COUNT >> 8
        out 0x40, al
        ret
tick:   push ax
        mov al, 0x20
        out 0x20, al
        inc word [cs:ticks]
        call load
        pop ax
        iret
ticks:  dw 0
