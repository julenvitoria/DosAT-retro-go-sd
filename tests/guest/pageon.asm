; pageon.asm -- turns 386 paging on by itself (no extender): the first 4 MB to themselves,
; and linear 1400000h-1403FFFh (20 MB, above our fold table) onto physical 200000h.
; Writes there, reads it back, spins so that scripts/dosbox_paging.py can look, and returns to DOS.
; Exit code 0: the word written at 20 MB was found at 2 MB with paging off again. 1: it was not.
        org 100h
        bits 16
        mov ax, 2401h           ; A20 on
        int 15h
        in al, 92h
        or al, 2
        out 92h, al
        xor eax, eax
        mov ax, cs
        shl eax, 4
        mov [cs_base], eax
        lea ebx, [eax + gdt]
        mov [gdtr + 2], ebx
        mov bx, ax              ; code and data segments with our base
        mov [gdt_cs + 2], ax
        mov [gdt_ds + 2], ax
        shr eax, 16
        mov [gdt_cs + 4], al
        mov [gdt_ds + 4], al
        mov [rmcs], cs
        cli
        mov [ss16], ss
        mov [sp16], sp
        lgdt [gdtr]
        mov eax, cr0
        or al, 1
        mov cr0, eax
        jmp 8:pm
pm:     mov ax, 10h
        mov ds, ax
        mov ss, ax
        mov ax, 18h             ; flat
        mov es, ax
        cld
        xor eax, eax            ; directory at 100000h, tables at 101000h and 102000h
        mov edi, 100000h
        mov ecx, 3 * 1024
        a32 rep stosd
        mov dword [es:dword 100000h], 101003h
        mov dword [es:dword 100000h + 5 * 4], 102003h
        mov edi, 101000h
        mov eax, 3
        mov ecx, 1024
.id:    a32 stosd
        add eax, 1000h
        loop .id
        mov edi, 102000h
        mov eax, 200003h
        mov cx, 4
.hi:    a32 stosd
        add eax, 1000h
        loop .hi
        mov dword [es:dword 200010h], 0
        mov eax, 100000h
        mov cr3, eax
        mov eax, cr0
        or eax, 80000000h
        mov cr0, eax
        jmp short $+2
        mov dword [es:dword 1400010h], 0CAFE1234h
        mov byte [es:dword 1403000h], 1
        mov ecx, [spins]
.wait:  mov eax, [es:dword 1400010h]
        dec ecx
        jnz .wait
        mov eax, cr0
        and eax, 7FFFFFFFh
        mov cr0, eax
        jmp short $+2
        xor ecx, ecx
        mov cr3, ecx
        mov ebx, [es:dword 200010h]
        mov ax, 10h
        mov es, ax
        mov eax, cr0
        and al, 0FEh
        mov cr0, eax
        db 0EAh                 ; far jump back to our real segment
        dw rm
rmcs:   dw 0
rm:     mov ax, cs
        mov ds, ax
        mov es, ax
        mov ss, [ss16]
        mov sp, [sp16]
        sti
        mov ax, 4C00h
        cmp ebx, 0CAFE1234h
        je .ok
        inc ax
.ok:    int 21h
        align 4
spins:  dd 60000000
cs_base dd 0
ss16    dw 0
sp16    dw 0
gdtr:   dw gdt_end - gdt - 1
        dd 0
        align 8
gdt:    dq 0
gdt_cs: dw 0FFFFh, 0, 9A00h, 0
gdt_ds: dw 0FFFFh, 0, 9200h, 0
        dw 0FFFFh, 0, 9200h, 0CFh
gdt_end:
