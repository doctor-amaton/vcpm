section .text
global add_asm
add_asm:
    mov eax, edi
    add eax, esi
    ret
