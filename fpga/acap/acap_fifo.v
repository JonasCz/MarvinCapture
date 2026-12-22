// acap_fifo: the video record FIFO of acap / araw (docs/reference/fpga-acap.md#data-path).
// BIG = 1 (acap): 4096 + 1024 + 512 = 5632 bytes (11 M4K); BIG = 0 (araw): 4096 bytes (8 M4K).
//
// Writes are sequential, the header goes in last: the producer leaves its bytes free (it writes 9 dummy
// bytes), writes the rest, pulses `rew` (the end is remembered, the write pointer returns to the record's
// start; the bytes stay invisible), writes the header and pulses `commit` with its last byte: the record
// (clen bytes) becomes visible and the next one starts behind it. A `rew` without a commit restarts the
// open record (late cut). There is no protection against writing past the free space: the producer
// compares `cnt` (committed bytes not read yet) with the size.
//
// Reader: q = the byte at the head (show-ahead: valid the cycle after `pop`), avail = committed bytes
// not read yet, one cycle behind cnt so that a byte counted in it is readable.
module acap_fifo #(
    parameter integer BIG = 1
) (
    input  wire        clk,
    input  wire        clr,
    // producer
    input  wire        we,
    input  wire [7:0]  wd,
    input  wire        rew,            // never with we
    input  wire        commit,
    input  wire [11:0] clen,
    output reg  [12:0] cnt,
    // reader
    input  wire        pop,
    output wire [7:0]  q,
    output reg  [12:0] avail
);
    localparam [12:0] TOP = BIG != 0 ? 13'd5631 : 13'd4095;
    reg  [12:0] wp, ep, cp, rp;        // write, end of the record, start of the open record, read
    wire [12:0] wn = wp == TOP ? 13'd0 : wp + 13'd1;
    wire [12:0] rn = !pop ? rp : rp == TOP ? 13'd0 : rp + 13'd1;

    reg [7:0] m0 [0:4095];
    reg [7:0] q0;
    always @(posedge clk) begin
        if (we && !wp[12]) m0[wp[11:0]] <= wd;
        q0 <= m0[rn[11:0]];
    end
    generate if (BIG != 0) begin : g_big   // 4096-5119, 5120-5631
        reg [7:0] m1 [0:1023];
        reg [7:0] m2 [0:511];
        reg [7:0] q1, q2;
        reg [1:0] s;
        always @(posedge clk) begin
            if (we && wp[12] && !wp[10]) m1[wp[9:0]] <= wd;
            if (we && wp[12] &&  wp[10]) m2[wp[8:0]] <= wd;
            q1 <= m1[rn[9:0]];
            q2 <= m2[rn[8:0]];
            s  <= {rn[12], rn[10]};
        end
        assign q = !s[1] ? q0 : s[0] ? q2 : q1;
    end else begin : g_4k
        assign q = q0;
    end endgenerate

    always @(posedge clk)
        if (clr) begin
            wp <= 13'd0; ep <= 13'd0; cp <= 13'd0; rp <= 13'd0; cnt <= 13'd0; avail <= 13'd0;
        end else begin
            rp    <= rn;
            cnt   <= cnt + (commit ? {1'b0, clen} : 13'd0) - {12'd0, pop};
            avail <= cnt - {12'd0, pop};
            if (rew) begin ep <= wp; wp <= cp; end
            else if (commit) begin cp <= ep; wp <= ep; end
            else if (we) wp <= wn;
        end

    // synthesis translate_off
    reg [12:0] open;                   // bytes written into the open record so far (its high-water mark)
    always @(posedge clk) begin
        if (clr || commit) open <= 13'd0;
        else if (we && open <= TOP) open <= open + 13'd1;
        else if (rew) open <= 13'd0;
        if (!clr && we && cnt + open > TOP)
            begin $display("ERROR acap_fifo: write into a full FIFO at %0t", $time); $stop; end
        if (!clr && pop && avail == 13'd0)
            begin $display("ERROR acap_fifo: pop from an empty FIFO at %0t", $time); $stop; end
        // the length committed = the bytes between the record's start and its end (marked by rew), and the
        // header written after rew is 9 bytes: a wrong length would misalign every later record
        if (!clr && commit && ({19'd0, clen} != (ep >= cp ? ep - cp : ep + TOP + 1 - cp) || open != 13'd8 || !we))
            begin $display("ERROR acap_fifo: commit of %0d bytes, %0d written, header %0d, at %0t", clen,
                           ep >= cp ? ep - cp : ep + TOP + 1 - cp, open + 1, $time); $stop; end
        if (!clr && we && rew)
            begin $display("ERROR acap_fifo: rew with we at %0t", $time); $stop; end
    end
    // synthesis translate_on
endmodule
