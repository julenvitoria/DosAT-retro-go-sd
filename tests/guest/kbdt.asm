; tests/test_keyboard_retrogo.py's guest: reads seven keys through INT 16h
; AH=00h and checks each AX against what the host types with
; scripts/common/keyboard.py -- "aZ1!{F1}{UP}{ENTER}": a plain letter, a
; shifted letter, a digit, a shifted symbol, a function key, an E0-prefixed
; arrow and Enter. Parks with AX=C0DEh, or AX=BADn (n = the key, 2-7) and
; BX = the AX it got instead. Anything before the first "a" is skipped: the
; launch timeline's own A presses reach the guest as keys too (a space).
        org 0x100
sync:   xor ah, ah
        int 0x16
        cmp ax, [want]
        jne sync
        mov si, want + 2
        mov cx, 2
next:   xor ah, ah
        int 0x16
        cmp ax, [si]
        jne bad
        add si, 2
        inc cx
        cmp cx, 8
        jne next
        mov ax, 0xC0DE
park:   sti
        hlt
        jmp park
bad:    mov bx, ax
        mov ax, 0xBAD0
        or ax, cx
        jmp park

want:   dw 0x1E61               ; a
        dw 0x2C5A               ; Z  (Shift)
        dw 0x0231               ; 1
        dw 0x0221               ; !  (Shift)
        dw 0x3B00               ; F1
        dw 0x4800               ; Up (E0 48), as AH=00h reports it
        dw 0x1C0D               ; Enter
