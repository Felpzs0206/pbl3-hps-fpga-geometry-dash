# Console Digital Dedicado DE1-SoC — Coprocessador Gráfico + Geometry Dash

> **Universidade Estadual de Feira de Santana (UEFS)** — Departamento de Tecnologia
> **Disciplina:** MI – Sistemas Digitais | **Problema 3 (2026.2)**  
> **Equipe:** Felipe Silva, João Victor Dias, Nicolas Cerqueira

Projeto completo de integração **hardware/software** na plataforma **Terasic DE1-SoC**, unindo um **coprocessador gráfico programável em FPGA (Verilog)**, um **driver de baixo nível em Assembly ARMv7** via MMIO e a aplicação do jogo **Geometry Dash em linguagem C** executada no **HPS (ARM Cortex-A9 sob Linux embarcado)**, com saída em monitor **VGA** e controle por **teclado e mouse USB** (além de terminal SSH/serial).

---

## Sumário

1. [Definição do Problema e Visão Geral](#1-definição-do-problema-e-visão-geral)
2. [Levantamento de Requisitos](#2-levantamento-de-requisitos)
3. [Arquitetura do Sistema e Decisões de Projeto](#3-arquitetura-do-sistema-e-decisões-de-projeto)
4. [Documentação da API do Driver e ISA](#4-documentação-da-api-do-driver-e-isa)
5. [Especificação do Hardware e Ambiente](#5-especificação-do-hardware-e-ambiente)
6. [Estrutura do Repositório, Compilação e Execução](#6-estrutura-do-repositório-compilação-e-execução)
7. [Testes, Automação e Resultados](#7-testes-automação-e-resultados)
8. [Análise de Desempenho, Gargalos e Melhorias](#8-análise-de-desempenho-gargalos-limitações-e-melhorias)
9. [Funcionalidades Não Atendidas e Desvios](#9-funcionalidades-não-atendidas-e-desvios)

---

## 1. Definição do Problema e Visão Geral

Nas etapas anteriores do projeto, foi desenvolvido o coprocessador gráfico em FPGA com ISA própria de 32 bits e unidades de *background*, *sprites* e polígonos, além do acesso MMIO pelo HPS. No Problema 3, o objetivo é fechar o produto final do console dedicado:

- **Aplicação do jogo em C (`2_geometry_dash/geometry_dash.c`):** implementa a lógica completa, máquina de estados, pontuação/progresso, persistência de recordes e leitura de periféricos de entrada, sem desenhar pixels diretamente pela CPU e sem bibliotecas gráficas de terceiros.
- **Driver de sistema (`2_geometry_dash/gpu_asm.S` + `2_geometry_dash/gpu_driver.c/.h`):** expõe uma API estável em C apoiada integralmente por rotinas em **Assembly ARMv7** para mapeamento MMIO (`/dev/mem`), escrita de instruções, leitura de status e sincronização de quadro.
- **Coprocessador gráfico em FPGA (`ghrd_top.v` + `rtl/`):** recebe instruções de 32 bits pela ponte *Lightweight HPS-to-FPGA*, enfileira na FIFO de comandos, rasteriza em duplo buffer sincronizado com o VSYNC e gera o sinal VGA contínuo.

---

## 2. Levantamento de Requisitos

### 2.1 Requisitos Funcionais (RF)

| ID | Requisito | Origem (`PBL03texto.pdf`) | Status |
| :--- | :--- | :--- | :--- |
| **RF01** | Executar aplicação do jogo em C no HPS (ARM) sob Linux embarcado | Seção 3 / 4.1 | Atendido |
| **RF02** | Modelar a lógica do jogo por máquina de estados (abertura, menu, partida, pausa, reinício e fim de jogo) | Seção 3.2 / 4.3 | Atendido |
| **RF03** | Implementar mecânica com pontuação/progresso, movimentação e progressão de dificuldade | Seção 3.2 / 4.3 | Atendido com adaptação (ver Seção 9) |
| **RF04** | Controlar o jogador por teclado e mouse USB conectados à placa DE1-SoC | Seção 3.2 / 4.3 | Atendido |
| **RF05** | Ler o acelerômetro da DE1-SoC | Seção 4.3 | Não atendido (ver Seção 9) |
| **RF06** | Acessar o coprocessador exclusivamente via driver Assembly ARMv7 por MMIO | Seção 3 / 4.1 / 4.2 | Atendido |
| **RF07** | API do driver contemplando recursos gráficos (paleta, tiles, sprites, polígonos, BG), controle de quadro e status | Seção 4.2 | Parcialmente atendido (ver Seção 9) |
| **RF08** | Sincronizar envio/execução (`empty`, `full`, `busy`, `done`) e tratar instruções inválidas (`NOP`) | Seção 4.2 | Atendido |
| **RF09** | Preservar compatibilidade com a ISA documentada no Problema 2 | Seção 4.1 | Atendido |

### 2.2 Requisitos Não Funcionais (RNF)

| ID | Requisito | Meta / Restrição | Resultado Observado |
| :--- | :--- | :--- | :--- |
| **RNF01** | Taxa de atualização da lógica do jogo | `>= 30` atualizações/s | **~59,52 Hz** (`FRAME_DT = 1.0 / 59.52`) travado no VSYNC |
| **RNF02** | Latência de resposta a comandos de entrada | `<= 100 ms` | **<= 16,8 ms** (leitura não-bloqueante a cada quadro) |
| **RNF03** | Estabilidade visual sem perda de sincronismo | Sem *flicker* / *tearing* | Duplo buffer pré-compositor com troca no VSYNC (`FRAME_SWAP`) e flag `DISPLAY` |
| **RNF04** | Proibição de bibliotecas gráficas externas / desenho direto na CPU | 100% gerado na FPGA | Aplicação usa apenas `gpu_driver.h` (Nenhuma biblioteca gráfica externa) |
| **RNF05** | Isolamento entre aplicação e registradores físicos | Apenas driver MMIO acessa hardware | `geometry_dash.c` não acessa `/dev/mem` nem ponteiros físicos |
| **RNF06** | Convenção de chamadas ARM e portabilidade de build | AAPCS + Linux EABI (`gcc -std=c99 -O2 -Wall -Wextra`) | Compilado sem avisos para ARMv7 e validado no `qemu-arm` |
| **RNF07** | Documentação completa, versionamento e reprodutibilidade | Repositório organizado + scripts + roteiro de testes | Estrutura limpa com `.gitignore`, `compilar.sh` e guia de síntese |

---

## 3. Arquitetura do Sistema e Decisões de Projeto

### 3.1 Visão em Três Camadas

```mermaid
flowchart TD
    IN_TTY["Terminal SSH / Serial (termios raw + O_NONBLOCK)"]
    IN_USB["Teclado e Mouse USB (/dev/input/eventX via evdev)"]
    APP["Camada 1: Aplicação em C (2_geometry_dash/geometry_dash.c) - Lógica, FSM, Física, Inputs"]
    DRV_C["Camada 2a: Abstração ISA em C (2_geometry_dash/gpu_driver.c/.h) - Clipping 320x240, Opcodes, VSYNC"]
    DRV_ASM["Camada 2b: Driver Assembly ARMv7 (2_geometry_dash/gpu_asm.S) - Syscalls svc e MMIO"]
    BRIDGE["Lightweight HPS-to-FPGA Bridge (0xFF200000, O_SYNC)"]
    FPGA["Camada 3: Coprocessador FPGA (ghrd_top.v -> rtl/test_top.v) - PIO, FIFO, FSM, Rasterizer, Duplo Buffer, VGA"]

    IN_TTY --> APP
    IN_USB --> APP
    APP --> DRV_C
    DRV_C --> DRV_ASM
    DRV_ASM --> BRIDGE
    BRIDGE --> FPGA
```

### 3.2 Camada 1 — Aplicação do Jogo (`2_geometry_dash/geometry_dash.c`)

- **Execução *single-threaded*:** não utiliza `pthread`, `fork` ou threads auxiliares (`compilar.sh` linka apenas `-lm`). O loop principal síncrono em `main()` executa: leitura de entradas -> passo fixo de física (`FRAME_DT = 1.0 / 59.52`, `MAX_STEPS = 4`) -> animação/partículas -> renderização + `gpu_swap()`.
- **Sinais POSIX:** `SIGINT`, `SIGTERM`, `SIGHUP` e `SIGQUIT` apenas sinalizam `running = 0` (`sig_atomic_t`) para garantir o desligamento seguro da tela (`DISPLAY 0`), liberação do grab USB e restauração do terminal.
- **Mecânica e Fases:**
  - Modos **Cubo** (pulo com buffer de 8 quadros e rotação) e **Nave** (impulso por toque ou voo contínuo ao segurar).
  - Portais de modo (Cubo/Nave), gravidade normal/invertida, velocidade (lenta/normal/rápida), *orbs* amarelo/azul, *pads* de super pulo e **3 moedas por fase** (ou pontuação por distância + moedas no modo infinito).
  - **3 fases fixas** (`1 NEON`, `2 PULSE`, `3 INFERNO`) + **Fase 4 procedural (`INFINITA`)** que aumenta velocidade e dificuldade progressivamente, salvando recordes e tentativas em `geometry_dash.sav`.
- **Máquina de Estados do Jogo (`screen_t` + `paused`):**

```mermaid
stateDiagram-v2
    [*] --> ST_TITLE
    ST_TITLE: Tela de Abertura
    ST_LEVEL_SELECT: Seleção de Fase (1..4)
    ST_PLAYING: Partida Ativa
    PAUSED: Pausa (overlay)
    ST_EXPLODE: Explosão / Fogos
    ST_DEAD: Fim de Jogo (Crash)
    ST_WIN: Fase Concluída

    ST_TITLE --> ST_LEVEL_SELECT: Espaço / W / Enter / Clique Esq.
    ST_LEVEL_SELECT --> ST_PLAYING: Confirmar fase
    ST_PLAYING --> PAUSED: P / Clique Dir.
    PAUSED --> ST_PLAYING: P / Confirmar
    ST_PLAYING --> ST_EXPLODE: Colisão (SIM_DEAD) ou Fim (SIM_WIN)
    ST_PLAYING --> ST_PLAYING: R (Reiniciar)
    ST_PLAYING --> ST_LEVEL_SELECT: M (Menu)
    ST_EXPLODE --> ST_DEAD: Timer expira (last_win == 0)
    ST_EXPLODE --> ST_WIN: Timer expira (last_win == 1)
    ST_DEAD --> ST_PLAYING: R / Confirmar
    ST_WIN --> ST_PLAYING: R / Confirmar
    ST_DEAD --> ST_LEVEL_SELECT: M
    ST_WIN --> ST_LEVEL_SELECT: M
```

- **Tratamento Híbrido de Inputs (Teclado e Mouse):**
  - **Terminal (SSH/Serial):** `setup_term()` configura `STDIN_FILENO` em modo *raw* (`termios` sem `ICANON`/`ECHO`) e `O_NONBLOCK`; `poll_keys()` decodifica teclas e sequências de escape ANSI (setas) sem bloquear o loop.
  - **USB nativo via Linux `evdev`:** `evdev_scan()` varre `/dev/input/event0` a `event31` a cada 1 segundo (suporte *plug-and-play* para até `MAX_EVDEV = 8` dispositivos), identifica teclados (`KEY_SPACE`) e mouses (`BTN_LEFT`) via `EVIOCGBIT` e aplica `EVIOCGRAB` exclusivo (evitando vazamento de teclas para o console/login da placa). `evdev_event()` distingue pressionar (`value == 1`) de soltar (`value == 0`) mantendo a máscara `usb_jump` (`G.hold`), o que permite **segurar** espaço/clique esquerdo para pular continuamente no Cubo e subir na Nave.

### 3.3 Camada 2 — Driver Assembly ARMv7 e Abstração em C

- **Driver de baixo nível ([`2_geometry_dash/gpu_asm.S`](2_geometry_dash/gpu_asm.S)):** concentra **100% do acesso ao kernel e ao hardware** seguindo AAPCS e Linux EABI (`r7` + `svc #0`):
  - Abre `/dev/mem` com `O_RDWR | O_SYNC` (`SYS_OPEN = 5`) e mapeia 4 KB da ponte Lightweight (`0xFF200000`) via `SYS_MMAP2 = 192` para acesso **MMIO** sem cache (*strongly ordered*).
  - Escreve instruções de 32 bits em `CMD` (`+0x00`) com barreira `dmb sy` e lê `STATUS` (`+0x10`).
  - Implementa controle de fluxo (`gpu_asm_wait_not_full`), envio seguro com inserção automática de `OP_NOP` entre palavras repetidas (`gpu_asm_send`) e espera de ociosidade com dupla confirmação consecutiva (`gpu_asm_wait_idle`).
- **Camada de abstração em C ([`2_geometry_dash/gpu_driver.c`](2_geometry_dash/gpu_driver.c) / [`gpu_driver.h`](2_geometry_dash/gpu_driver.h)):**
  - Habilita a ponte via `/sys/class/fpga-bridge/lwhps2fpga/enable` sem `system()`.
  - Empacota as instruções de 32 bits da ISA, realiza *clipping* em `320x240` para retângulos e triângulos e orquestra `gpu_swap()` e `gpu_display()`.

### 3.4 Camada 3 — Coprocessador Gráfico em FPGA (`ghrd_top.v` e `rtl/`)

- **Detecção de escrita no PIO ([`ghrd_top.v`](ghrd_top.v)):** compara `pio_cmd_export != cmd_prev` a 50 MHz e gera pulso de 1 ciclo em `hps_fifo_wr_en` quando há mudança no barramento.
- **Fila de comandos ([`rtl/gpu_cmd_fifo.v`](rtl/gpu_cmd_fifo.v)):** FIFO síncrona de 32 posições com sinal `almost_full` ativado com margem de 6 posições (`MARGIN = 6`), protegendo contra perda de comandos pela latência da ponte.
- **Unidade de controle e pipeline ([`rtl/control_unit_32.v`](rtl/control_unit_32.v)):** `instruction_fetch_unit` -> `instruction_register` -> `instruction_decoder` -> FSM (`S_FETCH`, `S_DECODE`, `S_EXEC`, `S_WAIT`, `S_SWAP`, `S_SWAP2`, `S_HALT`). Na primeira escrita do HPS, `hps_owner` em [`rtl/test_top.v`](rtl/test_top.v) bloqueia os switches `SW` da placa para evitar interferência.
- **Duplo Buffer + VGA ([`rtl/test_top.v`](rtl/test_top.v), [`rtl/frame_control_unit.v`](rtl/frame_control_unit.v)):** o `rasterizer` (50 MHz) desenha no *backbuffer*, enquanto o `compositor` e o `vga_driver` (25 MHz) leem o *frontbuffer* combinando polígonos, *sprites* e *background*. A troca ocorre exclusivamente no pulso de `VSYNC` via handshake CDC (50 MHz <-> 25 MHz) disparado por `FRAME_SWAP`.

### 3.5 Justificativa das Principais Decisões de Projeto

| Decisão | Problema Original | Solução Adotada e Justificativa |
| :--- | :--- | :--- |
| **Duplo buffer pré-compositor com `FRAME_SWAP` no VSYNC** | Framebuffer único de polígonos causava "pisca-pisca" durante `CLEAR` + redesenho; antigo buffer pós-compositor gastava ~160 M10K e só atrasava 1 quadro | `frame_control_unit.v` alterna *front/back* apenas no `vsync_pulse`, eliminando *flicker*/*tearing* e travando o loop em ~59,5 Hz |
| **Eliminação de `usleep` por comando** | `usleep(8)` no Linux dormia ~80–100 µs por instrução, atrasando cada quadro em dezenas de ms | Acesso `O_SYNC` + barreira `dmb sy` + polling direto no bit `STS_FULL` em Assembly |
| **FIFO com `almost_full` (`MARGIN = 6`)** | Latência de leitura/escrita da ponte LW poderia causar sobrescrita se o status chegasse atrasado | `STS_FULL` sobe quando restam 6 posições na FIFO de 32 entradas, garantindo margem segura ao HPS |
| **Injeção de `OP_NOP` entre palavras iguais** | O PIO paralelo não possui *write strobe*; `ghrd_top.v` só enfileira quando `pio_cmd` muda de valor | `gpu_asm_send` compara com `*last_word` e injeta `0x00000000` (`OP_NOP`), descartado sem efeito em `S_DECODE` |
| **Flag `DISPLAY` (`0x0500000D`)** | Qualquer escrita antiga deixava lixo residual na tela antes de o programa estar pronto | Vídeo inicia preto (`display_on = 0`); o jogo preenche os dois buffers iniciais antes de ligar `DISPLAY 1`, desligando ao sair |
| **Recorte (*clipping*) `320x240` em C e no `rasterizer`** | Campos `X` (9 bits) e `Y` (8 bits) sem sinal causavam *wrap-around* para o outro lado da tela | `gpu_rect`/`gpu_tri` recortam ou descartam geometrias fora da tela antes de enviar à FPGA |
| **Entrada híbrida (`evdev` + `termios`)** | Periféricos USB da placa não enviam teclas ao terminal SSH/serial e o TTY não informa soltura de tecla | Leitura simultânea de `/dev/input/eventX` (com evento de segurar/soltar e mouse) e `STDIN` não-bloqueante |
| **Extensão via `OP_EXT = 0x0`** | Necessidade de adicionar `FRAME_SWAP` e `DISPLAY` sem quebrar a ISA anterior | Sub-opcodes em `inst[27:24]` sob o opcode `0x0` livre, mantendo `0x00000000` como `NOP` |

---

## 4. Documentação da API do Driver e ISA

### 4.1 Mapa de Registradores MMIO (Lightweight Bridge)

- **Base física:** `0xFF200000` (span de `0x1000` / 4 KB).

| Offset | Nome | Acesso | Descrição dos Bits |
| :--- | :--- | :---: | :--- |
| `+0x00` | `CMD` (`pio_cmd`) | Escrita (32-bit) | Palavra de instrução enviada à FIFO quando há mudança de valor |
| `+0x10` | `STATUS` (`pio_status`) | Leitura (32-bit) | `[0]` `STS_EMPTY` · `[1]` `STS_FULL` (`almost_full`) · `[2]` `STS_BUSY` · `[3]` `STS_DONE` · `[4]` `STS_HW_V3` · `[5]` `STS_DISPLAY` |

### 4.2 API de Baixo Nível em Assembly ([`2_geometry_dash/gpu_asm.S`](2_geometry_dash/gpu_asm.S))

Todas as funções seguem a convenção **ARMv7 AAPCS** (`r0`–`r3` parâmetros, `r0` retorno, `r4`–`r11` preservados):

| Função | Parâmetros | Retorno | Comportamento |
| :--- | :--- | :--- | :--- |
| `gpu_asm_open` | `const char *path` | `fd >= 0` ou `-errno` | Syscall `SYS_OPEN (5)` com `O_RDWR \| O_SYNC` (`0x101002`) |
| `gpu_asm_map` | `int fd, unsigned phys_addr, unsigned span` | Ponteiro virtual ou erro (`-4095..-1`) | Syscall `SYS_MMAP2 (192)` (`PROT_READ \| PROT_WRITE`, `MAP_SHARED`, offset em páginas de 4 KB) |
| `gpu_asm_unmap` | `void *addr, unsigned span` | `0` ou `-errno` | Syscall `SYS_MUNMAP (91)` |
| `gpu_asm_close` | `int fd` | `0` ou `-errno` | Syscall `SYS_CLOSE (6)` |
| `gpu_asm_write` | `volatile uint32_t *base, uint32_t word` | `void` | Escrita crua em `[base + 0x00]` + barreira `dmb sy` (sem checar `FULL`) |
| `gpu_asm_status` | `volatile uint32_t *base` | `uint32_t` (bits de status) | Leitura direta de `[base + 0x10]` |
| `gpu_asm_wait_not_full` | `volatile uint32_t *base, unsigned max_polls` | `0` (livre) ou `-1` (timeout) | Polling em `STS_FULL` (`bit 1`) até zerar ou esgotar `max_polls` |
| `gpu_asm_send` | `base, uint32_t word, uint32_t *last_word, unsigned max_polls` | `0` ou `-1` (timeout) | Se `word == *last_word`, aguarda `!FULL` e envia `OP_NOP`; depois aguarda `!FULL`, escreve `word` + `dmb sy` e atualiza `*last_word` |
| `gpu_asm_wait_idle` | `volatile uint32_t *base, unsigned max_polls` | `0` ou `-1` (timeout) | Polling até `(STATUS & (STS_EMPTY \| STS_BUSY)) == STS_EMPTY` por **2 leituras consecutivas** |

### 4.3 API de Alto Nível em C ([`2_geometry_dash/gpu_driver.h`](2_geometry_dash/gpu_driver.h) / [`gpu_driver.c`](2_geometry_dash/gpu_driver.c))

- **Inicialização e controle:** `gpu_open(gpu_t *g)`, `gpu_close(gpu_t *g)`, `gpu_send(gpu_t *g, uint32_t word)`, `gpu_send_program(gpu_t *g, const uint32_t *prog, size_t n)`, `gpu_status(gpu_t *g)`, `gpu_wait_idle(gpu_t *g, int timeout_us)`, `gpu_wait_not_full(gpu_t *g, int timeout_us)`.
- **Primitivas gráficas e cena:** `gpu_clear(g)`, `gpu_color(g, uint8_t c)`, `gpu_rect(g, x, y, w, h)`, `gpu_tri(g, x0, y0, x1, y1, x2, y2)`, `gpu_set_sprite(g, id, x, y, mirror, tile)`, `gpu_move_sprite(g, id, x, y)`, `gpu_erase_sprite(g, id)`, `gpu_set_scroll(g, x, y)`, `gpu_move_scroll(g, x, y)`, `gpu_halt(g)`.
- **Quadro e exibição:** `gpu_swap(g)` (envia `OP_FRAME_SWAP` e espera VSYNC), `gpu_display(g, int on)`, `gpu_reset_state(g)`, além de `gpu_now()` e `gpu_sleep_us()`.

**Restrições de uso:**
- Requer privilégios de superusuário (`sudo`) para abrir `/dev/mem` e dispositivos `/dev/input/event*`.
- Resolução lógica fixa de **`320x240`**; em `gpu_tri`, vértices com coordenadas negativas ou `Y >= 240` são descartados.
- Índice de cor **`0x00` é transparente** no compositor (para preto opaco em polígonos, usar `COLOR_BLACK = 0x01`).
- O driver mantém estado interno (`last_word` na struct `gpu_t`) e **não é *thread-safe*** (projetado para uso *single-threaded*).

### 4.4 Resumo da ISA do Coprocessador ([`rtl/instruction_decoder.v`](rtl/instruction_decoder.v))

| Opcode `[31:28]` | Instrução | Formato / Campos | Função |
| :---: | :--- | :--- | :--- |
| `0x0` | `OP_NOP` / `OP_EXT` | `0x00000000` (`NOP`) ou sub-op em `[27:24]` | `0x01` `ERS_BACK` · `0x02` `DFN_PRTY` · `0x03` `MV_PRTY` · `0x04` `FRAME_SWAP` · `0x05` `DISPLAY` (`bit 0`) |
| `0x1` | `COLOR` | `[7:0]` cor (RGB 3-3-2) | Define cor atual de preenchimento/limpeza |
| `0x2` | `CLEAR` | — | Limpa o *backbuffer* de polígonos |
| `0x3` | `XY` | `[26:18]` X (9b), `[17:10]` Y (8b) | Define `(x, y)` de retângulo ou vértice 0 de triângulo |
| `0x4` | `WH` | `[26:18]` W (9b), `[17:10]` H (8b) | Define largura e altura do retângulo |
| `0x5` | `RECT` | — | Rasteriza retângulo usando `XY`, `WH` e `COLOR` |
| `0x6` | `TRI` | — | Rasteriza triângulo usando `XY`, `T1`, `T2` e `COLOR` |
| `0x7` | `SET_SPRITE` | `id[27:23]`, `x[22:14]`, `y[13:6]`, `mir[5:4]`, `tile[3:0]` | Configura e habilita um dos 32 sprites (`0..31`) |
| `0x8` / `0x9` | `T1` / `T2` | `[26:18]` X, `[17:10]` Y | Define vértices 1 e 2 do triângulo |
| `0xB` / `0xE` | `SET_SCROLL` / `MV_SCROLL` | `[26:18]` X, `[17:10]` Y | Liga/desloca o *background* de tiles |
| `0xC` / `0xD` | `MV_SPRITE` / `ERS_SPRITE` | `id[27:23]`, `x[22:14]`, `y[13:6]` | Move ou desabilita um sprite |
| `0xF` | `HALT` | — | Sinaliza `scene_done` (retoma automaticamente ao chegar novo comando) |

---

## 5. Especificação do Hardware e Ambiente

| Componente | Especificação |
| :--- | :--- |
| **Placa de Desenvolvimento** | Terasic DE1-SoC (`[preencher revisão da placa usada nos testes, ex.: Rev. F]`) |
| **FPGA / SoC** | Intel/Altera Cyclone V SoC `5CSEMA5F31C6` |
| **Processador (HPS)** | Dual-Core ARM Cortex-A9 (arquitetura ARMv7-A) |
| **Sistema Operacional (HPS)** | Linux embarcado para DE1-SoC com suporte a `/dev/mem`, `sysfs` e `evdev` |
| **Ferramentas EDA / Compilador** | Intel Quartus Prime `25.1std.0 Lite Edition` (Platform Designer / Qsys) · `gcc` ARM Linux (`-std=c99 -O2 -Wall -Wextra`) |
| **Interface HPS -> FPGA** | Lightweight HPS-to-FPGA Bridge (`0xFF200000`) com PIOs `pio_cmd` e `pio_status` |
| **Saída de Vídeo** | VGA `640x480 @ ~59,52 Hz` (clock de pixel `25 MHz`, área lógica `320x240` escalada 2×) |
| **Periféricos de Entrada** | Teclado USB, Mouse USB (`/dev/input/event*`) e terminal SSH/UART |

---

## 6. Estrutura do Repositório, Compilação e Execução

### 6.1 Organização das Pastas

```text
.
├── 2_geometry_dash/
│   ├── geometry_dash.c      # Aplicação principal, física, fases e leitura TTY/evdev
│   ├── gpu_driver.c / .h    # Camada C da ISA, clipping e controle de VSYNC
│   ├── gpu_asm.S            # Driver baixo nível em Assembly ARMv7 (MMIO + syscalls)
│   └── compilar.sh          # Script de compilação no HPS
├── rtl/                     # Módulos Verilog do coprocessador gráfico e VGA
├── ip/                      # IPs customizados do Platform Designer (debounce, edge_detect, intr_capturer, hps_reset)
├── data/                    # Arquivos MIF/HEX de paleta, tiles, sprites e background
├── sw/                      # Utilitário de teste (run_program.c) e rascunho de referência
├── ghrd_top.v               # Top-level integrando HPS (soc_system) e GPU (test_top)
├── soc_system.qpf / .qsf    # Projeto e pinagem Quartus Prime
├── soc_system.qsys          # Definição do sistema Platform Designer / Qsys
├── soc_system_timing.sdc    # Restrições de timing
└── LEIA-ME_V3.txt           # Notas técnicas de evolução V3/V3.3
```

### 6.2 Como Compilar e Executar (do Quartus até o Jogo)

#### Pré-requisitos e conexões na DE1-SoC
- **No PC:** Intel Quartus Prime (com suporte a Cyclone V e Platform Designer / Qsys).
- **Na placa DE1-SoC:**
  - Cartão microSD com a imagem Linux embarcada para o HPS (contendo `gcc` e suporte a `/dev/mem` e `evdev`).
  - Cabo **USB-Blaster** conectado para gravação da FPGA.
  - Monitor conectado na saída **VGA** da placa.
  - Teclado e/ou mouse **USB** conectados às portas USB do HPS (ou acesso via terminal SSH/UART).

#### Etapa 1 — Gerar o HDL no Platform Designer e Compilar no Quartus Prime (PC)
1. Clone o repositório no computador e abra o projeto [`soc_system.qpf`](soc_system.qpf) no **Intel Quartus Prime**.
2. Como a pasta `soc_system/` gerada pelo Qsys não é versionada no `.gitignore`, gere-a antes de compilar:
   - Caso o Platform Designer reclame de IPs não encontrados, vá em **Tools > Options > IP Search Path** e adicione a pasta `ip/` do projeto.
   - Abra [`soc_system.qsys`](soc_system.qsys) no **Platform Designer** e clique em **Generate HDL** (mantendo Verilog e o diretório padrão `soc_system/`).
3. De volta ao Quartus Prime, execute **Processing > Start Compilation (Full Compilation)**.
4. Ao final da síntese e *Place & Route*, o bitstream estará em `output_files/soc_system.sof`.

#### Etapa 2 — Gravar o Bitstream (`.sof`) na FPGA da DE1-SoC
1. Ligue a DE1-SoC e aguarde o boot do Linux no HPS.
2. No Quartus Prime, abra **Tools > Programmer**.
3. Em **Hardware Setup...**, selecione **DE-SoC**.
4. Clique em **Auto Detect** e escolha `5CSEMA5` caso solicitado (aparecerão o dispositivo HPS `SOCVHPS` e o FPGA `5CSEMA5...` na cadeia JTAG).
5. Selecione o dispositivo FPGA (`5CSEMA5...`), clique em **Change File...** e aponte para `output_files/soc_system.sof`.
6. Marque a caixa **Program/Configure** correspondente ao `.sof` e clique em **Start**.
7. **Verificação esperada:** logo após gravar, o monitor VGA deve permanecer **preto** (`display_on = 0`), pois a exibição só é ligada pelo driver quando o primeiro quadro está pronto nos dois buffers.

#### Etapa 3 — Transferir os Arquivos do Software para o HPS
Copie a pasta [`2_geometry_dash/`](2_geometry_dash/) para o Linux da DE1-SoC via `scp` (substituindo `<IP_DA_PLACA>` pelo IP da placa na rede) ou via pendrive/`git clone` direto no HPS:

```sh
scp -r 2_geometry_dash root@<IP_DA_PLACA>:~/
```

Em seguida, acesse o terminal da placa via SSH (ou UART serial):

```sh
ssh root@<IP_DA_PLACA>
```

#### Etapa 4 — Compilar o Jogo (C + Driver Assembly ARMv7) no HPS
Dentro do terminal da DE1-SoC, entre na pasta do jogo e execute o script de compilação [`2_geometry_dash/compilar.sh`](2_geometry_dash/compilar.sh):

```sh
cd ~/2_geometry_dash
sh compilar.sh
```

Esse script compila a aplicação em C junto ao driver em C e ao driver em Assembly ARMv7 usando o comando equivalente:

```sh
gcc -std=c99 -O2 -Wall -Wextra -o geometry_dash geometry_dash.c gpu_driver.c gpu_asm.S -lm
```

#### Etapa 5 — Executar o Jogo na DE1-SoC
Execute o binário gerado com privilégios de superusuário (necessários para mapear `/dev/mem` e ler `/dev/input/event*`):

```sh
sudo ./geometry_dash
```

*(Caso já esteja logado como `root`, basta `./geometry_dash`.)*

**O que acontece na inicialização e ao encerrar:**
- O driver habilita a ponte Lightweight, mapeia `0xFF200000`, zera os estados anteriores, renderiza a tela de título nos dois buffers e envia `DISPLAY 1`, exibindo o jogo no monitor VGA.
- Se aparecer `"AVISO: a FPGA esta com o bitstream ANTIGO"`, a placa não foi gravada com o `.sof` gerado a partir desta versão do RTL (o bit `STS_HW_V3` em `STATUS[4]` estará em `0`); refaça as Etapas 1 e 2.
- Teclados e mouses USB conectados na placa são detectados automaticamente em `/dev/input/event*` (inclusive em *hot-plug* com o jogo aberto).
- Ao pressionar `X`, `ESC` ou `Ctrl+C`, o jogo salva o progresso em `geometry_dash.sav`, desliga a exibição VGA (`DISPLAY 0`), libera os dispositivos USB e restaura o terminal.

### 6.3 Controles do Jogo

| Ação | Teclado (Terminal / USB) | Mouse USB |
| :--- | :--- | :--- |
| **Pular / Impulsionar nave / Confirmar** | `Espaço`, `W`, `Seta Cima`, `Enter` *(segurar funciona via USB)* | Botão esquerdo *(segurar funciona)* |
| **Escolher fase (no menu)** | `A` / `D`, `Seta Esquerda` / `Seta Direita` | Rodinha (*scroll*) ou arrastar horizontalmente |
| **Pausar / Retomar** | `P` | Botão direito |
| **Reiniciar fase** | `R` | — |
| **Voltar ao menu de fases** | `M` | — |
| **Sair do jogo** | `X`, `ESC`, `Ctrl+C` *(desliga a tela e restaura o terminal)* | — |

---

## 7. Testes, Automação e Resultados

### 7.1 Scripts e Infraestrutura de Teste

- **Automação de compilação ([`2_geometry_dash/compilar.sh`](2_geometry_dash/compilar.sh)):** compila `geometry_dash.c`, `gpu_driver.c` e `gpu_asm.S` com `-std=c99 -O2 -Wall -Wextra -lm` com verificação estrita (`set -eu`).
- **Teste isolado da GPU ([`sw/run_program.c`](sw/run_program.c)):** envia diretamente uma sequência fixa de instruções 32-bit (`DISPLAY 0`, `CLEAR`, retângulos, triângulo, `SET_SCROLL`, `SET_SPRITE`, `FRAME_SWAP`, `DISPLAY 1`, `HALT`) para validar o pipeline da FPGA de forma independente do jogo.
- **Modo de simulação/bot (`GD_NO_MAIN` em [`2_geometry_dash/geometry_dash.c`](2_geometry_dash/geometry_dash.c#L1759)):** permite compilar a física e os níveis sem `main()` para acoplar um *bot* de verificação automática ou GPU simulada.

### 7.2 Cenários de Validação Funcional

1. **Inicialização do sistema:** gravar `.sof` (verificar monitor preto), executar `sudo ./geometry_dash`, confirmar detecção de `STS_HW_V3`, abertura de `/dev/mem`, desenho nos 2 buffers e ativação de `DISPLAY 1` sem lixo visual.
2. **Partida completa e progressão:** iniciar Fases 1–3 (testar Cubo, Nave, portais de gravidade/velocidade, *orbs*, *pads* e coleta de moedas) e Fase 4 Infinita (progressão contínua de velocidade e pontuação), verificando gravação em `geometry_dash.sav`.
3. **Pausa, reinício e fim de jogo:** acionar `P`/botão direito durante partida, `R` para reinício imediato, colidir com obstáculo para validar estado de explosão + tela de fim de jogo (`CRASH em X%` / pontuação final) e concluir fase para validar `ST_WIN`.
4. **Entradas simultâneas e comandos inválidos:**
   - Testar conexão/desconexão USB em tempo real (*plug-and-play*), segurar múltiplos botões de pulo simultaneamente (`usb_jump` bitmask), usar teclado USB e terminal alternadamente e enviar comandos não mapeados (devem ser ignorados sem travar o loop).
   - No driver/hardware, validar envio de instruções idênticas consecutivas (inserção de `OP_NOP = 0x00000000`, tratado sem efeito em `S_DECODE`).



### 7.3 Resultados dos Testes Realizados (Simulação e Emulação)

Conforme registrado em [`LEIA-ME_V3.txt`](LEIA-ME_V3.txt):

| Verificação | Ambiente | Resultado Observado |
| :--- | :--- | :--- |
| **RTL do Coprocessador** | Simulação no Icarus Verilog | Tela preta antes do C, troca de buffer apenas no VSYNC (`~16,8 ms`), `DISPLAY 0/1` e recorte de bordas validados |
| **Driver Assembly (`gpu_asm.S`)** | Emulador ARM (`qemu-arm`) com watchpoint | Todas as syscalls (`open`/`mmap2`/`munmap`/`close`), offsets `+0x00`/`+0x10`, timeouts e **399 instruções** no `CMD` na ordem correta com `NOP` entre repetidas |
| **Compilação C + Assembly** | `gcc -std=c99 -O2 -Wall -Wextra` (x86 e ARM) | Compilação limpa sem avisos |
| **Jogabilidade e Física (Fases 1–3)** | Loop do jogo com GPU simulada + Bot de busca | **120/120 partidas vencidas**; todas as 3 fases vencíveis e todas as 9 moedas alcançáveis; pior quadro **~3 ms** (limite de `16,8 ms`) |
| **Fase 4 (Infinita)** | Bot de teste | **25 partidas** diferentes atingiram `~1666` pontos (`40000 px`) sem trechos impossíveis |

Os testes quantitativos de bancada na placa física DE1-SoC (medição direta de latência, FPS e uso de CPU no HPS) não foram executados.

---

## 8. Análise de Desempenho, Gargalos, Limitações e Melhorias

### Desempenho e Gargalos
- **Latência de barramento:** cada leitura de `STATUS` pela ponte Lightweight leva cerca de `0,3–1 µs` (`GPU_POLLS_PER_US = 3`), e a FPGA detecta mudanças em `pio_cmd` em 1 ciclo de 50 MHz (`20 ns`). Sem `usleep` por comando, o pior quadro na lógica de jogo leva `~3 ms`, mantendo folga confortável dentro do orçamento de `16,8 ms` (`59,52 Hz`).
- **Uso de CPU (*Busy-Wait* no VSYNC):** durante partidas (`ST_PLAYING` / `ST_EXPLODE` / `ST_DEAD` / `ST_WIN`), `gpu_swap()` chama `gpu_asm_wait_idle()`, mantendo um núcleo do Cortex-A9 em *polling* contínuo até o próximo pulso de `VSYNC`. Nas telas estáticas (`ST_TITLE`, `ST_LEVEL_SELECT`), o jogo reduz o consumo dormindo com `nanosleep()` (`gpu_sleep_us`).
- **Largura da FIFO e taxa de comando:** a FIFO de 32 posições com `almost_full` em 26 entradas evita gargalos durante sequências rápidas de retângulos/triângulos, mas quadros com muitos objetos dependem diretamente da velocidade de rasterização pixel a pixel no domínio de 50 MHz.
- **Limitação da interface PIO:** por detectar mudança de valor em vez de pulso de escrita (*write strobe*), instruções idênticas consecutivas pagam o custo extra de 1 palavra `OP_NOP`.

### Melhorias Possíveis
1. **Interrupção (IRQ) de VSYNC:** substituir o *busy-wait* em `gpu_asm_wait_idle` por uma interrupção de hardware no HPS (via `intr_capturer` / driver de kernel ou UIO), reduzindo drasticamente o uso de CPU entre quadros.
2. **Adoção direta do barramento Avalon-MM:** conectar o [`rtl/gpu_avalon_slave.v`](rtl/gpu_avalon_slave.v) existente diretamente na ponte Lightweight, eliminando a necessidade de `OP_NOP` entre instruções iguais.
3. **Uso combinado de sprites e *background* em hardware no jogo:** delegar o jogador, moedas e fundo com *parallax* para o `sprite_engine` e `background_engine`, reduzindo o número de comandos de polígonos por quadro.
4. **Carregamento dinâmico de recursos e sensores:** converter as ROMs ([`rtl/sprite_tile_rom.v`](rtl/sprite_tile_rom.v), [`rtl/tile_patterns_rom.v`](rtl/tile_patterns_rom.v) e `palette_ram` em [`rtl/compositor.v`](rtl/compositor.v)) em RAMs *dual-port* — seguindo o padrão já iniciado na Porta A de [`rtl/tilemap_ram.v`](rtl/tilemap_ram.v) — e criar instruções/registradores MMIO para o driver enviar sprites, tiles e paleta ao iniciar cada jogo sem recompilar a FPGA, além de integrar a leitura do acelerômetro I2C da DE1-SoC.

---

## 9. Funcionalidades Não Atendidas e Desvios

Em conformidade com a Seção 5 de `PBL03texto.pdf`, listam-se explicitamente os requisitos não atendidos ou adaptados no estado atual do projeto:

1. **Leitura do acelerômetro da DE1-SoC (Requisito 4.3):** o jogo lê teclado/mouse USB (`/dev/input/event*`) e terminal (`STDIN`), mas **não implementa** leitura do acelerômetro (`GSENSOR`) da placa.
2. **Carregamento dinâmico de paleta, tiles e padrões de sprites pela API (Requisito 4.2):** no RTL atual, [`rtl/sprite_tile_rom.v`](rtl/sprite_tile_rom.v), [`rtl/tile_patterns_rom.v`](rtl/tile_patterns_rom.v), [`rtl/tilemap_ram.v`](rtl/tilemap_ram.v) e `palette_ram` em [`rtl/compositor.v`](rtl/compositor.v) são inicializados na síntese a partir de [`data/`](data/) (`sprite_tiles.mif`, `tile_patterns.mif`, `tilemap.mif`, `palette.hex`) e atuam como somente leitura para o HPS (a Porta A de `tilemap_ram.v` ainda está reservada para uso futuro). Assim, o driver posiciona/move/espelha/apaga sprites e controla o *scroll* do fundo em tempo de execução, mas não faz *upload* dinâmico dos pixels/cores dessas memórias. **Impacto prático para rodar outro jogo:**
   - **Não precisa modificar nem recompilar a FPGA** se o novo jogo desenhar a cena via polígonos (`gpu_clear`, `gpu_color`, `gpu_rect`, `gpu_tri` — como o próprio `2_geometry_dash`, ou jogos como *Pong*, *Snake*, *Tetris*, *Breakout*) ou reutilizar os mesmos sprites, tiles e paleta já gravados no bitstream `.sof`.
   - **Precisa alterar os arquivos em `data/` e recompilar/regravar o `.sof` no Quartus** apenas se o novo jogo exigir artes novas de sprites, novos tiles de *background* ou outra paleta de cores.
3. **Mecânica de "eliminação de agrupamentos" (Requisito 3.2 / 4.3):** em vez de um jogo de eliminação de agrupamentos (*match/puzzle*), a equipe implementou o jogo **Geometry Dash**, contemplando todas as exigências estruturais equivalentes (máquina de estados completa, pontuação/progresso, moedas, progressão de dificuldade, pausa, reinício e fim de jogo).
4. **Uso de sprites e tiles na cena do Geometry Dash:** embora o coprocessador e a API (`gpu_set_sprite`, `gpu_set_scroll`) suportem sprites e *background*, o jogo `2_geometry_dash` renderiza sua cena exclusivamente por meio de primitivas de polígonos (`gpu_clear`, `gpu_color`, `gpu_rect`, `gpu_tri`) no duplo buffer.
5. **Medições quantitativas em hardware real:** conforme documentado em [`LEIA-ME_V3.txt`](LEIA-ME_V3.txt), a versão V3.3 foi validada em simulação RTL, `qemu-arm` e *bot* de física (Seção 7.3); medições quantitativas em bancada na placa física DE1-SoC (latência de comandos, taxa de atualização e uso de CPU no HPS) não foram realizadas.
