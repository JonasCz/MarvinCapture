// testsrc: test records for the stream format (docs/reference/stream-format.md#records).
// Record type 1 (on a stream of type 7): payload = u32 LE record counter, then (counter + i) & 0xff
// for i = 0, 1, ... (i counts the bytes after the counter).
//
// Payload length (register 07) = 4 * n bytes, n = 1..255; n = 0 gives 4 bytes (counter only).
// Rate (register 08): 0 = as fast as the FIFO takes them: the source waits for room, so it never
// drops (a throughput test); n = one record attempt every n microseconds (30 IFCLK each): a record
// that does not fit is dropped whole and counted by the FIFO, and its counter value is skipped, so
// the host sees the gap. Ticks that come while a record is still being written are merged (one
// attempt waits, further ones are not queued).
module testsrc #(parameter integer US = 30) (
    input  wire        clk,
    input  wire        clr,            // stream disabled or test source off
    input  wire [7:0]  tlen,
    input  wire [7:0]  trate,
    // producer port (rec_fifo)
    output wire        p_start,
    output wire [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [7:0]  p_data,
    output reg         p_commit,
    output wire        p_abort
);
    assign p_abort = 1'b0;

    wire [10:0] plen_now = (tlen == 8'd0) ? 11'd4 : {1'b0, tlen, 2'b00};

    reg [31:0] ctr;
    reg [10:0] plen;                // payload length: follows register 07 while idle
    assign p_len = {2'b00, plen} + 13'd2;
    reg [10:0] idx;                 // byte index within the record (0, 1 = header)
    reg        busy, pend;
    reg [4:0]  us;
    reg [7:0]  ucnt;

    // rate ticks
    wire tick = (trate != 8'd0) && (us == US - 1) && (ucnt + 8'd1 >= trate);
    always @(posedge clk) begin
        if (clr) begin
            us <= 5'd0; ucnt <= 8'd0;
        end else if (us == US - 1) begin
            us <= 5'd0;
            ucnt <= (ucnt + 8'd1 >= trate) ? 8'd0 : ucnt + 8'd1;
        end else
            us <= us + 5'd1;
    end

    wire [7:0] pat = ctr[7:0] + idx[7:0] - 8'd6;

    // attempt when timed (pend) or, at rate 0, when the FIFO has room; never in a write cycle
    wire want = (trate == 8'd0) ? p_ok : (pend || tick);
    assign p_start = !clr && !busy && !p_en && want;

    always @(posedge clk) begin
        p_en <= 1'b0; p_commit <= 1'b0;
        if (clr) begin
            ctr <= 32'd0; busy <= 1'b0; pend <= 1'b0; plen <= plen_now;
        end else begin
            if (tick) pend <= 1'b1;
            if (!busy && !p_start) plen <= plen_now;
            if (p_start) begin
                pend <= 1'b0;
                if (p_ok) begin busy <= 1'b1; idx <= 11'd0; end
                else ctr <= ctr + 32'd1;               // dropped: skip this counter value
            end else if (busy) begin
                p_en <= 1'b1;
                case (idx)
                11'd0:   p_data <= {4'h1, 1'b0, plen[10:8]};
                11'd1:   p_data <= plen[7:0];
                11'd2:   p_data <= ctr[7:0];
                11'd3:   p_data <= ctr[15:8];
                11'd4:   p_data <= ctr[23:16];
                11'd5:   p_data <= ctr[31:24];
                default: p_data <= pat;
                endcase
                idx <= idx + 11'd1;
                if (idx == plen + 11'd1) begin
                    p_commit <= 1'b1; busy <= 1'b0; ctr <= ctr + 32'd1;
                end
            end
        end
    end
endmodule
