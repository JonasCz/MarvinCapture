// pci_model (simulation only): a FW3226-like PCI agent and a bus contention checker
// (docs/handoff/phase1-pci.md section 8).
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
//   050/054 HCControl set/clear, 080 IntEvent (RO 0), 088/08C IntMask set/clear; others read 0.
//   Master stub: dma_* job registers set by the bench; needs Command.BusMaster and GNT# (sampled),
//   bursts n quadlets, honours disconnect / retry (restarts at the next address after an idle
//   clock), master abort ends the job with dma_err. Parks on AD/C/BE# while GNT# is asserted on an
//   idle bus. In reset (prst_n low) everything is released. irdy_wait (bench knob) = IRDY# wait
//   states at the first data phase of each transaction (FRAME# stays asserted until IRDY# is).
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

    initial begin
        oe_ad = 0; oe_cbe = 0; oe_frame = 0; oe_irdy = 0; oe_trdy = 0; oe_devsel = 0; oe_stop = 0;
        oe_par = 0; par_o = 0; n_par_addr = 0; n_par_data = 0; par_quiet = 0;
        frame_o = 1; irdy_o = 1; trdy_o = 1; devsel_o = 1; stop_o = 1; ad_o = 0; cbe_o = 0;
        command = 0; lat_timer = 0; int_line = 0; bar0 = 0; rom_hdr = 0; hcc = 0; intmask = 0;
        retry_next = 0; hang = 0; n_cfg = 0; n_mem = 0; n_retried = 0;
        dma_go = 0; dma_wr = 0; dma_done = 0; dma_err = 0; dma_addr = 0; dma_n = 0; dma_i = 0;
        dma_restarts = 0; dma_be0 = 4'hf; irdy_wait = 0;
    end

    function [31:0] merge(input [31:0] old, input [31:0] d, input [3:0] be);
        merge = {be[3] ? d[31:24] : old[31:24], be[2] ? d[23:16] : old[23:16],
                 be[1] ? d[15:8] : old[15:8], be[0] ? d[7:0] : old[7:0]};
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
        default: mem_rd = 32'd0;
        endcase
    endfunction

    task mem_wr(input [10:0] o, input [31:0] d, input [3:0] be);
        begin
            case (o)
            11'h018: rom_hdr = merge(rom_hdr, d, be);
            11'h050: hcc = hcc | (d & {{8{be[3]}}, {8{be[2]}}, {8{be[1]}}, {8{be[0]}}});
            11'h054: hcc = hcc & ~(d & {{8{be[3]}}, {8{be[2]}}, {8{be[1]}}, {8{be[0]}}});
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
