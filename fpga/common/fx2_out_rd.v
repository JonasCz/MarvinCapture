// fx2_out_rd: reader for the FX2 slave-FIFO OUT endpoints (host to FPGA), synchronous mode on IFCLK.
// Used by the aplay image (docs/reference/fpga-aplay.md#out-stream-transport); usable by any playout image.
//
// The host sends only whole 512-byte packets (AUTOOUT: a packet appears in the FIFO whole), cut into
// chunks of `chunk`+1 packets that alternate between EP2 (FIFOADR 00) and EP6 (FIFOADR 10), starting
// with EP2 after clr; single_ep = EP2 only. So "not empty" means 512 bytes are there and a packet is
// read as a burst without looking at the flag again; the reader may pause and resume inside a
// packet at any time (back-pressure, or the bus given to an IN packetizer through fx2_bus_arb).
//
// Timing (FX2 data sheet, synchronous slave FIFO read, IFCLK sourced by the FX2): SLRD is a
// registered output; the FX2 advances at the IFCLK edge where it sees SLRD high, and at that same
// edge the FPGA's input register captures the byte that was at the head (FD valid tXFD = 11 ns after
// the previous edge). So data arrive two cycles after the decision to read; a small skid buffer
// (SKID bytes, credit counted) absorbs them when the consumer stalls. SLRD setup tSRD = 18.7 ns and
// hold tRDH = 0 (internal IFCLK): at 30 MHz a plain output register meets it; at 48 MHz the window
// is 2.1 ns wide, so the image re-times SLRD in a PLL clock that leads IFCLK (SLRD_LAT = 2).
// FIFOADR changes at least SETTLE cycles before the next SLRD and before the empty flag is trusted
// (tSFA 25 ns, flag after FIFOADR ~11 ns, + the input register). SLOE is raised only after FIFOADR has
// been on the pins for >= 2 cycles and dropped >= 2 cycles before the bus is released (tOEoff 10.5 ns).
//
// ef: the empty flag pin of the FIFOADR-selected FIFO, polarity already corrected (1 = empty).
// Bus handshake (fx2_bus_arb, or tie grant = 1, rel_req = 0): the reader drives its pins only while
// `grant`; on rel_req it stops reading, waits for the bytes in flight, drops SLOE and then raises
// `released` (it stays released until grant returns with rel_req low).
module fx2_out_rd #(
    parameter integer SETTLE = 8,
    parameter integer SKID   = 8,         // power of two, >= 4
    parameter integer SLRD_LAT = 1        // 1: `slrd` drives the pin; 2: the top level re-times it once more
                                          // (aplay: a PLL clock leading IFCLK, for 48 MHz), so data and
                                          // the end of a burst are one cycle later
) (
    input  wire        clk,
    input  wire        clr,
    // configuration (change only while clr)
    input  wire        single_ep,
    input  wire [7:0]  chunk,             // packets per endpoint turn, minus 1
    // bus handshake
    input  wire        grant,
    input  wire        rel_req,
    output reg         released,
    // FX2 pins
    input  wire [7:0]  fd_in,
    input  wire        ef,
    output reg         sloe,
    output reg         slrd,
    output wire [1:0]  fifoadr,
    // byte stream out
    output wire        o_valid,
    output wire [7:0]  o_data,
    input  wire        o_ready,
    // status
    output reg  [31:0] bytes,
    output reg  [31:0] packets,
    output wire        ep_now              // 0 = EP2, 1 = EP6
);
    localparam integer SB = (SKID <= 4) ? 2 : (SKID <= 8) ? 3 : 4;
    localparam S_OFF = 3'd0, S_ADR = 3'd1, S_CHK = 3'd2, S_RD = 3'd3, S_DRN = 3'd4;

    reg [2:0]  st;
    reg [3:0]  sc;
    reg        ep;
    reg [9:0]  left;                      // bytes of the current packet not yet requested
    reg [7:0]  pk;                        // packets done in this endpoint turn
    reg [7:0]  fd_r;
    reg        v_r, ef_r, slrd_d1;
    reg [SB:0] credit;
    reg [1:0]  dc;

    assign fifoadr = {ep, 1'b0};
    assign ep_now  = ep;

    // skid buffer
    reg [7:0]  sk [0:SKID-1];
    reg [SB:0] swp, srp;
    wire       s_empty = (swp == srp);
    assign o_valid = !s_empty;
    assign o_data  = sk[srp[SB-1:0]];
    wire       pop = o_valid && o_ready;

    wire issue = (st == S_RD) && grant && !rel_req && (left != 10'd0) && (credit != 0);
    wire pend2 = (SLRD_LAT >= 2) ? slrd_d1 : 1'b0;    // a request still on its way to the pin
    wire idle_pins = !slrd && !pend2 && !v_r;

    always @(posedge clk) begin
        fd_r <= fd_in;
        slrd_d1 <= slrd && !clr;
        v_r  <= ((SLRD_LAT >= 2) ? slrd_d1 : slrd) && !clr;
        ef_r <= ef;
        if (clr) begin
            st <= S_OFF; sc <= 4'd0; ep <= 1'b0; left <= 10'd0; pk <= 8'd0;
            slrd <= 1'b0; sloe <= 1'b0; released <= 1'b1;
            swp <= 0; srp <= 0; credit <= SKID; bytes <= 32'd0; packets <= 32'd0; dc <= 2'd0;
        end else begin
            slrd <= issue;
            if (v_r) begin sk[swp[SB-1:0]] <= fd_r; swp <= swp + 1'b1; bytes <= bytes + 32'd1; end
            if (pop) srp <= srp + 1'b1;
            credit <= credit - (issue ? 1'b1 : 1'b0) + (pop ? 1'b1 : 1'b0);
            if (issue) left <= left - 10'd1;
            case (st)
            S_OFF: begin
                sloe <= 1'b0;
                if (grant && !rel_req) begin released <= 1'b0; st <= S_ADR; sc <= SETTLE; end
                else released <= 1'b1;
            end
            S_ADR: begin                  // FIFOADR (= ep) on the pins, wait SETTLE cycles
                if (sc != 4'd0) sc <= sc - 4'd1;
                if (sc <= SETTLE - 2) sloe <= 1'b1;
                if (rel_req) begin st <= S_DRN; dc <= 2'd0; end
                else if (sc == 4'd0) st <= (left != 10'd0) ? S_RD : S_CHK;
            end
            S_CHK: begin
                if (rel_req) begin st <= S_DRN; dc <= 2'd0; end
                else if (!ef_r) begin left <= 10'd512; st <= S_RD; end
            end
            S_RD: begin
                // a finished packet is accounted first, also under rel_req (S_ADR then releases): a
                // release at the packet end used to skip the count and the endpoint switch (found with
                // the status-IN arbiter in simulation)
                if (left == 10'd0) begin
                    if (idle_pins) begin                     // the last request has been sampled
                    // packet requested completely: next packet of this turn, or the other endpoint
                    packets <= packets + 32'd1;
                    if (pk == chunk) begin
                        pk <= 8'd0;
                        if (!single_ep) ep <= ~ep;
                    end else pk <= pk + 8'd1;
                    st <= S_ADR; sc <= SETTLE;
                    end
                end else if (rel_req) begin st <= S_DRN; dc <= 2'd0; end
            end
            default: begin                // S_DRN: bytes in flight land, then SLOE off, 2 more cycles
                if (idle_pins) begin
                    sloe <= 1'b0;
                    if (!sloe) dc <= dc + 2'd1;
                    if (dc == 2'd2) begin st <= S_OFF; released <= 1'b1; end
                end
            end
            endcase
        end
    end

    // synthesis translate_off
    initial begin st = S_OFF; slrd = 1'b0; sloe = 1'b0; released = 1'b1; v_r = 1'b0; slrd_d1 = 1'b0; swp = 0; srp = 0; ep = 1'b0; end
    always @(posedge clk) if (!clr && v_r && (swp - srp) == SKID) begin
        $display("ERROR fx2_out_rd %m: skid overflow at %0t", $time); $stop;
    end
    // synthesis translate_on
endmodule
