// dv_trace: the PCI bus trace of the dv image, ported from the PCI bring-up image pciprobe (removed
// 2026-12-20; same registers, same readout as its trace, with a dv-specific bit map). 2^AW samples x 72 bits
// (AW = 9: 512 samples, 8 M4K), one per IFCLK or, in change-only mode, only when bits 59:0 change
// (plus one whenever the 12-bit time stamp wraps). Arm, trigger, then `post` samples; the samples
// before the trigger are the pre-trigger history.
//
// Registers (image space, decoded here; `rd_hit` says the pointer is one of ours):
//   48 W b0 arm, b1 force the trigger (armed) / stop (post-trigger), b2 change-only mode
//      R b0 armed, b1 post-trigger, b2 done, b3 change-only
//   49 RW trigger mask: b0 tunnel cycle start (bit 46 rises), b1 FRAME# falls on the pin (bit 36),
//      b2 fault rises (bit 49), b3 the layer is switched off (`off` rises), b4 the target starts
//      driving (bit 43 rises: a DMA cycle claimed by us). Default 0101
//   4a-4b RW samples after the trigger (1..512, default 384)   4c-4d R address after the last sample
//   4e-4f R samples written since the arm (saturating 512)     50-51 RW window base
//   52-53 R address of the trigger sample                      58-8d R window: 6 samples x 9 bytes
// The sample (`samp`, bits 59:0) is built by the image; bits 71:60 are the time stamp added here.
module dv_trace #(
    parameter integer AW = 9
) (
    input  wire        clk,
    input  wire        rst,
    input  wire [59:0] samp,
    input  wire        off,
    input  wire        img_wr,
    input  wire [7:0]  img_addr,
    input  wire [7:0]  img_wdata,
    input  wire [7:0]  ptr,
    output reg  [7:0]  rd_data,
    output wire        rd_hit
);
    localparam integer DEPTH = 1 << AW;
    reg  [11:0] ts;
    reg  [71:0] tsamp, tprev;
    reg         off_q;
    always @(posedge clk) begin
        ts <= ts + 12'd1;
        off_q <= off;
        tprev <= tsamp;
        tsamp <= {ts, samp};
    end
    reg        t_mode;
    reg  [4:0] t_mask;
    reg  [9:0] t_post;
    reg  [1:0] t_st;                          // 0 idle, 1 armed, 2 post, 3 done
    reg  [8:0] t_wa, t_trig, t_end;
    reg  [9:0] t_cnt, t_pc;
    reg        t_first;
    reg  [8:0] t_base;
    reg        t_arm_p, t_force_p;
    always @(posedge clk) begin
        t_arm_p <= 1'b0; t_force_p <= 1'b0;
        if (rst) begin
            t_mode <= 1'b0; t_mask <= 5'b00101; t_post <= 10'd384; t_base <= 9'd0;
        end else if (img_wr) begin
            case (img_addr)
            8'h48: begin t_arm_p <= img_wdata[0]; t_force_p <= img_wdata[1]; t_mode <= img_wdata[2]; end
            8'h49: t_mask <= img_wdata[4:0];
            8'h4a: t_post[7:0] <= img_wdata;
            8'h4b: t_post[9:8] <= img_wdata[1:0];
            8'h50: t_base[7:0] <= img_wdata;
            8'h51: t_base[8] <= img_wdata[0];
            default: ;
            endcase
        end
    end
    wire trig_ev = (t_mask[0] && tsamp[46] && !tprev[46]) || (t_mask[1] && !tsamp[36] && tprev[36]) ||
                   (t_mask[2] && tsamp[49] && !tprev[49]) || (t_mask[3] && off && !off_q) ||
                   (t_mask[4] && tsamp[43] && !tprev[43]);
    wire t_changed = (tsamp[59:0] != tprev[59:0]) || (tsamp[71:60] == 12'd0) || t_first;
    wire t_wr = (t_st == 2'd1 || t_st == 2'd2) && (!t_mode || t_changed);
    reg  [71:0] tmem [0:DEPTH-1];
    reg  [71:0] tq;
    reg  [8:0]  t_ra;
    always @(posedge clk) begin
        if (t_wr) tmem[t_wa[AW-1:0]] <= tsamp;
        tq <= tmem[t_ra[AW-1:0]];
    end
    always @(posedge clk) begin
        if (rst) begin
            t_st <= 2'd0; t_wa <= 9'd0; t_cnt <= 10'd0; t_first <= 1'b0; t_trig <= 9'd0; t_end <= 9'd0;
        end else begin
            if (t_wr) begin
                t_wa <= t_wa + 9'd1; t_first <= 1'b0;
                if (t_cnt != DEPTH) t_cnt <= t_cnt + 10'd1;
            end
            if (t_arm_p) begin
                t_st <= 2'd1; t_cnt <= 10'd0; t_first <= 1'b1;
            end else case (t_st)
            2'd1: if (trig_ev || t_force_p) begin
                    t_trig <= t_wa; t_st <= 2'd2;
                    t_pc <= (t_post == 10'd0) ? 10'd1 : (t_post > DEPTH ? DEPTH : t_post);
                    if (!t_wr) t_first <= 1'b1;
                end
            2'd2: begin
                if (t_wr) begin
                    t_pc <= t_pc - 10'd1;
                    if (t_pc == 10'd1) begin t_st <= 2'd3; t_end <= t_wa + 9'd1; end
                end
                if (t_force_p) begin t_st <= 2'd3; t_end <= t_wr ? t_wa + 9'd1 : t_wa; end
            end
            default: ;
            endcase
        end
    end
    wire [7:0] wv  = ptr - 8'h58;
    wire [2:0] widx = (wv >= 8'd45) ? 3'd5 : (wv >= 8'd36) ? 3'd4 : (wv >= 8'd27) ? 3'd3 :
                      (wv >= 8'd18) ? 3'd2 : (wv >= 8'd9) ? 3'd1 : 3'd0;
    wire [3:0] wbyte = wv[3:0] - {widx, 3'd0} - {1'b0, widx};
    always @(posedge clk) t_ra <= t_base + {6'd0, widx};
    reg [7:0] tbyte;
    always @(*) begin
        case (wbyte)
        4'd0: tbyte = tq[7:0];   4'd1: tbyte = tq[15:8];  4'd2: tbyte = tq[23:16];
        4'd3: tbyte = tq[31:24]; 4'd4: tbyte = tq[39:32]; 4'd5: tbyte = tq[47:40];
        4'd6: tbyte = tq[55:48]; 4'd7: tbyte = tq[63:56]; default: tbyte = tq[71:64];
        endcase
    end
    assign rd_hit = (ptr >= 8'h48 && ptr <= 8'h53) || (ptr >= 8'h58 && ptr <= 8'h8d);
    always @(*) begin
        if (ptr >= 8'h58 && ptr <= 8'h8d) rd_data = tbyte;
        else case (ptr)
        8'h48: rd_data = {4'd0, t_mode, t_st == 2'd3, t_st == 2'd2, t_st == 2'd1};
        8'h49: rd_data = {3'd0, t_mask};
        8'h4a: rd_data = t_post[7:0];
        8'h4b: rd_data = {6'd0, t_post[9:8]};
        8'h4c: rd_data = t_end[7:0];
        8'h4d: rd_data = {7'd0, t_end[8]};
        8'h4e: rd_data = t_cnt[7:0];
        8'h4f: rd_data = {6'd0, t_cnt[9:8]};
        8'h50: rd_data = t_base[7:0];
        8'h51: rd_data = {7'd0, t_base[8]};
        8'h52: rd_data = t_trig[7:0];
        8'h53: rd_data = {7'd0, t_trig[8]};
        default: rd_data = 8'h00;
        endcase
    end
    // synthesis translate_off
    initial begin t_arm_p = 1'b0; t_force_p = 1'b0; ts = 12'd0; off_q = 1'b0; tsamp = 72'd0; tprev = 72'd0; end
    // synthesis translate_on
endmodule
