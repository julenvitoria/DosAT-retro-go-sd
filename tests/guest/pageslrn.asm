; pageslrn.asm -- tests/test_pages_learn.py. Mode Y, and stores that are not zero where
; the core has no memory for them (offsets 0x4000-0x40FF, a page's tail), over and over.
; PAGESLRN    from real mode     PAGESLRN 32    from 32-bit code, as DOS/4GW would
; 0040:00F0 = 1 (real) or 2 (32-bit) once it is drawing.
        cpu 386
        org 0x100
        bits 16
        mov ax, 0x13
        int 0x10
        mov dx, 0x3C4
        mov ax, 0x0604                  ; unchained
        out dx, ax
        mov ax, 0x0F02                  ; all four planes
        out dx, ax
        mov dx, 0x3D4
        mov ax, 0x0014
        out dx, ax
        mov ax, 0xE317
        out dx, ax
        cmp byte [0x80], 2
        ja  flat32

        mov ax, 0x40
        mov es, ax
        mov byte [es:0xF0], 1
        mov ax, 0xA000
        mov es, ax
        cld
.more:  mov di, 0x4000
        mov cx, 0x100
        mov al, 0x2A
.one:   stosb
        loop .one
        hlt
        jmp .more

flat32: cli
        xor eax, eax
        mov ax, cs
        shl eax, 4
        mov [gdt + 8 + 2], ax           ; the code segment starts where CS does
        mov ebx, eax
        shr ebx, 16
        mov [gdt + 8 + 4], bl
        add eax, gdt
        mov [gdtr + 2], eax
        lgdt [gdtr]
        mov eax, cr0
        or  al, 1
        mov cr0, eax
        jmp 0x08:start32
        bits 32
start32:
        mov ax, 0x10
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov byte [0x4F0], 2
.more:  mov edi, 0xA4000
        mov ecx, 0x100
        mov al, 0x2A
.one:   mov [edi], al
        inc edi
        dec ecx
        jnz .one
        mov ecx, 100000
.rest:  dec ecx
        jnz .rest
        jmp .more

        align 8
gdt:    dq 0
        dq 0x00409A000000FFFF           ; 32-bit code, its base filled in
        dq 0x00CF92000000FFFF           ; all of memory
gdtr:   dw 23
        dd 0
