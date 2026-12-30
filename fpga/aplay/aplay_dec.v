// aplay_dec: decoder for host-coded video lines (docs/reference/fpga-aplay.md#video-line-coding; C model
// src/engine/marvin_aplay_vcode.c, which is normative: this module must match it bit for bit).
//
// A coded line is 180 blocks of 8 output bytes (Cb Y Cr Y Cb Y Cr Y); each block: a 6-bit header
// (b2:0 width code of the chroma bytes, b5:3 of the luma bytes; code 0..6 = width, 7 = 8 bits), then
// 8 residuals in two's complement of their lane's width. Bits LSB first. Prediction: 1-D = the
// previous byte of the lane (luma 2 back, chroma 4 back); 2-D = MED(left, up, up-left) with "up" =
// the reference line REF (the bytes of the previous video line record, raw or coded, as written).
// Byte = clip((p + e) mod 256), clip 00 -> 01, FF -> FE. History before byte 0: 128 16 128 16.
//
// One step per IFCLK: a header or one residual (<= 8 bits, so <= 1 input byte per step); stage B
// (next cycle) registers REF[i] and up-left, stage C predicts, adds, clips and writes the byte to
// the slot (o_*) and to REF (in place: REF[i] is read in the step cycle, written three cycles later,
// after every later read of it). Stops after 1440 bytes, or when the
// record has ended (eof) and the next field is not complete.
module aplay_dec #(
    parameter integer TWOD = 1            // 0: 1-D only: an LE measurement only (155 vs 299 LEs); such
                                          // an image would decode coding 2 wrongly (the host sends it)
) (
    input  wire        clk,
    input  wire        clr,               // flush: idle
    input  wire        init,              // start a coded line
    input  wire        mode2d,            // with init: coding 2
    // video bytes of the record (pulled)
    input  wire        in_valid,
    input  wire [7:0]  in_data,
    output wire        in_ready,
    input  wire        eof,               // the record's last byte has been taken
    output reg         act,               // decoding (init .. done)
    output reg         done,              // pulse: finished, all bytes written; count valid
    output wire [10:0] count,
    // decoded bytes
    output reg         o_we,
    output reg  [10:0] o_addr,
    output reg  [7:0]  o_data,
    // raw video lines: their bytes into REF too
    input  wire        r_we,
    input  wire [10:0] r_addr,
    input  wire [7:0]  r_data
);
    reg  [7:0]  b0, b1;                   // bit window: b0 current byte, b1 next
    reg         v0, v1;
    reg  [2:0]  ptr;                      // next bit in b0
    reg         hdr;                      // next step is a block header
    reg  [2:0]  wc, wy;                   // width codes of the block
    reg  [10:0] oc;                       // next byte index
    reg         fin;                      // no more steps (draining stage B)
    reg         m2d;
    assign count = oc;

    wire [2:0] wcode = oc[0] ? wy : wc;
    wire [3:0] ws  = hdr ? 4'd6 : (wcode == 3'd7) ? 4'd8 : {1'b0, wcode};
    wire [3:0] need = {1'b0, ptr} + ws;
    wire       have = (ws == 4'd0) || ((need <= 4'd8) ? v0 : v1);
    wire       step = act && !fin && have;
    wire       cons = step && need[3];    // need >= 8: b0 used up
    wire       nv0  = cons ? v1 : v0;
    wire       nv1  = cons ? 1'b0 : v1;
    assign in_ready = act && !fin && !eof && !nv1;
    wire       take = in_valid && in_ready;

    // field: ws bits from {b1, b0} at ptr, sign-extended (headers use the low 6 bits as they are)
    wire [15:0] win = {b1, b0};
    wire [7:0]  f   = win >> ptr;
    reg  [7:0]  fe;
    integer k;
    always @(*) begin
        for (k = 0; k < 8; k = k + 1)
            fe[k] = (k < ws) ? f[k] : ((ws == 4'd0) ? 1'b0 : f[ws - 4'd1]);
    end

    // ------------------------------------------------------------ REF line (3 M4K)
    reg  [7:0] refm [0:1439];
    reg  [7:0] q;                         // REF[oc] read in the step cycle
    always @(posedge clk) q <= refm[oc];
    wire       rw_en = o_we || r_we;
    wire [10:0] rw_a = o_we ? o_addr : r_addr;
    wire [7:0]  rw_d = o_we ? o_data : r_data;
    always @(posedge clk) if (rw_en) refm[rw_a] <= rw_d;

    // ------------------------------------------------------------ stages B and C
    // B (the cycle after the step): REF[i] arrives from the RAM; it and up-left are registered.
    // C: left (h, complete: byte i-1 finished its stage C before), MED, add, clip -> slot and REF.
    reg        s_v, s_y;
    reg [7:0]  s_e;
    reg [10:0] s_i;
    reg        c_v, c_y;
    reg [7:0]  c_e, c_a0, c_al;
    reg [10:0] c_i;
    reg [7:0]  h0, h1, h2, h3;            // bytes i-1 .. i-4 of the line (at stage C)
    reg [7:0]  u0, u1, u2, u3;            // REF bytes i-1 .. i-4 (at stage B)
    wire [7:0] left = c_y ? h1 : h3;
    wire [7:0] mx   = (left > c_a0) ? left : c_a0;
    wire [7:0] mn   = (left > c_a0) ? c_a0 : left;
    wire [7:0] pmed = (c_al >= mx) ? mn : (c_al <= mn) ? mx : (left + c_a0 - c_al);
    wire [7:0] p    = (TWOD != 0 && m2d) ? pmed : left;
    wire [7:0] sum  = p + c_e;
    wire [7:0] xo   = (sum == 8'h00) ? 8'h01 : (sum == 8'hff) ? 8'hfe : sum;

    always @(posedge clk) begin
        done <= 1'b0;
        o_we <= 1'b0;
        if (clr) begin
            act <= 1'b0; fin <= 1'b0; s_v <= 1'b0; c_v <= 1'b0;
        end else if (init) begin
            act <= 1'b1; fin <= 1'b0; m2d <= mode2d; s_v <= 1'b0; c_v <= 1'b0;
            oc <= 11'd0; hdr <= 1'b1; ptr <= 3'd0; v0 <= 1'b0; v1 <= 1'b0;
            h0 <= 8'd16; h1 <= 8'd128; h2 <= 8'd16; h3 <= 8'd128;
            u0 <= 8'd16; u1 <= 8'd128; u2 <= 8'd16; u3 <= 8'd128;
        end else if (act) begin
            // bit window: consume, then fill
            if (step) ptr <= need[2:0];               // need - 8 when a byte was used up
            if (take) begin
                if (!nv0) begin b0 <= in_data; v0 <= 1'b1; v1 <= 1'b0; end
                else begin
                    if (cons) b0 <= b1;
                    b1 <= in_data; v0 <= 1'b1; v1 <= 1'b1;
                end
            end else if (cons) begin
                b0 <= b1; v0 <= v1; v1 <= 1'b0;
            end
            // step
            s_v <= 1'b0;
            if (step) begin
                if (hdr) begin
                    wc <= f[2:0]; wy <= f[5:3]; hdr <= 1'b0;
                end else begin
                    s_v <= 1'b1; s_e <= fe; s_i <= oc; s_y <= oc[0];
                    oc <= oc + 11'd1;
                    if (oc[2:0] == 3'd7) hdr <= 1'b1;
                    if (oc == 11'd1439) fin <= 1'b1;
                end
            end else if (!fin && eof && !have) fin <= 1'b1;
            // stage B
            c_v <= s_v;
            if (s_v) begin
                c_e <= s_e; c_y <= s_y; c_i <= s_i; c_a0 <= q; c_al <= s_y ? u1 : u3;
                u0 <= q; u1 <= u0; u2 <= u1; u3 <= u2;
            end
            // stage C
            if (c_v) begin
                h0 <= xo; h1 <= h0; h2 <= h1; h3 <= h2;
                o_we <= 1'b1; o_addr <= c_i; o_data <= xo;
            end
            if (fin && !s_v && !c_v && !o_we) begin act <= 1'b0; done <= 1'b1; end
        end
    end

    // synthesis translate_off
    initial begin act = 0; fin = 0; s_v = 0; c_v = 0; o_we = 0; done = 0; v0 = 0; v1 = 0; oc = 0; end
    // synthesis translate_on
endmodule
