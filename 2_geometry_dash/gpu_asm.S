/*
 * gpu_asm.S  –  Driver de baixo nivel da GPU FPGA em Assembly ARMv7 (HPS da DE1-SoC)
 *
 * Tudo que toca o hardware passa por aqui:
 *   - abrir /dev/mem e mapear a ponte lightweight HPS->FPGA (syscalls via svc)
 *   - escrever instrucoes no PIO de comando (offset 0x00)
 *   - ler o PIO de status (offset 0x10)
 *   - controle de fluxo (espera a FIFO ter espaco) e espera a GPU ficar ociosa
 *
 * O gpu_driver.c so monta as instrucoes e chama estas funcoes.
 *
 * Convencao de chamada: AAPCS (r0-r3 argumentos, r0 retorno,
 * r4-r11 preservados). Chamadas de sistema Linux EABI: numero em r7, svc #0.
 *
 * Mapa do hardware (ver ghrd_top.v):
 *   base + 0x00  CMD     (escrita)  instrucao de 32 bits
 *   base + 0x10  STATUS  (leitura)  bit0 FIFO vazia, bit1 FIFO cheia,
 *                                   bit2 GPU ocupada, bit3 scene_done,
 *                                   bit4 HW_V3, bit5 DISPLAY ligado
 *
 * Protocolo do PIO: a FPGA detecta MUDANCA de valor no registrador CMD.
 * Por isso duas instrucoes iguais seguidas precisam de um NOP (0) no meio.
 */

    .syntax unified
    .arch   armv7-a
    .arm
    .text

    .equ SYS_OPEN,    5
    .equ SYS_CLOSE,   6
    .equ SYS_MUNMAP,  91
    .equ SYS_MMAP2,   192

    .equ O_RDWR_SYNC, 0x101002      @ O_RDWR (2) | O_SYNC (04010000 no ARM)
    .equ PROT_RW,     3             @ PROT_READ | PROT_WRITE
    .equ MAP_SHARED,  1

    .equ REG_CMD,     0x00
    .equ REG_STATUS,  0x10

    .equ STS_EMPTY,   0x1
    .equ STS_FULL,    0x2
    .equ STS_BUSY,    0x4

    .equ OP_NOP,      0x00000000

/* ------------------------------------------------------------------------
 * int gpu_asm_open(const char *path)
 *   Abre o arquivo (normalmente "/dev/mem") com O_RDWR | O_SYNC.
 *   Retorna o descritor (>= 0) ou -errno.
 * ------------------------------------------------------------------------ */
    .global gpu_asm_open
    .type   gpu_asm_open, %function
gpu_asm_open:
    push    {r7, lr}
    ldr     r1, =O_RDWR_SYNC
    mov     r2, #0
    mov     r7, #SYS_OPEN
    svc     #0
    pop     {r7, pc}
    .size   gpu_asm_open, .-gpu_asm_open

/* ------------------------------------------------------------------------
 * void *gpu_asm_map(int fd, unsigned phys_addr, unsigned span)
 *   mmap2(NULL, span, PROT_READ|PROT_WRITE, MAP_SHARED, fd, phys_addr >> 12)
 *   Retorna o endereco virtual ou um valor entre -4095 e -1 (erro).
 * ------------------------------------------------------------------------ */
    .global gpu_asm_map
    .type   gpu_asm_map, %function
gpu_asm_map:
    push    {r4, r5, r7, lr}
    mov     r4, r0                  @ fd
    lsr     r5, r1, #12             @ deslocamento em paginas de 4 KB
    mov     r1, r2                  @ tamanho
    mov     r0, #0                  @ o kernel escolhe o endereco
    mov     r2, #PROT_RW
    mov     r3, #MAP_SHARED
    mov     r7, #SYS_MMAP2
    svc     #0
    pop     {r4, r5, r7, pc}
    .size   gpu_asm_map, .-gpu_asm_map

/* ------------------------------------------------------------------------
 * int gpu_asm_unmap(void *addr, unsigned span)
 * ------------------------------------------------------------------------ */
    .global gpu_asm_unmap
    .type   gpu_asm_unmap, %function
gpu_asm_unmap:
    push    {r7, lr}
    mov     r7, #SYS_MUNMAP
    svc     #0
    pop     {r7, pc}
    .size   gpu_asm_unmap, .-gpu_asm_unmap

/* ------------------------------------------------------------------------
 * int gpu_asm_close(int fd)
 * ------------------------------------------------------------------------ */
    .global gpu_asm_close
    .type   gpu_asm_close, %function
gpu_asm_close:
    push    {r7, lr}
    mov     r7, #SYS_CLOSE
    svc     #0
    pop     {r7, pc}
    .size   gpu_asm_close, .-gpu_asm_close

/* ------------------------------------------------------------------------
 * void gpu_asm_write(volatile uint32_t *base, uint32_t word)
 *   Escrita crua no registrador CMD (sem controle de fluxo).
 * ------------------------------------------------------------------------ */
    .global gpu_asm_write
    .type   gpu_asm_write, %function
gpu_asm_write:
    str     r1, [r0, #REG_CMD]
    dmb     sy                      @ garante que a escrita saiu antes de seguir
    bx      lr
    .size   gpu_asm_write, .-gpu_asm_write

/* ------------------------------------------------------------------------
 * uint32_t gpu_asm_status(volatile uint32_t *base)
 * ------------------------------------------------------------------------ */
    .global gpu_asm_status
    .type   gpu_asm_status, %function
gpu_asm_status:
    ldr     r0, [r0, #REG_STATUS]
    bx      lr
    .size   gpu_asm_status, .-gpu_asm_status

/* ------------------------------------------------------------------------
 * int gpu_asm_wait_not_full(volatile uint32_t *base, unsigned max_polls)
 *   Espera o bit FULL apagar. Retorna 0, ou -1 se estourar max_polls.
 * ------------------------------------------------------------------------ */
    .global gpu_asm_wait_not_full
    .type   gpu_asm_wait_not_full, %function
gpu_asm_wait_not_full:
1:  ldr     r2, [r0, #REG_STATUS]
    tst     r2, #STS_FULL
    moveq   r0, #0
    bxeq    lr
    subs    r1, r1, #1
    bne     1b
    mvn     r0, #0                  @ -1 = tempo esgotado
    bx      lr
    .size   gpu_asm_wait_not_full, .-gpu_asm_wait_not_full

/* ------------------------------------------------------------------------
 * int gpu_asm_send(volatile uint32_t *base, uint32_t word,
 *                  uint32_t *last_word, unsigned max_polls)
 *   Envia uma instrucao com controle de fluxo:
 *     1. se word == *last_word, envia NOP antes (a FPGA detecta mudanca);
 *     2. espera a FIFO ter espaco;
 *     3. escreve no CMD e atualiza *last_word.
 *   Retorna 0, ou -1 se a FIFO nao esvaziar.
 * ------------------------------------------------------------------------ */
    .global gpu_asm_send
    .type   gpu_asm_send, %function
gpu_asm_send:
    push    {r4, r5, r6, r7, lr}
    mov     r4, r0                  @ base
    mov     r5, r1                  @ instrucao
    mov     r6, r2                  @ &last_word
    mov     r7, r3                  @ max_polls

    ldr     r3, [r6]
    cmp     r3, r5
    bne     2f

    @ instrucao repetida: NOP no meio
    mov     r0, r4
    mov     r1, r7
    bl      gpu_asm_wait_not_full
    cmp     r0, #0
    bne     9f
    mov     r3, #OP_NOP
    str     r3, [r4, #REG_CMD]
    dmb     sy
    str     r3, [r6]

2:  mov     r0, r4
    mov     r1, r7
    bl      gpu_asm_wait_not_full
    cmp     r0, #0
    bne     9f
    str     r5, [r4, #REG_CMD]
    dmb     sy
    str     r5, [r6]
    mov     r0, #0

9:  pop     {r4, r5, r6, r7, pc}
    .size   gpu_asm_send, .-gpu_asm_send

/* ------------------------------------------------------------------------
 * int gpu_asm_wait_idle(volatile uint32_t *base, unsigned max_polls)
 *   Espera FIFO vazia E GPU parada, lido 2 vezes seguidas (cobre os
 *   ciclos entre o PIO e a FIFO). Retorna 0, ou -1 se estourar max_polls.
 *   Depois de FRAME_SWAP isso tambem espera o VSYNC.
 * ------------------------------------------------------------------------ */
    .global gpu_asm_wait_idle
    .type   gpu_asm_wait_idle, %function
gpu_asm_wait_idle:
    mov     r3, #0                  @ leituras ociosas seguidas
1:  ldr     r2, [r0, #REG_STATUS]
    and     r2, r2, #(STS_EMPTY | STS_BUSY)
    cmp     r2, #STS_EMPTY          @ vazia e nao ocupada?
    addeq   r3, r3, #1
    movne   r3, #0
    cmp     r3, #2
    moveq   r0, #0
    bxeq    lr
    subs    r1, r1, #1
    bne     1b
    mvn     r0, #0
    bx      lr
    .size   gpu_asm_wait_idle, .-gpu_asm_wait_idle

    .ltorg
    .section .note.GNU-stack,"",%progbits
