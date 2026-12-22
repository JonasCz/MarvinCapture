// dv_ir: the isochronous receive path of the dv image (phase 2; docs/reference/fpga-dv.md#isochronous-receive).
//
// The FW3226's IR DMA (buffer-fill + isochHeader, descriptors synthesized in region 0 by dv.v) writes
// every received packet into target region 3: the isochronous header quadlet (a value: dataLength
// 31:16, tag, channel, tcode 7:4 = 0xA, sy), the payload (wire order: AD[7:0] = first byte), the
// trailer (xferStatus 31:16 with b31 = run, timeStamp 15:0). pci_target hands each region-3 write
// quadlet over (ir_we, data on ad_i) only while ir_ready, otherwise it answers Retry, so a full record
// FIFO stalls the FW3226 (its own 4 KB IR FIFO buffers) and nothing is dropped here.
//
// One record per non-empty packet on the image's stream 1 (stream type 1):
//   type 1 compact: the data blocks only (the CIP is as expected: same static fields, DBC continuous)
//   type 2 full:    the 8 CIP bytes (wire order) + the data blocks
//   type 3 full:    as 2, and the previous recorded packet's xferStatus event was not 0x11 (guess)
// Empty packets (dataLength 8) and dataLength 0 give no record. The record is opened (rec_fifo
// wr_start, room checked for dataLength + 2 bytes: an upper bound) only when there is room for all of
// it; until then the packet's second CIP quadlet is held (Retry).
// Static fields compared: CIP quadlet 0 bytes 0-2 (EOH0/SID, DBS, FN/QPC/SPH), quadlet 1 bytes 0-1
// (EOH1/FMT, FDF); SYT is not compared. DBC: expected = the previous record's DBC + its data blocks
// (counted with a down-counter loaded with DBS; DBS 0 = 256).
// Desync and resync (revision 4; hardware round 8: when the FW3226's IR FIFO overflows it cuts a packet,
// fills the rest of it with an xferStatus-like quadlet (b31 run clear, e.g. 0014xxxx) and writes such a
// quadlet as the trailer): a header with tcode not 0xA or dataLength 1-7 / over 4087, or a trailer whose
// xferStatus is not "run, not dead" (b31:29 = 100, b27 = 0), makes the parser HUNT (99 b0, live): it
// discards quadlets until one looks like an isochronous header of the stream (tcode 0xA, the tag and
// channel of the last good header, dataLength 8-4087) and parses on from it. The trailer slot is checked
// for such a header too (a packet cut without its trailer). A bad trailer marks the packet just recorded
// as bad (the next record is type 3: the host drops it) and forces a full CIP (the DBC break shows the
// loss); every entry into the hunt counts in 9b. No host restart is needed; one is still possible
// (98 b0 = 0, 1).
//
// Registers (dv_core extension port 98-9f):
//   98 RW b0 parser enabled (0: region-3 writes are taken and discarded, the parser resets),
//         b1 forward the IR descriptor status writebacks (region 0 < 0x100) as events (debug),
//         b2 raw (debug, bring-up): the synthesized descriptors point at region 2 + 0xF000 (one 4 KB
//            write-through buffer) instead of region 3, so the FW3226's unparsed writes (header,
//            payload, trailer) arrive as event records, in order (set it only while the
//            context is stopped; the host's transport takes them, p1394_tunnel_t.ir_raw)
//   99 R  b0 hunting (desync, live), b1 inside a packet, b2 the next record is full (forced: frc)
//   9a    R packets seen (header quadlets, empty ones included), u8, wraps
//   9b    R desync events (bad header or bad trailer: FW3226 FIFO overflows), u8, wraps
//   9c    R back-pressure: the longest run of the holding register staying full (every region-3 write
//         answered Retry, the FW3226's IR FIFO filling at the stream's rate) since the last read of 9c, in
//         rising edges of `tick` (uptime bit 9: 1024 IFCLK = 34 us at 30 MHz), 6 bits saturating at 63
//         (2.1 ms; the FW3226's 4 KB fill in ~33), cleared by the read (HDL revision 8; docs/reference/device-buffers.md)
module dv_ir (
    input  wire        clk,
    input  wire        rst,
    input  wire        clr,              // streams off (x_clr): the parser resets, records are lost
    // pci_target IR sink
    input  wire        ir_we,
    input  wire [31:0] ad_i,
    output wire        ir_ready,
    output wire        wb_drop,
    output wire        on,                // 98 b0: the parser runs (dv_core ev_lossy)
    output wire        raw,               // 98 b2: descriptors to the write-through region (dv.v)
    // record producer (rec_fifo of stream 1)
    output wire        p_start,
    output wire [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [7:0]  p_data,
    output reg         p_commit,
    // registers 98-9f
    input  wire        r_wr,
    input  wire [7:0]  r_addr,
    input  wire [7:0]  r_wdata,
    input  wire [7:0]  r_ptr,
    output reg  [7:0]  r_rd,
    input  wire        r_stb,            // a register byte is read (at r_ptr)
    input  wire        tick              // time base of 9c
);
    localparam [3:0] S_HDR = 4'd0, S_C0 = 4'd1, S_C1 = 4'd2, S_H0 = 4'd3, S_H1 = 4'd4, S_Q0 = 4'd5,
                     S_Q1 = 4'd6, S_DAT = 4'd7, S_TRL = 4'd8, S_DSY = 4'd10;
    reg  [2:0]  ctrl;
    wire        run = ctrl[0] && !clr;
    assign wb_drop = !ctrl[1];
    assign raw = ctrl[2];
    assign on = ctrl[0];

    // holding register: one quadlet from the PCI target
    reg  [31:0] hold;
    reg         hold_v;
    reg         take;                    // combinational: the quadlet in `hold` is used up this cycle
    assign ir_ready = !hold_v;

    reg  [3:0]  st;
    reg  [11:0] len;                     // dataLength of the packet (8..4087 once in S_C0)
    reg  [11:0] bl;                      // data bytes left
    reg  [1:0]  bi;                      // byte index in a quadlet
    reg  [23:0] prev0;                   // static fields of the last recorded CIP, quadlet 0 bytes 0-2
    reg  [15:0] prev1;                   //                                        quadlet 1 bytes 0-1
    reg  [7:0]  expd;                    // DBC: expected / of the record being written
    reg  [7:0]  qc;                      // quadlets left in the current data block
    reg         m0, full, frc, badprev, recd;
    reg  [7:0]  pkts, rsy;
    reg  [7:0]  chn;                     // tag + channel of the last good header (the hunt's pattern)

    wire        empty  = (len == 12'd8);
    wire        full_n = !(m0 && hold[15:0] == prev1) || frc;
    wire [11:0] len8   = len - 12'd8;
    wire [11:0] plen   = full ? len : bl;    // record payload length (bl = len - 8 until S_DAT)
    assign p_len   = {1'b0, len} + 13'd2;
    assign p_start = run && (st == S_C1) && hold_v && !empty && p_ok;
    wire [7:0]  qn_dbs = prev0[15:8];
    wire [7:0]  hb = (bi == 2'd0) ? hold[7:0] : (bi == 2'd1) ? hold[15:8] : (bi == 2'd2) ? hold[23:16] : hold[31:24];
    wire [31:0] cip0 = {expd, prev0};
    wire [7:0]  cb = (bi == 2'd0) ? cip0[7:0] : (bi == 2'd1) ? cip0[15:8] : (bi == 2'd2) ? cip0[23:16] : cip0[31:24];
    wire [15:0] hlen = hold[31:16];
    wire        hlen_ok = hlen[15:12] == 4'd0 && hlen[11:3] != 9'd0 && hlen[11:0] <= 12'd4087;   // 8..4087
    wire        hdr_ok  = hold[7:4] == 4'ha && hold[15:8] == chn && hlen_ok;      // hunt: a header of the stream
    wire        trl_ok  = hold[31:29] == 3'b100 && !hold[27];                     // run, not dead

    always @(*) begin
        take = 1'b0;
        if (hold_v) begin
            if (!run) take = 1'b1;
            else case (st)
            S_HDR, S_C0: take = 1'b1;
            S_TRL: take = trl_ok;
            S_DSY: take = !hdr_ok;
            S_C1:  take = empty;
            S_H1:  take = !full;
            S_Q1:  take = (bi == 2'd3);
            S_DAT: take = (bi == 2'd3) || (bl == 12'd1);
            default: take = 1'b0;
            endcase
        end
    end

    // back-pressure runs (9c)
    reg  [5:0]  bp_cur, bp_max;
    reg         tk_d;
    always @(posedge clk) begin
        tk_d <= tick;
        if (rst || !hold_v) bp_cur <= 6'd0;
        else if (tick && !tk_d && bp_cur != 6'h3f) bp_cur <= bp_cur + 6'd1;
        if (rst || (r_stb && r_ptr == 8'h9c)) bp_max <= 6'd0;
        else if (bp_cur > bp_max) bp_max <= bp_cur;
    end

    // synthesis translate_off
    initial begin hold_v = 1'b0; st = S_HDR; p_en = 1'b0; p_commit = 1'b0; ctrl = 3'd0; end
    // synthesis translate_on

    always @(posedge clk) begin
        p_en <= 1'b0; p_commit <= 1'b0;
        if (ir_we) begin hold <= ad_i; hold_v <= 1'b1; end
        else if (take) hold_v <= 1'b0;
        if (rst) begin
            ctrl <= 3'd0; pkts <= 8'd0; rsy <= 8'd0; hold_v <= 1'b0;
        end else if (r_wr && r_addr == 8'h98) ctrl <= r_wdata[2:0];
        if (rst || !run) begin
            st <= S_HDR; frc <= 1'b1; badprev <= 1'b0; recd <= 1'b0;
        end else case (st)
        S_HDR: if (hold_v) begin
            pkts <= pkts + 8'd1; recd <= 1'b0;
            if (hlen == 16'd0 && hold[7:4] == 4'ha) st <= S_TRL;
            else if (hold[7:4] != 4'ha || !hlen_ok) begin st <= S_DSY; frc <= 1'b1; rsy <= rsy + 8'd1; end
            else begin len <= hlen[11:0]; chn <= hold[15:8]; st <= S_C0; end
        end
        S_C0: if (hold_v) begin
            if (!empty) begin
                m0 <= (hold[23:0] == prev0) && (hold[31:24] == expd);
                prev0 <= hold[23:0]; expd <= hold[31:24];
            end
            st <= S_C1;
        end
        S_C1: if (hold_v) begin
            if (empty) st <= S_TRL;
            else if (p_ok) begin
                full <= full_n; prev1 <= hold[15:0];
                bl <= len8; qc <= qn_dbs; recd <= 1'b1;
                st <= S_H0;
            end
        end
        S_H0: begin
            p_en <= 1'b1;
            p_data <= {full ? (badprev ? 4'd3 : 4'd2) : 4'd1, plen[11:8]};
            badprev <= 1'b0;
            st <= S_H1;
        end
        S_H1: begin
            p_en <= 1'b1; p_data <= plen[7:0];
            frc <= 1'b0; bi <= 2'd0;
            st <= full ? S_Q0 : S_DAT;
        end
        S_Q0: begin
            p_en <= 1'b1; p_data <= cb; bi <= bi + 2'd1;
            if (bi == 2'd3) st <= S_Q1;
        end
        S_Q1: if (hold_v) begin
            p_en <= 1'b1; p_data <= hb; bi <= bi + 2'd1;
            if (bi == 2'd3) st <= S_DAT;
        end
        S_DAT: if (hold_v) begin
            p_en <= 1'b1; p_data <= hb; bi <= bi + 2'd1; bl <= bl - 12'd1;
            if (take) begin
                bi <= 2'd0;
                if (qc == 8'd1) begin qc <= qn_dbs; expd <= expd + 8'd1; end
                else qc <= qc - 8'd1;
            end
            if (bl == 12'd1) begin p_commit <= 1'b1; st <= S_TRL; end
        end
        S_TRL: if (hold_v) begin
            // a bad trailer (overflow fill, or the next packet's header: the hunt looks at the same
            // quadlet again, without taking it)
            if (!trl_ok) begin st <= S_DSY; frc <= 1'b1; badprev <= recd; rsy <= rsy + 8'd1; end
            else begin
                if (hold[20:16] != 5'h11) begin frc <= 1'b1; badprev <= recd; end
                st <= S_HDR;
            end
        end
        S_DSY: if (hold_v && hdr_ok) st <= S_HDR;   // hunt: discard until a header of the stream
        default: ;
        endcase
    end

    always @(*) begin
        case (r_ptr)
        8'h98:   r_rd = {5'd0, ctrl};
        8'h99:   r_rd = {5'd0, frc, st != S_HDR, st == S_DSY};
        8'h9a:   r_rd = pkts;
        8'h9b:   r_rd = rsy;
        8'h9c:   r_rd = {2'd0, bp_max};
        default: r_rd = 8'h00;
        endcase
    end

    // synthesis translate_off
    always @(posedge clk) if (ir_we && hold_v && !take) begin
        $display("ERROR dv_ir: a quadlet arrived while the holding register was full at %0t", $time); $stop;
    end
    // synthesis translate_on
endmodule
