// acap_coder: the lossless line coder of araw (docs/reference/fpga-acap.md#the-line-coder-in-araw, bitstream
// docs/reference/codec.md, golden model src/engine/marvin_codec.c + marvin_acap_code_raw()).
//
// A stream coder inside the producer (acap_vprod): a raw record's bytes in (S-Video pairs: two lanes;
// decimated: one lane), the coded payload out, strictly in order: the 4-byte lane-set header (known at
// the record's start), then one bitstream with the lanes' blocks interleaved (lane 0 block 0, lane 1
// block 0, lane 0 block 1, ...; marvin_codec_encode_ilv):
//
//   0-3    lane set: pred0 | pred1 << 4, block code << 5, n | SWAP << 12 | 3 << 13
//   4 ..   the bitstream, padded with zeros to a byte
//
// Why one interleaved bitstream and not one per lane: both lanes are coded at once, so separate
// streams need staging and copying (a chunked layout was built and measured: ~150 LEs more, which
// the EP1C3 does not have). Host decoding stays parallel across records: a record depends on
// others only through a 2-D lane 0, and every 64 records the coder restarts 1-D.
//
// Layers (register 2a b1:0, per record): 1 escape only (every block raw: format and packer bring-up),
// 2 1-D (lane 0 LEFT, lane 1 LS4), 3 2-D (lane 0 MED where its reference is available, else LEFT; lane 1
// LS4); level 0 never gets here (c_cod = 0). Adaptive Rice (exponential-decay mean, quotient cap 12 with
// an 8-bit escape), per-block raw escape, block 32 samples (block code 1). Lane 1 = S-Video chroma:
// LS4 PAL (pred 4) or NTSC (pred 5, register 2a b2). Register 2a b3: lane 0 (Y) is the 2nd byte of
// each pair.
//
// MED's reference must be samples the host decoded: `hrem` counts the lane-0 samples still needed since
// the last break. A break is a record that was not committed coded: uncoded, cut (VDROP), dropped; and
// every 64th record on purpose. After it lane 0 is LEFT until line_pairs samples have been coded again.
//
// Structure (one sample per clock at most; IFCLK domain):
//   pass 1  S0 lane split, ring buffer (lane 0 history, 1024 x 8, 2 M4K) write + reference read;
//           S1 prediction (MED / LEFT / LS4); S2 residual, zigzag, k, Rice mean update;
//           S3 Rice code fields, block cost, entry written into the block buffer (128 x 24, 1 M4K:
//           2 lanes x 2 halves x 32 entries), raw decision at the block's end
//   pass 2  per finished block (Y, C, Y, C, ...): the flag bit, then each entry's code (or its raw
//           byte) as 1-3 fields of <= 8 bits into the byte packer; bytes go straight into the record
// The pass-2 decision never feeds back into pass 1, so pass 1 stalls only when both halves of a
// lane are still owned by pass 2 (i_rdy = 0; the CDC FIFO waits). A record may be abandoned at any point:
// `start` resets everything but the ring.
module acap_coder #(
    parameter integer HAS_2D  = 1,       // MED on lane 0 (ring buffer, 2 M4K); 0: LEFT only
    parameter integer C_SETS  = 3,       // lane-1 LS4 sets: b0 PAL (pred 4), b1 NTSC (pred 5)
    parameter integer HAS_DECI = 0       // one-lane records (raw decimated)
) (
    input  wire        clk,
    input  wire        clr,
    // configuration (deci, lpairs, raw_pairs change only while streams are off)
    input  wire        deci,
    input  wire [1:0]  level,              // register 2a: taken at each record's start, so it can change
    input  wire        c_ntsc_in,          // mid-stream (the host's phase detection)
    input  wire        yswap_in,
    input  wire [10:0] lpairs,
    input  wire [9:0]  raw_pairs,          // = samples per lane
    // producer
    input  wire        start,              // one cycle per record period (also uncoded and dropped ones)
    input  wire        cod,                // this record is coded
    input  wire        keep,               // the record was committed coded
    input  wire        i_v,
    input  wire [7:0]  i_d,
    output wire        i_rdy,              // i_d is taken when i_v && i_rdy
    input  wire [10:0] left,               // payload bytes still to come, i_d included
    output wire        o_v,
    output wire [7:0]  o_d,
    output wire        done                // the last byte has gone out on o_v
);
    // ------------------------------------------------------------------ record state
    reg        twod;                         // lane 0 is MED (2-D)
    reg        fraw;                         // escape only
    reg        c_ntsc, yswap;                // register 2a b2, b3 for this record
    reg        bpar;                         // payload byte parity
    reg        last_coded;
    reg [5:0]  rcnt;                         // records, for the periodic 1-D refresh
    reg [10:0] hrem;                         // lane-0 samples still needed in the ring for 2-D
    wire       two = !(deci && HAS_DECI != 0);               // two lanes (S-Video pairs)
    wire [11:0] nl = {2'b00, raw_pairs};                     // samples per lane
    wire       c_n = (C_SETS == 2) || (C_SETS == 3 && c_ntsc);  // lane 1: NTSC set
    wire       fresh = !last_coded || rcnt == 6'd0;          // a break before this record

    // ------------------------------------------------------------------ pass 1, S0: lane split
    wire       pin   = i_v && i_rdy;        // a payload byte
    wire       lsel = two ? (bpar ^ yswap) : 1'b0;                     // 0 = lane 0
    wire       last0 = left[10:2] == 9'd0 && (two ? left[1:0] != 2'd3 : left[1:0] == 2'd1);             // this lane's last sample
    reg  [4:0] idx0, idx1;                   // entry index in the block, per lane
    reg        h10, h11;                     // half being filled, per lane
    wire [4:0] idx_c = lsel ? idx1 : idx0;
    wire       h1_c  = lsel ? h11 : h10;
    wire       bend0 = idx_c == 5'd31 || last0;

    // ring buffer: lane 0 history
    reg  [9:0] wptr;
    wire [7:0] a0q;
    generate if (HAS_2D != 0) begin : g_ring
        reg  [7:0] ring [0:1023];
        reg  [7:0] q;
        wire [9:0] rra = wptr - lpairs[9:0];
        always @(posedge clk) begin
            if (pin && !lsel) ring[wptr] <= i_d;
            q <= ring[rra];
        end
        assign a0q = q;
    end else begin : g_noring
        assign a0q = 8'd0;
    end endgenerate

    // pipeline registers
    reg        v1, l1, e1, la1;      reg [7:0] x1;  reg [6:0] ad1;
    reg        v2, l2, e2, la2;      reg [7:0] x2, pp2; reg [6:0] ad2;
    reg        v3, l3, e3, la3;      reg [7:0] x3, z3; reg [2:0] k3; reg [6:0] ad3;

    // block descriptors per (lane, half): owned by pass 2, raw, last block (m - 1: 31, or that of
    // the lane's last block)
    reg  [3:0] rdy, braw, blast;
    wire [4:0] mlast = nl[4:0] - 5'd1;

    // ------------------------------------------------------------------ S1: prediction
    reg  [7:0] yx1, yaL;                     // lane 0: previous sample, previous reference
    reg  [7:0] c1, c2, c3, c4;               // lane 1: last four samples
    wire [7:0] a0 = a0q;
    wire       gt  = yx1 > a0;
    wire [7:0] mx  = gt ? yx1 : a0, mn = gt ? a0 : yx1;
    wire [9:0] gr  = {2'b00, yx1} + {2'b00, a0} - {2'b00, yaL};
    wire [7:0] pmed = (yaL >= mx) ? mn : (yaL <= mn) ? mx : gr[7:0];
    // sample 0: x1 = aL (both 128 from the record start), and med(v, a0, v) = a0 = a[0], the spec's
    // prediction for the first sample of a 2-D line; 1-D: 128
    wire [7:0] py  = twod ? pmed : yx1;      // twod is 0 without HAS_2D
    wire signed [8:0] d1 = {1'b0, c1} - 9'sd128, d2 = {1'b0, c2} - 9'sd128,
                      d3 = {1'b0, c3} - 9'sd128, d4 = {1'b0, c4} - 9'sd128;
    // constant weights factored into few adders:
    //   PAL  -6 d1 - 3 d2 + 13 d3 + 4 d4 = 16 d3 + 4 d4 - 3 u,      u = 2 d1 + d2 + d3
    //   NTSC  5 d1 - 9 d2 +  9 d3 + 6 d4 = 4 (d1 + d4) + d1 + 9 t + 2 d4,  t = d3 - d2
    wire signed [13:0] w1 = d1, w2 = d2, w3 = d3, w4 = d4;
    wire signed [13:0] uu = (w1 <<< 1) + w2 + w3;
    wire signed [13:0] tt = w3 - w2;
    wire signed [13:0] spal  = (C_SETS & 1) ? (w3 <<< 4) + (w4 <<< 2) - uu - (uu <<< 1) : 14'sd0;
    wire signed [13:0] sntsc = (C_SETS & 2) ? ((w1 + w4) <<< 2) + w1 + (tt <<< 3) + tt + (w4 <<< 1) : 14'sd0;
    // 128 + floor((s + 8) / 16) = floor((s + 2056) / 16)
    wire signed [13:0] sls   = (c_n ? sntsc : spal) + 14'sd2056;
    wire signed [10:0] pls   = sls >>> 4;
    wire [7:0] pcl = pls < 0 ? 8'd0 : pls > 255 ? 8'd255 : pls[7:0];

    // ------------------------------------------------------------------ S2: residual, k, Rice mean
    reg  [14:0] A0, A1;
    wire [14:0] Ac = l2 ? A1 : A0;
    wire [2:0]  kc = Ac[14] ? 3'd7 : Ac[13] ? 3'd6 : Ac[12] ? 3'd5 : Ac[11] ? 3'd4 :
                     Ac[10] ? 3'd3 : Ac[9]  ? 3'd2 : Ac[8]  ? 3'd1 : 3'd0;
    wire [7:0]  e   = x2 - pp2;
    wire [7:0]  zc  = {e[6:0], 1'b0} ^ {8{e[7]}};
    wire [14:0] An  = Ac - {3'd0, Ac[14:3]} + {3'd0, zc, 4'd0};

    // ------------------------------------------------------------------ S3: code fields, cost
    wire [7:0]  q3   = z3 >> k3;
    wire        esc  = q3 >= 8'd12;
    wire [3:0]  rz3  = esc ? 4'd12 : q3[3:0];
    wire [3:0]  tl3  = esc ? 4'd8 : {1'b0, k3} + 4'd1;
    wire [7:0]  msk  = (8'd1 << k3) - 8'd1;
    wire [7:0]  tail = esc ? z3 : ((z3 & msk) | (8'd1 << k3));
    wire [4:0]  len3 = {1'b0, rz3} + {1'b0, tl3};
    // block cost minus 8 bits per sample (raw exactly when the sum is > 0)
    reg  [9:0]  cost0, cost1;
    wire [9:0]  costc = (l3 ? cost1 : cost0) + {5'd0, len3} - 10'd8;
    wire        rawd  = fraw || (!costc[9] && costc != 10'd0);
    reg  [23:0] bbuf [0:127];
    always @(posedge clk) if (v3) bbuf[ad3] <= {x3, tail, rz3, tl3};

    // ------------------------------------------------------------------ pass 2
    localparam [1:0] P_IDLE = 0, P_FLAG = 1, P_ENT = 2, P_FLUSH = 3;
    reg  [1:0] ps2;
    reg        pl;                           // lane being emitted
    reg        ph0, ph1;                     // next half per lane
    reg  [4:0] j;
    reg  [3:0] rzc;                          // zeros left of the current entry
    reg        efirst;                       // first cycle of an entry
    reg        pdone;                        // the record's bitstream is complete (flushed)
    reg  [23:0] ent;
    wire       phc = pl ? ph1 : ph0;
    wire [1:0] bi  = {pl, phc};
    wire       b_raw = braw[bi], b_last = blast[bi];
    wire [4:0] b_m1 = b_last ? mlast : 5'd31;
    reg  [7:0] pa;                           // packer: partial byte (left-aligned)
    reg  [2:0] pc;                           //         its bit count

    // the field of this cycle
    wire [7:0] ex = ent[23:16], et = ent[15:8];
    wire [3:0] erz = ent[7:4], etl = ent[3:0];
    wire [3:0] rze = efirst ? erz : rzc;
    wire [4:0] fsum = {1'b0, rze} + {1'b0, etl};
    wire       fits = fsum <= 5'd8;
    wire [2:0] fsh = 3'd0 - fsum[2:0];       // 8 - fsum (fsum 1..8)
    reg  [7:0] fv; reg [3:0] fl; reg fdone;
    always @(*) begin
        fv = 8'd0; fl = 4'd0; fdone = 1'b0;
        case (ps2)
        P_FLAG:  begin fv = {b_raw, 7'd0}; fl = 4'd1; end
        P_ENT:   if (b_raw) begin fv = ex; fl = 4'd8; fdone = 1'b1; end
                 else if (fits) begin fv = et << fsh; fl = fsum[3:0]; fdone = 1'b1; end
                 else begin fv = 8'd0; fl = rze[3] ? 4'd8 : rze; end
        P_FLUSH: begin fv = 8'd0; fl = pc == 3'd0 ? 4'd0 : 4'd8 - {1'b0, pc}; end
        default: ;
        endcase
    end
    wire [15:0] ins = {fv, 8'd0} >> pc;
    wire [15:0] t16 = {pa, 8'd0} | ins;
    wire [4:0]  tot = {2'd0, pc} + {1'b0, fl};
    wire        obyte = tot[3];               // a whole byte is ready (tot 8..15)
    wire        go2 = ps2 != P_IDLE;

    // block buffer read: the next entry
    wire        adv = go2 && (ps2 == P_FLAG || (ps2 == P_ENT && fdone && j != b_m1));
    wire [4:0]  jn  = (ps2 == P_FLAG) ? 5'd0 : j + 5'd1;
    always @(posedge clk) if (adv) ent <= bbuf[{bi, jn}];

    // ------------------------------------------------------------------ holds
    wire need0 = (idx0 >= 5'd30 && rdy[{1'b0, ~h10}]) || (idx0 == 5'd0 && rdy[{1'b0, h10}]);
    wire need1 = (idx1 >= 5'd30 && rdy[{1'b1, ~h11}]) || (idx1 == 5'd0 && rdy[{1'b1, h11}]);
    assign i_rdy = !need0 && !(two && need1);

    // ------------------------------------------------------------------ output: lane-set header, bitstream
    reg        ow_en;
    reg  [7:0] ow_data;
    reg  [2:0] hk;                           // header bytes sent (4 = all); they are out before the first block is
    reg  [7:0] lh;
    always @(*)
        case (hk[1:0])
        2'd0: lh = {two ? (c_n ? 4'd5 : 4'd4) : 4'd15, 3'd0, twod};
        2'd1: lh = 8'h20;                    // block code 1 (32 samples), flags 0
        2'd2: lh = nl[7:0];
        default: lh = {3'd3, yswap & two, nl[11:8]};   // lane-set version 3 (interleaved)
        endcase
    assign o_v = ow_en; assign o_d = ow_data;
    assign done = pdone && !ow_en;

    always @(posedge clk) begin
        ow_en <= 1'b0;
        if (clr) begin
            last_coded <= 1'b0; rcnt <= 6'd0; hrem <= 11'h7ff; wptr <= 10'd0;
            v1 <= 1'b0; v2 <= 1'b0; v3 <= 1'b0; rdy <= 4'd0; ps2 <= P_IDLE; pdone <= 1'b0; hk <= 3'd4;
        end else if (start) begin
            rcnt <= rcnt + 6'd1; last_coded <= 1'b0;
            if (fresh) hrem <= lpairs;
            twod <= HAS_2D != 0 && level == 2'd3 && !fresh && hrem == 11'd0 && nl <= {1'b0, lpairs} && !lpairs[10];
            fraw <= level == 2'd1; c_ntsc <= c_ntsc_in; yswap <= yswap_in; bpar <= 1'b0;
            v1 <= 1'b0; v2 <= 1'b0; v3 <= 1'b0; rdy <= 4'd0; ps2 <= P_IDLE; pdone <= 1'b0;
            hk <= cod ? 3'd0 : 3'd4;
            idx0 <= 5'd0; idx1 <= 5'd0; h10 <= 1'b0; h11 <= 1'b0;
            yx1 <= 8'd128; yaL <= 8'd128; c1 <= 8'd128; c2 <= 8'd128; c3 <= 8'd128; c4 <= 8'd128;
            A0 <= 15'd512; A1 <= 15'd512; cost0 <= 10'd0; cost1 <= 10'd0;
            pl <= 1'b0; ph0 <= 1'b0; ph1 <= 1'b0; pa <= 8'd0; pc <= 3'd0;
        end else begin
            if (keep) last_coded <= 1'b1;
            if (!hk[2]) begin ow_en <= 1'b1; ow_data <= lh; hk <= hk + 3'd1; end

            // -------------------------------------------- S0
            v1 <= pin;
            if (pin) begin
                bpar <= ~bpar;
                x1 <= i_d; l1 <= lsel; la1 <= last0; e1 <= bend0;
                ad1 <= {lsel, h1_c, idx_c};
                if (lsel) begin
                    if (bend0) begin idx1 <= 5'd0; h11 <= ~h11; end else idx1 <= idx1 + 5'd1;
                end else begin
                    wptr <= wptr + 10'd1;
                    if (hrem != 11'd0) hrem <= hrem - 11'd1;
                    if (bend0) begin idx0 <= 5'd0; h10 <= ~h10; end else idx0 <= idx0 + 5'd1;
                end
            end

            // -------------------------------------------- S1
            v2 <= v1;
            if (v1) begin
                x2 <= x1; l2 <= l1; e2 <= e1; la2 <= la1; ad2 <= ad1;
                if (l1) begin pp2 <= pcl; c4 <= c3; c3 <= c2; c2 <= c1; c1 <= x1; end
                else    begin pp2 <= py; yx1 <= x1; yaL <= a0; end
            end

            // -------------------------------------------- S2
            v3 <= v2;
            if (v2) begin
                x3 <= x2; z3 <= zc; k3 <= kc; l3 <= l2; e3 <= e2; la3 <= la2; ad3 <= ad2;
                if (l2) A1 <= An; else A0 <= An;
            end

            // -------------------------------------------- S3 (entry written above)
            if (v3) begin
                if (e3) begin
                    if (l3) cost1 <= 10'd0; else cost0 <= 10'd0;
                    rdy[ad3[6:5]] <= 1'b1; braw[ad3[6:5]] <= rawd; blast[ad3[6:5]] <= la3;
                end else begin
                    if (l3) cost1 <= costc; else cost0 <= costc;
                end
            end

            // -------------------------------------------- pass 2
            if (go2) begin
                pa <= obyte ? t16[7:0] : t16[15:8]; pc <= tot[2:0];
                ow_en <= obyte; ow_data <= t16[15:8];
                case (ps2)
                P_FLAG: begin j <= 5'd0; efirst <= 1'b1; ps2 <= P_ENT; end
                P_ENT:
                    if (fdone) begin
                        efirst <= 1'b1;
                        if (j != b_m1) j <= j + 5'd1;
                        else begin                       // block done
                            rdy[bi] <= 1'b0;
                            if (pl) ph1 <= ~ph1; else ph0 <= ~ph0;
                            if (b_last && (pl || !two)) ps2 <= P_FLUSH;   // the record's last block
                            else begin ps2 <= P_IDLE; if (two) pl <= ~pl; end
                        end
                    end else begin
                        efirst <= 1'b0; rzc <= rze - fl;
                    end
                default: begin pdone <= 1'b1; ps2 <= P_IDLE; end   // P_FLUSH
                endcase
            end else if (rdy[bi] && !pdone) ps2 <= P_FLAG;
        end
    end

    // synthesis translate_off
    initial begin v1 = 0; v2 = 0; v3 = 0; rdy = 0; ps2 = 0; ow_en = 0; hk = 4; pdone = 0; end
    always @(posedge clk)
        if (!clr && !hk[2] && go2) $display("ERROR acap_coder: a block before the lane-set header at %0t", $time);
    // synthesis translate_on
endmodule
