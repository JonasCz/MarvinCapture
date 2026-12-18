// acap_vprod: the IFCLK side of acap's video path (docs/handoff/acap-image.md sections 2.1, 4).
// Reads the words of acap_llc from the clock-crossing FIFO (show-ahead) and writes records through
// a rec_fifo producer port (via acap_coder):
//   - line segments (type 1): window check, all segments of a line reserved at once (whole-line
//     drop, counted), truncation (LONG), 0x00 padding (SHORT / LOST / TIMEOUT), trailer flags;
//   - field starts (type 2);
//   - raw chunks (type 3) with the pair index of their first byte.
// RESERVE_LINE = 1: the first segment's start reserves the whole line (so overflow never cuts a
// line); needs a FIFO of about 4 KB at 720-byte segments (pkt_in sends only whole 500-byte payloads,
// so up to ~900 bytes are still queued when the next line starts). RESERVE_LINE = 0 (default, 2 KB
// FIFO): each segment reserves itself; a line cut after a segment by overflow is counted exactly like
// a line that was not started (byte 3 of the next line, register 34), and the host discards the
// segments it got (no last segment).
module acap_vprod #(parameter integer TMO = 255, parameter integer RESERVE_LINE = 0) (
    input  wire        clk,
    input  wire        clr,            // video stream off
    // registers (change only while clr)
    input  wire        raw,
    input  wire        deci,
    input  wire        keep2,
    input  wire        test,
    input  wire [10:0] line_len,
    input  wire [10:0] seg_len,
    input  wire [10:0] win_first,
    input  wire [10:0] win_last,
    input  wire [2:0]  win_flags,      // b0 VBI too, b1 skip F0, b2 skip F1
    input  wire [7:0]  raw_chunk16,    // raw chunk in 16-byte units
    input  wire [31:0] uptime,
    // clock-crossing FIFO, read side (show-ahead)
    input  wire [17:0] f_q,
    input  wire        f_empty,
    output wire        f_rd,
    // record producer port
    output reg         p_start,
    output reg  [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [7:0]  p_data,
    output reg         p_commit,
    output reg         p_abort,
    // side information for a coder (valid with p_start)
    output reg         s_seg,          // p_start is a line segment
    output reg  [3:0]  s_idx,
    output reg         s_last
    // lines dropped by overflow are counted in byte 3 of the next line record and by the packet
    // header / register 10 drop counts (one per line); a raw chunk lost to a gap shows in its vt
);
    // ------------------------------------------------------------ word decode
    wire        w_dat  = !f_empty && (f_q[17] == 1'b0);
    wire        w_pair = f_q[16] == 1'b0;
    wire        w_ctl  = !f_empty && (f_q[17:16] == 2'b10);
    wire        w_par  = !f_empty && (f_q[17:16] == 2'b11);
    wire [7:0]  w_code = f_q[15:8];
    wire [7:0]  w_arg  = f_q[7:0];
    reg         bsel;                      // pair: 1 = the second byte is next
    wire [7:0]  w_byte = (w_pair && !bsel) ? f_q[15:8] : f_q[7:0];
    wire        w_lastb = !w_pair || bsel; // taking this byte pops the word

    reg         pop;
    assign f_rd = pop;

    // ------------------------------------------------------------ segment geometry (per stream)
    // Computed while clr (restarted every 32 cycles): nlast = index of the last segment, llen = its
    // data length, rsv = all segment records of a line + the trailer (for RESERVE_LINE).
    wire [10:0] sl = (seg_len == 11'd0) ? 11'd1 : seg_len;
    reg  [10:0] rv_rem, llen;
    reg  [3:0]  rv_n, nlast;
    reg  [12:0] rv_acc, rsv;
    reg  [4:0]  rv_it;
    always @(posedge clk) begin
        if (!clr || rv_it == 5'd31) begin
            rv_rem <= line_len; rv_n <= 4'd0; rv_acc <= 13'd7 + {2'b00, line_len}; rv_it <= 5'd0;
        end else begin
            rv_it <= rv_it + 5'd1;
            if (rv_rem <= sl) begin llen <= rv_rem; nlast <= rv_n; rsv <= rv_acc; end
            else begin rv_rem <= rv_rem - sl; rv_n <= rv_n + 4'd1; rv_acc <= rv_acc + 13'd6; end
        end
    end
    // synthesis translate_off
    initial begin rv_rem = 0; rv_acc = 1; rsv = 0; rv_it = 0; rv_n = 0; llen = 0; nlast = 0; end
    // synthesis translate_on

    // ------------------------------------------------------------ state
    localparam [4:0] S_IDLE = 0, S_LP = 1, S_DEC = 2, S_SST = 3, S_HDR = 4, S_DATA = 5, S_TAIL = 6,
                     S_TRL = 7, S_SKIP = 8, S_FOK = 9, S_FHDR = 10, S_FPAR = 11, S_FTS = 12,
                     S_FSKIP = 13, S_RP = 14, S_RHDR = 15, S_RDAT = 16, S_RSKIP = 17, S_NSEG = 18,
                     S_NSOK = 19, S_RADJ = 20;
    reg [4:0]  st;
    reg [2:0]  hk;                         // header byte index
    reg        l_f, l_v;
    reg [7:0]  l_flags;
    reg [10:0] l_no;
    reg [10:0] sleft;                      // bytes of this segment still to write
    reg [3:0]  sidx;
    reg        pad;
    reg [7:0]  dsince;
    reg [7:0]  tmo;                       // IFCLK without a word inside a line (LLC stopped)
    reg [2:0]  pk;                         // parameter byte index
    reg [3:0]  f_arg;
    reg [15:0] fcnt;
    reg [31:0] f_ts;
    // raw
    reg [31:0] rpos;
    reg        rknown, rlost;
    reg [11:0] rleft;
    wire [11:0] rlen   = {raw_chunk16, 4'd0};
    wire [11:0] rlen_p = rlen + 12'd5;

    wire        slast = sidx == nlast;
    wire [10:0] sdl   = slast ? llen : sl;                 // this segment's data length
    wire [3:0]  sidx1 = sidx + 4'd1;
    wire [10:0] sdl1  = (sidx1 == nlast) ? llen : sl;      // the next segment's
    wire [15:0] fcm1  = fcnt;            // counter of the latest field start (0xffff before the first)
    wire [31:0] rinc  = rpos + (deci ? 32'd2 : 32'd1);

    // window
    wire acc_line = (l_no != 11'h7ff) && (!l_v || win_flags[0]) && (l_no >= win_first) &&
                    (l_no <= win_last) && !(l_f ? win_flags[2] : win_flags[1]);

    // header bytes
    wire [11:0] seg_plen = 12'd4 + {1'b0, sdl} + (slast ? 12'd1 : 12'd0);
    reg  [7:0]  hb;
    always @(*) begin
        case (st)
        S_FHDR: case (hk)                  // field start: type 2, length 13, flags, counter
            3'd0: hb = 8'h20;
            3'd1: hb = 8'd13;
            3'd2: hb = {4'd0, f_arg};
            3'd3: hb = fcm1[7:0];         
            default: hb = fcm1[15:8];
            endcase
        S_FTS: case (hk)
            3'd0: hb = f_ts[7:0];
            3'd1: hb = f_ts[15:8];
            3'd2: hb = f_ts[23:16];
            default: hb = f_ts[31:24];
            endcase
        S_RHDR: case (hk)
            3'd0: hb = {4'h3, rlen_p[11:8]};
            3'd1: hb = rlen_p[7:0];
            3'd2: hb = rpos[7:0];
            3'd3: hb = rpos[15:8];
            3'd4: hb = rpos[23:16];
            3'd5: hb = rpos[31:24];
            default: hb = {4'd0, test, rlost, keep2, deci};
            endcase
        default: case (hk)                 // line segment
            3'd0: hb = {4'h1, seg_plen[11:8]};
            3'd1: hb = seg_plen[7:0];
            3'd2: hb = {sidx, slast, (sidx == 4'd0), l_v, l_f};
            3'd3: hb = l_no[7:0];
            3'd4: hb = {fcm1[4:0], l_no[10:8]};  // the counter of this line's field start
            default: hb = (sidx == 4'd0) ? dsince : 8'd0;
            endcase
        endcase
    end

    wire end_w = w_ctl && w_code == 8'd2;
    always @(*) begin
        case (st)
        S_IDLE:  pop = !f_empty && !(raw && w_dat && rknown);
        S_LP:    pop = w_par;
        S_DATA:  pop = sleft != 11'd0 && !pad && ((w_dat && w_lastb) || end_w || w_par);
        S_TAIL:  pop = (w_dat && w_lastb) || end_w || w_par;
        S_SKIP:  pop = (w_dat && w_lastb) || w_par || end_w;
        S_FPAR:  pop = w_par && pk[0];
        S_FSKIP: pop = w_par;
        S_RP:    pop = w_par;
        S_RDAT:  pop = w_dat && w_lastb;
        S_RSKIP: pop = w_dat && w_lastb;
        default: pop = 1'b0;
        endcase
    end

    wire bytes_take = (st == S_DATA && sleft != 11'd0 && !pad && w_dat) || (st == S_TAIL && w_dat) ||
                      (st == S_SKIP && w_dat) || (st == S_RDAT && w_dat) || (st == S_RSKIP && w_dat);

    always @(posedge clk) begin
        p_start <= 1'b0; p_en <= 1'b0; p_commit <= 1'b0; p_abort <= 1'b0; s_seg <= 1'b0;
        if (clr) bsel <= 1'b0;
        else if (bytes_take) bsel <= !w_lastb;
        if (clr) begin
            st <= S_IDLE; dsince <= 8'd0; fcnt <= 16'hffff; rknown <= 1'b0; rlost <= 1'b0;
        end else case (st)
        S_IDLE:
            if (!f_empty) begin
                if (w_ctl && w_code == 8'd1 && !raw) begin
                    l_f <= w_arg[0]; l_v <= w_arg[1]; l_flags <= {4'd0, w_arg[2], 3'd0}; st <= S_LP;
                end else if (w_ctl && w_code == 8'd3 && !raw) begin
                    // field start: the record is written while its parameters are read
                    f_arg <= {w_arg[3], 1'b0, w_arg[1:0]}; f_ts <= uptime;
                    p_start <= 1'b1; p_len <= 13'd15; st <= S_FOK;
                end else if (w_ctl && w_code == 8'd4 && raw) begin
                    pk <= 3'd0; st <= S_RP;
                end else if (raw && w_dat && rknown) begin
                    p_start <= 1'b1; p_len <= {1'b0, rlen_p} + 13'd2; hk <= 3'd0; st <= S_RHDR;
                end
            end
        S_LP:
            if (!f_empty) begin
                if (w_par) begin l_no <= f_q[10:0]; st <= S_DEC; end
                else st <= S_IDLE;
            end
        S_DEC:
            if (acc_line) begin
                p_start <= 1'b1; s_seg <= 1'b1; s_idx <= 4'd0; s_last <= (nlast == 4'd0);
                p_len <= RESERVE_LINE ? rsv : 13'd6 + {2'b00, (nlast == 4'd0) ? llen : sl} + ((nlast == 4'd0) ? 13'd1 : 13'd0);
                sidx <= 4'd0; pad <= 1'b0; tmo <= 8'd0;
                sleft <= (nlast == 4'd0) ? llen : sl;
                st <= S_SST;
            end else st <= S_SKIP;
        S_SST:                              // p_start is on the port now: p_ok answers it
            if (p_ok) begin hk <= 3'd0; st <= S_HDR; end
            else begin
                if (dsince != 8'hff) dsince <= dsince + 8'd1;
                st <= S_SKIP;
            end
        S_HDR: begin
            p_en <= 1'b1; p_data <= hb; hk <= hk + 3'd1;
            if (hk == 3'd5) begin
                if (sidx == 4'd0) dsince <= 8'd0;
                st <= S_DATA;
            end
        end
        S_DATA:
            if (sleft == 11'd0) begin
                if (slast) st <= pad ? S_TRL : S_TAIL;
                else begin p_commit <= 1'b1; st <= S_NSEG; end
            end else if (pad) begin
                p_en <= 1'b1; p_data <= 8'h00; sleft <= sleft - 11'd1;
            end else if (w_dat) begin
                p_en <= 1'b1; p_data <= w_byte; sleft <= sleft - 11'd1; tmo <= 8'd0;
            end else if (end_w) begin
                // EAV before line_len bytes: SHORT (unless the LLC side lost data: LOST only)
                l_flags <= l_flags | w_arg | ((w_arg & 8'h40) ? 8'h00 : 8'h01); pad <= 1'b1;
            end else if (w_ctl) begin
                l_flags <= l_flags | 8'h04; pad <= 1'b1;          // a new line/field: NOEAV
            end else if (f_empty) begin
                tmo <= tmo + 8'd1;
                if (tmo == TMO - 1) begin l_flags <= l_flags | 8'h20; pad <= 1'b1; end
            end
        S_NSEG: begin                       // the commit has been applied: open the next segment
            p_start <= 1'b1; p_len <= 13'd6 + {2'b00, sdl1} + ((sidx1 == nlast) ? 13'd1 : 13'd0);
            s_seg <= 1'b1; s_idx <= sidx1; s_last <= sidx1 == nlast;
            sidx <= sidx1; sleft <= sdl1;
            st <= S_NSOK;
        end
        S_NSOK:                             // always fits with RESERVE_LINE
            if (p_ok) begin hk <= 3'd0; st <= S_HDR; end
            else begin                      // the line is cut: counted as dropped
                if (dsince != 8'hff) dsince <= dsince + 8'd1;
                st <= S_SKIP;
            end
        S_TAIL:
            if (w_dat) l_flags <= l_flags | 8'h02;
            else if (end_w) begin l_flags <= l_flags | w_arg; st <= S_TRL; end
            else if (w_ctl) begin l_flags <= l_flags | 8'h04; st <= S_TRL; end
            else if (f_empty) begin
                tmo <= tmo + 8'd1;
                if (tmo == TMO - 1) begin l_flags <= l_flags | 8'h20; st <= S_TRL; end
            end
        S_TRL: begin
            p_en <= 1'b1; p_data <= l_flags; p_commit <= 1'b1;
            st <= S_IDLE;
        end
        S_SKIP:
            if (!f_empty && w_ctl) st <= S_IDLE;     // END popped, or a new line/field (not popped)
        S_FOK: begin
            hk <= 3'd0; pk <= 3'd0;
            fcnt <= fcnt + 16'd1;
            if (p_ok) st <= S_FHDR;
            else st <= S_FSKIP;
        end
        S_FHDR: begin
            p_en <= 1'b1; p_data <= hb; hk <= hk + 3'd1;
            if (hk == 3'd4) st <= S_FPAR;
        end
        S_FPAR:                             // vt[15:0], vt[31:16], lines: low byte, high byte each
            if (!f_empty) begin
                if (w_par) begin
                    p_en <= 1'b1; p_data <= pk[0] ? f_q[15:8] : f_q[7:0]; pk <= pk + 3'd1;
                    if (pk == 3'd5) begin hk <= 3'd0; st <= S_FTS; end
                end else begin p_abort <= 1'b1; st <= S_IDLE; end
            end
        S_FTS: begin
            p_en <= 1'b1; p_data <= hb; hk <= hk + 3'd1;
            if (hk == 3'd3) begin p_commit <= 1'b1; st <= S_IDLE; end
        end
        S_FSKIP:                            // dropped (counted by the FIFO): skip the parameters
            if (!f_empty) begin
                if (w_par) begin pk <= pk + 3'd1; if (pk == 3'd2) st <= S_IDLE; end
                else st <= S_IDLE;
            end
        S_RP:                               // RAWSYNC parameters go straight into rpos
            if (!f_empty) begin
                if (w_par) begin
                    // the LLC side re-syncs only at the start and after a loss
                    if (pk[0] == 1'b0) rpos[15:0] <= f_q[15:0];
                    else begin
                        if (rknown) rlost <= 1'b1;
                        rpos[31:16] <= f_q[15:0]; rknown <= 1'b1; st <= S_RADJ;
                    end
                    pk <= pk + 3'd1;
                end else st <= S_IDLE;
            end
        S_RADJ: begin                       // data resumes at the RAWSYNC pair + 2
            rpos <= rinc; pk <= pk + 3'd1;
            if (deci || pk[0]) st <= S_IDLE;
        end
        S_RHDR:
            if (hk == 3'd0 && !p_ok) begin
                rleft <= rlen; st <= S_RSKIP;    // no room: the chunk is dropped (counted by the FIFO)
            end else begin
                p_en <= 1'b1; p_data <= hb; hk <= hk + 3'd1;
                if (hk == 3'd6) begin rleft <= rlen; rlost <= 1'b0; st <= S_RDAT; end
            end
        S_RDAT, S_RSKIP:
            if (w_ctl) begin
                // RAWSYNC (or anything else) inside a chunk: a gap; abort it
                if (st == S_RDAT) p_abort <= 1'b1;
                rlost <= 1'b1; st <= S_IDLE;
            end else if (w_dat) begin
                if (st == S_RDAT) begin p_en <= 1'b1; p_data <= w_byte; end
                if (w_lastb) rpos <= rinc;
                rleft <= rleft - 12'd1;
                if (rleft == 12'd1) begin
                    if (st == S_RDAT) p_commit <= 1'b1;
                    st <= S_IDLE;
                end
            end
        default: st <= S_IDLE;
        endcase
    end
endmodule
