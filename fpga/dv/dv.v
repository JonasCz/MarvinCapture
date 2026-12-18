// dv: the 1394 image (design id 1, tag 'DV') for the Pinnacle 500/700/510/710-USB and the MovieBox
// Deluxe (EP1C3T144C8, same FPGA wiring on every model). Phase 1: the shared PCI layer (tunnel
// master, arbiter with GNT# parking, target "host memory", event records out over the alt-3 IN
// stream). Phases 2/3 (IR capture, IT playout) plug into dv_core's extension ports (NX streams, the
// synthesized region). Spec and registers: docs/handoff/dv-image.md; the logic: dv_core.v.
//
// SAFETY: driven pads, and nothing else (lint allow-list, pads.sh):
//   - FD 144, 1-7: only while streams are enabled (register 04 b0) and the interlock allows.
//   - 127 SLRD, 133 SLOE, 130 PKTEND: constant 0. 128 SLWR: pulses only while streams run.
//     131/132 FIFOADR: 00 or 10 (EP2/EP6), as every streaming image.
//   - 143 SDA: open drain (I2C slave 0xf0). 142 SCL: input only, forever.
//   - PCI, only while the layer is enabled (control b0 via tunnel op 3) and not switched off:
//     master: AD, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99, PAR 129 (one clock behind) during a
//     tunnel cycle, after 16 idle edges; target (control b2, only while GNT# is parked): TRDY# 98,
//     DEVSEL# 97, STOP# 96, AD and PAR on reads; GNT# 125 driven while enabled (low = parked on the
//     FW3226 only with control b1), driven high one clock before release. Weak pull-ups on FRAME#,
//     IRDY#, TRDY#, DEVSEL#, STOP#, GNT#, PAR.
//   - Never driven: 124 (INTA# = FX2 PA7/FLAGD), 126, 134 (PA3), 92 (PCI clock branch), PRST# (FX2 PD2,
//     not an FPGA pad at all).
module dv #(
    parameter integer ILOCK      = 1,          // 1: PA3 low = streams/PCI allowed (vendor firmware rule)
    parameter integer LEASE_BITS = 26,         // 2^26 IFCLK: 2.2 s at 30 MHz
    parameter integer WD_CLKS    = 255,
    parameter integer IDLE_MIN   = 4,          // pci_arb (pciprobe: 2)
    parameter integer GNT_CLKS   = 65535,      // grant timeout (reply status 7)
    parameter integer FLUSH      = 30000,      // 1 ms of IFCLK (30 MHz: IFCLK is the PCI clock)
    parameter integer I2C_TIMEOUT = 1500000,
    parameter integer HAS_TRACE  = 0,          // 1: the PCI trace (8 M4K, ~360 LEs; build.sh dbg)
    parameter integer HAS_TEST   = 0,          // 1: the common test source on stream 1 (~400 LEs)
    parameter integer Q_AW       = 9,
    parameter integer EV_AW      = 9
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
    input  wire        pci_inta_n,            // 124 (= FX2 PA7/FLAGD): input only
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
    inout  wire        pci_par
);
    localparam [7:0] HDL_REV = 8'h02;          // 2: PCI-safety review fixes (dv-image.md 7)

    // power-on reset: registers power up 0 (ALLOW_POWER_UP_DONT_CARE OFF), rst high for 16 IFCLK
    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    always @(posedge ifclk) if (rst) por <= por + 5'd1;

    wire        sda_low;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    assign pktend = 1'b0;
    wire [7:0]  fd_out; wire fd_oe;
    assign fd = fd_oe ? fd_out : 8'bz;

    wire [31:0] ad_o;  wire ad_oe;
    wire [3:0]  cbe_o; wire cbe_oe;
    wire frame_o, frame_oe, irdy_o, irdy_oe, trdy_o, trdy_oe, devsel_o, devsel_oe, stop_o, stop_oe;
    wire par_o, par_oe, gnt_o, gnt_oe;
    wire [15:2] syn_addr;
    wire [31:0] uptime;

    // synthesized region (phase 1): a fixed pattern the host and the bench can check,
    // 0x5A00_0000 | byte offset in the region (phase 2 replaces it with the IR descriptors)
    wire [31:0] syn_data = {16'h5a00, syn_addr, 2'b00};

    dv_core #(.HDL_REV(HDL_REV), .ILOCK(ILOCK), .LEASE_BITS(LEASE_BITS), .WD_CLKS(WD_CLKS), .IDLE_MIN(IDLE_MIN),
              .GNT_CLKS(GNT_CLKS), .FLUSH(FLUSH),
              .I2C_TIMEOUT(I2C_TIMEOUT), .HAS_TRACE(HAS_TRACE), .HAS_TEST(HAS_TEST), .Q_AW(Q_AW), .EV_AW(EV_AW), .NX(0)) u_core (
        .clk(ifclk), .rst(rst),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .pad124(pci_inta_n),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .fx2_pa3(fx2_pa3), .i2c_scl(i2c_scl), .i2c_sda(i2c_sda), .sda_low(sda_low),
        .ad_i(pci_ad), .ad_o(ad_o), .ad_oe(ad_oe), .cbe_i(pci_cbe_n), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_i(pci_frame_n), .frame_o(frame_o), .frame_oe(frame_oe),
        .irdy_i(pci_irdy_n), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .trdy_i(pci_trdy_n), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_i(pci_devsel_n), .devsel_o(devsel_o), .devsel_oe(devsel_oe),
        .stop_i(pci_stop_n), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_i(pci_par), .par_o(par_o), .par_oe(par_oe),
        .gnt_i(pci_gnt_n), .gnt_o(gnt_o), .gnt_oe(gnt_oe),
        .syn_addr(syn_addr), .syn_data(syn_data),
        .x_start(1'b0), .x_len(13'd0), .x_ok(), .x_en(1'b0), .x_data(8'd0), .x_commit(1'b0), .x_abort(1'b0),
        .x_drop(), .x_clr(), .x_wr(), .x_addr(), .x_wdata(), .x_ptr(), .x_rd_data(8'h00),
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
