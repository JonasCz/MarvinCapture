// acap_rice: "coder A", the lossless line coder of acap (docs/reference/codec.md#coder-a-acap). Samples in
// wire order Cb Y Cr Y; each component is predicted by its own previous sample (128 at the line start);
// residual mod 256, zigzag, adaptive Rice code with an 8-bit escape; two states, Y and chroma. Every
// line stands alone.
//
// Chroma and luma alternate strictly, so the two states are registers that swap places with every
// sample (Aa = the state of the sample in S1) and no multiplexer is needed. At most 8 bits leave per cycle;
// a longer code (up to 20 bits) stops the pipeline (i_rdy = 0).
//   S1 residual e1;  S2 zigzag z2, k2, state update;  S3 rz zeros + tail (tl bits), then the byte packer
// start: a new line (resets everything, one cycle, no sample in it). flush (held, after the last sample):
// drain, pad with zeros to a byte, then done.
module acap_rice (
    input  wire       clk,
    input  wire       start,
    input  wire       i_v,
    input  wire [7:0] i_d,
    output wire       i_rdy,           // i_d is taken when i_v && i_rdy
    input  wire       flush,
    output reg        o_v,
    output reg  [7:0] o_d,
    output reg        done
);
    reg        ph;                     // 0: chroma, 1: luma
    reg [7:0]  py, pc1, pc2;           // previous Y; previous chroma, the one before (= same component)
    reg        v1, v2, v3;
    reg [7:0]  e1, z2, tail;
    reg [2:0]  k2;
    reg [14:0] Aa, Ab;
    reg [3:0]  rz, tl;
    reg [7:0]  pa;                     // packer: partial byte, left-aligned, pc bits of it used
    reg [2:0]  pc;

    // S3
    wire [4:0] fsum = {1'b0, rz} + {1'b0, tl};
    wire       fits = fsum <= 5'd8;    // the rest of the code goes out in this cycle
    wire       adv  = !v3 || fits;
    assign     i_rdy = adv;
    wire       take = i_v && adv;

    // S1 -> S2
    wire [2:0]  kc = Aa[14] ? 3'd7 : Aa[13] ? 3'd6 : Aa[12] ? 3'd5 : Aa[11] ? 3'd4 :
                     Aa[10] ? 3'd3 : Aa[9]  ? 3'd2 : Aa[8]  ? 3'd1 : 3'd0;
    wire [7:0]  zc = {e1[6:0], 1'b0} ^ {8{e1[7]}};
    wire [14:0] An = Aa - {3'd0, Aa[14:3]} + {3'd0, zc, 4'd0};

    // S2 -> S3
    wire [7:0] q   = z2 >> k2;
    wire       esc = q >= 8'd12;
    wire [7:0] one = 8'd1 << k2;

    // the field of this cycle: fl bits, value fv (left-aligned)
    wire       pad = flush && !v1 && !v2 && !v3;
    wire [2:0] fsh = 3'd0 - fsum[2:0];                 // 8 - fsum (fsum 1..8)
    wire [7:0] fv  = v3 && fits ? tail << fsh : 8'd0;
    wire [3:0] fl  = v3 ? (fits ? fsum[3:0] : rz[3] ? 4'd8 : rz) :
                     pad && pc != 3'd0 ? 4'd8 - {1'b0, pc} : 4'd0;
    wire [15:0] t16 = {pa, 8'd0} | ({fv, 8'd0} >> pc);
    wire [4:0]  tot = {2'd0, pc} + {1'b0, fl};

    always @(posedge clk)
        if (start) begin
            ph <= 1'b0; py <= 8'd128; pc1 <= 8'd128; pc2 <= 8'd128; v1 <= 1'b0; v2 <= 1'b0; v3 <= 1'b0;
            Aa <= 15'd512; Ab <= 15'd512; pa <= 8'd0; pc <= 3'd0; o_v <= 1'b0; done <= 1'b0;
        end else begin
            if (adv) begin
                v1 <= take; v2 <= v1; v3 <= v2;
                if (take) begin
                    e1 <= i_d - (ph ? py : pc2);
                    ph <= !ph;
                    if (ph) py <= i_d; else begin pc1 <= i_d; pc2 <= pc1; end
                end
                if (v1) begin z2 <= zc; k2 <= kc; Aa <= Ab; Ab <= An; end
                if (v2) begin
                    rz <= esc ? 4'd12 : q[3:0]; tl <= esc ? 4'd8 : {1'b0, k2} + 4'd1;
                    tail <= esc ? z2 : ((z2 & (one - 8'd1)) | one);
                end
            end else rz <= rz - fl;
            pa   <= tot[3] ? t16[7:0] : t16[15:8];
            pc   <= tot[2:0];
            o_v  <= tot[3];
            o_d  <= t16[15:8];
            done <= pad && pc == 3'd0 && !o_v;
        end
    // synthesis translate_off
    initial begin v1 = 0; v2 = 0; v3 = 0; o_v = 0; done = 0; end
    // synthesis translate_on
endmodule
