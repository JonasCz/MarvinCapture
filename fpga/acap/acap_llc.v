// acap_llc: the LLC side of acap, format version 2 (docs/reference/fpga-acap.md#what-it-does, #record-format, #design).
// BT.656 parser or raw sampler, cutting the LLC time line into line periods and writing 18-bit
// words into the clock-crossing FIFO (afifo):
//
//   [17:16] 00 data pair (b15:8 first byte, b7:0 second)    01 single data byte (b7:0)
//           10 control: b15:8 code, b7:0 argument           11 parameter (16 bits)
//   codes:  1 BND  a line period starts. arg b0 F, b1 V, b2 PROT (its EAV), b3 SYNTH (made by the
//                  timer: no EAV), b4 FSTART (F changed), b5 RESYNC (first EAV after synthetic
//                  lines), b6 line number known, b7 RAW. BT.656: one parameter follows: the line
//                  number (b10:0). Raw: no parameter; b2 then means "data of the previous period
//                  lost" (LOST), b3 "the slip guard skipped a byte in the previous period" (SLIP).
//           2 END  (BT.656) the flags of the period that ends: b2 NOEAV, b3 PROT, b4 FVCHG, b6 LOST
//   DIAG = 1 (acap_diag, BT.656): two parameter words follow END, before the BND, for the period that
//           ends (acap_diag.v): b15 0: b14:11 period counter (mod 16), b10:0 L = LLC edges from the
//           previous period start to this one (EAV to EAV: 1728 PAL); b15 1: b10:0 S = edges from the
//           period start to its first SAV (0x7ff: none). pst_tog toggles at each period start.
//
// BT.656: a period starts at an EAV, or after line_pairs + 32 pairs without one (synthetic line);
// data = the bytes between the period's SAV and the next EAV (a second SAV or the timer ends them:
// NOEAV). Raw: a period is raw_pairs pairs, counted from the stream start (the BND goes into the free
// cycle before the period's first data word). Data uses at most every other cycle; control words go
// out in the cycles without data. Data is written only while the FIFO has room for 8 more words;
// when data finds no room the period's data ends (LOST), and data starts again only in a period that
// begins with the FIFO below a quarter.
//
// Slip guard (SLIP = 1, araw; raw mode with both bytes; cheap defence against a remaining LLC glitch on the direct clock, and behind PLL1 in araw_pll; acap.v): the
// sync tip (24 bytes in a row below 0x30 in one lane of the pair: Y; chroma alternates around 0x80 and
// never stays low that long) fixes which lane is Y. A tip in the other lane on two lines in a row means
// the pairing slipped by a byte (an extra or missing LLC edge): the next first byte of a pair (not a
// period's first) is skipped, so the pairs are Y/C as before (after an extra edge the time base is
// exact again; after a missing one it is one pair short); the BND after the period carries SLIP (b3:
// raw line flag b3 of that record). The lane found first is kept; which lane is Y stays the host's
// business (register 2a b3).
module acap_llc #(
    parameter integer CDC_AW  = 8,
    parameter integer HAS_656 = 1,         // 0: raw only (araw): the BT.656 parser synthesises away
    parameter integer HAS_GEN = 1,
    parameter integer SLIP    = 0,         // the raw slip guard (araw)
    parameter integer DIAG    = 0          // acap_diag: L / S words per period, pst_tog (BT.656 only)
) (
    input  wire        clk,
    input  wire        arst,           // async: streams off, or the LLC clock (PLL) not locked
    input  wire        arst0,          // async: streams off (clears fmax at the stream start only)
    input  wire [7:0]  vpo,            // from the IOE input register
    input  wire        m_raw,          // quasi-static (synchronised here)
    input  wire        m_test,
    input  wire        m_ntsc,
    input  wire        m_deci,
    input  wire        m_keep2,
    input  wire [10:0] line_pairs,     // quasi-static
    input  wire [9:0]  raw_pairs,      // quasi-static, even
    // FIFO write port
    output reg         w_en,
    output reg  [17:0] w_data,
    input  wire [CDC_AW:0] w_used,
    input  wire        w_rst,
    output wire        alive,           // LLC / 8 (for the "LLC running" detector)
    output reg  [7:0]  fmax,            // highest FIFO fill (words, 255 = 255 or more) since the
                                        // stream started: kept while streams are off, so the host
                                        // reads it after the stream (register 34)
    output reg         pst_tog          // DIAG: toggles at each period start (BT.656)
);
    localparam integer DEPTH = 1 << CDC_AW;

    reg [1:0] rs;
    always @(posedge clk or posedge arst)
        if (arst) rs <= 2'b11; else rs <= {rs[0], 1'b0};
    wire rst = rs[1] || w_rst;

    reg [4:0]  ms1, ms2;
    reg [10:0] lp1, lp2;
    reg [9:0]  rp1, rp2;
    always @(posedge clk) begin
        ms1 <= {m_keep2, m_deci, m_ntsc, m_test, m_raw}; ms2 <= ms1;
        lp1 <= line_pairs; lp2 <= lp1;
        rp1 <= raw_pairs;  rp2 <= rp1;
    end
    // constants where the build has no choice (a synchronised constant would power up 0 and keep
    // the other path's logic)
    wire raw = HAS_656 == 0 ? 1'b1 : ms2[0], test = HAS_GEN != 0 && ms2[1], ntsc = ms2[2],
         deci = ms2[3], keep2 = ms2[4];

    wire [7:0] gq;
    acap_gen656 u_gen (.clk(clk), .rst(rst || !test), .ntsc(ntsc), .q(gq));
    wire [7:0] b_in = test ? gq : vpo;

    reg [8:0] bc;                           // byte counter: bc[0] = byte of the pair
    wire      g_skip;                       // slip guard: drop this byte (bc stays: the next one takes its place)
    always @(posedge clk) if (rst) bc <= 9'd0; else if (!g_skip) bc <= bc + 9'd1;
    // "LLC running" (register 30 b3): a free-running divider, not reset with the streams (bc is held
    // in reset while streams are off, so the bit read 0 then; hardware 2026-12-18). LLC / 8: each
    // level lasts 148 ns, long enough for the 2-FF synchroniser at 48 MHz.
    reg [2:0] lc;
    always @(posedge clk) lc <= lc + 3'd1;
    assign alive = lc[2];

    // diagnostics (hardware 2026-12-18: LOST / SHORT records with the coder on; in simulation the
    // FIFO never holds more than ~35 of 256 words at 48 MHz IFCLK): cleared in the last reset cycle
    reg [1:0] rs0;
    always @(posedge clk or posedge arst0)
        if (arst0) rs0 <= 2'b11; else rs0 <= {rs0[0], 1'b0};
    reg rs_d;
    always @(posedge clk) begin
        rs_d <= rs0[1];
        if (rs_d && !rs0[1]) fmax <= 8'd0;
        else if (!rs[1] && (w_used[CDC_AW:8] != 0 ? 8'hff : w_used[7:0]) > fmax)
            fmax <= w_used[CDC_AW:8] != 0 ? 8'hff : w_used[7:0];
    end

    wire room_data = w_used < DEPTH - 8;
    wire room_ctl  = w_used < DEPTH - 1;
    wire below_q   = w_used < DEPTH / 4;

    // ------------------------------------------------------------ BT.656 parser
    reg [7:0] h0, h1, h2, h3, h4;
    reg       a0, a1, a2, a3, a4;           // tag: byte is line data
    reg       act;                          // data of this period flowing
    wire      code = (h3 == 8'hff) && (h2 == 8'h00) && (h1 == 8'h00) && !raw;
    wire      cf = h0[6], cv = h0[5], chh = h0[4];
    wire      prot_ok = h0[7] && (h0[3] == (cv ^ chh)) && (h0[2] == (cf ^ chh)) &&
                        (h0[1] == (cf ^ cv)) && (h0[0] == (cf ^ cv ^ chh));
    wire      eav = code && chh;
    wire      sav = code && !chh;

    reg [10:0] lcnt;                        // line in field
    reg        lknown, fknown, fprev, synth_run;
    reg [1:0]  synth_n;                     // synthetic lines in a row (saturating)
    reg        e_f, e_v, e_prot;            // this period's EAV
    reg        had_sav, l_prot, l_fvc, l_lost, l_noeav, skipping;
    reg [10:0] pt;                          // pairs since the period started
    reg        pf_have;
    reg [7:0]  pf_b;

    // line timer (BT.656): no EAV for line_pairs + 32 pairs
    wire       pair_end = bc[0];
    wire       tmo = !raw && pair_end && (pt == lp2 + 11'd31);

    // sequencer: END, BND, line number
    localparam Q_IDLE = 3'd0, Q_W1 = 3'd1, Q_FL = 3'd2, Q_END = 3'd3, Q_BND = 3'd4, Q_P = 3'd5,
               Q_DL = 3'd6, Q_DS = 3'd7;   // DIAG: the L and S words between END and BND
    reg [2:0]  q;
    reg [7:0]  e_flags, b_arg;
    reg [10:0] b_no;
    // DIAG: LLC edges since the period start, at its SAV; latched at the next period start
    reg [10:0] dbc, dsav, dl_L, dl_S;
    reg [3:0]  dseq, dl_seq;

    // raw
    reg [9:0]  rcnt;                        // pair in the period
    reg        r_have, r_lost, r_bnd, r_plost;  // r_bnd: a BND that could not go out at once
    reg        r_slip, r_pslip;             // slip guard: a byte skipped in this / the previous period
    reg [7:0]  r_b;
    wire       r_first = !bc[0] && rcnt == 10'd0;   // first byte of a period's first pair

    // data word of this cycle
    reg        d_push;
    reg [17:0] d_word;
    wire       out_b = a4;
    wire       r_keep = deci ? (bc[0] == keep2) : 1'b1;
    always @(*) begin
        d_push = 1'b0; d_word = 18'd0;
        if (!raw) begin
            if (out_b && pf_have && !l_lost && room_data) begin d_push = 1'b1; d_word = {2'b00, pf_b, h4}; end
        end else if (!r_lost && r_have && r_keep && (deci || bc[0]) && room_data && !r_bnd) begin
            d_push = 1'b1; d_word = {2'b00, r_b, b_in};
        end
    end
    wire d_fail = !raw ? (out_b && pf_have && !l_lost && !room_data)
                       : (!r_lost && r_have && r_keep && (deci || bc[0]) && (!room_data || r_bnd));

    // control word of this cycle
    reg        c_push;
    reg [17:0] c_word;
    always @(*) begin
        c_push = 1'b0; c_word = 18'd0;
        if (raw) begin
            if (r_first || r_bnd) begin
                c_push = 1'b1; c_word = {2'b10, 8'd1, 1'b1, 3'd0, r_first ? r_slip : r_pslip, r_first ? r_lost : r_plost, 2'b00};
            end
        end else case (q)
        Q_FL:  if (pf_have) begin c_push = 1'b1; c_word = {2'b01, 8'h00, pf_b}; end
        Q_END: begin c_push = 1'b1; c_word = {2'b10, 8'd2, e_flags}; end
        Q_DL:  begin c_push = 1'b1; c_word = {2'b11, 1'b0, dl_seq, dl_L}; end
        Q_DS:  begin c_push = 1'b1; c_word = {2'b11, 1'b1, 4'd0, dl_S}; end
        Q_BND: begin c_push = 1'b1; c_word = {2'b10, 8'd1, b_arg}; end
        Q_P:   begin c_push = 1'b1; c_word = {2'b11, 5'd0, b_no}; end
        default: ;
        endcase
    end
    wire c_go = c_push && !d_push && room_ctl;

    always @(posedge clk) begin
        w_en <= 1'b0;                        // nothing from a reset cycle (no ghost word at the release)
        if (rst) ;
        else if (d_push) begin w_en <= 1'b1; w_data <= d_word; end
        else if (c_go) begin w_en <= 1'b1; w_data <= c_word; end
    end

    // a period boundary (BT.656): an EAV, or the timer
    wire bnd = eav || tmo;

    always @(posedge clk) begin
        if (rst) begin
            h0 <= 8'h80; h1 <= 8'h80; h2 <= 8'h80; h3 <= 8'h80; h4 <= 8'h80;
            a0 <= 1'b0; a1 <= 1'b0; a2 <= 1'b0; a3 <= 1'b0; a4 <= 1'b0; act <= 1'b0;
            lcnt <= 11'd0; lknown <= 1'b0; fknown <= 1'b0; synth_run <= 1'b0; synth_n <= 2'd0;
            e_f <= 1'b0; e_v <= 1'b0; e_prot <= 1'b0; had_sav <= 1'b1; skipping <= 1'b0;
            l_prot <= 1'b0; l_fvc <= 1'b0; l_lost <= 1'b0; l_noeav <= 1'b0;
            pf_have <= 1'b0; pt <= 11'd0; q <= Q_IDLE;
            rcnt <= 10'd0; r_have <= 1'b0; r_lost <= 1'b0; r_bnd <= 1'b0; r_slip <= 1'b0;
        end else if (!raw) begin
            // ---------------- BT.656
            h0 <= b_in; h1 <= h0; h2 <= h1; h3 <= h2; h4 <= h3;
            a1 <= a0 && !bnd && !sav;
            a2 <= a1 && !bnd && !sav;
            a3 <= a2 && !bnd && !sav;
            a4 <= a3 && !bnd && !sav;
            if (pair_end) pt <= pt + 11'd1;
            // pair former (h4 / a4 = the data byte leaving the delay line)
            if (out_b) begin
                if (d_fail) l_lost <= 1'b1;
                if (!l_lost && !d_fail) begin
                    if (pf_have) pf_have <= 1'b0; else begin pf_have <= 1'b1; pf_b <= h4; end
                end
            end
            if (q == Q_FL && c_go) pf_have <= 1'b0;
            if (bnd && q == Q_IDLE) begin
                // the period that ends: its flags; the new one: F/V, number, flags
                e_flags <= {1'b0, l_lost || (skipping && !had_sav), 1'b0, l_fvc, l_prot, l_noeav || (act && tmo), 2'b00};
                a0 <= 1'b0; act <= 1'b0; pt <= 11'd0; had_sav <= 1'b0; l_lost <= 1'b0; l_noeav <= 1'b0;
                if (l_lost) skipping <= 1'b1;
                if (eav) begin
                    e_f <= cf; e_v <= cv; e_prot <= !prot_ok; l_prot <= !prot_ok; l_fvc <= 1'b0;
                    synth_run <= 1'b0;
                    synth_n <= 2'd0;
                    if (synth_run && synth_n[1]) begin
                        // the first EAV after 2+ synthetic lines: line numbers unknown until the next F
                        // change (one synthetic line just stands in for one missed EAV: counting goes on)
                        lknown <= 1'b0;
                        b_no <= 11'h7ff;
                        b_arg <= {1'b0, 1'b0, 1'b1, 1'b0, 1'b0, !prot_ok, cv, cf};
                    end else if (prot_ok && fknown && cf != fprev) begin
                        lcnt <= 11'd0; lknown <= 1'b1;
                        b_no <= 11'd0;
                        b_arg <= {1'b0, 1'b1, synth_run, 1'b1, 1'b0, !prot_ok, cv, cf};
                    end else begin
                        if (lcnt != 11'h7fe) lcnt <= lcnt + 11'd1;
                        b_no <= lknown ? lcnt + 11'd1 : 11'h7ff;
                        b_arg <= {1'b0, lknown, synth_run, 1'b0, 1'b0, !prot_ok, cv, cf};
                    end
                    if (prot_ok) begin fprev <= cf; fknown <= 1'b1; end
                end else begin
                    // synthetic line: F/V as before, the count goes on
                    synth_run <= 1'b1; l_prot <= 1'b0; l_fvc <= 1'b0;
                    if (synth_n != 2'd3) synth_n <= synth_n + 2'd1;
                    if (lcnt != 11'h7fe) lcnt <= lcnt + 11'd1;
                    b_no <= lknown ? lcnt + 11'd1 : 11'h7ff;
                    b_arg <= {1'b0, lknown, 1'b0, 1'b0, 1'b1, 1'b0, e_v, e_f};
                end
                q <= Q_W1;
            end else if (sav) begin
                if (act) begin
                    // a second SAV in the period (EAV missing): the data ends here
                    act <= 1'b0; a0 <= 1'b0; l_noeav <= 1'b1;
                end else if (!had_sav && !(skipping && !below_q)) begin
                    act <= 1'b1; a0 <= 1'b1; had_sav <= 1'b1; skipping <= 1'b0;
                    l_prot <= l_prot || !prot_ok;
                    l_fvc <= (cf != e_f) || (cv != e_v);
                end else begin
                    a0 <= 1'b0; had_sav <= 1'b1;
                end
            end else
                a0 <= act;
            case (q)
            Q_W1:  q <= Q_FL;
            Q_FL:  if (!pf_have || c_go) q <= Q_END;
            Q_END: if (c_go) q <= DIAG != 0 ? Q_DL : Q_BND;
            Q_DL:  if (c_go) q <= Q_DS;
            Q_DS:  if (c_go) q <= Q_BND;
            Q_BND: if (c_go) q <= Q_P;
            Q_P:   if (c_go) q <= Q_IDLE;
            default: ;                       // Q_IDLE (a boundary above may have started the sequence)
            endcase
        end else begin
            // ---------------- raw: periods of raw_pairs pairs
            if (bc[0]) rcnt <= (rcnt == rp2 - 10'd1) ? 10'd0 : rcnt + 10'd1;
            if (r_first) begin
                // a period starts; its BND goes out in this (data-free) cycle
                if (!c_go) begin r_bnd <= 1'b1; r_plost <= r_lost; r_pslip <= r_slip; end
                r_slip <= g_skip;
                r_lost <= r_lost && !below_q;        // after a loss, data again once the FIFO drained
            end else if (r_bnd && c_go)
                r_bnd <= 1'b0;
            if (d_fail) r_lost <= 1'b1;
            if (g_skip) r_slip <= 1'b1;
            if (d_push) r_have <= 1'b0;
            else if (r_keep && !(deci ? r_have : bc[0])) begin r_have <= 1'b1; r_b <= b_in; end
        end
    end

    // ------------------------------------------------------------ DIAG: L / S per period
    generate if (DIAG != 0) begin : g_diag
        always @(posedge clk) begin
            if (rst) begin
                dbc <= 11'd0; dsav <= 11'h7ff; dseq <= 4'd0; pst_tog <= 1'b0;
            end else if (!raw) begin
                if (bnd && q == Q_IDLE) begin
                    // the period that ends: dbc edges since its start (EAV to EAV: 1728 PAL)
                    dl_L <= dbc; dl_S <= dsav; dl_seq <= dseq; dseq <= dseq + 4'd1;
                    dbc <= 11'd1; dsav <= 11'h7ff; pst_tog <= !pst_tog;
                end else begin
                    if (dbc != 11'h7ff) dbc <= dbc + 11'd1;
                    if (sav && dsav == 11'h7ff) dsav <= dbc;
                end
            end
        end
    end else begin : g_nodiag
        always @(posedge clk) pst_tog <= 1'b0;
    end endgenerate

    // ------------------------------------------------------------ slip guard (raw, both bytes)
    generate if (SLIP != 0) begin : g_slip
        reg [4:0] run0, run1;               // bytes in a row below 0x30, lane bc[0] = 0 / 1
        reg       yk, yl, pend, skp;        // Y lane known, Y lane, one tip seen in the other lane, skip due
        wire      low  = b_in[7:4] < 4'd3;
        wire [4:0] run = bc[0] ? run1 : run0;
        wire      tip  = low && run == 5'd23;          // the 24th low byte in a row in this lane
        assign g_skip = skp && !bc[0] && rcnt != 10'd0;
        always @(posedge clk) begin
            if (rst || !raw || deci) begin
                run0 <= 5'd0; run1 <= 5'd0; yk <= 1'b0; pend <= 1'b0; skp <= 1'b0;
            end else begin
                if (!g_skip) begin
                    if (!bc[0]) run0 <= low ? (run0 == 5'd31 ? run0 : run0 + 5'd1) : 5'd0;
                    else        run1 <= low ? (run1 == 5'd31 ? run1 : run1 + 5'd1) : 5'd0;
                end
                if (g_skip) skp <= 1'b0;
                else if (tip) begin
                    if (!yk) begin yk <= 1'b1; yl <= bc[0]; end
                    else if (bc[0] == yl) pend <= 1'b0;
                    else if (pend) begin pend <= 1'b0; skp <= 1'b1; run0 <= 5'd0; run1 <= 5'd0; end
                    else pend <= 1'b1;
                end
            end
        end
    end else begin : g_noslip
        assign g_skip = 1'b0;
    end endgenerate

    // synthesis translate_off
    initial begin rs = 2'b11; rs0 = 2'b11; q = 0; bc = 0; lc = 0; fmax = 0; rs_d = 1; pst_tog = 0;
        dbc = 0; dsav = 11'h7ff; dseq = 0; dl_L = 0; dl_S = 11'h7ff; dl_seq = 0; end
    // synthesis translate_on
endmodule
