// acap_coder: the compressor insertion point of acap (docs/handoff/acap-image.md section 6).
// A record filter between the video producer (acap_vprod) and stream 1's rec_fifo: both sides are
// the rec_fifo producer port. This is the bypass (CODER_ID 0): wires. A coder keeps the same ports:
//   - u_* from the producer: start/len (an upper bound: the raw size), en/data, commit/abort;
//     s_seg/s_idx/s_last describe the record being started (a line segment and its place) and
//     raw/test the mode; segment boundaries reset the coder state;
//   - d_* to the FIFO; d_ok answers d_start combinationally (rec_fifo wr_ok) and must be passed
//     back as u_ok for the same start (the producer reserves whole lines with the first start).
//   - A coded record (type 5) needs its length before its bytes: stage a segment (ping-pong, about
//     one M4K per segment) and write it after the producer's commit; fall back to the raw record
//     (type 1 unchanged) when coding doesn't pay (bounded worst case).
module acap_coder #(parameter [7:0] CODER_ID = 8'd0) (
    input  wire        clk,
    input  wire        clr,
    input  wire        raw,
    input  wire        test,
    input  wire        u_start,
    input  wire [12:0] u_len,
    output wire        u_ok,
    input  wire        u_en,
    input  wire [7:0]  u_data,
    input  wire        u_commit,
    input  wire        u_abort,
    input  wire        s_seg,
    input  wire [3:0]  s_idx,
    input  wire        s_last,
    output wire        d_start,
    output wire [12:0] d_len,
    input  wire        d_ok,
    output wire        d_en,
    output wire [7:0]  d_data,
    output wire        d_commit,
    output wire        d_abort,
    output wire [7:0]  id
);
    assign d_start = u_start;  assign d_len = u_len;   assign u_ok = d_ok;
    assign d_en = u_en;        assign d_data = u_data; assign d_commit = u_commit; assign d_abort = u_abort;
    assign id = CODER_ID;
endmodule
