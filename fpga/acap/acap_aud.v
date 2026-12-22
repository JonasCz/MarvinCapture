// acap_aud: the audio FIFO, one M4K (512 x 8) = 8 finished 64-byte packets
// (docs/reference/fpga-acap.md#audio-packets): 71, status, u16 LE index of the first sample, 15 stereo
// samples (s16 LE L, R). The FX2's CPU (or the host, direct route) gets them as they are.
//
// One sample counter, reset with the stream: sidx = the index the next sample will get, lost samples
// included. A packet is only started if a whole one fits; otherwise samples are dropped until one does
// (status b2 LOST in the next packet; its index shows the exact gap).
//
// Status: b0 codec not ready (at the first sample), b1 a sample had an invalid slot, b2 LOST. The header
// goes out with the first sample, so b1 covers the samples since the previous packet's header.
module acap_aud (
    input  wire        clk,
    input  wire        clr,
    input  wire        smp_tog,        // toggles per sample; the smp_* are stable for > 16 clocks after it
    input  wire [15:0] smp_l,
    input  wire [15:0] smp_r,
    input  wire        smp_ok,         // both slots valid
    input  wire        smp_rdy,        // codec ready
    output reg  [15:0] sidx,
    // reader: a_q = the byte at the head (show-ahead), the next one the cycle after a_pop
    output wire        a_rdy,          // at least one whole packet waits
    input  wire        a_pop,
    output reg  [7:0]  a_q
);
    reg [7:0] m [0:511];
    reg [2:0] ts;
    wire      stb = ts[2] != ts[1];
    reg [9:0] wp, rp;
    reg       run, hd, lost, bad;
    wire [3:0] used = wp[9:6] - rp[9:6];     // whole packets
    wire       bnd  = wp[5:0] == 6'd0;
    assign a_rdy = used != 4'd0;
    wire [9:0] rn = rp + {9'd0, a_pop};

    reg [7:0] d;
    always @(*) case ({hd, wp[1:0]})
        3'b100:  d = 8'h71;
        3'b101:  d = {5'd0, lost, bad, !smp_rdy};
        3'b110:  d = sidx[7:0];
        3'b111:  d = sidx[15:8];
        3'b000:  d = smp_l[7:0];
        3'b001:  d = smp_l[15:8];
        3'b010:  d = smp_r[7:0];
        default: d = smp_r[15:8];
    endcase

    always @(posedge clk) begin
        if (run) m[wp[8:0]] <= d;
        a_q <= m[rn[8:0]];
        ts  <= {ts[1:0], smp_tog};
        if (clr) begin
            wp <= 10'd0; rp <= 10'd0; run <= 1'b0; hd <= 1'b0; sidx <= 16'd0; lost <= 1'b0; bad <= 1'b0;
        end else begin
            rp <= rn;
            if (stb) begin
                if (bnd && used[3]) begin lost <= 1'b1; sidx <= sidx + 16'd1; end
                else begin run <= 1'b1; hd <= bnd; end
            end else if (run) begin
                wp <= wp + 10'd1;
                if (wp[1:0] == 2'd3) begin
                    if (hd) begin hd <= 1'b0; lost <= 1'b0; bad <= 1'b0; end
                    else begin run <= 1'b0; sidx <= sidx + 16'd1; end
                end
            end
            if (stb && !smp_ok) bad <= 1'b1;
        end
    end
    // synthesis translate_off
    integer i;
    initial begin ts = 3'd0; a_q = 8'h00; for (i = 0; i < 512; i = i + 1) m[i] = 8'h00; end
    // synthesis translate_on
endmodule
