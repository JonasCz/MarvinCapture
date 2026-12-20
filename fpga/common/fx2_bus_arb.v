// fx2_bus_arb: shares the FX2 slave-FIFO bus (FD, SLRD, SLWR, SLOE, FIFOADR) between an OUT reader
// (fx2_out_rd, normally owns the bus) and an IN packetizer (pkt_in, given short windows), for an
// image that plays out and sends a little status back (aplay, docs/reference/fpga-aplay.md#status-block).
//
// With in_en = 0 the reader owns the bus all the time and FD is never driven by the FPGA.
// With in_en = 1, every PERIOD cycles: the reader is asked to release (it stops between bytes, drops
// SLOE), 2 dead cycles, FIFOADR switches to pkt_in's, the IN side's flags are held "full" for SETTLE
// cycles (pkt_in must not trust the flag of the OUT FIFO that was addressed before), then the real
// flags for WIN cycles: pkt_in writes a whole 512-byte packet if it has one ready. The window ends
// once SLWR has been low for 8 cycles (a packet started at the window's end is finished first; pkt_in
// raises SLWR at most 3 cycles after it saw "not full"); then FD is released, 2 dead cycles, and the
// reader gets the bus back. pkt_in's FD/SLWR pass only inside the window; SLOE is only the reader's
// and only outside it, so FD is never driven from both sides.
//
// pkt_in must use adr_force/adr_val (one fixed IN endpoint); its FIFOADR is put on the pins only in
// the window.
module fx2_bus_arb #(
    parameter integer PERIOD = 15000,     // 0.5 ms at 30 MHz
    parameter integer WIN    = 32,
    parameter integer SETTLE = 10
) (
    input  wire       clk,
    input  wire       rst,
    input  wire       in_en,
    // reader side
    output reg        rd_grant,
    output reg        rd_rel_req,
    input  wire       rd_released,
    input  wire       rd_sloe,
    input  wire       rd_slrd,
    input  wire [1:0] rd_fifoadr,
    // pkt_in side
    input  wire [7:0] in_fd,
    input  wire       in_fd_oe,
    input  wire       in_slwr,
    input  wire [1:0] in_fifoadr,
    input  wire       flaga, flagb, flagc,       // pins
    output wire       in_flaga, in_flagb, in_flagc,
    // pins
    output wire [7:0] fd_out,
    output wire       fd_oe,
    output wire       slwr,
    output wire       slrd,
    output wire       sloe,
    output wire [1:0] fifoadr,
    output reg        in_window                  // status: the IN side has the bus
);
    localparam A_RD = 3'd0, A_REL = 3'd1, A_SW = 3'd2, A_SET = 3'd3, A_WIN = 3'd4, A_END = 3'd5, A_BACK = 3'd6;
    reg [2:0]  st;
    reg [15:0] t;
    reg [3:0]  lowc;                      // cycles SLWR has been low (saturating at 8)
    reg        adr_in, flags_real, fd_ok;

    always @(posedge clk) begin
        lowc <= in_slwr ? 4'd0 : (lowc == 4'd8 ? 4'd8 : lowc + 4'd1);
        if (rst) begin
            st <= A_RD; t <= 16'd0; rd_grant <= 1'b1; rd_rel_req <= 1'b0;
            adr_in <= 1'b0; flags_real <= 1'b0; fd_ok <= 1'b0; in_window <= 1'b0;
        end else case (st)
        A_RD: begin
            rd_grant <= 1'b1; rd_rel_req <= 1'b0; adr_in <= 1'b0; flags_real <= 1'b0; fd_ok <= 1'b0;
            in_window <= 1'b0;
            if (!in_en) t <= 16'd0;
            else if (t >= PERIOD - 1) begin t <= 16'd0; rd_rel_req <= 1'b1; st <= A_REL; end
            else t <= t + 16'd1;
        end
        A_REL: if (rd_released) begin rd_grant <= 1'b0; t <= 16'd0; st <= A_SW; end
        A_SW: begin                        // 2 dead cycles with SLOE low, then FIFOADR to pkt_in's
            t <= t + 16'd1;
            if (t == 16'd1) begin adr_in <= 1'b1; fd_ok <= 1'b1; in_window <= 1'b1; t <= 16'd0; st <= A_SET; end
        end
        A_SET: begin
            t <= t + 16'd1;
            if (t == SETTLE - 1) begin flags_real <= 1'b1; t <= 16'd0; st <= A_WIN; end
        end
        A_WIN: begin
            t <= t + 16'd1;
            if (!in_en || t >= WIN - 1) begin flags_real <= 1'b0; st <= A_END; end
        end
        A_END: if (lowc == 4'd8 && !in_slwr) begin fd_ok <= 1'b0; t <= 16'd0; st <= A_BACK; end
        default: begin                     // A_BACK: FD released 2 cycles before the reader may raise SLOE
            t <= t + 16'd1;
            if (t == 16'd1) begin adr_in <= 1'b0; in_window <= 1'b0; rd_grant <= 1'b1; rd_rel_req <= 1'b0; t <= 16'd0; st <= A_RD; end
        end
        endcase
    end

    assign in_flaga = flags_real ? flaga : 1'b1;
    assign in_flagb = flags_real ? flagb : 1'b1;
    assign in_flagc = flags_real ? flagc : 1'b1;
    assign fd_out  = in_fd;
    assign fd_oe   = in_fd_oe && fd_ok;
    assign slwr    = in_slwr && fd_ok;
    assign slrd    = rd_grant ? rd_slrd : 1'b0;
    assign sloe    = rd_grant ? rd_sloe : 1'b0;
    assign fifoadr = adr_in ? in_fifoadr : rd_fifoadr;

    // synthesis translate_off
    initial begin st = A_RD; rd_grant = 1'b1; rd_rel_req = 1'b0; adr_in = 1'b0; flags_real = 1'b0; fd_ok = 1'b0; lowc = 4'd0; end
    always @(posedge clk) if (fd_oe && sloe) begin
        $display("ERROR fx2_bus_arb: FD driven while SLOE is high at %0t", $time); $stop;
    end
    // synthesis translate_on
endmodule
