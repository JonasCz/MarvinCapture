// acap_diag: LONG-line diagnostics of the acap_diag image (acap.v DIAG = 1; docs/reference/fpga-acap.md#long-line-diagnostics).
// IFCLK domain. Finds out whether a LONG line is a stray LLC edge at the FPGA (and when, and what the
// IFCLK-domain outputs were doing at that moment) or a line the SAA7113 really made longer.
//
// Step detector. The LLC side runs a free 4-bit true Gray counter of its clock edges (acap.v: the state
// is the Gray code, one flip-flop changes per edge, so a runt pulse can only advance it by 0 or 1); here it is
// synchronised and unwrapped into N (LLC edges as seen from IFCLK). IFCLK (the FX2's crystal) is the
// independent time base: one block = B IFCLK cycles = exactly 9 LLC periods (B = 16 at 48 MHz, 10 at
// 30 MHz). Per block A = the sum of N over its B cycles; D = A(k) - A(k-2) - 18 B is the sum over the
// block of (LLC edges in the last 2 B IFCLK cycles - 18). Clean LLC: every term is 18 (17 / 19 only when
// an edge sits on a sampling instant: D within +-3). One extra edge adds +1 to every term for the 2 B
// cycles after it: D runs 16 (1 - f), 16, 16 f, 0 (f = where in the block it came), so it reaches +B
// exactly once whatever f is; a missing edge gives -B. A slow frequency change (a VCR's line rate)
// moves D by 18 B x the relative error over two blocks: nothing. A detection = D crossing +-th (register
// 39, default 3 B / 4: 12 at 48 MHz) from below, for any |D| (a burst of k edges gives k B); its position (N since the period start) is within ~2 blocks
// (18 LLC bytes) of the stray edge. The same edges feed the LLC side's data path, so a detection in the
// active part of a line is the LONG line's cause; one in the blanking makes the period one byte longer
// without a LONG flag.
//
// Per period (between two period starts of the LLC side, = one record) the record gets a 12-byte
// trailer (acap_vprod, record byte 5 b6): the LLC side's counts L (edges EAV to EAV) and S (to the SAV)
// that came through the CDC FIFO, the detections (count, first position, sign, D), and two snapshots of
// the IFCLK-domain outputs over the last two blocks: at the first detection, and (as a control) at the
// period's end; the control has the same window and alignment, so the event / control distributions
// compare directly. Trailer bytes (record payload offset len - 12 ..):
//   0-1  b10:0 L, b14:11 LLC period counter (mod 16), b15 dN b0   2-3  b10:0 S (0x7ff none), b14:11 IFCLK
//        period counter (= the LLC one when both describe this record), b15 I2C (SCL / SDA) edges in
//        the period
//   4    b1:0 + detections (sat 3), b3:2 - detections (sat 3), b4 injector on, b7:5 SDATA_OUT edges in
//        the event window (sat 7)
//   5-6  b10:0 first detection's position (LLC edges since the period start, counted here), b11 its
//        sign (1 = missing edge), b12 an I2C edge (SCL or SDA) in the event window, b15:13 I2C edges
//        (SCL + SDA) in the period (sat 7)
//   7    b5:0 event window: SLWR cycles (0..2B), b7:6 dN b2:1      8  event window: FD bit edges (sat 255)
//   9    D at the first detection (s8, sat)
//   10   b5:0 control window: SLWR cycles, b7:6 dN b4:3   11  control window: FD bit edges. dN = the LLC
//        edges counted here (N) over the IFCLK period, mod 32: the clean relation to L is fixed (sim), so
//        dN - L off that relation means the data path and the counter disagree (a runt pulse seen by
//        one only); dN = L + 1 with no detection is a line the SAA7113 made longer. The control window is the
//        same two-block window taken at a pseudo-random position in the period (LFSR, 0..1663 LLC
//        edges after its start; the last window before the end if the period was shorter), so the
//        event / control distributions compare directly (at the period's end SLWR is idle by
//        construction: the record is written into the FIFO after its line ends).
//
// Trace: a 2^TAW x 18 ring of every IFCLK cycle (b5:0 N[5:0], b9:6 FD bit edges, b10 SLWR, b11
// FIFOADR1, b12 SDATA_OUT, b13 SCL, b14 SDA, b15 the period-start toggle, b16 detection, b17 injector); armed by register 3a b0, it triggers on a
// detection (3a b3:2 mask: + / -) or by hand (3a b1), runs on for half the ring and freezes. Read it
// over I2C at 80-ff after the stream (page in 3b: 32 entries x 4 bytes per page). Detections trigger only
// while the streams are on (the detector runs with them off too, and a stray edge before the start
// would freeze the ring early); the manual trigger always.
//
// FD injector (register 3c): the pin stage in acap.v drives FD with an XOR pattern in every cycle in
// which SLWR is low (the FX2 takes FD only with SLWR), so the FD bus can be made a maximal aggressor
// while capturing normally: b0 on, b2:1 0 all 8 bits each cycle, 1 all 8 bits every 2nd cycle,
// 2 only FD0 (pad 7, the FD pad nearest LLC / IFCLK), 3 only FD7 (pad 144, the farthest).
module acap_diag #(
    parameter integer IFCLK_HZ = 48000000,  // 48 or 30 MHz: B = IFCLK_HZ / 3 MHz (9 LLC periods per block)
    parameter integer TAW = 9               // trace: 2^TAW entries (9 = 512 x 18 = 2 M4K)
) (
    input  wire        clk,                 // IFCLK
    input  wire        rst,                 // power-on
    input  wire        on,                  // streams on (registered)
    input  wire [3:0]  llc_gray,            // LLC side: free-running edge counter, Gray (async)
    input  wire        pst_tog,             // LLC side: toggles at each period start (async)
    input  wire        par_we,              // acap_vprod: a parameter word of the open record (L / S)
    input  wire [15:0] par_w,
    input  wire [7:0]  fd_pin,              // the pin stage (acap.v)
    input  wire        fd_oe_pin,
    input  wire        slwr_pin,
    input  wire        fa1_pin,
    input  wire        sdo_pad,             // AC-link outputs (BIT_CLK domain, gated) and SDA, async
    input  wire        scl_pad,             // I2C SCL (pad 142, an input only) and SDA (143), async
    input  wire        sda_pad,
    input  wire        wr,                  // image register writes (36-3c used here)
    input  wire [7:0]  waddr,
    input  wire [7:0]  wdata,
    input  wire [7:0]  ptr,                 // read pointer (36-3c, 80-ff)
    output reg  [7:0]  rd,
    output wire        inj_on,
    output wire [7:0]  inj_mask,
    input  wire [3:0]  t_idx,               // trailer byte index (acap_vprod)
    input  wire        t_busy,              // acap_vprod is writing a trailer: the l_ latches hold
    output reg  [7:0]  t_byte
);
    localparam integer B  = IFCLK_HZ / 3000000;
    localparam [11:0]  C2 = B * 18;
    localparam [6:0]   TH0 = (3 * B + 2) / 4;      // 12 at 48 MHz, 8 at 30 (a whole edge reaches B)
    localparam integer PW = TAW - 5;        // trace page bits (32 entries per page)

    // ------------------------------------------------------------ synchronisers
    reg [3:0] g1, g2, gbp;
    reg [2:0] ps, sd, so, sc;
    always @(posedge clk) begin
        g1 <= llc_gray; g2 <= g1;
        ps <= {ps[1:0], pst_tog};
        sd <= {sd[1:0], sda_pad};
        so <= {so[1:0], sdo_pad};
        sc <= {sc[1:0], scl_pad};
    end
    wire [3:0] gb = {g2[3], g2[3] ^ g2[2], g2[3] ^ g2[2] ^ g2[1], g2[3] ^ g2[2] ^ g2[1] ^ g2[0]};
    wire ps_ev = ps[2] != ps[1];
    wire sd_e  = sd[2] != sd[1];
    wire so_e  = so[2] != so[1];
    wire sc_e  = sc[2] != sc[1];
    wire i2c_e = sd_e || sc_e;              // an I2C edge (SCL or SDA)

    // ------------------------------------------------------------ N and the step detector
    reg [11:0] N, A, A1, A2;
    reg [4:0]  bk;
    reg        hp_d, hn_d;
    reg [6:0]  th;
    always @(posedge clk) begin gbp <= gb; N <= N + {8'd0, gb - gbp}; end
    wire        bend = bk == B - 1;
    wire [11:0] Ak   = A + N;
    wire [11:0] D    = Ak - A2 - C2;               // two's complement, |D| small
    wire [11:0] Dn   = 12'd0 - D;
    // |D| >= th for any |D| (a burst of several edges, or a jump of the synchronised count, gives |D|
    // up to 15 B: it must count too, review 2026-12-19); D8 saturates for the trailer
    wire        ge_p = !D[11] && (D[10:7] != 4'd0 || D[6:0] >= th);
    wire        ge_n =  D[11] && (Dn[10:7] != 4'd0 || Dn[6:0] >= th);
    wire        ev_p = bend && ge_p && !hp_d;
    wire        ev_n = bend && ge_n && !hn_d;
    wire        ev   = ev_p || ev_n;
    wire [7:0]  D8   = (!D[11] && D[10:7] != 4'd0) ? 8'h7f : (D[11] && D[10:7] != 4'hf) ? 8'h80 : D[7:0];
    always @(posedge clk) begin
        if (bend) begin bk <= 5'd0; A <= 12'd0; A1 <= Ak; A2 <= A1; hp_d <= ge_p; hn_d <= ge_n; end
        else begin bk <= bk + 5'd1; A <= Ak; end
    end

    // ------------------------------------------------------------ IFCLK-domain activity per block
    reg [7:0] fd_p;
    reg       oe_p;
    always @(posedge clk) begin fd_p <= fd_pin; oe_p <= fd_oe_pin; end
    wire [7:0] fx = (fd_oe_pin && oe_p) ? fd_pin ^ fd_p : 8'd0;
    wire [3:0] fde = {3'd0, fx[0]} + {3'd0, fx[1]} + {3'd0, fx[2]} + {3'd0, fx[3]} +
                     {3'd0, fx[4]} + {3'd0, fx[5]} + {3'd0, fx[6]} + {3'd0, fx[7]};
    reg [4:0] b_sl, p_sl;                          // SLWR cycles: this block / the previous one
    reg [7:0] b_fe, p_fe;                          // FD bit edges
    reg [2:0] b_so, p_so;                          // SDATA_OUT edges (sat 7)
    reg       b_sd, p_sd;                          // an SDA edge
    wire [4:0] nb_sl = b_sl + {4'd0, slwr_pin};
    wire [8:0] nb_fe0 = {1'b0, b_fe} + {5'd0, fde};
    wire [7:0] nb_fe = nb_fe0[8] ? 8'hff : nb_fe0[7:0];
    wire [2:0] nb_so = (so_e && b_so != 3'd7) ? b_so + 3'd1 : b_so;
    wire       nb_sd = b_sd || i2c_e;
    // window = the previous block + this one (at a block end: the last 2 B cycles)
    wire [5:0] w_sl = {1'b0, p_sl} + {1'b0, nb_sl};
    wire [8:0] w_fe0 = {1'b0, p_fe} + {1'b0, nb_fe};
    wire [7:0] w_fe = w_fe0[8] ? 8'hff : w_fe0[7:0];
    wire [3:0] w_so0 = {1'b0, p_so} + {1'b0, nb_so};
    wire [2:0] w_so = w_so0[3] ? 3'd7 : w_so0[2:0];
    wire       w_sd = p_sd || nb_sd;
    reg [5:0]  r_wsl;                              // the window at the last block end (control)
    reg [7:0]  r_wfe;
    always @(posedge clk) begin
        if (bend) begin
            b_sl <= 5'd0; b_fe <= 8'd0; b_so <= 3'd0; b_sd <= 1'b0;
            p_sl <= nb_sl; p_fe <= nb_fe; p_so <= nb_so; p_sd <= nb_sd;
            r_wsl <= w_sl; r_wfe <= w_fe;
        end else begin
            b_sl <= nb_sl; b_fe <= nb_fe; b_so <= nb_so; b_sd <= nb_sd;
        end
    end

    // ------------------------------------------------------------ registers
    reg        inj, frz, trg, arm, man;
    reg [1:0]  pat, tmask;
    reg [PW-1:0] page;
    reg [15:0] tot_p;
    reg [7:0]  tot_n;
    reg        on_d, cyc;
    always @(posedge clk) begin
        arm <= 1'b0; man <= 1'b0;
        if (rst) begin
            th <= TH0; inj <= 1'b0; pat <= 2'd0; tmask <= 2'b11; page <= 0;
        end else if (wr) begin
            case (waddr)
            8'h39: th <= wdata[6:0];
            8'h3a: begin arm <= wdata[0]; man <= wdata[1]; tmask <= wdata[3:2]; end
            8'h3b: page <= wdata[PW-1:0];
            8'h3c: begin inj <= wdata[0]; pat <= wdata[2:1]; end
            default: ;
            endcase
        end
        on_d <= on; cyc <= !cyc;
        // detection totals (36-38): while streams are on; cleared at the stream start and by an arm
        if (rst || arm || (on && !on_d)) begin tot_p <= 16'd0; tot_n <= 8'd0; end
        else if (on) begin                // this stream only (kept after it for the host)
            if (ev_p && tot_p != 16'hffff) tot_p <= tot_p + 16'd1;
            if (ev_n && tot_n != 8'hff) tot_n <= tot_n + 8'd1;
        end
    end
    assign inj_on = inj;
    assign inj_mask = pat == 2'd0 ? 8'hff : pat == 2'd1 ? {8{cyc}} : pat == 2'd2 ? 8'h01 : 8'h80;

    // ------------------------------------------------------------ per period
    reg [3:0]  iseq;
    reg [11:0] Nps;                               // N at the period start
    // this period (live) and the last finished one (l_: the trailer)
    reg [1:0]  c_p, c_n, l_cp, l_cn;
    reg        e_have, e_sign, e_sd, l_sign, l_esd;
    reg [10:0] e_pos, l_pos;
    reg [5:0]  e_sl, l_esl;
    reg [7:0]  e_fe, e_d, l_efe, l_d;
    reg [2:0]  e_so, l_eso;
    reg        p_inj, l_inj;
    reg [2:0]  p_i2c, l_i2c;                      // I2C edges (SCL + SDA) in the period, sat 7
    // control window: taken at the first block end after a pseudo-random position in the period
    // (an LFSR per period, 0..1663 LLC edges), not at the period's end: the record of a line is
    // written into the FIFO right after its end, so SLWR activity is correlated with the line phase
    reg [10:0] lfsr;
    reg        c_done;
    reg [5:0]  c_sl;
    reg [7:0]  c_fe;
    wire [10:0] c_at = {1'b0, lfsr[9:0]} + (lfsr[10] ? 11'd640 : 11'd0);
    reg [3:0]  l_iseq;
    reg [5:0]  l_csl;
    reg [7:0]  l_cfe;
    reg [10:0] l_L, l_S;
    reg [3:0]  l_lseq;
    // A period start is taken over (ps_go: the live values into the l_ latches, the counts cleared)
    // when acap_vprod is not in the middle of a trailer (t_busy, <= 12 + a few cycles): otherwise a
    // trailer could be torn (its first bytes from one period, the rest from the next). N is taken at
    // the real start (Nps_nx), so the positions and the period's N delta stay exact; a detection in
    // the deferred cycles still counts to the old period (its position then >= the period's length).
    reg        ps_pend;
    reg [11:0] Nps_nx;                            // N at the (real) start of the next period
    reg [4:0]  l_dn;                              // N delta of the period (LLC edges seen here), mod 32
    wire       ps_go = (ps_ev || ps_pend) && !t_busy;
    wire [11:0] pos12 = N - Nps;
    wire [11:0] dn12 = (ps_ev ? N : Nps_nx) - Nps;
    always @(posedge clk) begin
        if (rst) lfsr <= 11'h5a5;           // any non-zero start
        if (!on) begin
            iseq <= 4'd0; c_p <= 2'd0; c_n <= 2'd0; e_have <= 1'b0; p_i2c <= 3'd0; p_inj <= 1'b0; Nps <= N;
            c_done <= 1'b0; ps_pend <= 1'b0; Nps_nx <= N;
        end else begin
            if (ps_ev) Nps_nx <= N;
            ps_pend <= (ps_ev || ps_pend) && t_busy;
            if (ps_go) begin
                l_cp <= c_p; l_cn <= c_n; l_sign <= e_sign; l_esd <= e_sd; l_esl <= e_sl; l_efe <= e_fe;
                l_eso <= e_so; l_d <= e_d; l_pos <= e_have ? e_pos : 11'h7ff;
                l_i2c <= p_i2c; l_inj <= p_inj; l_iseq <= iseq; iseq <= iseq + 4'd1;
                l_csl <= c_done ? c_sl : r_wsl; l_cfe <= c_done ? c_fe : r_wfe;
                l_dn <= dn12[4:0]; Nps <= ps_ev ? N : Nps_nx;
                if (!rst) lfsr <= {lfsr[9:0], lfsr[10] ^ lfsr[8]};
                c_done <= 1'b0;
            end else if (bend && !c_done && !ps_pend && pos12[10:0] >= c_at) begin
                c_sl <= w_sl; c_fe <= w_fe; c_done <= 1'b1;
            end
            // counts: a detection in the cycle of a period start belongs to the new period
            c_p <= (ps_go ? 2'd0 : c_p) + {1'b0, ev_p && (ps_go || c_p != 2'd3)};
            c_n <= (ps_go ? 2'd0 : c_n) + {1'b0, ev_n && (ps_go || c_n != 2'd3)};
            p_i2c <= (ps_go ? 3'd0 : p_i2c) + {2'd0, i2c_e && (ps_go || p_i2c != 3'd7)};
            p_inj <= (!ps_go && p_inj) || (inj && fd_oe_pin);
            if (ev && (ps_go || !e_have)) begin
                e_have <= 1'b1; e_sign <= ev_n; e_pos <= ps_go ? (ps_ev ? 11'd0 : pos12[10:0] - dn12[10:0]) : pos12[10:0];
                e_sl <= w_sl; e_fe <= w_fe; e_so <= w_so; e_sd <= w_sd; e_d <= D8;
            end else if (ps_go)
                e_have <= 1'b0;
        end
        if (par_we) begin
            if (!par_w[15]) begin l_L <= par_w[10:0]; l_lseq <= par_w[14:11]; end
            else l_S <= par_w[10:0];
        end
    end

    always @(*) begin
        case (t_idx)
        4'd0:  t_byte = l_L[7:0];
        4'd1:  t_byte = {l_dn[0], l_lseq, l_L[10:8]};
        4'd2:  t_byte = l_S[7:0];
        4'd3:  t_byte = {l_i2c != 3'd0, l_iseq, l_S[10:8]};
        4'd4:  t_byte = {l_eso, l_inj, l_cn, l_cp};
        4'd5:  t_byte = l_pos[7:0];
        4'd6:  t_byte = {l_i2c, l_esd, l_sign, l_pos[10:8]};
        4'd7:  t_byte = {l_dn[2:1], l_esl};
        4'd8:  t_byte = l_efe;
        4'd9:  t_byte = l_d;
        4'd10: t_byte = {l_dn[4:3], l_csl};
        default: t_byte = l_cfe;
        endcase
    end

    // ------------------------------------------------------------ trace ring
    reg [17:0] mem [0:(1 << TAW) - 1];
    reg [17:0] rq;
    reg [TAW-1:0] wa;
    reg [TAW-2:0] post;
    wire [17:0] wd = {inj && fd_oe_pin, ev, ps[2], sd[2], sc[2], so[2], fa1_pin, slwr_pin, fde, N[5:0]};
    always @(posedge clk) begin
        if (!frz) begin mem[wa] <= wd; wa <= wa + 1'b1; end
        if (rst || arm) begin trg <= 1'b0; frz <= 1'b0; end
        else if (!trg) begin
            if ((on && ((ev_p && tmask[0]) || (ev_n && tmask[1]))) || man) begin trg <= 1'b1; post <= {(TAW-1){1'b1}}; end
        end else if (!frz) begin
            if (post == 0) frz <= 1'b1; else post <= post - 1'b1;
        end
        rq <= mem[{page, ptr[6:2]}];
    end

    always @(*) begin
        if (ptr[7])
            rd = ptr[1:0] == 2'd0 ? rq[7:0] : ptr[1:0] == 2'd1 ? rq[15:8] : ptr[1:0] == 2'd2 ? {6'd0, rq[17:16]} : 8'd0;
        else case (ptr[3:0])
            4'h6: rd = tot_p[7:0];
            4'h7: rd = tot_p[15:8];
            4'h8: rd = tot_n;
            4'h9: rd = {1'b0, th};
            4'ha: rd = {4'd0, tmask, frz, trg};
            4'hb: rd = wa[7:0];
            4'hc: rd = {wa[TAW-1:8], {(13 - TAW){1'b0}}, pat, inj};
            default: rd = 8'd0;
        endcase
    end

    // synthesis translate_off
    initial begin
        g1 = 0; g2 = 0; gbp = 0; ps = 0; sd = 0; so = 0; sc = 0; lfsr = 11'h5a5; c_done = 0; c_sl = 0; c_fe = 0; N = 0; A = 0; A1 = 0; A2 = 0; bk = 0;
        hp_d = 0; hn_d = 0; fd_p = 0; oe_p = 0; b_sl = 0; p_sl = 0; b_fe = 0; p_fe = 0; b_so = 0; p_so = 0;
        b_sd = 0; p_sd = 0; r_wsl = 0; r_wfe = 0; wa = 0; post = 0; trg = 0; frz = 0; on_d = 0; cyc = 0;
        iseq = 0; Nps = 0; c_p = 0; c_n = 0; e_have = 0; p_i2c = 0; p_inj = 0; arm = 0; man = 0;
        l_cp = 0; l_cn = 0; l_sign = 0; l_esd = 0; l_esl = 0; l_efe = 0; l_eso = 0; l_d = 0; l_pos = 11'h7ff;
        l_i2c = 0; l_inj = 0; l_iseq = 0; l_dn = 0; ps_pend = 0; Nps_nx = 0; l_csl = 0; l_cfe = 0; l_L = 0; l_S = 0; l_lseq = 0;
        e_sign = 0; e_sd = 0; e_pos = 0; e_sl = 0; e_fe = 0; e_d = 0; e_so = 0;
    end
    // synthesis translate_on
endmodule
