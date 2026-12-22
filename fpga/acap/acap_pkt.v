// acap_pkt: packetizer of acap / araw. Video: one record stream (acap_fifo) in 512-byte packets
// (docs/reference/stream-format.md#packet) to EP2 and EP6 alternately. Audio: finished 64-byte packets
// (acap_aud) by one of two routes (register 05 b4, `direct`), each only between two video packets:
//   0  CPU: the FX2's 8051 reads them off FD (port B) while SLWR stays low:
//        SLRD high     a packet waits            (SLRD: pad 127, the FX2's RDY0)
//        PA7 high      the CPU has room          (pad 124)
//        SLRD low      the bus is free, byte 0 is on FD
//        PA7 low       start: from here one byte per 16 clocks
//      The CPU's loop of 4 instruction cycles per byte runs from its own PA7 edge (the same 48 MHz).
//      If PA7 stays high for TMO clocks the bus goes back to video; the packet is kept, and PA7 must
//      have been low before the next request counts (so a stuck PA7 costs one timeout, not the bus).
//      The latency from the PA7 edge to the byte clock is part of the interface: the firmware samples in
//      the middle of the bytes (hardware 2026-12-22: ~9.5 clocks after a byte starts). Do not change it.
//   1  direct: to EP6, 8 of them per USB packet; video on EP2 only. EP6 full: again after a tick.
// FD / SLWR / FIFOADR are registered; FIFOADR leads SLWR by SETTLE clocks after a change.
module acap_pkt #(
    parameter [3:0]   DESIGN_ID = 4'd2,
    parameter [3:0]   FMT_VER   = 4'd2,
    parameter integer QUARTER   = 11,        // a quarter of the video FIFO in units of 128 bytes
    parameter integer FLUSH     = 48000,     // clocks until a partly filled packet goes out
    parameter integer TMO       = 480,       // CPU route: longest wait for PA7 low
    parameter [3:0]   SETTLE    = 4'd8       // clocks from a FIFOADR change or a packet's end until the full flag counts:
                                             // 3 to the pins, 4 for the FX2, 1 register (acap_diag: one pin stage more, 9)
) (
    input  wire        clk,
    input  wire        clr,
    input  wire        en,                   // drive FD, strobes allowed
    input  wire [1:0]  flag_sel,
    input  wire        direct,
    input  wire        flaga, flagb, flagc,
    input  wire        pa7,                  // FX2 PA7 (asynchronous here)
    input  wire        tick,                 // every 256 clocks
    output reg  [7:0]  fd_out,
    output reg         fd_oe,
    output reg         slwr,
    output reg         slrd,
    output reg  [1:0]  fifoadr,
    // video
    input  wire [12:0] avail,
    input  wire [7:0]  q,
    output wire        pop,
    input  wire        drop,                 // a record was not written
    // audio
    input  wire        a_rdy,
    input  wire [7:0]  a_q,
    output wire        a_pop,
    output reg         a_bus,                // CPU route: FD belongs to the CPU (acap_diag's injector keeps off)
    // counters
    output reg         pkt_sent,
    output reg         pkt_ep
);
    localparam [2:0] IDLE = 3'd0, VID = 3'd1, DSET = 3'd2, DAUD = 3'd3, BWAIT = 3'd4, BRUN = 3'd5;
    reg [2:0]  st;
    reg [9:0]  k;
    reg [3:0]  sc;
    reg        ep;

    reg full_r;
    always @(posedge clk) full_r <= flag_sel == 2'd1 ? flaga : flag_sel == 2'd2 ? flagc : flagb;

    // ---- CPU route: PA7
    reg p7a, p7b, p7c, p7_low;               // p7_low: PA7 was low since the last request
    always @(posedge clk) begin
        p7a <= pa7; p7b <= p7a; p7c <= p7b;
        if (clr || direct) p7_low <= 1'b0;
        else if (!p7b) p7_low <= 1'b1;
        else if (st == BWAIT) p7_low <= 1'b0;
        slrd <= en && !clr && !direct && a_rdy && st != BWAIT && st != BRUN;
    end
    wire creq = !direct && a_rdy && p7b && p7_low;

    // ---- video packet
    reg  [8:0] budget;
    wire vpop = st == VID && k >= 10'd8 && k < 10'd508 && budget != 9'd0;
    assign pop = vpop;
    reg [15:0] tmr;
    wire expired = tmr >= FLUSH - 1;
    wire ready = avail >= 13'd500 || (avail != 13'd0 && expired);
    reg  a_wait;                             // direct: EP6 was full, try again after a tick
    wire dreq  = direct && a_rdy && !a_wait;
    wire idle  = st == IDLE && sc == 4'd0;
    wire start = idle && !creq && !dreq && ready && !full_r && !(direct && ep);
    always @(posedge clk)
        if (clr || avail == 13'd0 || start) tmr <= 16'd0;
        else if (!expired) tmr <= tmr + 16'd1;

    reg [31:0] seq;
    reg        first;
    reg [5:0]  dcnt;
    always @(posedge clk)
        if (clr) begin seq <= 32'd0; first <= 1'b1; dcnt <= 6'd0; end
        else if (start) begin seq <= seq + 32'd1; first <= 1'b0; dcnt <= {5'd0, drop}; end
        else if (drop && dcnt != 6'd63) dcnt <= dcnt + 6'd1;

    // record tracking for the packet header's first-record offset
    reg [1:0]  pst;
    reg [3:0]  phi;
    reg [11:0] rem;
    always @(posedge clk)
        if (clr) pst <= 2'd0;
        else if (vpop) case (pst)
            2'd0: if (q != 8'd0) begin phi <= q[3:0]; pst <= 2'd1; end
            2'd1: if ({phi, q} == 12'd0) pst <= 2'd0; else begin rem <= {phi, q}; pst <= 2'd2; end
            default: begin rem <= rem - 12'd1; if (rem == 12'd1) pst <= 2'd0; end
        endcase
    wire [12:0] t1  = {1'b0, phi, q} + 13'd1;
    wire [9:0]  off = pst == 2'd0 ? 10'd0
                    : pst == 2'd1 ? (t1 < 13'd500 ? t1[9:0] : 10'h3ff)
                    :               (rem < 12'd500 ? rem[9:0] : 10'h3ff);
    wire [5:0]  a7  = avail[12:7];           // fill quartile
    wire [1:0]  fq  = a7 >= 3 * QUARTER ? 2'd3 : a7 >= 2 * QUARTER ? 2'd2 : a7 >= QUARTER ? 2'd1 : 2'd0;

    reg  [63:0] hdr;
    reg  [31:0] crc;
    wire [31:0] crc_nx;
    reg  [7:0]  b;
    crc32_8 u_crc (.crc_in(k == 10'd0 ? 32'hffffffff : crc), .d(b), .crc_out(crc_nx));
    always @(*)
        if (st != VID)          b = a_q;
        else if (k < 10'd8)     b = hdr[63:56];
        else if (k < 10'd508)   b = budget != 9'd0 ? q : 8'h00;
        else case (k[1:0])
            2'd0:    b = ~crc[7:0];
            2'd1:    b = ~crc[15:8];
            2'd2:    b = ~crc[23:16];
            default: b = ~crc[31:24];
        endcase

    assign a_pop = st == DAUD || (st == BRUN && k[3:0] == 4'd15);

    reg [7:0] ob;
    reg       owe;
    reg [1:0] adr1, adr2;
    always @(posedge clk) begin
        owe <= 1'b0; pkt_sent <= 1'b0;
        ob  <= b;
        a_bus <= st == BWAIT || st == BRUN;
        adr1 <= {ep || st == DSET || st == DAUD, 1'b0};
        if (tick) a_wait <= 1'b0;
        if (clr) begin
            st <= IDLE; k <= 10'd0; sc <= SETTLE; ep <= 1'b0; a_wait <= 1'b0;
        end else case (st)
        IDLE: begin
            k <= 10'd0;
            if (sc != 4'd0) sc <= sc - 4'd1;
            else if (creq) st <= BWAIT;
            else if (dreq) begin st <= DSET; sc <= SETTLE; end
            else if (direct && ep) begin ep <= 1'b0; sc <= SETTLE; end
            else if (start) begin
                hdr <= {4'h3, fq, first, dcnt != 6'd0, DESIGN_ID, FMT_VER, seq[7:0], seq[15:8], seq[23:16],
                        seq[31:24], off[7:0], dcnt, off[9:8]};
                budget <= avail >= 13'd500 ? 9'd500 : avail[8:0];
                st <= VID;
            end else if (ready && full_r && !direct) begin ep <= ~ep; sc <= SETTLE; end
        end
        VID: begin
            owe <= 1'b1; k <= k + 10'd1;
            if (k < 10'd508) crc <= crc_nx;
            if (k < 10'd8) hdr <= {hdr[55:0], 8'h00};
            if (vpop) budget <= budget - 9'd1;
            if (k == 10'd511) begin
                st <= IDLE; sc <= SETTLE; pkt_sent <= 1'b1; pkt_ep <= ep; ep <= !direct && !ep;
            end
        end
        DSET: begin
            k <= 10'd0;
            if (sc != 4'd0) sc <= sc - 4'd1;
            else if (full_r) begin st <= IDLE; sc <= SETTLE; a_wait <= 1'b1; end
            else st <= DAUD;
        end
        DAUD: begin
            owe <= 1'b1; k <= k + 10'd1;
            if (k[5:0] == 6'd63) begin st <= IDLE; sc <= SETTLE; end
        end
        BWAIT: begin                         // byte 0 on FD
            k <= k + 10'd1;
            if (!p7c) begin k <= 10'd0; st <= BRUN; end
            else if (k == TMO) st <= IDLE;
        end
        BRUN: begin
            k <= k + 10'd1;
            if (k == 10'd1023) begin st <= IDLE; sc <= SETTLE; end
        end
        default: st <= IDLE;
        endcase
    end
    always @(posedge clk) begin
        fd_oe <= en; fd_out <= ob; slwr <= owe && en; adr2 <= adr1; fifoadr <= adr2;
    end
    // synthesis translate_off
    initial begin owe = 0; slwr = 0; slrd = 0; fd_oe = 0; st = 0; a_bus = 0; fd_out = 0; ob = 0; end
    // synthesis translate_on
endmodule
