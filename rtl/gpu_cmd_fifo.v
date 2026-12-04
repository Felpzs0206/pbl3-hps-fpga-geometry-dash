// ============================================================
// gpu_cmd_fifo.v — FIFO síncrona de comandos (32 bits)
// Compatível com Quartus (sem $clog2)
//
// almost_full: sobe MARGIN posições antes de encher de verdade.
// O HPS lê o status por uma ponte lenta; com essa folga nenhuma
// instrução é perdida mesmo que o status chegue alguns ciclos atrasado.
// ============================================================
module gpu_cmd_fifo #(
    parameter DEPTH  = 32,
    parameter ADDR_W = 5,    // log2(DEPTH)
    parameter MARGIN = 6
)(
    input  wire        clk,
    input  wire        reset,

    input  wire        wr_en,
    input  wire [31:0] wr_data,
    output wire        full,
    output wire        almost_full,

    input  wire        rd_en,
    output wire [31:0] rd_data,
    output wire        empty
);

    reg [31:0] mem [0:DEPTH-1];
    reg [ADDR_W:0] wr_ptr, rd_ptr;

    wire [ADDR_W:0] count = wr_ptr - rd_ptr;

    assign empty       = (count == 0);
    assign full        = (count == DEPTH);
    assign almost_full = (count >= (DEPTH - MARGIN));
    assign rd_data     = mem[rd_ptr[ADDR_W-1:0]];

    always @(posedge clk) begin
        if (reset) begin
            wr_ptr <= 0;
            rd_ptr <= 0;
        end else begin
            if (wr_en && !full) begin
                mem[wr_ptr[ADDR_W-1:0]] <= wr_data;
                wr_ptr <= wr_ptr + 1'b1;
            end
            if (rd_en && !empty) begin
                rd_ptr <= rd_ptr + 1'b1;
            end
        end
    end

endmodule
