// acap_gen656: BT.656 test raster on LLC (docs/reference/fpga-acap.md#what-it-does, "Test pattern").
//
// PAL: 625 lines x 1728 bytes: EAV at 0-3, blanking (80 10 ..) 4-283, SAV 284-287, active 288-1727.
//      F = 0 on lines 1-312, 1 on 313-625; V = 1 on 1-22, 311-335, 624-625.
// NTSC: 525 x 1716: EAV 0-3, blanking 4-271, SAV 272-275, active 276-1715.
//      F = 1 on lines 1-3 and 266-525, 0 on 4-265; V = 1 on 1-19 and 264-282 (generator only).
// Active byte s (0..1439) of frame line L (1-based) in frame fc (0 at reset):
//      1 + ((fc + 3 * (L - 1) + s) mod 254)       (never 0x00 or 0xFF)
// F/V/H in EAV/SAV with the BT.656 protection bits. Output registered: q follows the counters by
// one LLC.
module acap_gen656 (
    input  wire       clk,
    input  wire       rst,
    input  wire       ntsc,
    output reg  [7:0] q
);
    reg [10:0] x;
    reg [9:0]  ln;          // 1-based
    reg [7:0]  cur, lbase, fbase;

    wire [10:0] xmax  = ntsc ? 11'd1715 : 11'd1727;
    wire [9:0]  lmax  = ntsc ? 10'd525 : 10'd625;
    wire [10:0] xsav  = ntsc ? 11'd272 : 11'd284;
    wire [10:0] xact  = xsav + 11'd4;
    wire f = ntsc ? !(ln >= 10'd4 && ln <= 10'd265) : (ln >= 10'd313);
    wire v = ntsc ? (ln <= 10'd19 || (ln >= 10'd264 && ln <= 10'd282))
                  : (ln <= 10'd22 || (ln >= 10'd311 && ln <= 10'd335) || ln >= 10'd624);
    wire h = (x < 11'd4);
    wire [7:0] xy = {1'b1, f, v, h, v ^ h, f ^ h, f ^ v, f ^ v ^ h};
    wire in_code = (x < 11'd4) || (x >= xsav && x < xact);
    wire [1:0] cpos = (x < 11'd4) ? x[1:0] : (x[1:0] - xsav[1:0]);
    wire [7:0] cv = (cpos == 2'd0) ? 8'hff : (cpos == 2'd3) ? xy : 8'h00;
    wire active = (x >= xact);

    function [7:0] add254(input [7:0] a, input [7:0] b);   // (a + b) mod 254, a, b < 254
        reg [8:0] s;
        begin s = {1'b0, a} + {1'b0, b}; add254 = (s >= 9'd254) ? s - 9'd254 : s[7:0]; end
    endfunction

    always @(posedge clk) begin
        if (rst) begin
            x <= 11'd0; ln <= 10'd1; cur <= 8'd0; lbase <= 8'd0; fbase <= 8'd0; q <= 8'h80;
        end else begin
            if (in_code)      q <= cv;
            else if (active)  q <= cur + 8'd1;
            else              q <= x[0] ? 8'h10 : 8'h80;
            if (active) cur <= (cur == 8'd253) ? 8'd0 : cur + 8'd1;
            else        cur <= lbase;
            if (x == xmax) begin
                x <= 11'd0;
                if (ln == lmax) begin
                    ln <= 10'd1;
                    fbase <= add254(fbase, 8'd1);
                    lbase <= add254(fbase, 8'd1);
                end else begin
                    ln <= ln + 10'd1;
                    lbase <= add254(lbase, 8'd3);
                end
            end else
                x <= x + 11'd1;
        end
    end
endmodule
