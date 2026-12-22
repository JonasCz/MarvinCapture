// pci_model (simulation only): a FW3226-like PCI agent and a bus contention checker
// (docs/reference/fpga-dv.md#bus-safety).
//
// fw3226_model: target + bus master on the shared PCI wires (true AD order).
//   Target: type-0 configuration cycles when IDSEL is high in the address phase (AD[1:0] = 00),
//   memory cycles to BAR0 (2 KB) when Command.MemEnable. DEVSEL# on edge A + DEVSEL_CLK
//   (1 fast, 2 medium, 3 slow), TW extra wait states, then TRDY# (with STOP# if the master wants a
//   burst: one data phase per transaction). Test knobs (set by the bench): retry_next = Retry the
//   next n accesses; hang = claim and never answer (until the master leaves).
//   Config space: 00 IDs, 04 command (RW mask 0x0146) / status 0x0210, 08 class 0x0C0010 + REV,
//   0C latency timer (RW 15:8), 10 BAR0 (RW mask 0xfffff800), 2C subsystem, 3C int line RW / pin 1.
//   OHCI registers: 000 Version 0x01010010, 018 ConfigROMhdr RW, 01C BusID "1394",
//   050/054 HCControl set/clear, 080 IntEvent (RO 0), 088/08C IntMask set/clear; IR context 0:
//   400/404 ContextControl set/clear, 40C CommandPtr, 410 ContextMatch; others read 0.
// IR DMA (dv phase 2; docs/reference/fpga-dv.md#isochronous-receive): context 0 in buffer-fill + isochHeader
//   mode, as OHCI 1.1 / the FW322 data sheet describe it. The bench hands received packets to the
//   4 KB IR FIFO (task ir_rx: header quadlet + payload; a packet that does not fit is lost and counted,
//   ir_lost, as the real FIFO overflowing). While run is set and the FIFO holds a packet the engine
//   uses the master stub: it reads the current INPUT_MORE descriptor (4 quadlets; again for every
//   packet when ir_refetch = 1, taking resCount from it, as the data sheet's 3.4.2 suggests), writes
//   header, payload and trailer (xferStatus = ContextControl[15:0] with event 0x11, or ir_bad_evt for
//   one packet; timeStamp = a cycle count) at dataAddress + (reqCount - resCount), moves to the
//   branch descriptor when the buffer is full (status writeback resCount 0 first), and writes the
//   status (xferStatus, resCount) to the descriptor after each packet. ir_ar_every = n: after every
//   n packets also a 2-quadlet write into region 2 (AR-like traffic between the packets).
//   A descriptor that is not INPUT_MORE / b = 3, or a branch with Z = 0, makes the context dead.
//   FIFO overflow (ir_ovf_mode, hardware round 8): 0 = a packet that does not fit is lost whole;
//   1 = as the FW3226 did on hardware: the packet that overflows is CUT (its header and the payload
//   quadlets that fit are kept), the DMA writes the rest of its payload as a repeated fill quadlet
//   {16'h0014, timeStamp} (xferStatus-like, run clear) and the same quadlet as the trailer, plus
//   ir_ovf_extra more fill quadlets after it; then the next ir_ovf_silence packets are lost whole
//   (counted in ir_lost); 2 = cut, no fill and no trailer (the next packet's header follows the cut
//   payload at once). ir_cuts counts the cut packets.
//   Master stub: dma_* job registers set by the bench; needs Command.BusMaster and GNT# (sampled),
//   bursts n quadlets, honours disconnect / retry (restarts at the next address after an idle
//   clock), master abort ends the job with dma_err. Parks on AD/C/BE# while GNT# is asserted on an
//   idle bus. In reset (prst_n low) everything is released. irdy_wait (bench knob) = IRDY# wait
//   states at the first data phase of each transaction (FRAME# stays asserted until IRDY# is).
// IT DMA (dvout phase 3; docs/reference/fpga-dv.md#the-dvout-image): context 0, 200/204 ContextControl
//   set/clear (cycleMatchEnable 31, cycleMatch 30:16, run 15, wake 12; active 10, dead 11 read), 20C
//   CommandPtr. Inert until run is set. A bus cycle every it_cyc_clk clocks (it_cycle counts them:
//   seconds * 8000 + count; it_pause = that many cycle starts suppressed: a bus reset; the cycle timer
//   runs on, the packets wait, logged "R cycle"). While running the engine
//   fetches descriptor blocks ahead (at most it_ahead packets fetched and not yet sent, and the 4 KB IT
//   FIFO): 12 quadlets (OUTPUT_MORE_IMMEDIATE key 2 reqCount 8 + immediate header + OUTPUT_LAST b = 3,
//   checked; Z of the branch must be 3; dataLength == reqCount), then reqCount bytes from dataAddress,
//   and follows the branch. With cycleMatchEnable nothing is sent before the cycle whose 2 low seconds
//   bits and count equal cycleMatch (then the bit clears). At each cycle start one fetched packet goes
//   out (logged to the file it_log: "T cycle len hex(wire bytes)", "M cycle" = none was ready), and its
//   status (xferStatus = run | active | ack_complete 0x11, timeStamp = seconds[2:0] count[12:0]) is
//   written to the OUTPUT_LAST's quadlet 3 (block + 0x2c) by the engine afterwards.
// PAR: driven one clock behind AD whenever the model drove AD in the clock before: as target (read
//   data), as master (address phase, write data) and while parked, as the real chip.
//
// pci_check: per clock edge, from the output enables of every agent:
//   1 two agents enable the same signal group (AD, C/BE#, FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, PAR)
//   2 a group changes owner without one clock with no driver (turnaround)
//   3 a sustained tri-state signal (FRAME#..STOP#) released without being driven high the clock before
//   4 X or Z on FRAME#/IRDY#/TRDY#/DEVSEL#/STOP#/GNT#; X/Z on AD/C/BE# in an address phase, on
//     C/BE# while IRDY# is asserted, on AD at a data transfer
//   5 PAR, while driven, not the even parity of AD + C/BE# at the edge before
// The model's target checks address parity (target abort on an error, as the real FW3226) and write
// data parity, and drives PAR for its read data; each error prints ERROR fw3226_model.
// Each prints "ERROR pci_check ..." and counts in `errors`. `mask` suspends all checks (for the
// fault-injection test). `inj_quiet` (a reg, set by a bench through the hierarchy) suspends only rules
// 3 and 5, which a deliberate readback fault breaks by design (a third driver changes a line, the
// FPGA lets go at once); the two-driver, turnaround and X/Z rules stay on.
`timescale 1ns/1ps
module fw3226_model #(
    parameter [15:0] VEN = 16'h11c1,
    parameter [15:0] DEV = 16'h5811,
    parameter [7:0]  REV = 8'h61,
    parameter integer DEVSEL_CLK = 2,
    parameter integer TW = 1
) (
    input  wire        clk,
    input  wire        prst_n,
    inout  wire [31:0] ad,
    inout  wire [3:0]  cbe_n,
    inout  wire        frame_n,
    inout  wire        irdy_n,
    inout  wire        trdy_n,
    inout  wire        devsel_n,
    inout  wire        stop_n,
    inout  wire        par,
    input  wire        gnt_n,
    input  wire        idsel,
    output reg         oe_ad, oe_cbe, oe_frame, oe_irdy, oe_trdy, oe_devsel, oe_stop,
    output reg         oe_par
);
    reg [31:0] ad_o; reg [3:0] cbe_o;
    reg frame_o, irdy_o, trdy_o, devsel_o, stop_o;
    assign ad       = oe_ad     ? ad_o     : 32'bz;
    assign cbe_n    = oe_cbe    ? cbe_o    : 4'bz;
    assign frame_n  = oe_frame  ? frame_o  : 1'bz;
    assign irdy_n   = oe_irdy   ? irdy_o   : 1'bz;
    assign trdy_n   = oe_trdy   ? trdy_o   : 1'bz;
    assign devsel_n = oe_devsel ? devsel_o : 1'bz;
    assign stop_n   = oe_stop   ? stop_o   : 1'bz;
    reg par_o;
    assign par      = oe_par    ? par_o    : 1'bz;

    // ------------------------------------------------------------ state visible to the bench
    reg [15:0] command;
    reg [7:0]  lat_timer, int_line;
    reg [31:0] bar0;
    reg [31:0] rom_hdr, hcc, intmask;
    integer    retry_next;
    reg        hang;
    reg        par_quiet;      // a parity-error test: count, do not print ERROR
    integer    n_cfg, n_mem, n_retried;
    integer    n_par_addr, n_par_data;   // parity errors seen as target (address phase / write data)
    // DMA job
    reg        dma_go, dma_wr, dma_done, dma_err;
    reg [31:0] dma_addr;
    integer    dma_n, dma_i, dma_restarts;
    reg [31:0] dma_data [0:255];
    reg [3:0]  dma_be0;            // byte enables of the first quadlet (others 0xf)
    integer    irdy_wait;          // master: IRDY# wait states at the first data phase
    // IR context 0 (buffer-fill + isochHeader)
    reg [31:0] ir_ctl, ir_cmdptr, ir_match;
    reg [31:0] irq [0:1023];       // the 4 KB IR FIFO (quadlets: header + payload per packet)
    integer    irq_wp, irq_rp, irq_n, irq_pk, ir_lost, ir_done, ir_refetch, ir_ar_every, ir_ar_base;
    integer    it_ar_every;                // IT: two AR-like writes at ir_ar_base after every Nth status writeback (0 = none)
    integer    ir_max_used, ir_dead_n;
    integer    ir_ovf_mode, ir_ovf_extra, ir_ovf_silence, ir_cuts, ir_mute;
    integer    irq_cut [0:1023];       // at a header's FIFO index: payload quadlets kept (-1 = whole)
    reg [31:0] ir_out [0:1279];        // the quadlets the DMA writes for one packet
    reg [4:0]  ir_bad_evt;         // != 0: the next packet's trailer event code
    reg [31:0] ir_pay [0:1023];    // the bench's staging area for ir_rx
    // IT context 0 (dvout)
    reg [31:0] it_ctl, it_cmdptr;
    integer    it_cyc_clk, it_ahead, it_pause, it_cycle, it_sent, it_miss, it_dead_n, it_fetched, it_wbs;
    integer    it_bad_every, it_bad_n;     // knob: every Nth IT status writeback with event 0x1b (0 = never)
    integer    it_log;                 // file handle (0 = no log)

    initial begin
        oe_ad = 0; oe_cbe = 0; oe_frame = 0; oe_irdy = 0; oe_trdy = 0; oe_devsel = 0; oe_stop = 0;
        oe_par = 0; par_o = 0; n_par_addr = 0; n_par_data = 0; par_quiet = 0;
        frame_o = 1; irdy_o = 1; trdy_o = 1; devsel_o = 1; stop_o = 1; ad_o = 0; cbe_o = 0;
        command = 0; lat_timer = 0; int_line = 0; bar0 = 0; rom_hdr = 0; hcc = 0; intmask = 0;
        retry_next = 0; hang = 0; n_cfg = 0; n_mem = 0; n_retried = 0;
        dma_go = 0; dma_wr = 0; dma_done = 0; dma_err = 0; dma_addr = 0; dma_n = 0; dma_i = 0;
        dma_restarts = 0; dma_be0 = 4'hf; irdy_wait = 0;
        it_ctl = 0; it_cmdptr = 0; it_cyc_clk = 3750; it_ahead = 2; it_pause = 0; it_cycle = 0;
        it_sent = 0; it_miss = 0; it_dead_n = 0; it_fetched = 0; it_wbs = 0; it_log = 0;
        it_bad_every = 0; it_bad_n = 0;
        ir_ctl = 0; ir_cmdptr = 0; ir_match = 0; irq_wp = 0; irq_rp = 0; irq_n = 0; irq_pk = 0;
        ir_lost = 0; ir_done = 0; ir_refetch = 0; ir_ar_every = 0; it_ar_every = 0; ir_ar_base = 32'h0102_8000;
        ir_bad_evt = 0; ir_max_used = 0; ir_dead_n = 0;
        ir_ovf_mode = 0; ir_ovf_extra = 0; ir_ovf_silence = 0; ir_cuts = 0; ir_mute = 0;
    end

    // a received packet (header quadlet h, nq payload quadlets in ir_pay) into the IR FIFO
    task ir_rx(input [31:0] h, input integer nq, output [1:0] ok);   // ok: 0 lost, 1 kept, 2 cut
        integer q;
        begin
            ok = 0;
            if (ir_ctl[15] && !ir_ctl[11]) begin
                if (ir_mute > 0) begin ir_mute = ir_mute - 1; ir_lost = ir_lost + 1; end
                else if (irq_n + 1 + nq > 1024 && (ir_ovf_mode == 0 || irq_n + 2 > 1024)) ir_lost = ir_lost + 1;
                else if (irq_n + 1 + nq > 1024) begin
                    // overflow: the packet is cut (ok = 2), the rest made by the DMA engine
                    irq_cut[irq_wp] = 1023 - irq_n;
                    irq[irq_wp] = h; irq_wp = (irq_wp + 1) % 1024;
                    for (q = 0; q < 1023 - irq_n; q = q + 1) begin irq[irq_wp] = ir_pay[q]; irq_wp = (irq_wp + 1) % 1024; end
                    irq_pk = irq_pk + 1; irq_n = 1024; ok = 2;
                    ir_cuts = ir_cuts + 1; ir_mute = ir_ovf_silence;
                    if (irq_n > ir_max_used) ir_max_used = irq_n;
                end else begin
                    irq_cut[irq_wp] = -1;
                    irq[irq_wp] = h; irq_wp = (irq_wp + 1) % 1024;
                    for (q = 0; q < nq; q = q + 1) begin irq[irq_wp] = ir_pay[q]; irq_wp = (irq_wp + 1) % 1024; end
                    irq_n = irq_n + 1 + nq; irq_pk = irq_pk + 1; ok = 1;
                    if (irq_n > ir_max_used) ir_max_used = irq_n;
                end
            end
        end
    endtask

    function [31:0] merge(input [31:0] old, input [31:0] d, input [3:0] be);
        merge = {be[3] ? d[31:24] : old[31:24], be[2] ? d[23:16] : old[23:16],
                 be[1] ? d[15:8] : old[15:8], be[0] ? d[7:0] : old[7:0]};
    endfunction

    // the cycle timer of cycle n (n = seconds * 8000 + count): IsochronousCycleTimer, cycleMatch, timeStamp
    function [31:0] it_ct(input integer n);
        reg [6:0] sec; reg [12:0] cnt;
        begin sec = n / 8000; cnt = n % 8000; it_ct = {sec, cnt, 12'd0}; end
    endfunction
    function [14:0] it_ct15(input integer n);
        reg [6:0] sec; reg [12:0] cnt;
        begin sec = n / 8000; cnt = n % 8000; it_ct15 = {sec[1:0], cnt}; end
    endfunction
    function [15:0] it_ct16(input integer n);
        reg [6:0] sec; reg [12:0] cnt;
        begin sec = n / 8000; cnt = n % 8000; it_ct16 = {sec[2:0], cnt}; end
    endfunction

    function [31:0] cfg_rd(input [7:0] r);
        case (r[7:2])
        6'h00: cfg_rd = {DEV, VEN};
        6'h01: cfg_rd = {16'h0210, command};
        6'h02: cfg_rd = {24'h0c0010, REV};
        6'h03: cfg_rd = {16'h0000, lat_timer, 8'h00};
        6'h04: cfg_rd = bar0;
        6'h0b: cfg_rd = {DEV, VEN};
        6'h0f: cfg_rd = {16'h0000, 8'h01, int_line};
        default: cfg_rd = 32'd0;
        endcase
    endfunction

    task cfg_wr(input [7:0] r, input [31:0] d, input [3:0] be);
        reg [31:0] v;
        begin
            case (r[7:2])
            6'h01: begin v = merge({16'h0, command}, d, be); command = v[15:0] & 16'h0146; end
            6'h03: begin v = merge({16'h0, lat_timer, 8'h0}, d, be); lat_timer = v[15:8]; end
            6'h04: begin bar0 = merge(bar0, d, be) & 32'hfffff800; end
            6'h0f: begin v = merge({24'h0, int_line}, d, be); int_line = v[7:0]; end
            default: ;
            endcase
        end
    endtask

    function [31:0] mem_rd(input [10:0] o);
        case (o)
        11'h000: mem_rd = 32'h01010010;
        11'h018: mem_rd = rom_hdr;
        11'h01c: mem_rd = 32'h31333934;
        11'h050, 11'h054: mem_rd = hcc;
        11'h088, 11'h08c: mem_rd = intmask;
        11'h400, 11'h404: mem_rd = ir_ctl;
        11'h40c: mem_rd = ir_cmdptr;
        11'h200, 11'h204: mem_rd = it_ctl;
        11'h20c: mem_rd = it_cmdptr;
        11'h0f0: mem_rd = it_ct(it_cycle);   // IsochronousCycleTimer
        11'h410: mem_rd = ir_match;
        default: mem_rd = 32'd0;
        endcase
    endfunction

    task mem_wr(input [10:0] o, input [31:0] d, input [3:0] be);
        begin
            case (o)
            11'h018: rom_hdr = merge(rom_hdr, d, be);
            11'h050: hcc = hcc | (d & {{8{be[3]}}, {8{be[2]}}, {8{be[1]}}, {8{be[0]}}});
            11'h054: hcc = hcc & ~(d & {{8{be[3]}}, {8{be[2]}}, {8{be[1]}}, {8{be[0]}}});
            11'h400: ir_ctl = ir_ctl | (d & 32'hf800_9000);   // bufferFill, isochHeader, .., run, wake
            11'h404: ir_ctl = ir_ctl & ~(d & 32'hf800_9000);
            11'h40c: ir_cmdptr = d;
            11'h200: it_ctl = it_ctl | (d & 32'hffff_9000);   // cycleMatchEnable, cycleMatch, run, wake
            11'h204: it_ctl = it_ctl & ~(d & 32'hffff_9000);
            11'h20c: it_cmdptr = d;
            11'h410: ir_match = d;
            11'h088: intmask = intmask | d;
            11'h08c: intmask = intmask & ~d;
            default: ;
            endcase
        end
    endtask

    // ------------------------------------------------------------ previous-edge samples
    reg frame_q = 1, irdy_q = 1;
    always @(posedge clk) begin frame_q <= frame_n; irdy_q <= irdy_n; end
    wire bus_idle = (frame_n !== 1'b0) && (irdy_n !== 1'b0);
    reg m_owns = 0;                // master stub mastering or parked: owns AD/C/BE#

    // ------------------------------------------------------------ target
    localparam Y_IDLE = 0, Y_CLAIM = 1, Y_DATA = 2, Y_END = 3, Y_WAIT = 4;
    integer ys = Y_IDLE, k;
    reg [31:0] t_addr; reg [3:0] t_cmd; reg t_cfg, t_wr, t_xfer;
    reg a_par, t_perr, w_par, w_chk;

    // PAR one clock behind the AD we drove: target read data, master address / write data, parked
    always @(posedge clk) begin
        par_o  <= ^{ad, cbe_n};
        oe_par <= prst_n && oe_ad;
    end

    always @(posedge clk) begin
        if (!prst_n) begin
            ys = Y_IDLE; oe_trdy <= 0; oe_devsel <= 0; oe_stop <= 0;
            trdy_o <= 1; devsel_o <= 1; stop_o <= 1;
            if (!m_owns) oe_ad <= 0;
        end else case (ys)
        Y_IDLE: if (frame_n === 1'b0 && frame_q === 1'b1 && irdy_q === 1'b1 && !m_owns) begin
            t_addr = ad; t_cmd = cbe_n; t_wr = cbe_n[0];
            a_par = ^{ad, cbe_n}; t_perr = 0; w_chk = 0;
            t_cfg = (idsel === 1'b1) && (ad[1:0] == 2'b00) && (cbe_n == 4'b1010 || cbe_n == 4'b1011);
            if (t_cfg || ((cbe_n == 4'b0110 || cbe_n == 4'b0111 || cbe_n == 4'b1100 || cbe_n == 4'b1110 ||
                           cbe_n == 4'b1111) && command[1] && ad[31:11] == bar0[31:11])) begin
                k = 0; ys = Y_CLAIM;
                if (DEVSEL_CLK == 1) begin
                    devsel_o <= 0; oe_devsel <= 1; oe_trdy <= 1; oe_stop <= 1;
                end
            end else ys = Y_WAIT;
        end
        Y_CLAIM: begin
            k = k + 1;                                   // this edge is A + k
            if (k == 1 && par !== a_par) begin
                // address parity error: like the real FW3226 (measured on the 500), claim and
                // target-abort, whatever Command bit 6 says
                t_perr = 1; n_par_addr = n_par_addr + 1;
                if (!par_quiet) $display("ERROR fw3226_model: address parity error (AD %08x C/BE# %b PAR %b) at %0t", t_addr, t_cmd, par, $time);
            end
            if (k == DEVSEL_CLK - 1) begin
                devsel_o <= 0; oe_devsel <= 1; oe_trdy <= 1; oe_stop <= 1;
            end
            if (!t_wr && k >= 1 && k >= DEVSEL_CLK - 1 && !t_perr) oe_ad <= 1;
            if (t_perr && k >= DEVSEL_CLK) begin
                devsel_o <= 1; stop_o <= 0; ys = Y_DATA;   // target abort: STOP# without DEVSEL#
            end else if (k >= DEVSEL_CLK - 1 + TW && !hang) begin
                if (retry_next > 0) begin
                    retry_next = retry_next - 1; n_retried = n_retried + 1;
                    stop_o <= 0;
                end else begin
                    trdy_o <= 0;
                    if (!t_wr) ad_o <= t_cfg ? cfg_rd(t_addr[7:0]) : mem_rd(t_addr[10:0]);
                    if (frame_n === 1'b0) stop_o <= 0;   // burst: disconnect with data
                end
                ys = Y_DATA;
            end
            if (frame_n === 1'b1 && irdy_n === 1'b1) begin   // master left (master abort / watchdog)
                devsel_o <= 1; trdy_o <= 1; stop_o <= 1; oe_ad <= 0; ys = Y_END;
            end
        end
        Y_DATA: begin
            t_xfer = (irdy_n === 1'b0) && (trdy_o == 1'b0);
            if (t_xfer) begin
                trdy_o <= 1;
                if (t_wr) begin
                    if (t_cfg) cfg_wr(t_addr[7:0], ad, ~cbe_n); else mem_wr(t_addr[10:0], ad, ~cbe_n);
                    w_par = ^{ad, cbe_n}; w_chk = 1;     // checked at the next edge
                end
                if (t_cfg) n_cfg = n_cfg + 1; else n_mem = n_mem + 1;
                if (frame_n === 1'b0) stop_o <= 0;
            end
            if ((frame_n === 1'b1 && irdy_n === 1'b0 && (t_xfer || stop_o == 1'b0)) ||
                (frame_n === 1'b1 && irdy_n === 1'b1)) begin
                devsel_o <= 1; trdy_o <= 1; stop_o <= 1; oe_ad <= 0; ys = Y_END;
            end
        end
        Y_END: begin
            oe_devsel <= 0; oe_trdy <= 0; oe_stop <= 0; ys = Y_IDLE;
            if (w_chk && par !== w_par) begin
                n_par_data = n_par_data + 1;
                if (!par_quiet) $display("ERROR fw3226_model: write data parity error (PAR %b, expected %b) at %0t", par, w_par, $time);
            end
            w_chk = 0;
        end
        default: if (bus_idle) ys = Y_IDLE;              // Y_WAIT
        endcase
    end

    // ------------------------------------------------------------ IR DMA engine (context 0)
    reg [31:0] ir_desc, ir_buf, ir_br, ir_d0;
    integer    ir_req, ir_fill, ir_have, ir_nq, ir_k, ir_j, ir_npk, ir_kept, ir_tot, ir_q;
    reg [31:0] ir_hdr, ir_w;
    task ir_job(input wr, input [31:0] a, input integer n);    // one master job, wait for it
        begin
            dma_wr = wr; dma_addr = a; dma_n = n; dma_i = 0; dma_err = 0; dma_done = 0; dma_be0 = 4'hf;
            dma_restarts = 0; dma_go = 1;
            @(posedge clk); while (!dma_done) @(posedge clk);
        end
    endtask
    task ir_fetch;                  // the descriptor at ir_desc; fresh = take resCount from it
        input fresh;
        begin
            ir_job(0, ir_desc, 4);
            ir_d0 = dma_data[0]; ir_buf = dma_data[1]; ir_br = dma_data[2];
            ir_req = ir_d0[15:0];
            if (fresh) ir_fill = ir_req - dma_data[3][15:0];
            if (ir_d0[31:28] != 4'h2 || ir_d0[19:18] != 2'b11 || ir_req == 0 || dma_err) begin
                $display("ERROR fw3226_model: IR descriptor at %08x is not INPUT_MORE/b=3 (%08x)", ir_desc, ir_d0);
                ir_ctl[11] = 1; ir_dead_n = ir_dead_n + 1;
            end
            ir_have = 1;
        end
    endtask
    task ir_status(input [15:0] res);   // xferStatus + resCount writeback
        begin
            dma_data[0] = {ir_ctl[15:0] | 16'h0400 | 16'h0011, res};
            ir_job(1, ir_desc + 12, 1);
        end
    endtask
    task ir_next;                   // the buffer is full: branch
        begin
            ir_status(0);
            if (ir_br[3:0] == 4'd0) begin ir_ctl[11] = 1; ir_dead_n = ir_dead_n + 1; end
            ir_desc = {ir_br[31:4], 4'd0};
            ir_fetch(1);
        end
    endtask
    reg [31:0] ir_cyc = 0;
    always @(posedge clk) ir_cyc <= ir_cyc + 1;
    reg ir_run_d = 0;
    initial begin
        ir_have = 0; ir_npk = 0;
        forever begin
            @(posedge clk);
            if (!ir_ctl[15]) begin ir_ctl[10] = 0; ir_run_d = 0; end
            else if (!ir_run_d) begin           // run set: start at CommandPtr
                ir_run_d = 1; ir_ctl[10] = 1; ir_ctl[11] = 0;
                ir_desc = {ir_cmdptr[31:4], 4'd0}; ir_have = 0;
                if (ir_cmdptr[3:0] == 4'd0) begin ir_ctl[11] = 1; ir_dead_n = ir_dead_n + 1; end
            end else if (!ir_ctl[11] && irq_pk > 0 && command[2] && prst_n) begin
                // one packet: header + payload from the FIFO, trailer made here
                if (!ir_have || ir_refetch) ir_fetch(!ir_have || ir_refetch);
                ir_hdr = irq[irq_rp];
                ir_nq = (ir_hdr[31:16] + 3) / 4;
                ir_kept = (irq_cut[irq_rp] < 0) ? ir_nq : irq_cut[irq_rp];
                // the quadlets to write: header, payload, trailer; a cut packet as ir_ovf_mode says
                ir_out[0] = ir_hdr;
                for (ir_q = 0; ir_q < ir_kept; ir_q = ir_q + 1) ir_out[1 + ir_q] = irq[(irq_rp + 1 + ir_q) % 1024];
                if (irq_cut[irq_rp] < 0) begin
                    ir_out[ir_nq + 1] = {ir_ctl[15:0] | 16'h0400 | ((ir_bad_evt != 0) ? {11'd0, ir_bad_evt} : 16'h0011), ir_cyc[15:0]};
                    ir_tot = ir_nq + 2;
                end else if (ir_ovf_mode == 2) begin
                    ir_tot = ir_kept + 1;
                end else begin
                    for (ir_q = ir_kept; ir_q < ir_nq + 1 + ir_ovf_extra; ir_q = ir_q + 1) ir_out[1 + ir_q] = {16'h0014, ir_cyc[15:0]};
                    ir_tot = ir_nq + 2 + ir_ovf_extra;
                end
                ir_k = 0;                                  // quadlets of this packet written
                while (ir_k < ir_tot && !ir_ctl[11]) begin
                    if (ir_fill >= ir_req) ir_next;
                    // as many quadlets as fit in this buffer (at most 256 per job)
                    ir_j = 0;
                    while (ir_k + ir_j < ir_tot && ir_fill + 4 * ir_j < ir_req && ir_j < 256) begin
                        dma_data[ir_j] = ir_out[ir_k + ir_j];
                        ir_j = ir_j + 1;
                    end
                    ir_job(1, ir_buf + ir_fill, ir_j);
                    if (dma_err) begin ir_ctl[11] = 1; ir_dead_n = ir_dead_n + 1; end
                    ir_fill = ir_fill + 4 * ir_j; ir_k = ir_k + ir_j;
                end
                ir_bad_evt = 0;
                irq_rp = (irq_rp + ir_kept + 1) % 1024; irq_n = irq_n - (ir_kept + 1); irq_pk = irq_pk - 1;
                ir_done = ir_done + 1; ir_npk = ir_npk + 1;
                if (!ir_ctl[11]) ir_status(ir_req - ir_fill);
                if (ir_ar_every > 0 && ir_npk % ir_ar_every == 0) begin
                    dma_data[0] = 32'hab000000 + ir_npk; dma_data[1] = 32'hcd000000 + ir_npk;
                    ir_job(1, ir_ar_base + 8 * (ir_npk % 64), 2);
                end
            end
        end
    end

    // ------------------------------------------------------------ IT DMA engine (context 0)
    reg [31:0] itq [0:1023];               // the 4 KB IT FIFO (payload quadlets)
    integer    itq_wp, itq_n, itp_wp, itp_rp, itp_n;
    reg [31:0] itp_hdr [0:63]; integer itp_len [0:63], itp_q [0:63]; reg [31:0] itp_wb [0:63];
    reg [31:0] itw_addr [0:63]; reg [31:0] itw_data [0:63]; integer itw_wp, itw_rp;
    reg [31:0] it_desc, it_b [0:11];
    integer    it_k, it_nq, it_cc;
    reg        it_run_d, it_matched;
    initial begin
        itq_wp = 0; itq_n = 0; itp_wp = 0; itp_rp = 0; itp_n = 0; itw_wp = 0; itw_rp = 0; it_run_d = 0; it_matched = 0;
        forever begin
            @(posedge clk);
            if (!it_ctl[15]) begin
                if (it_run_d) begin it_ctl[10] = 0; it_run_d = 0; itp_n = 0; itp_rp = itp_wp; itq_n = 0; end
            end else if (!it_run_d) begin
                it_run_d = 1; it_ctl[10] = 1; it_ctl[11] = 0; it_matched = !it_ctl[31];
                it_desc = {it_cmdptr[31:4], 4'd0};
                if (it_cmdptr[3:0] != 4'd3) begin $display("ERROR fw3226_model: IT CommandPtr Z %0d", it_cmdptr[3:0]); it_ctl[11] = 1; it_dead_n = it_dead_n + 1; end
            end else if (!it_ctl[11] && command[2] && prst_n) begin
                if (itw_rp != itw_wp) begin                       // status writebacks first
                    dma_data[0] = itw_data[itw_rp % 64];
                    ir_job(1, itw_addr[itw_rp % 64], 1);
                    itw_rp = itw_rp + 1; it_wbs = it_wbs + 1;
                    if (it_ar_every > 0 && it_wbs % it_ar_every == 0) begin
                        dma_data[0] = 32'hab000000 + it_wbs; dma_data[1] = 32'hcd000000 + it_wbs;
                        ir_job(1, ir_ar_base + 8 * (it_wbs % 64), 2);
                    end
                end else if (itp_n < it_ahead && itp_n < 60 && itq_n + 256 <= 1024) begin
                    ir_job(0, it_desc, 12);
                    for (it_k = 0; it_k < 12; it_k = it_k + 1) it_b[it_k] = dma_data[it_k];
                    if (dma_err || it_b[0] != 32'h0200_0008 || it_b[8][31:28] != 4'h1 || it_b[8][26:24] != 3'd0 ||
                        it_b[8][19:18] != 2'b11 || it_b[10][3:0] != 4'd3 || it_b[5][31:16] != it_b[8][15:0] ||
                        it_b[4][7:4] != 4'ha || it_b[8][15:0] > 16'd1024) begin
                        $display("ERROR fw3226_model: IT block at %08x: %08x %08x %08x %08x / %08x %08x / %08x %08x %08x", it_desc,
                                 it_b[0], it_b[1], it_b[2], it_b[3], it_b[4], it_b[5], it_b[8], it_b[9], it_b[10]);
                        it_ctl[11] = 1; it_dead_n = it_dead_n + 1;
                    end else begin
                        it_nq = (it_b[8][15:0] + 3) / 4;
                        itp_hdr[itp_wp % 64] = it_b[4]; itp_len[itp_wp % 64] = it_b[8][15:0];
                        itp_q[itp_wp % 64] = itq_wp; itp_wb[itp_wp % 64] = it_desc + 32'h2c;
                        if (it_nq > 0) begin
                            ir_job(0, it_b[9], it_nq);
                            if (dma_err) begin it_ctl[11] = 1; it_dead_n = it_dead_n + 1; end
                            for (it_k = 0; it_k < it_nq; it_k = it_k + 1) itq[(itq_wp + it_k) % 1024] = dma_data[it_k];
                        end
                        itq_wp = (itq_wp + it_nq) % 1024; itq_n = itq_n + it_nq;
                        itp_wp = itp_wp + 1; itp_n = itp_n + 1; it_fetched = it_fetched + 1;
                        it_desc = {it_b[10][31:4], 4'd0};
                    end
                end
            end
        end
    end
    // cycle starts: one fetched packet per cycle once matched
    always @(posedge clk) begin
        it_cc = it_cc + 1;
        if (it_cc >= it_cyc_clk) begin
            it_cc = 0;
            it_cycle = it_cycle + 1;       // the cycle timer runs on through a bus reset
            if (it_pause > 0) begin
                it_pause = it_pause - 1;
                if (it_log != 0) $fwrite(it_log, "R %0d\n", it_cycle);   // no cycle start: nothing sent
            end else begin
                if (it_ctl[15] && it_run_d && !it_ctl[11]) begin
                    if (!it_matched && it_ctl[31] && it_ctl[30:16] == it_ct15(it_cycle)) begin
                        it_matched = 1; it_ctl[31] = 0;
                    end
                    if (it_matched) begin
                        if (itp_n > 0) begin
                            it_nq = (itp_len[itp_rp % 64] + 3) / 4;
                            if (it_log != 0) begin
                                $fwrite(it_log, "T %0d %0d %08x ", it_cycle, itp_len[itp_rp % 64], itp_hdr[itp_rp % 64]);
                                for (it_k = 0; it_k < it_nq; it_k = it_k + 1)
                                    $fwrite(it_log, "%02x%02x%02x%02x", itq[(itp_q[itp_rp % 64] + it_k) % 1024][7:0],
                                            itq[(itp_q[itp_rp % 64] + it_k) % 1024][15:8], itq[(itp_q[itp_rp % 64] + it_k) % 1024][23:16],
                                            itq[(itp_q[itp_rp % 64] + it_k) % 1024][31:24]);
                                $fwrite(it_log, "\n");
                            end
                            itw_addr[itw_wp % 64] = itp_wb[itp_rp % 64];
                            if (it_bad_every > 0 && (it_sent % it_bad_every) == it_bad_every - 1) begin
                                itw_data[itw_wp % 64] = {16'h841b, it_ct16(it_cycle)};   // not ack_complete
                                it_bad_n = it_bad_n + 1;
                            end else
                                itw_data[itw_wp % 64] = {16'h8411, it_ct16(it_cycle)};
                            itw_wp = itw_wp + 1;
                            itq_n = itq_n - it_nq; itp_rp = itp_rp + 1; itp_n = itp_n - 1; it_sent = it_sent + 1;
                        end else begin
                            it_miss = it_miss + 1;
                            if (it_log != 0) $fwrite(it_log, "M %0d\n", it_cycle);
                        end
                    end
                end
            end
        end
    end
    initial it_cc = 0;

    // ------------------------------------------------------------ master stub + parking
    localparam X_IDLE = 0, X_ADDR = 1, X_DATA = 2, X_END = 3, X_GAP = 4;
    integer xs = X_IDLE, xk, xw, park_cnt = 0;
    reg x_parked = 0;
    reg [31:0] x_addr;

    always @(posedge clk) begin
        if (!prst_n) begin
            xs = X_IDLE; m_owns <= 0; x_parked <= 0;
            oe_frame <= 0; oe_irdy <= 0; oe_cbe <= 0; oe_ad <= 0; frame_o <= 1; irdy_o <= 1;
        end else case (xs)
        X_IDLE: begin
            if (gnt_n === 1'b0 && bus_idle && dma_go && command[2]) begin
                x_addr = dma_addr + 4 * dma_i;
                ad_o <= x_addr; cbe_o <= dma_wr ? 4'b0111 : ((dma_n - dma_i > 1) ? 4'b1100 : 4'b0110);
                oe_ad <= 1; oe_cbe <= 1; frame_o <= 0; oe_frame <= 1; irdy_o <= 1; oe_irdy <= 1;
                m_owns <= 1; x_parked <= 0; xs = X_ADDR;
            end else if (gnt_n === 1'b0 && bus_idle) begin
                park_cnt = park_cnt + 1;
                if (park_cnt >= 2 && !x_parked) begin
                    ad_o <= 32'd0; cbe_o <= 4'd0; oe_ad <= 1; oe_cbe <= 1; x_parked <= 1; m_owns <= 1;
                end
            end else begin
                park_cnt = 0;
                if (x_parked && gnt_n !== 1'b0) begin
                    oe_ad <= 0; oe_cbe <= 0; x_parked <= 0; m_owns <= 0;
                end
            end
        end
        X_ADDR: begin                       // edge A
            xw = irdy_wait;
            if (xw == 0) irdy_o <= 0;
            cbe_o <= (dma_i == 0) ? ~dma_be0 : 4'b0000;
            if (dma_wr) ad_o <= dma_data[dma_i]; else oe_ad <= 0;
            if (dma_n - dma_i == 1 && xw == 0) frame_o <= 1;
            xk = 0; xs = X_DATA;
        end
        X_DATA: begin
            xk = xk + 1;
            if (xw > 0) begin               // wait states: IRDY# deasserted, FRAME# still asserted
                xw = xw - 1;
                if (xw == 0) begin
                    irdy_o <= 0;
                    if (dma_n - dma_i == 1 || stop_n === 1'b0) frame_o <= 1;
                end
            end else if (devsel_n === 1'b0 && trdy_n === 1'b0) begin
                if (!dma_wr) dma_data[dma_i] = ad;
                dma_i = dma_i + 1;
                cbe_o <= 4'b0000;
                if (dma_wr && dma_i < dma_n) ad_o <= dma_data[dma_i];
                if (frame_o == 1'b1 || dma_i == dma_n) xs = X_END;
                else if (stop_n === 1'b0) frame_o <= 1;  // disconnect: last phase follows
                else if (dma_n - dma_i == 1) frame_o <= 1;
            end else if (stop_n === 1'b0) begin
                if (frame_o == 1'b1 || devsel_n !== 1'b0) xs = X_END;     // retry / target abort ends
                else frame_o <= 1;
            end else if (devsel_n !== 1'b0 && xk >= 5) begin
                // master abort: FRAME# deasserted first (a burst still has it asserted), IRDY# a clock later
                if (frame_o == 1'b0) frame_o <= 1;
                else begin dma_err = 1; xs = X_END; end
            end
            if (xs == X_END) begin
                irdy_o <= 1; frame_o <= 1; oe_frame <= 0; oe_ad <= 0; oe_cbe <= 0;
                if (dma_i >= dma_n || dma_err) begin dma_go = 0; dma_done = 1; end
                else dma_restarts = dma_restarts + 1;
            end
        end
        X_END: begin oe_irdy <= 0; m_owns <= 0; xs = X_IDLE; end
        default: xs = X_IDLE;
        endcase
    end
endmodule

module pci_check (
    input  wire        clk,
    input  wire        mask,
    input  wire [31:0] ad,
    input  wire [3:0]  cbe_n,
    input  wire        frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n,
    input  wire        par,
    input  wire [7:0]  oe_a,       // agent A (FPGA): {par, stop, devsel, trdy, irdy, frame, cbe, ad}
    input  wire [7:0]  oe_b        // agent B (FW3226 model)
);
    integer errors = 0, g, cyc = 0;
    reg inj_quiet = 0;
    reg [1:0] own [0:7];           // 0 none, 1 A, 2 B, previous edge
    reg [6:0] prev_val;            // signal values at the previous edge (s/t/s groups)
    reg frame_q = 1, irdy_q = 1;
    reg [35:0] adcbe_q;            // AD and C/BE# at the previous edge (PAR covers them)
    reg [8*8-1:0] gname [0:7];
    initial begin
        for (g = 0; g < 8; g = g + 1) own[g] = 0;
        gname[7] = "PAR";
        prev_val = 7'h7f;
        gname[0] = "AD"; gname[1] = "C/BE#"; gname[2] = "FRAME#"; gname[3] = "IRDY#";
        gname[4] = "TRDY#"; gname[5] = "DEVSEL#"; gname[6] = "STOP#";
    end

    task err(input [8*64-1:0] msg, input integer grp);
        begin
            if (errors < 30) $display("ERROR pci_check: %0s %0s at cycle %0d (%0t)", msg, gname[grp], cyc, $time);
            errors = errors + 1;
        end
    endtask

    reg [1:0] o;
    reg [6:0] val;
    always @(posedge clk) begin
        cyc = cyc + 1;
        val = {stop_n, devsel_n, trdy_n, irdy_n, frame_n, 2'b11};
        if (!mask) begin
            for (g = 0; g < 8; g = g + 1) begin
                o = (oe_a[g] ? 2'd1 : 2'd0) | (oe_b[g] ? 2'd2 : 2'd0);
                if (o == 2'd3) err("two drivers on", g);
                else begin
                    if (o != 0 && own[g] != 0 && o != own[g]) err("no turnaround on", g);
                    if (g >= 2 && g <= 6 && o == 0 && own[g] != 0 && prev_val[g] !== 1'b1 && !inj_quiet)
                        err("released while asserted (s/t/s)", g);
                end
            end
            if (^{frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n} === 1'bx) begin
                if (errors < 30) $display("ERROR pci_check: X/Z on a control line (F%b I%b T%b D%b S%b G%b) at cycle %0d",
                    frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n, cyc);
                errors = errors + 1;
            end
            if (frame_n === 1'b0 && frame_q === 1'b1 && irdy_q === 1'b1 && (^ad === 1'bx || ^cbe_n === 1'bx)) begin
                if (errors < 30) $display("ERROR pci_check: X/Z on AD or C/BE# in an address phase at cycle %0d", cyc);
                errors = errors + 1;
            end
            if (irdy_n === 1'b0 && ^cbe_n === 1'bx) begin
                if (errors < 30) $display("ERROR pci_check: X/Z on C/BE# with IRDY# asserted at cycle %0d", cyc);
                errors = errors + 1;
            end
            // PAR, when someone drives it: defined, and the even parity of AD + C/BE# one edge before
            if ((oe_a[7] || oe_b[7]) && (par !== ^adcbe_q) && !inj_quiet) begin
                if (errors < 30) $display("ERROR pci_check: PAR %b, expected %b (AD/C/BE# %h at the edge before) at cycle %0d",
                    par, ^adcbe_q, adcbe_q, cyc);
                errors = errors + 1;
            end
            if (irdy_n === 1'b0 && trdy_n === 1'b0 && ^ad === 1'bx) begin
                if (errors < 30) $display("ERROR pci_check: X/Z on AD at a data transfer at cycle %0d", cyc);
                errors = errors + 1;
            end
        end
        for (g = 0; g < 8; g = g + 1) own[g] = (oe_a[g] ? 2'd1 : 2'd0) | (oe_b[g] ? 2'd2 : 2'd0);
        adcbe_q = {cbe_n, ad};
        prev_val = val;
        frame_q = frame_n; irdy_q = irdy_n;
    end
endmodule
