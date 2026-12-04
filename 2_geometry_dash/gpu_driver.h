/*
 * gpu_driver.h  –  Driver ARM/HPS para o GPU FPGA (DE1-SoC)
 *
 *   0xFF200000 + 0x00  →  CMD     (escreve instrução 32-bit)
 *   0xFF200000 + 0x10  →  STATUS  (lê empty/full/busy/done/flags)
 */

#ifndef GPU_DRIVER_H
#define GPU_DRIVER_H

#include <stdint.h>
#include <stddef.h>

#define LW_BRIDGE_BASE   0xFF200000u
#define LW_BRIDGE_SPAN   0x00001000u

#define REG_CMD          0x00   /* write: instrução 32-bit */
#define REG_STATUS       0x10   /* read:  status */

/* Bits de STATUS (iguais ao hardware, ver ghrd_top.v) */
#define STS_EMPTY        (1u << 0)
#define STS_FULL         (1u << 1)   /* "quase cheia" (folga de 6 posições) */
#define STS_BUSY         (1u << 2)
#define STS_DONE         (1u << 3)
#define STS_HW_V3        (1u << 4)   /* hardware com duplo buffer + FRAME_SWAP */
#define STS_DISPLAY      (1u << 5)   /* flag de exibição ligada */

/* Opcodes da ISA */
#define OP_NOP           0x00000000u
#define OP_CLEAR         0x20000000u
#define OP_COLOR(c)      (0x10000000u | ((c) & 0xFFu))
/* Campos x/y/w/h: instruction[26:18] e instruction[17:10]. */
#define OP_XY(x,y)       (0x30000000u | (((x) & 0x1FFu) << 18) | (((y) & 0xFFu) << 10))
#define OP_WH(w,h)       (0x40000000u | (((w) & 0x1FFu) << 18) | (((h) & 0xFFu) << 10))
#define OP_RECT          0x50000000u
#define OP_TRI           0x60000000u
#define OP_SET_SPRITE(id,x,y,mir,tile) \
    (0x70000000u | (((id)&0x1Fu)<<23) | (((x)&0x1FFu)<<14) | (((y)&0xFFu)<<6) | \
     (((mir)&0x3u)<<4) | ((tile)&0x0Fu))
#define OP_T1(x,y)       (0x80000000u | (((x)&0x1FFu)<<18) | (((y)&0xFFu)<<10))
#define OP_T2(x,y)       (0x90000000u | (((x)&0x1FFu)<<18) | (((y)&0xFFu)<<10))
#define OP_MIRROR        0xA0000000u
#define OP_SET_SCROLL(x,y) (0xB0000000u | (((x)&0x1FFu)<<18) | (((y)&0xFFu)<<10))
#define OP_MV_SPRITE(id,x,y) \
    (0xC0000000u | (((id)&0x1Fu)<<23) | (((x)&0x1FFu)<<14) | (((y)&0xFFu)<<6))
#define OP_ERS_SPRITE(id) (0xD0000000u | (((id)&0x1Fu)<<23))
#define OP_MV_SCROLL(x,y) (0xE0000000u | (((x)&0x1FFu)<<18) | (((y)&0xFFu)<<10))
#define OP_HALT          0xF0000000u
#define OP_ERS_BACK      0x01000000u
#define OP_DFN_PRTY(p)   (0x02000000u | ((p)&0x3u))
#define OP_MV_PRTY(p)    (0x03000000u | ((p)&0x3u))
#define OP_FRAME_SWAP    0x04000000u            /* troca buffers no próximo VSYNC */
#define OP_DISPLAY(on)   (0x05000000u | ((on) ? 1u : 0u))   /* FLAG de exibição */

#define GPU_SCREEN_W     320
#define GPU_SCREEN_H     240

/* Índice 0x00 é TRANSPARENTE no compositor. Para preto use 0x01 (quase preto)
   ou 0x00 só quando quiser mostrar o fundo. */
#define COLOR_BLACK      0x01
#define COLOR_RED        0xE0
#define COLOR_GREEN      0x1C
#define COLOR_BLUE       0x03
#define COLOR_YELLOW     0xFC
#define COLOR_WHITE      0xFF
#define COLOR_CYAN       0x1F
#define COLOR_MAGENTA    0xE3

/* ---- Driver de baixo nivel em Assembly ARM (gpu_asm.S) ---- */
int       gpu_asm_open(const char *path);
void     *gpu_asm_map(int fd, unsigned phys_addr, unsigned span);
int       gpu_asm_unmap(void *addr, unsigned span);
int       gpu_asm_close(int fd);
void      gpu_asm_write(volatile uint32_t *base, uint32_t word);
uint32_t  gpu_asm_status(volatile uint32_t *base);
int       gpu_asm_wait_not_full(volatile uint32_t *base, unsigned max_polls);
int       gpu_asm_send(volatile uint32_t *base, uint32_t word,
                       uint32_t *last_word, unsigned max_polls);
int       gpu_asm_wait_idle(volatile uint32_t *base, unsigned max_polls);

/* cada leitura de STATUS pela ponte leva ~0,3-1 us */
#define GPU_POLLS_PER_US 3u

typedef struct {
    volatile uint32_t *base;     /* inicio da ponte mapeada (CMD em +0x00) */
    volatile uint32_t *cmd;
    volatile uint32_t *status;
    void             *map_base;
    int               fd;
    uint32_t          last_word;
    int               has_last_word;
    int               hw_v3;        /* 1 = bitstream novo (duplo buffer) */
    int               errors;       /* nº de timeouts (não imprime em loop) */
} gpu_t;

int      gpu_open(gpu_t *g);
void     gpu_close(gpu_t *g);
int      gpu_send(gpu_t *g, uint32_t word);
int      gpu_send_program(gpu_t *g, const uint32_t *prog, size_t n);
uint32_t gpu_status(gpu_t *g);
int      gpu_wait_idle(gpu_t *g, int timeout_us);
int      gpu_wait_not_full(gpu_t *g, int timeout_us);

void gpu_clear(gpu_t *g);
void gpu_color(gpu_t *g, uint8_t c);
void gpu_rect(gpu_t *g, int x, int y, int w, int h);   /* com recorte na tela */
void gpu_tri(gpu_t *g, int x0, int y0, int x1, int y1, int x2, int y2);
void gpu_set_sprite(gpu_t *g, int id, int x, int y, int mirror, int tile);
void gpu_move_sprite(gpu_t *g, int id, int x, int y);
void gpu_erase_sprite(gpu_t *g, int id);
void gpu_set_scroll(gpu_t *g, int x, int y);
void gpu_move_scroll(gpu_t *g, int x, int y);
void gpu_halt(gpu_t *g);

/* Duplo buffer / flag de exibição */
int  gpu_swap(gpu_t *g);            /* FRAME_SWAP + espera o VSYNC */
void gpu_display(gpu_t *g, int on); /* liga/desliga a imagem no monitor */
void gpu_reset_state(gpu_t *g);     /* apaga sprites, desliga BG, prioridade 0 */

/* Utilidades de tempo (sem usleep) */
double gpu_now(void);
void   gpu_sleep_us(long us);

#endif
