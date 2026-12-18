// afifo: dual-clock FIFO in M4K (gray-code pointers), for the LLC -> IFCLK crossing of acap.
//
// Write side (wclk): wr_en writes wr_data when not full (a write into a full FIFO is ignored and
// flagged in simulation; callers check wr_used first). wr_used = words in the FIFO as the write side
// sees it (read pointer two wclk behind: an over-estimate, safe). The write side is reset
// asynchronously by wr_arst (assert from any domain, even with wclk stopped; release is
// synchronised to wclk here), so a stopped LLC cannot leave a stale write pointer behind.
//
// Read side (rclk): show-ahead: rd_q is the word at the head, valid while !rd_empty; rd_en pops it
// (rd_q shows the next word one cycle later). rd_clr (synchronous) empties the read side; hold it
// for as long as wr_arst is asserted (the caller derives wr_arst from the same signal), so both
// pointers restart at 0 together.
//
// DEPTH = 2^AW words of W bits (AW = 8, W = 18: one M4K as 256 x 18).
module afifo #(parameter integer AW = 8, parameter integer W = 18) (
    input  wire          wclk,
    input  wire          wr_arst,
    input  wire          wr_en,
    input  wire [W-1:0]  wr_data,
    output wire [AW:0]   wr_used,
    output wire          wr_rst_o,      // write side held in reset (synchronised)
    input  wire          rclk,
    input  wire          rd_clr,
    input  wire          rd_en,
    output reg  [W-1:0]  rd_q,
    output wire          rd_empty
);
    localparam integer DEPTH = 1 << AW;
    reg [W-1:0] mem [0:DEPTH-1];

    // write-side reset: async assert, sync release
    reg [1:0] wrs;
    always @(posedge wclk or posedge wr_arst)
        if (wr_arst) wrs <= 2'b11;
        else         wrs <= {wrs[0], 1'b0};
    wire wrst = wrs[1];
    assign wr_rst_o = wrst;

    function [AW:0] g2b(input [AW:0] g);
        integer i;
        begin
            g2b[AW] = g[AW];
            for (i = AW - 1; i >= 0; i = i - 1) g2b[i] = g2b[i + 1] ^ g[i];
        end
    endfunction

    // ---------------------------------------------------------------- write side
    reg  [AW:0] wp, wpg;
    reg  [AW:0] rp, rpg;                   // read side (declared here: used by the write side)
    reg  [AW:0] rpg_w1, rpg_w2;
    wire [AW:0] rp_w = g2b(rpg_w2);
    assign wr_used = wp - rp_w;
    wire        wfull = wr_used[AW];
    wire        we = wr_en && !wfull && !wrst;
    wire [AW:0] wp_nx = wp + 1'b1;
    always @(posedge wclk) if (we) mem[wp[AW-1:0]] <= wr_data;
    always @(posedge wclk or posedge wr_arst) begin
        if (wr_arst) begin
            wp <= 0; wpg <= 0; rpg_w1 <= 0; rpg_w2 <= 0;
        end else begin
            rpg_w1 <= rpg; rpg_w2 <= rpg_w1;
            if (wrst) begin
                wp <= 0; wpg <= 0;
            end else if (we) begin
                wp <= wp_nx; wpg <= wp_nx ^ (wp_nx >> 1);
            end
        end
    end

    // ---------------------------------------------------------------- read side
    reg  [AW:0] wpg_r1, wpg_r2;
    reg         empty_r;
    assign rd_empty = empty_r;
    wire        pop   = rd_en && !empty_r;
    wire [AW:0] rp_nx = rd_clr ? {(AW+1){1'b0}} : rp + (pop ? 1'b1 : 1'b0);
    always @(posedge rclk) begin
        wpg_r1 <= wpg; wpg_r2 <= wpg_r1;
        rd_q   <= mem[rp_nx[AW-1:0]];
        rp     <= rp_nx;
        rpg    <= rp_nx ^ (rp_nx >> 1);
        // empty from the synchronised write pointer and the next read pointer (one cycle behind
        // the RAM read of mem[rp_nx], so rd_q is valid whenever empty_r is low)
        empty_r <= rd_clr || (g2b(wpg_r2) == rp_nx);
    end

    // synthesis translate_off
    initial begin wp = 0; wpg = 0; rp = 0; rpg = 0; empty_r = 1; wpg_r1 = 0; wpg_r2 = 0; rpg_w1 = 0; rpg_w2 = 0; wrs = 2'b11; end
    always @(posedge wclk) if (wr_en && wfull && !wrst) begin
        $display("ERROR afifo %m: write into a full FIFO at %0t", $time);
    end
    // synthesis translate_on
endmodule
