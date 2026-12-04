#define _GNU_SOURCE

/*
 * geometry_dash.c  –  Geometry Dash para HPS + GPU FPGA (DE1-SoC)
 *
 * O QUE TEM:
 *   - Modos de jogo: CUBO (pula e gira) e NAVE (cada toque impulsiona)
 *   - Portais: nave, cubo, gravidade invertida / normal, velocidade lenta /
 *     normal / rapida
 *   - Orb amarelo (pulo no ar), orb azul (inverte a gravidade),
 *     pad amarelo (super pulo), blocos solidos (da para subir neles)
 *   - 3 moedas secretas por fase, porcentagem, contador de tentativas,
 *     particulas, rastro da nave, explosao, pausa, recorde salvo em arquivo
 *   - 3 fases FIXAS (iguais em toda tentativa, como no GD de verdade)
 *
 * IMAGEM ESTAVEL: cada quadro e desenhado inteiro no buffer de tras e
 * trocado no VSYNC (FRAME_SWAP). A tela so liga depois que o programa
 * esta pronto e desliga ao sair (flag DISPLAY).
 *
 * Controles:
 *   ESPACO / W / seta cima / ENTER  pular / impulsionar a nave / confirmar
 *   A / D ou setas                  escolher fase
 *   P                               pausa
 *   R                               reiniciar a fase
 *   M                               voltar ao menu de fases
 *   ESC / X / Ctrl+C                sair
 *
 * Compilar no HPS:
 *   gcc -std=c99 -O2 -Wall -Wextra -o geometry_dash geometry_dash.c gpu_driver.c gpu_asm.S -lm
 *   sudo ./geometry_dash
 */

#include "gpu_driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <fcntl.h>
#include <signal.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/input.h>     /* teclado e mouse USB (/dev/input/eventX) */

/* ============================ TELA ============================ */

#define SCREEN_W        GPU_SCREEN_W
#define SCREEN_H        GPU_SCREEN_H
#define HUD_H           22           /* faixa do topo (barra e porcentagem) */
#define CEIL_Y          28           /* teto da area de jogo */
#define GROUND_Y        195          /* chao */
#define PS              16           /* tamanho do jogador (hitbox) */
#define PLAYER_SCREEN_X 70

/* ============================ FISICA (por quadro) ============================ */

#define FRAME_DT        (1.0 / 59.52) /* VGA 640x480 @ 25,000 MHz */
#define MAX_STEPS       4

#define CUBE_G          0.50f
#define CUBE_JUMP       -7.8f        /* ~61 px de altura */
#define CUBE_MAXV       11.0f
#define PAD_JUMP        -10.6f       /* pad amarelo: ~112 px */
#define ORB_JUMP        -7.8f
#define CUBE_ROT        5.8f         /* graus por quadro no ar (~180 por pulo) */

#define SHIP_G          0.30f
#define SHIP_FLAP       -4.4f        /* cada toque (terminal) */
#define SHIP_LIFT       0.55f        /* segurando (teclado/mouse USB) */
#define SHIP_MAXV       5.0f

#define SPEED_SLOW      1.90f
#define SPEED_NORMAL    2.40f
#define SPEED_FAST      3.00f

#define JUMP_BUFFER     8            /* toque ate 8 quadros antes de tocar o chao vale */

/* ============================ OBJETOS ============================ */

typedef enum {
    OBJ_SPIKE_UP = 0,   /* espinho no chao */
    OBJ_SPIKE_DOWN,     /* espinho no teto */
    OBJ_BLOCK,          /* bloco solido */
    OBJ_PAD,            /* pad amarelo no chao  (arg=1: no teto) */
    OBJ_ORB_YELLOW,
    OBJ_ORB_BLUE,
    OBJ_PORTAL_SHIP,
    OBJ_PORTAL_CUBE,
    OBJ_PORTAL_GRAV_UP,   /* gravidade invertida */
    OBJ_PORTAL_GRAV_DOWN, /* gravidade normal */
    OBJ_PORTAL_SPEED,     /* arg = 0 lenta, 1 normal, 2 rapida */
    OBJ_COIN,             /* arg = indice da moeda 0..2 */
    OBJ_DECO              /* decoracao (sem colisao) */
} obj_type_t;

typedef struct {
    int x, y, w, h;      /* mundo: x; tela: y */
    int type;
    int arg;
} obj_t;

#define MAX_OBJ 600

typedef struct {
    const char *name;
    obj_t  o[MAX_OBJ];
    int    n;
    int    end_x;
    int    sky, sky2, ground, stripe, accent, spike;
} level_t;

#define NUM_LEVELS 4
#define ENDLESS    3              /* indice da fase infinita */
static level_t levels[NUM_LEVELS];

/* ============================ ESTADO DA TENTATIVA ============================
   Tudo que muda durante uma tentativa fica em game_t (o bot de teste copia
   essa estrutura para simular o futuro). */

enum { MODE_CUBE = 0, MODE_SHIP = 1 };
enum { SIM_ALIVE = 0, SIM_DEAD = 1, SIM_WIN = 2 };

typedef struct {
    float x, y, vy;
    float speed;
    float angle;          /* rotacao visual do cubo (graus) */
    int   on_ground;
    int   mode;
    int   gdir;           /* +1 normal, -1 invertida */
    int   press;          /* toque guardado (quadros restantes) */
    int   hold;           /* botao SEGURADO (teclado/mouse USB) */
    int   coins;          /* bits das moedas pegas nesta tentativa */
    int   coin_count;     /* total de moedas (fase infinita) */
    int   frame;
    int   event;          /* efeito visual do ultimo passo (para particulas) */
    int   event_obj;
    unsigned char used[MAX_OBJ];
} game_t;

enum { EV_NONE = 0, EV_ORB, EV_PAD, EV_PORTAL, EV_COIN };

/* ============================ ESTADO GLOBAL ============================ */

typedef enum {
    ST_TITLE, ST_LEVEL_SELECT, ST_PLAYING, ST_EXPLODE, ST_DEAD, ST_WIN
} screen_t;

static gpu_t    gpu;
static int      gpu_is_open = 0;
static screen_t state = ST_TITLE;
static game_t   G;
static int      cur = 0;                  /* fase selecionada */
static int      paused = 0;
static int      attempts[NUM_LEVELS];
static int      best_pct[NUM_LEVELS];     /* fase infinita: melhor pontuacao */
static int      best_coins[NUM_LEVELS];
static int      new_record = 0;
static int      explode_timer = 0;
static int      flash_timer = 0;
static int      frames_to_redraw = 0;
static int      last_win = 0;             /* explosao/fogos terminam em vitoria? */
static int      anim = 0;                 /* contador global de animacao */
static volatile sig_atomic_t running = 1;

static struct termios old_term;
static int old_fl = -1;
static int term_saved = 0;

#define SAVE_FILE "geometry_dash.sav"

/* ============================ PARTICULAS (so visual) ============================ */

#define MAX_PART 64
typedef struct { float x, y, vx, vy; int life, color, size; } part_t;
static part_t parts[MAX_PART];

#define TRAIL_N 8
static float trail_x[TRAIL_N], trail_y[TRAIL_N];
static int   trail_len = 0;

static unsigned rng_state = 1;
static int rnd(int n) { rng_state = rng_state * 1103515245u + 12345u; return (int)((rng_state >> 16) % (unsigned)n); }

static void spawn(float x, float y, int count, int color, float spd, int life)
{
    int i, k = 0;
    for (i = 0; i < MAX_PART && k < count; i++) {
        if (parts[i].life > 0) continue;
        {
            float a = (float)rnd(360) * 3.14159f / 180.0f;
            float s = spd * (0.4f + (float)rnd(60) / 100.0f);
            parts[i].x = x; parts[i].y = y;
            parts[i].vx = cosf(a) * s; parts[i].vy = sinf(a) * s;
            parts[i].life = life / 2 + rnd(life / 2 + 1);
            parts[i].color = color;
            parts[i].size = 2 + rnd(3);
        }
        k++;
    }
}

static void update_particles(void)
{
    int i;
    for (i = 0; i < MAX_PART; i++) {
        if (parts[i].life <= 0) continue;
        parts[i].x += parts[i].vx;
        parts[i].y += parts[i].vy;
        parts[i].vy += 0.12f;
        parts[i].life--;
    }
}

/* ============================ TERMINAL / SAIDA ============================ */

static void restore_term(void)
{
    if (term_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old_term);
        term_saved = 0;
    }
    if (old_fl != -1) {
        fcntl(STDIN_FILENO, F_SETFL, old_fl);   /* tira O_NONBLOCK do shell */
        old_fl = -1;
    }
}

static void setup_term(void)
{
    struct termios t;
    old_fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (old_fl != -1) fcntl(STDIN_FILENO, F_SETFL, old_fl | O_NONBLOCK);
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &old_term) < 0)
        return;
    term_saved = 1;
    t = old_term;
    t.c_lflag &= ~(ICANON | ECHO);
    t.c_cc[VMIN]  = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

static void save_progress(void)
{
    FILE *f = fopen(SAVE_FILE, "w");
    int i;
    if (!f) return;
    for (i = 0; i < NUM_LEVELS; i++)
        fprintf(f, "%d %d %d\n", best_pct[i], best_coins[i], attempts[i]);
    fclose(f);
}

static void load_progress(void)
{
    FILE *f = fopen(SAVE_FILE, "r");
    int i;
    if (!f) return;
    for (i = 0; i < NUM_LEVELS; i++) {
        if (fscanf(f, "%d %d %d", &best_pct[i], &best_coins[i], &attempts[i]) != 3) {
            best_pct[i] = best_coins[i] = attempts[i] = 0;
        }
    }
    fclose(f);
}

/* ============================ TECLADO E MOUSE USB ============================
   Um teclado/mouse ligado na USB da DE1-SoC NAO manda teclas para o terminal
   SSH/serial: o Linux entrega em /dev/input/eventX. Aqui lemos esses
   dispositivos direto (precisa de sudo), com plug-and-play.
   Vantagem: sabemos quando o botao esta SEGURADO -> igual ao GD de verdade
   (segurar = pular sem parar no cubo / subir com a nave). */

#define MAX_EVDEV 8
static int    ev_fd[MAX_EVDEV];
static int    ev_num[MAX_EVDEV];
static int    ev_count = 0;
static int    usb_jump = 0;        /* bits dos botoes de pulo segurados */
static int    usb_ctrl = 0;
static int    mouse_dx = 0;
static double ev_next_scan = 0.0;

#define LONG_BITS (8 * (int)sizeof(long))
static int bit_set(const unsigned long *b, int n)
{
    return (int)((b[n / LONG_BITS] >> (n % LONG_BITS)) & 1UL);
}

static void evdev_close(int i)
{
    ioctl(ev_fd[i], EVIOCGRAB, 0);
    close(ev_fd[i]);
    ev_fd[i]  = ev_fd[ev_count - 1];
    ev_num[i] = ev_num[ev_count - 1];
    ev_count--;
}

static void evdev_scan(void)
{
    int n, i;
    for (n = 0; n < 32 && ev_count < MAX_EVDEV; n++) {
        char path[32], name[64] = "?";
        unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1];
        int fd, open_already = 0, is_kbd, is_mouse;

        for (i = 0; i < ev_count; i++) if (ev_num[i] == n) open_already = 1;
        if (open_already) continue;

        snprintf(path, sizeof(path), "/dev/input/event%d", n);
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        memset(keys, 0, sizeof(keys));
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) { close(fd); continue; }
        is_kbd   = bit_set(keys, KEY_SPACE);
        is_mouse = bit_set(keys, BTN_LEFT);
        if (!is_kbd && !is_mouse) { close(fd); continue; }

        /* exclusivo: as teclas nao vazam para o console/login da placa */
        ioctl(fd, EVIOCGRAB, 1);
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        name[sizeof(name) - 1] = 0;
        ev_fd[ev_count] = fd;
        ev_num[ev_count] = n;
        ev_count++;
        printf("USB conectado: %s (%s)\n", name, is_kbd ? "teclado" : "mouse");
    }
}

static void evdev_close_all(void)
{
    while (ev_count > 0) evdev_close(0);
}

static void handle_key(int k);

static int jump_bit(int code)
{
    switch (code) {
    case KEY_SPACE: return 1;
    case KEY_UP:    return 2;
    case KEY_W:     return 4;
    case KEY_ENTER: case KEY_KPENTER: return 8;
    case BTN_LEFT:  return 16;
    default:        return 0;
    }
}

static void evdev_event(const struct input_event *e)
{
    if (e->type == EV_KEY) {
        int down = (e->value == 1), up = (e->value == 0);
        int jb = jump_bit(e->code);

        if (jb) {
            if (down) { usb_jump |= jb; handle_key(' '); }
            if (up)   usb_jump &= ~jb;
            return;
        }
        if (e->code == KEY_LEFTCTRL || e->code == KEY_RIGHTCTRL) { usb_ctrl = (e->value != 0); return; }
        if (!down) return;
        switch (e->code) {
        case KEY_C:     if (usb_ctrl) running = 0; break;
        case KEY_ESC:   handle_key(27); break;
        case KEY_X:     handle_key('x'); break;
        case KEY_A: case KEY_LEFT:  handle_key('L'); break;
        case KEY_D: case KEY_RIGHT: handle_key('R' + 128); break;
        case KEY_P: case BTN_RIGHT: handle_key('p'); break;
        case KEY_R:     handle_key('r'); break;
        case KEY_M:     handle_key('m'); break;
        default: break;
        }
    } else if (e->type == EV_REL) {
        /* no menu de fases: arrastar o mouse ou girar a rodinha troca a fase */
        if (state != ST_LEVEL_SELECT) { mouse_dx = 0; return; }
        if (e->code == REL_X) {
            mouse_dx += e->value;
            if (mouse_dx >  90) { mouse_dx = 0; handle_key('R' + 128); }
            if (mouse_dx < -90) { mouse_dx = 0; handle_key('L'); }
        } else if (e->code == REL_WHEEL) {
            handle_key(e->value > 0 ? 'L' : 'R' + 128);
        }
    }
}

static void evdev_poll(void)
{
    int i;
    struct input_event ev[32];

    if (gpu_now() >= ev_next_scan) {            /* plug-and-play: procura a cada 1 s */
        evdev_scan();
        ev_next_scan = gpu_now() + 1.0;
    }
    for (i = 0; i < ev_count; i++) {
        ssize_t n;
        while ((n = read(ev_fd[i], ev, sizeof(ev))) > 0) {
            int k, cnt = (int)(n / (ssize_t)sizeof(struct input_event));
            for (k = 0; k < cnt && running; k++) evdev_event(&ev[k]);
        }
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            printf("USB desconectado.\n");
            usb_jump = 0;
            evdev_close(i);
            i--;
        }
    }
}

static void shutdown_all(void)
{
    evdev_close_all();
    if (gpu_is_open) {
        gpu_display(&gpu, 0);
        gpu_close(&gpu);
        gpu_is_open = 0;
    }
    restore_term();
}

static void on_signal(int sig) { (void)sig; running = 0; }

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP,  &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
}

/* ============================ CONSTRUCAO DAS FASES ============================ */

static level_t *LB;      /* fase sendo montada */

static void add(int type, int x, int y, int w, int h, int arg)
{
    if (LB->n >= MAX_OBJ) return;
    LB->o[LB->n].type = type;
    LB->o[LB->n].x = x; LB->o[LB->n].y = y;
    LB->o[LB->n].w = w; LB->o[LB->n].h = h;
    LB->o[LB->n].arg = arg;
    LB->n++;
}

/* side: 0 = chao, 1 = teto */
static int spikes(int x, int n, int side)
{
    int i;
    for (i = 0; i < n; i++) {
        if (side == 0) add(OBJ_SPIKE_UP,   x + i * 18, GROUND_Y - 22, 18, 22, 0);
        else           add(OBJ_SPIKE_DOWN, x + i * 18, CEIL_Y,        18, 22, 0);
    }
    return x + n * 18;
}

static void block(int x, int w, int h, int side)
{
    if (side == 0) add(OBJ_BLOCK, x, GROUND_Y - h, w, h, 0);
    else           add(OBJ_BLOCK, x, CEIL_Y,       w, h, 0);
}

static void pad(int x, int side)
{
    if (side == 0) add(OBJ_PAD, x, GROUND_Y - 4, 18, 4, 0);
    else           add(OBJ_PAD, x, CEIL_Y,       18, 4, 1);
}

static void orb(int type, int cx, int cy)   { add(type, cx - 9, cy - 9, 18, 18, 0); }
static void coin(int cx, int cy, int idx)   { add(OBJ_COIN, cx - 6, cy - 6, 12, 12, idx); }
static void portal(int type, int x, int cy, int arg) { add(type, x, cy - 32, 14, 64, arg); }

/* coluna da nave: pilar no chao e no teto com uma abertura centrada em cy */
static void ship_column(int x, int cy, int gap, int w)
{
    int top = cy - gap / 2, bot = cy + gap / 2;
    if (top > CEIL_Y)   add(OBJ_BLOCK, x, CEIL_Y, w, top - CEIL_Y, 0);
    if (bot < GROUND_Y) add(OBJ_BLOCK, x, bot, w, GROUND_Y - bot, 0);
}

static int cmp_obj(const void *a, const void *b)
{
    const obj_t *p = (const obj_t *)a, *q = (const obj_t *)b;
    return p->x - q->x;
}

static void finish_level(int end_x)
{
    LB->end_x = end_x;
    qsort(LB->o, (size_t)LB->n, sizeof(obj_t), cmp_obj);
}

/* -------- FASE 1: NEON (normal) -------- */
static void build_level_1(void)
{
    int c = 380, i, cy;
    LB = &levels[0];
    memset(LB, 0, sizeof(*LB));
    LB->name = "NEON";
    LB->sky = 0x03; LB->sky2 = 0x07; LB->ground = 0x18; LB->stripe = 0x10;
    LB->accent = COLOR_CYAN; LB->spike = COLOR_WHITE;

    /* aquecimento */
    spikes(c, 1, 0);             c += 170;
    spikes(c, 1, 0);             c += 150;
    spikes(c, 2, 0);             c += 190;
    /* blocos: sobe e desce */
    block(c, 24, 24, 0);         c += 90;
    block(c, 48, 48, 0);         spikes(c + 48, 1, 0); c += 200;
    spikes(c, 1, 0);             c += 160;
    /* pad amarelo + fileira de espinhos; moeda 1 la em cima */
    pad(c, 0);
    spikes(c + 26, 3, 0);
    coin(c + 44, GROUND_Y - 118, 0);
    c += 230;
    /* orb amarelo sobre um poco de espinhos */
    spikes(c, 6, 0);
    orb(OBJ_ORB_YELLOW, c + 42, GROUND_Y - 62);
    c += 6 * 18 + 160;
    spikes(c, 2, 0);             c += 200;

    /* ===== NAVE ===== */
    portal(OBJ_PORTAL_SHIP, c, GROUND_Y - 40, 0); c += 160;
    cy = 120;
    for (i = 0; i < 9; i++) {
        static const int path[9] = {130, 115, 100, 115, 135, 150, 135, 115, 110};
        cy = path[i];
        ship_column(c, cy, 84, 22);
        if (i == 5) coin(c + 60, cy - 40, 1);   /* moeda 2: fora da linha reta */
        c += 110;
    }
    portal(OBJ_PORTAL_CUBE, c + 20, cy, 0); c += 200;

    /* final em cubo */
    spikes(c, 1, 0);             c += 140;
    block(c, 24, 24, 0);
    block(c + 60, 24, 48, 0);
    block(c + 120, 24, 72, 0);
    coin(c + 132, GROUND_Y - 72 - 40, 2);       /* moeda 3: no alto da escada */
    c += 230;
    spikes(c, 2, 0);             c += 190;
    spikes(c, 1, 0);             c += 150;
    spikes(c, 3, 0);             c += 260;
    finish_level(c);
}

/* -------- FASE 2: PULSE (gravidade + velocidade) -------- */
static void build_level_2(void)
{
    int c = 380, i, cy;
    LB = &levels[1];
    memset(LB, 0, sizeof(*LB));
    LB->name = "PULSE";
    LB->sky = 0x43; LB->sky2 = 0x63; LB->ground = 0x83; LB->stripe = 0x62;
    LB->accent = COLOR_MAGENTA; LB->spike = COLOR_MAGENTA;

    spikes(c, 1, 0);             c += 150;
    spikes(c, 2, 0);             c += 170;
    portal(OBJ_PORTAL_SPEED, c, GROUND_Y - 40, 2); c += 140;   /* RAPIDO */
    spikes(c, 1, 0);             c += 190;
    spikes(c, 2, 0);             c += 210;
    block(c, 72, 24, 0);         spikes(c + 72, 2, 0); c += 260;

    /* ===== GRAVIDADE INVERTIDA (cubo no teto) ===== */
    portal(OBJ_PORTAL_GRAV_UP, c, 110, 0); c += 180;
    spikes(c, 1, 1);             c += 180;
    spikes(c, 2, 1);             c += 200;
    coin(c - 100, CEIL_Y + 70, 0);              /* moeda 1: no meio do pulo */
    spikes(c, 1, 1);             c += 160;
    portal(OBJ_PORTAL_GRAV_DOWN, c, 110, 0); c += 220;
    portal(OBJ_PORTAL_SPEED, c, GROUND_Y - 40, 1); c += 120;   /* normal */

    /* orb azul: sobe para o teto por cima dos espinhos e volta no 2o orb */
    spikes(c, 8, 0);
    orb(OBJ_ORB_BLUE, c + 34, GROUND_Y - 52);
    orb(OBJ_ORB_BLUE, c + 118, CEIL_Y + 12);
    spikes(c + 190, 3, 1);                      /* quem nao voltar, morre no teto */
    c += 8 * 18 + 220;
    spikes(c, 2, 0);             c += 200;

    /* ===== NAVE com gravidade invertida no meio ===== */
    portal(OBJ_PORTAL_SHIP, c, GROUND_Y - 40, 0); c += 160;
    for (i = 0; i < 12; i++) {
        static const int path[12] = {130, 110, 95, 110, 130, 150, 155, 140, 120, 105, 115, 130};
        cy = path[i];
        if (i == 6) { portal(OBJ_PORTAL_GRAV_UP, c - 50, cy, 0); }
        if (i == 10) { portal(OBJ_PORTAL_GRAV_DOWN, c - 50, cy, 0); }
        ship_column(c, cy, 80, 22);
        if (i == 3) coin(c + 55, cy + 34, 1);
        c += 105;
    }
    portal(OBJ_PORTAL_CUBE, c + 20, 130, 0); c += 200;

    pad(c, 0);
    block(c + 76, 24, 84, 0);                   /* parede: so passa com o pad */
    coin(c + 88, GROUND_Y - 84 - 22, 2);        /* moeda 3: em cima da parede */
    c += 260;
    spikes(c, 2, 0);             c += 190;
    spikes(c, 3, 0);             c += 260;
    finish_level(c);
}

/* -------- FASE 3: INFERNO (tudo + rapido) -------- */
static void build_level_3(void)
{
    int c = 380, i, cy;
    LB = &levels[2];
    memset(LB, 0, sizeof(*LB));
    LB->name = "INFERNO";
    LB->sky = 0xA2; LB->sky2 = 0xC2; LB->ground = 0xC0; LB->stripe = 0x80;
    LB->accent = COLOR_YELLOW; LB->spike = COLOR_YELLOW;

    portal(OBJ_PORTAL_SPEED, c - 200, GROUND_Y - 40, 2);        /* ja comeca rapido */
    spikes(c, 1, 0);             c += 200;
    spikes(c, 3, 0);             c += 230;
    block(c, 48, 24, 0); block(c + 48, 48, 48, 0); block(c + 96, 48, 72, 0);
    spikes(c + 144, 4, 0);
    coin(c + 190, GROUND_Y - 72 - 60, 0);
    c += 400;
    spikes(c, 2, 0);             c += 210;

    /* orbs em sequencia */
    spikes(c, 10, 0);
    orb(OBJ_ORB_YELLOW, c + 48, GROUND_Y - 62);
    orb(OBJ_ORB_YELLOW, c + 120, GROUND_Y - 62);
    c += 10 * 18 + 180;

    /* gravidade */
    portal(OBJ_PORTAL_GRAV_UP, c, 110, 0); c += 200;
    spikes(c, 2, 1);             c += 200;
    spikes(c, 1, 1);             c += 120;
    spikes(c, 2, 1);             c += 180;
    portal(OBJ_PORTAL_GRAV_DOWN, c, 110, 0); c += 220;

    /* ===== NAVE apertada ===== */
    portal(OBJ_PORTAL_SHIP, c, GROUND_Y - 40, 0); c += 170;
    for (i = 0; i < 14; i++) {
        static const int path[14] = {140, 120, 100, 85, 100, 120, 140, 160, 150, 130, 110, 95, 110, 130};
        cy = path[i];
        ship_column(c, cy, 74, 22);
        if (i == 7) coin(c + 50, cy - 36, 1);
        c += 100;
    }
    portal(OBJ_PORTAL_CUBE, c + 20, 130, 0); c += 220;

    /* reta final */
    spikes(c, 2, 0);             c += 200;
    pad(c, 0);
    spikes(c + 26, 4, 0);
    coin(c + 56, GROUND_Y - 116, 2);
    c += 280;
    spikes(c, 3, 0);             c += 230;
    spikes(c, 1, 0);             c += 130;
    spikes(c, 2, 0);             c += 280;
    finish_level(c);
}

static int lower_bound(const level_t *L, int v);

/* -------- FASE 4: INFINITA (gerada enquanto voce joga) --------
   A fase e montada em "blocos" (trechos) ja testados pelo bot. A dificuldade
   sobe com a distancia: mais rapido, naves mais apertadas, gravidade, orbs. */

enum {
    T_SPIKE1, T_SPIKE2, T_SPIKE3, T_HOP, T_STAIRS, T_PAD, T_ORB,
    T_GRAV, T_BLUEORB, T_SHIP, T_SHIP_GRAV, T_COUNT
};

static unsigned gen_rng = 1;
static int      gen_x;
static int      gen_speed;        /* 0 lenta, 1 normal, 2 rapida */
static int      gen_last;         /* ultimo trecho (evita repetir) */

static int grnd(int n)
{
    gen_rng = gen_rng * 1664525u + 1013904223u;
    return (int)((gen_rng >> 8) % (unsigned)n);
}

static float endless_diff(int x)
{
    float d = (float)x / 24000.0f;     /* dificuldade maxima em ~24000 px */
    return d > 1.0f ? 1.0f : d;
}

/* monta um trecho comecando em c; retorna onde ele termina */
static int endless_chunk(int c, int type, float d)
{
    int i, n, cy, gap;
    switch (type) {
    case T_SPIKE1: return spikes(c, 1, 0);
    case T_SPIKE2: return spikes(c, 2, 0);
    case T_SPIKE3: return spikes(c, 3, 0);
    case T_HOP:
        block(c, 72, 24, 0);
        return spikes(c + 72, 1, 0);
    case T_STAIRS:
        block(c, 48, 24, 0);
        block(c + 48, 48, 48, 0);
        if (d > 0.3f) { block(c + 96, 48, 72, 0); return c + 144; }
        return c + 96;
    case T_PAD:
        pad(c, 0);
        if (grnd(3) == 0) coin(c + 44, GROUND_Y - 118, 0);
        return spikes(c + 26, 3, 0);
    case T_ORB:
        if (gen_speed == 0) {                   /* na lenta o pulo e mais curto */
            orb(OBJ_ORB_YELLOW, c + 32, GROUND_Y - 62);
            return spikes(c, 4, 0);
        }
        orb(OBJ_ORB_YELLOW, c + 42, GROUND_Y - 62);
        return spikes(c, 6, 0);
    case T_GRAV:
        portal(OBJ_PORTAL_GRAV_UP, c, 110, 0);
        c += 170;
        n = 1 + grnd(2 + (int)(d * 2.0f));
        for (i = 0; i < n; i++) {
            spikes(c, 1 + grnd(2), 1);
            c += 170 + grnd(40);
        }
        portal(OBJ_PORTAL_GRAV_DOWN, c, 110, 0);
        return c + 40;
    case T_BLUEORB:
        spikes(c, 8, 0);
        orb(OBJ_ORB_BLUE, c + 34, GROUND_Y - 52);
        orb(OBJ_ORB_BLUE, c + 118, CEIL_Y + 12);
        return spikes(c + 190, 3, 1);
    case T_SHIP:
    case T_SHIP_GRAV:
        portal(OBJ_PORTAL_SHIP, c, GROUND_Y - 40, 0);
        c += 160;
        n = 5 + grnd(4 + (int)(d * 6.0f));
        gap = 92 - (int)(18.0f * d);
        cy = 130;
        for (i = 0; i < n; i++) {
            int lo = CEIL_Y + gap / 2 + 10, hi = GROUND_Y - gap / 2 - 10;
            cy += grnd(41) - 20;
            if (cy < lo) cy = lo;
            if (cy > hi) cy = hi;
            if (type == T_SHIP_GRAV && i == n / 2)
                portal(OBJ_PORTAL_GRAV_UP, c - 50, cy, 0);
            ship_column(c, cy, gap, 22);
            if (grnd(6) == 0) coin(c + 52, cy, 0);
            c += 105;
        }
        if (type == T_SHIP_GRAV) portal(OBJ_PORTAL_GRAV_DOWN, c - 50, cy, 0);
        portal(OBJ_PORTAL_CUBE, c + 20, cy, 0);
        return c + 60;
    }
    return c;
}

static int endless_pick(float d)
{
    /* pesos por trecho: [inicio, dificuldade maxima] */
    static const int w0[T_COUNT] = {30, 25,  0, 15, 10, 10,  0,  0,  0,  0, 0};
    static const int w1[T_COUNT] = { 6, 10, 12,  8,  8,  8, 10, 10,  8, 12, 8};
    int w[T_COUNT], total = 0, i, r;
    for (i = 0; i < T_COUNT; i++) {
        w[i] = w0[i] + (int)((float)(w1[i] - w0[i]) * d);
        if (d > 0.08f && w[i] < 3 && w1[i] > 0) w[i] = 3;        /* tudo aparece cedo */
        if (i == T_SHIP_GRAV && d < 0.45f) w[i] = 0;
        if (i == T_BLUEORB   && d < 0.30f) w[i] = 0;
        if (i == T_SPIKE3 && gen_speed == 0) w[i] = 0;          /* impossivel na lenta */
        if (i == gen_last && i >= T_GRAV) w[i] = 0;              /* sem 2 iguais longos */
        total += w[i];
    }
    r = grnd(total);
    for (i = 0; i < T_COUNT; i++) {
        if (r < w[i]) return i;
        r -= w[i];
    }
    return T_SPIKE1;
}

/* gera trechos ate a posicao 'upto' */
static void endless_fill(int upto)
{
    LB = &levels[ENDLESS];
    while (gen_x < upto && LB->n < MAX_OBJ - 60) {
        float d = endless_diff(gen_x);
        int start = LB->n, type, end;

        /* portal de velocidade de vez em quando */
        if (gen_x > 1500 && grnd(7) == 0) {
            int sp = grnd(3);
            if (sp == 0 && d > 0.6f) sp = 1;
            if (sp == 2 && d < 0.2f) sp = 1;
            if (sp != gen_speed) {
                portal(OBJ_PORTAL_SPEED, gen_x, GROUND_Y - 40, sp);
                gen_speed = sp;
                gen_x += 140;
            }
        }

        type = endless_pick(d);
        end = endless_chunk(gen_x, type, d);
        gen_last = type;

        /* mantem os objetos ordenados por x (a fisica depende disso) */
        qsort(&LB->o[start], (size_t)(LB->n - start), sizeof(obj_t), cmp_obj);

        gen_x = end + 140 + grnd(80) - (int)(40.0f * d);
        if (type >= T_GRAV) gen_x += 60;
    }
}

static void endless_start(unsigned seed)
{
    static const int sky[4]    = {0x03, 0x43, 0x0A, 0xA2};
    static const int sky2[4]   = {0x07, 0x63, 0x0E, 0xC2};
    static const int ground[4] = {0x18, 0x83, 0x14, 0xC0};
    static const int stripe[4] = {0x10, 0x62, 0x0C, 0x80};
    static const int accent[4] = {COLOR_CYAN, COLOR_MAGENTA, COLOR_GREEN, COLOR_YELLOW};
    LB = &levels[ENDLESS];
    LB->n = 0;
    LB->name = "INFINITO";
    LB->end_x = 1 << 30;
    LB->sky = sky[0]; LB->sky2 = sky2[0]; LB->ground = ground[0];
    LB->stripe = stripe[0]; LB->accent = accent[0]; LB->spike = COLOR_WHITE;

    gen_rng = seed ? seed : 1;
    gen_x = 420;
    gen_speed = 1;
    gen_last = -1;
    endless_fill(1600);
}

/* chamado 1x por quadro: gera mais fase na frente, apaga o que ficou para
   tras e muda as cores a cada 4000 px */
static void endless_update(game_t *g)
{
    static const int sky[4]    = {0x03, 0x43, 0x0A, 0xA2};
    static const int sky2[4]   = {0x07, 0x63, 0x0E, 0xC2};
    static const int ground[4] = {0x18, 0x83, 0x14, 0xC0};
    static const int stripe[4] = {0x10, 0x62, 0x0C, 0x80};
    static const int accent[4] = {COLOR_CYAN, COLOR_MAGENTA, COLOR_GREEN, COLOR_YELLOW};
    level_t *L = &levels[ENDLESS];
    int k, t;

    if (L->n > MAX_OBJ - 120) {
        k = lower_bound(L, (int)g->x - 320);
        if (k > 0) {
            memmove(&L->o[0], &L->o[k], (size_t)(L->n - k) * sizeof(obj_t));
            memmove(&g->used[0], &g->used[k], (size_t)(L->n - k));
            L->n -= k;
            memset(&g->used[L->n], 0, (size_t)(MAX_OBJ - L->n));
        }
    }
    endless_fill((int)g->x + 900);

    t = ((int)g->x / 4000) % 4;
    L->sky = sky[t]; L->sky2 = sky2[t]; L->ground = ground[t];
    L->stripe = stripe[t]; L->accent = accent[t];
    L->spike = (t == 3) ? COLOR_YELLOW : COLOR_WHITE;
}

static int endless_score(const game_t *g)
{
    return (int)(g->x / 24.0f) + 10 * g->coin_count;
}

static void build_levels(void)
{
    build_level_1();
    build_level_2();
    build_level_3();
    endless_start(1);
}

/* ============================ SIMULACAO ============================ */

static int overlap(float ax, float ay, float aw, float ah, float bx, float by, float bw, float bh)
{
    return ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by;
}

/* primeiro objeto com x >= v (objetos ordenados por x) */
static int lower_bound(const level_t *L, int v)
{
    int lo = 0, hi = L->n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (L->o[mid].x < v) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static int is_portal(int t)
{
    return t >= OBJ_PORTAL_SHIP && t <= OBJ_PORTAL_SPEED;
}

static void game_reset(game_t *g)
{
    memset(g, 0, sizeof(*g));
    g->y = (float)(GROUND_Y - PS);
    g->speed = SPEED_NORMAL;
    g->gdir = 1;
    g->mode = MODE_CUBE;
    g->on_ground = 1;
}

static int touching_orb(const game_t *g, const level_t *L)
{
    int i = lower_bound(L, (int)g->x - 40);
    for (; i < L->n && L->o[i].x < g->x + PS + 4; i++) {
        const obj_t *o = &L->o[i];
        if ((o->type == OBJ_ORB_YELLOW || o->type == OBJ_ORB_BLUE) && !g->used[i] &&
            overlap(g->x - 3, g->y - 3, PS + 6, PS + 6, (float)o->x, (float)o->y, (float)o->w, (float)o->h))
            return i;
    }
    return -1;
}

/* Um passo de fisica (1 quadro). */
static int sim_step(game_t *g, const level_t *L)
{
    float prev_y = g->y;
    int i, first;

    g->event = EV_NONE;
    g->frame++;

    /* ---- toque ---- */
    if (g->press > 0) {
        int consumed = 0;
        if (g->mode == MODE_SHIP) {
            if (!g->hold) g->vy = SHIP_FLAP * (float)g->gdir;   /* toque do terminal */
            consumed = 1;
        } else {
            int oi = touching_orb(g, L);
            if (oi >= 0) {
                if (L->o[oi].type == OBJ_ORB_YELLOW) {
                    g->vy = ORB_JUMP * (float)g->gdir;
                } else {
                    g->gdir = -g->gdir;
                    g->vy = 2.0f * (float)g->gdir;
                }
                g->used[oi] = 1;
                g->on_ground = 0;
                g->event = EV_ORB; g->event_obj = oi;
                consumed = 1;
            } else if (g->on_ground) {
                g->vy = CUBE_JUMP * (float)g->gdir;
                g->on_ground = 0;
                consumed = 1;
            }
        }
        if (consumed) g->press = 0; else g->press--;
    }

    /* segurando no chao: pula de novo assim que encosta (igual ao GD) */
    if (g->mode == MODE_CUBE && g->hold && g->on_ground) {
        g->vy = CUBE_JUMP * (float)g->gdir;
        g->on_ground = 0;
    }

    /* ---- movimento ---- */
    if (g->mode == MODE_SHIP) {
        if (g->hold) g->vy -= SHIP_LIFT * (float)g->gdir;     /* segurar = sobe */
        else         g->vy += SHIP_G * (float)g->gdir;
        if (g->vy >  SHIP_MAXV) g->vy =  SHIP_MAXV;
        if (g->vy < -SHIP_MAXV) g->vy = -SHIP_MAXV;
    } else {
        g->vy += CUBE_G * (float)g->gdir;
        if (g->vy >  CUBE_MAXV) g->vy =  CUBE_MAXV;
        if (g->vy < -CUBE_MAXV) g->vy = -CUBE_MAXV;
    }
    g->y += g->vy;
    g->x += g->speed;
    g->on_ground = 0;

    /* ---- chao e teto ---- */
    if (g->y + PS >= GROUND_Y) {
        g->y = (float)(GROUND_Y - PS);
        if (g->vy > 0) g->vy = 0;
        if (g->gdir > 0) g->on_ground = 1;
    }
    if (g->y <= CEIL_Y) {
        g->y = (float)CEIL_Y;
        if (g->vy < 0) g->vy = 0;
        if (g->gdir < 0) g->on_ground = 1;
    }

    first = lower_bound(L, (int)g->x - 120);

    /* ---- blocos solidos ---- */
    for (i = first; i < L->n && L->o[i].x < g->x + PS; i++) {
        const obj_t *o = &L->o[i];
        float bx = (float)o->x, by = (float)o->y, bw = (float)o->w, bh = (float)o->h;
        if (o->type != OBJ_BLOCK) continue;
        if (!overlap(g->x + 1, g->y + 1, PS - 2, PS - 2, bx, by, bw, bh)) continue;

        if (g->vy >= 0 && prev_y + PS <= by + 3) {               /* por cima */
            if (g->mode == MODE_CUBE && g->gdir < 0) return SIM_DEAD;
            g->y = by - PS; g->vy = 0;
            if (g->gdir > 0) g->on_ground = 1;
        } else if (g->vy <= 0 && prev_y >= by + bh - 3) {        /* por baixo */
            if (g->mode == MODE_CUBE && g->gdir > 0) return SIM_DEAD;
            g->y = by + bh; g->vy = 0;
            if (g->gdir < 0) g->on_ground = 1;
        } else {
            return SIM_DEAD;                                     /* bateu de lado */
        }
    }

    /* ---- espinhos, pads, portais, moedas ---- */
    for (i = first; i < L->n && L->o[i].x < g->x + PS; i++) {
        const obj_t *o = &L->o[i];
        float ox = (float)o->x, oy = (float)o->y;

        switch (o->type) {
        case OBJ_SPIKE_UP:
            if (overlap(g->x + 1, g->y + 1, PS - 2, PS - 2, ox + 5, oy + 7, (float)o->w - 10, (float)o->h - 7))
                return SIM_DEAD;
            break;
        case OBJ_SPIKE_DOWN:
            if (overlap(g->x + 1, g->y + 1, PS - 2, PS - 2, ox + 5, oy, (float)o->w - 10, (float)o->h - 7))
                return SIM_DEAD;
            break;
        case OBJ_PAD:
            if (!g->used[i] && overlap(g->x, g->y, PS, PS, ox, oy - 2, (float)o->w, (float)o->h + 4)) {
                g->used[i] = 1;
                g->vy = PAD_JUMP * (float)g->gdir;
                g->on_ground = 0;
                g->event = EV_PAD; g->event_obj = i;
            }
            break;
        case OBJ_COIN:
            if (!g->used[i] &&
                overlap(g->x - 2, g->y - 2, PS + 4, PS + 4, ox, oy, (float)o->w, (float)o->h)) {
                g->used[i] = 1;
                g->coins |= 1 << o->arg;
                g->coin_count++;
                g->event = EV_COIN; g->event_obj = i;
            }
            break;
        default:
            if (is_portal(o->type) && !g->used[i] && g->x + PS * 0.5f >= ox) {
                g->used[i] = 1;
                g->event = EV_PORTAL; g->event_obj = i;
                if (o->type == OBJ_PORTAL_SHIP)      { g->mode = MODE_SHIP; g->vy *= 0.5f; }
                if (o->type == OBJ_PORTAL_CUBE)      { g->mode = MODE_CUBE; g->vy *= 0.5f; }
                if (o->type == OBJ_PORTAL_GRAV_UP)   { g->gdir = -1; g->vy *= 0.5f; g->on_ground = 0; }
                if (o->type == OBJ_PORTAL_GRAV_DOWN) { g->gdir = 1;  g->vy *= 0.5f; g->on_ground = 0; }
                if (o->type == OBJ_PORTAL_SPEED)
                    g->speed = (o->arg == 0) ? SPEED_SLOW : (o->arg == 2) ? SPEED_FAST : SPEED_NORMAL;
            }
            break;
        }
    }

    /* ---- rotacao do cubo ---- */
    if (g->mode == MODE_CUBE) {
        if (!g->on_ground) {
            g->angle += CUBE_ROT * (float)g->gdir;
        } else {
            float target = 90.0f * floorf(g->angle / 90.0f + 0.5f);
            g->angle += (target - g->angle) * 0.5f;
        }
    } else {
        g->angle = 0.0f;
    }

    if (g->x >= (float)L->end_x) return SIM_WIN;
    return SIM_ALIVE;
}

static int progress_pct(const game_t *g, const level_t *L)
{
    int p = (int)(100.0f * g->x / (float)L->end_x);
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return p;
}

/* ============================ DESENHO: UTILITARIOS ============================ */

static float cam_x(void) { return G.x - PLAYER_SCREEN_X; }

static void rect(int color, int x, int y, int w, int h)
{
    gpu_color(&gpu, (uint8_t)color);
    gpu_rect(&gpu, x, y, w, h);
}

static void tri(int x0, int y0, int x1, int y1, int x2, int y2)
{
    gpu_tri(&gpu, x0, y0, x1, y1, x2, y2);
}

/* quadrado girado (2 triangulos) */
static void rot_square(float cx, float cy, float half, float deg, int color)
{
    float a = deg * 3.14159265f / 180.0f;
    float c = cosf(a) * half, s = sinf(a) * half;
    int x0 = (int)lroundf(cx - c + s), y0 = (int)lroundf(cy - s - c);
    int x1 = (int)lroundf(cx + c + s), y1 = (int)lroundf(cy + s - c);
    int x2 = (int)lroundf(cx + c - s), y2 = (int)lroundf(cy + s + c);
    int x3 = (int)lroundf(cx - c - s), y3 = (int)lroundf(cy - s + c);
    gpu_color(&gpu, (uint8_t)color);
    tri(x0, y0, x1, y1, x2, y2);
    tri(x0, y0, x2, y2, x3, y3);
}

/* display de 7 segmentos: W = comprimento do segmento, T = espessura */
static void draw_digit(int d, int x, int y, int W, int T, int color)
{
    static const unsigned char seg[10] = {0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F,0x6F};
    unsigned s = seg[d % 10];
    gpu_color(&gpu, (uint8_t)color);
    if (s & 0x01) gpu_rect(&gpu, x + T,     y,             W, T);  /* a */
    if (s & 0x02) gpu_rect(&gpu, x + T + W, y + T,         T, W);  /* b */
    if (s & 0x04) gpu_rect(&gpu, x + T + W, y + 2 * T + W, T, W);  /* c */
    if (s & 0x08) gpu_rect(&gpu, x + T,     y + 2 * (T + W), W, T);/* d */
    if (s & 0x10) gpu_rect(&gpu, x,         y + 2 * T + W, T, W);  /* e */
    if (s & 0x20) gpu_rect(&gpu, x,         y + T,         T, W);  /* f */
    if (s & 0x40) gpu_rect(&gpu, x + T,     y + T + W,     W, T);  /* g */
}

/* desenha um numero; retorna a largura usada */
static int draw_number(int n, int x, int y, int W, int T, int color)
{
    char buf[12];
    int len, i, dw = W + 2 * T + T;
    if (n < 0) n = 0;
    len = snprintf(buf, sizeof(buf), "%d", n);
    for (i = 0; i < len; i++)
        draw_digit(buf[i] - '0', x + i * dw, y, W, T, color);
    return len * dw;
}

static void draw_percent_sign(int x, int y, int sz, int color)
{
    gpu_color(&gpu, (uint8_t)color);
    gpu_rect(&gpu, x, y, sz / 3, sz / 3);
    gpu_rect(&gpu, x + sz - sz / 3, y + sz - sz / 3, sz / 3, sz / 3);
    tri(x + sz - 2, y, x + sz, y + 2, x + 2, y + sz);
    tri(x + sz - 2, y, x, y + sz - 2, x + 2, y + sz);
}

static void draw_coin_icon(int cx, int cy, int r, int filled)
{
    gpu_color(&gpu, (uint8_t)(filled ? COLOR_YELLOW : 0x49));
    tri(cx, cy - r, cx - r, cy, cx + r, cy);
    tri(cx - r, cy, cx + r, cy, cx, cy + r);
    if (filled) rect(COLOR_WHITE, cx - 1, cy - 1, 3, 3);
}

/* ============================ DESENHO: OBJETOS ============================ */

static void draw_portal(const obj_t *o, int sx)
{
    int color, inner;
    int pulse = (anim / 6) % 2;
    switch (o->type) {
    case OBJ_PORTAL_SHIP:      color = COLOR_MAGENTA; inner = 0x62; break;
    case OBJ_PORTAL_CUBE:      color = COLOR_GREEN;   inner = 0x08; break;
    case OBJ_PORTAL_GRAV_UP:   color = COLOR_YELLOW;  inner = 0x90; break;
    case OBJ_PORTAL_GRAV_DOWN: color = COLOR_CYAN;    inner = 0x0A; break;
    default:                   color = (o->arg == 2) ? 0xF4 : (o->arg == 0) ? 0x9F : COLOR_GREEN;
                               inner = 0x01; break;
    }
    if (o->type == OBJ_PORTAL_SPEED) {
        /* setas de velocidade: >> */
        int n = o->arg + 1, k, cy = o->y + o->h / 2;
        gpu_color(&gpu, (uint8_t)color);
        for (k = 0; k < n; k++) {
            int ax = sx + k * 9 - 4;
            tri(ax, cy - 12, ax + 10, cy, ax, cy + 12);
        }
        return;
    }
    rect(color, sx, o->y, o->w, o->h);
    rect(inner, sx + 3, o->y + 4, o->w - 6, o->h - 8);
    rect(pulse ? COLOR_WHITE : color, sx + 5, o->y + 10, o->w - 10, o->h - 20);
    /* tampas arredondadas */
    gpu_color(&gpu, (uint8_t)color);
    tri(sx, o->y, sx + o->w / 2, o->y - 6, sx + o->w, o->y);
    tri(sx, o->y + o->h, sx + o->w / 2, o->y + o->h + 6, sx + o->w, o->y + o->h);
    /* simbolo de gravidade: seta */
    if (o->type == OBJ_PORTAL_GRAV_UP || o->type == OBJ_PORTAL_GRAV_DOWN) {
        int cx = sx + o->w / 2, cy = o->y + o->h / 2;
        gpu_color(&gpu, COLOR_BLACK);
        if (o->type == OBJ_PORTAL_GRAV_UP) tri(cx, cy - 6, cx - 4, cy + 4, cx + 4, cy + 4);
        else                                tri(cx, cy + 6, cx - 4, cy - 4, cx + 4, cy - 4);
    }
}

static void draw_object(const level_t *L, int idx, int sx)
{
    const obj_t *o = &L->o[idx];
    int y = o->y;

    switch (o->type) {
    case OBJ_SPIKE_UP:
        gpu_color(&gpu, COLOR_BLACK);
        tri(sx + o->w / 2, y, sx, y + o->h, sx + o->w - 1, y + o->h);
        gpu_color(&gpu, (uint8_t)L->spike);
        tri(sx + o->w / 2, y + 4, sx + 3, y + o->h - 1, sx + o->w - 4, y + o->h - 1);
        break;
    case OBJ_SPIKE_DOWN:
        gpu_color(&gpu, COLOR_BLACK);
        tri(sx + o->w / 2, y + o->h, sx, y, sx + o->w - 1, y);
        gpu_color(&gpu, (uint8_t)L->spike);
        tri(sx + o->w / 2, y + o->h - 4, sx + 3, y + 1, sx + o->w - 4, y + 1);
        break;
    case OBJ_BLOCK:
        rect(COLOR_BLACK, sx, y, o->w, o->h);
        rect(L->accent, sx + 1, y + 1, o->w - 2, o->h - 2);
        rect(0x01, sx + 3, y + 3, o->w - 6, o->h - 6);
        if (o->h >= 20 && o->w >= 20)
            rect(L->stripe, sx + o->w / 2 - 3, y + o->h / 2 - 3, 6, 6);
        break;
    case OBJ_PAD:
        if (!G.used[idx]) {
            gpu_color(&gpu, COLOR_YELLOW);
            if (o->arg == 0) tri(sx, y + o->h, sx + o->w / 2, y - 2, sx + o->w, y + o->h);
            else             tri(sx, y, sx + o->w / 2, y + o->h + 2, sx + o->w, y);
        } else {
            rect(0x90, sx, y, o->w, o->h);
        }
        break;
    case OBJ_ORB_YELLOW:
    case OBJ_ORB_BLUE: {
        int cx = sx + o->w / 2, cy = y + o->h / 2;
        int r = 8 + ((anim / 5) % 2);
        int col = (o->type == OBJ_ORB_YELLOW) ? COLOR_YELLOW : 0x1F;
        if (G.used[idx]) { r = 5; col = 0x49; }
        gpu_color(&gpu, (uint8_t)col);
        tri(cx, cy - r, cx - r, cy, cx + r, cy);
        tri(cx - r, cy, cx + r, cy, cx, cy + r);
        rect(col, cx - r + 2, cy - r + 2, 2 * r - 3, 2 * r - 3);
        rect(COLOR_WHITE, cx - 2, cy - 2, 4, 4);
        break;
    }
    case OBJ_COIN:
        if (!G.used[idx]) {
            int cx = sx + o->w / 2, cy = y + o->h / 2;
            int ph = anim % 32, wdt = ph < 16 ? ph : 32 - ph;   /* "gira" */
            int hw = 2 + wdt * 5 / 16;
            rect(0xD8, cx - hw, cy - 7, 2 * hw, 14);
            rect(COLOR_YELLOW, cx - hw + 1, cy - 6, 2 * hw - 2, 12);
            rect(COLOR_WHITE, cx - 1, cy - 3, 2, 6);
        }
        break;
    default:
        if (is_portal(o->type)) draw_portal(o, sx);
        break;
    }
}

static void draw_player(void)
{
    float cx = (float)PLAYER_SCREEN_X + PS / 2.0f;
    float cy = G.y + PS / 2.0f;
    int body = (cur == 2) ? COLOR_CYAN : COLOR_YELLOW;
    int detail = (cur == 2) ? COLOR_YELLOW : COLOR_CYAN;

    if (G.mode == MODE_CUBE) {
        rot_square(cx, cy, 8.5f, G.angle, COLOR_BLACK);
        rot_square(cx, cy, 7.0f, G.angle, body);
        rot_square(cx, cy, 3.5f, G.angle, detail);
    } else {
        /* nave: casco + cabine com o cubo; inclina conforme a velocidade */
        float tilt = atan2f(G.vy, G.speed * 2.0f);
        if (tilt >  0.5f) tilt =  0.5f;
        if (tilt < -0.5f) tilt = -0.5f;
        float c = cosf(tilt), s = sinf(tilt);
        float flip = (float)G.gdir;
        float hull[4][2] = { {-12, -1}, {14, 2}, {9, 8}, {-11, 8} };
        int px[4], py[4], k;
        for (k = 0; k < 4; k++) {
            float lx = hull[k][0], ly = hull[k][1] * flip;
            px[k] = (int)lroundf(cx + lx * c - ly * s);
            py[k] = (int)lroundf(cy + lx * s + ly * c);
        }
        gpu_color(&gpu, (uint8_t)detail);
        tri(px[0], py[0], px[1], py[1], px[2], py[2]);
        tri(px[0], py[0], px[2], py[2], px[3], py[3]);
        /* cubo na cabine */
        rot_square(cx - 2.0f * c + 5.0f * s * flip, cy - 2.0f * s - 5.0f * c * flip,
                   4.5f, tilt * 57.3f, body);
    }
}

static int number_width(int n, int W, int T)
{
    char buf[12];
    int len = snprintf(buf, sizeof(buf), "%d", n < 0 ? 0 : n);
    return len * (W + 3 * T);
}

static void draw_trophy(int x, int y, int color)
{
    rect(color, x, y, 9, 5);
    gpu_color(&gpu, (uint8_t)color);
    tri(x, y + 5, x + 9, y + 5, x + 4, y + 9);
    rect(color, x + 2, y + 10, 5, 2);
}

static void draw_hud(const level_t *L)
{
    int pct = progress_pct(&G, L);
    int bar = 200 * pct / 100;
    int w, k;

    rect(0x01, 0, 0, SCREEN_W, HUD_H);
    if (cur == ENDLESS) {
        int sc = endless_score(&G);
        draw_coin_icon(12, 11, 5, 1);
        draw_number(G.coin_count, 22, 4, 4, 2, COLOR_WHITE);
        draw_trophy(120, 5, 0x92);
        draw_number(best_pct[ENDLESS], 134, 4, 4, 2, 0x92);
        draw_number(sc, 312 - number_width(sc, 4, 2), 4, 4, 2,
                    (sc > best_pct[ENDLESS] && best_pct[ENDLESS] > 0) ? COLOR_YELLOW : COLOR_WHITE);
        return;
    }
    rect(0x24, 60, 8, 200, 6);
    if (bar > 0) rect(L->accent, 60, 8, bar, 6);
    w = draw_number(pct, 268, 4, 4, 2, COLOR_WHITE);
    draw_percent_sign(268 + w, 6, 9, COLOR_WHITE);

    /* moedas pegas nesta tentativa */
    for (k = 0; k < 3; k++)
        draw_coin_icon(14 + k * 14, 11, 5, (G.coins >> k) & 1);
}

static void draw_scene(void)
{
    const level_t *L = &levels[cur];
    float cam = cam_x();
    int icam = (int)floorf(cam);
    int i, k, off;
    int sky = (G.mode == MODE_SHIP) ? L->sky2 : L->sky;

    /* ceu */
    rect(sky, 0, HUD_H, SCREEN_W, GROUND_Y - HUD_H);

    /* fundo com parallax (1/4 da velocidade) */
    gpu_color(&gpu, (uint8_t)((G.mode == MODE_SHIP) ? L->sky : L->sky2));
    off = ((icam / 4) % 96 + 96) % 96;
    for (k = 0; k < 5; k++) {
        int x = k * 96 - off;
        gpu_rect(&gpu, x + 12, 60 + (k % 3) * 30, 40, 40);
    }

    /* teto */
    rect(0x01, 0, HUD_H, SCREEN_W, CEIL_Y - HUD_H);
    rect(flash_timer > 0 ? COLOR_WHITE : L->accent, 0, CEIL_Y - 2, SCREEN_W, 2);

    /* chao */
    rect(flash_timer > 0 ? COLOR_WHITE : L->accent, 0, GROUND_Y, SCREEN_W, 2);
    rect(L->ground, 0, GROUND_Y + 2, SCREEN_W, SCREEN_H - GROUND_Y - 2);
    gpu_color(&gpu, (uint8_t)L->stripe);
    off = ((icam % 40) + 40) % 40;
    for (k = 0; k < 9; k++)
        gpu_rect(&gpu, k * 40 - off, GROUND_Y + 2, 20, 3);
    for (k = 0; k < 9; k++)
        gpu_rect(&gpu, k * 40 - off + 20, GROUND_Y + 12, 20, 3);

    /* tentativa N (fica no comeco da fase e vai sumindo para a esquerda) */
    if (cam < 300.0f)
        draw_number(attempts[cur], 130 - icam, 60, 10, 3, COLOR_WHITE);

    /* linha de chegada */
    {
        int ex = L->end_x - icam;
        if (ex < SCREEN_W) {
            for (k = 0; k < 6; k++)
                rect((k % 2) ? COLOR_WHITE : 0x01, ex + k * 6, CEIL_Y, 6, GROUND_Y - CEIL_Y);
        }
    }

    /* objetos visiveis */
    i = lower_bound(L, icam - 140);
    for (; i < L->n && L->o[i].x < icam + SCREEN_W + 8; i++) {
        int sx = L->o[i].x - icam;
        if (sx + L->o[i].w < 0) continue;
        draw_object(L, i, sx);
    }

    /* rastro da nave */
    if (G.mode == MODE_SHIP && state == ST_PLAYING) {
        for (k = 0; k < trail_len; k++) {
            int tx = (int)(trail_x[k] - cam), ty = (int)trail_y[k];
            rect(k < 3 ? COLOR_WHITE : L->accent, tx, ty, 3 + (TRAIL_N - k) / 3, 3);
        }
    }

    /* jogador */
    if (!((state == ST_EXPLODE || state == ST_DEAD) && !last_win))
        draw_player();

    /* particulas */
    for (k = 0; k < MAX_PART; k++) {
        if (parts[k].life <= 0) continue;
        rect(parts[k].color, (int)(parts[k].x - cam), (int)parts[k].y, parts[k].size, parts[k].size);
    }

    draw_hud(L);
}

static void draw_result_overlay(int win)
{
    const level_t *L = &levels[cur];
    int pct = progress_pct(&G, L), w, k;

    rect(0x01, 50, 50, 220, 110);
    rect(win ? COLOR_GREEN : COLOR_RED, 50, 50, 220, 4);
    rect(win ? COLOR_GREEN : COLOR_RED, 50, 156, 220, 4);

    if (cur == ENDLESS) {
        int sc = endless_score(&G);
        w = number_width(sc, 10, 3);
        draw_number(sc, 160 - w / 2, 62, 10, 3, new_record ? COLOR_YELLOW : COLOR_WHITE);
        if (new_record && (anim / 10) % 2 == 0) {          /* estrela de recorde */
            gpu_color(&gpu, COLOR_YELLOW);
            tri(76, 78, 88, 78, 82, 66);
            tri(76, 74, 88, 74, 82, 86);
            tri(232, 78, 244, 78, 238, 66);
            tri(232, 74, 244, 74, 238, 86);
        }
        draw_trophy(110, 124, 0x92);
        draw_number(best_pct[ENDLESS], 124, 124, 4, 2, 0x92);
        draw_coin_icon(186, 130, 7, 1);
        draw_number(G.coin_count, 198, 124, 4, 2, COLOR_WHITE);
        return;
    }

    if (win) {
        /* "visto" grande */
        gpu_color(&gpu, COLOR_GREEN);
        tri(110, 88, 122, 100, 118, 106);
        tri(118, 106, 122, 100, 150, 66);
        tri(118, 106, 150, 66, 154, 72);
        w = draw_number(100, 170, 66, 8, 3, COLOR_WHITE);
        draw_percent_sign(170 + w, 72, 14, COLOR_WHITE);
    } else {
        w = draw_number(pct, 110, 64, 10, 3, COLOR_WHITE);
        draw_percent_sign(110 + w + 2, 70, 16, COLOR_WHITE);
    }

    for (k = 0; k < 3; k++)
        draw_coin_icon(130 + k * 30, 128, 9, (G.coins >> k) & 1);
}

static void draw_pause_overlay(void)
{
    rect(0x01, 130, 90, 60, 60);
    rect(COLOR_WHITE, 145, 102, 10, 36);
    rect(COLOR_WHITE, 165, 102, 10, 36);
}

static void draw_title_screen(void)
{
    int k;
    rect(0x02, 0, 0, SCREEN_W, SCREEN_H);
    gpu_color(&gpu, COLOR_CYAN);
    for (k = 0; k < 8; k++)
        gpu_rect(&gpu, (k * 53 + 17) % 300 + 5, (k * 37 + 11) % 100 + 8, 2 + k % 2, 2 + k % 2);
    gpu_rect(&gpu, 38, 110, 34, 2); gpu_rect(&gpu, 250, 55, 42, 2);

    /* logo GD */
    gpu_color(&gpu, COLOR_YELLOW);
    gpu_rect(&gpu, 64, 35, 48, 8);  gpu_rect(&gpu, 64, 35, 8, 48);
    gpu_rect(&gpu, 64, 75, 48, 8);  gpu_rect(&gpu, 104, 55, 8, 28);
    gpu_rect(&gpu, 88, 55, 24, 8);
    gpu_rect(&gpu, 132, 35, 8, 48); gpu_rect(&gpu, 132, 35, 36, 8);
    gpu_rect(&gpu, 132, 75, 36, 8); gpu_rect(&gpu, 160, 43, 8, 32);
    /* cantos chanfrados do D */
    gpu_color(&gpu, 0x02);
    tri(156, 35, 168, 35, 168, 47);
    tri(156, 83, 168, 83, 168, 71);
    gpu_color(&gpu, COLOR_YELLOW);
    tri(156, 43, 160, 43, 160, 47);
    tri(156, 75, 160, 75, 160, 71);

    /* nave e cubo de enfeite */
    rot_square(210, 60, 12, 20, COLOR_BLACK);
    rot_square(210, 60, 10, 20, COLOR_YELLOW);
    rot_square(210, 60, 5, 20, COLOR_CYAN);
    gpu_color(&gpu, COLOR_MAGENTA);
    tri(230, 80, 275, 84, 238, 92);
    rect(COLOR_MAGENTA, 220, 84, 50, 4);

    gpu_color(&gpu, COLOR_CYAN);
    gpu_rect(&gpu, 54, 94, 190, 3);
    gpu_rect(&gpu, 76, 105, 146, 2);

    /* botao PLAY */
    rect(COLOR_GREEN, 94, 121, 132, 34);
    rect(COLOR_WHITE, 98, 125, 124, 26);
    gpu_color(&gpu, COLOR_GREEN);
    tri(150, 128, 150, 148, 168, 138);

    /* chao com espinhos */
    rect(COLOR_CYAN, 0, 180, SCREEN_W, 2);
    rect(0x18, 0, 182, SCREEN_W, 58);
    gpu_color(&gpu, COLOR_WHITE);
    tri(20, 180, 29, 162, 38, 180);
    tri(280, 180, 289, 162, 298, 180);
    tri(298, 180, 307, 162, 316, 180);
}

static void draw_level_select(void)
{
    static const int xs[NUM_LEVELS] = {6, 85, 164, 243};
    int i, k;

    rect(0x02, 0, 0, SCREEN_W, SCREEN_H);
    rect(COLOR_WHITE, 36, 14, 248, 4);
    rect(COLOR_CYAN, 58, 23, 204, 3);

    for (i = 0; i < NUM_LEVELS; i++) {
        const level_t *L = &levels[i];
        int x = xs[i], cx = x + 36, w;
        rect(i == cur ? COLOR_WHITE : 0x24, x, 40, 72, 150);
        rect(L->sky, x + 4, 44, 64, 142);
        rect(L->ground, x + 4, 132, 64, 54);
        rect(L->accent, x + 4, 130, 64, 2);

        if (i == 0) {
            rot_square((float)cx, 110, 11, 0, COLOR_YELLOW);
            rot_square((float)cx, 110, 5, 0, COLOR_CYAN);
        } else if (i == 1) {
            gpu_color(&gpu, COLOR_MAGENTA);
            tri(cx - 18, 108, cx + 20, 114, cx - 12, 122);
            rot_square((float)cx - 4, 104, 6, 0, COLOR_YELLOW);
        } else if (i == 2) {
            gpu_color(&gpu, COLOR_YELLOW);
            tri(cx - 26, 130, cx - 17, 112, cx - 8, 130);
            tri(cx + 8, 130, cx + 17, 112, cx + 26, 130);
            rot_square((float)cx, 98, 7, 45, COLOR_CYAN);
        } else {
            /* simbolo de infinito */
            rot_square((float)cx - 9, 104, 11, 45, COLOR_WHITE);
            rot_square((float)cx + 9, 104, 11, 45, COLOR_WHITE);
            rot_square((float)cx - 9, 104, 5, 45, L->sky);
            rot_square((float)cx + 9, 104, 5, 45, L->sky);
        }

        if (i != ENDLESS) {
            draw_digit(i + 1, cx - 8, 52, 10, 3, COLOR_WHITE);
            w = draw_number(best_pct[i], x + 10, 142, 4, 2, COLOR_WHITE);
            draw_percent_sign(x + 10 + w, 144, 9, COLOR_WHITE);
            for (k = 0; k < 3; k++)
                draw_coin_icon(x + 16 + k * 20, 172, 6, (best_coins[i] >> k) & 1);
        } else {
            /* recorde de pontos */
            draw_trophy(cx - 5, 54, COLOR_YELLOW);
            w = number_width(best_pct[i], 4, 2);
            draw_number(best_pct[i], cx - w / 2, 150, 4, 2, COLOR_WHITE);
        }

        if (i == cur) {
            rect(COLOR_WHITE, x + 12, 32, 48, 3);
            rect(COLOR_WHITE, x + 12, 195, 48, 3);
        }
    }
    rect(COLOR_CYAN, 30, 222, 260, 3);
}

/* ============================ FLUXO ============================ */

static void go_to(screen_t s)
{
    state = s;
    frames_to_redraw = 2;
}

static void start_attempt(void)
{
    if (cur == ENDLESS)                       /* fase infinita nova a cada tentativa */
        endless_start((unsigned)time(NULL) * 2654435761u + (unsigned)attempts[cur]);
    game_reset(&G);
    new_record = 0;
    memset(parts, 0, sizeof(parts));
    trail_len = 0;
    paused = 0;
    flash_timer = 0;
    attempts[cur]++;
    go_to(ST_PLAYING);
    printf("%s - tentativa %d\n", levels[cur].name, attempts[cur]);
}

static void end_attempt(int win)
{
    int pct;
    if (cur == ENDLESS) {
        int sc = endless_score(&G);
        new_record = (sc > best_pct[ENDLESS]);
        if (new_record) best_pct[ENDLESS] = sc;
        save_progress();
        printf("INFINITO: %d pontos (%d moedas)%s   R/ESPACO de novo, M menu\n",
               sc, G.coin_count, new_record ? "  ** NOVO RECORDE! **" : "");
        return;
    }
    pct = win ? 100 : progress_pct(&G, &levels[cur]);
    if (pct > best_pct[cur]) best_pct[cur] = pct;
    best_coins[cur] |= G.coins;
    save_progress();
    if (win) {
        printf("FASE COMPLETA! moedas: %d/3   (R/ESPACO joga de novo, M menu)\n",
               (G.coins & 1) + ((G.coins >> 1) & 1) + ((G.coins >> 2) & 1));
    } else {
        printf("CRASH em %d%%  (recorde %d%%)   R/ESPACO tenta de novo, M menu\n",
               pct, best_pct[cur]);
    }
}

static void handle_key(int k)
{
    int confirm = (k == ' ' || k == 'w' || k == 'W' || k == '\n' || k == '\r' || k == 'U');

    if (k == 'x' || k == 'X' || k == 27) { running = 0; return; }

    switch (state) {
    case ST_TITLE:
        if (confirm) go_to(ST_LEVEL_SELECT);
        break;
    case ST_LEVEL_SELECT:
        if (k == 'a' || k == 'A' || k == 'L')      { cur = (cur + NUM_LEVELS - 1) % NUM_LEVELS; go_to(ST_LEVEL_SELECT); }
        else if (k == 'd' || k == 'D' || k == 'R' + 128) { cur = (cur + 1) % NUM_LEVELS; go_to(ST_LEVEL_SELECT); }
        else if (confirm) start_attempt();
        break;
    case ST_PLAYING:
        if (k == 'p' || k == 'P') { paused = !paused; break; }
        if (paused) { if (confirm) paused = 0; break; }
        if (confirm) G.press = (G.mode == MODE_SHIP) ? 1 : JUMP_BUFFER;
        else if (k == 'r' || k == 'R') start_attempt();
        else if (k == 'm' || k == 'M') go_to(ST_LEVEL_SELECT);
        break;
    case ST_EXPLODE:
        break;
    case ST_DEAD:
    case ST_WIN:
        if (k == 'r' || k == 'R' || confirm) start_attempt();
        else if (k == 'm' || k == 'M') go_to(ST_LEVEL_SELECT);
        break;
    }
}

static void poll_keys(void)
{
    unsigned char buf[64];
    int n, i;

    n = (int)read(STDIN_FILENO, buf, sizeof(buf));
    if (n <= 0) return;

    for (i = 0; i < n && running; i++) {
        if (buf[i] == 27) {
            if (i + 2 < n && (buf[i + 1] == '[' || buf[i + 1] == 'O')) {
                unsigned char c = buf[i + 2];
                i += 2;
                if (c == 'A')      handle_key('U');
                else if (c == 'D') handle_key('L');
                else if (c == 'C') handle_key('R' + 128);
                continue;
            }
            handle_key(27);
        } else {
            handle_key(buf[i]);
        }
    }
}

static void game_steps(int steps)
{
    const level_t *L = &levels[cur];
    int s, k;

    for (s = 0; s < steps && state == ST_PLAYING && !paused; s++) {
        int r;
        if (cur == ENDLESS) endless_update(&G);
        G.hold = (usb_jump != 0);                /* botao segurado (USB) */
        r = sim_step(&G, L);
        float cx = G.x + PS / 2.0f, cy = G.y + PS / 2.0f;

        /* efeitos */
        switch (G.event) {
        case EV_ORB:    spawn(cx, cy, 10, COLOR_YELLOW, 2.5f, 18); break;
        case EV_PAD:    spawn(cx, cy + PS / 2.0f * (float)G.gdir, 8, COLOR_YELLOW, 2.0f, 16); break;
        case EV_COIN:   spawn(cx, cy, 14, COLOR_YELLOW, 3.0f, 24);
                        printf("Moeda %d!\n", L->o[G.event_obj].arg + 1); break;
        case EV_PORTAL: flash_timer = 6; spawn(cx, cy, 10, COLOR_WHITE, 2.5f, 16); break;
        default: break;
        }

        /* rastro da nave */
        for (k = TRAIL_N - 1; k > 0; k--) { trail_x[k] = trail_x[k - 1]; trail_y[k] = trail_y[k - 1]; }
        trail_x[0] = G.x - 4.0f; trail_y[0] = G.y + PS / 2.0f + 2.0f * (float)G.gdir;
        if (trail_len < TRAIL_N) trail_len++;

        if (r == SIM_DEAD) {
            spawn(cx, cy, 24, (cur == 2) ? COLOR_CYAN : COLOR_YELLOW, 4.0f, 40);
            spawn(cx, cy, 10, COLOR_WHITE, 3.0f, 30);
            explode_timer = 40;
            last_win = 0;
            state = ST_EXPLODE;
            end_attempt(0);
        } else if (r == SIM_WIN) {
            for (k = 0; k < 4; k++)
                spawn(G.x + 40.0f + (float)k * 50.0f, 60.0f + (float)(k % 2) * 40.0f, 12,
                      (k % 2) ? COLOR_YELLOW : COLOR_CYAN, 3.0f, 50);
            explode_timer = 30;
            last_win = 1;
            state = ST_EXPLODE;   /* mostra os fogos e depois a tela de vitoria */
            end_attempt(1);
        }
    }
}

/* um quadro de animacao/efeitos (independente da fisica) */
static void animate(int frames)
{
    int s;
    for (s = 0; s < frames; s++) {
        anim++;
        if (flash_timer > 0) flash_timer--;
        if (state == ST_PLAYING && paused) continue;
        update_particles();
        if (state == ST_EXPLODE && --explode_timer <= 0) {
            go_to(last_win ? ST_WIN : ST_DEAD);
        }
    }
}

static void render(void)
{
    int animated = (state == ST_PLAYING || state == ST_EXPLODE || state == ST_DEAD || state == ST_WIN);

    if (!animated && frames_to_redraw <= 0)
        return;

    switch (state) {
    case ST_TITLE:        draw_title_screen(); break;
    case ST_LEVEL_SELECT: draw_level_select(); break;
    default:
        draw_scene();
        if (state == ST_DEAD) draw_result_overlay(0);
        if (state == ST_WIN)  draw_result_overlay(1);
        if (state == ST_PLAYING && paused) draw_pause_overlay();
        break;
    }
    gpu_swap(&gpu);
    if (frames_to_redraw > 0) frames_to_redraw--;
}

/* ============================ MAIN ============================ */

#ifndef GD_NO_MAIN
int main(void)
{
    double last_frame, acc = 0.0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    build_levels();
    load_progress();

    printf("========================================\n");
    printf("  GEOMETRY DASH  -  HPS + GPU FPGA\n");
    printf("========================================\n");
    printf("  ESPACO / W / seta cima / clique = pular / nave\n");
    printf("  (teclado/mouse USB na placa: SEGURE para pular\n");
    printf("   sem parar e para subir com a nave)\n");
    printf("  A / D, setas ou rodinha do mouse = escolher fase\n");
    printf("  Fase 4 = INFINITA (pontos = distancia + 10 por moeda)\n");
    printf("  P = pausa  R = reiniciar  M = menu\n");
    printf("  X / ESC / Ctrl+C       = sair\n");
    printf("  Portais: rosa=NAVE verde=CUBO amarelo=GRAVIDADE invertida\n");
    printf("           azul=gravidade normal  setas=VELOCIDADE\n");
    printf("  Orb amarelo: toque no ar = pulo extra | orb azul: inverte\n");
    printf("========================================\n");

    if (gpu_open(&gpu) < 0) {
        fprintf(stderr, "Erro: nao consegui mapear a ponte HPS-FPGA. Rode com: sudo ./geometry_dash\n");
        return 1;
    }
    gpu_is_open = 1;
    atexit(shutdown_all);
    install_signals();

    if (!gpu.hw_v3) {
        printf("\nAVISO: a FPGA esta com o bitstream ANTIGO (sem duplo buffer).\n");
        printf("       A tela vai piscar. Recompile no Quartus e grave o .sof novo\n");
        printf("       (veja LEIA-ME_V3.txt).\n\n");
    }

    gpu_display(&gpu, 0);
    gpu_reset_state(&gpu);
    go_to(ST_TITLE);
    render();
    render();
    gpu_display(&gpu, 1);

    setup_term();
    evdev_scan();
    ev_next_scan = gpu_now() + 1.0;
    if (ev_count == 0)
        printf("Nenhum teclado/mouse USB na placa (pode ligar agora, e detectado sozinho).\n");
    printf("Pronto. ESPACO ou clique para escolher uma fase.\n");

    last_frame = gpu_now();
    while (running) {
        double now, dt;
        int steps;

        poll_keys();          /* terminal (SSH / serial) */
        evdev_poll();         /* teclado e mouse USB ligados na placa */
        if (!running) break;

        now = gpu_now();
        dt = now - last_frame;
        last_frame = now;
        if (dt > 0.25) dt = 0.25;

        acc += dt;
        steps = (int)(acc / FRAME_DT + 0.5);
        if (steps > MAX_STEPS) steps = MAX_STEPS;
        acc -= steps * FRAME_DT;
        if (acc >  FRAME_DT) acc =  FRAME_DT;
        if (acc < -FRAME_DT) acc = -FRAME_DT;

        if (state == ST_PLAYING) game_steps(steps);
        animate(steps);

        render();   /* com o bitstream novo, espera o VSYNC */

        if (!gpu.hw_v3 || (state == ST_TITLE || state == ST_LEVEL_SELECT)) {
            double spent = gpu_now() - now;
            long rest_us = (long)((FRAME_DT - spent) * 1e6);
            if (rest_us > 0) gpu_sleep_us(rest_us);
        }
    }

    printf("\nSaindo...\n");
    save_progress();
    shutdown_all();
    return 0;
}
#endif
