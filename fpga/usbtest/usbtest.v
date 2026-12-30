// usbtest (design id 6): the USB stress test image (MarvinUSBtest) of the Pinnacle 500/700/510/710-USB
// (EP1C3T144C8). Generated records and audio through acap's FIFOs and packetizer: the stream is acap's
// (format version 2, stream type 3, audio packets on both routes, register 05 b4), every byte of it
// predictable (usbtest_gen.v; the verifier: src/engine/marvin_usbtest.c). No analog part is touched.
//
// SAFETY: the only outputs are FD (144, 1-7; driven only while streams are enabled), SLRD 127
// ("an audio packet waits", acap_pkt.v), SLWR 128, PKTEND 130 (0), FIFOADR 131/132, SLOE 133 (0) and
// SDA 143 (open drain). SCL 142 is an input only. No AC-link, VPO, LLC or PCI ports: those pads stay
// tri-stated inputs (.qsf). Lint before loading (build.sh does).
//
// Image registers (common registers: docs/reference/stream-format.md#common-registers; 04 b1 = the
// generator on). Power-up values in brackets.
//   20 RW b1:0 pattern (0 PRBS, 1 00 FF, 2 counting, 3 zero), b2 audio, b3 flat out, b4 burst [00]
//   21-22 RW data bytes per record, used within 16..3072 [1440]
//   23-24 RW rate A: record bytes per clock x 65536 [4000]     25-26 RW rate B (burst) [4000]
//   27, 28 RW records in phase A / B minus 1 [00]
//   29-2a RW audio sample period in clocks minus 1, used from 15 on [999: 48 kHz]
//   30-31 R video FIFO high-water (committed + open record), bytes; reading 30 latches and clears it
//   32-33 R longest time with a full packet's data (500 bytes) and none of it taken, units of 16
//         clocks, saturating (at 21.8 ms); reading 32 latches and clears it
//   34-37 R records written as CUT   38-3b R record counter   3c-3f R samples generated
//         (u32, latched by the low byte's read; 0 at the generator's start, kept after the stop)
// Records dropped whole: common registers 10-13 (and the packet headers' counts).
module usbtest (
    input  wire       ifclk,
    inout  wire [7:0] fd,
    output wire       slrd,
    output wire       slwr,
    output wire       sloe,
    output wire [1:0] fifoadr,
    output wire       pktend,
    input  wire       flaga,
    input  wire       flagb,
    input  wire       flagc,
    input  wire       flagd,
    input  wire       fx2_pa3,
    input  wire       i2c_scl,
    inout  wire       i2c_sda
);
    localparam [3:0] DESIGN_ID = 4'd6;
    localparam [7:0] HDL_REV   = 8'h01;

    // ------------------------------------------------------------------ power-on reset
    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    wire soft_rst;                           // regs_common register 09 = A5: the POR again (bitstream kept)
    always @(posedge ifclk) if (soft_rst) por <= 5'd0; else if (rst) por <= por + 5'd1;

    // ------------------------------------------------------------------ common registers
    wire       sda_low;
    wire [7:0] ctrl, fx2cfg, tlen, trate, img_addr, img_wdata, ptr;
    wire [31:0] uptime;
    wire       img_wr, rd_stb, ptr_wr, pkt_sent, stream_en, pkt_ep;
    wire       p_drop;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    assign pktend = 1'b0;

    regs_common #(.DESIGN_ID({4'd0, DESIGN_ID}), .HDL_REV(HDL_REV), .FMT_VER(8'h02)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(fx2_pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({flagd, flagc, flagb, flaga}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n({2'd0, p_drop}), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr), .soft_rst(soft_rst));

    // ------------------------------------------------------------------ image registers
    reg [4:0]  r_mode;
    reg [15:0] r_len, r_rate_a, r_rate_b, r_aper;
    reg [7:0]  r_na, r_nb;
    always @(posedge ifclk) begin
        if (rst) begin
            r_mode <= 5'd0; r_len <= 16'd1440; r_rate_a <= 16'h4000; r_rate_b <= 16'h4000;
            r_na <= 8'd0; r_nb <= 8'd0; r_aper <= 16'd999;
        end else if (img_wr) begin
            case (img_addr)
            8'h20: r_mode <= img_wdata[4:0];
            8'h21: r_len[7:0] <= img_wdata;
            8'h22: r_len[15:8] <= img_wdata;
            8'h23: r_rate_a[7:0] <= img_wdata;
            8'h24: r_rate_a[15:8] <= img_wdata;
            8'h25: r_rate_b[7:0] <= img_wdata;
            8'h26: r_rate_b[15:8] <= img_wdata;
            8'h27: r_na <= img_wdata;
            8'h28: r_nb <= img_wdata;
            8'h29: r_aper[7:0] <= img_wdata;
            8'h2a: r_aper[15:8] <= img_wdata;
            default: ;
            endcase
        end
    end

    reg on;
    always @(posedge ifclk) on <= stream_en;

    // ------------------------------------------------------------------ generator
    wire [15:0] sidx;
    wire        aclr, smp_tog;
    wire [15:0] smp_l, smp_r;
    wire        v_we, v_rew, v_commit, v_pop;
    wire [7:0]  v_wd, v_q;
    wire [11:0] v_clen, v_open;
    wire [12:0] v_cnt, v_avail;
    wire [31:0] n_cut, n_rec, n_smp;
    wire        a_rdy;
    usbtest_gen #(.DEPTH(5632)) u_gen (
        .clk(ifclk), .on(on), .run(ctrl[1]),
        .r_pat(r_mode[1:0]), .r_aud(r_mode[2]), .r_flat(r_mode[3]), .r_burst(r_mode[4]), .r_len(r_len),
        .r_rate_a(r_rate_a), .r_rate_b(r_rate_b), .r_na(r_na), .r_nb(r_nb), .r_aper(r_aper),
        .dtime(uptime[31:8]), .sidx(sidx), .a_rdy(a_rdy), .aclr(aclr), .smp_tog(smp_tog),
        .smp_l(smp_l), .smp_r(smp_r),
        .we(v_we), .wd(v_wd), .rew(v_rew), .commit(v_commit), .clen(v_clen), .cnt(v_cnt), .open_len(v_open),
        .drop(p_drop), .n_cut(n_cut), .n_rec(n_rec), .n_smp(n_smp));

    // ------------------------------------------------------------------ audio and video FIFOs
    wire       a_pop;
    wire [7:0] a_q;
    acap_aud u_aud (
        .clk(ifclk), .clr(aclr), .smp_tog(smp_tog), .smp_l(smp_l), .smp_r(smp_r), .smp_ok(1'b1),
        .smp_rdy(1'b1), .sidx(sidx), .a_rdy(a_rdy), .a_pop(a_pop), .a_q(a_q));
    acap_fifo #(.BIG(1)) u_ff (
        .clk(ifclk), .clr(!on), .we(v_we), .wd(v_wd), .rew(v_rew), .commit(v_commit), .clen(v_clen),
        .cnt(v_cnt), .pop(v_pop), .q(v_q), .avail(v_avail));

    // ------------------------------------------------------------------ packetizer: video and audio
    wire [7:0] fd_out;
    wire       fd_oe, a_bus;
    assign sloe = 1'b0;
    acap_pkt #(.DESIGN_ID(DESIGN_ID), .QUARTER(11), .SETTLE(8)) u_pkt (
        .clk(ifclk), .clr(!on), .en(stream_en), .flag_sel(fx2cfg[1:0]), .direct(fx2cfg[4]),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .pa7(flagd), .tick(uptime[7:0] == 8'd0),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .fifoadr(fifoadr),
        .avail(v_avail), .q(v_q), .pop(v_pop), .drop(p_drop), .a_rdy(a_rdy), .a_q(a_q), .a_pop(a_pop),
        .a_bus(a_bus), .pkt_sent(pkt_sent), .pkt_ep(pkt_ep));
    assign fd = fd_oe ? fd_out : 8'bzzzzzzzz;

    // ------------------------------------------------------------------ high-water and longest wait
    wire [12:0] occ = v_cnt + {1'b0, v_open};
    reg  [12:0] hw;
    reg  [19:0] wt;                          // clocks waiting, saturating
    reg  [15:0] wmax;                        // in units of 16
    reg  [23:0] lat;                         // the upper bytes of the value whose low byte was read
    wire        rd_hw = rd_stb && ptr == 8'h30, rd_wm = rd_stb && ptr == 8'h32;
    wire        clr_max = on && aclr;        // a new run (the generator's start) starts both from 0
    always @(posedge ifclk) begin
        if (v_avail < 13'd500 || v_pop) wt <= 20'd0;
        else if (wt != 20'hfffff) wt <= wt + 20'd1;
        if (rst || clr_max || rd_hw) hw <= 13'd0; else if (occ > hw) hw <= occ;
        if (rst || clr_max || rd_wm) wmax <= 16'd0; else if (wt[19:4] > wmax) wmax <= wt[19:4];
        if (rd_hw) lat <= {19'd0, hw[12:8]};
        if (rd_wm) lat <= {16'd0, wmax[15:8]};
        if (rd_stb && ptr == 8'h34) lat <= n_cut[31:8];
        if (rd_stb && ptr == 8'h38) lat <= n_rec[31:8];
        if (rd_stb && ptr == 8'h3c) lat <= n_smp[31:8];
    end
    // synthesis translate_off
    initial begin on = 0; hw = 0; wt = 0; wmax = 0; lat = 0; end
    // synthesis translate_on

    always @(*)
        case (ptr)
        8'h20: img_rd = {3'd0, r_mode};
        8'h21: img_rd = r_len[7:0];
        8'h22: img_rd = r_len[15:8];
        8'h23: img_rd = r_rate_a[7:0];
        8'h24: img_rd = r_rate_a[15:8];
        8'h25: img_rd = r_rate_b[7:0];
        8'h26: img_rd = r_rate_b[15:8];
        8'h27: img_rd = r_na;
        8'h28: img_rd = r_nb;
        8'h29: img_rd = r_aper[7:0];
        8'h2a: img_rd = r_aper[15:8];
        8'h30: img_rd = hw[7:0];
        8'h32: img_rd = wmax[7:0];
        8'h34: img_rd = n_cut[7:0];
        8'h38: img_rd = n_rec[7:0];
        8'h3c: img_rd = n_smp[7:0];
        8'h31, 8'h33, 8'h35, 8'h39, 8'h3d: img_rd = lat[7:0];
        8'h36, 8'h3a, 8'h3e: img_rd = lat[15:8];
        8'h37, 8'h3b, 8'h3f: img_rd = lat[23:16];
        default: img_rd = 8'h00;
        endcase
endmodule
