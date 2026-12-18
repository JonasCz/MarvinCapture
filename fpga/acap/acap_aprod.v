// acap_aprod: audio blocks for acap (docs/handoff/acap-image.md section 2.2), IFCLK domain.
// Takes one stereo sample per AC-link frame from ac97_cap (toggle + holding registers, synchronised
// here) and writes record type 1 through a rec_fifo producer port:
//   u32 first sample index, u16 vt[15:0] at that frame (Gray code) + u16 0, u32 IFCLK time, N x (s16 L, s16 R),
//   u8 flags (b0 codec not ready, b1 invalid slot 3/4 seen), u8 invalid-sample count (sat 255).
// Block k holds samples k*N .. k*N+N-1 (the index counts every frame since the stream started); a
// block that does not fit is dropped whole (the FIFO counts it) and its samples skipped.
module acap_aprod (
    input  wire        clk,
    input  wire        clr,            // audio stream off
    input  wire [7:0]  nblk,           // samples per block (register; 0 is taken as 1)
    input  wire [31:0] uptime,
    // from ac97_cap (bitclk domain)
    input  wire        smp_tog,
    input  wire [15:0] smp_l,
    input  wire [15:0] smp_r,
    input  wire        smp_ok,
    input  wire        smp_rdy,
    input  wire [15:0] smp_vt,         // low 16 bits of vt, Gray code
    // record producer port
    output reg         p_start,
    output reg  [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [7:0]  p_data,
    output reg         p_commit
);
    reg [2:0] ts;
    always @(posedge clk) ts <= {ts[1:0], smp_tog};
    wire stb = ts[2] != ts[1];

    reg [7:0]  n;
    always @(posedge clk) if (clr) n <= (nblk == 8'd0) ? 8'd1 : nblk;
    wire [11:0] plen = 12'd14 + {2'b00, n, 2'b00};     // payload: 12 + 4N + 2

    // The ac97_cap holding registers are read directly: the header and the sample are written
    // within ~25 IFCLK of the toggle, while they are stable for >= 14 us.
    reg [31:0] idx, h_ts;
    wire [31:0] h_idx = idx;               // idx advances once the sample has been handled
    wire [31:0] h_vt = {16'd0, smp_vt};   // low 16 bits, Gray code: the host decodes and unwraps it
    wire [31:0] smp = {smp_r, smp_l};
    wire        s_ok = smp_ok, s_rdy = smp_rdy;
    reg [7:0]  k;                          // position in the block
    reg        pend, inblk, skip;
    reg [7:0]  nbad;
    reg        notrdy;
    reg [4:0]  bk;                         // byte index in the current step
    localparam A_IDLE = 3'd0, A_OK = 3'd1, A_HDR = 3'd2, A_SMP = 3'd3, A_TRL = 3'd4;
    reg [2:0]  st;

    reg [7:0] hb;
    always @(*) begin
        case (bk)
        5'd0:  hb = {4'h1, plen[11:8]};
        5'd1:  hb = plen[7:0];
        5'd2:  hb = h_idx[7:0];   5'd3:  hb = h_idx[15:8];  5'd4:  hb = h_idx[23:16]; 5'd5:  hb = h_idx[31:24];
        5'd6:  hb = h_vt[7:0];    5'd7:  hb = h_vt[15:8];   5'd8:  hb = h_vt[23:16];  5'd9:  hb = h_vt[31:24];
        5'd10: hb = h_ts[7:0];    5'd11: hb = h_ts[15:8];   5'd12: hb = h_ts[23:16];  default: hb = h_ts[31:24];
        endcase
    end
    wire [7:0] sb = (bk[1:0] == 2'd0) ? smp[7:0] : (bk[1:0] == 2'd1) ? smp[15:8] :
                    (bk[1:0] == 2'd2) ? smp[23:16] : smp[31:24];

    always @(posedge clk) begin
        p_start <= 1'b0; p_en <= 1'b0; p_commit <= 1'b0;
        if (clr) begin
            idx <= 32'd0; k <= 8'd0; pend <= 1'b0; inblk <= 1'b0; skip <= 1'b0; st <= A_IDLE;
        end else begin
            if (stb) begin
                // capture the sample (holding registers are stable for a frame after the toggle)
                pend <= 1'b1;
                if (k == 8'd0) h_ts <= uptime;
            end
            case (st)
            A_IDLE:
                if (pend && !stb) begin
                    pend <= 1'b0;
                    if (k != 8'd0) idx <= idx + 32'd1;
                    if (k == 8'd0) begin
                        nbad <= 8'd0; notrdy <= 1'b0;
                        p_start <= 1'b1; p_len <= {1'b0, plen} + 13'd2; st <= A_OK;
                    end else if (skip) begin
                        k <= (k == n - 8'd1) ? 8'd0 : k + 8'd1;
                        if (k == n - 8'd1) skip <= 1'b0;
                    end else begin
                        bk <= 5'd0; st <= A_SMP;
                    end
                end
            A_OK:
                if (p_ok) begin bk <= 5'd0; st <= A_HDR; end   // idx advances in A_SMP (header first)
                else begin
                    idx <= idx + 32'd1;
                    if (n == 8'd1) k <= 8'd0; else begin k <= 8'd1; skip <= 1'b1; end
                    st <= A_IDLE;
                end
            A_HDR: begin
                p_en <= 1'b1; p_data <= hb; bk <= bk + 5'd1;
                if (bk == 5'd13) begin bk <= 5'd0; st <= A_SMP; end
            end
            A_SMP: begin
                p_en <= 1'b1; p_data <= sb; bk <= bk + 5'd1;
                if (bk == 5'd0) begin
                    if (!s_ok && nbad != 8'hff) nbad <= nbad + 8'd1;
                    if (!s_rdy) notrdy <= 1'b1;
                end
                if (bk == 5'd3) begin
                    bk <= 5'd0;
                    if (k == 8'd0) idx <= idx + 32'd1;
                    if (k == n - 8'd1) begin k <= 8'd0; st <= A_TRL; end
                    else begin k <= k + 8'd1; st <= A_IDLE; end
                end
            end
            A_TRL: begin
                p_en <= 1'b1; bk <= bk + 5'd1;
                p_data <= (bk == 5'd0) ? {6'd0, nbad != 8'd0, notrdy} : nbad;
                if (bk == 5'd1) begin p_commit <= 1'b1; st <= A_IDLE; end
            end
            default: st <= A_IDLE;
            endcase
        end
    end
    // synthesis translate_off
    initial ts = 3'd0;
    // synthesis translate_on
endmodule
