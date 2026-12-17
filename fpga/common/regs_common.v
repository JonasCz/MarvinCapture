// regs_common: I2C slave 0xf0 (7-bit 0x78) and the common registers 0x00-0x1f of every own image
// (docs/handoff/stream-format.md section 4). Registers from 0x20 belong to the image: writes are
// passed out (img_wr/img_addr/img_wdata), reads come from img_rd_data (selected by `ptr`).
//
//   00 R  magic 0x4D        01 R  design id        02 R  format version (1)     03 R  HDL revision
//   04 RW control: b0 streams enabled, b1 test source on, b7:4 image bits. Interlock: streams run
//         only while FX2 PA3 (pin 134) is low: stream_en = b0 & ~PA3 (synchronised). The vendor
//         firmware sets PA3 = 1 in alt 0 and on every SET_CONFIGURATION, 0 in alt 3, so an image left
//         streaming can never strobe SLWR into the alt-0 (bitstream) OUT FIFO.
//   05 RW FX2: b1:0 full flag (0 B, 1 A, 2 C), b4 EP2 only; other bits read 0 (polarities are fixed:
//         flags and strobes active-high, SLRD/SLOE never asserted)
//   06 R  b3:0 FLAGA..FLAGD now, b4 a stream overflowed since the last read (cleared by reading),
//         b5 FX2 PA3 (pin 134) now: 1 = streams held off by the interlock
//   07 RW test record payload length in 4-byte units minus one      08 RW test rate (0 = fast, n us)
//   0c-0f packets sent, 10-13 records dropped, 14-17 uptime (IFCLK cycles): u32 LE, latched when the
//   low byte (0c / 10 / 14) is read, so one I2C read of four bytes is consistent.
//   18-1b packets sent to EP6, u32 LE, latched whole when 0c is read (so EP2 = 0c-0f minus 18-1b,
//   consistent: read 0c first). 1c-1f reserved.
module regs_common #(
    parameter [7:0] DESIGN_ID = 8'h0e,
    parameter [7:0] HDL_REV   = 8'h01,
    parameter integer I2C_TIMEOUT = 1500000     // 50 ms of SCL inactivity mid-transfer frees the bus
) (
    input  wire       clk,
    input  wire       rst,
    // I2C pins (SCL input only; SDA open drain made by the top level from sda_low)
    input  wire       scl_in,
    input  wire       sda_in,
    output wire       sda_low,
    // common registers
    output reg  [7:0] ctrl,
    input  wire       pa3,            // FX2 PA3 pin (134), synchronised here
    output wire       stream_en,      // reg 04 b0 and PA3 low: the only enable the stream logic may use
    output reg  [7:0] fx2cfg,
    output reg  [7:0] tlen,
    output reg  [7:0] trate,
    input  wire [3:0] flags,          // FLAGA..FLAGD pins (synchronised here)
    input  wire       pkt_pulse,
    input  wire       pkt_ep6,        // with pkt_pulse: the packet went to EP6
    input  wire [2:0] drop_n,         // records dropped this cycle (all streams)
    output reg  [31:0] uptime,
    // image registers (0x20 and up)
    output reg        img_wr,
    output reg  [7:0] img_addr,
    output reg  [7:0] img_wdata,
    input  wire [7:0] img_rd_data,
    output wire [7:0] ptr,
    output wire       rd_stb,
    output wire       ptr_wr
);
    wire       wr_en;
    wire [7:0] wr_addr, wr_data;
    reg  [7:0] rd;

    i2c_slave #(.ADDR(7'h78), .TIMEOUT(I2C_TIMEOUT)) u_i2c (
        .clk(clk), .rst(rst), .scl_in(scl_in), .sda_in(sda_in), .sda_low(sda_low),
        .wr_en(wr_en), .wr_addr(wr_addr), .wr_data(wr_data), .ptr(ptr), .rd_data(rd),
        .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    reg [3:0]  fl1, fl2;
    reg        pa3_1, pa3_2;
    assign stream_en = ctrl[0] && !pa3_2 && !rst;
    reg        ovf;
    reg [31:0] pkts, drops, pkts6, l_pkts6;
    reg [23:0] l_pkts, l_drops, l_up;

    always @(posedge clk) begin
        fl1 <= flags; fl2 <= fl1;
        pa3_1 <= pa3; pa3_2 <= pa3_1;
        img_wr <= 1'b0;
        if (rst) begin
            ctrl <= 8'd0; fx2cfg <= 8'd0; tlen <= 8'd0; trate <= 8'd0;
            ovf <= 1'b0; pkts <= 32'd0; pkts6 <= 32'd0; drops <= 32'd0; uptime <= 32'd0;
        end else begin
            uptime <= uptime + 32'd1;
            if (pkt_pulse) pkts <= pkts + 32'd1;
            if (pkt_pulse && pkt_ep6) pkts6 <= pkts6 + 32'd1;
            drops <= drops + {29'd0, drop_n};
            if (drop_n != 3'd0) ovf <= 1'b1;
            else if (rd_stb && ptr == 8'h06) ovf <= 1'b0;
            if (wr_en) begin
                if (wr_addr[7:5] != 3'd0) begin
                    img_wr <= 1'b1; img_addr <= wr_addr; img_wdata <= wr_data;
                end else case (wr_addr[4:0])
                5'h04: ctrl   <= wr_data;
                5'h05: fx2cfg <= wr_data & 8'h13;
                5'h07: tlen   <= wr_data;
                5'h08: trate  <= wr_data;
                default: ;
                endcase
            end
        end
        if (rd_stb) begin
            if (ptr == 8'h0c) begin l_pkts <= pkts[31:8]; l_pkts6 <= pkts6; end
            if (ptr == 8'h10) l_drops <= drops[31:8];
            if (ptr == 8'h14) l_up    <= uptime[31:8];
        end
    end

    // synthesis translate_off
    initial begin ctrl = 8'd0; fx2cfg = 8'd0; pa3_1 = 1'b1; pa3_2 = 1'b1; end    // power-up value of the FPGA registers
    // synthesis translate_on

    always @(*) begin
        if (ptr[7:5] != 3'd0) rd = img_rd_data;
        else case (ptr[4:0])
        5'h00: rd = 8'h4d;
        5'h01: rd = DESIGN_ID;
        5'h02: rd = 8'h01;
        5'h03: rd = HDL_REV;
        5'h04: rd = ctrl;
        5'h05: rd = fx2cfg;
        5'h06: rd = {2'd0, pa3_2, ovf, fl2};
        5'h07: rd = tlen;
        5'h08: rd = trate;
        5'h0c: rd = pkts[7:0];
        5'h0d: rd = l_pkts[7:0];
        5'h0e: rd = l_pkts[15:8];
        5'h0f: rd = l_pkts[23:16];
        5'h10: rd = drops[7:0];
        5'h11: rd = l_drops[7:0];
        5'h12: rd = l_drops[15:8];
        5'h13: rd = l_drops[23:16];
        5'h14: rd = uptime[7:0];
        5'h15: rd = l_up[7:0];
        5'h16: rd = l_up[15:8];
        5'h17: rd = l_up[23:16];
        5'h18: rd = l_pkts6[7:0];
        5'h19: rd = l_pkts6[15:8];
        5'h1a: rd = l_pkts6[23:16];
        5'h1b: rd = l_pkts6[31:24];
        default: rd = 8'h00;
        endcase
    end
endmodule
