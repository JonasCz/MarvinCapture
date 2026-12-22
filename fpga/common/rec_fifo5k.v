// rec_fifo5k: rec_fifo (same write and read rules, no PATCH, no abort) with 5,120 bytes: 10 M4K = 4 KB + 1 KB.
//
// A record is written after wr_start (room for wr_len bytes is checked: wr_ok; !wr_ok = the record is dropped
// whole, `drop` pulses) and becomes readable at wr_commit. rd_q is show-ahead; rd_avail = committed bytes, one
// clock behind a commit (the RAM's write-to-read delay). One byte stays free (full = 5,119 bytes).
// Pointers run 0..5119: bits 9:0 count 1 KB, bits 12:10 count modulo 5. So a pointer difference that borrows
// needs only 5 added to its bits 12:10.
module rec_fifo5k (
    input  wire        clk,
    input  wire        clr,
    input  wire        wr_start,
    input  wire [12:0] wr_len,
    output wire        wr_ok,
    input  wire        wr_en,
    input  wire [7:0]  wr_data,
    input  wire        wr_commit,
    output reg         drop,
    output wire [12:0] rd_avail,
    input  wire        rd_pop,
    output wire [7:0]  rd_q
);
    localparam [12:0] SIZE = 13'd5120;
    reg [12:0] wp, cp, rp, cpv;             // write, committed, read, committed as the reader sees it
    reg        open;
    wire       we = wr_en && open && !clr;
    wire [12:0] wp_nx = !we     ? wp : (wp == SIZE - 13'd1) ? 13'd0 : wp + 13'd1;
    wire [12:0] rp_nx = !rd_pop ? rp : (rp == SIZE - 13'd1) ? 13'd0 : rp + 13'd1;

    (* ramstyle = "M4K" *) reg [7:0] m0 [0:4095];
    (* ramstyle = "M4K" *) reg [7:0] m1 [0:1023];
    reg [7:0] q0, q1;
    reg       qs;
    always @(posedge clk) begin
        if (we && !wp[12]) m0[wp[11:0]] <= wr_data;
        q0 <= m0[rp_nx[11:0]];
    end
    always @(posedge clk) begin
        if (we && wp[12]) m1[wp[9:0]] <= wr_data;
        q1 <= m1[rp_nx[9:0]];
        qs <= rp_nx[12];
    end
    assign rd_q = qs ? q1 : q0;

    wire [13:0] du = {1'b0, cp}  - {1'b0, rp};
    wire [13:0] dv = {1'b0, cpv} - {1'b0, rp};
    wire [12:0] used = {du[12:10] + (du[13] ? 3'd5 : 3'd0), du[9:0]};
    assign rd_avail  = {dv[12:10] + (dv[13] ? 3'd5 : 3'd0), dv[9:0]};
    assign wr_ok = {1'b0, wr_len} + {1'b0, used} < {1'b0, SIZE};

    always @(posedge clk) begin
        drop <= 1'b0;
        cpv  <= clr ? 13'd0 : cp;
        if (clr) begin
            wp <= 13'd0; cp <= 13'd0; rp <= 13'd0; open <= 1'b0;
        end else begin
            rp <= rp_nx;
            if (wr_start) begin
                wp <= cp; open <= wr_ok; drop <= !wr_ok;
            end else begin
                wp <= wp_nx;
                if (wr_commit && open) begin cp <= wp_nx; open <= 1'b0; end
            end
        end
    end
    // synthesis translate_off
    initial begin open = 1'b0; drop = 1'b0; end
    // synthesis translate_on
endmodule
