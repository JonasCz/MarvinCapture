// dvout: the 1394 playout image (design id 5, tag 'DO', phase 3) for the Pinnacle 500/700/510/710-USB
// and the MovieBox Deluxe (EP1C3T144C8, same FPGA wiring on every model). The dv image's PCI layer
// (dv_core: tunnel master, parked arbiter, target, events) without the IR path and without the IN
// stream, plus the isochronous transmit engine (dvout_it.v). Spec: docs/reference/fpga-dv.md#the-dvout-image.
//
// FX2: alt 2 of our firmware (EP2 + EP6 quad AUTOOUT, no IN endpoint), IFCLK 30 MHz (= the FW3226's
// PCLK), PRST# released by the host. Events / tunnel replies / notices: read over I2C (dv_core: 9d-9f, a0-ff). IT registers 60-81 (dvout_it.v). Everything else as the dv image (docs/reference/fpga-dv.md).
//
// SAFETY: driven pads, and nothing else (lint allow-list, pads.sh):
//   - FD 144, 1-7: NEVER (input only: the OUT reader). 128 SLWR and 130 PKTEND: constant 0.
//   - 127 SLRD, 133 SLOE, 131/132 FIFOADR: the OUT reader (fx2_out_rd, as aplay), only while the IT
//     engine is on (reg 60 b0) and FX2 PA3 is low; FIFOADR 00 / 10 (EP2 / EP6) otherwise held 00.
//   - 143 SDA: open drain (I2C slave 0xf0). 142 SCL: input only, forever.
//   - PCI exactly as the dv image (dv.v): master, GNT#, target; the target additionally answers reads
//     of region 3 (the IT ring) and takes region-0 writes at >= 0x1000 (IT status) without Retry
//     (pci_target IT_SRC). Weak pull-ups on FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT#, PAR.
//   - Never driven: 124 (FX2 PA7/FLAGD), 126 (FW3226 INTA#), 134 (PA3), 92, PRST# (not an FPGA pad).
module dvout #(
    parameter integer ILOCK      = 1,          // 1: PA3 low = streams/PCI allowed
    parameter integer LEASE_BITS = 26,
    parameter integer WD_CLKS    = 255,
    parameter integer IDLE_MIN   = 4,
    parameter integer GNT_CLKS   = 65535,
    parameter integer I2C_TIMEOUT = 1500000,
    parameter integer Q_AW       = 9,
    parameter integer EV_AW      = 9,          // event FIFO 512 bytes (1 M4K)
    parameter [7:0]   DESIGN_ID  = 8'h05
) (
    input  wire        ifclk,                 // 16
    input  wire [7:0]  fd,                    // input only in this image
    output wire        slrd,                  // 127
    output wire        slwr,                  // 128 (0)
    output wire        pktend,                // 130 (0)
    output wire [1:0]  fifoadr,               // 131, 132
    output wire        sloe,                  // 133
    input  wire        flaga,                 // 141
    input  wire        flagb,                 // 140
    input  wire        flagc,                 // 139: EF of the FIFOADR-selected OUT FIFO, active high (alt 2)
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
    localparam [7:0]  HDL_REV  = 8'h05;          // 5: IT ring 5 KB, block table in the target RAM, event FIFO 512 bytes; 4: no reply copy 33-3a, event FIFO always on; 3: INTA# on pad 126 (docs/reference/fpga-dv.md#inta-interrupts); 2: soft reset (register 09)
    localparam [31:0] TGT_BASE = 32'h0100_0000;

    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    wire soft_rst;                           // regs_common register 09 = A5: the POR again (bitstream kept)
    always @(posedge ifclk) if (soft_rst) por <= 5'd0; else if (rst) por <= por + 5'd1;

    wire sda_low;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    assign pktend = 1'b0;
    assign slwr   = 1'b0;

    // PA3 interlock for the OUT reader (as dv_core's: 1 = PA3 low allows)
    reg pa3_1, pa3_2;
    // synthesis translate_off
    initial begin pa3_1 = 1'b1; pa3_2 = 1'b1; end
    // synthesis translate_on
    always @(posedge ifclk) begin pa3_1 <= fx2_pa3; pa3_2 <= pa3_1; end
    wire pa3_blk = (ILOCK == 1) ? pa3_2 : (ILOCK == 2) ? !pa3_2 : 1'b0;

    wire [31:0] ad_o;  wire ad_oe;
    wire [3:0]  cbe_o; wire cbe_oe;
    wire frame_o, frame_oe, irdy_o, irdy_oe, trdy_o, trdy_oe, devsel_o, devsel_oe, stop_o, stop_oe;
    wire par_o, par_oe, gnt_o, gnt_oe;
    wire [15:2] syn_addr;
    wire [1:0]  syn_rgn;
    wire [31:0] syn_data;
    wire        tgt_active, tgt_ad_oe, wb_we, wb_fwd, it_on;
    wire        x_wr;
    wire [7:0]  x_addr, x_wdata, x_ptr, x_rd;

    wire [6:0]  xm_ra, xm_wa; wire xm_we, xm_free; wire [31:0] xm_wd, xm_q; wire [3:0] xm_be;

    reg tgt_ad_oe_d;
    always @(posedge ifclk) tgt_ad_oe_d <= tgt_ad_oe;
    wire rd_start = tgt_ad_oe && !tgt_ad_oe_d;

    dvout_it #(.TGT_BASE(TGT_BASE)) u_it (
        .clk(ifclk), .rst(rst), .pa3_blk(pa3_blk),
        .fd_in(fd), .ef(flagc), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .syn_addr(syn_addr), .syn_rgn(syn_rgn), .tgt_active(tgt_active), .rd_start(rd_start),
        .syn_data(syn_data), .wb_we(wb_we), .ad_i(pci_ad), .wb_fwd(wb_fwd), .it_on(it_on),
        .xm_ra(xm_ra), .xm_we(xm_we), .xm_wa(xm_wa), .xm_wd(xm_wd), .xm_be(xm_be), .xm_q(xm_q), .xm_free(xm_free),
        .x_wr(x_wr), .x_addr(x_addr), .x_wdata(x_wdata), .x_ptr(x_ptr), .x_rd(x_rd));

    dv_core #(.HDL_REV(HDL_REV), .ILOCK(ILOCK), .LEASE_BITS(LEASE_BITS), .WD_CLKS(WD_CLKS), .IDLE_MIN(IDLE_MIN),
              .GNT_CLKS(GNT_CLKS), .FLUSH(30000), .I2C_TIMEOUT(I2C_TIMEOUT), .HAS_TRACE(0), .HAS_TEST(0),
              .Q_AW(Q_AW), .EV_AW(EV_AW), .TGT_BASE(TGT_BASE), .NX(0), .IR_SINK(0),
              .DESIGN_ID(DESIGN_ID), .IDENT(16'h444f), .X_LO(8'h60), .X_HI(8'h81), .IT_SRC(1)) u_core (
        .soft_rst(soft_rst),
        .clk(ifclk), .rst(rst),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd), .inta_n(pci_inta_n),
        .fd_out(), .fd_oe(), .slwr(), .slrd(), .sloe(), .fifoadr(),
        .fx2_pa3(fx2_pa3), .i2c_scl(i2c_scl), .i2c_sda(i2c_sda), .sda_low(sda_low),
        .ad_i(pci_ad), .ad_o(ad_o), .ad_oe(ad_oe), .cbe_i(pci_cbe_n), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_i(pci_frame_n), .frame_o(frame_o), .frame_oe(frame_oe),
        .irdy_i(pci_irdy_n), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .trdy_i(pci_trdy_n), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_i(pci_devsel_n), .devsel_o(devsel_o), .devsel_oe(devsel_oe),
        .stop_i(pci_stop_n), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_i(pci_par), .par_o(par_o), .par_oe(par_oe),
        .gnt_i(pci_gnt_n), .gnt_o(gnt_o), .gnt_oe(gnt_oe),
        .syn_addr(syn_addr), .syn_data(syn_data), .ir_ready(1'b0), .ir_we(), .wb_drop(1'b0),
        .syn_rgn(syn_rgn), .wb_fwd(wb_fwd), .wb_we(wb_we), .tgt_active(tgt_active), .tgt_ad_oe(tgt_ad_oe), .ev_lossy(it_on),
        .xm_ra(xm_ra), .xm_we(xm_we), .xm_wa(xm_wa), .xm_wd(xm_wd), .xm_be(xm_be), .xm_q(xm_q), .xm_free(xm_free),
        .x_start(1'b0), .x_len(13'd0), .x_ok(), .x_en(1'b0), .x_data(8'd0), .x_commit(1'b0), .x_abort(1'b0),
        .x_drop(), .x_clr(), .x_wr(x_wr), .x_addr(x_addr), .x_wdata(x_wdata), .x_ptr(x_ptr), .x_rd_data(x_rd),
        .uptime(), .layer_on(), .fault());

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
