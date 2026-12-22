// dvout_it: the isochronous transmit (IT) engine of the dvout image (phase 3, design id 5).
// Spec: docs/reference/fpga-dv.md#dvout-data-path, #underruns-and-debt. One IFCLK domain (IFCLK = the FW3226's PCLK).
//
//   FX2 EP2/EP6 OUT (alt 2) -> fx2_out_rd -> rec_out (0xA5, seq8, len/tag) -> writer -> ring (M4K)
//   the FW3226's IT DMA reads descriptor block k (region 0, 0x1000 + 64 k, synthesized here from the
//   block table) and the packet (region 3: the ring), and writes block k's status (region 0, 0x102c +
//   64 k) -> with event ack_complete (0x11) the ring space up to block k's end is freed (any other event
//   code frees nothing and is counted, reg 71).
//
// OUT records: tag 1 = one iso packet (CIP + data, a multiple of 4 bytes, 0..1024; flags = the DBC an
// empty packet after it would carry), tag 2 = the underrun template (8 bytes), others read and dropped.
//
// Ring: 2^RING_AW quadlets; positions have one bit more (the lap), the ring index is the low RING_AW
// bits and the data address in region 3 is the index (0x000-0xfff for 4 KB). Per packet: a header
// quadlet {b31 wrap marker, b23:16 flags, b8:0 quadlets} and the data. A packet never crosses the
// ring's end: the writer puts a wrap marker there and starts the next lap at index 0.
//
// Blocks: K = 16 descriptor blocks, assigned in order at the FW3226's first read of the next block
// (`asg`): the next packet in the ring (data or a host empty packet), or an underrun block (an empty
// packet from the template, or zero-length). The block table (one M4K) keeps each block's choice:
// {data, quadlets, position}: the packet's data for a data block, the ring position after everything
// taken so far (the block's end) for an underrun block. The first read is answered through a bypass.
// Debt: an underrun while playing adds one; while it is above 0 the next host empty packet at the
// head is dropped, so the host's packets go out on the cycles it planned.
//
// SAFETY: nothing here drives a PCI pad; syn_data only feeds the target's read-data register
// (pci_target IT_SRC). FX2 side: SLRD / SLOE / FIFOADR as fx2_out_rd (reader held in reset while
// the engine is off or FX2 PA3 is high); FD is an input.
module dvout_it #(
    parameter [31:0]  TGT_BASE = 32'h0100_0000,
    parameter integer RING_AW  = 10             // 2^10 quadlets = 4 KB (8 M4K)
) (
    input  wire        clk,
    input  wire        rst,
    input  wire        pa3_blk,                 // FX2 PA3 interlock (synchronised): 1 = everything held in reset
    // FX2 OUT
    input  wire [7:0]  fd_in,
    input  wire        ef,                      // empty flag of the FIFOADR-selected FIFO, 1 = empty
    output wire        slrd,
    output wire        sloe,
    output wire [1:0]  fifoadr,
    // PCI target (pci_target IT_SRC)
    input  wire [15:2] syn_addr,
    input  wire [1:0]  syn_rgn,
    input  wire        tgt_active,
    input  wire        rd_start,                // the target starts driving read data (claimed read, T_RD1)
    output reg  [31:0] syn_data,
    input  wire        wb_we,                   // an IT status writeback (region 0 >= 0x1000), data ad_i
    input  wire [31:0] ad_i,
    output wire        wb_fwd,                  // reg 60 b4: writebacks as events (debug)
    output wire        it_on,                   // reg 60 b0 (dv_core ev_lossy)
    // registers 60-81 (dv_core x window)
    input  wire        x_wr,
    input  wire [7:0]  x_addr,
    input  wire [7:0]  x_wdata,
    input  wire [7:0]  x_ptr,
    output reg  [7:0]  x_rd
);
    localparam integer RQ = 1 << RING_AW;
    localparam integer PW = RING_AW + 1;        // position width (index + lap)
    // ------------------------------------------------------------------ registers 60-63
    reg [7:0] ctl, chunk, ich, ispd;
    wire on      = ctl[0];
    wire repay   = ctl[1];
    wire zl      = ctl[2];
    // ctl[3]: reserved (free on fetch of block k + 2: not built, LE budget)
    assign wb_fwd = ctl[4];
    assign it_on = on;
    wire clr = rst || !on || pa3_blk;
    always @(posedge clk)
        if (rst) begin ctl <= 8'd0; chunk <= 8'h1f; ich <= 8'h7f; ispd <= 8'd0; end
        else if (x_wr) case (x_addr)
        8'h60: ctl <= x_wdata;
        8'h61: chunk <= x_wdata;
        8'h62: ich <= x_wdata;
        8'h63: ispd <= x_wdata;
        default: ;
        endcase

    // ------------------------------------------------------------------ OUT reader + record parser
    wire       o_valid, o_ready; wire [7:0] o_data;
    fx2_out_rd #(.SLRD_LAT(1), .SKID(4)) u_rd (
        .clk(clk), .clr(clr), .single_ep(ctl[5]), .chunk(chunk),
        .grant(1'b1), .rel_req(1'b0), .released(),
        .fd_in(fd_in), .ef(ef), .sloe(sloe), .slrd(slrd), .fifoadr(fifoadr),
        .o_valid(o_valid), .o_data(o_data), .o_ready(o_ready),
        .bytes(), .packets(), .ep_now());

    wire        go;                             // the writer takes headers / bytes now
    wire        rin_ready;
    wire        hdr_stb, r_valid, r_last, perr;
    wire [7:0]  hdr_flags, r_data, seq_exp;
    wire [3:0]  hdr_tag;
    wire [11:0] hdr_len;
    wire [1:0]  perr_code;
    wire [31:0] rec_count;
    reg         r_ready;
    rec_out #(.MAGIC(8'ha5)) u_rec (
        .clk(clk), .clr(clr), .in_valid(o_valid && go), .in_data(o_data), .in_ready(rin_ready),
        .hdr_stb(hdr_stb), .hdr_flags(hdr_flags), .hdr_tag(hdr_tag), .hdr_len(hdr_len),
        .o_valid(r_valid), .o_data(r_data), .o_last(r_last), .o_ready(r_ready),
        .err(perr), .err_code(perr_code), .seq_exp(seq_exp), .rec_count(rec_count));
    assign o_ready = rin_ready && go;

    // ------------------------------------------------------------------ ring
    // written byte by byte (byte enables: wire byte 0 of a quadlet in bits 7:0), headers whole
    wire [31:0] ring_q;
    wire        ring_we;
    wire [31:0] ring_wd;
    wire [3:0]  ring_be;
    wire [RING_AW-1:0] ring_ra;

    // ------------------------------------------------------------------ writer
    localparam W_IDLE = 3'd0, W_WAIT = 3'd1, W_MARK = 3'd2, W_HDR = 3'd3, W_DATA = 3'd4, W_TMPL = 3'd5, W_SKIP = 3'd6;
    reg  [2:0]  wst;
    reg  [PW-1:0] wpos, wpc;                    // write position, committed position
    reg  [PW-1:0] rp;                           // freed up to (the end of the last freed block)
    reg  [8:0]  w_nq;
    reg  [7:0]  w_flags;
    reg         w_wrap;
    reg  [PW-1:0] w_need;
    reg  [1:0]  w_bc;
    reg         tmpl_ok, err3;
    reg  [2:0]  tb;
    wire        w_commit;
    wire [PW-1:0] used = wpc - rp;
    wire [PW-1:0] freeq = RQ - used;
    assign go = err3 || wst == W_IDLE || wst == W_DATA || wst == W_TMPL || wst == W_SKIP;
    wire [PW-1:0] w_nq1 = {{(PW-9){1'b0}}, hdr_len[10:2]} + 1'b1;     // header + data quadlets
    wire [PW-1:0] w_end = {1'b0, wpos[RING_AW-1:0]} + w_nq1;           // > RQ: does not fit before the end
    wire [PW-1:0] w_tail = RQ - {1'b0, wpos[RING_AW-1:0]};              // quadlets left before the end
    reg  [7:0] last_flags;
    reg        playing;
    // counters (cleared with the engine)
    reg [15:0] n_data, n_under;
    reg [7:0]  n_skip;
    reg [7:0]  n_empty, debt, n_bad, n_odd;
    reg [15:0] first_wb;                        // the first data block's timeStamp
    reg        first_seen, overrun;
    assign w_commit = (wst == W_HDR && w_nq == 9'd0) || (wst == W_DATA && r_valid && w_bc == 2'd3 && r_last);

    wire        assign_now;                     // the block table's write port is busy (blocks below)
    always @(*) begin
        r_ready = err3 || wst == W_DATA || (wst == W_TMPL && !assign_now) || wst == W_SKIP;
    end
    assign ring_we = (wst == W_MARK) || (wst == W_HDR) || (wst == W_DATA && r_valid);
    assign ring_wd = (wst == W_MARK) ? 32'h8000_0000 : (wst == W_HDR) ? {8'd0, w_flags, 7'd0, w_nq} : {4{r_data}};
    assign ring_be = (wst == W_DATA) ? (4'b0001 << w_bc) : 4'b1111;
    dvout_ram #(.AW(RING_AW)) u_ring (.clk(clk), .we(ring_we && !clr), .wa(wpos[RING_AW-1:0]), .wd(ring_wd),
        .be(ring_be), .ra(ring_ra), .q(ring_q));

    always @(posedge clk) begin
        if (clr) begin
            wst <= W_IDLE; wpos <= 0; wpc <= 0; err3 <= 1'b0; tmpl_ok <= 1'b0;
        end else begin
            case (wst)
            W_IDLE: if (hdr_stb && !err3) begin
                w_flags <= hdr_flags;
                w_nq <= hdr_len[10:2];
                if (hdr_tag == 4'd1) begin
                    if (hdr_len[1:0] != 2'd0 || hdr_len > 12'd1024) err3 <= 1'b1;
                    else begin
                        w_wrap <= w_end > RQ;
                        w_need <= (w_end > RQ) ? w_tail + w_nq1 : w_nq1;
                        wst <= W_WAIT;
                    end
                end else if (hdr_tag == 4'd2) begin
                    if (hdr_len != 12'd8) err3 <= 1'b1;
                    else begin wst <= W_TMPL; tb <= 3'd0; end
                end else if (hdr_len != 12'd0) wst <= W_SKIP;
            end
            W_WAIT: if (freeq >= w_need) wst <= w_wrap ? W_MARK : W_HDR;
            W_MARK: begin
                wpos <= {wpos[PW-1] ^ 1'b1, {RING_AW{1'b0}}}; wst <= W_HDR;
            end
            W_HDR: begin
                wpos <= wpos + 1'b1; w_bc <= 2'd0;
                if (w_nq == 9'd0) begin wpc <= wpos + 1'b1; wst <= W_IDLE; end
                else wst <= W_DATA;
            end
            W_DATA: if (r_valid) begin
                w_bc <= w_bc + 2'd1;
                if (w_bc == 2'd3) begin
                    wpos <= wpos + 1'b1;
                    if (r_last) begin wpc <= wpos + 1'b1; wst <= W_IDLE; end
                end
            end
            W_TMPL: if (r_valid && r_ready) begin
                tb <= tb + 3'd1;                // the byte goes into the block table's words 16-17
                if (r_last) begin tmpl_ok <= 1'b1; wst <= W_IDLE; end
            end
            default: if (r_valid && r_last) wst <= W_IDLE;   // W_SKIP
            endcase
        end
    end

    // ------------------------------------------------------------------ head of the ring
    reg  [PW-1:0] ap;                           // position of the next header to take
    reg         hv, hf_cap;
    reg  [8:0]  h_nq;
    reg  [7:0]  h_flags;
    wire        r3_rd = tgt_active && syn_rgn == 2'd3;
    // a packet (or a wrap marker) is pending when the head is behind the committed position. Derived
    // from the positions (PW bits, the ring holds < 2^PW quadlets), not counted: an 8-bit packet
    // counter wrapped with 341 empty packets in the ring (review B1)
    wire        pend_any = ap != wpc;
    wire        hf_go = !r3_rd && !hv && !hf_cap && pend_any;   // one read in flight (a marker moves ap)
    assign ring_ra = r3_rd ? syn_addr[RING_AW+1:2] : ap[RING_AW-1:0];   // registered in the M4K
    always @(posedge clk) hf_cap <= hf_go && !clr;

    // ------------------------------------------------------------------ blocks
    wire [31:0] tbl_q32;
    wire [PW+9:0] tbl_q = tbl_q32[PW+9:0];

    wire        in_it = syn_rgn == 2'd0 && syn_addr[15:10] == 6'b000100;   // 0x1000-0x13ff
    wire [3:0]  blk = syn_addr[9:6];
    wire [3:0]  qi = syn_addr[5:2];             // quadlet within the block
    reg  [3:0]  asg, done;
    reg  [4:0]  infl;                           // blocks assigned and not yet freed
    assign      assign_now = rd_start && in_it && blk == asg && !clr;
    wire        h_take = hv;                    // the block takes the head packet
    wire [PW-1:0] ap1 = ap + 1'b1;
    wire [PW+9:0] e_new = h_take ? {1'b1, h_nq, ap1} : {1'b0, 9'd0, ap};
    wire [PW+9:0] e = assign_now ? e_new : tbl_q;
    wire        e_data = e[PW+9];
    wire [8:0]  e_nq = e[PW+8:PW];
    wire [PW-1:0] e_off = e[PW-1:0];
    wire [PW-1:0] e_end = e_data ? e_off + {{(PW-9){1'b0}}, e_nq} : e_off;
    // underrun: CIP-only from the template, or zero-length (reg 60 b2, and always before a template
    // arrived: never send a CIP of zeros)
    wire [15:0] e_len = e_data ? {5'd0, e_nq, 2'b00} : ((zl || !tmpl_ok) ? 16'd0 : 16'd8);
    // words 0-15: the blocks {data, quadlets, position}; 16-17: the underrun template (PCI order)
    wire        tmpl_rd = syn_rgn == 2'd3 && syn_addr[15];
    wire        tbl_we = assign_now || (wst == W_TMPL && r_valid && r_ready && !clr);
    wire [4:0]  tbl_wa = assign_now ? {1'b0, asg} : {4'b1000, tb[2]};
    wire [31:0] tbl_wd = assign_now ? {{(22-PW){1'b0}}, e_new} : {4{r_data}};
    wire [3:0]  tbl_be = assign_now ? 4'b1111 : (4'b0001 << tb[1:0]);
    dvout_ram #(.AW(5)) u_tbl (.clk(clk), .we(tbl_we), .wa(tbl_wa), .wd(tbl_wd), .be(tbl_be),
        .ra(tmpl_rd ? {4'b1000, syn_addr[2]} : {1'b0, syn_addr[9:6]}), .q(tbl_q32));
    wire        skip_now = hv && h_nq <= 9'd2 && repay && debt != 8'd0 && !assign_now;

    wire [3:0] wb_n = blk - done;               // blocks freed by this writeback, minus one
    wire       wb_ok = {1'b0, wb_n} < infl;
    // a status writeback: offset 0x2c of a block (xferStatus | timeStamp). Only ack_complete (0x11)
    // frees and advances `done`: anything else is counted (71) and the block stays (a packet the
    // FW3226 retries at the skipAddress must still find its bytes; review S3). Writes elsewhere at
    // region 0 >= 0x1000 (other offsets, 0x1400-0xffff) are swallowed by the target: counted in 7e.
    wire       wb_at   = wb_we && in_it && qi == 4'd11;
    wire       wb_good = wb_at && ad_i[20:16] == 5'h11;

    always @(posedge clk) begin
        if (clr) begin
            ap <= 0; hv <= 1'b0; rp <= 0; asg <= 4'd0; done <= 4'd0; infl <= 5'd0;
            n_data <= 16'd0; n_empty <= 8'd0; n_under <= 16'd0; n_skip <= 8'd0;
            debt <= 8'd0; n_bad <= 8'd0; n_odd <= 8'd0; first_wb <= 16'd0;
            first_seen <= 1'b0; overrun <= 1'b0; playing <= 1'b0; last_flags <= 8'd0;
        end else begin
            // the head: fetch, wrap markers
            if (hf_cap) begin
                if (ring_q[31]) ap <= {ap[PW-1] ^ 1'b1, {RING_AW{1'b0}}};
                else begin hv <= 1'b1; h_nq <= ring_q[8:0]; h_flags <= ring_q[23:16]; end
            end
            // the template's own DBC until a packet has been taken (wire byte 3)
            if (wst == W_TMPL && r_valid && r_ready && tb == 3'd3 && !playing) last_flags <= r_data;
            if (skip_now) begin
                ap <= ap1 + {{(PW-9){1'b0}}, h_nq}; hv <= 1'b0;
                debt <= debt - 8'd1; n_skip <= n_skip + 8'd1;
            end
            if (rd_start && in_it && !clr && !assign_now) begin
                // a re-read of a block in flight is normal; anything else is counted
                if (!({1'b0, blk - done} < infl) && n_odd != 8'hff) n_odd <= n_odd + 8'd1;
            end
            if (assign_now) begin
                asg <= asg + 4'd1;
                if (infl == 5'd16) overrun <= 1'b1;
                if (h_take) begin
                    ap <= ap1 + {{(PW-9){1'b0}}, h_nq}; hv <= 1'b0; playing <= 1'b1; last_flags <= h_flags;
                    if (h_nq > 9'd2) n_data <= n_data + 16'd1;
                end else if (playing) begin
                    n_under <= n_under + 16'd1;
                    if (debt != 8'hff) debt <= debt + 8'd1;
                end
                if (infl != 5'd31) infl <= infl + 5'd1;   // saturates (no writebacks at all: S6)
            end else if (wb_good && wb_ok)
                infl <= infl - {1'b0, wb_n} - 5'd1;
            // status writebacks: free up to the block's end (blocks complete in order)
            if (wb_at && !wb_good && n_bad != 8'hff) n_bad <= n_bad + 8'd1;
            if (wb_good) begin
                if (!wb_ok) begin if (n_odd != 8'hff) n_odd <= n_odd + 8'd1; end
                else begin
                    rp <= e_end; done <= blk + 4'd1;
                    if (e_data && !first_seen) begin first_seen <= 1'b1; first_wb <= ad_i[15:0]; end
                end
            end
            if (wb_we && !wb_at && n_odd != 8'hff) n_odd <= n_odd + 8'd1;
        end
    end

    // ------------------------------------------------------------------ read data (region 0 / 3)
    wire [31:0] blk_addr  = TGT_BASE + 32'h1000 + {22'd0, blk, 6'd0};
    wire [3:0]  blk1 = blk + 4'd1;
    wire [31:0] next_addr = TGT_BASE + 32'h1000 + {22'd0, blk1, 6'd0};

    always @(*) begin
        if (syn_rgn == 2'd3)
            syn_data = syn_addr[15] ? (syn_addr[2] ? tbl_q32 : {last_flags, tbl_q32[23:0]}) : ring_q;
        else if (!in_it) syn_data = 32'd0;
        else case (qi)
        4'd0:  syn_data = 32'h0200_0008;                                     // OUTPUT_MORE_IMMEDIATE, 8
        4'd2:  syn_data = blk_addr | 32'd3;                                  // skipAddress: this block
        4'd4:  syn_data = {13'd0, ispd[2:0], ich[7:6], ich[5:0], 4'ha, ispd[7:4]};
        4'd5:  syn_data = {e_len, 16'd0};                                    // dataLength
        4'd8:  syn_data = 32'h180c_0000 | {16'd0, e_len};                    // OUTPUT_LAST, s, b = 3
        4'd9:  syn_data = TGT_BASE | 32'h0003_0000 | (e_data ? {{(30-RING_AW){1'b0}}, e_off[RING_AW-1:0], 2'b00} : 32'h0000_8000);
        4'd10: syn_data = next_addr | 32'd3;                                 // branch, Z = 3
        default: syn_data = 32'd0;
        endcase
    end

    // ------------------------------------------------------------------ register reads
    wire [1:0]  ecode = err3 ? 2'd3 : perr_code;
    wire [15:0] freeq16 = freeq;
    always @(*) begin
        case (x_ptr)
        8'h60: x_rd = ctl;
        8'h64: x_rd = {overrun, tmpl_ok, pend_any, playing, ecode, perr || err3, on};
        8'h65: x_rd = {done, asg};
        8'h66: x_rd = freeq16[7:0];   8'h67: x_rd = freeq16[15:8];
        8'h68: x_rd = n_data[7:0];    8'h69: x_rd = n_data[15:8];
        8'h6c: x_rd = n_under[7:0];   8'h6d: x_rd = n_under[15:8];
        8'h6e: x_rd = n_skip;
        8'h70: x_rd = debt;
        8'h71: x_rd = n_bad;
        8'h76: x_rd = first_wb[7:0];  8'h77: x_rd = first_wb[15:8]; 8'h78: x_rd = {7'd0, first_seen};
        8'h7e: x_rd = n_odd;
        8'h80: x_rd = seq_exp;
        8'h81: x_rd = {3'd0, infl};               // blocks assigned and not yet freed (saturates at 31)
        default: x_rd = 8'h00;
        endcase
    end

    // synthesis translate_off
    initial begin wst = W_IDLE; hf_cap = 1'b0; hv = 1'b0; end
    always @(posedge clk) if (!clr && w_commit && used > RQ) begin
        $display("ERROR dvout_it: ring overfilled at %0t: wpc %0d rp %0d wpos %0d ap %0d asg %0d done %0d infl %0d", $time, wpc, rp, wpos, ap, asg, done, infl); $stop;
    end
    // synthesis translate_on
endmodule

// dvout_ram: simple dual-port M4K, x32 with byte enables, read address registered, output not
// registered (as pci_target's RAM; Quartus 11.0 does not infer byte enables from Verilog-2001, and the
// explicit instance has no read-during-write pass-through logic: never needed here).
module dvout_ram #(parameter integer AW = 10) (
    input  wire          clk,
    input  wire          we,
    input  wire [AW-1:0] wa,
    input  wire [31:0]   wd,
    input  wire [3:0]    be,
    input  wire [AW-1:0] ra,
    output wire [31:0]   q
);
`ifdef __ICARUS__
    reg [31:0] mem [0:(1 << AW) - 1];
    reg [AW-1:0] ra_q;
    integer i;
    initial for (i = 0; i < (1 << AW); i = i + 1) mem[i] = 32'd0;
    always @(posedge clk) begin
        if (we) begin
            if (be[0]) mem[wa][7:0]   <= wd[7:0];
            if (be[1]) mem[wa][15:8]  <= wd[15:8];
            if (be[2]) mem[wa][23:16] <= wd[23:16];
            if (be[3]) mem[wa][31:24] <= wd[31:24];
        end
        ra_q <= ra;
    end
    assign q = mem[ra_q];
`else
    altsyncram #(
        .operation_mode("DUAL_PORT"), .intended_device_family("Cyclone"), .ram_block_type("M4K"),
        .width_a(32), .widthad_a(AW), .numwords_a(1 << AW), .width_byteena_a(4),
        .width_b(32), .widthad_b(AW), .numwords_b(1 << AW),
        .address_reg_b("CLOCK0"), .outdata_reg_b("UNREGISTERED"),
        .read_during_write_mode_mixed_ports("DONT_CARE"), .lpm_type("altsyncram")
    ) u_ram (
        .clock0(clk), .wren_a(we), .address_a(wa), .data_a(wd), .byteena_a(be),
        .address_b(ra), .q_b(q));
`endif
endmodule
