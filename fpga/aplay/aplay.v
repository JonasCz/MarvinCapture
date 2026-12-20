// aplay: analog playout image (design id 3) for the Pinnacle 700/710-USB (EP1C3T144C8).
// Spec: docs/reference/fpga-aplay.md. Stream format / common registers: docs/reference/stream-format.md.
//
// SAFETY (docs/reference/fpga-aplay.md#safety-and-driven-pads): outputs are SLRD 127, SLWR 128, PKTEND 130 (held 0), FIFOADR
// 131/132, SLOE 133, FD 144/1-7 (only inside a status-IN window: reg 20 b3, default off), AC-link
// SDATA_OUT 57 and SYNC 61 (held 0 while the link is off), SDA 143 (open drain) and the pixel bus
// 47-53/55 (= SAA7113 VPO = ADV7179 P0-P7, NEW: driven only while reg 20 b1 PIXOE = 1; powers up 0;
// the host tri-states the SAA7113's VPO first). SCL 142 is an input only.
//
// Clock domains: IFCLK (FX2 OUT reader, record parser, slot/audio writers, registers, status),
// LLC (aplay_video: raster, player, pixel bus), BIT_CLK (aplay_audio: AC-link, sample player). They
// meet through 2-FF synchronised levels/toggles, the dual-clock slot RAM (with per-slot toggles) and
// the gray-pointer audio FIFO; multi-bit settings are quasi-static (changed only while stopped).
// The status-IN variant (FD driven inside IN windows) is built with the macro APLAY_STATUS_IN
// (build.sh si; run_aplay.sh SI=1); without it FD is an input-only port.
`ifdef APLAY_STATUS_IN
`define APLAY_FD_DIR inout
`define APLAY_SI 1
`else
`define APLAY_FD_DIR input
`define APLAY_SI 0
`endif
module aplay #(
    parameter integer STATUS_IN = `APLAY_SI,  // status-IN path (pkt_in + fx2_bus_arb); set by the macro
    parameter integer NEGEDGE   = 1,          // pixel bus launched on the falling LLC edge
    parameter integer FLUSH_PKT = 48000,      // pkt_in flush timer (1 ms at 48 MHz)
    parameter integer INCLK_PS  = 20833,      // IFCLK period for the PLL (48 MHz; a 30 MHz build: 33333 and its own SLRD_PS)
    parameter         SLRD_PS   = "19723"     // phase of the SLRD launch clock (PLL on IFCLK, ps; 19723 = 1.1 ns
                                              // ahead of IFCLK at 48 MHz). Chosen by timing analysis, see docs/reference/fpga-aplay.md
) (
    input  wire       ifclk,
    input  wire       llc,
    input  wire       ac_bitclk,
    `APLAY_FD_DIR wire [7:0] fd,
    output wire       slrd,
    output wire       slwr,
    output wire       sloe,
    output wire [1:0] fifoadr,
    output wire       pktend,
    input  wire       flaga,
    input  wire       flagb,
    input  wire       flagc,
    input  wire       fx2_pa3,
    input  wire       i2c_scl,
    inout  wire       i2c_sda,
    output wire       ac_sdata_out,
    input  wire       ac_sdata_in,
    output wire       ac_sync,
    inout  wire [7:0] vpo
);
    localparam [7:0] DESIGN_ID = 8'h03;
    localparam [7:0] HDL_REV   = 8'h03;   // 2: the video line decoder (docs/reference/fpga-aplay.md#video-line-coding); 3: soft reset (register 09)
    localparam integer NSLOT = 3;
    localparam integer LB    = 1440;
    localparam integer SS    = 1472;   // slot stride: 1440 video bytes, then 8 samples (32 bytes)
    localparam integer TW    = 24;     // TL / sample index width (compared modulo 2^24)
    localparam integer CW    = 16;     // event counter width (status block: upper bytes 0)
`ifdef APLAY_NO_PLL
    localparam integer SLRD_LAT = 1;
`else
    localparam integer SLRD_LAT = 2;
`endif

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
    wire       img_wr, rd_stb, ptr_wr, stream_en;
    wire       pkt_sent, pkt_ep, p_drop;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;

    regs_common #(.DESIGN_ID(DESIGN_ID), .HDL_REV(HDL_REV)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(fx2_pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({1'b1, flagc, flagb, flaga}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n({2'd0, p_drop}), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr), .soft_rst(soft_rst));

    // ------------------------------------------------------------------ image registers
    reg  [7:0] r_ctl, r_src, r_out, r_chunk, r_stat, r_acidx, r_flash;
    reg  [15:0] r_acdat;
    reg  [9:0] r_w1a, r_w1b, r_w2a, r_w2b;
    reg        cmd_pclr, cmd_snap, ac_req_tog;
    reg  [1:0] s_pa3;                     // FX2 PA3 (SET_CONFIGURATION, alt 0): clears RUN, PIXOE, AC-link
    always @(posedge ifclk) s_pa3 <= {s_pa3[0], fx2_pa3};
    always @(posedge ifclk) begin
        cmd_pclr <= 1'b0; cmd_snap <= 1'b0;
        if (s_pa3[1]) r_ctl <= r_ctl & 8'hec;
        if (rst) begin
            r_ctl <= 8'h00; r_src <= 8'h00; r_out <= 8'h00; r_chunk <= 8'd31; r_stat <= 8'h03;
            r_acidx <= 8'h00; r_acdat <= 16'h0000; r_flash <= 8'd50;
            r_w1a <= 10'd0; r_w1b <= 10'd0; r_w2a <= 10'd0; r_w2b <= 10'd0; ac_req_tog <= 1'b0;
        end else if (img_wr) begin
            case (img_addr)
            8'h20: r_ctl   <= img_wdata & 8'h3f;
            8'h21: r_src   <= img_wdata & 8'h37;
            8'h22: r_out   <= img_wdata & 8'h0f;
            8'h23: r_chunk <= img_wdata;
            8'h24: r_stat  <= img_wdata & 8'h03;
            8'h25: begin
                cmd_pclr <= img_wdata[0]; cmd_snap <= img_wdata[1];
                if (img_wdata[2]) ac_req_tog <= ~ac_req_tog;
            end
            8'h26: r_acidx <= img_wdata;
            8'h27: r_acdat[7:0]  <= img_wdata;
            8'h28: r_acdat[15:8] <= img_wdata;
            8'h2c: r_w1a[7:0] <= img_wdata;  8'h2d: r_w1a[9:8] <= img_wdata[1:0];
            8'h2e: r_w1b[7:0] <= img_wdata;  8'h2f: r_w1b[9:8] <= img_wdata[1:0];
            8'h30: r_w2a[7:0] <= img_wdata;  8'h31: r_w2a[9:8] <= img_wdata[1:0];
            8'h32: r_w2b[7:0] <= img_wdata;  8'h33: r_w2b[9:8] <= img_wdata[1:0];
            8'h34: r_flash <= (img_wdata == 8'd0) ? 8'd1 : img_wdata;
            default: ;
            endcase
        end
    end
    wire run    = r_ctl[0];
    wire pixoe  = r_ctl[1] && !rst;
    wire ntsc   = r_ctl[2];
    wire statin = r_ctl[3] && (STATUS_IN != 0);
    wire link   = r_ctl[4];

    // ------------------------------------------------------------------ resets / flushes (IFCLK)
    wire pll_locked;
    reg  [1:0] s_lock;
    always @(posedge ifclk) s_lock <= {s_lock[0], pll_locked};
    wire locked = s_lock[1];
    wire rd_clr = rst || !stream_en || !locked;       // FX2 reader (held off while the SLRD PLL is unlocked)
    reg  [5:0] pcs, vfs;                              // stretchers (>= 32 IFCLK, see aplay_afifo)
    wire pclr_now = rd_clr || cmd_pclr;
    always @(posedge ifclk) begin
        pcs <= pclr_now ? 6'd0 : (pcs[5] ? pcs : pcs + 6'd1);
        vfs <= (pclr_now || !run) ? 6'd0 : (vfs[5] ? vfs : vfs + 6'd1);
    end
    wire pclr  = !pcs[5];                             // record parser
    wire vflush = !vfs[5];                            // slots, audio FIFO, players

    // ------------------------------------------------------------------ FX2 bus
    wire [7:0] fd_in = fd;
    wire       ef_sel = (r_out[2:1] == 2'd1) ? flaga : (r_out[2:1] == 2'd2) ? flagb : flagc;
    wire       ef = ef_sel ^ r_out[3];
    wire       rd_grant, rd_rel_req, rd_released, rd_sloe, rd_slrd;
    wire [1:0] rd_fifoadr;
    wire       o_valid, o_ready;
    wire [7:0] o_data;
    wire [31:0] out_bytes, out_pkts;
    wire       slrd_i;                    // SLRD before the re-timing register
    // skid buffer: 8 (full rate); 4 in the status-IN variant (LE budget; ~80 % of the read rate = 38 MB/s at 48 MHz)
    fx2_out_rd #(.SLRD_LAT(SLRD_LAT), .SKID((STATUS_IN != 0) ? 4 : 8)) u_rd (
        .clk(ifclk), .clr(rd_clr), .single_ep(r_out[0]), .chunk(r_chunk),
        .grant(rd_grant), .rel_req(rd_rel_req), .released(rd_released),
        .fd_in(fd_in), .ef(ef), .sloe(rd_sloe), .slrd(rd_slrd), .fifoadr(rd_fifoadr),
        .o_valid(o_valid), .o_data(o_data), .o_ready(o_ready),
        .bytes(out_bytes), .packets(out_pkts), .ep_now());

    // status IN producer port (filled below)
    reg         sp_start, sp_en, sp_commit;
    wire [7:0]  sbyte;                    // status block byte (mux below)
    reg  [7:0]  sp_data;
    wire        sp_ok;
    wire [7:0]  fd_o;
    wire        fd_oe, in_window;

    generate if (STATUS_IN != 0) begin : g_in
        wire [7:0] in_fd;
        wire       in_fd_oe, in_slwr, in_slrd, in_sloe, fa, fb, fc;
        wire [1:0] in_fifoadr;
        pkt_in #(.N(1), .STYPES(4'h0), .AWS(4'h9), .DESIGN_ID(DESIGN_ID[3:0]), .FLUSH(FLUSH_PKT)) u_pkt (
            .clk(ifclk), .rst(rst), .en(stream_en && statin),
            .flag_sel(fx2cfg[1:0]), .single_ep(1'b1), .adr_force(1'b1), .adr_val(r_stat[1:0]),
            .flaga(fa), .flagb(fb), .flagc(fc),
            .fd_out(in_fd), .fd_oe(in_fd_oe), .slwr(in_slwr), .slrd(in_slrd), .sloe(in_sloe), .fifoadr(in_fifoadr),
            .p_start(sp_start), .p_len(13'd50), .p_ok(sp_ok), .p_en(sp_en), .p_data(sp_data),
            .p_commit(sp_commit), .p_abort(1'b0),
            .pkt_sent(pkt_sent), .pkt_ep(pkt_ep), .p_drop(p_drop), .ep_now());
        fx2_bus_arb u_arb (
            .clk(ifclk), .rst(rd_clr), .in_en(statin),
            .rd_grant(rd_grant), .rd_rel_req(rd_rel_req), .rd_released(rd_released),
            .rd_sloe(rd_sloe), .rd_slrd(rd_slrd), .rd_fifoadr(rd_fifoadr),
            .in_fd(in_fd), .in_fd_oe(in_fd_oe), .in_slwr(in_slwr), .in_fifoadr(in_fifoadr),
            .flaga(flaga), .flagb(flagb), .flagc(flagc), .in_flaga(fa), .in_flagb(fb), .in_flagc(fc),
            .fd_out(fd_o), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd_i), .sloe(sloe), .fifoadr(fifoadr),
            .in_window(in_window));
    end else begin : g_noin
        assign rd_grant = 1'b1; assign rd_rel_req = 1'b0;
        assign slrd_i = rd_slrd; assign sloe = rd_sloe; assign fifoadr = rd_fifoadr;
        assign slwr = 1'b0; assign fd_o = 8'h00; assign fd_oe = 1'b0; assign in_window = 1'b0;
        assign sp_ok = 1'b0; assign pkt_sent = 1'b0; assign pkt_ep = 1'b0; assign p_drop = 1'b0;
    end endgenerate
    // SLRD re-timing (48 MHz: the FX2 wants SLRD in a 2.1 ns window after its IFCLK edge, tSRD 18.7 ns /
    // tRDH 0): one more register, clocked by a PLL copy of IFCLK that leads it by 20833 - SLRD_PS ps.
    // fx2_out_rd runs with SLRD_LAT = 2 to match. In simulation the PLL is IFCLK itself.
    wire ifclk_o;
`ifdef APLAY_SIM
    assign ifclk_o = ifclk;
    assign pll_locked = 1'b1;
`elsif APLAY_NO_PLL
    assign ifclk_o = ifclk;               // 30 MHz build: SLRD straight from fx2_out_rd's register
    assign pll_locked = 1'b1;
`else
    wire [5:0] pll_clk;
    altpll #(
        .intended_device_family("Cyclone"), .lpm_type("altpll"), .operation_mode("NORMAL"),
        .inclk0_input_frequency(INCLK_PS), .compensate_clock("CLK0"),
        .clk0_multiply_by(1), .clk0_divide_by(1), .clk0_duty_cycle(50), .clk0_phase_shift(SLRD_PS)
    ) u_pll (.inclk({1'b0, ifclk}), .clk(pll_clk), .locked(pll_locked));
    assign ifclk_o = pll_clk[0];
`endif
`ifdef APLAY_NO_PLL
    assign slrd = slrd_i;
`else
    reg slrd_o;
    // synthesis translate_off
    initial slrd_o = 1'b0;
    // synthesis translate_on
    always @(posedge ifclk_o) slrd_o <= slrd_i && pll_locked;
    assign slrd = slrd_o;
`endif

`ifdef APLAY_STATUS_IN
    assign fd = fd_oe ? fd_o : 8'hzz;
`endif
    assign pktend = 1'b0;

    // ------------------------------------------------------------------ record parser
    wire        hdr_stb, perr;
    wire [7:0]  hdr_flags, seq_exp;
    wire [3:0]  hdr_tag;
    wire [11:0] hdr_len;
    wire [1:0]  perr_code;
    wire [31:0] rec_count;
    wire        r_valid, r_last;
    wire [7:0]  r_data;
    reg         r_ready;
    wire        rec_in_ready;
    wire        dhold;                    // a coded line's tail is still decoding: the next record waits
    assign o_ready = rec_in_ready && !dhold;
    rec_out #(.MAGIC(8'ha5)) u_rec (
        .clk(ifclk), .clr(pclr), .in_valid(o_valid && !dhold), .in_data(o_data), .in_ready(rec_in_ready),
        .hdr_stb(hdr_stb), .hdr_flags(hdr_flags), .hdr_tag(hdr_tag), .hdr_len(hdr_len),
        .o_valid(r_valid), .o_data(r_data), .o_last(r_last), .o_ready(r_ready),
        .err(perr), .err_code(perr_code), .seq_exp(seq_exp), .rec_count(rec_count));

    // ------------------------------------------------------------------ dispatcher (IFCLK)
    // Line record (tag 1): u32 TL, u8 n samples, u8 flags, n x {s16 L, s16 R}, then video bytes.
    // The slot is reserved at TL byte 3 (the parser waits there for a free slot); the first 8 samples
    // go to the slot audio RAM, the rest are dropped; video bytes go to the slot RAM (max 1440, 00/FF
    // clipped). Both go into the slot RAM: video at slot*SS, samples at slot*SS + 1440. The slot is
    // handed to the LLC side at the last byte. Other tags: read and discarded.
    // Video coding (flags b1:0, section 3.5): 0 raw (also written to the decoder's reference line),
    // 1 / 2 coded (the video bytes go through aplay_dec, which writes the decoded bytes; the slot is
    // handed over when both the record and the decoder are done; while the decoder finishes a line
    // after the record's last byte the parser holds the next record), 3 reserved: black.
    localparam M_SKIP = 1'b0, M_LINE = 1'b1;
    reg         mode;
    reg  [11:0] j;                        // payload byte index
    reg  [11:0] vstart;                   // first video byte (6 + 4n)
    reg  [31:0] ab;                       // byte assembler (TL / sample)
    reg  [NSLOT-1:0] wt;
    reg  [1:0]  wslot;
    reg  [TW*NSLOT-1:0] tags;
    reg  [11*NSLOT-1:0] lens;
    reg  [4*NSLOT-1:0]  nsm;
    wire [NSLOT-1:0] rt_a;
    reg  [NSLOT-1:0] rt1, rts;
    always @(posedge ifclk) begin rt1 <= rt_a; rts <= rt1; end
    // any free slot (the player orders lines by their tags); the record keeps the slot it reserved
    wire [NSLOT-1:0] sfree = ~(wt ^ rts);
    wire slot_free = (sfree != 0);
    wire [1:0] wsel = sfree[0] ? 2'd0 : sfree[1] ? 2'd1 : 2'd2;

    reg         craw;                     // coding 0: raw video
    reg         cod;                      // coded line in progress (until its slot is handed over)
    reg         ceof;                     // ... and its record has ended
    wire        d_act, d_done, d_ready, d_we;
    wire [10:0] d_count, d_addr;
    wire [7:0]  d_data;
    wire        nmode = (!run || vflush || hdr_len < 12'd6 || hdr_tag != 4'd1) ? M_SKIP : M_LINE;
    wire        m  = hdr_stb ? nmode : mode;
    wire [11:0] jj = hdr_stb ? 12'd0 : j;
    wire        vid = (jj >= 12'd6 && jj >= vstart);   // a video byte (valid from byte 5 on)
    always @(*) r_ready = (m == M_LINE && jj == 12'd3) ? slot_free :
                          (m == M_LINE && cod && vid && d_act) ? d_ready : 1'b1;
    wire take = r_valid && r_ready;
    wire [7:0] clipd = (r_data == 8'h00) ? 8'h01 : (r_data == 8'hff) ? 8'hfe : r_data;
    wire [11:0] vs_n = 12'd6 + {2'd0, r_data, 2'b00};          // at byte 4: 6 + 4n
    wire [11:0] vlen = hdr_len - vstart;                       // at byte 5 (vstart registered at 4)
    wire        vnz  = (hdr_len > vstart);                     // the record has video bytes
    wire [11:0] sb   = jj - 12'd6;                              // sample byte index
    wire [11:0] pj   = jj - vstart;                             // video byte index
    reg        v_we;
    reg [12:0] v_wa;
    reg [7:0]  v_wd;
    wire [12:0] sbase = (wslot == 2'd0) ? 13'd0 : (wslot == 2'd1) ? SS : 2 * SS;
    wire       rec_end = take && r_last && m == M_LINE;
    wire       d_init  = take && m == M_LINE && jj == 12'd5 && vnz && (r_data[1:0] == 2'd1 || r_data[1:0] == 2'd2);
    wire       raw_v   = take && m == M_LINE && craw && vid && pj < 12'd1440;
    wire       c_hand  = cod && (ceof || rec_end) && (d_done || !d_act);
    assign dhold = cod && ceof && d_act;

    aplay_dec u_dec (
        .clk(ifclk), .clr(vflush), .init(d_init), .mode2d(r_data[1]),
        .in_valid(r_valid && m == M_LINE && cod && vid), .in_data(r_data), .in_ready(d_ready),
        .eof(ceof), .act(d_act), .done(d_done), .count(d_count),
        .o_we(d_we), .o_addr(d_addr), .o_data(d_data),
        .r_we(raw_v), .r_addr(pj[10:0]), .r_data(clipd));

    always @(posedge ifclk) begin
        v_we <= 1'b0;
        if (hdr_stb) begin mode <= nmode; j <= 12'd0; end
        if (vflush) begin
            wt <= {NSLOT{1'b0}}; wslot <= 2'd0; mode <= M_SKIP; cod <= 1'b0; ceof <= 1'b0;
        end else begin
            if (take) begin
                j <= jj + 12'd1;
                ab <= {r_data, ab[31:8]};
                if (m == M_LINE) begin
                    if (jj == 12'd3) begin
                        wslot <= wsel;
                        tags[TW*wsel +: TW] <= {r_data, ab[31:8]};
                    end
                    if (jj == 12'd4) begin
                        vstart <= vs_n;
                        nsm[4*wslot +: 4] <= (r_data > 8'd8) ? 4'd8 : r_data[3:0];
                    end
                    if (jj == 12'd5) begin                          // flags b1:0 = video coding
                        craw <= (r_data[1:0] == 2'd0);
                        // raw: the video length (max 1440); coded: set when decoded; 3: black
                        lens[11*wslot +: 11] <= (r_data[1:0] != 2'd0 || !vnz) ? 11'd0 :
                                                (vlen > 12'd1440) ? 11'd1440 : vlen[10:0];
                        if (d_init) cod <= 1'b1;
                    end
                    if (jj >= 12'd6 && jj < vstart && sb < 12'd32) begin        // samples 0..7, raw bytes
                        v_we <= 1'b1; v_wa <= sbase + 13'd1440 + {1'b0, sb}; v_wd <= r_data;
                    end
                    if (raw_v) begin
                        v_we <= 1'b1; v_wa <= sbase + {1'b0, pj}; v_wd <= clipd;
                    end
                    if (r_last && !cod) wt[wslot] <= ~wt[wslot];
                end
            end
            if (d_we) begin v_we <= 1'b1; v_wa <= sbase + {2'd0, d_addr}; v_wd <= d_data; end
            if (rec_end && cod) ceof <= 1'b1;
            if (c_hand) begin
                lens[11*wslot +: 11] <= d_count;
                wt[wslot] <= ~wt[wslot];
                cod <= 1'b0; ceof <= 1'b0;
            end
        end
    end

    // ------------------------------------------------------------------ audio FIFO (LLC -> BIT_CLK)
    wire        a_empty, a_pop, a_we;
    wire [31:0] a_q, a_wd;
    wire [7:0]  a_used, a_rused;
    reg  [1:0]  s_vfl, s_vfb;
    always @(posedge llc) s_vfl <= {s_vfl[0], vflush};
    always @(posedge ac_bitclk) s_vfb <= {s_vfb[0], vflush};
    aplay_afifo #(.W(32), .AW(7)) u_afifo (
        .wclk(llc), .w_clr(s_vfl[1]), .w_en(a_we), .w_data(a_wd), .w_full(), .w_used(a_used),
        .rclk(ac_bitclk), .r_clr(s_vfb[1]), .r_pop(a_pop), .r_empty(a_empty), .r_used(a_rused), .r_q(a_q));

    // ------------------------------------------------------------------ LLC side
    wire        v_snap_ack, field_tog, tl0_tog, flash, playing;
    wire [TW-1:0] h_tl;
    wire [CW-1:0] h_played, h_under, h_early, h_late, h_fill;
    wire [7:0]  h_afill;
    wire [7:0]  h_misc;
    wire [7:0]  pix;
    wire        pix_oe;
    reg         snap_req;
    aplay_video #(.NSLOT(NSLOT), .LB(LB), .SS(SS), .HAS_PAT(STATUS_IN == 0), .NEGEDGE(NEGEDGE), .TW(TW), .CW(CW)) u_video (
        .llc(llc), .flush_a(vflush), .run_a(run), .pixoe_a(pixoe), .ntsc(ntsc), .vsrc(r_src[2:0]),
        .w1a(r_w1a), .w1b(r_w1b), .w2a(r_w2a), .w2b(r_w2b), .flash_per(r_flash),
        .wt_a(wt), .tags(tags), .lens(lens), .nsm(nsm), .snap_req_a(snap_req),
        .wclk(ifclk), .we(v_we), .waddr(v_wa), .wdata(v_wd),
.a_we(a_we), .a_wd(a_wd), .a_used(a_used),
        .rt(rt_a), .snap_ack(v_snap_ack), .field_tog(field_tog), .tl0_tog(tl0_tog), .flash(flash),
        .playing_o(playing),
        .h_tl(h_tl), .h_played(h_played), .h_under(h_under), .h_early(h_early), .h_late(h_late), .h_fill(h_fill), .h_afill(h_afill),
        .h_misc(h_misc), .pix(pix), .pix_oe(pix_oe));
    // the pads also need the IFCLK-domain bit: if LLC stops, clearing reg 20 b1 still releases the bus
    assign vpo = (pix_oe && pixoe) ? pix : 8'hzz;

    // ------------------------------------------------------------------ BIT_CLK side
    wire        a_snap_ack, ac_ack_tog, codec_ready;
    wire [15:0] ac_rdata;
    wire [TW-1:0] h_s;
    wire [CW-1:0] h_empty;
    wire        ac_sync_r, ac_sdo_r;
    aplay_audio #(.TW(TW), .CW(CW), .HAS_TONE(STATUS_IN == 0)) u_audio (
        .bitclk(ac_bitclk), .link_a(link), .flush_a(vflush), .playing_a(playing),
        .flash_a(flash), .asrc(r_src[5:4]), .slotreq_en(r_ctl[5]),
        .cmd_tog_a(ac_req_tog), .cmd_rw(r_acidx[7]), .cmd_idx(r_acidx[6:0]), .cmd_data(r_acdat),
        .snap_req_a(snap_req),
        .f_empty(a_empty), .f_q(a_q), .f_used(a_rused), .f_pop(a_pop),
        .sync(ac_sync_r), .sdo(ac_sdo_r), .sdi(ac_sdata_in),
        .ack_tog(ac_ack_tog), .rd_data(ac_rdata), .codec_ready(codec_ready),
        .snap_ack(a_snap_ack), .h_s(h_s), .h_empty(h_empty));
    // AND with the IFCLK-domain enable: if the codec is reset (BIT_CLK stops) the pads still go low
    // when the host clears reg 20 b4 (EMP202: SDATA_OUT high at RESET# release = ATE test mode)
    assign ac_sync      = ac_sync_r && link;
    assign ac_sdata_out = ac_sdo_r && link;

    // ------------------------------------------------------------------ status snapshot (IFCLK)
    reg  [2:0] s_vack, s_aack, s_ack, s_rdy, s_fld;
    always @(posedge ifclk) begin
        s_vack <= {s_vack[1:0], v_snap_ack}; s_aack <= {s_aack[1:0], a_snap_ack};
        s_ack  <= {s_ack[1:0], ac_ack_tog};  s_rdy  <= {s_rdy[1:0], codec_ready};
        s_fld  <= {s_fld[1:0], field_tog};
    end
    wire ac_busy = (s_ack[2] != ac_req_tog);
    reg        snap_busy, emit_pend, emit_on;
    reg [10:0] snap_t;                    // timeout: a stopped clock (LLC or BIT_CLK) must not hang it
    reg [5:0]  sidx;
    wire field_ev = (s_fld[2] != s_fld[1]);
    always @(posedge ifclk) begin
        sp_start <= 1'b0; sp_en <= 1'b0; sp_commit <= 1'b0;
        if (rst) begin
            snap_req <= 1'b0; snap_busy <= 1'b0; emit_pend <= 1'b0; emit_on <= 1'b0; snap_t <= 11'd0;
        end else begin
            if (!snap_busy && (cmd_snap || (statin && stream_en && field_ev && !emit_on))) begin
                snap_req <= ~snap_req; snap_busy <= 1'b1; snap_t <= 11'd0;
                emit_pend <= !cmd_snap;
            end else if (snap_busy) begin
                snap_t <= snap_t + 11'd1;
                if ((s_vack[2] == snap_req && s_aack[2] == snap_req) || snap_t == 11'd2047) begin
                    snap_busy <= 1'b0;
                    if (emit_pend) begin emit_on <= 1'b1; sidx <= 6'd0; sp_start <= 1'b1; end
                end
            end
            // status record writer: 2 header bytes + 48
            if (emit_on && !sp_start) begin
                if (sidx == 6'd0 && !sp_ok && !sp_en) emit_on <= 1'b0;   // dropped (counted by pkt_in)
                else begin
                    sp_en <= 1'b1; sidx <= sidx + 6'd1;
                    sp_data <= (sidx == 6'd0) ? 8'h10 : (sidx == 6'd1) ? 8'd48 : sbyte;
                    if (sidx == 6'd49) begin sp_commit <= 1'b1; emit_on <= 1'b0; end
                end
            end
        end
    end
    // 48-byte status block (docs/reference/fpga-aplay.md#status-block); one mux shared by the record writer and I2C
    // counters from LLC / BIT_CLK: the snapshot; IFCLK values (flags, seq, records, packets, fill): live
    wire [7:0]   st_flags = {h_misc[5], h_misc[6], s_rdy[2], ntsc, perr_code, perr, h_misc[7]};
    wire [15:0]  z16 = 16'd0;
    wire [383:0] sv = {z16, 8'd0, h_afill, z16, out_pkts[15:0], z16, rec_count[15:0],
                       z16, h_fill, z16, h_empty, z16, h_late, z16, h_early, z16, h_under, z16, h_played,
                       8'd0, h_s, 8'd0, h_tl, {3'd0, h_misc[4], 2'd0, h_misc[1:0]}, seq_exp, st_flags, 8'd1};
    wire [5:0]  si  = emit_on ? (sidx - 6'd2) : (ptr[5:0] - 6'd0);
    assign      sbyte = sv[8*si +: 8];

    always @(*) begin
        case (ptr)
        8'h20: img_rd = r_ctl;    8'h21: img_rd = r_src;    8'h22: img_rd = r_out;
        8'h23: img_rd = r_chunk;  8'h24: img_rd = r_stat;
        8'h26: img_rd = r_acidx;  8'h27: img_rd = r_acdat[7:0];  8'h28: img_rd = r_acdat[15:8];
        8'h29: img_rd = {4'd0, locked, snap_busy, s_rdy[2], ac_busy};
        8'h2a: img_rd = ac_rdata[7:0];   8'h2b: img_rd = ac_rdata[15:8];
        8'h2c: img_rd = r_w1a[7:0]; 8'h2d: img_rd = {6'd0, r_w1a[9:8]};
        8'h2e: img_rd = r_w1b[7:0]; 8'h2f: img_rd = {6'd0, r_w1b[9:8]};
        8'h30: img_rd = r_w2a[7:0]; 8'h31: img_rd = {6'd0, r_w2a[9:8]};
        8'h32: img_rd = r_w2b[7:0]; 8'h33: img_rd = {6'd0, r_w2b[9:8]};
        8'h34: img_rd = r_flash;
        default: img_rd = (ptr >= 8'h40 && ptr < 8'h70) ? sbyte : 8'h00;
        endcase
    end

    // synthesis translate_off
    initial begin
        r_ctl = 0; snap_req = 0; snap_busy = 0; emit_on = 0; emit_pend = 0; wt = 0; wslot = 0; mode = 0;
        pcs = 0; vfs = 0; v_we = 0; cod = 0; ceof = 0; craw = 0; s_vfb = 2'b11; s_vfl = 2'b11; s_pa3 = 0; s_lock = 0; nsm = 0; tags = 0; lens = 0; rt1 = 0; rts = 0;
    end
    // synthesis translate_on
endmodule
