// ac97_cap: AC'97 link controller for capture (from rawcap's ac97_link, proven on the 700-USB),
// one sample handed out per AC-link frame.
//
// 256-bit frames at 48 kHz on BIT_CLK (the codec is the clock master; on these boards its clock is
// derived from LLC). The codec samples SYNC and SDATA_OUT on the falling edge and launches SDATA_IN on
// the rising edge; slot 0 bit 15 is the bit after the rising edge that raises SYNC (AC'97 2.x). One
// register command (slots 1/2) per toggle of cmd_tog_in; reads complete when the codec returns the index.
//
// Clocking (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk). SAMPLED = 1 (every shipped image since 2026-12-19): the whole
// link runs on IFCLK (clk). BIT_CLK and SDATA_IN are sampled as data on both IFCLK edges and BIT_CLK is
// edge-detected with a blanking interval (ac97_fe): one `tick` per BIT_CLK period advances the frame
// counter, SDATA_IN is taken a fixed number of samples after the tick's edge. Root cause it removes: on
// the 500, SAA7113 VPO switching (mid-grey video) puts runt edges on the BIT_CLK net at FPGA pad 93;
// with BIT_CLK as the clock (SAMPLED = 0, the old design, kept for the acap_acd diagnostics image) a
// runt advanced the frame counter by one, so the rest of that frame was read one bit early (full-scale
// one-sample clicks, codec-not-ready / invalid records).
// The tick is BIT_CLK's rising edge: SYNC / SDATA_OUT change 3 IFCLK (48 MHz, tick registered) / 2 IFCLK
// (30 MHz, combinational) after the sample that saw the edge. With the pad delays of the build
// (out/<image>.aclink_paths.txt: pad 93 -> sampler 1.1-2.6 ns, register -> pads 61 / 57 3.0-9.9 ns, fast
// / slow model) that is 66.5-85.5 ns (48 MHz) / ~71-96 ns (30 MHz) after the codec's rising edge; its
// setup / hold window there is 55-107.4 ns (hold 10 ns after its falling edge at <= 45 ns, setup 10 ns
// before the next one at >= 117.4). A runt / dip that moves the accepted edge by one sample: ~58-96 ns
// (48 MHz), inside; 56-113 ns (30 MHz): the late case can miss the setup when the high time is short
// (one of the 30 MHz images' limits, section 16.5). So the codec takes a change one BIT_CLK later than with
// SAMPLED = 0, and SDATA_IN bit 0 of a frame is the sample with dpos = bc - 2 (bc - 1 with SAMPLED =
// 0). Outputs are in the clk domain (SAMPLED = 0: the BIT_CLK domain); the readers' synchronisers stay
// valid either way.
//
// Every frame (whatever its tag says) updates the holding registers smp_* and toggles smp_tog:
// smp_l / smp_r = slots 3 / 4 (top 16 of 20 bits, 0 when the slot is marked invalid), smp_ok = both
// slots valid, smp_rdy = codec ready (slot 0 bit 15), smp_vt = the gray-coded LLC pair counter
// (vt_gray_in) at that frame, still GRAY (one synchroniser stage, the holding register is the
// second; the reader decodes it). The holding registers are stable after each toggle for most of a
// frame (smp_l until bit 75 of the next frame, the others until its bit 95: >= 180 BIT_CLK =
// 14.6 us), so another domain may synchronise the toggle and then read them.
module ac97_cap #(
    parameter integer SAMPLED  = 1,          // 1: IFCLK-sampled BIT_CLK (shipped); 0: BIT_CLK as the clock
    parameter integer IFCLK_HZ = 48000000
) (
    input  wire        clk,             // IFCLK (SAMPLED = 1)
    input  wire        bitclk,          // pad 93: data (SAMPLED = 1) or the clock (0)
    output wire        sync,
    output wire        sdo,
    input  wire        sdi,
    input  wire [15:0] vt_gray_in,     // Gray-coded time base from another domain (low 16 bits)
    input  wire        cmd_tog_in,
    input  wire        cmd_rw,          // 1 = read
    input  wire [6:0]  cmd_idx,        // read directly: hold stable until the command is acknowledged
    input  wire [15:0] cmd_data,
    output reg         ack_tog,
    output reg  [15:0] rd_data,
    output reg         codec_ready,
    output reg         smp_tog,
    output reg  [15:0] smp_l,
    output reg  [15:0] smp_r,
    output reg         smp_ok,
    output reg         smp_rdy,
    output reg  [15:0] smp_vt,
    output wire        alive,           // BIT_CLK / 256
    output wire        glitch           // SAMPLED = 1: an extra BIT_CLK edge ignored (one clk pulse)
);
    localparam integer FAST = IFCLK_HZ > 40000000 ? 1 : 0;
    // the body's clock and enable: IFCLK + one tick per BIT_CLK period, or BIT_CLK itself
    wire bclk = SAMPLED != 0 ? clk : bitclk;
    wire tick, rnew, samp, sbit;
    reg  sync_q, sdo_q;
    generate if (SAMPLED != 0) begin : g_fe
        ac97_fe #(.B(FAST ? 7 : 4), .D(FAST ? 4 : 2), .EVREG(FAST ? 1 : 0)) u_fe (
            .clk(clk), .bitclk(bitclk), .sdi(sdi), .rise(tick), .rnew(rnew), .samp(samp), .din(sbit),
            .glitch(glitch));
        // SYNC / SDATA_OUT a half IFCLK later when the edge was taken on the newer (negedge) sample, so
        // they always change a fixed 3 (48 MHz) / 2 (30 MHz) IFCLK after the sample that saw the edge:
        // the sampling phase is the only spread (section 16.5). The select changes at the negedge inside
        // the tick's cycle, while sync_n == sync_q (the last data change is >= 2.4 cycles old), so the
        // pad mux never sees its select and a data input move together: glitch-free.
        reg onew, sync_n, sdo_n;
        always @(negedge clk) if (tick) onew <= rnew;
        always @(negedge clk) begin sync_n <= sync_q; sdo_n <= sdo_q; end
        assign sync = onew ? sync_n : sync_q;
        assign sdo  = onew ? sdo_n : sdo_q;
        // synthesis translate_off
        initial begin onew = 0; sync_n = 0; sdo_n = 0; end
        // synthesis translate_on
    end else begin : g_bc
        assign tick = 1'b1; assign rnew = 1'b0; assign samp = 1'b1; assign sbit = 1'b0; assign glitch = 1'b0;
        assign sync = sync_q; assign sdo = sdo_q;
    end endgenerate
    reg [7:0]  bc;
    reg [2:0]  tog_s;
    reg [15:0] vg1;
    assign alive = bc[7];
    always @(posedge bclk) if (tick) begin
        tog_s <= {tog_s[1:0], cmd_tog_in};
        vg1 <= vt_gray_in;
    end

    reg        cact, crw, waiting, seen;
    wire [6:0]  cidx = cmd_idx;
    wire [15:0] cdat = cmd_data;
    reg  [3:0] wait_frames;

    wire [7:0]  c_n = bc + 8'd1;
    wire [7:0]  p   = bc;
    wire [15:0] tag = {1'b1, cact, cact & ~crw, 13'd0};
    wire [19:0] s1  = {crw, cidx, 12'd0};
    wire [19:0] s2  = {cdat, 4'd0};
    wire        obit = (p < 8'd16) ? tag[4'd15 - p[3:0]] :
                       (p < 8'd36) ? s1[8'd35 - p] :
                       (p < 8'd56) ? s2[8'd55 - p] : 1'b0;

    reg       din;
    reg [7:0] dpos;
    generate if (SAMPLED != 0) begin : g_din
        // SDATA_IN of this BIT_CLK period (after its tick, before the next one) and its position
        always @(posedge clk) if (samp) begin din <= sbit; dpos <= bc - 8'd2; end
    end else begin : g_din_bc
        always @(negedge bitclk) begin din <= sdi; dpos <= bc - 8'd1; end
    end endgenerate

    // input slots: a 20-bit shift register, taken apart at the end of slots 0-4
    reg  [19:0] sh;
    wire [19:0] shn = {sh[18:0], din};
    reg         t_rdy, t_s1, t_s3, t_s4, idx_ok;

    always @(posedge bclk) if (tick) begin
        bc   <= c_n;
        sync_q <= c_n < 8'd16;
        sdo_q  <= (c_n == 8'd0) ? 1'b0 : obit;

        if (c_n == 8'd0) begin
            if (cact) begin
                cact <= 1'b0;
                if (!crw) ack_tog <= seen;
                else begin waiting <= 1'b1; wait_frames <= 4'd8; end
            end else if (tog_s[2] != seen && !waiting) begin
                seen <= tog_s[2];
                cact <= 1'b1; crw <= cmd_rw;
            end else if (waiting) begin
                wait_frames <= wait_frames - 4'd1;
                if (wait_frames == 4'd0) begin waiting <= 1'b0; ack_tog <= seen; end
            end
        end

        if (dpos < 8'd96) sh <= shn;
        case (dpos)
        8'd15: begin t_rdy <= shn[15]; t_s1 <= shn[14]; t_s3 <= shn[12]; t_s4 <= shn[11]; end
        8'd35: idx_ok <= t_s1 && shn[18:12] == cidx;
        8'd55: if (waiting && idx_ok) begin rd_data <= shn[19:4]; waiting <= 1'b0; ack_tog <= seen; end
        8'd75: smp_l <= t_s3 ? shn[19:4] : 16'd0;
        8'd95: begin
            smp_r   <= t_s4 ? shn[19:4] : 16'd0;
            smp_ok  <= t_s3 && t_s4;
            smp_rdy <= t_rdy;
            codec_ready <= t_rdy;
            smp_vt  <= vg1;
            smp_tog <= ~smp_tog;
        end
        default: ;
        endcase
    end

    // synthesis translate_off
    initial begin bc = 0; cact = 0; waiting = 0; seen = 0; ack_tog = 0; smp_tog = 0; tog_s = 0;
                  codec_ready = 0; dpos = 8'hff; sync_q = 0; sdo_q = 0; end
    // synthesis translate_on
endmodule
