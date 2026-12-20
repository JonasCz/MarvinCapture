// tb_dv: the whole dv image (fpga/dv) against fw3226_model (PCI, true AD order, IDSEL strapped as on
// the board) and fx2_model (alt 3: EP2 + EP6 quad AUTOIN), with pci_check watching every edge.
// The host side is I2C only (as the FX2 firmware forwarding EP1 commands): staged entries (24-2f +
// go) and the queue port (a0-ff, several entries per write); replies, DMA-write events and notices
// come back as records on stream 0 (type 2) in CRC-checked packets. Every record the producers
// commit is logged to dv_producer.txt, every packet the host takes to dv_packets.txt;
// check_stream.py compares them (CRC, sequence, offsets, record contents) and run_dv.sh also looks
// for the write-through events in the packets.
// Covered: identity; FX2 pads (SLRD/SLOE 0, PKTEND only as the ZLP rule below, FD only while streams run); nothing on PCI
// while the layer is off; refusal; config cycles through both tunnel paths; IntMask clear (the
// INTA# policy); target RAM via ops 4/5; GNT# parked only with control b1; DMA reads of the three
// regions (RAM, the synthesized IR descriptors, write-through = 0, region 3 = the IR sink: reads 0);
// DMA writes as events (first
// quadlet partial byte enables, type 3 continuation), RAM written by DMA; arbitration under
// concurrent DMA + queued tunnel entries; back-pressure (FX2 host stalled: target Retry, no event
// lost); events while streams are off (discarded and counted / held with Retry); notices (INTA#
// change, fault); the command queue (overflow, partial entry, flush); switch-off by PA3 during DMA
// (pins released, GNT# high before release); keep-alive; watchdog fault and recovery; the test source.
// Revision 2 (PCI-safety review): the contention checker stays on through every switch-off (PA3,
// host, keep-alive); soft switch-off of the master aimed at S_STEP, S_ADDR and S_DATA (a write
// held by a hanging target: IRDY# driven high before release, AD driven while IRDY# is ours);
// readback faults injected by a third (stronger) driver: codes 2 AD, 3 C/BE#, 4 IRDY#, 5 DEVSEL#
// (target), 7 PAR, and the GNT# readback (a switch-off, reason b3); only pci_check's s/t/s and PAR
// rules are quiet while a fault is injected; master IRDY# wait states and model PAR (master,
// parked) against our target; grant timeout (status 7); BAR0 inside the target window (41 b7);
// the event lost when streams stop mid-record is counted (90-91).
// Revision 5 (ZLP after idle, docs/reference/fpga-dv.md#zero-length-packet-after-idle): the host model reads in transfers of XFER
// packets (8 = 4 KiB); after a tunnel reply in an idle stream the transfer holding it must end within
// FLUSH + 2 ZLP periods (a zero-length packet per endpoint with a data packet since its last one);
// register 55 b3 switches it off (the transfer then stays open) and on again; fx2_model checks every
// PKTEND (never with SLWR, no partial packet, not into a full FIFO, FIFOADR setup/hold, at least
// ZLP_GAP cycles after the last SLWR, i.e. never inside a packet or while a stream flows at rate; a
// trickle stream can get a ZLP between its padded packets, docs/reference/fpga-dv.md#zero-length-packet-after-idle). ZLP = 0 (variant
// nozlp): PKTEND constant 0.
`timescale 1ns/1ps
module tb_dv;
    parameter integer DEVSEL_CLK = 2;            // the model's decode speed and wait states
    parameter integer TW = 1;
    parameter integer HAS_TRACE = 0;             // image build options (dv.v)
    parameter integer HAS_TEST = 0;
    parameter integer HAS_IR = 1;                // phase 2 (the image as built); the IR path: tb_dv_ir.v
    parameter integer ZLP = 1;                   // zero-length packet after idle (as built)
    parameter integer FLUSH_TICK = 1;            // pad flush in ticks (as built)
    parameter integer ZLP_TB = 10;               // the time base here: uptime bit 10 (2048 IFCLK; image: 13)
    parameter integer XFER = 8;                  // host transfer: 8 packets (4 KiB)
    localparam integer ZP = 2 << ZLP_TB;         // one tick period (IFCLK)
    localparam integer FL = (FLUSH_TICK != 0) ? 2 * ZP : 3000;   // the longest pad flush wait
    localparam integer TI = (HAS_IR != 0) ? 2 : 1;   // the test source's stream index
    localparam T = 500;                          // quarter of a 500 kHz I2C bit
    localparam [31:0] TB  = 32'h0100_0000;       // target base
    localparam [31:0] BAR = 32'h8000_0000;
    parameter real HALF = 16.667;                // IFCLK 30 MHz (= the PCI clock); 10.417 = 48 MHz
    reg clk = 0; always #(HALF) clk = ~clk;
    reg prst_n = 0, pa3 = 1, inta_n = 1;
    integer i, j, fails = 0;

    // ------------------------------------------------------------ PCI bus (true AD order)
    wire [31:0] ad;
    wire [3:0]  cbe_n;
    wire frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n, par;
    pullup (frame_n); pullup (irdy_n); pullup (trdy_n); pullup (devsel_n); pullup (stop_n); pullup (gnt_n);
    pullup (par);
    pullup (cbe_n[0]); pullup (cbe_n[1]); pullup (cbe_n[2]); pullup (cbe_n[3]);
    genvar gj;
    generate for (gj = 0; gj < 32; gj = gj + 1) begin : pu
        pullup (ad[gj]);
    end endgenerate

    // ------------------------------------------------------------ FX2
    wire [7:0] fd; wire slrd, slwr, pktend, sloe; wire [1:0] fifoadr;
    wire flaga, flagb, flagc, flagd;
    reg  stall_all = 0;
    reg [15:0] host_cyc = 16'd300;
    fx2_model #(.FLAG_DLY(4), .XFER(XFER), .ZLP_GAP(ZP - 600)) fx2 (
        .ifclk(clk), .fd(fd), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr), .pktend(pktend),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(1'b0), .stall_all(stall_all), .stall_ep2(1'b0), .stall_ep6(1'b0), .host_cyc(host_cyc));

    // ------------------------------------------------------------ DUT
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    dv #(.LEASE_BITS(18), .WD_CLKS(100), .GNT_CLKS(3000), .FLUSH(3000), .HAS_TRACE(HAS_TRACE), .HAS_TEST(HAS_TEST), .HAS_IR(HAS_IR),
         .ZLP(ZLP), .FLUSH_TICK(FLUSH_TICK), .TICK_TB(ZLP_TB)) dut (
        .ifclk(clk), .fd(fd), .slrd(slrd), .slwr(slwr), .pktend(pktend), .fifoadr(fifoadr), .sloe(sloe),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .pci_inta_n(inta_n),
        .fx2_pa3(pa3), .i2c_scl(m_scl), .i2c_sda(sda),
        .pci_ad(ad), .pci_cbe_n(cbe_n), .pci_frame_n(frame_n), .pci_irdy_n(irdy_n),
        .pci_trdy_n(trdy_n), .pci_devsel_n(devsel_n), .pci_stop_n(stop_n), .pci_gnt_n(gnt_n), .pci_par(par));

    wire m_ad, m_cbe, m_frame, m_irdy, m_trdy, m_devsel, m_stop, m_par;
    fw3226_model #(.DEVSEL_CLK(DEVSEL_CLK), .TW(TW)) fw (
        .clk(clk), .prst_n(prst_n), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .par(par), .gnt_n(gnt_n), .idsel(1'b1),
        .oe_ad(m_ad), .oe_cbe(m_cbe), .oe_frame(m_frame), .oe_irdy(m_irdy), .oe_trdy(m_trdy),
        .oe_devsel(m_devsel), .oe_stop(m_stop), .oe_par(m_par));

    reg mask = 1;
    pci_check chk (.clk(clk), .mask(mask), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .gnt_n(gnt_n), .par(par),
        .oe_a({dut.par_oe, dut.stop_oe, dut.devsel_oe, dut.trdy_oe, dut.irdy_oe, dut.frame_oe, dut.cbe_oe, dut.ad_oe}),
        .oe_b({m_par, m_stop, m_devsel, m_trdy, m_irdy, m_frame, m_cbe, m_ad}));

    // ------------------------------------------------------------ fault injector: a third driver,
    // stronger than both agents, that drives the inverse of what the FPGA drives on one line
    reg  [3:0] inj = 0;                          // 0 off, 2 AD[5], 3 C/BE#[1], 4 IRDY#, 5 DEVSEL#, 7 PAR,
                                                 // 8 GNT#, 9 FRAME# low (bus never idle)
    assign (supply0, supply1) ad[5]    = (inj == 2) ? ~dut.ad_o[5] : 1'bz;
    assign (supply0, supply1) cbe_n[1] = (inj == 3) ? ~dut.cbe_o[1] : 1'bz;
    assign (supply0, supply1) irdy_n   = (inj == 4) ? ~dut.irdy_o : 1'bz;
    assign (supply0, supply1) devsel_n = (inj == 5) ? ~dut.devsel_o : 1'bz;
    assign (supply0, supply1) par      = (inj == 7) ? ~dut.par_o : 1'bz;
    assign (supply0, supply1) gnt_n    = (inj == 8) ? ~dut.gnt_o : 1'bz;
    assign (supply0, supply1) frame_n  = (inj == 9) ? 1'b0 : 1'bz;

    // master state at the edge where a switch-off is first seen; AD released under our IRDY# on a write
    wire [3:0] mst = dut.u_core.u_pci.u_m.st;
    reg        off_d = 0;
    integer    off_st = -1, bad_irdy_ad = 0, ev_cut = 0;
    always @(posedge clk) begin
        if (dut.u_core.off && !off_d) off_st = mst;
        off_d <= dut.u_core.off;
        if (dut.irdy_oe && dut.irdy_o == 1'b0 && dut.u_core.u_pci.u_m.cmd[0] && !dut.ad_oe) bad_irdy_ad = bad_irdy_ad + 1;
        // streams stop while an event record is being written
        if (!dut.rst && dut.u_core.sen_d && !dut.u_core.stream_en && dut.u_core.k_busy && dut.u_core.k_is_ev) ev_cut = ev_cut + 1;
    end

    reg [7:0] wbuf [0:127]; reg [7:0] rbuf [0:63];
    `include "i2c_master.vh"
    task fail(input [8*80-1:0] msg); begin $display("ERROR tb: %0s at %0t", msg, $time); fails = fails + 1; end endtask

    // ------------------------------------------------------------ pad rules (every edge)
    wire        sen  = dut.u_core.stream_en;
    wire [7:0]  ctl  = dut.u_core.ctl;
    reg  [2:0]  ctl0_h = 0, ctl1_h = 0, ctl2_h = 0;
    reg         sen_d = 0;
    integer     bad_fx2 = 0, bad_drv = 0, bad_gnt = 0, bad_tgt = 0, bad_fd = 0;
    always @(posedge clk) begin
        ctl0_h <= {ctl0_h[1:0], ctl[0]}; ctl1_h <= {ctl1_h[1:0], ctl[1]}; ctl2_h <= {ctl2_h[1:0], ctl[2]};
        sen_d <= sen;
        if (!dut.rst) begin
            if ({slrd, sloe} !== 2'b00 || (ZLP == 0 && pktend !== 1'b0)) bad_fx2 = bad_fx2 + 1;
            if (pktend && !sen && !sen_d) bad_fd = bad_fd + 1;
            if (dut.fd_oe && !sen && !sen_d) bad_fd = bad_fd + 1;
            if (slwr && !sen && !sen_d) bad_fd = bad_fd + 1;
            if (!ctl[0] && ctl0_h == 3'b000 && !dut.u_core.off &&
                (dut.ad_oe || dut.cbe_oe || dut.frame_oe || dut.irdy_oe || dut.gnt_oe || dut.par_oe ||
                 dut.trdy_oe || dut.devsel_oe || dut.stop_oe)) bad_drv = bad_drv + 1;
            if (gnt_n === 1'b0 && !ctl[1] && ctl1_h == 3'b000 && inj != 8) bad_gnt = bad_gnt + 1;
            if ((dut.trdy_oe || dut.devsel_oe || dut.stop_oe) && !ctl[2] && ctl2_h == 3'b000) bad_tgt = bad_tgt + 1;
        end
    end

    // ------------------------------------------------------------ producer log + record sink
    integer pf;
    reg [7:0] rb0 [0:5000]; reg [7:0] rb1 [0:5000];
    integer n0 = 0, n1 = 0, k;
    reg open0 = 0, open1 = 0;
    integer recs0 = 0, recs1 = 0, drops = 0;
    // stream 0 contents
    integer n_rep = 0, n_ev = 0, n_note = 0;
    reg [7:0]  rep_status [0:255]; reg [31:0] rep_data [0:255]; reg rep_seen [0:255]; reg [7:0] rep_order [0:1023];
    reg [31:0] ev_addr [0:4095]; reg [31:0] ev_data [0:4095]; reg [3:0] ev_be [0:4095];
    reg [31:0] ev_next;
    reg [7:0]  note_kind [0:63]; reg [7:0] note_arg [0:63];
    initial for (k = 0; k < 256; k = k + 1) rep_seen[k] = 0;
    wire [2:0] ps_a  = dut.u_core.p_start, pok_a = dut.u_core.p_ok, pen_a = dut.u_core.p_en;
    wire [2:0] pcm_a = dut.u_core.p_commit, pab_a = dut.u_core.p_abort, pdr_a = dut.u_core.p_drop;
    wire [23:0] pd_a = dut.u_core.p_data;
    // stream 0 and the test source (stream TI) as [0] / [1]
    wire [1:0] ps  = {ps_a[TI], ps_a[0]}, pok = {pok_a[TI], pok_a[0]}, pen = {pen_a[TI], pen_a[0]};
    wire [1:0] pcm = {pcm_a[TI], pcm_a[0]}, pab = {pab_a[TI], pab_a[0]}, pdr = {pdr_a[TI], pdr_a[0]};
    wire [15:0] pd = {pd_a[8*TI +: 8], pd_a[7:0]};
    task sink0;
        begin
            if (rb0[0] == 8'h10 && rb0[1] == 8'd8 && n0 == 10) begin
                rep_status[rb0[2]] = rb0[3]; rep_data[rb0[2]] = {rb0[9], rb0[8], rb0[7], rb0[6]};
                rep_seen[rb0[2]] = 1; rep_order[n_rep % 1024] = rb0[2]; n_rep = n_rep + 1;
            end else if (rb0[0] == 8'h20 && rb0[1] == 8'd9 && n0 == 11) begin
                ev_addr[n_ev] = {rb0[5], rb0[4], rb0[3], rb0[2]}; ev_be[n_ev] = rb0[6][3:0];
                ev_data[n_ev] = {rb0[10], rb0[9], rb0[8], rb0[7]}; ev_next = ev_addr[n_ev] + 4; n_ev = n_ev + 1;
            end else if (rb0[0] == 8'h30 && rb0[1] == 8'd4 && n0 == 6) begin
                ev_addr[n_ev] = ev_next; ev_be[n_ev] = 4'hf; ev_data[n_ev] = {rb0[5], rb0[4], rb0[3], rb0[2]};
                ev_next = ev_next + 4; n_ev = n_ev + 1;
            end else if (rb0[0] == 8'h40 && rb0[1] == 8'd6 && n0 == 8) begin
                note_kind[n_note % 64] = rb0[2]; note_arg[n_note % 64] = rb0[3]; n_note = n_note + 1;
            end else fail("stream 0: unknown record");
        end
    endtask
    always @(posedge clk) begin
        if (!dut.rst && sen) begin
            if (ps[0]) begin open0 = pok[0]; n0 = 0; end
            if (pen[0] && open0) begin rb0[n0] = pd[7:0]; n0 = n0 + 1; end
            if (pab[0]) open0 = 0;
            if (pcm[0] && open0) begin
                $fwrite(pf, "R 0 %0d ", fx2.cycle);
                for (k = 0; k < n0; k = k + 1) $fwrite(pf, "%02x", rb0[k]);
                $fwrite(pf, "\n"); open0 = 0; recs0 = recs0 + 1;
                sink0;
            end
            if (ps[1]) begin open1 = pok[1]; n1 = 0; end
            if (pen[1] && open1) begin rb1[n1] = pd[15:8]; n1 = n1 + 1; end
            if (pcm[1] && open1) begin
                $fwrite(pf, "R %0d %0d ", TI, fx2.cycle);
                for (k = 0; k < n1; k = k + 1) $fwrite(pf, "%02x", rb1[k]);
                $fwrite(pf, "\n"); open1 = 0; recs1 = recs1 + 1;
            end
            if (pdr[0]) begin $fwrite(pf, "D 0 %0d\n", fx2.cycle); drops = drops + 1; end
            if (pdr[1]) begin $fwrite(pf, "D %0d %0d\n", TI, fx2.cycle); drops = drops + 1; end
        end
    end

    // ------------------------------------------------------------ host side
    reg [7:0] tagc = 0, done_exp = 0;
    reg [7:0] st; reg [31:0] rd;
    reg [7:0] b; reg [31:0] sw;
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask
    task rd1(input [7:0] r, output [7:0] v); begin i2c_read(r, 1); v = rbuf[0]; end endtask
    task fill(input integer o, input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
              input [31:0] addr, input [31:0] data);
        begin
            tagc = tagc + 1; rep_seen[tagc] = 0;
            wbuf[o] = op; wbuf[o+1] = {be, cmd}; wbuf[o+2] = tagc; wbuf[o+3] = flags;
            wbuf[o+4] = addr[7:0]; wbuf[o+5] = addr[15:8]; wbuf[o+6] = addr[23:16]; wbuf[o+7] = addr[31:24];
            wbuf[o+8] = data[7:0]; wbuf[o+9] = data[15:8]; wbuf[o+10] = data[23:16]; wbuf[o+11] = data[31:24];
        end
    endtask
    // staged entry + go in one I2C write, reply from the I2C registers (works with streams off)
    task run(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
             input [31:0] addr, input [31:0] data);
        integer w;
        begin
            fill(0, op, cmd, be, flags, addr, data); wbuf[12] = 8'h01;
            i2c_write(8'h24, 13);
            done_exp = done_exp + 1;
            w = 0;
            i2c_read(8'h30, 11);
            while (rbuf[1] != done_exp && w < 50) begin i2c_read(8'h30, 11); w = w + 1; end
            if (rbuf[1] != done_exp) begin fail("no reply"); st = 8'hff; done_exp = rbuf[1]; end
            else begin
                // the host's rule (p1394_transport_tunnel.c): exactly one start per entry + go write
                if (rbuf[0] != done_exp) begin $display("  started %0d done %0d", rbuf[0], rbuf[1]); fail("entry + go started more than once"); end
                if (rbuf[3] != tagc) fail("reply tag");
                if (rbuf[2][1]) fail("go ignored");
                st = rbuf[4]; rd = {rbuf[10], rbuf[9], rbuf[8], rbuf[7]};
            end
        end
    endtask
    task cfg_rd(input [7:0] r); run(1, 4'b1010, 4'hf, 8'h40, {24'd0, r}, 0); endtask
    task cfg_wr(input [7:0] r, input [31:0] v, input [3:0] be); run(1, 4'b1011, be, 8'h40, {24'd0, r}, v); endtask
    task mem_rd(input [31:0] a); run(1, 4'b0110, 4'hf, 0, a, 0); endtask
    task mem_wr(input [31:0] a, input [31:0] v, input [3:0] be); run(1, 4'b0111, be, 0, a, v); endtask
    task ctlw(input [31:0] v); run(3, 0, 0, 0, 0, v); endtask
    task status(output [31:0] w); begin i2c_read(8'h3c, 4); w = {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}; end endtask
    // wait for the reply with tag t in the stream
    task wait_rep(input [7:0] t);
        integer w;
        begin
            w = 0; while (!rep_seen[t] && w < 400000) begin @(posedge clk); w = w + 1; end
            if (!rep_seen[t]) begin fail("no reply in the stream"); st = 8'hff; end
            else begin st = rep_status[t]; rd = rep_data[t]; end
            rep_seen[t] = 0;
        end
    endtask
    task dma(input wr, input [31:0] a, input integer n, input [3:0] be0);
        begin
            fw.dma_wr = wr; fw.dma_addr = a; fw.dma_n = n; fw.dma_i = 0; fw.dma_err = 0;
            fw.dma_done = 0; fw.dma_be0 = be0; fw.dma_restarts = 0; fw.dma_go = 1;
        end
    endtask
    task dma_wait;
        integer w;
        begin
            w = 0; while (!fw.dma_done && w < 2000000) begin @(posedge clk); w = w + 1; end
            if (!fw.dma_done) fail("DMA job did not finish");
        end
    endtask
    // stop the model's DMA job once its master is idle (GNT# gone: it would wait forever)
    task dma_abort;
        integer w;
        begin
            w = 0; while (fw.xs != 0 && w < 10000) begin @(posedge clk); w = w + 1; end
            fw.dma_go = 0; fw.dma_done = 1;
        end
    endtask
    // the host has taken every packet
    task drain;
        integer w;
        begin
            w = 0;
            while ((dut.u_core.u_pkt.avail_b != 0 || fx2.nfull[0] != 0 || fx2.nfull[1] != 0 ||
                    dut.u_core.u_pkt.st != 0) && w < 400000) begin @(posedge clk); w = w + 1; end
            repeat (600) @(posedge clk);
        end
    endtask
    // clear the fault and re-enable with control c after PA3 was raised by a test
    task recover(input [31:0] c);
        begin pa3 = 0; repeat (300) @(posedge clk); ctlw(32'h8); ctlw(c); end
    endtask
    // a readback fault: inject `code` on one line for one clock once `cond` holds (sampled between
    // edges), expect fault code `code` (GNT#: 6, a switch-off) and every pad released 2 clocks later
    integer pa0, pd0;
    reg [3:0] inj_code, inj_want;
    task inject_at(input [3:0] code, input [3:0] want);
        integer w;
        begin
            w = 0;
            @(negedge clk);
            while (w < 100000 && !(
                   (code == 2 && dut.ad_oe && dut.u_core.u_pci.u_m.ad_oe && mst == 4'd2) ||
                   (code == 3 && dut.cbe_oe && mst == 4'd2) ||
                   (code == 4 && dut.irdy_oe && !dut.irdy_o) ||
                   (code == 5 && dut.devsel_oe && !dut.devsel_o) ||
                   (code == 7 && dut.par_oe && mst == 4'd4) ||
                   (code == 8 && dut.gnt_oe && dut.gnt_o))) begin @(negedge clk); w = w + 1; end
            if (w >= 100000) fail("injection condition never met");
            pa0 = fw.n_par_addr; pd0 = fw.n_par_data; fw.par_quiet = 1; chk.inj_quiet = (code != 8);
            inj = code; @(negedge clk); inj = 0;
            w = 0;
            while ((dut.ad_oe || dut.cbe_oe || dut.frame_oe || dut.irdy_oe || dut.trdy_oe || dut.devsel_oe ||
                    dut.stop_oe || dut.par_oe) && w < 40) begin @(posedge clk); w = w + 1; end
            if (code != 8 && w > 2) begin $display("  code %0d: released after %0d", code, w); fail("readback fault: pads not released at once"); end
            repeat (40) @(posedge clk);
            fw.n_par_addr = pa0; fw.n_par_data = pd0; fw.par_quiet = 0; chk.inj_quiet = 0;
            inj_code = code; inj_want = want;
        end
    endtask
    // after inject_at (and the I2C traffic running beside it): the fault code
    task inject_check;
        begin
            status(sw);
            if (!sw[4] || sw[3:0] != inj_want) begin $display("  injected %0d: fault %b code %0d", inj_code, sw[4], sw[3:0]); fail("readback fault code"); end
            else $display("  readback fault injected on line group %0d: fault code %0d", inj_code, sw[3:0]);
        end
    endtask

    task wait_ev(input integer n);
        integer w;
        begin w = 0; while (n_ev < n && w < 2000000) begin @(posedge clk); w = w + 1; end end
    endtask
    // streams: on, and off only when drained (the host has taken every packet), with a session mark
    task streams(input on);
        integer w;
        begin
            if (on) wr1(8'h04, 8'h01);
            else begin
                w = 0;
                while ((dut.u_core.u_pkt.avail_b != 0 ||
                        fx2.nfull[0] != 0 || fx2.nfull[1] != 0 || dut.u_core.u_pkt.st != 0) && w < 400000) begin
                    @(posedge clk); w = w + 1;
                end
                repeat (600) @(posedge clk);
                wr1(8'h04, 8'h00);
                repeat (4) @(posedge clk);
                $fwrite(fx2.fh, "N\n"); $fwrite(pf, "N\n");
            end
        end
    endtask

    // ZLP: every packet taken and no host transfer left open, within `lim` cycles; returns the time
    integer zw;
    task xfer_idle(input integer lim);
        begin
            zw = 0;
            while ((dut.u_core.u_pkt.avail_b != 0 || dut.u_core.u_pkt.st != 0 || fx2.nfull[0] != 0 ||
                    fx2.nfull[1] != 0 || fx2.fill[0] != 0 || fx2.fill[1] != 0 || dut.u_core.u_pkt.owe || slwr ||
                    fx2.xn[0] != 0 || fx2.xn[1] != 0) && zw < lim) begin @(posedge clk); zw = zw + 1; end
        end
    endtask
    integer zr, z0, zt;
    task zlp_test;
        begin
            xfer_idle(FL + 4 * ZP + 20000);
            if (zw >= FL + 4 * ZP + 20000) fail("ZLP: a host transfer still open after idle");
            repeat (3 * ZP) @(posedge clk);            // quiet: nothing pending
            for (j = 0; j < 3; j = j + 1) begin
                z0 = fx2.zlps[0] + fx2.zlps[1];
                zr = tagc;
                fill(0, 1, 4'b1010, 4'hf, 8'h40, 32'h00, 0); i2c_write(8'ha0, 12); done_exp = done_exp + 1;
                wait_rep(zr + 1);
                if (st != 0 || rd != 32'h581111c1) fail("ZLP: reply");
                zt = fx2.cycle;
                xfer_idle(FL + 3 * ZP + 2000);
                $display("  ZLP: reply %0d delivered %0d cycles after its commit (flush <= %0d + idle %0d..%0d), ZLPs +%0d",
                         j, fx2.cycle - zt, FL, ZP, 2 * ZP, fx2.zlps[0] + fx2.zlps[1] - z0);
                if (fx2.cycle - zt > FL + 2 * ZP + 1500) fail("ZLP: transfer with the reply not ended in time");
                if (fx2.zlps[0] + fx2.zlps[1] - z0 < 1 || fx2.zlps[0] + fx2.zlps[1] - z0 > 2) fail("ZLP: 1 or 2 ZLPs per idle period");
                repeat (j * 700 + 5) @(posedge clk);
            end
            // one idle period, one ZLP per endpoint: nothing more while quiet
            z0 = fx2.zlps[0] + fx2.zlps[1];
            repeat (4 * ZP) @(posedge clk);
            if (fx2.zlps[0] + fx2.zlps[1] != z0) fail("ZLP: repeated while idle");
            // 55 b3: off. The transfer holding the next reply stays open; on again: it ends
            wr1(8'h55, 8'h08); rd1(8'h55, b); if (b != 8'h08) fail("ZLP: 55 b3 reads back");
            zr = tagc;
            fill(0, 1, 4'b1010, 4'hf, 8'h40, 32'h00, 0); i2c_write(8'ha0, 12); done_exp = done_exp + 1;
            wait_rep(zr + 1);
            z0 = fx2.zlps[0] + fx2.zlps[1];
            repeat (FL + 4 * ZP) @(posedge clk);
            if (fx2.zlps[0] + fx2.zlps[1] != z0 || fx2.xn[0] + fx2.xn[1] == 0) fail("ZLP: 55 b3 did not switch it off");
            else $display("  ZLP off (55 b3): the transfer stays open (%0d + %0d packets waiting)", fx2.xn[0], fx2.xn[1]);
            wr1(8'h55, 8'h00);
            xfer_idle(3 * ZP + 2000);
            if (fx2.xn[0] + fx2.xn[1] != 0) fail("ZLP: not ended after 55 b3 back to 0");
            else $display("  ZLP on again: the open transfer ended by the end of the I2C write (+%0d cycles)", zw);
        end
    endtask

    integer e0, r0, q0, nb;
    reg [31:0] v;
    initial begin
        pf = $fopen("dv_producer.txt", "w");
        fx2.open_file("dv_packets.txt");
        repeat (40) @(posedge clk);
        // ---------------- identity
        i2c_read(8'h00, 4);
        if (rbuf[0] != 8'h4d || rbuf[1] != 8'h01 || rbuf[2] != 8'h01 || rbuf[3] != 8'h07) fail("common identity");
        i2c_read(8'h20, 4);
        if (rbuf[0] != 8'h44 || rbuf[1] != 8'h56 || rbuf[2] != 8'h07 || rbuf[3] != {HAS_TRACE != 0, HAS_TEST != 0, 5'd0, HAS_IR != 0}) fail("image tag 'DV' / revision / options");
        i2c_read(8'h94, 1); if (rbuf[0] != 8'd32) fail("queue capacity 32 entries");
        // streams can't start while PA3 is high (interlock)
        wr1(8'h04, 8'h01); repeat (10) @(posedge clk);
        if (sen) fail("streams run while PA3 high");
        wr1(8'h04, 8'h00);
        // the PCI layer can't be enabled while PA3 is high either
        ctlw(32'h1); rd1(8'h40, b); if (b[0]) fail("layer enabled while PA3 high");
        // alt 3 with our firmware: PA3 low, PRST# released
        pa3 = 0; repeat (40) @(posedge clk);
        prst_n = 1; repeat (20) @(posedge clk);
        mask = 0;
        ctlw(32'h8);                             // clear the fault code 6 left by the attempt (if any)
        // ---------------- refused while off
        cfg_rd(8'h00); if (st != 5) fail("PCI op not refused while disabled");
        if (gnt_n !== 1'b1) fail("GNT# not high while disabled");

        // ---------------- layer on: config through the staged registers
        ctlw(32'h1);
        rd1(8'h40, b); if (b != 8'h01) fail("control 01");
        cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("config read 00 (staged)");
        // entry and go as two writes (the host's non-contiguous mode): one start
        fill(0, 1, 4'b1010, 4'hf, 8'h40, 32'h08, 0); i2c_write(8'h24, 12); wr1(8'h30, 8'h01);
        done_exp = done_exp + 1; repeat (2000) @(posedge clk);
        i2c_read(8'h30, 11);
        if (rbuf[0] != done_exp || rbuf[1] != done_exp || rbuf[3] != tagc || {rbuf[10], rbuf[9], rbuf[8], rbuf[7]} != 32'h0c001061)
            fail("entry, then go in a second write");
        if (gnt_n !== 1'b1) fail("GNT# parked without control b1");
        // ---------------- config through the queue port: 3 entries in one I2C write, replies over I2C
        fill(0, 1, 4'b1010, 4'hf, 8'h40, 32'h08, 0);
        fill(12, 1, 4'b1011, 4'hf, 8'h40, 32'h10, BAR);
        fill(24, 1, 4'b1010, 4'hf, 8'h40, 32'h10, 0);
        i2c_write(8'ha0, 36);
        done_exp = done_exp + 3;
        repeat (3000) @(posedge clk);
        i2c_read(8'h30, 11);
        if (rbuf[0] != done_exp || rbuf[1] != done_exp) begin $display("  acc %0d done %0d exp %0d", rbuf[0], rbuf[1], done_exp); fail("queue port: 3 entries"); end
        if (rbuf[3] != tagc || rbuf[4] != 0 || {rbuf[10], rbuf[9], rbuf[8], rbuf[7]} != BAR) fail("queue port: BAR0 read back");
        cfg_wr(8'h04, 32'h0000_0006, 4'h3);      // Command: memory + bus master
        // ---------------- INTA# policy: IntMask cleared first thing (host polls IntEvent)
        mem_wr(BAR + 32'h8c, 32'hffffffff, 4'hf);
        mem_rd(BAR + 32'h88); if (st != 0 || rd != 0) fail("IntMask not clear");
        mem_rd(BAR + 32'h00); if (st != 0 || rd != 32'h01010010) fail("OHCI Version");
        // ---------------- target RAM through the tunnel (ops 4/5)
        for (i = 0; i < 8; i = i + 1) run(4, 0, 4'hf, 0, 4 * (16 + i), 32'hc0de0000 + i);
        run(5, 0, 4'hf, 0, 4 * 19, 0); if (st != 0 || rd != 32'hc0de0003) fail("op 5 RAM read");

        // ---------------- streams on; park + target
        streams(1);
        ctlw(32'h7);
        rd1(8'h40, b); if (b != 8'h07) fail("control 07");
        repeat (40) @(posedge clk);
        if (gnt_n !== 1'b0) fail("GNT# not parked with control b1");
        // DMA reads: RAM, synthesized (the IR descriptors), write-through, region 3 (IR sink: reads 0)
        dma(0, TB + 32'h10000 + 64, 8, 4'hf); dma_wait;
        for (i = 0; i < 8; i = i + 1) if (fw.dma_data[i] !== 32'hc0de0000 + i) fail("DMA read from RAM");
        $display("  DMA read 8 quadlets from RAM: %0d transactions", fw.dma_restarts + 1);
        dma(0, TB + 32'h000f0, 8, 4'hf); dma_wait;     // descriptor 15 (branch to 0), then 0x100 = 0
        if (fw.dma_data[0] !== 32'h280c1000 || fw.dma_data[1] !== TB + 32'h3f000 || fw.dma_data[2] !== TB + 32'h1 ||
            fw.dma_data[3] !== 32'h1000 || fw.dma_data[4] !== 0 || fw.dma_data[7] !== 0) fail("DMA read of the IR descriptors");
        dma(0, TB + 32'h00010, 4, 4'hf); dma_wait;
        if (fw.dma_data[1] !== TB + 32'h31000 || fw.dma_data[2] !== TB + 32'h21) fail("IR descriptor 1");
        dma(0, TB + 32'h20000, 2, 4'hf); dma_wait;
        if (fw.dma_data[0] !== 0 || fw.dma_data[1] !== 0) fail("write-through region reads 0");
        dma(0, TB + 32'h30000, 1, 4'hf); dma_wait;
        if (fw.dma_err || fw.dma_data[0] !== 0) fail("region 3 (IR sink) reads 0");
        dma(0, 32'h0200_0000, 1, 4'hf); dma_wait;
        if (!fw.dma_err) fail("outside TGT_BASE must not be claimed");
        // DMA writes: write-through (partial first quadlet), RAM (stored and forwarded)
        e0 = n_ev;
        for (i = 0; i < 6; i = i + 1) fw.dma_data[i] = 32'h11110000 + i;
        dma(1, TB + 32'h20040, 6, 4'h3); dma_wait; wait_ev(e0 + 6);
        if (n_ev - e0 != 6) fail("DMA write events count");
        for (i = 0; i < 6; i = i + 1)
            if (ev_addr[e0+i] != TB + 32'h20040 + 4 * i || ev_data[e0+i] != 32'h11110000 + i ||
                ev_be[e0+i] != ((i == 0) ? 4'h3 : 4'hf)) fail("DMA write event content");
        e0 = n_ev;
        for (i = 0; i < 4; i = i + 1) fw.dma_data[i] = 32'h22220000 + i;
        dma(1, TB + 32'h10000 + 32, 4, 4'hf); dma_wait; wait_ev(e0 + 4);
        if (n_ev - e0 != 4) fail("RAM write events");
        run(5, 0, 4'hf, 0, 32 + 8, 0); if (st != 0 || rd != 32'h22220002) fail("RAM written by DMA");
        // ---------------- concurrency: 40 DMA write quadlets + 10 queued tunnel reads (8 + 2 per I2C write)
        e0 = n_ev; r0 = tagc;
        for (i = 0; i < 40; i = i + 1) fw.dma_data[i] = 32'h33330000 + i;
        dma(1, TB + 32'h20100, 40, 4'hf);
        for (i = 0; i < 8; i = i + 1) fill(12 * i, 1, 4'b0110, 4'hf, 0, BAR + 32'h1c, 0);
        i2c_write(8'ha0, 96);
        for (i = 0; i < 2; i = i + 1) fill(12 * i, 1, 4'b1010, 4'hf, 8'h40, 32'h00, 0);
        i2c_write(8'ha0, 24);
        done_exp = done_exp + 10;
        for (i = 1; i <= 10; i = i + 1) begin
            wait_rep(r0 + i);
            if (st != 0 || rd != ((i <= 8) ? 32'h31333934 : 32'h581111c1)) fail("queued reply under concurrency");
        end
        dma_wait; wait_ev(e0 + 40);
        if (n_ev - e0 != 40) fail("events during concurrent tunnel traffic");
        for (i = 0; i < 40; i = i + 1) if (ev_data[e0+i] != 32'h33330000 + i || ev_addr[e0+i] != TB + 32'h20100 + 4*i)
            fail("event order/content under concurrency");
        for (i = 0; i < 10; i = i + 1) if (rep_order[(n_rep - 10 + i) % 1024] != r0 + 1 + i) fail("reply order");
        $display("  concurrent: 40 DMA quadlets and 10 queued tunnel reads, %0d DMA transactions", fw.dma_restarts + 1);
        // ---------------- master IRDY# wait states (and the model's master/parked PAR) against our target
        for (j = 1; j <= 3; j = j + 1) begin
            fw.irdy_wait = j;
            dma(0, TB + 32'h10000 + 64, 8, 4'hf); dma_wait;
            for (i = 0; i < 8; i = i + 1) if (fw.dma_data[i] !== 32'hc0de0000 + i) fail("DMA read with IRDY# wait states");
            e0 = n_ev;
            for (i = 0; i < 5; i = i + 1) fw.dma_data[i] = 32'h77000000 + 256 * j + i;
            dma(1, TB + 32'h20600 + 64 * j, 5, 4'hf); dma_wait; wait_ev(e0 + 5);
            if (n_ev - e0 != 5) fail("events with IRDY# wait states");
            for (i = 0; i < 5; i = i + 1)
                if (ev_data[e0+i] != 32'h77000000 + 256 * j + i || ev_addr[e0+i] != TB + 32'h20600 + 64 * j + 4 * i)
                    fail("event content with IRDY# wait states");
        end
        fw.irdy_wait = 0;
        $display("  IRDY# wait states 1-3: 8 reads and 5 writes each, model PAR as master / parked checked");
        // ---------------- back-pressure: the USB host stalls, the FX2 and the event FIFO fill up
        e0 = n_ev; nb = dut.u_core.u_pci.g_tgt.u_t.n_retries;
        stall_all = 1;
        for (j = 0; j < 4; j = j + 1) begin
            for (i = 0; i < 200; i = i + 1) fw.dma_data[i] = 32'h44000000 + 256 * j + i;
            dma(1, TB + 32'h21000 + 1024 * j, 200, 4'hf);
            if (j == 3) begin repeat (20000) @(posedge clk); stall_all = 0; end
            dma_wait;
        end
        stall_all = 0;
        wait_ev(e0 + 800);
        if (n_ev - e0 != 800) fail("events lost under back-pressure");
        for (j = 0; j < 4; j = j + 1) for (i = 0; i < 200; i = i + 1)
            if (ev_data[e0 + 200*j + i] != 32'h44000000 + 256 * j + i || ev_addr[e0 + 200*j + i] != TB + 32'h21000 + 1024*j + 4*i)
                fail("event content under back-pressure");
        $display("  back-pressure: %0d target retries, 800/800 events", dut.u_core.u_pci.g_tgt.u_t.n_retries - nb);
        if (dut.u_core.u_pci.g_tgt.u_t.n_retries == nb) fail("no target Retry under back-pressure");
        // ---------------- zero-length packets after idle: the transfer holding a reply ends
        if (ZLP != 0) zlp_test;
        // ---------------- notices: INTA# change, fault
        wr1(8'h55, 8'h06);
        inta_n = 0; repeat (30) @(posedge clk); inta_n = 1; repeat (30) @(posedge clk);
        inta_n = 0; repeat (3) @(posedge clk); inta_n = 1;     // glitch: filtered
        repeat (200) @(posedge clk);
        i2c_read(8'h92, 2); if (rbuf[0] != 0 || rbuf[1] != 0) fail("92-93 read 0 (no falling-edge counter)");
        // INTA# level: 41 b3 live, 8f b0 debounced (both builds)
        inta_n = 0; repeat (30) @(posedge clk);
        i2c_read(8'h41, 1); if (rbuf[0][3] != 0) fail("41 b3 = INTA# low");
        i2c_read(8'h8f, 1); if (rbuf[0][0] != 0) fail("8f b0 = INTA# low");
        inta_n = 1; repeat (30) @(posedge clk);
        i2c_read(8'h41, 1); if (rbuf[0][3] != 1) fail("41 b3 = INTA# high");
        i2c_read(8'h8f, 1); if (rbuf[0][0] != 1) fail("8f b0 = INTA# high");
        // test source alongside (stream 1)
        if (HAS_TEST) begin
            wbuf[0] = 8'd10; wbuf[1] = 8'd2; i2c_write(8'h07, 2);
            wr1(8'h04, 8'h03); repeat (20000) @(posedge clk); wr1(8'h04, 8'h01);
            if (recs1 < 50) fail("test source records");
        end
        // ---------------- events while streams are off: discarded and counted
        streams(0);
        e0 = n_ev;
        for (i = 0; i < 4; i = i + 1) fw.dma_data[i] = 32'h55550000 + i;
        dma(1, TB + 32'h20800, 4, 4'hf); dma_wait;
        i2c_read(8'h90, 2); if (rbuf[0] != 4 || rbuf[1] != 0) fail("events discarded while streams off: 4");
        cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("tunnel over I2C with streams off");
        // held: Retry until streams run
        wr1(8'h55, 8'h07);
        nb = dut.u_core.u_pci.g_tgt.u_t.n_retries;
        for (i = 0; i < 3; i = i + 1) fw.dma_data[i] = 32'h66660000 + i;
        dma(1, TB + 32'h20900, 3, 4'hf);
        repeat (20000) @(posedge clk);
        if (fw.dma_done) fail("held event: DMA finished while streams off");
        if (dut.u_core.u_pci.g_tgt.u_t.n_retries - nb < 100) fail("held event: no Retry");
        streams(1);
        dma_wait; wait_ev(e0 + 3);
        if (n_ev - e0 != 3 || ev_data[e0] != 32'h66660000 || ev_data[e0 + 2] != 32'h66660002) fail("held events after streams on");
        $display("  held: %0d retries while streams were off, 3/3 events afterwards", dut.u_core.u_pci.g_tgt.u_t.n_retries - nb);
        // fault notice: host off (register 3b) -> fault code 6, reasons b2
        wr1(8'h3b, 8'h00); repeat (300) @(posedge clk);
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("host off: fault code 6");
        if (gnt_n !== 1'b1 || dut.gnt_oe) fail("host off: GNT# not released");
        if (n_note != 5) fail("notices: 5 expected (INTA# low, high, low, high, fault)");
        else begin
            if (note_kind[0] != 1 || note_arg[0] != 0 || note_kind[1] != 1 || note_arg[1] != 1) fail("INTA# notices");
            if (note_kind[2] != 1 || note_arg[2] != 0 || note_kind[3] != 1 || note_arg[3] != 1) fail("INTA# notices (level test)");
            if (note_kind[4] != 2 || note_arg[4] != 8'h46) begin $display("  notice %0d %02x", note_kind[4], note_arg[4]); fail("fault notice"); end
        end
        ctlw(32'h8); ctlw(32'h7);
        // ---------------- command queue: overflow, partial entry, flush
        run(2, 0, 0, 0, 0, 32'd1000);            // a short delay entry works
        if (st != 0) fail("delay op");
        q0 = tagc;
        fill(0, 2, 0, 0, 0, 0, 32'd3000000);     // a long delay keeps the master busy
        i2c_write(8'ha0, 12);
        for (j = 0; j < 6; j = j + 1) begin      // 48 entries into a 32-entry queue
            for (i = 0; i < 8; i = i + 1) fill(12 * i, 6, 0, 0, 0, 0, 0);
            i2c_write(8'ha0, 96);
        end
        i2c_read(8'h56, 2);
        $display("  queue: %0d entries waiting, %0d dropped", rbuf[0], rbuf[1]);
        if (rbuf[1] == 0 || rbuf[0] != 32) fail("queue overflow not seen (32 waiting)");
        for (i = 0; i < 5; i = i + 1) wbuf[i] = 8'h06;
        i2c_write(8'ha0, 5);                     // a partial entry
        i2c_read(8'h8e, 1); if (rbuf[0] != 1) fail("partial entry count");
        wr1(8'h56, 8'h00);                       // flush
        i2c_read(8'h56, 1); if (rbuf[0] != 0) fail("queue flush");
        wr1(8'h57, 8'h00);
        // the delay entry is still running: the host "off" ends it (kill), the layer recovers
        wr1(8'h3b, 8'h00); repeat (50) @(posedge clk);
        wait_rep(q0 + 1);
        $display("  long delay ended by the host off: status %0d", st);
        repeat (200) @(posedge clk);
        done_exp = dut.u_core.donecnt;
        ctlw(32'h8); ctlw(32'h7);
        cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("tunnel after the queue test");
        // ---------------- switch-off by PA3 during DMA reads (streams drained first)
        streams(0);
        // aimed at a claimed target cycle (off reaches the target in T_DATA, 3 edges after T_DEC is
        // seen), the model's master holding IRDY# off: 8 clocks (the cycle ends normally under the
        // soft off) and 24 (longer than OFF_CLKS: the target drives its lines high and lets go)
        for (j = 0; j < 2; j = j + 1) begin
            if (j == 1) recover(32'h7);
            fw.irdy_wait = (j == 0) ? 8 : 24;
            dma(0, TB + 32'h00000, 200, 4'hf);    // the synthesized region (RAM quadlets 0-7 are X in iverilog)
            repeat (100) @(posedge clk);
            @(negedge clk); while (dut.u_core.u_pci.g_tgt.u_t.st != 3'd1) @(negedge clk);
            pa3 = 1;                              // the contention checker stays on
            i = 0;
            while ((dut.ad_oe || dut.cbe_oe || dut.frame_oe || dut.irdy_oe || dut.gnt_oe || dut.trdy_oe ||
                    dut.devsel_oe || dut.stop_oe || dut.par_oe) && i < 40) begin
                @(posedge clk); i = i + 1;
                if (dut.gnt_oe && gnt_n !== 1'b1 && i > 3) fail("PA3: GNT# still low");
            end
            $display("  PA3 high in a target cycle (IRDY# %0d clocks late): every PCI pad released %0d clocks later", fw.irdy_wait, i);
            if (i > 22) fail("PA3: pads not released within 22 clocks");
            repeat (400) @(posedge clk);
            dma_abort; fw.irdy_wait = 0;
        end
        pa3 = 0; repeat (300) @(posedge clk);
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("PA3: fault code 6");
        rd1(8'h3b, b); if (b[0] != 1) fail("PA3: reason b0");
        ctlw(32'h8); ctlw(32'h1);
        cfg_rd(8'h00); if (st != 0) fail("PA3: recovery");
        // ---------------- keep-alive (no I2C for 2^18 clocks)
        repeat (270000) @(posedge clk);
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("keep-alive: fault code 6");
        rd1(8'h3b, b); if (b[1] != 1) fail("keep-alive: reason b1");
        ctlw(32'h8); ctlw(32'h1);
        // ---------------- watchdog (a target that never answers)
        fw.hang = 1; cfg_rd(8'h00); fw.hang = 0;
        if (st != 4) fail("watchdog status");
        status(sw); if (!sw[4] || sw[3:0] != 4'd1) fail("watchdog fault code");
        cfg_rd(8'h00); if (st != 5) fail("not refused while faulted");
        ctlw(32'h9); cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("recovery after the watchdog");
        ctlw(32'h0);
        streams(1); repeat (100) @(posedge clk); streams(0);

        // ---------------- soft switch-off of the master (PA3) aimed at S_STEP, S_ADDR and S_DATA;
        // the checker stays on: s/t/s lines driven high before release, AD driven while IRDY# is ours
        ctlw(32'h8); ctlw(32'h1);
        off_st = -1;
        fork
            cfg_rd(8'h00);                       // 4 address-stepping clocks (flags 0x40)
            begin @(negedge clk); while (!(mst == 4'd2 && dut.u_core.u_pci.u_m.cnt == 3)) @(negedge clk); pa3 = 1; end
        join
        if (off_st != 2) begin $display("  off seen in state %0d", off_st); fail("soft off: not aimed at S_STEP"); end
        if (st != 4) fail("soft off in S_STEP: status 4 (nothing on the bus)");
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("soft off in S_STEP: fault code 6");
        $display("  soft off in S_STEP: status %0d, fault code %0d", st, sw[3:0]);
        recover(32'h1);
        off_st = -1;
        fork
            cfg_rd(8'h00);
            begin @(negedge clk); while (!(mst == 4'd2 && dut.u_core.u_pci.u_m.cnt == 1)) @(negedge clk); pa3 = 1; end
        join
        if (off_st != 3) begin $display("  off seen in state %0d", off_st); fail("soft off: not aimed at S_ADDR"); end
        if (st != 0 || rd != 32'h581111c1) fail("soft off in S_ADDR: the started read completes");
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("soft off in S_ADDR: fault code 6");
        $display("  soft off in S_ADDR: the started read completed (status %0d, %08x), fault code %0d", st, rd, sw[3:0]);
        recover(32'h1);
        off_st = -1; nb = bad_irdy_ad;
        fw.hang = 1;                             // a write held in S_DATA by a target that never answers
        fork
            cfg_wr(8'h3c, 32'h5, 4'h1);
            begin @(negedge clk); while (mst != 4'd4) @(negedge clk); repeat (10) @(negedge clk); pa3 = 1; end
        join
        fw.hang = 0;
        if (off_st != 4) begin $display("  off seen in state %0d", off_st); fail("soft off: not aimed at S_DATA"); end
        if (st != 4) fail("soft off in S_DATA: status 4 (watchdog end)");
        status(sw); if (!sw[4] || sw[3:0] != 6) fail("soft off in S_DATA: fault code 6 (not 1)");
        if (bad_irdy_ad != nb) fail("soft off in S_DATA: AD released under IRDY#");
        $display("  soft off in S_DATA (write, hanging target): status %0d, fault code %0d, IRDY# high before release", st, sw[3:0]);
        recover(32'h1);

        // ---------------- readback faults (a third driver), codes 2, 3, 4, 7 on tunnel cycles
        fork cfg_wr(8'h3c, 32'h5, 4'h1); inject_at(2, 2); join
        if (st != 4) fail("readback fault: reply status 4");
        inject_check; ctlw(32'h8); ctlw(32'h1);
        fork cfg_rd(8'h00); inject_at(3, 3); join
        inject_check; ctlw(32'h8); ctlw(32'h1);
        fork cfg_wr(8'h3c, 32'h5, 4'h1); inject_at(4, 4); join
        inject_check; ctlw(32'h8); ctlw(32'h1);
        fork cfg_wr(8'h3c, 32'h5, 4'h1); inject_at(7, 7); join
        inject_check; ctlw(32'h8); ctlw(32'h1);
        // GNT# readback (driven high, read low): a switch-off, reason b3
        inject_at(8, 6); inject_check;
        rd1(8'h3b, b); if (b[3] != 1) fail("GNT# readback: reason b3");
        ctlw(32'h8); ctlw(32'h7);
        // code 5: our target's DEVSEL# during a DMA read
        dma(0, TB + 32'h00100, 50, 4'hf);
        inject_at(5, 5); inject_check;
        dma_abort;
        ctlw(32'h8); ctlw(32'h7);
        cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("tunnel after the readback faults");

        // ---------------- grant timeout: FRAME# held low by a third driver, the bus never idle
        inj = 9;
        cfg_rd(8'h00);
        inj = 0;
        if (st != 7) begin $display("  status %0d", st); fail("grant timeout: status 7"); end
        status(sw); if (sw[4]) fail("grant timeout: no fault expected");
        repeat (50) @(posedge clk);
        cfg_rd(8'h00); if (st != 0 || rd != 32'h581111c1) fail("tunnel after the grant timeout");
        $display("  grant timeout: status 7, layer still on");

        // ---------------- BAR0 inside the target window: flagged (41 b7)
        cfg_wr(8'h10, TB + 32'h800, 4'hf);
        rd1(8'h41, b); if (!b[7]) fail("BAR0 inside TGT_BASE not flagged");
        cfg_wr(8'h10, BAR, 4'hf);
        rd1(8'h41, b); if (b[7]) fail("BAR0 flag not cleared");

        // ---------------- hold mode: the event being written when streams stop is counted
        streams(1);
        wr1(8'h55, 8'h01);
        drain;
        i2c_read(8'h90, 2); v = {16'd0, rbuf[1], rbuf[0]};
        nb = ev_cut;
        for (i = 0; i < 20; i = i + 1) fw.dma_data[i] = 32'h88880000 + i;
        dma(1, TB + 32'h20a00, 20, 4'hf);
        @(negedge clk); while (!(dut.u_core.k_start && dut.u_core.k_is_ev)) @(negedge clk);
        pa3 = 1;
        repeat (300) @(posedge clk);
        dma_abort;
        $fwrite(fx2.fh, "N\n"); $fwrite(pf, "N\n");
        if (ev_cut - nb != 1) fail("streams did not stop inside an event record");
        i2c_read(8'h90, 2);
        if ({rbuf[1], rbuf[0]} != v[15:0] + 1) begin $display("  90-91 %0d -> %0d", v, {rbuf[1], rbuf[0]}); fail("event cut by the stream stop not counted"); end
        else $display("  hold mode: the event cut by the stream stop counted (90-91 %0d -> %0d)", v, {rbuf[1], rbuf[0]});
        recover(32'h0);
        wr1(8'h04, 8'h00);

        repeat (50) @(posedge clk);
        if (bad_fx2) fail("SLRD/SLOE not 0 (or PKTEND without ZLP)");
        if (bad_fd) fail("FD or SLWR driven while streams off");
        if (bad_drv) begin $display("  %0d clocks", bad_drv); fail("a PCI pad driven while the layer was off"); end
        if (bad_gnt) fail("GNT# low without control b1");
        if (bad_tgt) fail("target pins driven without control b2");
        if (fw.n_par_addr != 0 || fw.n_par_data != 0) fail("parity errors seen by the model");
        if (fx2.errors != 0) fail("fx2_model errors");
        if (bad_irdy_ad) fail("AD released while our IRDY# was asserted on a write");
        $display("replies %0d, events %0d, notices %0d, test records %0d, packets EP2 %0d EP6 %0d, drops %0d",
                 n_rep, n_ev, n_note, recs1, fx2.pkts2, fx2.pkts6, drops);
        $display("ZLPs EP2 %0d EP6 %0d (taken %0d, %0d ended no transfer), host transfers %0d of up to %0d packets",
                 fx2.zlps[0], fx2.zlps[1], fx2.zlp_taken, fx2.zlp_empty, fx2.xfers, XFER);
        if (ZLP != 0 && fx2.zlps[0] + fx2.zlps[1] == 0) fail("no ZLP in the whole run");
        $display("checker errors %0d, tb failures %0d", chk.errors, fails);
        $fclose(pf); $fclose(fx2.fh);
        if (chk.errors == 0 && fails == 0) $display("TB PASS"); else $display("TB FAIL");
        $finish;
    end

    initial begin #900_000_000; $display("ERROR tb: timeout"); $finish; end
endmodule
