// acap_vprod: the record producer of acap / araw, IFCLK domain (docs/reference/fpga-acap.md#record-format, #data-path).
// One record per line period, video only (audio has its own path, acap_aud.v). Reads acap_llc's words
// from the clock-crossing FIFO (show-ahead), passes the line's bytes through the image's line coder (CODING)
// and writes the record into acap_fifo: 9 bytes left free, the video, [the diagnostics trailer,]
// back to the start, the 9 header bytes, commit.
//
// Record: 0-1 record header (type 1, length), 2 flags, 3-4 line + field / raw record counter, 5-6 sample
// index, 7 b7 CODED (acap) b6 trailer, 8 line flags, 9.. video.
//
// Late cut: every line starts with its video. A byte is written only while the record so far + MARGIN
// bytes still fit into the FIFO; at the first that does not, the video is given up: the line's
// remaining bytes are skipped, the record starts over and goes out as 9 bytes with VDROP. MARGIN also
// covers the two cycles by which `room` lags. When not even an empty record fits at the line's start, the
// record is dropped (`drop`, counted; S_NOREC until the next BND).
//
// Coder: c_start pulses at every line start (also of a line without video and of a dropped one: a 2-D
// coder must see each break); c_keep says that this line's record was committed coded. The coder takes
// c_d when c_v && c_rdy, and gives its bytes on o_v / o_d at any time until `done` (c_flush high).
//
// DIAG (acap_diag): every record ends with 12 trailer bytes (acap_diag.v), byte 7 b6 says so. The LLC
// side's parameter words that come before the BND (L, S of the period) are handed over with d_par.
module acap_vprod #(
    parameter integer DEPTH  = 5632,       // the FIFO's size
    parameter integer MARGIN = 64,
    parameter integer DIAG   = 0,
    parameter integer CODING = 1           // 1 every line (acap), 2 by cod_en (araw), 0 none (acap_diag)
) (
    input  wire        clk,
    input  wire        clr,                // streams off
    // registers (change only while clr, cod_en at any time: taken at each record's start)
    input  wire        raw,
    input  wire        deci,
    input  wire        keep2,
    input  wire        vid_off,            // BT.656: no video
    input  wire        cod_en,
    input  wire [10:0] line_len,
    input  wire [9:0]  raw_pairs,
    input  wire [10:0] win_first,
    input  wire [10:0] win_last,
    input  wire [2:0]  win_flags,          // b0 VBI too, b1 skip F0, b2 skip F1
    // clock-crossing FIFO, read side (show-ahead)
    input  wire [17:0] f_q,
    input  wire        f_empty,
    output reg         f_rd,
    input  wire [15:0] sidx,               // index the next audio sample gets (acap_aud)
    input  wire        restart,            // the LLC side restarted: the next record gets CLK (b7)
    // line coder
    output wire        c_start,
    output wire        c_cod,              // this record is to be coded
    output wire        c_v,
    output wire [7:0]  c_d,
    input  wire        c_rdy,
    output reg  [10:0] left,               // video bytes still to come, c_d included
    output wire        c_flush,
    input  wire        o_v,
    input  wire [7:0]  o_d,
    input  wire        done,
    output reg         c_keep,
    // acap_fifo
    output reg         we,
    output reg  [7:0]  wd,
    output reg         rew,
    output reg         commit,
    output reg  [11:0] clen,
    input  wire [12:0] cnt,
    output reg         drop,
    // DIAG: a parameter word of the open record (f_q[15:0]); trailer byte d_idx
    output wire        d_par,
    output wire [3:0]  d_idx,
    output wire        d_busy,             // the trailer is being written: acap_diag holds its latches
    input  wire [7:0]  d_byte
);
    // ------------------------------------------------------------ words
    wire       w_dat  = !f_empty && !f_q[17];
    wire       w_pair = !f_q[16];
    wire       w_ctl  = !f_empty && f_q[17:16] == 2'b10;
    wire       w_par  = !f_empty && f_q[17:16] == 2'b11;
    wire       w_bnd  = w_ctl && f_q[15:8] == 8'd1;
    wire       w_end  = w_ctl && f_q[15:8] == 8'd2;
    reg        bsel;                       // the first byte of the pair at the head is taken

    // ------------------------------------------------------------ record state
    localparam [3:0] S_IDLE = 4'd0, S_LP = 4'd1, S_ADM = 4'd2, S_SKIP = 4'd3, S_OPEN = 4'd4, S_PAD = 4'd5,
                     S_DRN = 4'd6, S_TRL = 4'd7, S_HDR = 4'd8, S_NOREC = 4'd9;
    reg [3:0]  st;
    reg [7:0]  arg;                        // BND argument
    reg [10:0] lno;
    reg [15:0] rcnt;                       // raw record counter
    reg [4:0]  fcnt;                       // field starts (FSTART), low bits
    reg        pay, cut;                   // the line has video; it was given up
    reg [7:0]  lfl;                        // line flags
    reg [15:0] first;
    reg [11:0] olen;                       // bytes of the open record
    reg [3:0]  hk;                         // byte counter of S_SKIP, S_TRL, S_HDR
    reg [15:0] tmo;
    reg        room, stray, rsp;           // stray: raw data with no record open; rsp: CLK is due

    reg        cod;
    assign     c_cod  = CODING == 1 || (CODING == 2 && cod);
    wire       vid    = pay && !cut;
    wire       more   = vid && left != 11'd0;
    wire       win_ok = arg[6] && !arg[3] && (!arg[1] || win_flags[0]) && lno >= win_first && lno <= win_last &&
                        !(arg[0] ? win_flags[2] : win_flags[1]) && !vid_off;
    wire       rdy    = !c_cod || c_rdy;

    // a byte of the line (S_PAD: zeros up to its length)
    wire       i_v = more && ((st == S_OPEN && w_dat) || st == S_PAD);
    wire       go  = i_v && rdy;
    assign c_v     = i_v && c_cod;
    assign c_d     = st == S_PAD ? 8'h00 : (w_pair && !bsel) ? f_q[15:8] : f_q[7:0];
    assign c_flush = st == S_DRN;
    assign c_start = (st == S_SKIP && hk == 4'd8 && !cut) || drop;
    // a byte for the FIFO. After a late cut the coder still empties its blocks until its next c_start, by
    // which time the next record is open: araw's (dozens of cycles) must not count there. acap_rice holds
    // only 3 samples, gone long before (acap_fifo.v's length check covers both).
    wire       o_st = CODING != 2 || st == S_OPEN || st == S_PAD || st == S_DRN;
    wire       v_v = vid && (c_cod ? o_v && o_st : i_v);
    wire [7:0] v_d = c_cod ? o_d : c_d;

    always @(*)
        case (st)
        S_IDLE:  f_rd = !f_empty;          // a BND is taken in this cycle too
        S_LP:    f_rd = w_par;
        S_OPEN:  f_rd = !f_empty && !w_bnd && (!w_dat || !more || (rdy && (!w_pair || bsel)));
        S_NOREC: f_rd = !f_empty && !w_bnd;
        default: f_rd = 1'b0;
        endcase

    assign d_par  = DIAG != 0 && st == S_OPEN && w_par;
    assign d_idx  = hk;
    assign d_busy = DIAG != 0 && st == S_TRL;

    // header bytes (written last)
    wire [11:0] rlen = olen - 12'd2;       // the record header's length field: the bytes after it
    reg  [7:0]  hb;
    always @(*)
        case (hk)
        4'd0: hb = {4'h1, rlen[11:8]};
        4'd1: hb = rlen[7:0];
        4'd2: hb = raw ? {1'b1, vid, cut, 2'b00, c_cod && vid, keep2, deci}
                       : {1'b0, vid, cut, arg[5], arg[3], arg[4], arg[1], arg[0]};
        4'd3: hb = raw ? rcnt[7:0] : lno[7:0];
        4'd4: hb = raw ? rcnt[15:8] : {fcnt, lno[10:8]};
        4'd5: hb = first[7:0];
        4'd6: hb = first[15:8];
        4'd7: hb = {c_cod && vid && !raw, DIAG != 0, 6'd0};
        default: hb = {lfl[7:2], lfl[1:0] & {2{vid}}};   // SHORT / LONG only with a payload
        endcase

    always @(posedge clk) begin
        we <= 1'b0; rew <= 1'b0; commit <= 1'b0; drop <= 1'b0; c_keep <= 1'b0;
        room <= cnt + {1'b0, olen} + MARGIN <= DEPTH;
        if (clr) begin
            st <= S_IDLE; bsel <= 1'b0; hk <= 4'd0; olen <= 12'd9; rcnt <= 16'hffff; fcnt <= 5'd31;
            stray <= 1'b0; rsp <= 1'b0; cut <= 1'b0;
        end else begin
            if (restart) rsp <= 1'b1;
            if (f_rd) bsel <= 1'b0; else if (go && st == S_OPEN) bsel <= 1'b1;
            if (go) left <= left - 11'd1;
            if (v_v) begin
                if (room) begin we <= 1'b1; wd <= v_d; olen <= olen + 12'd1; end
                else cut <= 1'b1;
            end
            case (st)
            S_IDLE:                        // no record open
                if (w_bnd) begin
                    arg <= f_q[7:0]; first <= sidx;
                    if (f_q[4]) fcnt <= fcnt + 5'd1;
                    rcnt <= rcnt + 16'd1;
                    st <= S_LP;
                end else if (!f_empty && raw) stray <= 1'b1;
            S_LP:                          // BT.656: the line number follows
                if (raw) st <= S_ADM;
                else if (!f_empty) begin lno <= f_q[10:0]; st <= w_par ? S_ADM : S_IDLE; end
            S_ADM: begin
                pay <= room && (raw || win_ok); cut <= 1'b0; cod <= cod_en; tmo <= 16'd0;
                left <= !raw ? line_len : deci ? {1'b0, raw_pairs} : {raw_pairs, 1'b0};
                if (room) begin
                    lfl <= {rsp, 4'd0, stray, 2'b00}; stray <= 1'b0; rsp <= restart;
                    st <= S_SKIP;
                end else begin drop <= 1'b1; st <= S_NOREC; end
            end
            S_SKIP: begin                  // the header's place (after a cut: again, then the header)
                we <= 1'b1; hk <= hk + 4'd1;
                if (hk == 4'd8) begin hk <= 4'd0; st <= cut ? S_TRL : S_OPEN; end
            end
            S_OPEN:
                if (w_bnd) begin
                    // raw: the BND carries the ending period's LOST (b6) and SLIP (b3)
                    if (raw) begin lfl[6] <= lfl[6] | f_q[2]; lfl[3] <= lfl[3] | f_q[3]; end
                    if (more && !lfl[6] && !(raw && f_q[2])) lfl[0] <= 1'b1;    // SHORT (not after LOST)
                    st <= S_PAD;
                end else if (!f_empty) begin
                    tmo <= 16'd0;
                    if (w_dat) begin if (vid && !more) lfl[1] <= 1'b1; end      // LONG
                    else if (raw) lfl[2] <= 1'b1;                               // STRAY: a damaged word
                    else if (w_end) lfl <= lfl | f_q[7:0];
                end else begin
                    tmo <= tmo + 16'd1;
                    if (tmo == 16'hffff) begin lfl[5] <= 1'b1; st <= S_PAD; end // LLC stopped
                end
            S_PAD: if (!more) st <= S_DRN;
            S_DRN:                         // the coder's last bytes
                if (!vid || !c_cod || done) begin
                    if (cut) begin rew <= !we; if (!we) begin olen <= 12'd9; st <= S_SKIP; end end
                    else st <= S_TRL;
                end
            S_TRL:
                if (DIAG != 0 && hk != 4'd12) begin
                    we <= 1'b1; wd <= d_byte; olen <= olen + 12'd1; hk <= hk + 4'd1;
                end else if (!we) begin rew <= 1'b1; hk <= 4'd0; st <= S_HDR; end
            S_HDR:
                if (!rew) begin
                    we <= 1'b1; wd <= hb; hk <= hk + 4'd1;
                    if (hk == 4'd8) begin
                        commit <= 1'b1; clen <= olen; olen <= 12'd9; hk <= 4'd0; c_keep <= vid && c_cod;
                        st <= S_IDLE;
                    end
                end
            S_NOREC: if (w_bnd) st <= S_IDLE;      // skip to the next period
            default: st <= S_IDLE;
            endcase
        end
    end

    // synthesis translate_off
    initial begin st = 0; we = 0; rew = 0; commit = 0; drop = 0; c_keep = 0; olen = 9; hk = 0; room = 0; end
    // synthesis translate_on
endmodule
