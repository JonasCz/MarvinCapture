// dv: the 1394 image (design id 1, tag 'DV') for the Pinnacle 500/700/510/710-USB and the MovieBox
// Deluxe (EP1C3T144C8, same FPGA wiring on every model). Phase 1: the shared PCI layer (tunnel
// master, arbiter with GNT# parking, target "host memory", event records out over the alt-3 IN
// stream). Phase 2: isochronous receive (HAS_IR): the FW3226's IR DMA (buffer-fill + isochHeader)
// reads the IR descriptors synthesized here (region 0, offsets 0x000-0x0ff) and writes the packets
// into target region 3, the IR sink; dv_ir.v turns them into records on stream 1 (stream type 1).
// Phase 3 (IT playout) plugs in the same way (region-0 offsets 0x100+, region-3 reads).
// Spec and registers: docs/reference/fpga-dv.md, docs/reference/fpga-dv.md#isochronous-receive; the logic:
// dv_core.v, dv_ir.v.
//
// SAFETY: driven pads, and nothing else (lint allow-list, pads.sh):
//   - FD 144, 1-7: only while streams are enabled (register 04 b0) and the interlock allows.
//   - 127 SLRD, 133 SLOE: constant 0. 128 SLWR: pulses only while streams run. 130 PKTEND: one
//     pulse per endpoint after an idle period (ZLP, docs/reference/fpga-dv.md#zero-length-packet-after-idle), only while streams run.
//     131/132 FIFOADR: 00 or 10 (EP2/EP6), as every streaming image.
//   - 143 SDA: open drain (I2C slave 0xf0). 142 SCL: input only, forever.
//   - PCI, only while the layer is enabled (control b0 via tunnel op 3) and not switched off:
//     master: AD, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99, PAR 129 (one clock behind) during a
//     tunnel cycle, after 16 idle edges; target (control b2, only while GNT# is parked): TRDY# 98,
//     DEVSEL# 97, STOP# 96, AD and PAR on reads; GNT# 125 driven while enabled (low = parked on the
//     FW3226 only with control b1), driven high one clock before release. Weak pull-ups on FRAME#,
//     IRDY#, TRDY#, DEVSEL#, STOP#, GNT#, PAR.
//   - Never driven: 124 (FX2 PA7/FLAGD), 126 (FW3226 INTA#), 134 (PA3), 92 (PCI clock branch), PRST# (FX2 PD2,
//     not an FPGA pad at all).
module dv #(
    parameter integer ILOCK      = 1,          // 1: PA3 low = streams/PCI allowed (vendor firmware rule)
    parameter integer LEASE_BITS = 26,         // 2^26 IFCLK: 2.2 s at 30 MHz
    parameter integer WD_CLKS    = 255,
    parameter integer IDLE_MIN   = 4,          // pci_arb (pciprobe: 2)
    parameter integer GNT_CLKS   = 65535,      // grant timeout (reply status 7)
    parameter integer FLUSH      = 30000,      // 1 ms of IFCLK (30 MHz: IFCLK is the PCI clock); FLUSH_TICK = 0 only
    parameter integer I2C_TIMEOUT = 1500000,
    parameter integer HAS_TRACE  = 0,          // 1: the PCI trace (8 M4K, ~360 LEs; build.sh dbg)
    parameter integer HAS_TEST   = 0,          // 1: the common test source on stream 1 (~400 LEs)
    parameter integer Q_AW       = 9,
    parameter integer EV_AW      = 9,
    parameter integer HAS_IR     = 1,          // phase 2: IR path (stream 1, region 3, descriptors)
    parameter integer IR_AW      = 12,         // IR record FIFO: 2^IR_AW bytes; with IR_5K 12 = 5 KB (10 M4K)
    parameter integer IR_5K      = 1,
    parameter integer ZLP        = 1,          // zero-length packet after idle (docs/reference/fpga-dv.md#zero-length-packet-after-idle; reg 55 b3 = off)
    parameter integer FLUSH_TICK = 1,          // pad flush after 1-2 periods of uptime bit TICK_TB (not FLUSH)
    parameter integer TICK_TB    = 13          // time base of both: uptime bit 13 (16384 IFCLK = 0.55 ms at 30 MHz)
) (
    input  wire        ifclk,                 // 16: FX2 IFCLK, also the FW3226 PCLK
    inout  wire [7:0]  fd,
    output wire        slrd,                  // 127
    output wire        slwr,                  // 128
    output wire        pktend,                // 130
    output wire [1:0]  fifoadr,               // 131, 132
    output wire        sloe,                  // 133
    input  wire        flaga,                 // 141
    input  wire        flagb,                 // 140
    input  wire        flagc,                 // 139
    input  wire        flagd,                 // 124: FX2 PA7/FLAGD, input only
    input  wire        fx2_pa3,               // 134
    input  wire        i2c_scl,               // 142, input only
    inout  wire        i2c_sda,               // 143, open drain
    inout  wire [31:0] pci_ad,
    inout  wire [3:0]  pci_cbe_n,
    inout  wire        pci_frame_n,
    inout  wire        pci_irdy_n,
    inout  wire        pci_trdy_n,
    inout  wire        pci_devsel_n,
    inout  wire        pci_stop_n,
    inout  wire        pci_gnt_n,
    inout  wire        pci_par,
    input  wire        pci_inta_n             // 126: FW3226 INTA# (pin 6, open drain): input only, never driven
);
    localparam [7:0] HDL_REV = 8'h09;          // 9: replies / events / notices over I2C (event drain 9d-9f, a0-ff; no reply copy 33-3a), IR FIFO 5 KB; 8: fill quartile in the packet header (b3:2), register 9c (back-pressure run); 7: INTA# on pad 126 (monitor + notices, docs/reference/fpga-dv.md#inta-interrupts; LEAN parameter gone); 6: soft reset (register 09); 2: PCI-safety review fixes (docs/reference/fpga-dv.md#bus-safety); 3: IR (phase 2); 4: IR resync (hunt), 9b; 5: ZLP after idle
    localparam [31:0] TGT_BASE = 32'h0100_0000;

    // power-on reset: registers power up 0 (ALLOW_POWER_UP_DONT_CARE OFF), rst high for 16 IFCLK
    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    wire soft_rst;                           // regs_common register 09 = A5: the POR again (bitstream kept)
    always @(posedge ifclk) if (soft_rst) por <= 5'd0; else if (rst) por <= por + 5'd1;

    wire        sda_low;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    wire [7:0]  fd_out; wire fd_oe;
    assign fd = fd_oe ? fd_out : 8'bz;

    wire [31:0] ad_o;  wire ad_oe;
    wire [3:0]  cbe_o; wire cbe_oe;
    wire frame_o, frame_oe, irdy_o, irdy_oe, trdy_o, trdy_oe, devsel_o, devsel_oe, stop_o, stop_oe;
    wire par_o, par_oe, gnt_o, gnt_oe;
    wire [15:2] syn_addr;
    wire [31:0] uptime;

    // synthesized region: the IR descriptors (docs/reference/fpga-dv.md#ir-descriptors): 16 INPUT_MORE at offsets
    // 0x000-0x0ff, a ring: k at 16 k: cmd 2, s 1, b 3, reqCount 4096 / dataAddress region 3 + 4 KB k /
    // branch to (k + 1) mod 16, Z = 1 / resCount 4096. Everything else in region 0 reads 0.
    // Register 98 b2 (raw, bring-up): every dataAddress is region 2 + 0xF000 (write-through: the
    // FW3226's unparsed writes come back as events).
    wire [3:0]  dk  = syn_addr[7:4];
    wire [3:0]  dk1 = dk + 4'd1;
    wire        ir_raw, ir_on;
    reg  [31:0] syn_data;
    always @(*) begin
        if (HAS_IR == 0 || syn_addr[15:8] != 8'd0) syn_data = 32'd0;
        else case (syn_addr[3:2])
        2'd0:    syn_data = 32'h280c_1000;
        2'd1:    syn_data = TGT_BASE | {14'd0, 1'b0, !ir_raw, ir_raw ? 4'hf : dk, 12'd0} | 32'h0002_0000;
        2'd2:    syn_data = TGT_BASE | {24'd0, dk1, 4'd1};
        default: syn_data = 32'h0000_1000;
        endcase
    end

    // IR path
    wire        ir_ready, ir_we, wb_drop, x_ok, x_clr, x_wr, x_start, x_en, x_commit;
    wire [7:0]  x_addr, x_wdata, x_ptr, x_rd, x_data;
    wire        x_rd_stb;
    wire [12:0] x_len;
    generate if (HAS_IR != 0) begin : g_ir
        dv_ir u_ir (
            .clk(ifclk), .rst(rst), .clr(x_clr), .ir_we(ir_we), .ad_i(pci_ad), .ir_ready(ir_ready),
            .wb_drop(wb_drop), .raw(ir_raw), .on(ir_on), .p_start(x_start), .p_len(x_len), .p_ok(x_ok), .p_en(x_en), .p_data(x_data),
            .p_commit(x_commit), .r_wr(x_wr), .r_addr(x_addr), .r_wdata(x_wdata), .r_ptr(x_ptr), .r_rd(x_rd),
            .r_stb(x_rd_stb), .tick(uptime[9]));
    end else begin : g_noir
        assign ir_ready = 1'b0; assign wb_drop = 1'b0; assign x_start = 1'b0; assign x_len = 13'd0; assign ir_raw = 1'b0; assign ir_on = 1'b0;
        assign x_en = 1'b0; assign x_data = 8'd0; assign x_commit = 1'b0; assign x_rd = 8'd0;
    end endgenerate

    dv_core #(.HDL_REV(HDL_REV), .ILOCK(ILOCK), .LEASE_BITS(LEASE_BITS), .WD_CLKS(WD_CLKS), .IDLE_MIN(IDLE_MIN),
              .GNT_CLKS(GNT_CLKS), .FLUSH(FLUSH),
              .I2C_TIMEOUT(I2C_TIMEOUT), .HAS_TRACE(HAS_TRACE), .HAS_TEST(HAS_TEST), .Q_AW(Q_AW), .EV_AW(EV_AW),
              .TGT_BASE(TGT_BASE), .NX((HAS_IR != 0) ? 1 : 0), .X_STYPES(24'h1), .X_AWS(IR_AW), .IR_SINK(HAS_IR),
              .ZLP(ZLP), .FLUSH_TICK(FLUSH_TICK), .TICK_TB(TICK_TB), .X_F5K((HAS_IR != 0) ? IR_5K : 0)) u_core (
        .soft_rst(soft_rst),
        .clk(ifclk), .rst(rst),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd), .inta_n(pci_inta_n),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .pktend(pktend), .fx2_pa3(fx2_pa3), .i2c_scl(i2c_scl), .i2c_sda(i2c_sda), .sda_low(sda_low),
        .ad_i(pci_ad), .ad_o(ad_o), .ad_oe(ad_oe), .cbe_i(pci_cbe_n), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_i(pci_frame_n), .frame_o(frame_o), .frame_oe(frame_oe),
        .irdy_i(pci_irdy_n), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .trdy_i(pci_trdy_n), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_i(pci_devsel_n), .devsel_o(devsel_o), .devsel_oe(devsel_oe),
        .stop_i(pci_stop_n), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_i(pci_par), .par_o(par_o), .par_oe(par_oe),
        .gnt_i(pci_gnt_n), .gnt_o(gnt_o), .gnt_oe(gnt_oe),
        .syn_addr(syn_addr), .syn_data(syn_data), .ir_ready(ir_ready), .ir_we(ir_we), .wb_drop(wb_drop),
        .syn_rgn(), .wb_fwd(1'b0), .wb_we(), .tgt_active(), .tgt_ad_oe(), .ev_lossy(ir_on),
        .xm_ra(7'd0), .xm_we(1'b0), .xm_wa(7'd0), .xm_wd(32'd0), .xm_be(4'd0), .xm_q(), .xm_free(),
        .x_start(x_start), .x_len(x_len), .x_ok(x_ok), .x_en(x_en), .x_data(x_data), .x_commit(x_commit), .x_abort(1'b0),
        .x_drop(), .x_clr(x_clr), .x_wr(x_wr), .x_addr(x_addr), .x_wdata(x_wdata), .x_ptr(x_ptr), .x_rd_data(x_rd), .x_rd_stb(x_rd_stb),
        .uptime(uptime), .layer_on(), .fault());

    assign pci_ad       = ad_oe     ? ad_o     : 32'bz;
    assign pci_cbe_n    = cbe_oe    ? cbe_o    : 4'bz;
    assign pci_frame_n  = frame_oe  ? frame_o  : 1'bz;
    assign pci_irdy_n   = irdy_oe   ? irdy_o   : 1'bz;
    assign pci_trdy_n   = trdy_oe   ? trdy_o   : 1'bz;
    assign pci_devsel_n = devsel_oe ? devsel_o : 1'bz;
    assign pci_stop_n   = stop_oe   ? stop_o   : 1'bz;
    assign pci_par      = par_oe    ? par_o    : 1'bz;
    assign pci_gnt_n    = gnt_oe    ? gnt_o    : 1'bz;
endmodule
