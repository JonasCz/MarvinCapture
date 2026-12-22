// pkt_in: multi-stream IN packetizer for the FX2 slave FIFO (docs/reference/stream-format.md).
//
// N streams, each with its own record FIFO (rec_fifo), stream type, u32 sequence, drop counter and
// "first packet" flag. Producers write whole records into their stream's FIFO (rec_fifo semantics:
// start / bytes / commit, or dropped whole when there is no room). This block cuts the record
// streams into 512-byte packets:
//
//   0      b7:4 stream type, b3:2 fill quartile (the stream's FILLQ bit, else 0), b1 first packet since (re)start,
//          b0 records dropped since the previous packet
//   1      b7:4 design id, b3:0 format version (1)
//   2-5    u32 LE per-stream sequence
//   6-7    u16 LE: b9:0 offset of the first record boundary (relative to byte 8, 0x3ff = none),
//          b15:10 records dropped since this stream's previous packet (saturating at 63)
//   8-507  500 bytes of the stream's records; 0x00 pad bytes after a 1 ms flush
//   508-511 CRC-32 (zlib) over bytes 0-507, LE
//
// A stream is ready when it has 500 committed bytes, or committed bytes that have waited FLUSH IFCLK
// cycles (then the packet is completed with 0x00 pads). Lower stream index = higher priority.
// FLUSH_TICK = 1 (the dv image, to save the per-stream 16-bit timers): the wait is counted in rising
// edges of the `tick` input instead: ready after the second edge since the data started waiting, i.e.
// 1-2 tick periods (a 2-bit counter per stream; FLUSH is then unused).
// The offset is known before the payload is sent because the block tracks, per stream, where it is
// in the current record (state 0: at a boundary, 1: after header byte 0, 2: in the payload with
// `rem` bytes left); in state 1 it peeks at the head byte (length bits 7:0) through the show-ahead
// FIFO output.
//
// FILLQ bit i = 1 (stream i; acap / araw 1, dv 2 = stream 1 only; docs/reference/device-buffers.md): header
// byte 0 b3:2 = how full the stream's
// FIFO is when the packet starts, in quarters of its size (committed bytes: 0 below 1/4, 1 below 1/2, 2
// below 3/4, 3 from 3/4 up to full). A sample per packet: the host takes the peak and the average.
//
// FX2 side (section 1 of the spec): whole packets to EP2 (FIFOADR 00) or EP6 (FIFOADR 10). After
// each packet the other endpoint is addressed; a packet starts only when the "full" flag of the
// addressed FIFO is clear, else the other endpoint is addressed, and so on. After every FIFOADR change
// and every packet the flag is ignored for SETTLE cycles (counted from the state machine: FIFOADR
// reaches the pins 3 cycles after the state machine changes it, and the flag register adds 1, so
// SETTLE = 8 leaves 5 IFCLK for the FX2 flag).
// FIFOADR timing: it reaches the pins one IFCLK after the SLWR stage, so it never changes on the edge
// at which the FX2 samples the last SLWR of a packet (FX2 tFAH 10 ns hold), and it is stable for
// SETTLE cycles before the next SLWR (tSFA 25 ns setup).
// Polarities are fixed to the vendor firmware's (and rawcap's, measured): flags and strobes active
// high. SLRD and SLOE are held at 0 (inactive) by construction: SLOE active while FD drives would be
// bus contention. single_ep = EP2 only. FD is driven and SLWR can pulse only while `en`.
//
// Zero-length packet after idle (ZLP = 1, the dv image; docs/reference/fpga-dv.md#zero-length-packet-after-idle). With
// ZLP = 0 (the default) `pktend` is constant 0 and nothing else changes. With ZLP = 1 and `zlp_en`:
// a host that reads in transfers of several packets (e.g. 4 KiB = 8 packets) would wait for the rest
// of a transfer while the stream is idle; a zero-length IN packet ends it. Rule: once no packet has
// started for at least one full `tick` period (two rising edges of tick since the last packet
// start: 1-2 periods), no stream is ready, and an endpoint got a data packet since its last ZLP
// (`zd`), PKTEND is pulsed once for that endpoint (FIFOADR of it, its "full" flag clear). Both
// endpoints are served (the host reads EP2 and EP6 at the same time and either may hold a partial
// transfer): the current one first, then FIFOADR switches to the other one. One ZLP per endpoint per
// idle period (zd is set again only by a data packet). PKTEND goes through the same pin stage as
// SLWR: never in the cycle of an SLWR (a ZLP needs !ready, a packet needs ready, and SETTLE cycles
// follow both), FIFOADR stable for SETTLE cycles before and after it (tSFA/tFAH as SLWR; tSPE 14.6 ns
// setup like SLWR's 10.4 ns), the FX2 write side empty (whole packets only: AUTOIN has committed the
// last one). The FX2 sends the ZLP only with EPxFIFOCFG.ZEROLENIN = 1; with 0 the pulse is ignored.
module pkt_in #(
    parameter integer      N         = 2,
    parameter [4*N-1:0]    STYPES    = 8'h67,       // stream i type = STYPES[4i+3:4i]
    parameter [4*N-1:0]    AWS       = 8'h99,       // stream i FIFO = 2^AWS[4i+3:4i] bytes (9 = one M4K)
    parameter [3:0]        DESIGN_ID = 4'he,
    parameter [3:0]        FMT_VER   = 4'h1,
    parameter integer      FLUSH     = 30000,       // 1 ms at 30 MHz
    parameter integer      SETTLE    = 8,
    parameter integer      PATCH     = 0,           // rec_fifo PATCH variant (p_off / p_clen used)
    parameter integer      ZLP       = 0,           // 1: zero-length packet after idle (header comment)
    parameter integer      FLUSH_TICK = 0,          // 1: the flush wait in `tick` edges (header comment)
    parameter integer      FILLQ     = 0,           // bit i: stream i's fill quartile in header byte 0 b3:2 (header comment)
    parameter integer      F5K       = 0            // bit i: stream i's FIFO is rec_fifo5k (5,120 bytes, dv; AWS[i] must be 12, no PATCH)
) (
    input  wire            clk,
    input  wire            rst,
    input  wire            en,             // reg 04 b0: streams enabled
    // reg 05
    input  wire [1:0]      flag_sel,       // 0 = FLAGB, 1 = FLAGA, 2 = FLAGC
    input  wire            single_ep,      // EP2 only
    // debug: FIFOADR pins forced to adr_val for every packet (no alternation; packets counted as EP2).
    // Change adr_val only while streams are off (no FIFOADR setup/hold guarantee otherwise).
    input  wire            adr_force,
    input  wire [1:0]      adr_val,
    // FX2 pins
    input  wire            flaga,
    input  wire            flagb,
    input  wire            flagc,
    output reg  [7:0]      fd_out,
    output reg             fd_oe,
    output reg             slwr,
    output reg             slrd,
    output reg             sloe,
    output reg  [1:0]      fifoadr,
    output reg             pktend,         // ZLP = 1 only (else constant 0)
    input  wire            zlp_en,         // ZLP = 1: zero-length packets after idle enabled
    input  wire            tick,           // ZLP / FLUSH_TICK: time base (e.g. an uptime counter bit)
    // producers (flattened per stream)
    input  wire [N-1:0]    p_start,
    input  wire [13*N-1:0] p_len,
    output wire [N-1:0]    p_ok,
    input  wire [N-1:0]    p_en,
    input  wire [8*N-1:0]  p_data,
    input  wire [13*N-1:0] p_off,          // PATCH only (leave unconnected otherwise)
    input  wire [13*N-1:0] p_clen,         // PATCH only
    input  wire [N-1:0]    p_commit,
    input  wire [N-1:0]    p_abort,
    // status
    output reg             pkt_sent,       // pulse per packet
    output reg             pkt_ep,         // with pkt_sent: 0 = the packet went to EP2, 1 = EP6
    output wire [N-1:0]    p_drop,         // pulse per dropped record, per stream
    output reg             ep_now          // 0 = EP2, 1 = EP6 (FSM side)
);
    wire clr = rst || !en;

    // ------------------------------------------------------------ flag input
    reg full_r;
    always @(posedge clk) begin
        case (flag_sel)
        2'd1:    full_r <= flaga;
        2'd2:    full_r <= flagc;
        default: full_r <= flagb;
        endcase
    end

    // ------------------------------------------------------------ time base (ZLP, FLUSH_TICK)
    reg  tk_d;
    wire tk = tick && !tk_d;                // a rising edge of tick
    always @(posedge clk) tk_d <= tick;

    // ------------------------------------------------------------ central state (declared early)
    localparam S_SEL = 1'b0, S_PKT = 1'b1;
    reg        st;
    reg [9:0]  k;
    reg [3:0]  sc;
    reg [2:0]  cur;
    reg [8:0]  budget;
    wire       start;                       // a packet starts this cycle (for stream `sel`)
    reg  [2:0] sel;
    wire       popping = (st == S_PKT) && (k >= 10'd8) && (k < 10'd508) && (budget != 9'd0);

    // ------------------------------------------------------------ per-stream blocks
    wire [N-1:0]    ready;
    wire [13*N-1:0] avail_b;               // 13 bits: a 4 KB FIFO (AW = 12) can hold 4096
    wire [8*N-1:0]  q_b;
    wire [32*N-1:0] seq_b;
    wire [6*N-1:0]  dcnt_b;
    wire [N-1:0]    first_b;
    wire [10*N-1:0] off_b;
    wire [2*N-1:0]  fq_b;                  // fill quartile per stream (FILLQ)

    genvar i;
    generate for (i = 0; i < N; i = i + 1) begin : g
        localparam integer AW = AWS[4*i+3:4*i];
        wire [AW:0] avail;
        wire [7:0]  q;
        wire        pop = popping && (cur == i);
        wire        me_start = start && (sel == i);

        if (F5K[i]) begin : g_5k
        rec_fifo5k u_fifo (
            .clk(clk), .clr(clr), .wr_start(p_start[i]), .wr_len(p_len[13*i+12:13*i]), .wr_ok(p_ok[i]),
            .wr_en(p_en[i]), .wr_data(p_data[8*i+7:8*i]), .wr_commit(p_commit[i]), .drop(p_drop[i]),
            .rd_avail(avail), .rd_pop(pop), .rd_q(q));
        end else begin : g_p2
        rec_fifo #(.AW(AW), .PATCH(PATCH)) u_fifo (
            .clk(clk), .clr(clr),
            .wr_start(p_start[i]), .wr_len(p_len[13*i+12:13*i]), .wr_ok(p_ok[i]),
            .wr_en(p_en[i]), .wr_data(p_data[8*i+7:8*i]),
            .wr_off(p_off[13*i+12:13*i]), .wr_clen(p_clen[13*i+12:13*i]),
            .wr_commit(p_commit[i]), .wr_abort(p_abort[i]), .drop(p_drop[i]), .open(),
            .rd_avail(avail), .rd_pop(pop), .rd_q(q));
        end

        // flush timer: committed data waiting without a packet
        wire       expired;
        if (FLUSH_TICK == 0) begin : g_ft
            reg [15:0] tmr;
            assign expired = tmr >= FLUSH - 1;
            always @(posedge clk) begin
                if (clr || avail == 0 || me_start) tmr <= 16'd0;
                else if (!expired) tmr <= tmr + 16'd1;
            end
        end else begin : g_fk
            reg [1:0] fz;                   // tick edges while waiting (saturates at 2)
            assign expired = fz[1];
            always @(posedge clk) begin
                if (clr || avail == 0 || me_start) fz <= 2'd0;
                else if (tk && !fz[1]) fz <= fz + 2'd1;
            end
        end
        assign ready[i] = (avail >= 500) || (avail != 0 && expired);

        // sequence, first flag, drops since the previous packet
        reg [31:0] seq;
        reg        first;
        reg [5:0]  dcnt;
        always @(posedge clk) begin
            if (clr) begin
                seq <= 32'd0; first <= 1'b1; dcnt <= 6'd0;
            end else if (me_start) begin
                seq <= seq + 32'd1; first <= 1'b0; dcnt <= p_drop[i] ? 6'd1 : 6'd0;
            end else if (p_drop[i] && dcnt != 6'd63)
                dcnt <= dcnt + 6'd1;
        end

        // record position (see the header comment)
        reg [1:0]  pst;
        reg [3:0]  phi;
        reg [11:0] rem;
        always @(posedge clk) begin
            if (clr) begin
                pst <= 2'd0;
            end else if (pop) begin
                case (pst)
                2'd0: if (q != 8'd0) begin phi <= q[3:0]; pst <= 2'd1; end
                2'd1: if ({phi, q} == 12'd0) pst <= 2'd0;
                      else begin rem <= {phi, q}; pst <= 2'd2; end
                default: begin rem <= rem - 12'd1; if (rem == 12'd1) pst <= 2'd0; end
                endcase
            end
        end
        wire [12:0] t1 = {1'b0, phi, q} + 13'd1;
        assign off_b[10*i+9:10*i] =
            (pst == 2'd0) ? 10'd0 :
            (pst == 2'd1) ? ((t1 < 13'd500) ? t1[9:0] : 10'h3ff) :
                            ((rem < 12'd500) ? rem[9:0] : 10'h3ff);

        assign avail_b[13*i+12:13*i] = avail;
        if (F5K[i]) begin : g_q5                 // quarters of 5,120 bytes: 1,280 = 5 x 256
            wire [4:0] ah = avail[AW:AW-4];
            assign fq_b[2*i+1:2*i]   = !FILLQ[i] ? 2'd0 : {ah >= 5'd10, (ah >= 5'd15) || (ah >= 5'd5 && ah < 5'd10)};
        end else begin : g_q2
            assign fq_b[2*i+1:2*i]   = !FILLQ[i] ? 2'd0 : avail[AW] ? 2'd3 : avail[AW-1:AW-2];
        end
        assign q_b[8*i+7:8*i]        = q;
        assign seq_b[32*i+31:32*i]   = seq;
        assign dcnt_b[6*i+5:6*i]     = dcnt;
        assign first_b[i]            = first;
    end endgenerate

    // ------------------------------------------------------------ stream choice (lowest index first)
    reg any;
    integer j;
    always @(*) begin
        any = 1'b0; sel = 3'd0;
        for (j = N - 1; j >= 0; j = j - 1)
            if (ready[j]) begin any = 1'b1; sel = j; end
    end

    wire   one_ep = single_ep || adr_force;
    assign start = (st == S_SEL) && (sc == 4'd0) && any && !full_r && !(one_ep && ep_now);

    // ------------------------------------------------------------ zero-length packet after idle (ZLP)
    reg  [1:0] zd;                          // EP2 / EP6: a data packet since that endpoint's last ZLP
    reg  [1:0] zi;                          // tick rising edges since the last packet start (sat. 2)
    wire       zgo  = (ZLP != 0) && zlp_en && zi[1] && !any;
    wire       zcur = ep_now ? zd[1] : zd[0];
    wire       zoth = ep_now ? zd[0] : zd[1];
    always @(posedge clk) begin
        if (ZLP == 0 || clr || start) zi <= 2'd0;
        else if (tk && !zi[1]) zi <= zi + 2'd1;
    end

    wire [12:0] s_avail = avail_b[13*sel +: 13];
    wire [31:0] s_seq   = seq_b[32*sel +: 32];
    wire [5:0]  s_dcnt  = dcnt_b[6*sel +: 6];
    wire [9:0]  s_off   = off_b[10*sel +: 10];
    wire [3:0]  s_type  = STYPES[4*sel +: 4];
    wire [1:0]  s_fq    = fq_b[2*sel +: 2];
    wire [7:0]  c_q     = q_b[8*cur +: 8];

    // ------------------------------------------------------------ packet state machine
    reg  [63:0] hdr;
    reg  [31:0] crc;
    reg  [7:0]  ob;
    reg         owe, oep, ope;
    reg         oep2;                       // FIFOADR one stage behind SLWR (hold after the last SLWR)
    reg  [7:0]  b;
    wire [31:0] crc_nx;
    crc32_8 u_crc (.crc_in((k == 10'd0) ? 32'hffffffff : crc), .d(b), .crc_out(crc_nx));

    always @(*) begin
        if (k < 10'd8)        b = hdr[63:56];
        else if (k < 10'd508) b = (budget != 9'd0) ? c_q : 8'h00;
        else case (k[1:0])
            2'd0:    b = ~crc[7:0];
            2'd1:    b = ~crc[15:8];
            2'd2:    b = ~crc[23:16];
            default: b = ~crc[31:24];
        endcase
    end

    always @(posedge clk) begin
        owe <= 1'b0;
        ope <= 1'b0;
        pkt_sent <= 1'b0;
        oep <= ep_now;
        if (clr) begin
            st <= S_SEL; k <= 10'd0; sc <= SETTLE; ep_now <= 1'b0; zd <= 2'b00;
        end else if (st == S_SEL) begin
            if (sc != 4'd0) sc <= sc - 4'd1;
            else if (one_ep && ep_now) begin
                ep_now <= 1'b0; sc <= SETTLE;
            end else if (start) begin
                cur <= sel;
                hdr <= {s_type, s_fq, first_b[sel], s_dcnt != 6'd0,
                        DESIGN_ID, FMT_VER,
                        s_seq[7:0], s_seq[15:8], s_seq[23:16], s_seq[31:24],
                        s_off[7:0], s_dcnt, s_off[9:8]};
                budget <= (s_avail >= 13'd500) ? 9'd500 : s_avail[8:0];
                k <= 10'd0;
                st <= S_PKT;
            end else if (any && full_r && !one_ep) begin
                ep_now <= ~ep_now; sc <= SETTLE;
            end else if (zgo && zcur && !full_r) begin          // ZLP to the addressed endpoint
                ope <= 1'b1; sc <= SETTLE;
                if (ep_now) zd[1] <= 1'b0; else zd[0] <= 1'b0;
            end else if (zgo && zoth && !one_ep) begin          // then the other one
                ep_now <= ~ep_now; sc <= SETTLE;
            end
        end else begin
            owe <= 1'b1;
            ob  <= b;
            if (k < 10'd508) crc <= crc_nx;
            if (k < 10'd8) hdr <= {hdr[55:0], 8'h00};
            if (popping) budget <= budget - 9'd1;
            k <= k + 10'd1;
            if (k == 10'd511) begin
                st <= S_SEL; sc <= SETTLE; pkt_sent <= 1'b1; pkt_ep <= ep_now;
                if (ZLP != 0) begin if (ep_now) zd[1] <= 1'b1; else zd[0] <= 1'b1; end
                ep_now <= one_ep ? 1'b0 : ~ep_now;
            end
        end
    end

    // synthesis translate_off
    initial begin owe = 1'b0; slwr = 1'b0; fd_oe = 1'b0; pkt_sent = 1'b0; oep2 = 1'b0; ope = 1'b0; pktend = 1'b0;
                  zd = 2'b00; zi = 2'd0; tk_d = 1'b0; end
    // synthesis translate_on

    // ------------------------------------------------------------ pin stage (IOE registers)
    always @(posedge clk) begin
        fd_oe   <= en && !rst;
        fd_out  <= ob;
        slwr    <= owe && en && !rst;        // no SLWR pulse once streams are disabled
        pktend  <= (ZLP != 0) && ope && en && !rst;
        slrd    <= 1'b0;
        sloe    <= 1'b0;
        oep2    <= oep;
        fifoadr <= adr_force ? adr_val : {oep2, 1'b0};
    end
endmodule
