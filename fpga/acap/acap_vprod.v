// acap_vprod: acap's record producer, format version 2 (docs/reference/fpga-acap.md#record-format, #design).
// One record per line period, with that period's audio. Reads acap_llc's words from the
// clock-crossing FIFO (show-ahead) and the AC'97 samples (toggle + holding registers of ac97_cap),
// and writes through a rec_fifo PATCH producer port: every byte at an offset in the open record, the
// header and the length last, at commit.
//
// Record (offsets): 0-1 record header (type 1, length), 2 flags, 3-4 line / record counter,
// 5-6 first sample index, 7 sample count + audio flags, 8 line flags, 9.. payload (P bytes, if
// admitted), then the samples at 9 + P + 4k as they arrive (s16 L, s16 R).
//
// Coder hand-shake (acap_coder.v): `hold` stops payload bytes (S_OPEN, S_PAD padding) and keeps
// the record in S_PAD after its payload (samples are still stored meanwhile); `hhold` stops the
// header bytes in S_HDR (samples frozen). p_smp / p_hdr tag each write; s_frz = sample count
// final. xtra16 reserves 16 more bytes per record (a coded record may exceed the raw size slightly).
// c_cod / c_clen: a coded record's CODED flag (byte 0 b2) and real length, for the header.
//
// DIAG (acap_diag): every record ends with DG = 12 trailer bytes after its samples (acap_diag.v), byte 7
// (the sample count byte) b6 says so; they are written in S_HDR before the header. The LLC side's
// parameter words that come before the BND (L, S of the period) are handed to acap_diag (d_par).
//
// ACD (acap_acd, docs/reference/fpga-acap.md#ac-link-audio-on-ifclk; with DIAG = 0): the same 12-byte trailer (byte 7 b6),
// filled here with the AC-link diagnostics of each stored sample k < 6: byte 2k = the IFCLK cycles
// between this sample's arrival and the previous one's, minus NOM (the frame period in IFCLK: 1000 at 48
// MHz), signed, saturated; byte 2k+1 = {b7:4 BIT_CLK runts the IFCLK sampler rejected in that interval
// (saturating 15), b3:0 its filtered BIT_CLK rising edges - 256, signed, saturated to -8..7}. The
// samples come from the BIT_CLK-clocked receiver (ac97_cap SAMPLED = 0): an extra BIT_CLK edge counted
// at the pad shortens its frame by one bit (-3.9 IFCLK at 48 MHz) while the filtered edges stay 256.
//
// Admission at each BND: the payload if the window (or raw mode) wants it and the FIFO has room for
// the whole record plus RESERVE bytes; else a stub (header + samples, VDROP when the payload was
// wanted); else the record is dropped (the FIFO counts it; the samples of that period are lost and
// the next record's sample index shows how many).
module acap_vprod #(
    parameter integer RESERVE = 128,       // bytes kept free for stubs when admitting a payload
    parameter integer MAXS    = 7,         // samples per record (3 bits)
    parameter integer DIAG    = 0,         // acap_diag: a DG-byte trailer per record
    parameter integer ACD     = 0,         // acap_acd: the AC-link diagnostics trailer
    parameter integer NOM     = 1000       // ACD: IFCLK per AC-link frame
) (
    input  wire        clk,
    input  wire        clr,            // streams off
    // registers (change only while clr)
    input  wire        raw,
    input  wire        deci,
    input  wire        keep2,
    input  wire        vid_off,        // stubs only
    input  wire [10:0] line_len,
    input  wire [9:0]  raw_pairs,
    input  wire [10:0] win_first,
    input  wire [10:0] win_last,
    input  wire [2:0]  win_flags,      // b0 VBI too, b1 skip F0, b2 skip F1
    // clock-crossing FIFO, read side (show-ahead)
    input  wire [17:0] f_q,
    input  wire        f_empty,
    output reg         f_rd,
    // audio (ac97_cap, BIT_CLK domain: the toggle is synchronised here, the rest read directly)
    input  wire        smp_tog,
    input  wire [15:0] smp_l,
    input  wire [15:0] smp_r,
    input  wire        smp_ok,
    input  wire        smp_rdy,
    // the LLC side was restarted inside the stream (PLL lock regained, acap.v): the next record opened
    // gets line flag b7 CLK (its period starts a new LLC time base; raw: a new pair phase too)
    input  wire        restart,
    // record producer port (rec_fifo PATCH)
    output reg         p_start,
    output reg  [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [12:0] p_off,
    output reg  [7:0]  p_data,
    output reg         p_commit,
    output reg  [12:0] p_clen,
    // side information for a coder
    output reg         s_open,         // a record was opened (with p_start)
    output reg         s_pay,          // ... with a payload
    output wire [11:0] s_plen,         // payload bytes of the open record (P)
    output wire        s_frz,          // S_HDR: the sample count is final
    output reg         p_smp,          // this write is a sample byte
    output reg         p_hdr,          // this write is a header byte
    input  wire        hold,           // coder: no payload bytes; stay in S_PAD
    input  wire        hhold,          // coder: no header bytes yet
    input  wire        xtra16,         // coder on: reserve 16 bytes more per record
    input  wire        c_cod,          // coder: this record is coded (CODED flag, length c_clen)
    input  wire [12:0] c_clen,
    // DIAG: a parameter word in the open record (f_q[15:0] is the word); trailer byte d_idx
    output wire        d_par,
    output wire [3:0]  d_idx,
    output wire        d_busy,         // the trailer is being written: acap_diag holds its latches
    input  wire [7:0]  d_byte,
    // ACD: ac97_fe's events (IFCLK)
    input  wire        a_rise,
    input  wire        a_glitch
);
    localparam integer DG = (DIAG != 0 || ACD != 0) ? 12 : 0;   // trailer bytes
    // ------------------------------------------------------------ words
    wire        w_dat  = !f_empty && (f_q[17] == 1'b0);
    wire        w_pair = f_q[16] == 1'b0;
    wire        w_ctl  = !f_empty && (f_q[17:16] == 2'b10);
    wire        w_par  = !f_empty && (f_q[17:16] == 2'b11);
    wire        w_bnd  = w_ctl && f_q[15:8] == 8'd1;
    wire        w_end  = w_ctl && f_q[15:8] == 8'd2;
    wire [7:0]  w_arg  = f_q[7:0];
    reg         bsel;
    wire [7:0]  w_byte = (w_pair && !bsel) ? f_q[15:8] : f_q[7:0];
    wire        w_lastb = !w_pair || bsel;

    // ------------------------------------------------------------ audio input
    reg [2:0] ts;
    always @(posedge clk) ts <= {ts[1:0], smp_tog};
    wire stb = ts[2] != ts[1];
    reg       pend;                        // a sample waits to be stored
    reg [9:0] age;                         // IFCLK since it arrived (dropped when too old)
    reg [15:0] sidx;                       // index of the next sample to store (or drop)


    // ------------------------------------------------------------ record state
    localparam [3:0] S_IDLE = 0, S_LP = 1, S_ADM = 2, S_FULL = 3, S_STUB = 4, S_OPEN = 5,
                     S_PAD = 6, S_HDR = 7, S_NOREC = 8;
    reg [3:0]  st;
    reg [7:0]  arg;                        // BND argument
    reg [10:0] lno;
    reg [15:0] rcnt;                       // raw record counter
    reg [4:0]  fcnt;                       // field starts (FSTART), low bits
    reg        pay, want;
    reg [11:0] P;                          // payload length of this record (0 without payload)
    reg [11:0] dcnt;                       // payload bytes written
    reg [2:0]  n;                          // samples in this record
    reg        sovf, s_nrdy, s_inv;
    reg [7:0]  lfl;                        // line flags
    reg [15:0] first;                      // first sample index of this record
    reg [4:0]  hk;                         // S_HDR: trailer bytes 0..DG-1, then the header bytes
    reg        swr;                        // writing a sample (4 bytes)
    reg [1:0]  sk;
    reg [15:0] tmo;
    reg        stray;                      // raw: a data word arrived with no record open (b2 of the next)
    reg        rsp;                        // a restart waits for the next record (b7 CLK)

    wire [11:0] pbytes  = raw ? (deci ? {2'b00, raw_pairs} : {1'b0, raw_pairs, 1'b0}) : {1'b0, line_len};
    wire        win_ok  = arg[6] && (!arg[1] || win_flags[0]) && (lno >= win_first) && (lno <= win_last) &&
                          !(arg[0] ? win_flags[2] : win_flags[1]) && !arg[3];
    wire [12:0] len_full = 13'd9 + DG + {1'b0, pbytes} + 13'd4 * MAXS + (xtra16 ? 13'd16 : 13'd0);
    wire [12:0] len_stub = 13'd9 + DG + 13'd4 * MAXS;
    wire [12:0] clen_u   = 13'd9 + DG + {1'b0, P} + {8'd0, n, 2'b00};
    wire [12:0] clen     = c_cod ? c_clen : clen_u;   // coded: the coder's length
    wire [12:0] clen_p   = clen - 13'd2;   // the record header's length field: the bytes after it
    wire [12:0] soff     = 13'd9 + {1'b0, P} + {8'd0, n, 2'b00} + {11'd0, sk};

    // header bytes (written last)
    reg [7:0] hb;
    wire [4:0] hh = hk - DG;               // header byte index in S_HDR
    wire       h_tr = DG != 0 && hk < DG;  // a trailer byte
    assign d_idx = hk[3:0];
    assign d_busy = DIAG != 0 && st == S_HDR && h_tr;
    always @(*) begin
        case (hh[3:0])
        4'd0: hb = {4'h1, clen_p[11:8]};
        4'd1: hb = clen_p[7:0];
        4'd2: hb = raw ? {1'b1, pay, !pay && want, 2'd0, c_cod, keep2, deci}
                       : {1'b0, pay, !pay && want, arg[5], arg[3], arg[4], arg[1], arg[0]};
        4'd3: hb = raw ? rcnt[7:0] : lno[7:0];
        4'd4: hb = raw ? rcnt[15:8] : {fcnt, lno[10:8]};
        4'd5: hb = first[7:0];
        4'd6: hb = first[15:8];
        4'd7: hb = {1'b0, DG != 0, s_inv, s_nrdy, sovf, n};
        default: hb = lfl;
        endcase
    end

    // a sample can be stored now: a record is open and its sample count is not frozen
    wire s_room = (st == S_OPEN || st == S_PAD);
    wire s_go   = pend && !swr && s_room && n != MAXS;
    wire a_store = s_go && !stb;           // ACD: a sample is stored now (index n of the open record)

    // ------------------------------------------------------------ ACD: per-frame AC-link measurements
    wire [7:0] a_byte;
    generate if (ACD != 0) begin : g_acd
        reg [10:0] ivc;                    // IFCLK since the last arrival
        reg [8:0]  rc;                     // filtered rises since then
        reg [3:0]  gc;                     // rejected runts since then (saturating)
        reg [15:0] pdg;                    // the pending sample's diag word
        reg [15:0] dga [0:5];              // the open record's stored samples' words
        wire signed [11:0] dv = {1'b0, ivc} - NOM;
        wire signed [9:0]  dr = {1'b0, rc} - 10'sd256;
        wire [7:0] dv8 = dv > 127 ? 8'd127 : dv < -128 ? 8'h80 : dv[7:0];
        wire [3:0] dr4 = dr > 7 ? 4'd7 : dr < -8 ? 4'h8 : dr[3:0];
        always @(posedge clk) begin
            if (stb) begin
                pdg <= {dv8, gc, dr4};
                ivc <= 11'd1; rc <= {8'd0, a_rise}; gc <= {3'd0, a_glitch};
            end else begin
                if (ivc != 11'h7ff) ivc <= ivc + 11'd1;
                if (a_rise && rc != 9'h1ff) rc <= rc + 9'd1;
                if (a_glitch && gc != 4'hf) gc <= gc + 4'd1;
            end
            if (a_store && n < 3'd6) dga[n] <= pdg;
        end
        wire [15:0] w = hk[3:1] < 3'd6 && hk[3:1] < n ? dga[hk[3:1]] : 16'd0;
        assign a_byte = hk[0] ? w[7:0] : w[15:8];
        // synthesis translate_off
        initial begin ivc = 0; rc = 0; gc = 0; pdg = 0; end
        // synthesis translate_on
    end else begin : g_noacd
        assign a_byte = 8'h00;
    end endgenerate

    always @(*) begin
        f_rd = 1'b0;
        case (st)
        S_IDLE:  f_rd = !f_empty;           // a BND is taken in this cycle too
        S_LP:    f_rd = w_par;
        S_OPEN:  f_rd = !swr && !s_go && !f_empty && !w_bnd &&
                        (!w_dat || (w_lastb && !hold));
        S_NOREC: f_rd = !f_empty && !w_bnd;
        default: f_rd = 1'b0;
        endcase
    end
    assign d_par = DIAG != 0 && !raw && st == S_OPEN && !swr && !s_go && w_par;
    wire take_byte = st == S_OPEN && !swr && !s_go && w_dat && !hold;
    assign s_plen = P;
    assign s_frz  = st == S_HDR && !swr;

    always @(posedge clk) begin
        p_start <= 1'b0; p_en <= 1'b0; p_commit <= 1'b0; s_open <= 1'b0; p_smp <= 1'b0; p_hdr <= 1'b0;
        if (clr) bsel <= 1'b0;
        else if (take_byte || (st == S_NOREC && w_dat) || (st == S_IDLE && w_dat)) bsel <= !w_lastb;

        // samples: arrival, ageing, storing (4 bytes at the record's next sample slot)
        if (clr) begin
            pend <= 1'b0; sidx <= 16'd0; swr <= 1'b0;
        end else begin
            if (stb) begin
                if (pend) sidx <= sidx + 16'd1;          // the older one was never stored: lost
                pend <= 1'b1; age <= 10'd0;
            end else if (pend) begin
                age <= age + 10'd1;
                // too old to read the holding registers safely, or nowhere to go
                if (age == 10'd511 && !s_room) begin pend <= 1'b0; sidx <= sidx + 16'd1; end
                else if (st == S_NOREC || (s_room && n == MAXS && !swr)) begin
                    pend <= 1'b0; sidx <= sidx + 16'd1;
                    if (s_room) sovf <= 1'b1;
                end
            end
            if (s_go && !stb) begin
                swr <= 1'b1; sk <= 2'd0; pend <= 1'b0; sidx <= sidx + 16'd1;
                if (!smp_ok) s_inv <= 1'b1;
                if (!smp_rdy) s_nrdy <= 1'b1;
            end
            if (swr) begin
                p_en <= 1'b1; p_off <= soff; p_smp <= 1'b1;
                p_data <= (sk == 2'd0) ? smp_l[7:0] : (sk == 2'd1) ? smp_l[15:8] : (sk == 2'd2) ? smp_r[7:0] : smp_r[15:8];
                sk <= sk + 2'd1;
                if (sk == 2'd3) begin swr <= 1'b0; n <= n + 3'd1; end
            end
        end

        if (clr) begin
            st <= S_IDLE; rcnt <= 16'd0; fcnt <= 5'd31; stray <= 1'b0; rsp <= 1'b0;
        end else begin
        if (restart) rsp <= 1'b1;
        case (st)
        S_IDLE:                             // no record open: wait for a BND
            if (!w_bnd && !f_empty && raw) stray <= 1'b1;   // raw: never (BND, data ... BND)
            else if (w_bnd) begin
                arg <= w_arg;
                if (w_arg[4]) fcnt <= fcnt + 5'd1;
                st <= raw ? S_ADM : S_LP;
            end
        S_LP:
            if (!f_empty) begin
                if (w_par) begin lno <= f_q[10:0]; st <= S_ADM; end
                else st <= S_IDLE;
            end
        S_ADM: begin                        // p_ok answers p_len (no start): room for all + reserve?
            want <= raw || (win_ok && !vid_off);
            p_len <= len_full + RESERVE;
            st <= S_FULL;
        end
        S_FULL:
            if (want && p_ok) begin
                p_start <= 1'b1; p_len <= len_full; pay <= 1'b1; P <= pbytes; st <= S_STUB;
            end else begin
                p_start <= 1'b1; p_len <= len_stub; pay <= 1'b0; P <= 12'd0; st <= S_STUB;
            end
        S_STUB:                             // p_start is out: p_ok answers it
            if (p_ok) begin
                s_open <= 1'b1; s_pay <= pay;
                dcnt <= 12'd0; n <= 3'd0; sovf <= 1'b0; s_nrdy <= 1'b0; s_inv <= 1'b0; lfl <= {rsp, 4'd0, stray, 2'b00};
                stray <= 1'b0; if (!restart) rsp <= 1'b0;
                first <= sidx + {15'd0, swr};   // a sample still being written belongs to the old record
                tmo <= 16'd0; st <= S_OPEN;
            end else
                st <= S_NOREC;              // dropped: counted by the FIFO
        S_OPEN:
            if (swr || s_go) ;              // a sample has the write port
            else if (w_dat && hold) ;       // the coder is busy (CDC FIFO waits)
            else if (w_dat) begin
                tmo <= 16'd0;
                if (pay && dcnt != P) begin
                    p_en <= 1'b1; p_off <= 13'd9 + {1'b0, dcnt}; p_data <= w_byte; dcnt <= dcnt + 12'd1;
                end else if (pay)
                    lfl <= lfl | 8'h02;     // LONG (raw: more than raw_pairs pairs before the BND)
            end else if (w_end && !raw) begin
                tmo <= 16'd0;
                lfl <= lfl | w_arg;
            end else if (w_bnd) begin
                // the period ends: pad, then the header and the commit
                // SHORT (b0), raw: LOST (b6) and SLIP (b3: the LLC side's slip guard skipped a byte)
                lfl <= lfl | {1'b0, raw && w_arg[2], 2'b00, raw && w_arg[3], 2'b00,
                              pay && dcnt != P && !(lfl[6] || (raw && w_arg[2]))};
                st <= S_PAD;
            end else if (!f_empty) begin
                tmo <= 16'd0;               // stray word: a parameter (BT.656), anything but data and
                if (raw) lfl <= lfl | 8'h04;   // BND in raw mode (b2 STRAY: a damaged CDC word)
            end else if (f_empty) begin
                tmo <= tmo + 16'd1;
                if (tmo == 16'hffff) begin lfl <= lfl | 8'h20; st <= S_PAD; end   // LLC stopped
            end
        S_PAD:                              // samples are still stored here (also while held)
            if (swr || s_go || hold) ;
            else if (pay && dcnt != P) begin
                p_en <= 1'b1; p_off <= 13'd9 + {1'b0, dcnt}; p_data <= 8'h00; dcnt <= dcnt + 12'd1;
            end else begin hk <= 5'd0; st <= S_HDR; end
        S_HDR:                              // samples are frozen from here (a new one waits)
            if (!swr && !hhold) begin
                p_en <= 1'b1; hk <= hk + 5'd1;
                if (h_tr) begin             // trailer byte hk after the samples
                    p_off <= 13'd9 + {1'b0, P} + {8'd0, n, 2'b00} + {8'd0, hk}; p_data <= ACD != 0 ? a_byte : d_byte;
                end else begin
                    p_off <= {8'd0, hh}; p_data <= hb; p_hdr <= 1'b1;
                end
                if (hh == 5'd8) begin
                    p_commit <= 1'b1; p_clen <= clen;
                    if (raw) rcnt <= rcnt + 16'd1;
                    st <= S_IDLE;
                end
            end
        S_NOREC:                            // no record this period: skip to the next BND
            if (w_bnd) begin
                if (raw) rcnt <= rcnt + 16'd1;
                st <= S_IDLE;
            end
        default: st <= S_IDLE;
        endcase
        end
    end

    // synthesis translate_off
    initial begin ts = 0; st = 0; pend = 0; swr = 0; end
    // synthesis translate_on
endmodule
