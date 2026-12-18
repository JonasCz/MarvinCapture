// acap_llc: the LLC side of acap (docs/handoff/acap-image.md section 4). BT.656 parser or raw
// sampler, writing 18-bit words into the clock-crossing FIFO (afifo):
//
//   [17:16] 00 data pair (b15:8 first byte, b7:0 second)    01 single data byte (b7:0)
//           10 control: b15:8 code, b7:0 argument           11 parameter (16 bits)
//   codes:  1 LINE   arg b0 F, b1 V, b2 PROT(SAV); 1 parameter: line in field (b10:0, 0x7ff unknown)
//           2 END    arg = line flags known here: b2 NOEAV, b3 PROT (the line's EAV or SAV),
//                    b4 FVCHG (F/V of the SAV differ from the line's own EAV, which precedes it), b6 LOST
//           3 FIELD  arg b0 F, b1 V, b3 first field start; parameters: vt[15:0], vt[31:16],
//                    lines in the previous field
//           4 RAWSYNC parameters vt[15:0], vt[31:16]: data resumes at pair vt + 2
//
// Byte counter bc counts every byte at the input stage since reset; vt = bc >> 1 (LLC/2 pairs, the
// rawcap time base). FIELD's vt = the pair of the EAV's XY byte. Data uses at most every other
// cycle; control words go out in the cycles without a data word. Data is written only while the
// FIFO has room for 8 more words (the rest is kept for control words); when data finds no room the
// line ends LOST, and new lines start only once the FIFO is below a quarter.
module acap_llc #(parameter integer CDC_AW = 8) (
    input  wire        clk,
    input  wire        arst,           // async: video side off
    input  wire [7:0]  vpo,            // from the IOE input register
    input  wire        m_raw,          // quasi-static mode bits (synchronised here)
    input  wire        m_test,
    input  wire        m_ntsc,
    input  wire        m_deci,
    input  wire        m_keep2,
    // FIFO write port
    output reg         w_en,
    output reg  [17:0] w_data,
    input  wire [CDC_AW:0] w_used,
    input  wire        w_rst,          // the FIFO's write side is in reset
    // to the BIT_CLK domain (audio stamps)
    output reg  [15:0] vt_gray,        // low 16 bits of vt, Gray code (audio stamps)
    output wire        alive            // LLC / 512 (for the "LLC running" detector)
);
    localparam integer DEPTH = 1 << CDC_AW;

    // reset: async assert, sync release
    reg [1:0] rs;
    always @(posedge clk or posedge arst)
        if (arst) rs <= 2'b11; else rs <= {rs[0], 1'b0};
    wire rst = rs[1] || w_rst;

    // quasi-static mode bits
    reg [4:0] ms1, ms2;
    always @(posedge clk) begin ms1 <= {m_keep2, m_deci, m_ntsc, m_test, m_raw}; ms2 <= ms1; end
    wire raw = ms2[0], test = ms2[1], ntsc = ms2[2], deci = ms2[3], keep2 = ms2[4];


    // input byte
    wire [7:0] gq;
    acap_gen656 u_gen (.clk(clk), .rst(rst || !test), .ntsc(ntsc), .q(gq));
    wire [7:0] b_in = test ? gq : vpo;

    reg [32:0] bc;                         // byte index of b_in
    wire [31:0] vt = bc[32:1];
    assign alive = bc[8];
    always @(posedge clk) begin
        if (rst) bc <= 33'd0; else bc <= bc + 33'd1;
        vt_gray <= vt[15:0] ^ (vt[15:0] >> 1);
    end

    wire room_data = w_used < DEPTH - 8;
    wire room_ctl  = w_used < DEPTH - 1;
    wire below_q   = w_used < DEPTH / 4;

    // ------------------------------------------------------------ BT.656 parser
    reg [7:0] h0, h1, h2, h3, h4;
    reg       a0, a1, a2, a3, a4;          // tag: byte is active-line data
    reg       act;
    wire      code = (h3 == 8'hff) && (h2 == 8'h00) && (h1 == 8'h00) && !raw;
    wire      cf = h0[6], cv = h0[5], chh = h0[4];
    wire      prot_ok = h0[7] && (h0[3] == (cv ^ chh)) && (h0[2] == (cf ^ chh)) &&
                        (h0[1] == (cf ^ cv)) && (h0[0] == (cf ^ cv ^ chh));
    wire      eav = code && chh;
    wire      sav = code && !chh;

    reg [10:0] lcnt;                       // line in field (EAVs since the field start)
    reg        lknown, fknown, fprev, ffirst;
    reg [10:0] dcnt;                       // data bytes of the current line
    reg        l_f, l_v, l_prot, l_lost, skipping;
    reg        e_f, e_v, e_prot, l_fvc;              // F/V/protection of the last EAV (it starts the line)
    reg [7:0]  e_flags;                    // END argument being built
    reg        pf_have;
    reg [7:0]  pf_b;

    // sequencer
    localparam Q_IDLE = 4'd0, Q_W1 = 4'd1, Q_FL = 4'd2, Q_END = 4'd3, Q_FLD = 4'd4, Q_P1 = 4'd5,
               Q_P2 = 4'd6, Q_P3 = 4'd7, Q_LINE = 4'd8, Q_LP = 4'd9, Q_RS = 4'd10, Q_RP1 = 4'd11,
               Q_RP2 = 4'd12;
    reg [3:0]  q;
    reg        fld_pend;
    reg [7:0]  fld_arg;
    reg [31:0] pv;                         // FIELD's vt (BT.656) or RAWSYNC's resume pair (raw)
    reg [15:0] fld_lines;
    reg [7:0]  line_arg;
    reg [10:0] line_no;
    reg        end_pend;                   // an END (e_flags) is to be sent by the sequence

    // data word of this cycle (BT.656: from the pair former; raw: from the sampler)
    reg        d_push;
    reg [17:0] d_word;

    // raw sampler state
    reg        r_sync;                     // waiting to (re)send RAWSYNC; data not written
    reg        r_wait;                     // RAWSYNC sent: data resumes at pair r_resume
    reg        r_have;
    reg [7:0]  r_b;

    // raw data flows once the pair announced by RAWSYNC begins (equality: no wrap problem)
    reg  [1:0] r_ps;                       // pair starts seen since RAWSYNC (data resumes at the 2nd)
    wire       r_go   = !r_sync && (!r_wait || (r_ps == 2'd1 && !bc[0]));
    wire       out_b  = a4;                // h4 is active data this cycle
    wire [10:0] dcnt_nx = dcnt + 11'd1;
    wire       noeav = act && out_b && (dcnt == 11'd2047);   // 2048-byte limit

    always @(*) begin
        d_push = 1'b0; d_word = 18'd0;
        if (!raw) begin
            if (out_b && pf_have && !l_lost && room_data) begin d_push = 1'b1; d_word = {2'b00, pf_b, h4}; end
        end else if (r_go) begin
            if (!deci) begin
                if (bc[0] && r_have) begin d_push = 1'b1; d_word = {2'b00, r_b, b_in}; end
            end else if (bc[0] == keep2 && r_have) begin
                d_push = 1'b1; d_word = {2'b00, r_b, b_in};
            end
        end
    end
    wire d_want = !raw ? (out_b && pf_have && !l_lost) :
                  (r_go && (deci ? (bc[0] == keep2) : bc[0]) && r_have);
    wire d_fail = d_want && !room_data;

    // control word of the sequencer
    reg        c_push;
    reg [17:0] c_word;
    always @(*) begin
        c_push = 1'b0; c_word = 18'd0;
        case (q)
        Q_FL:   if (pf_have) begin c_push = 1'b1; c_word = {2'b01, 8'h00, pf_b}; end
        Q_END:  begin c_push = 1'b1; c_word = {2'b10, 8'd2, e_flags}; end
        Q_FLD:  begin c_push = 1'b1; c_word = {2'b10, 8'd3, fld_arg}; end
        Q_P1:   begin c_push = 1'b1; c_word = {2'b11, pv[15:0]}; end
        Q_P2:   begin c_push = 1'b1; c_word = {2'b11, pv[31:16]}; end
        Q_P3:   begin c_push = 1'b1; c_word = {2'b11, fld_lines}; end
        Q_LINE: begin c_push = 1'b1; c_word = {2'b10, 8'd1, line_arg}; end
        Q_LP:   begin c_push = 1'b1; c_word = {2'b11, 5'd0, line_no}; end
        Q_RS:   if (below_q) begin c_push = 1'b1; c_word = {2'b10, 8'd4, 8'd0}; end
        Q_RP1:  begin c_push = 1'b1; c_word = {2'b11, pv[15:0]}; end
        Q_RP2:  begin c_push = 1'b1; c_word = {2'b11, pv[31:16]}; end
        default: ;
        endcase
    end
    wire c_go = c_push && !d_push && room_ctl;     // the control word is written this cycle

    always @(posedge clk) begin
        w_en <= 1'b0;
        if (d_push) begin w_en <= 1'b1; w_data <= d_word; end
        else if (c_go) begin w_en <= 1'b1; w_data <= c_word; end
    end

    always @(posedge clk) begin
        if (rst) begin
            h0 <= 8'h80; h1 <= 8'h80; h2 <= 8'h80; h3 <= 8'h80; h4 <= 8'h80;
            a0 <= 1'b0; a1 <= 1'b0; a2 <= 1'b0; a3 <= 1'b0; a4 <= 1'b0; act <= 1'b0;
            lcnt <= 11'd0; lknown <= 1'b0; fknown <= 1'b0; ffirst <= 1'b1; e_prot <= 1'b0; e_f <= 1'b0; e_v <= 1'b0;
            dcnt <= 11'd0; l_lost <= 1'b0; skipping <= 1'b0; pf_have <= 1'b0;
            q <= raw ? Q_RS : Q_IDLE; fld_pend <= 1'b0;
            r_sync <= 1'b1; r_wait <= 1'b0; r_have <= 1'b0;
        end else if (!raw) begin
            // ---------------- BT.656
            h0 <= b_in; h1 <= h0; h2 <= h1; h3 <= h2; h4 <= h3;
            a1 <= a0 && !eav && !sav && !noeav;
            a2 <= a1 && !eav && !sav && !noeav;
            a3 <= a2 && !eav && !sav && !noeav;
            a4 <= a3 && !eav && !sav && !noeav;
            // pair former (h4 / a4 = output byte)
            if (out_b && !noeav) begin
                dcnt <= dcnt_nx;
                if (d_fail) l_lost <= 1'b1;
                if (!l_lost && !d_fail) begin
                    if (pf_have) pf_have <= 1'b0; else begin pf_have <= 1'b1; pf_b <= h4; end
                end
            end
            if (q == Q_FL && c_go) pf_have <= 1'b0;
            if (noeav) begin
                // the line ran 2048 bytes without an EAV: end it
                act <= 1'b0; a0 <= 1'b0;
                e_flags <= {1'b0, l_lost, 1'b0, 1'b0, l_prot, 1'b1, 2'b00};
                if (l_lost) skipping <= 1'b1;
                q <= Q_W1;
            end else if (eav) begin
                a0 <= 1'b0; act <= 1'b0;
                if (act) begin
                    e_flags <= {1'b0, l_lost, 1'b0, l_fvc, l_prot, 1'b0, 2'b00};
                    if (l_lost) skipping <= 1'b1;
                end
                // line / field counting
                if (prot_ok) begin
                    if (fknown && cf != fprev) begin
                        fld_pend <= 1'b1;
                        fld_arg <= {4'd0, ffirst, 1'b0, cv, cf};
                        pv <= vt;                  // the pair after the XY's (a constant offset)
                        fld_lines <= ffirst ? 16'd0 : {5'd0, lcnt} + 16'd1;
                        ffirst <= 1'b0;
                        lcnt <= 11'd0; lknown <= 1'b1;
                    end else if (lcnt != 11'h7fe)
                        lcnt <= lcnt + 11'd1;
                    fprev <= cf; fknown <= 1'b1;
                end else if (lcnt != 11'h7fe)
                    lcnt <= lcnt + 11'd1;
                e_f <= cf; e_v <= cv; e_prot <= !prot_ok;
                // end sequence: wait, flush, END (if a line was open), FIELD (if F changed)
                if (act || (prot_ok && fknown && cf != fprev)) q <= Q_W1;
            end else if (sav) begin
                if (act) begin
                    // SAV without an EAV: end the open line, skip this one
                    act <= 1'b0; a0 <= 1'b0;
                    e_flags <= {1'b0, l_lost, 1'b0, l_fvc, l_prot, 1'b1, 2'b00};
                    if (l_lost) skipping <= 1'b1;
                    q <= Q_W1;
                end else if (q == Q_IDLE && !(skipping && !below_q) && room_ctl) begin
                    act <= 1'b1; a0 <= 1'b1;
                    l_f <= cf; l_v <= cv; l_prot <= !prot_ok || e_prot; l_lost <= 1'b0; dcnt <= 11'd0;
                    l_fvc <= (cf != e_f) || (cv != e_v);
                    skipping <= 1'b0;
                    line_arg <= {5'd0, !prot_ok || e_prot, cv, cf};
                    line_no <= lknown ? lcnt : 11'h7ff;
                    q <= Q_LINE;
                end else
                    a0 <= 1'b0;
            end else
                a0 <= act;
            // sequencer
            case (q)
            Q_W1:   q <= Q_FL;
            Q_FL:   if (!pf_have || c_go) q <= (end_pend ? Q_END : (fld_pend ? Q_FLD : Q_IDLE));
            Q_END:  if (c_go) q <= fld_pend ? Q_FLD : Q_IDLE;
            Q_FLD:  if (c_go) q <= Q_P1;
            Q_P1:   if (c_go) q <= Q_P2;
            Q_P2:   if (c_go) q <= Q_P3;
            Q_P3:   if (c_go) begin q <= Q_IDLE; fld_pend <= 1'b0; end
            Q_LINE: if (c_go) q <= Q_LP;
            Q_LP:   if (c_go) q <= Q_IDLE;
            default: if (q != Q_IDLE) q <= Q_IDLE;
            endcase
        end else begin
            // ---------------- raw
            if (r_go) r_wait <= 1'b0;
            if (r_wait && !bc[0] && r_ps != 2'd2) r_ps <= r_ps + 2'd1;
            if (d_push) r_have <= 1'b0;
            else if (r_go && (deci ? (bc[0] == keep2) : !bc[0])) begin
                // first byte of a word: full mode the pair's first byte; decimated a kept byte
                if (!deci || !r_have) begin r_have <= 1'b1; r_b <= b_in; end
            end
            if (d_fail) begin r_sync <= 1'b1; r_have <= 1'b0; q <= Q_RS; end
            case (q)
            Q_RS:  if (c_go) begin pv <= vt; r_wait <= 1'b1; r_ps <= 2'd0; q <= Q_RP1; end
            Q_RP1: if (c_go) q <= Q_RP2;
            Q_RP2: if (c_go) begin q <= Q_IDLE; r_sync <= 1'b0; r_have <= 1'b0; end
            default: ;
            endcase
        end
    end

    // END is sent only when a line was open (e_flags loaded at the same time)
    always @(posedge clk) begin
        if (rst) end_pend <= 1'b0;
        else if (!raw && (noeav || (eav && act) || (sav && act))) end_pend <= 1'b1;
        else if (q == Q_END && c_go) end_pend <= 1'b0;
    end

    // synthesis translate_off
    initial begin rs = 2'b11; q = 0; end
    // synthesis translate_on
endmodule
