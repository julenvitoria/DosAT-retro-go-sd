; tests/test_keyboard_retrogo.py's guest: reads seven keys through INT 16h
; AH=00h and checks each AX against what the host types with
; scripts/common/keyboard.py -- "aZ1!{F1}{UP}{ENTER}": a plain letter, a
; shifted letter, a digit, a shifted symbol, a function key, an E0-prefixed
; arrow and Enter. Parks with AX=C0DEh, or AX=BADn (n = the key, 2-7) and
; BX = the AX it got instead. Anything before the first "a" is skipped, and a
; space wherever it comes: the launch timeline's own A presses reach the guest
; as keys too, the second of them in the middle of the typing on a busy host.
;
; Then a second phase, no typing: the guest hooks INT 16h with a handler that
; serves its OWN queue (as California Games does) and reads it through INT 21h
; AH=0Bh/08h/01h, which a DOS asks through INT 16h. BAD8..BADE: step n of that.
;
; All along INT 15h is hooked too, for AH=4Fh, the BIOS's question about each byte
; from the keyboard. The host types a "k" where a "1" is wanted and one "x" more:
; the hook turns the first into the second and keeps the other. BADF: an AX that
; an interrupt changed, a question without CF, or a stack that did not come back.
        org 0x100
        mov [sp0], sp
        xor ax, ax
        mov es, ax
        cli
        mov ax, [es:0x15*4]
        mov [old15], ax
        mov ax, [es:0x15*4+2]
        mov [old15+2], ax
        mov word [es:0x15*4], hook15
        mov [es:0x15*4+2], cs
        sti
sync:   call key
        cmp ax, [want]
        jne sync
        mov si, want + 2
        mov cx, 2
next:   call key
        cmp ax, 0x3920          ; the launch's second A, late on a busy host
        je next
        cmp ax, [si]
        jne bad
        add si, 2
        inc cx
        cmp cx, 8
        jne next
        jmp con16
done:   mov cx, 15
        mov ax, sp
        cmp ax, [sp0]
        jne bad
        mov ax, [asked]         ; a, Z, 1, !, x, F1, Up, Enter: up and down each, and more
        cmp ax, 16
        jb bad
        cmp byte [wrong], 0
        jne bad
        cmp byte [grey], 1      ; the E0 is asked about as well
        jne bad
        mov ax, 0xC0DE
park:   sti
        hlt
        jmp park
bad:    mov bx, ax
        mov ax, 0xBAD0
        or ax, cx
        jmp park

; A key, AX = 5AA5h all the while the interrupts come.
key:    mov ax, 0x5AA5
        mov dx, 2000
.w:     dec dx
        jnz .w
        cmp ax, 0x5AA5
        je .ok
        mov byte [wrong], 1
.ok:    mov ah, 1
        int 0x16
        jz key
        xor ah, ah
        int 0x16
        ret

hook15: pushf
        cmp ah, 0x4F
        jne .old
        popf
        jc .cf
        mov byte [cs:wrong], 2
.cf:    inc word [cs:asked]
        cmp al, 0xE0
        jne .k
        mov byte [cs:grey], 1
.k:     cmp al, 0x25            ; k down, k up -> 1
        jne .ku
        mov al, 0x02
.ku:    cmp al, 0xA5
        jne .x
        mov al, 0x82
.x:     cmp al, 0x2D            ; x down, x up: ours
        je .mine
        cmp al, 0xAD
        je .mine
        stc
        retf 2
.mine:  clc
        retf 2
.old:   popf
        jmp far [cs:old15]
old15:  dd 0
sp0:    dw 0
asked:  dw 0
wrong:  db 0
grey:   db 0

want:   dw 0x1E61               ; a
        dw 0x2C5A               ; Z  (Shift)
        dw 0x0231               ; 1
        dw 0x0221               ; !  (Shift)
        dw 0x3B00               ; F1
        dw 0x4800               ; Up (E0 48), as AH=00h reports it
        dw 0x1C0D               ; Enter

; ---- phase 2: INT 21h console input through a hooked INT 16h -------------
con16:  xor ax, ax
        mov es, ax
        cli
        mov word [es:0x16*4], hook16
        mov [es:0x16*4+2], cs
        sti
        mov cx, 8
        mov ah, 0x0B            ; 8: status, a key queued -> FFh
        int 0x21
        cmp al, 0xFF
        jne bad
        inc cx
        mov ah, 0x08            ; 9: 'z'
        int 0x21
        cmp al, 'z'
        jne bad
        inc cx
        mov ah, 0x08            ; A: F1 -> 00h ...
        int 0x21
        cmp al, 0
        jne bad
        inc cx
        mov ah, 0x08            ; B: ... then its scan code
        int 0x21
        cmp al, 0x3B
        jne bad
        inc cx
        mov ah, 0x01            ; C: 'q', echoed
        int 0x21
        cmp al, 'q'
        jne bad
        inc cx
        mov ah, 0x0B            ; D: queue empty -> 00h
        int 0x21
        cmp al, 0
        jne bad
        inc cx
        cmp word [qidx], 6      ; E: three keys went through the hook
        mov ax, [qidx]
        jne bad
        jmp done

; The hook: AH=00h pops its queue, AH=01h peeks it (ZF = empty), via RETF 2
; like a real BIOS. Nothing else is served.
hook16: push bx
        mov bx, [cs:qidx]
        cmp ah, 1
        je .peek
        mov ax, [cs:queue+bx]
        add word [cs:qidx], 2
        pop bx
        iret
.peek:  mov ax, [cs:queue+bx]
        cmp ax, 0
        pop bx
        retf 2
qidx:   dw 0
queue:  dw 0x2C7A               ; z
        dw 0x3B00               ; F1
        dw 0x1071               ; q
        dw 0
