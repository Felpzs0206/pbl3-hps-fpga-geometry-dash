/* _GNU_SOURCE habilita nanosleep/gettimeofday/MAP_* em QUALQUER glibc
   (inclusive as antigas da DE1-SoC, onde _DEFAULT_SOURCE não existe e o
   gcc reclamava de "implicit declaration of function usleep"). */
#define _GNU_SOURCE

/*
 * gpu_driver.c – Driver ARM (offsets 0x00 = CMD, 0x10 = STATUS)
 *
 * O acesso ao hardware (open/mmap, escrita no CMD, leitura do STATUS,
 * controle de fluxo e espera) esta em ASSEMBLY ARM: gpu_asm.S.
 * Este arquivo monta as instrucoes da ISA e chama essas funcoes.
 *
 * Mudanças importantes:
 *  - NENHUM usleep por comando. O mapeamento /dev/mem com O_SYNC é
 *    "strongly ordered": cada escrita só termina quando chega no PIO, e a
 *    FPGA detecta a mudança em 20 ns. O usleep(8) virava ~80-100 us no
 *    Linux e deixava cada quadro com dezenas de ms (jogo dessincronizado).
 *  - Controle de fluxo pelo bit FULL (o hardware avisa com folga).
 *  - Não usa system(): habilita a ponte escrevendo direto no sysfs e não
 *    imprime erro de shell no terminal.
 *  - Recorte de retângulos na tela (coordenadas negativas não "dão a volta").
 */
#include "gpu_driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <errno.h>

/* ------------------------------------------------------------------ */
/* tempo                                                              */
/* ------------------------------------------------------------------ */
double gpu_now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

void gpu_sleep_us(long us)
{
    struct timespec ts;
    if (us <= 0) return;
    ts.tv_sec  = us / 1000000L;
    ts.tv_nsec = (us % 1000000L) * 1000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) { /* continua */ }
}

/* ------------------------------------------------------------------ */
/* abertura  (open / mmap / munmap / close feitos em Assembly)         */
/* ------------------------------------------------------------------ */
static void enable_bridge_quietly(void)
{
    /* Kernels Altera 3.x/4.x. Se o arquivo nao existir (ponte ja habilitada
       pelo U-Boot ou kernel diferente), simplesmente ignora. */
    FILE *f = fopen("/sys/class/fpga-bridge/lwhps2fpga/enable", "w");
    if (f) {
        fputs("1", f);
        fclose(f);
    }
}

int gpu_open(gpu_t *g)
{
    void *m;

    if (!g) return -1;
    memset(g, 0, sizeof(*g));
    g->fd = -1;

    enable_bridge_quietly();

    g->fd = gpu_asm_open("/dev/mem");                       /* ASM: svc open */
    if (g->fd < 0) {
        errno = -g->fd;
        perror("gpu_open: open /dev/mem (rode com sudo)");
        g->fd = -1;
        return -1;
    }

    m = gpu_asm_map(g->fd, LW_BRIDGE_BASE, LW_BRIDGE_SPAN); /* ASM: svc mmap2 */
    if ((unsigned long)m >= (unsigned long)-4095L) {
        errno = (int)-(long)m;
        perror("gpu_open: mmap");
        gpu_asm_close(g->fd);
        g->fd = -1;
        return -1;
    }

    g->map_base = m;
    g->base   = (volatile uint32_t *)m;
    g->cmd    = (volatile uint32_t *)((char *)m + REG_CMD);
    g->status = (volatile uint32_t *)((char *)m + REG_STATUS);

    /* Estado conhecido do PIO: NOP (0). Assim a 1a instrucao real sempre
       gera uma "mudanca", mesmo que o programa anterior tenha parado com
       o mesmo valor. */
    gpu_asm_write(g->base, OP_NOP);
    g->last_word = OP_NOP;
    g->has_last_word = 1;

    g->hw_v3 = (gpu_status(g) & STS_HW_V3) ? 1 : 0;
    return 0;
}

void gpu_close(gpu_t *g)
{
    if (!g) return;
    if (g->map_base)
        gpu_asm_unmap(g->map_base, LW_BRIDGE_SPAN);
    if (g->fd >= 0)
        gpu_asm_close(g->fd);
    memset(g, 0, sizeof(*g));
    g->fd = -1;
}

uint32_t gpu_status(gpu_t *g)
{
    return (g && g->base) ? gpu_asm_status(g->base) : 0;
}

/* ------------------------------------------------------------------ */
/* espera (Assembly)                                                  */
/* ------------------------------------------------------------------ */
static unsigned us_to_polls(int timeout_us)
{
    if (timeout_us < 1) timeout_us = 1;
    return (unsigned)timeout_us * GPU_POLLS_PER_US;
}

int gpu_wait_not_full(gpu_t *g, int timeout_us)
{
    if (!g || !g->base) return -1;
    return gpu_asm_wait_not_full(g->base, us_to_polls(timeout_us));
}

int gpu_wait_idle(gpu_t *g, int timeout_us)
{
    if (!g || !g->base) return -1;
    return gpu_asm_wait_idle(g->base, us_to_polls(timeout_us));
}

/* ------------------------------------------------------------------ */
/* envio (Assembly: controle de fluxo + NOP entre palavras iguais)    */
/* ------------------------------------------------------------------ */
int gpu_send(gpu_t *g, uint32_t word)
{
    if (!g || !g->base) return -1;
    if (gpu_asm_send(g->base, word, &g->last_word, us_to_polls(200000)) < 0) {
        if (g->errors++ == 0)
            fprintf(stderr, "gpu: FIFO nao esvazia (FPGA programada? bitstream certo?)\n");
        return -1;
    }
    return 0;
}

int gpu_send_program(gpu_t *g, const uint32_t *prog, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (gpu_send(g, prog[i]) < 0)
            return -1;
    }
    return gpu_wait_idle(g, 2000000);
}

/* ------------------------------------------------------------------ */
/* primitivas                                                         */
/* ------------------------------------------------------------------ */
void gpu_clear(gpu_t *g)            { gpu_send(g, OP_CLEAR); }
void gpu_color(gpu_t *g, uint8_t c) { gpu_send(g, OP_COLOR(c)); }
void gpu_halt(gpu_t *g)             { gpu_send(g, OP_HALT); }

void gpu_rect(gpu_t *g, int x, int y, int w, int h)
{
    /* Recorte: o campo X tem 9 bits; -5 viraria 507 e desenharia lixo. */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GPU_SCREEN_W) w = GPU_SCREEN_W - x;
    if (y + h > GPU_SCREEN_H) h = GPU_SCREEN_H - y;
    if (w <= 0 || h <= 0) return;

    gpu_send(g, OP_XY(x, y));
    gpu_send(g, OP_WH(w, h));
    gpu_send(g, OP_RECT);
}

static int on_screen_x(int x) { return x >= 0 && x < GPU_SCREEN_W; }
static int on_screen_y(int y) { return y >= 0 && y < GPU_SCREEN_H; }

void gpu_tri(gpu_t *g, int x0, int y0, int x1, int y1, int x2, int y2)
{
    /* Triângulo com vértice fora da tela à esquerda/acima não pode ser
       enviado (campos sem sinal). À direita o hardware já recorta. */
    if (x0 < 0 || x1 < 0 || x2 < 0) return;
    if (!on_screen_y(y0) || !on_screen_y(y1) || !on_screen_y(y2)) return;
    if (!on_screen_x(x0) && !on_screen_x(x1) && !on_screen_x(x2)) return;
    if (x0 > 511 || x1 > 511 || x2 > 511) return;

    gpu_send(g, OP_XY(x0, y0));
    gpu_send(g, OP_T1(x1, y1));
    gpu_send(g, OP_T2(x2, y2));
    gpu_send(g, OP_TRI);
}

void gpu_set_sprite(gpu_t *g, int id, int x, int y, int mirror, int tile)
{
    gpu_send(g, OP_SET_SPRITE(id, x, y, mirror, tile));
}

void gpu_move_sprite(gpu_t *g, int id, int x, int y)
{
    gpu_send(g, OP_MV_SPRITE(id, x, y));
}

void gpu_erase_sprite(gpu_t *g, int id)
{
    gpu_send(g, OP_ERS_SPRITE(id));
}

void gpu_set_scroll(gpu_t *g, int x, int y)
{
    gpu_send(g, OP_SET_SCROLL(x, y));
}

void gpu_move_scroll(gpu_t *g, int x, int y)
{
    gpu_send(g, OP_MV_SCROLL(x, y));
}

/* ------------------------------------------------------------------ */
/* duplo buffer + flag                                                */
/* ------------------------------------------------------------------ */
int gpu_swap(gpu_t *g)
{
    /* Bitstream novo: a GPU fica parada até o VSYNC e então troca o buffer.
       Esperar "ocioso" aqui trava o jogo no ritmo do monitor (~60 Hz). */
    gpu_send(g, OP_FRAME_SWAP);
    return gpu_wait_idle(g, 100000);
}

void gpu_display(gpu_t *g, int on)
{
    gpu_send(g, OP_DISPLAY(on));
    gpu_wait_idle(g, 100000);
}

void gpu_reset_state(gpu_t *g)
{
    int id;
    gpu_send(g, OP_ERS_BACK);           /* background de tiles desligado */
    gpu_send(g, OP_DFN_PRTY(0));        /* Sprite > Polígono > BG */
    for (id = 0; id < 32; id++)         /* nenhum sprite antigo na tela */
        gpu_erase_sprite(g, id);
    gpu_wait_idle(g, 100000);
}
