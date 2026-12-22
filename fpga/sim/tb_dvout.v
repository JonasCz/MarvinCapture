// tb_dvout: the dvout image (fpga/dvout, phase 3: docs/reference/fpga-dv.md#the-dvout-image) against
// fw3226_model's IT DMA (descriptor blocks fetched ahead, payload reads, one packet per bus cycle,
// cycleMatch, status writebacks), aplay_fx2_model (EP2/EP6 OUT, the host stream from dvout_gen) and
// pci_check on every edge. The host programs everything through the tunnel over I2C, as
// p1394_transport_tunnel.c does: PCI set-up, the event drain (9d-9f, a0-ff), the IT reset and
// registers 60-63, the template + pre-fill, the context start with cycleMatch = now + LEAD cycles.
// Logs (checked by check_dvout.py): it_tx.txt (the model's transmitted packets "T cycle len hdr hex",
// "M cycle" = nothing ready), drain.txt ("D pops avail hex" per drain read), regs.txt (60-81 at the end),
// tb.txt (the start cycle S and the scenario).
// Scenario knobs: KIND (via the generated stream), STALL (the generator delays chunks: underruns),
// CTL (reg 60: b1 debt repay, b2 zero-length underruns), AHEAD (model fetch depth), RESET_AT (a bus
// reset of RESET_LEN cycles after RESET_AT cycles of streaming), DEVSEL_CLK / TW (model speed).
`timescale 1ns/1ps
module tb_dvout;
    parameter integer CYC = 3750;                // IFCLK per 1394 cycle (125 us at 30 MHz)
    parameter integer CHUNK = 4;                 // OUT packets per endpoint turn (reg 61 + 1)
    parameter integer NPK = 640;                 // host packets in the stream (dvout_gen)
    parameter integer CTL = 3;                   // reg 60
    parameter integer AHEAD = 2;
    parameter integer RESET_AT = 0;              // > 0: bus reset (cycle starts suppressed) after this many cycles
    parameter integer RESET_LEN = 6;
    parameter integer DEVSEL_CLK = 2;
    parameter integer TW = 1;
    parameter integer BADWB = 0;                 // every Nth IT status writeback with event 0x1b (review S3)
    parameter integer EVFULL = 0;                // 1: AR-like writes all along, and the host does not read the drain for 350 cycles
    parameter integer LEAD = 40;                 // cycleMatch: start cycle = cycle timer + LEAD
    parameter integer TAIL = 40;                 // cycles run after the last host packet is due
    localparam T = 250;                          // quarter of a 1 MHz I2C bit
    localparam [31:0] TB  = 32'h0100_0000;
    localparam [31:0] BAR = 32'h0200_0000;
    localparam real HALF = 16.667;
    reg clk = 0; always #(HALF) clk = ~clk;
    reg prst_n = 0, pa3 = 1, go = 0, t0 = 0;
    integer i, j, fails = 0;

    // ------------------------------------------------------------ PCI bus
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

    // ------------------------------------------------------------ FX2 (alt 2: EP2 + EP6 OUT)
    wire [7:0] fd; wire slrd, slwr, pktend, sloe; wire [1:0] fifoadr;
    wire flaga, flagb, flagc;
    aplay_fx2_model #(.CHUNK(CHUNK), .MAXB(1 << 20), .MAXC(4096), .MHZ(30), .HOST_CYC(600)) fx2 (
        .ifclk(clk), .fd(fd), .fpga_fd_oe(1'b0), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .go(go), .t0(t0));

    // ------------------------------------------------------------ DUT
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    dvout #(.LEASE_BITS(26), .WD_CLKS(100), .GNT_CLKS(3000)) dut (
        .ifclk(clk), .fd(fd), .slrd(slrd), .slwr(slwr), .pktend(pktend), .fifoadr(fifoadr), .sloe(sloe),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .pci_inta_n(1'b1),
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

    reg [7:0] wbuf [0:127]; reg [7:0] rbuf [0:63];
    `include "i2c_master.vh"
    task fail(input [8*80-1:0] msg); begin $display("ERROR tb: %0s at %0t", msg, $time); fails = fails + 1; end endtask
    `include "ev_drain.vh"

    // ------------------------------------------------------------ safety watch
    integer fd_drv = 0, slrd_pa3 = 0, rd_retry = 0, wb_retry = 0;
    always @(posedge clk) begin
        if (slwr !== 1'b0 || pktend !== 1'b0) fd_drv = fd_drv + 1;
        if (pa3 && dut.pa3_blk && slrd === 1'b1) slrd_pa3 = slrd_pa3 + 1;
        // a claimed IT writeback answered with Retry (STOP# without TRDY# at the decode edge)
        if (dut.u_core.u_pci.g_tgt.u_t.st == 3'd1 && dut.u_core.u_pci.g_tgt.u_t.hit && dut.u_core.u_pci.g_tgt.u_t.wr &&
            dut.u_core.u_pci.g_tgt.u_t.it_wb && dut.u_core.u_pci.g_tgt.u_t.ev_valid && !dut.u_core.u_pci.g_tgt.u_t.ev_take)
            wb_retry = wb_retry + 1;
    end

    // ------------------------------------------------------------ host side (tunnel over I2C)
    reg [7:0] tagc = 0, done_exp = 0;
    reg [7:0] st; reg [31:0] rd;
    integer dlog;
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask
    task rd1(input [7:0] r, output [7:0] v); begin i2c_read(r, 1); v = rbuf[0]; end endtask
    task run(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags, input [31:0] addr, input [31:0] data);
        reg [7:0] rt;
        begin
            tagc = tagc + 1; rt = tagc; rep_seen[rt] = 0;
            wbuf[0] = op; wbuf[1] = {be, cmd}; wbuf[2] = tagc; wbuf[3] = flags;
            wbuf[4] = addr[7:0]; wbuf[5] = addr[15:8]; wbuf[6] = addr[23:16]; wbuf[7] = addr[31:24];
            wbuf[8] = data[7:0]; wbuf[9] = data[15:8]; wbuf[10] = data[23:16]; wbuf[11] = data[31:24];
            wbuf[12] = 8'h01;
            i2c_write(8'h24, 13);
            done_exp = done_exp + 1;
            ev_reply(rt);
            i2c_read(8'h30, 2);
            if (!rep_seen[rt] || rbuf[0] != done_exp || rbuf[1] != done_exp) begin fail("no reply"); st = 8'hff; done_exp = dut.u_core.donecnt; end
            else begin st = rep_status[rt]; rd = rep_data[rt]; end
        end
    endtask
    task cfg_wr(input [7:0] r, input [31:0] v, input [3:0] be); run(1, 4'b1011, be, 8'h40, {24'd0, r}, v); endtask
    task mem_rd(input [31:0] a); run(1, 4'b0110, 4'hf, 0, a, 0); endtask
    task mem_wr(input [31:0] a, input [31:0] v); begin run(1, 4'b0111, 4'hf, 0, a, v); if (st != 0) fail("tunnel write"); end endtask
    task ctlw(input [31:0] v); run(3, 0, 0, 0, 0, v); endtask

    // ------------------------------------------------------------ the run
    integer S, tlog, w, ndma;
    reg [7:0] v;
    initial begin
        dlog = $fopen("drain.txt", "w"); ev_log = dlog;
        tlog = $fopen("tb.txt", "w");
        repeat (2) @(posedge clk);
        fw.it_log = $fopen("it_tx.txt", "w");
        fw.it_ahead = AHEAD;
        fw.it_bad_every = BADWB;
        fw.it_cyc_clk = CYC;
        fx2.load(".");
        repeat (40) @(posedge clk);
        i2c_read(8'h00, 4);
        if (rbuf[0] != 8'h4d || rbuf[1] != 8'h05) fail("identity: magic 4d, design 5");
        i2c_read(8'h20, 4);
        if (rbuf[0] != 8'h44 || rbuf[1] != 8'h4f || rbuf[2] != 8'h05) fail("identity: 'D' 'O' rev 5");
        i2c_read(8'h60, 1);
        if (rbuf[0] != 8'h00) fail("IT control power-up 00");
        if (slrd !== 1'b0 || sloe !== 1'b0) fail("SLRD / SLOE before the IT engine is on");
        pa3 = 0; repeat (40) @(posedge clk);
        prst_n = 1; repeat (20) @(posedge clk);
        mask = 0;
        wr1(8'h55, 8'h02);                                // fault notices
        ctlw(32'h8); ctlw(32'h1);
        cfg_wr(8'h0c, 32'h0, 4'h2);                       // latency timer 0
        cfg_wr(8'h10, BAR, 4'hf);
        cfg_wr(8'h04, 32'h0000_0006, 4'h3);               // memory + bus master
        mem_wr(BAR + 32'h08c, 32'hffffffff);              // IntMaskClear
        ctlw(32'h7);                                      // layer, GNT# parked, target
        ev_all;

        // ---------------- events through the drain: DMA writes into region 2 (AR-like) and region 1
        for (i = 0; i < 6; i = i + 1) fw.dma_data[i] = 32'h5a000000 + i;
        fw.ir_job(1, TB + 32'h0002_1000, 6);
        fw.dma_data[0] = 32'hc0ffee01; fw.ir_job(1, TB + 32'h0001_0040, 1);
        repeat (200) @(posedge clk);
        ev_all;
        $fwrite(tlog, "EVENTS 01021000 6 5a000000 01010040 1 c0ffee01\n");

        // ---------------- IT reset and set-up
        wr1(8'h60, 8'h00);
        wr1(8'h61, CHUNK - 1);
        wr1(8'h62, 8'h45);                                // tag 1, channel 5
        wr1(8'h63, 8'h00);                                // S100, sy 0
        wr1(8'h60, CTL[7:0] | 8'h01);
        go = 1;                                           // the host sends (template + packets)
        // pre-fill: until the ring is nearly full (66-67 < 200 quadlets free; reg 81 is now the blocks in
        // flight, 0 before the start)
        w = 0; i2c_read(8'h66, 2);
        while ({rbuf[1], rbuf[0]} >= 200 && w < 200) begin i2c_read(8'h66, 2); w = w + 1; end
        i2c_read(8'h64, 3);
        $display("  pre-fill: status %02x, blocks %02x, ring free %0d quadlets", rbuf[0], rbuf[1], rbuf[2]);
        // ---------------- the context, cycleMatch = now + LEAD
        mem_wr(BAR + 32'h204, 32'hffffffff);
        mem_rd(BAR + 32'h0f0);
        S = rd[31:25] * 8000 + rd[24:12] + LEAD;
        mem_wr(BAR + 32'h09c, 32'hffffffff);              // IsoXmitIntMaskClear
        mem_wr(BAR + 32'h20c, TB + 32'h1000 + 32'h3);
        mem_wr(BAR + 32'h200, 32'h8000_8000 | ({16'd0, fw.it_ct15(S)} << 16));
        mem_rd(BAR + 32'h200);
        if (!rd[15]) fail("IT context not running");
        if (fw.it_cycle >= S) fail("start cycle passed before the context started (raise LEAD)");
        $fwrite(tlog, "S %0d\nNPK %0d\nCTL %0d\n", S, NPK, CTL);
        while (fw.it_cycle < S) @(posedge clk);
        t0 = 1;
        // ---------------- stream; host polls the registers and drains meanwhile; optional bus reset
        j = 0; ev_drops = 0; ev_max = 0; n_note = 0;
        if (EVFULL != 0) begin fw.it_ar_every = 4; $fwrite(tlog, "ARLIKE 1\n"); end
        while (fw.it_cycle < S + NPK + TAIL) begin
            if (RESET_AT > 0 && j == 0 && fw.it_cycle >= S + RESET_AT) begin
                fw.it_pause = RESET_LEN; j = 1; $fwrite(tlog, "RESET %0d %0d\n", fw.it_cycle, RESET_LEN);
            end
            i2c_read(8'h64, 2);
            if (rbuf[0][1]) begin fail("framing error"); $display("  status %02x", rbuf[0]); end
            if (EVFULL == 0) begin                        // the host's RAM port beside the block table (AV/C while playing)
                run(4, 0, 4'hf, 0, 32'h0000_0174, 32'hca5e0000 + fw.it_cycle);
                if (st != 0) fail("op 4 while IT runs");
                run(5, 0, 4'hf, 0, 32'h0000_0174, 0);
                if (st != 0 || rd[31:16] != 16'hca5e) fail("op 5 while IT runs");
            end
            if (EVFULL == 0 || fw.it_cycle < S + 100 || fw.it_cycle >= S + 450) ev_all;
            repeat (CYC) @(posedge clk);
        end
        if (EVFULL != 0) begin
            fw.it_ar_every = 0; repeat (2 * CYC) @(posedge clk); ev_all;
            $display("  event FIFO full: at most %0d bytes, %0d events dropped, %0d events read, %0d loss notices, %0d cycles missed",
                     ev_max, ev_drops, n_ev, n_note, fw.it_miss);
            if (ev_drops == 0 || n_note == 0 || note_kind[0] != 3) fail("a full event FIFO while IT runs: no drop / no loss notice");
        end
        // ---------------- stop
        mem_wr(BAR + 32'h204, 32'h0000_8000);
        w = 0; mem_rd(BAR + 32'h200);
        while (rd[10] && w < 100) begin mem_rd(BAR + 32'h200); w = w + 1; end
        if (rd[10]) fail("IT context still active");
        repeat (2 * CYC) @(posedge clk);
        i2c_read(8'h60, 34);
        $fwrite(tlog, "BADWB %0d\n", fw.it_bad_n);
        $fwrite(tlog, "REGS ");
        for (i = 0; i < 34; i = i + 1) $fwrite(tlog, "%02x", rbuf[i]);
        $fwrite(tlog, "\n");
        $display("  regs 64-71: status %02x blocks %02x free %0d data %0d empty %0d under %0d skip %0d debt %0d bad %0d",
                 rbuf[4], rbuf[5], {rbuf[7], rbuf[6]}, {rbuf[9], rbuf[8]}, rbuf[10], {rbuf[13], rbuf[12]}, {rbuf[15], rbuf[14]},
                 rbuf[16], rbuf[17]);
        // ---------------- PA3 high (alt 0 / SET_CONFIGURATION): the reader stops at once
        pa3 = 1; repeat (400) @(posedge clk);
        if (slrd !== 1'b0 || sloe !== 1'b0) fail("SLRD / SLOE while PA3 is high");
        // ---------------- end
        $display("  model: %0d packets sent, %0d cycles missed, %0d blocks fetched, %0d writebacks, dead %0d; drains %0d",
                 fw.it_sent, fw.it_miss, fw.it_fetched, fw.it_wbs, fw.it_dead_n, ev_reads);
        $display("  safety: SLWR/PKTEND driven %0d, SLRD while PA3 %0d, writeback Retries %0d, pci_check %0d, fx2 %0d",
                 fd_drv, slrd_pa3, wb_retry, chk.errors, fx2.errors);
        if (fw.it_dead_n != 0) fail("IT context dead");
        if (chk.errors != 0) fail("pci_check errors");
        if (fw.n_par_addr != 0 || fw.n_par_data != 0) fail("parity errors");
        if (fx2.errors != 0) fail("fx2 model errors");
        if (fd_drv != 0 || slrd_pa3 != 0) fail("FX2 pins");
        if (wb_retry != 0) fail("an IT writeback was Retried");
        if (dut.u_core.u_pci.g_tgt.u_t.n_retries != 0) $display("  note: %0d target Retries (event slot)", dut.u_core.u_pci.g_tgt.u_t.n_retries);
        $fclose(dlog); $fclose(tlog); $fclose(fw.it_log);
        if (fails == 0) $display("TB PASS"); else $display("TB FAIL (%0d)", fails);
        $finish;
    end
endmodule
