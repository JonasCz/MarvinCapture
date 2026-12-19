// dvout_core: the dvout image's copy of fpga/dv/dv_core.v (kept separate so the dv image's netlist stays
// exactly as promoted: any edit of the shared file changes dv's fit). Differences: the dvout parameters below
// (DESIGN_ID, IDENT, X_LO/X_HI, IT_SRC, EV_I2C) and dvout_pci_core. Original header:
// dv_core: the shared PCI layer of the "dv" image (design id 1), without the pads. The top level
// (fpga/dv/dv.v) makes the tri-state pads and the synthesized-region source; later phases (IR
// capture, IT playout) plug in through the extension ports below. Spec: docs/handoff/dv-image.md;
// plan: docs/handoff/phase1-pci.md and handoff-2026-12-17.md 6.1 / 8.7.
//
// What it is (handoff 8.7, own FX2 firmware): the 1394 modes run in **alt 3** (EP2 + EP6 quad
// AUTOIN, the common packetizer `pkt_in`) with PRST# released by the firmware; there is no alt-1 FIFO
// path. Commands reach the FPGA over I2C (slave 0xf0) only, forwarded by the FX2 from EP1:
//   - tunnel entries (12 bytes, phase1-pci.md section 2) are written either to the staging registers
//     24-2f + go (30), as in pciprobe, or as a byte stream to the queue port a0-ff (up to 8 entries
//     per I2C write); both feed a queue (2^Q_AW bytes of M4K, 16-byte slots: whole entries only) that the
//     feeder hands to pci_core one entry at a time. One I2C write per entry, no polling needed;
//   - replies (record type 1), DMA-write events (types 2/3) and notices (type 4, from this block)
//     go out as records on stream 0 (stream type 2 "1394 async/event") in the common packet format;
//     the last reply is also readable over I2C (33-3a), so the image works with streams off.
// pci_core with the target and GNT# parking (HAS_TARGET = 1, ALLOW_PARK = 1): GNT# is parked on the
// FW3226 only when the host sets control b1 (op 3); the target ("host memory", control b2) has the
// three regions of phase1-pci.md section 5 at TGT_BASE.
//
// Streams: 0 = PCI records (type 2, 2^EV_AW bytes), 1..NX = extension streams (X_STYPES / X_AWS),
// NX+1 = the common test source (type 7, when HAS_TEST; register 04 b1). Lower index = higher
// priority. M4K use: target RAM (RAM_AW = 7: 1), stream 0 (EV_AW 9: 1, 10: 2), queue (Q_AW 9: 1),
// test source (TEST_AW 9: 1), the extension streams, the trace (HAS_TRACE, TRACE_AW 9: 8).
//
// Records on stream 0 while streams are off (register 04 b0 = 0 or the interlock): replies are
// always passed (and discarded with the cleared FIFO; the I2C reply registers still see them).
// DMA-write events are discarded and counted (90-91), or, with register 55 b0, held: the core
// then stops at the event and the target answers Retry until streams run (nothing lost; but a
// tunnel reply queued behind a held event waits too).
//
// Interlock (ILOCK): 1 = the vendor firmware's rule: streams and the PCI layer only while FX2 PA3
// (pin 134) is low; 2 = the inverse (PA3 high = allowed); 0 = no interlock (our own firmware may
// signal "streaming allowed" differently: decide with the firmware). The same signal switches the
// PCI layer off (pci_core `off`), because an alt change may pulse PRST#.
module dvout_core #(
    parameter [7:0]   HDL_REV    = 8'h01,
    parameter integer ILOCK      = 1,
    parameter integer LEASE_BITS = 26,         // keep-alive: no I2C access for 2^26 IFCLK (2.2 s at 30 MHz,
                                               // 1.4 s at 48 MHz) switches the layer off; 0 = none
    parameter integer WD_CLKS    = 255,
    parameter integer IDLE_MIN   = 4,          // pci_arb: idle edges with GNT# high before taking the bus
                                               // from the parked FW3226 (pciprobe: 2; 4 = margin for the
                                               // first hardware runs)
    parameter integer GNT_CLKS   = 65535,      // grant timeout: reply status 7 (2.2 ms at 30 MHz)
    parameter integer FLUSH      = 30000,      // pkt_in: 1 ms at 30 MHz (48000 at 48 MHz)
    parameter integer I2C_TIMEOUT = 1500000,   // 50 ms at 30 MHz
    parameter [31:0]  TGT_BASE   = 32'h0100_0000,
    parameter integer RAM_AW     = 7,          // target RAM: 2^RAM_AW quadlets (7: one M4K)
    parameter integer EV_AW      = 9,          // stream 0 FIFO: 2^EV_AW bytes
    parameter integer Q_AW       = 9,          // command queue: 2^Q_AW bytes (9: 32 entries of 16-byte slots)
    parameter integer HAS_TEST   = 1,
    parameter integer TEST_AW    = 9,
    parameter integer HAS_TRACE  = 1,
    parameter integer TRACE_AW   = 9,
    parameter integer NX         = 0,          // extension streams (0..5)
    parameter [23:0]  X_STYPES   = 24'h0,      // stream type of extension stream i at [4i+3:4i]
    parameter [23:0]  X_AWS      = 24'h0,      // FIFO size (log2 bytes) of extension stream i
    parameter integer IR_SINK    = 0,          // 1: target region 3 = the IR sink (phase 2; pci_target.v)
    // LEAN = 1 (phase 2, frees LEs for the IR path; phase2-dv-capture.md 6): no INTA# monitor on pad 124
    // (it is FX2 FLAGD in alt 3: 92-93, 41 b3, 8f b0 and 55 b2 read 0 / do nothing), notices carry the
    // live uptime (not latched), no live AD / C/BE# samples (43-47 read 0; 42 stays), no PAR test
    // (54 reads 0), regs_common LEAN (u16 packet / drop counters, no EP6 counter)
    parameter integer LEAN       = 0,
    // dvout (phase 3, docs/handoff/phase3-dv-playout.md); the defaults are the dv image as it is:
    parameter [7:0]   DESIGN_ID  = 8'h01,      // register 01 / the packet header
    parameter [15:0]  IDENT      = 16'h4456,   // registers 20, 21 ('D', 'V')
    parameter [7:0]   X_LO       = 8'h98,      // extension register window (x_wr / x_rd_data)
    parameter [7:0]   X_HI       = 8'h9f,
    parameter integer IT_SRC     = 0,          // pci_target IT_SRC: region-3 reads, IT writebacks
    // EV_I2C = 1: no pkt_in, no FD / SLWR (the FX2 pins are the image's); the stream-0 records go into a
    // record FIFO that the host reads over I2C: 9d bytes waiting (sat. 255), 9e-9f bytes popped u16 LE,
    // a0-ff each read pops the next byte (0x00 = pad when nothing is committed; writes stay the queue port)
    parameter integer EV_I2C     = 0
) (
    input  wire        clk,
    input  wire        rst,
    // FX2
    input  wire        flaga,
    input  wire        flagb,
    input  wire        flagc,
    input  wire        pad124,             // FX2 PA7/FLAGD = FW3226 INTA#: input only
    output wire [7:0]  fd_out,
    output wire        fd_oe,
    output wire        slwr,
    output wire        slrd,
    output wire        sloe,
    output wire [1:0]  fifoadr,
    input  wire        fx2_pa3,
    input  wire        i2c_scl,
    input  wire        i2c_sda,
    output wire        sda_low,
    // PCI (pci_core's split pins; every *_o / *_oe is a register)
    input  wire [31:0] ad_i,   output wire [31:0] ad_o,   output wire ad_oe,
    input  wire [3:0]  cbe_i,  output wire [3:0]  cbe_o,  output wire cbe_oe,
    input  wire        frame_i, output wire frame_o, output wire frame_oe,
    input  wire        irdy_i,  output wire irdy_o,  output wire irdy_oe,
    input  wire        trdy_i,  output wire trdy_o,  output wire trdy_oe,
    input  wire        devsel_i, output wire devsel_o, output wire devsel_oe,
    input  wire        stop_i,  output wire stop_o,  output wire stop_oe,
    input  wire        par_i,   output wire par_o,   output wire par_oe,
    input  wire        gnt_i,   output wire gnt_o,   output reg  gnt_oe,
    // synthesized region of the target (phase 2: the IR descriptors)
    output wire [15:2] syn_addr,
    input  wire [31:0] syn_data,
    // IR sink (IR_SINK = 1): a region-3 write quadlet (ir_we, the data on ad_i), accepted only while
    // ir_ready (else Retry); wb_drop: swallow region-0 writes below 0x100 (IR descriptor writebacks)
    input  wire        ir_ready,
    output wire        ir_we,
    input  wire        wb_drop,
    // IT_SRC (dvout): see pci_core
    output wire [1:0]  syn_rgn,
    input  wire        wb_fwd,
    output wire        wb_we,
    output wire        tgt_active,
    output wire        tgt_ad_oe,
    // extension streams (phases 2/3), flattened: stream i at [13i+12:13i], [8i+7:8i], [i]
    input  wire [((NX > 0) ? NX : 1)-1:0]      x_start,
    input  wire [13*((NX > 0) ? NX : 1)-1:0]   x_len,
    output wire [((NX > 0) ? NX : 1)-1:0]      x_ok,
    input  wire [((NX > 0) ? NX : 1)-1:0]      x_en,
    input  wire [8*((NX > 0) ? NX : 1)-1:0]    x_data,
    input  wire [((NX > 0) ? NX : 1)-1:0]      x_commit,
    input  wire [((NX > 0) ? NX : 1)-1:0]      x_abort,
    output wire [((NX > 0) ? NX : 1)-1:0]      x_drop,
    output wire        x_clr,              // streams disabled: producers reset
    // extension registers 98-9f
    output wire        x_wr,
    output wire [7:0]  x_addr,
    output wire [7:0]  x_wdata,
    output wire [7:0]  x_ptr,
    input  wire [7:0]  x_rd_data,
    // status for the image
    output wire [31:0] uptime,
    output wire        layer_on,
    output wire        fault
);
    localparam integer XW = (NX > 0) ? NX : 1;
    localparam [2:0]  NX3 = NX;
    localparam integer N  = 1 + NX + ((HAS_TEST != 0) ? 1 : 0);
    localparam [31:0] ST_ALL = 32'h2 | ({8'd0, X_STYPES} << 4) | (((HAS_TEST != 0) ? 32'h7 : 32'h0) << (4 * (NX + 1)));
    localparam [31:0] AW_ALL = EV_AW | ({8'd0, X_AWS} << 4) | (((HAS_TEST != 0) ? TEST_AW : 0) << (4 * (NX + 1)));

    // ------------------------------------------------------------------ interlock
    wire blk_raw = (ILOCK == 1) ? fx2_pa3 : (ILOCK == 2) ? !fx2_pa3 : 1'b0;
    reg  blk_1, blk_s;
    always @(posedge clk) begin blk_1 <= blk_raw; blk_s <= blk_1; end

    // ------------------------------------------------------------------ common registers
    wire [7:0] ctrl, fx2cfg, tlen, trate, img_addr, img_wdata, ptr;
    wire       img_wr, rd_stb, ptr_wr, stream_en, pkt_sent, pkt_ep;
    wire [N-1:0] p_drop;
    reg  [7:0] img_rd;
    reg  [2:0] drop_n;
    integer di;
    always @(*) begin drop_n = 3'd0; for (di = 0; di < N; di = di + 1) drop_n = drop_n + {2'd0, p_drop[di]}; end

    regs_common #(.DESIGN_ID(DESIGN_ID), .HDL_REV(HDL_REV), .I2C_TIMEOUT(I2C_TIMEOUT),
                  .LEAN((LEAN != 0) ? ((HAS_TEST != 0) ? 1 : 3) : 0)) u_regs (
        .clk(clk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(blk_raw), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({pad124, flagc, flagb, flaga}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n(drop_n), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));
    assign x_wr = img_wr && img_addr >= X_LO && img_addr <= X_HI;
    assign x_addr = img_addr; assign x_wdata = img_wdata; assign x_ptr = ptr;
    assign x_clr = rst || !stream_en;

    // image control register 55: b0 hold DMA events while streams are off (else discard + count),
    // b1 notice on a fault / switch-off, b2 notice on an INTA# (pad 124) change
    reg [2:0] dvc;

    // ------------------------------------------------------------------ PCI layer
    reg         c_start_r;
    wire        c_start, c_valid, c_ready;
    wire [7:0]  c_data;
    wire        k_start, k_en, k_commit, k_abort;   // pci_core's record producer
    wire [12:0] k_len;
    wire [7:0]  k_data;
    wire        k_ok;
    wire [31:0] stat_word;
    wire [7:0]  ctl;
    wire [5:0]  dbg;
    wire        off;
    reg  [1:0]  par_flip;
    assign layer_on = ctl[0];

    // SOFT_OFF: a switch-off (PA3, keep-alive, host, GNT# readback) ends master and target cycles by
    // the PCI rules (s/t/s lines driven high before release); readback faults release at once. The GNT#
    // readback is routed as a switch-off: it shows a second driver on GNT#, not on the lines the
    // soft end drives (a mismatch there is caught by pci_core's own readback and becomes hard).
    wire bar_in;
    dvout_pci_core #(.TGT_BASE(TGT_BASE), .RAM_AW(RAM_AW), .WD_CLKS(WD_CLKS), .HAS_TARGET(1), .ALLOW_PARK(1),
               .SOFT_OFF(1), .IDLE_MIN(IDLE_MIN), .GNT_CLKS(GNT_CLKS), .IR_SINK(IR_SINK), .IT_SRC(IT_SRC)) u_pci (
        .clk(clk), .rst(rst), .off(off), .par_flip(par_flip),
        .c_start(c_start), .c_valid(c_valid), .c_data(c_data), .c_ready(c_ready),
        .p_start(k_start), .p_len(k_len), .p_ok(k_ok), .p_en(k_en), .p_data(k_data),
        .p_commit(k_commit), .p_abort(k_abort),
        .syn_addr(syn_addr), .syn_data(syn_data), .ir_ready(ir_ready), .ir_we(ir_we), .wb_drop(wb_drop),
        .syn_rgn(syn_rgn), .wb_fwd(wb_fwd), .wb_we(wb_we), .tgt_active(tgt_active), .tgt_ad_oe(tgt_ad_oe),
        .stat_word(stat_word), .fault(fault), .ctl(ctl), .bar_in(bar_in), .dbg(dbg),
        .ad_i(ad_i), .ad_o(ad_o), .ad_oe(ad_oe), .cbe_i(cbe_i), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_i(frame_i), .frame_o(frame_o), .frame_oe(frame_oe),
        .irdy_i(irdy_i), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .trdy_i(trdy_i), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_i(devsel_i), .devsel_o(devsel_o), .devsel_oe(devsel_oe),
        .stop_i(stop_i), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_i(par_i), .par_o(par_o), .par_oe(par_oe), .gnt_o(gnt_o));

    // GNT#: driven only while the layer is enabled; when it is switched off while parked (low), GNT#
    // is driven high for one clock before it is released (the weak pull-up alone would be slow)
    // (registered: one clock later is soon enough, and it keeps the GNT# pad out of the kill paths)
    reg  gnt_mis;
    always @(posedge clk) gnt_mis <= !rst && gnt_oe && (gnt_i != gnt_o);

    // ------------------------------------------------------------------ off sources
    reg [LEASE_BITS:0] lcnt;
    // LEAN: the keep-alive counts 2^(LEASE_BITS-3) ticks of the uptime counter instead (8 ticks: the
    // layer goes off 7/8 to 8/8 of 2^LEASE_BITS IFCLK after the last I2C access: 1.96-2.24 s at 30 MHz)
    localparam integer LP = (LEASE_BITS > 3) ? LEASE_BITS - 3 : 0;
    reg        lt_d;
    reg  [3:0] lk;
    reg        host_off;
    wire       lease_exp = (LEASE_BITS > 0) && ((LEAN != 0) ? lk[3] : lcnt[LEASE_BITS]);
    assign off = blk_s || lease_exp || host_off || gnt_mis;
    reg  [3:0] off_why;                       // sticky: b0 interlock, b1 keep-alive, b2 host, b3 GNT# readback
    reg        ctl0_d;
    always @(posedge clk) begin
        host_off <= img_wr && img_addr == 8'h3b;
        gnt_oe <= !rst && ((ctl[0] && !off) || (gnt_oe && !gnt_o));
        ctl0_d <= ctl[0];
        lt_d <= uptime[LP];
        if (rst || ptr_wr || img_wr || !ctl[0] || LEASE_BITS == 0) begin lcnt <= 0; lk <= 4'd0; end
        else if (!lease_exp) begin
            if (LEAN == 0) lcnt <= lcnt + 1'b1;
            if (LEAN != 0 && uptime[LP] != lt_d) lk <= lk + 4'd1;
        end
        if (rst || (ctl[0] && !ctl0_d)) off_why <= 4'd0;
        else if (ctl[0]) off_why <= off_why | {gnt_mis, host_off, lease_exp, blk_s};
    end

    // ------------------------------------------------------------------ command queue
    // producer: the entry port, a byte stream of 12-byte entries written to 24-2f (pciprobe's entry
    // registers: one I2C write of 13 bytes from 24 = entry + "go" at 30, which is accepted and
    // ignored) or to a0-ff (up to 8 entries per write). Every 12th byte commits an entry; an I2C
    // transaction that ends inside an entry drops it (counted, 8e); an entry that does not fit is
    // dropped whole (counted, 57; 32 b1).
    // The queue: 2^Q_AW bytes of M4K as 2^(Q_AW-4) slots of 16 bytes (an entry in bytes 0-11 of a
    // slot): slot counters instead of byte pointers (rec_fifo cost ~98 LEs; this ~35).
    localparam integer NSLOT = 1 << (Q_AW - 4);
    reg         q_start, q_en, q_commit, q_abort, q_clr;
    reg  [7:0]  q_data;
    wire        q_ok;
    reg  [7:0]  q_q;
    reg  [7:0]  q_ent;
    wire        q_pop;
    reg  [3:0]  pt_n;                         // bytes of the current entry so far
    reg         pt_skip, pt_hold;
    reg  [7:0]  pt_byte;
    reg  [7:0]  acc, donecnt, q_drops, q_part;
    reg         go_ign;
    wire        q_handed;                     // the feeder hands the 12th byte of an entry to the core
    wire        port_wr = img_wr && (img_addr >= 8'ha0 || (img_addr >= 8'h24 && img_addr <= 8'h2f));

    reg  [7:0]      qm [0:(1 << Q_AW) - 1];
    reg  [Q_AW-5:0] q_ws, q_rs;               // write / read slot
    reg  [3:0]      q_wb;                     // byte in the slot being written
    reg  [3:0]      f_i;                      // byte in the slot being read (the feeder's count)
    assign q_ok = (q_ent < NSLOT);
    wire [Q_AW-5:0] q_rs_nx = q_rs + ((q_pop && f_i == 4'd11) ? 1'b1 : 1'b0);
    wire [3:0]      f_i_nx  = !q_pop ? f_i : (f_i == 4'd11) ? 4'd0 : f_i + 4'd1;
    always @(posedge clk) begin
        if (q_en) qm[{q_ws, q_wb}] <= q_data;
        q_q <= qm[{q_rs_nx, f_i_nx}];          // show-ahead: the byte at the read position
        if (rst || q_clr) begin q_ws <= 0; q_rs <= 0; q_wb <= 4'd0; end
        else begin
            q_rs <= q_rs_nx;
            if (q_start || q_abort) q_wb <= 4'd0;
            else if (q_en) q_wb <= q_wb + 4'd1;
            if (q_commit) q_ws <= q_ws + 1'b1;
        end
    end

    always @(posedge clk) begin
        q_start <= 1'b0; q_en <= 1'b0; q_commit <= 1'b0; q_abort <= 1'b0; q_clr <= 1'b0;
        if (rst) begin
            pt_n <= 4'd0; pt_skip <= 1'b0; pt_hold <= 1'b0;
            acc <= 8'd0; q_drops <= 8'd0; q_part <= 8'd0; go_ign <= 1'b0;
        end else begin
            if (q_handed) acc <= acc + 8'd1;     // entries handed to the core (a flush never counts)
            if (img_wr && img_addr == 8'h56) begin q_clr <= 1'b1; pt_n <= 4'd0; pt_hold <= 1'b0; end
            else if (img_wr && img_addr == 8'h57) begin q_drops <= 8'd0; q_part <= 8'd0; end
            else if (pt_hold) begin                          // first byte of an entry (after wr_start)
                pt_hold <= 1'b0;
                if (!pt_skip) begin q_en <= 1'b1; q_data <= pt_byte; end
            end else if (port_wr) begin
                if (pt_n == 4'd0) begin
                    pt_hold <= 1'b1; pt_byte <= img_wdata;
                    if (q_ok) begin q_start <= 1'b1; pt_skip <= 1'b0; go_ign <= 1'b0; end
                    else begin
                        pt_skip <= 1'b1; go_ign <= 1'b1;
                        if (q_drops != 8'hff) q_drops <= q_drops + 8'd1;
                    end
                end else if (!pt_skip) begin
                    q_en <= 1'b1; q_data <= img_wdata;
                    if (pt_n == 4'd11) q_commit <= 1'b1;
                end
                pt_n <= (pt_n == 4'd11) ? 4'd0 : pt_n + 4'd1;
            end else if (ptr_wr && pt_n != 4'd0) begin       // transaction ended inside an entry
                if (!pt_skip) q_abort <= 1'b1;
                pt_n <= 4'd0;
                if (q_part != 8'hff) q_part <= q_part + 8'd1;
            end
        end
    end

    // feeder: one whole entry at a time into pci_core's assembler (c_start first: it resynchronises
    // the assembler; only when the assembler is empty, c_ready)
    localparam F_IDLE = 2'd0, F_START = 2'd1, F_FEED = 2'd2;
    reg [1:0] f_st;
    assign c_start = (f_st == F_START);
    assign c_valid = (f_st == F_FEED);
    assign c_data  = q_q;
    assign q_pop   = c_valid && c_ready;
    always @(posedge clk) begin
        f_i <= (rst || q_clr || f_st != F_FEED) ? 4'd0 : f_i_nx;
        if (rst || q_clr) f_st <= F_IDLE;
        else case (f_st)
        F_IDLE:  if (q_ent != 8'd0 && c_ready) f_st <= F_START;
        F_START: f_st <= F_FEED;
        default: if (q_pop && f_i == 4'd11) f_st <= F_IDLE;
        endcase
    end
    // entries waiting in the queue (committed, not yet handed to the core); capacity: register 94
    wire [7:0] q_cap = NSLOT;
    assign     q_handed = q_pop && (f_i == 4'd11);
    always @(posedge clk) begin
        if (rst || q_clr) q_ent <= 8'd0;
        else q_ent <= q_ent + {7'd0, q_commit} - {7'd0, q_handed};
    end

    // ------------------------------------------------------------------ reply snoop (I2C 31-3a)
    // the reply bytes are written straight into the reply registers (a reply record is the only
    // 10-byte record with header 10 08); donecnt counts it once complete
    reg       k_rep;                          // the record being written is a reply
    reg [3:0] ri;
    wire [3:0] rim2 = ri - 4'd2;
    reg [7:0] rep [0:7];
    reg       k_commit_d;
    always @(posedge clk) begin
        k_commit_d <= k_commit && !rst;
        if (rst) begin
            donecnt <= 8'd0; par_flip <= 2'b00; ri <= 4'd0; k_rep <= 1'b0;
        end else begin
            if (k_start) begin ri <= 4'd0; k_rep <= (k_len == 13'd10); end
            if (k_en) begin
                ri <= ri + 4'd1;
                if (ri == 4'd0 && k_data != 8'h10) k_rep <= 1'b0;
                if (k_rep && ri >= 4'd2 && ri <= 4'd9) rep[rim2[2:0]] <= k_data;
            end
            if (img_wr && img_addr == 8'h54 && LEAN == 0) par_flip <= img_wdata[1:0];
            if (k_commit_d && k_rep) begin
                par_flip <= 2'b00;
                donecnt <= donecnt + 8'd1;
            end
        end
    end

    // ------------------------------------------------------------------ INTA# (pad 124)
    reg       ia1, ia2, ia_lvl, ia_lvl_d;
    reg [2:0] ia_cnt;
    reg [15:0] ia_falls;
    always @(posedge clk) begin
        ia1 <= (LEAN != 0) ? 1'b1 : pad124; ia2 <= ia1;
        ia_lvl_d <= ia_lvl;
        if (rst || LEAN != 0) begin ia_lvl <= 1'b1; ia_cnt <= 3'd0; ia_falls <= 16'd0; end
        else begin
            if (ia2 == ia_lvl) ia_cnt <= 3'd0;
            else if (ia_cnt == 3'd7) begin ia_lvl <= ia2; ia_cnt <= 3'd0; if (!ia2) ia_falls <= ia_falls + 16'd1; end
            else ia_cnt <= ia_cnt + 3'd1;
        end
    end

    // ------------------------------------------------------------------ stream 0: core records + notices
    // notice record (type 4, 6 bytes): kind (1 INTA# change, 2 fault), arg (1: new level; 2: off
    // reasons b7:4, fault code b3:0), u32 LE uptime
    reg        k_busy;                        // pci_core is writing a record
    reg        n_pa, n_pf;                    // pending: INTA# change, fault
    reg  [7:0] n_arg_a, n_arg_f;
    reg        fault_q, fault_qq;
    localparam N_IDLE = 2'd0, N_START = 2'd1, N_WR = 2'd2;
    reg  [1:0] n_st;
    reg  [2:0] n_i;
    reg  [7:0] n_kind, n_arg;
    reg [31:0] n_ts;
    wire [31:0] ts_now = (LEAN != 0) ? uptime : n_ts;   // LEAN: live (a carry may fall between the bytes)
    reg  [7:0] n_data;
    reg        n_en, n_commit;
    wire       n_req = (n_pa || n_pf) && !k_busy && stream_en;
    wire       s0_ok;
    wire       k_is_ev = (k_len != 13'd10);  // replies are the only 10-byte records
    assign k_ok = (n_st == N_IDLE) && !n_req && !n_en &&
                  (stream_en ? s0_ok : !(k_is_ev && dvc[0]));
    reg [15:0] ev_disc;
    reg        sen_d;
    always @(posedge clk) begin
        n_en <= 1'b0; n_commit <= 1'b0; sen_d <= stream_en;
        fault_q <= fault; fault_qq <= fault_q;
        if (rst) begin
            k_busy <= 1'b0; n_pa <= 1'b0; n_pf <= 1'b0; n_st <= N_IDLE; ev_disc <= 16'd0;
        end else begin
            if (k_start) k_busy <= 1'b1;
            else if (k_commit) k_busy <= 1'b0;
            // events lost: discarded while streams are off, or the one being written when streams go off
            if (((k_start && !stream_en) || (k_busy && sen_d && !stream_en)) && k_is_ev &&
                ev_disc != ((LEAN != 0) ? 16'h00ff : 16'hffff))
                ev_disc <= (LEAN != 0) ? {8'd0, ev_disc[7:0] + 8'd1} : ev_disc + 16'd1;   // (LEAN: u8, 91 reads 0)
            if (img_wr && img_addr == 8'h90) ev_disc <= 16'd0;
            // sources
            if (dvc[2] && ia_lvl != ia_lvl_d && LEAN == 0) begin n_pa <= 1'b1; n_arg_a <= {7'd0, ia_lvl}; end
            if (dvc[1] && fault_q && !fault_qq) begin n_pf <= 1'b1; n_arg_f <= {off_why, stat_word[3:0]}; end
            if (!stream_en) begin n_pa <= 1'b0; n_pf <= 1'b0; end
            case (n_st)
            N_IDLE: if (n_req) begin
                n_st <= N_START; if (LEAN == 0) n_ts <= uptime;
                if (n_pf) begin n_kind <= 8'd2; n_arg <= n_arg_f; n_pf <= 1'b0; end
                else begin n_kind <= 8'd1; n_arg <= n_arg_a; n_pa <= 1'b0; end
            end
            N_START: begin n_st <= s0_ok ? N_WR : N_IDLE; n_i <= 3'd0; end   // !s0_ok: dropped (counted)
            default: begin
                n_en <= 1'b1; n_i <= n_i + 3'd1;
                case (n_i)
                3'd0: n_data <= 8'h40;                // type 4, length 6
                3'd1: n_data <= 8'd6;
                3'd2: n_data <= n_kind;
                3'd3: n_data <= n_arg;
                3'd4: n_data <= ts_now[7:0];
                3'd5: n_data <= ts_now[15:8];
                3'd6: n_data <= ts_now[23:16];
                default: begin n_data <= ts_now[31:24]; n_commit <= 1'b1; n_st <= N_IDLE; end
                endcase
            end
            endcase
        end
    end
    wire        s0_start  = k_start || (n_st == N_START);
    wire [12:0] s0_len    = (n_st == N_START) ? 13'd8 : k_len;
    wire        s0_en     = k_en || n_en;
    wire [7:0]  s0_data   = n_en ? n_data : k_data;
    wire        s0_commit = k_commit || n_commit;
    wire        s0_abort  = k_abort;

    // ------------------------------------------------------------------ test source
    wire        t_start, t_en, t_commit, t_abort, t_ok;
    wire [12:0] t_len;
    wire [7:0]  t_data;
    generate if (HAS_TEST != 0) begin : g_test
        testsrc u_ts (
            .clk(clk), .clr(rst || !stream_en || !ctrl[1]), .tlen(tlen), .trate(trate),
            .p_start(t_start), .p_len(t_len), .p_ok(t_ok), .p_en(t_en),
            .p_data(t_data), .p_commit(t_commit), .p_abort(t_abort));
    end else begin : g_notest
        assign t_start = 1'b0; assign t_en = 1'b0; assign t_commit = 1'b0; assign t_abort = 1'b0;
        assign t_len = 13'd0; assign t_data = 8'd0;
    end endgenerate

    // ------------------------------------------------------------------ packetizer
    wire [N-1:0]    p_start, p_ok, p_en, p_commit, p_abort;
    wire [13*N-1:0] p_len;
    wire [8*N-1:0]  p_data;
    assign p_start[0] = s0_start; assign p_len[12:0] = s0_len; assign p_en[0] = s0_en;
    assign p_data[7:0] = s0_data; assign p_commit[0] = s0_commit; assign p_abort[0] = s0_abort;
    assign s0_ok = p_ok[0];
    genvar gx;
    generate for (gx = 0; gx < NX; gx = gx + 1) begin : g_x
        assign p_start[1 + gx] = x_start[gx];
        assign p_len[13*(1+gx) +: 13] = x_len[13*gx +: 13];
        assign p_en[1 + gx] = x_en[gx];
        assign p_data[8*(1+gx) +: 8] = x_data[8*gx +: 8];
        assign p_commit[1 + gx] = x_commit[gx];
        assign p_abort[1 + gx] = x_abort[gx];
        assign x_ok[gx] = p_ok[1 + gx];
        assign x_drop[gx] = p_drop[1 + gx];
    end endgenerate
    generate if (NX == 0) begin : g_nox
        assign x_ok = 1'b0; assign x_drop = 1'b0;
    end endgenerate
    generate if (HAS_TEST != 0) begin : g_tp
        assign p_start[N-1] = t_start; assign p_len[13*(N-1) +: 13] = t_len; assign p_en[N-1] = t_en;
        assign p_data[8*(N-1) +: 8] = t_data; assign p_commit[N-1] = t_commit; assign p_abort[N-1] = t_abort;
        assign t_ok = p_ok[N-1];
    end else begin : g_ntp
        assign t_ok = 1'b0;
    end endgenerate

    wire       ev_rd;                         // EV_I2C: a drain byte is loaded for the I2C master
    wire [7:0] ev_q;
    wire [EV_AW:0] ev_avail;
    reg  [15:0] ev_pops;
    // pkt_in stays one instance (the dv image's hierarchy unchanged); with EV_I2C it gets no records and
    // is never enabled, so synthesis removes it, and the FX2 pins it would drive are the image's
    wire [7:0] i_fd; wire i_fd_oe, i_slwr, i_slrd, i_sloe, i_sent, i_ep; wire [1:0] i_adr;
    wire [N-1:0] i_ok, i_drop;
    pkt_in #(.N(N), .STYPES(ST_ALL[4*N-1:0]), .AWS(AW_ALL[4*N-1:0]), .DESIGN_ID(DESIGN_ID[3:0]),
             .FLUSH(FLUSH)) u_pkt (
        .clk(clk), .rst(rst), .en(stream_en && EV_I2C == 0),
        .flag_sel(fx2cfg[1:0]), .single_ep(fx2cfg[4]), .adr_force(1'b0), .adr_val(2'b00),
        .flaga(flaga), .flagb(flagb), .flagc(flagc),
        .fd_out(i_fd), .fd_oe(i_fd_oe), .slwr(i_slwr), .slrd(i_slrd), .sloe(i_sloe), .fifoadr(i_adr),
        .p_start((EV_I2C == 0) ? p_start : {N{1'b0}}), .p_len(p_len), .p_ok(i_ok), .p_en((EV_I2C == 0) ? p_en : {N{1'b0}}),
        .p_data(p_data), .p_commit((EV_I2C == 0) ? p_commit : {N{1'b0}}), .p_abort(p_abort),
        .pkt_sent(i_sent), .pkt_ep(i_ep), .p_drop(i_drop), .ep_now());
    assign fd_out = (EV_I2C == 0) ? i_fd : 8'd0;     assign fd_oe = (EV_I2C == 0) && i_fd_oe;
    assign slwr = (EV_I2C == 0) && i_slwr;          assign slrd = (EV_I2C == 0) && i_slrd;
    assign sloe = (EV_I2C == 0) && i_sloe;          assign fifoadr = (EV_I2C == 0) ? i_adr : 2'b00;
    assign pkt_sent = (EV_I2C == 0) && i_sent;      assign pkt_ep = (EV_I2C == 0) && i_ep;
    wire       e_ok, e_drop;
    wire [N-1:0] e_okv = e_ok, e_dropv = e_drop;     // stream 0 only
    assign p_ok   = (EV_I2C == 0) ? i_ok : e_okv;
    assign p_drop = (EV_I2C == 0) ? i_drop : e_dropv;
    generate if (EV_I2C != 0) begin : g_evi2c
        // stream 0 only (NX = 0, HAS_TEST = 0 in dvout): the record FIFO, drained over I2C
        rec_fifo #(.AW(EV_AW)) u_ev (
            .clk(clk), .clr(rst || !stream_en),
            .wr_start(p_start[0]), .wr_len(p_len[12:0]), .wr_ok(e_ok), .wr_en(p_en[0]), .wr_data(p_data[7:0]),
            .wr_off(13'd0), .wr_clen(13'd0), .wr_commit(p_commit[0]), .wr_abort(p_abort[0]),
            .drop(e_drop), .open(), .rd_avail(ev_avail), .rd_pop(ev_rd), .rd_q(ev_q));
    end else begin : g_noev
        assign e_ok = 1'b0; assign e_drop = 1'b0; assign ev_q = 8'd0; assign ev_avail = 0;
    end endgenerate
    // the I2C slave loads a byte only after the master acknowledged the previous one (i2c_slave.v),
    // so every pop is a byte the master gets
    assign ev_rd = (EV_I2C != 0) && rd_stb && ptr >= 8'ha0 && ev_avail != 0;
    always @(posedge clk)
        if (rst || EV_I2C == 0) ev_pops <= 16'd0;
        else if (ev_rd) ev_pops <= ev_pops + 16'd1;

    // ------------------------------------------------------------------ live bus lines (sampled, not latched)
    reg [4:0]  lines;
    reg        gnt_s;
    reg [3:0]  cbe_s;
    reg [31:0] ad_s;
    always @(posedge clk) begin
        lines <= {stop_i, devsel_i, trdy_i, irdy_i, frame_i};
        gnt_s <= gnt_i;
        cbe_s <= (LEAN != 0) ? 4'd0 : cbe_i; ad_s <= (LEAN != 0) ? 32'd0 : ad_i;
        if (rst) dvc <= 3'd0;
        else if (img_wr && img_addr == 8'h55) dvc <= img_wdata[2:0];
    end

    // ------------------------------------------------------------------ trace
    wire       tgt_oe = trdy_oe || devsel_oe || stop_oe;
    wire [7:0] tr_rd;
    wire       tr_hit;
    generate if (HAS_TRACE != 0) begin : g_tr
        dv_trace #(.AW(TRACE_AW)) u_tr (
            .clk(clk), .rst(rst),
            .samp({par_oe, par_i, dbg[5:2], dbg[1:0], blk_s, ctl[0], fault, gnt_oe, irdy_oe, frame_oe, cbe_oe, ad_oe,
                   tgt_oe, pad124, gnt_i, stop_i, devsel_i, trdy_i, irdy_i, frame_i, cbe_i, ad_i}),
            .off(off), .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .ptr(ptr),
            .rd_data(tr_rd), .rd_hit(tr_hit));
    end else begin : g_ntr
        assign tr_rd = 8'h00; assign tr_hit = 1'b0;
    end endgenerate

    // ------------------------------------------------------------------ image register reads
    always @(*) begin
        if (tr_hit) img_rd = tr_rd;
        else if (ptr >= X_LO && ptr <= X_HI) img_rd = x_rd_data;
        else if (EV_I2C != 0 && ptr >= 8'ha0) img_rd = (ev_avail != 0) ? ev_q : 8'h00;
        else case (ptr)
        8'h20: img_rd = IDENT[15:8];          // 'D'
        8'h21: img_rd = IDENT[7:0];           // 'V' (dvout: 'O')
        8'h9d: img_rd = (EV_I2C == 0) ? 8'h00 : (ev_avail > 255) ? 8'hff : ev_avail[7:0];
        8'h9e: img_rd = ev_pops[7:0];
        8'h9f: img_rd = ev_pops[15:8];
        8'h22: img_rd = HDL_REV;
        8'h23: img_rd = {HAS_TRACE != 0, HAS_TEST != 0, 3'd0, NX3};   // build options
        8'h30: img_rd = acc;
        8'h31: img_rd = donecnt;
        8'h32: img_rd = {5'd0, q_ent != 8'd0, go_ign, (acc != donecnt) || (q_ent != 8'd0)};
        8'h33: img_rd = rep[0]; 8'h34: img_rd = rep[1]; 8'h35: img_rd = rep[2]; 8'h36: img_rd = rep[3];
        8'h37: img_rd = rep[4]; 8'h38: img_rd = rep[5]; 8'h39: img_rd = rep[6]; 8'h3a: img_rd = rep[7];
        8'h3b: img_rd = {4'd0, off_why};
        8'h3c: img_rd = stat_word[7:0];
        8'h3d: img_rd = stat_word[15:8];
        8'h3e: img_rd = stat_word[23:16];
        8'h3f: img_rd = stat_word[31:24];
        8'h40: img_rd = ctl;
        8'h41: img_rd = {bar_in, 1'b1, lease_exp, 1'b0, ia2, gnt_oe, fault, blk_s};
        8'h42: img_rd = {2'd0, gnt_s, lines};
        8'h43: img_rd = {4'd0, cbe_s};
        8'h44: img_rd = ad_s[7:0];  8'h45: img_rd = ad_s[15:8]; 8'h46: img_rd = ad_s[23:16]; 8'h47: img_rd = ad_s[31:24];
        8'h54: img_rd = {6'd0, par_flip};
        8'h55: img_rd = {5'd0, dvc};
        8'h56: img_rd = q_ent;
        8'h57: img_rd = q_drops;
        8'h8e: img_rd = q_part;
        8'h8f: img_rd = {5'd0, blk_s, stream_en, ia_lvl};
        8'h90: img_rd = ev_disc[7:0];  8'h91: img_rd = ev_disc[15:8];
        8'h92: img_rd = ia_falls[7:0]; 8'h93: img_rd = ia_falls[15:8];
        8'h94: img_rd = q_cap;
        default: img_rd = 8'h00;
        endcase
    end

    // synthesis translate_off
    initial begin
        gnt_oe = 1'b0; k_commit_d = 1'b0; blk_1 = 1'b0; blk_s = 1'b0; lcnt = 0; lk = 4'd0; lt_d = 1'b0; host_off = 1'b0;
        f_st = F_IDLE; n_st = N_IDLE; n_en = 1'b0; n_commit = 1'b0; q_start = 1'b0; q_en = 1'b0; k_rep = 1'b0; gnt_mis = 1'b0;
        q_commit = 1'b0; q_abort = 1'b0; q_clr = 1'b0; fault_q = 1'b0; fault_qq = 1'b0;
    end
    // synthesis translate_on
endmodule
