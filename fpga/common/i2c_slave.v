// i2c_slave: register-port I2C slave (from the former rawcap image, proven on the 700-USB).
// Register pointer = first byte written, auto-increment; reads continue at the pointer.
// SCL is an input only, SDA is only ever pulled low (sda_low; the top level makes the open drain).
// Added for the common register file: rd_stb (combinational) is high in the cycle in which the
// byte at `ptr` is loaded for transmission (rd_data is sampled at the end of that cycle), so a
// register file can latch other bytes at the same clock edge; ptr_wr pulses when the pointer is
// written. bus_stop pulses with a STOP condition on the bus (any address).
// rst (synchronous) and a bus timeout: when a transfer is in progress and SCL has not changed for
// TIMEOUT clocks (default 1,500,000 = 50 ms at 30 MHz), the slave goes idle and releases SDA, so a
// master that abandons a read while we hold SDA low cannot leave the bus stuck.
module i2c_slave #(
    parameter [6:0]   ADDR    = 7'h78,
    parameter integer TIMEOUT = 1500000
) (
    input  wire       clk,
    input  wire       rst,
    input  wire       scl_in,
    input  wire       sda_in,
    output reg        sda_low,
    output reg        wr_en,
    output reg  [7:0] wr_addr,
    output reg  [7:0] wr_data,
    output reg  [7:0] ptr,
    input  wire [7:0] rd_data,
    output wire       rd_stb,
    output reg        ptr_wr,
    output wire       bus_stop        // a STOP condition this cycle (regs_common's soft reset waits for it)
);
    reg [2:0] scl_s, sda_s;
    reg [3:0] scl_h, sda_h;
    reg       scl, sda, scl_d, sda_d;
    always @(posedge clk) begin
        scl_s <= {scl_s[1:0], scl_in};
        sda_s <= {sda_s[1:0], sda_in};
        scl_h <= {scl_h[2:0], scl_s[2]};
        sda_h <= {sda_h[2:0], sda_s[2]};
        if (scl_h == 4'hf) scl <= 1'b1; else if (scl_h == 4'h0) scl <= 1'b0;
        if (sda_h == 4'hf) sda <= 1'b1; else if (sda_h == 4'h0) sda <= 1'b0;
        scl_d <= scl;
        sda_d <= sda;
    end
    wire start = scl && scl_d && sda_d && !sda;
    wire stop  = scl && scl_d && !sda_d && sda;
    wire rise  = scl && !scl_d;
    wire fall  = !scl && scl_d;
    assign bus_stop = stop;

    localparam S_IDLE = 3'd0, S_ADDR = 3'd1, S_AACK = 3'd2, S_WR = 3'd3, S_WACK = 3'd4, S_RD = 3'd5, S_RACK = 3'd6;
    reg [2:0] st;
    reg [3:0] bc;
    reg [7:0] sr, tx;
    reg       rw, first, mack;
    reg [20:0] tmo_cnt;
    wire      tmo = (tmo_cnt == TIMEOUT - 1);
    always @(posedge clk)
        if (rst || st == S_IDLE || scl != scl_d || tmo) tmo_cnt <= 21'd0;
        else tmo_cnt <= tmo_cnt + 21'd1;

    // rd_data is loaded into the shift register in exactly the cycles where rd_stb is high
    assign rd_stb = !rst && !tmo && !start && !stop && fall && ((st == S_AACK && rw) || (st == S_RACK && mack));

    always @(posedge clk) begin
        wr_en <= 1'b0;
        ptr_wr <= 1'b0;
        if (rst || tmo) begin
            st <= S_IDLE; sda_low <= 1'b0; first <= 1'b0; bc <= 4'd0;
            if (rst) ptr <= 8'd0;
        end else if (start) begin
            st <= S_ADDR; bc <= 4'd0; sda_low <= 1'b0;
        end else if (stop) begin
            st <= S_IDLE; sda_low <= 1'b0;
        end else case (st)
        S_ADDR:
            if (rise) begin sr <= {sr[6:0], sda}; bc <= bc + 4'd1; end
            else if (fall && bc == 4'd8) begin
                if (sr[7:1] == ADDR) begin sda_low <= 1'b1; rw <= sr[0]; st <= S_AACK; end
                else st <= S_IDLE;
            end
        S_AACK:
            if (fall) begin
                bc <= 4'd0;
                if (rw) begin tx <= rd_data; sda_low <= ~rd_data[7]; st <= S_RD; end
                else begin sda_low <= 1'b0; first <= 1'b1; st <= S_WR; end
            end
        S_WR:
            if (rise) begin sr <= {sr[6:0], sda}; bc <= bc + 4'd1; end
            else if (fall && bc == 4'd8) begin
                sda_low <= 1'b1; st <= S_WACK;
                if (first) begin ptr <= sr; ptr_wr <= 1'b1; first <= 1'b0; end
                else begin wr_en <= 1'b1; wr_addr <= ptr; wr_data <= sr; ptr <= ptr + 8'd1; end
            end
        S_WACK:
            if (fall) begin sda_low <= 1'b0; bc <= 4'd0; st <= S_WR; end
        S_RD:
            if (fall) begin
                bc <= bc + 4'd1;
                if (bc == 4'd7) begin sda_low <= 1'b0; ptr <= ptr + 8'd1; st <= S_RACK; end
                else sda_low <= ~tx[3'd6 - bc[2:0]];
            end
        S_RACK:
            if (rise) mack <= ~sda;
            else if (fall) begin
                if (mack) begin tx <= rd_data; sda_low <= ~rd_data[7]; bc <= 4'd0; st <= S_RD; end
                else st <= S_IDLE;
            end
        default: st <= S_IDLE;
        endcase
    end
    // synthesis translate_off
    initial begin st = 0; sda_low = 0; scl = 1; sda = 1; scl_d = 1; sda_d = 1; scl_h = 4'hf; sda_h = 4'hf;
                  scl_s = 3'b111; sda_s = 3'b111; ptr = 0; wr_en = 0; ptr_wr = 0; first = 0; tmo_cnt = 0; end
    // synthesis translate_on
endmodule
