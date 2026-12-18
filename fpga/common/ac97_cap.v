// ac97_cap: AC'97 link controller for capture (from rawcap's ac97_link, proven on the 700-USB),
// one sample handed out per AC-link frame.
//
// 256-bit frames at 48 kHz on BIT_CLK (the codec is the clock master; on these boards its clock is
// derived from LLC). SYNC and SDATA_OUT change on the rising edge, SDATA_IN is sampled on the falling
// edge; slot 0 bit 15 is the bit after the rising edge that raises SYNC (AC'97 2.x). One register
// command (slots 1/2) per toggle of cmd_tog_in; reads complete when the codec returns the index.
//
// Every frame (whatever its tag says) updates the holding registers smp_* and toggles smp_tog:
// smp_l / smp_r = slots 3 / 4 (top 16 of 20 bits, 0 when the slot is marked invalid), smp_ok = both
// slots valid, smp_rdy = codec ready (slot 0 bit 15), smp_vt = the gray-coded LLC pair counter
// (vt_gray_in) at that frame, still GRAY (one synchroniser stage, the holding register is the
// second; the reader decodes it). The holding registers are stable after each toggle for most of a
// frame (smp_l until bit 75 of the next frame, the others until its bit 95: >= 180 BIT_CLK =
// 14.6 us), so another domain may synchronise the toggle and then read them.
module ac97_cap (
    input  wire        bitclk,
    output reg         sync,
    output reg         sdo,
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
    output wire        alive            // BIT_CLK / 256
);
    reg [7:0]  bc;
    reg [2:0]  tog_s;
    reg [15:0] vg1;
    assign alive = bc[7];
    always @(posedge bitclk) begin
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
    always @(negedge bitclk) begin
        din  <= sdi;
        dpos <= bc - 8'd1;
    end

    // input slots: a 20-bit shift register, taken apart at the end of slots 0-4
    reg  [19:0] sh;
    wire [19:0] shn = {sh[18:0], din};
    reg         t_rdy, t_s1, t_s3, t_s4, idx_ok;

    always @(posedge bitclk) begin
        bc   <= c_n;
        sync <= c_n < 8'd16;
        sdo  <= (c_n == 8'd0) ? 1'b0 : obit;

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
                  codec_ready = 0; dpos = 8'hff; end
    // synthesis translate_on
endmodule
