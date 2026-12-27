; INT 10h AH=0Ch / 0Dh in the planar modes and 13h, as the BIOS ROM's own code: the
; bytes are rom_pixel[] in x86_hle.c, at F000:F880. x86_bios_video() sends the call here
; (x86_hle_rom_jump), so the point goes through the same memory path as a program's.
;   nasm -f bin -o p.bin tests/guest/bios_pixel.asm
; AX = the call, BH = page, CX,DX = x,y. Leaves the card's registers as a BIOS does.
bits 16
cpu 386
org 0F880h
    push ds
    push es
    pusha
    mov bp,sp                   ; [bp+14] = AX
    mov si,ax
    xor ax,ax
    mov ds,ax
    mov ax,0A000h
    mov es,ax
    cmp byte [449h],13h
    je lin
    mov al,bh                   ; page * its size + y * columns + x / 8
    mul byte [44Dh]
    mov bh,al
    mov bl,0
    mov ax,dx
    mul word [44Ah]
    add bx,ax
    mov ax,cx
    shr ax,3
    add bx,ax
    and cl,7
    mov ch,80h
    shr ch,cl
    mov dx,3CEh
    test si,0100h
    jnz read
    mov ax,0205h                ; write mode 2: the byte stored is the colour
    out dx,ax
    mov al,8
    mov ah,ch
    out dx,ax
    mov ax,0003h
    test si,80h
    jz put
    mov ah,18h                  ; bit 7: XOR
put:
    out dx,ax
    mov dl,0C4h
    mov ax,0F02h
    out dx,ax
    mov al,[es:bx]              ; the latches
    mov ax,si
    mov [es:bx],al
    mov dl,0CEh
    mov ax,0FF08h
    out dx,ax
    mov ax,0003h
    out dx,ax
    mov al,5
    out dx,ax
    jmp done
read:
    mov ax,0005h
    out dx,ax
    mov cl,0
    mov ax,0304h
plane:
    out dx,ax
    test [es:bx],ch
    stc
    jnz one
    clc
one:
    rcl cl,1
    dec ah
    jns plane
    inc ah
    out dx,ax
    mov al,cl
    jmp give
lin:
    imul bx,dx,320
    add bx,cx
    mov ax,si
    test ah,1
    jnz linr
    mov [es:bx],al
    jmp done
linr:
    mov al,[es:bx]
give:
    mov [bp+14],al
done:
    popa
    pop es
    pop ds
    iret
