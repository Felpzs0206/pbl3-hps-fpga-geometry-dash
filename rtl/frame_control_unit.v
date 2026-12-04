// ============================================================================
// Frame Control Unit - Duplo framebuffer de POLIGONOS (ping-pong)
//
//  - O rasterizador (50 MHz) escreve SEMPRE no buffer de tras (write_sel).
//  - O compositor/VGA (25 MHz) le SEMPRE o buffer da frente (read_sel).
//  - A troca (write_sel/read_sel) e feita em test_top, somente no VSYNC e
//    somente quando o software pede FRAME_SWAP. Assim o monitor nunca mostra
//    um quadro pela metade (sem pisca-pisca / sem tearing).
// ============================================================================
module frame_control_unit (
    input  wire        clk_write,      // 50 MHz (rasterizador)
    input  wire        clk_read,       // 25 MHz (VGA)

    input  wire        write_sel,      // buffer que recebe escritas (0/1)
    input  wire        read_sel,       // buffer exibido (0/1)

    input  wire [16:0] write_addr,
    input  wire [7:0]  write_data,
    input  wire        write_enable,

    input  wire [16:0] read_addr,
    output wire [7:0]  read_data
);

    wire [7:0] fb0_read_data;
    wire [7:0] fb1_read_data;

    // O dado lido tem 1 ciclo de latencia; o seletor acompanha esse atraso.
    reg read_sel_d;
    always @(posedge clk_read)
        read_sel_d <= read_sel;

    assign read_data = read_sel_d ? fb1_read_data : fb0_read_data;

    framebuffer fb0_inst (
        .clk_w       (clk_write),
        .write_addr  (write_addr),
        .write_data  (write_data),
        .write_enable(write_enable & ~write_sel),
        .clk_r       (clk_read),
        .read_addr   (read_addr),
        .read_data   (fb0_read_data)
    );

    framebuffer fb1_inst (
        .clk_w       (clk_write),
        .write_addr  (write_addr),
        .write_data  (write_data),
        .write_enable(write_enable & write_sel),
        .clk_r       (clk_read),
        .read_addr   (read_addr),
        .read_data   (fb1_read_data)
    );

endmodule
