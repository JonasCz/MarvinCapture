// rec_fifo: byte FIFO in M4K with whole-record commit (docs/reference/stream-format.md#records).
//
// Producer: pulse wr_start with wr_len = the whole record in bytes (2-byte header + payload). If
// there is room for all of it (wr_ok, combinational, = wr_len <= free, where free counts committed
// bytes only: so look at wr_ok only after the previous record's commit has been applied) the record is opened,
// otherwise it is dropped and `drop` pulses (the producer must then skip the record). Write the
// bytes with wr_en/wr_data (one per cycle at most), then pulse wr_commit (may coincide with the last
// wr_en) or wr_abort. Only committed bytes become visible to the reader, one cycle after the commit.
// A producer that writes more bytes than it reserved is a design error (flagged in simulation).
//
// Reader: rd_avail = committed bytes not yet read; rd_q = the byte at the head (show-ahead: the
// RAM address is the next read pointer, so after rd_pop rd_q is the next byte in the next cycle).
// rd_q is valid when rd_avail > 0. clr empties the FIFO and cancels an open record.
//
// Depth 2^AW bytes (AW = 9: one M4K as 512 x 8; AW = 10: two M4K).
//
// PATCH = 1 (acap): the producer writes the open record in any order: each byte goes to the record's
// start + wr_off, and wr_commit takes the record's real length wr_clen (header included, <= wr_len).
// So a record's length and header can be written last ("length at commit"), and parts of fixed size
// can be filled out of order. wr_len only checks for room (an upper bound). With PATCH = 0 wr_off and
// wr_clen are ignored (sequential writes, the length is what was written).
module rec_fifo #(parameter AW = 9, parameter PATCH = 0) (
    input  wire          clk,
    input  wire          clr,
    // producer
    input  wire          wr_start,
    input  wire [12:0]   wr_len,
    output wire          wr_ok,
    input  wire          wr_en,
    input  wire [7:0]    wr_data,
    input  wire [12:0]   wr_off,        // PATCH: offset of this byte in the open record
    input  wire [12:0]   wr_clen,       // PATCH: the record's length, with wr_commit
    input  wire          wr_commit,
    input  wire          wr_abort,
    output reg           drop,
    output reg           open,
    // reader
    output wire [AW:0]   rd_avail,
    input  wire          rd_pop,
    output reg  [7:0]    rd_q
);
    localparam integer DEPTH = 1 << AW;

    reg [7:0]  mem [0:DEPTH-1];
    reg [AW:0] wp, cp, cpv, rp;

    wire [AW:0]   used  = wp - rp;                       // includes the open record
    wire [AW:0]   usedc = cp - rp;                       // committed only (a start abandons an open record)
    wire [AW+1:0] free  = DEPTH - {1'b0, usedc};
    assign wr_ok = wr_len <= free;

    wire        we     = wr_en && open && !clr;
    wire [AW:0] wp_nx  = wp + (we ? 1'b1 : 1'b0);
    wire [AW:0] rp_nx  = rp + (rd_pop ? 1'b1 : 1'b0);

    assign rd_avail = cpv - rp;

    wire [AW:0] waddr = (PATCH != 0) ? cp + wr_off[AW:0] : wp;   // cp = start of the open record
    always @(posedge clk) begin
        if (we) mem[waddr[AW-1:0]] <= wr_data;
        rd_q <= mem[rp_nx[AW-1:0]];
    end

    always @(posedge clk) begin
        drop <= 1'b0;
        if (clr) begin
            wp <= 0; cp <= 0; cpv <= 0; rp <= 0; open <= 1'b0;
        end else begin
            cpv <= cp;
            rp  <= rp_nx;
            if (wr_start) begin
                wp <= cp;                       // a start while open abandons the open record
                if (wr_ok) open <= 1'b1;
                else begin open <= 1'b0; drop <= 1'b1; end
            end else if (wr_abort) begin
                wp <= cp; open <= 1'b0;
            end else begin
                wp <= wp_nx;
                if (wr_commit && open) begin cp <= (PATCH != 0) ? cp + wr_clen[AW:0] : wp_nx; open <= 1'b0; end
            end
        end
    end

    // synthesis translate_off
    reg [12:0] rlen;
    always @(posedge clk) if (wr_start) rlen <= wr_len;
    always @(posedge clk) begin
        if (!clr && rd_pop && rd_avail == 0) begin
            $display("ERROR rec_fifo %m: pop from an empty FIFO at %0t", $time); $stop;
        end
        if (PATCH != 0 && !clr && we && wr_off >= rlen) begin
            $display("ERROR rec_fifo %m: write at offset %0d beyond the reserved %0d at %0t", wr_off, rlen, $time); $stop;
        end
        if (PATCH != 0 && !clr && wr_commit && open && wr_clen > rlen) begin
            $display("ERROR rec_fifo %m: commit length %0d beyond the reserved %0d at %0t", wr_clen, rlen, $time); $stop;
        end
        if (PATCH == 0 && !clr && we && used == DEPTH) begin
            $display("ERROR rec_fifo %m: write into a full FIFO (record longer than reserved) at %0t", $time); $stop;
        end
        if (!clr && wr_start && wr_en) begin
            $display("ERROR rec_fifo %m: wr_en in the wr_start cycle at %0t", $time); $stop;
        end
    end
    // synthesis translate_on
endmodule
