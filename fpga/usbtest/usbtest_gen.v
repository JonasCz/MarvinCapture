// usbtest_gen: record and audio generator of the USB stress test image (MarvinUSBtest), IFCLK domain.
// The host verifier (src/engine/marvin_usbtest.c) is the reference for every byte.
//
// Record (type 1, stream 3): 0-1 record header (type 1, length), then 10 + n payload bytes:
//   0 b0 CUT, b1 burst phase B, b5:4 pattern; 1-4 record counter (every attempt); 5-6 sample index at
//   the start; 7-9 uptime bits 31:8 at the start; 10.. n data bytes (none when CUT).
// Written into acap_fifo as acap_vprod does: 9 bytes left free, the 3 time bytes, the data, rew, the
// 9 header bytes, commit.
//
// Pacing: a phase accumulator gives one byte credit per carry, rate / 65536 per clock, over the whole
// record stream (12 + n bytes an attempt, written or not). Late cut as acap: a data byte is written only
// while the record so far + MARGIN bytes fit; at the first that does not, the remaining credits are
// skipped, the record starts over and goes out as 12 bytes with CUT. Not even room for those at the
// start: nothing is written, `drop` pulses, the counter still advances. Flat out: no credits, every
// byte waits for room, nothing is cut or dropped.
//
// Audio: sample n (from the generator's start) every `aper` + 1 clocks (at least 16: acap_aud needs
// up to 8 per sample): L = n[15:0], R = ~{n[7:0], n[15:8]} ^ n[31:16].
//
// Start: run is high with the streams on and the generator idle: no record open, the last sample through
// acap_aud (16 clocks) and no audio packet waiting (counters, sample index, burst phase to 0). Flat out
// is sampled at each record's start. Stop (run low): the open record is finished, audio goes on to a
// multiple of 120 samples (8 audio packets: a whole USB packet on the direct route). Streams off:
// everything stops at once, the counters stay.
module usbtest_gen #(
    parameter integer DEPTH  = 5632,       // the FIFO's size
    parameter integer MARGIN = 64
) (
    input  wire        clk,
    input  wire        on,                 // streams on
    input  wire        run,                // register 04 b1
    // registers
    input  wire [1:0]  r_pat,
    input  wire        r_aud,
    input  wire        r_flat,
    input  wire        r_burst,
    input  wire [15:0] r_len,
    input  wire [15:0] r_rate_a,
    input  wire [15:0] r_rate_b,
    input  wire [7:0]  r_na,               // records in phase A / B minus 1
    input  wire [7:0]  r_nb,
    input  wire [15:0] r_aper,             // clocks per audio sample minus 1
    input  wire [23:0] dtime,              // uptime bits 31:8
    // audio: acap_aud
    input  wire [15:0] sidx,
    input  wire        a_rdy,              // an audio packet waits
    output wire        aclr,
    output reg         smp_tog,
    output reg  [15:0] smp_l,
    output reg  [15:0] smp_r,
    // acap_fifo
    output reg         we,
    output reg  [7:0]  wd,
    output reg         rew,
    output reg         commit,
    output reg  [11:0] clen,
    input  wire [12:0] cnt,
    output wire [11:0] open_len,           // bytes of the open record (FIFO high-water)
    // counters (from the generator's start, kept after the stop)
    output reg         drop,               // a record was not written at all
    output reg  [31:0] n_cut,              // records written as CUT
    output reg  [31:0] n_rec,              // record attempts finished = the next record's counter
    output reg  [31:0] n_smp               // samples generated = the next sample's number
);
    localparam [2:0] S_IDLE = 3'd0, S_WAIT = 3'd1, S_ADM = 3'd2, S_PH = 3'd3, S_DATA = 3'd4, S_END = 3'd5,
                     S_HDR = 3'd6, S_SKIP = 3'd7;

    reg [2:0]  st;
    reg        g_on;                       // records are being started
    reg        au;                         // the audio generator runs
    wire       want  = on && run;
    reg [3:0]  quiet;                      // clocks until the last sample is through acap_aud
    // `aclr` must not hit a packet on its way out, nor come before the last sample is in
    wire       start = want && !g_on && !au && st == S_IDLE && quiet == 4'd0 && !a_rdy;
    assign     aclr  = !on || start;

    // ------------------------------------------------------------ record state
    reg        cut, cutw, phb;             // given up; writing the CUT record; burst phase B
    reg        flat;                       // r_flat of the record in progress
    reg [1:0]  pat;
    reg [3:0]  hk;                         // byte counter of S_PH, S_HDR
    reg [11:0] olen;                       // bytes of the record in the FIFO
    reg [11:0] left;                       // credits of data (S_DATA) or of the whole record (S_SKIP) to go
    reg [23:0] tm;
    reg [15:0] first;
    reg [31:0] s;                          // PRBS state
    reg [7:0]  cb;                         // counting pattern
    reg        odd;
    reg [7:0]  pc;                         // records in this phase
    reg        room;
    assign     open_len = st == S_PH || st == S_DATA || st == S_END || st == S_HDR ? olen : 12'd0;

    wire [11:0] len = r_len[15:12] != 4'd0 || r_len[11:0] > 12'd3072 ? 12'd3072 :
                      r_len[11:0] < 12'd16 ? 12'd16 : r_len[11:0];

    // ------------------------------------------------------------ pacing
    reg [15:0] acc;
    reg [7:0]  pend;                       // byte credits not yet used
    wire [16:0] sum = {1'b0, acc} + {1'b0, phb ? r_rate_b : r_rate_a};
    wire        go  = flat ? room : pend != 8'd0;
    wire        ph_go = st == S_PH && !rew && (cutw || go);
    wire        take  = !flat && pend != 8'd0 && ((st == S_PH && !rew && !cutw) || st == S_DATA || st == S_SKIP);
    always @(posedge clk) begin
        if (start) begin acc <= 16'd0; pend <= 8'd0; end
        else begin
            acc <= sum[15:0];
            if (sum[16] && !take) begin if (pend != 8'hff) pend <= pend + 8'd1; end
            else if (!sum[16] && take) pend <= pend - 8'd1;
        end
    end

    // ------------------------------------------------------------ bytes
    wire [31:0] s_nx;
    crc32_8 u_prbs (.crc_in(s), .d(8'h00), .crc_out(s_nx));
    wire [7:0] db = pat == 2'd0 ? s[7:0] : pat == 2'd1 ? {8{odd}} : pat == 2'd2 ? cb : 8'h00;
    wire [11:0] rlen = olen - 12'd2;       // the record header's length field
    reg  [7:0]  hb;
    always @(*)
        case (hk)
        4'd0: hb = {4'h1, rlen[11:8]};
        4'd1: hb = rlen[7:0];
        4'd2: hb = {2'b00, pat, 2'b00, phb, cutw};
        4'd3: hb = n_rec[7:0];
        4'd4: hb = n_rec[15:8];
        4'd5: hb = n_rec[23:16];
        4'd6: hb = n_rec[31:24];
        4'd7: hb = first[7:0];
        default: hb = first[15:8];
    endcase
    wire [7:0] pb = hk == 4'd9 ? tm[7:0] : hk == 4'd10 ? tm[15:8] : hk == 4'd11 ? tm[23:16] : 8'h00;

    // a record ends (written or not)
    wire done = (st == S_HDR && !rew && hk == 4'd8) || (st == S_SKIP && take && left == 12'd1);

    always @(posedge clk) begin
        we <= 1'b0; rew <= 1'b0; commit <= 1'b0; drop <= 1'b0;
        room <= cnt + {1'b0, olen} + MARGIN <= DEPTH;
        if (!want) g_on <= 1'b0; else if (start) g_on <= 1'b1;
        if (start) begin
            n_cut <= 32'd0; n_rec <= 32'd0; phb <= 1'b0; pc <= 8'd0;
        end else if (done) begin
            n_rec <= n_rec + 32'd1;
            if (!r_burst) begin phb <= 1'b0; pc <= 8'd0; end
            else if (pc >= (phb ? r_nb : r_na)) begin phb <= !phb; pc <= 8'd0; end
            else pc <= pc + 8'd1;
        end
        if (!on) begin
            st <= S_IDLE; olen <= 12'd12; cutw <= 1'b0;
        end else case (st)
        S_IDLE: begin
            olen <= 12'd12; cutw <= 1'b0; hk <= 4'd0;
            if (g_on && want && !commit) st <= S_WAIT;
        end
        S_WAIT: st <= S_ADM;               // `room` now counts the record before
        S_ADM: begin
            cut <= 1'b0; flat <= r_flat; pat <= r_pat; tm <= dtime; first <= sidx;
            s <= n_rec ^ 32'h1d872b41; cb <= n_rec[7:0]; odd <= 1'b0;
            if (!g_on || !want) st <= S_IDLE;
            else if (r_flat) begin left <= len; st <= S_PH; end
            else if (pend != 8'd0) begin
                if (room) begin left <= len; st <= S_PH; end
                else begin left <= len + 12'd12; drop <= 1'b1; st <= S_SKIP; end
            end
        end
        S_PH:                              // the header's place and the time
            if (ph_go) begin
                we <= 1'b1; wd <= pb; hk <= hk + 4'd1;
                if (hk == 4'd11) begin hk <= 4'd0; st <= cutw ? S_END : S_DATA; end
            end
        S_DATA:
            if (go) begin
                if (room && !cut) begin we <= 1'b1; wd <= db; olen <= olen + 12'd1; end
                else cut <= 1'b1;
                s <= s_nx; cb <= cb + 8'd1; odd <= !odd;
                left <= left - 12'd1;
                if (left == 12'd1) st <= S_END;
            end
        S_END:                             // the end of the record is marked, or a cut one starts over
            if (!we) begin
                rew <= 1'b1;
                if (cut && !cutw) begin cutw <= 1'b1; olen <= 12'd12; n_cut <= n_cut + 32'd1; st <= S_PH; end
                else st <= S_HDR;
            end
        S_HDR:
            if (!rew) begin
                we <= 1'b1; wd <= hb; hk <= hk + 4'd1;
                if (hk == 4'd8) begin commit <= 1'b1; clen <= olen; st <= S_IDLE; end
            end
        S_SKIP:
            if (take) begin
                left <= left - 12'd1;
                if (left == 12'd1) st <= S_IDLE;
            end
        endcase
    end

    // ------------------------------------------------------------ audio
    reg [15:0] atm;
    reg [6:0]  m120;                       // n_smp mod 120
    wire [15:0] aper = r_aper[15:4] == 12'd0 ? 16'd15 : r_aper;
    always @(posedge clk) begin
        if (au) quiet <= 4'd15; else if (quiet != 4'd0) quiet <= quiet - 4'd1;
        if (start) begin
            au <= r_aud; atm <= aper; n_smp <= 32'd0; m120 <= 7'd0;
        end else if (!on) au <= 1'b0;
        else if (au) begin
            if (!g_on && m120 == 7'd0) au <= 1'b0;
            else if (atm == 16'd0) begin
                atm <= aper;
                smp_l <= n_smp[15:0];
                smp_r <= ~{n_smp[7:0], n_smp[15:8]} ^ n_smp[31:16];
                smp_tog <= !smp_tog;
                n_smp <= n_smp + 32'd1;
                m120 <= m120 == 7'd119 ? 7'd0 : m120 + 7'd1;
            end else atm <= atm - 16'd1;
        end
    end

    // synthesis translate_off
    initial begin
        st = 0; g_on = 0; au = 0; we = 0; rew = 0; commit = 0; drop = 0; olen = 12; room = 0; hk = 0;
        smp_tog = 0; smp_l = 0; smp_r = 0; n_cut = 0; n_rec = 0; n_smp = 0; acc = 0; pend = 0; phb = 0;
        cut = 0; cutw = 0; pc = 0; flat = 0; quiet = 0;
    end
    // synthesis translate_on
endmodule
