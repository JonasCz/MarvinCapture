// pci_master: the PCI transaction tunnel (docs/reference/fpga-dv.md#master-the-transaction-tunnel). The host sends
// entries {op, PCI command, byte enables, address, data}; this block runs each one and returns one
// reply per entry. No init sequencer: configuration and every OHCI register access come from the host.
//
// Entry ops: 1 PCI single cycle, 2 delay (data = IFCLK cycles), 3 control write (data -> ctl_wr),
// 4 local RAM write, 5 local RAM read (the target's M4K, addr = byte address), 6 status read
// (stat_word). Anything else: reply status 6. Local RAM ops also take the bus (m_req), so the
// target is idle and its RAM port free.
//
// PCI cycles: always a single data phase (FRAME# asserted for the address clock only), IRDY#
// asserted from the first data clock, no bursts, no fast back-to-back. Sequence, with every output
// a register loaded at the edge named:
//   G      m_gnt seen: drive AD = address, C/BE# = command, FRAME# = IRDY# = 1 (one pre-drive clock,
//          plus `step` more for configuration cycles: address stepping for the resistively
//          coupled IDSEL, PCI 2.2 section 3.6.3)
//   A-1    FRAME# = 0 (so the address phase is the edge A)
//   A      FRAME# = 1, IRDY# = 0, C/BE# = ~be; AD = data (write) or released (read: turnaround)
//   D      first edge (> A) with TRDY# or STOP# asserted, or the master-abort / watchdog limit:
//          IRDY# = 1, AD, C/BE#, FRAME# released
//   D+1    IRDY# released (sustained tri-state: driven high for one clock first)
// PAR (even parity over AD[31:0] and C/BE#[3:0], one clock behind them): driven from A to A+1 for
// the address phase; on a write from A+1 to D+1 with the data's parity; on a read released at A+1
// (the target drives it one clock after its data).
// Results: TRDY# with DEVSEL# = ok (read data latched at D); STOP# without TRDY# = retry (or
// disconnect without data: same thing for a single data phase): retried automatically up to
// RETRY_MAX times with the bus released for RETRY_GAP clocks in between (the FW3226 may need it;
// a delayed read must be repeated within 2^15 clocks, which a host round trip could miss); STOP#
// without DEVSEL# = target abort; no DEVSEL# at the 5th edge after A = master abort (read data
// 0xffffffff, the PCI convention); DEVSEL# but no TRDY#/STOP# for WD_CLKS edges = watchdog: the
// master lets go and raises `wd_fault` (the core then holds the whole PCI layer off until the host
// clears the fault: a target that keeps driving must not meet our next cycle).
// Reply: tag, status, retries (saturating 255), lat = b2:0 DEVSEL# edge after A (1 fast, 2 medium,
// 3 slow, 4+ = later, 0 none), b7:3 edges from A to TRDY#/STOP# (saturating 31), data.
// Status 7 (no grant): GNT_CLKS > 0 and the arbiter did not grant the bus within GNT_CLKS clocks
// (the bus never went idle long enough): the entry gives up, nothing was driven.
//
// Two ways to be switched off (pci_core): `kill` (a fault: a readback mismatch means another driver
// on a line we drive) lets go of every pin at the next edge, even an asserted FRAME#/IRDY#. `soft`
// (the layer switched off: PA3, keep-alive, host; pci_core SOFT_OFF = 1 only) keeps the PCI rules:
// before FRAME# is asserted (S_BUS, S_STEP: FRAME#/IRDY# were driven high for at least one clock)
// everything is released at once; once the address phase has started (S_ADDR, S_DATA, S_END) the
// transaction runs to its normal end (TRDY#/STOP#, master abort or the WD_CLKS limit), IRDY# is
// driven high for one clock and released, and no Retry is repeated. The reply carries the result of
// that last attempt (status 4 if no transfer was made in time); a watchdog end under `soft` raises no
// wd_fault (pci_core has already recorded the switch-off, code 6).
module pci_master #(
    parameter integer RETRY_MAX = 255,
    parameter integer RETRY_GAP = 16,
    parameter integer WD_CLKS   = 255,
    parameter integer GNT_CLKS  = 0,      // grant timeout in clocks (S_BUS / S_LOC), 0 = wait forever
    parameter integer LOC_AW    = 7        // local RAM quadlet address width
) (
    input  wire        clk,
    input  wire        rst,
    input  wire        kill,             // fault: release everything now, refuse PCI ops
    input  wire        soft,             // switched off: end the transaction by the PCI rules (above)
    input  wire        pci_en,
    input  wire [1:0]  par_flip,         // test only (pciprobe register 54): b0 inverts the address-phase
                                         // PAR, b1 the write data's PAR, of the cycles while set
    // entry in
    input  wire        e_valid,
    output wire        e_ready,
    input  wire [7:0]  e_op,
    input  wire [3:0]  e_cmd,            // PCI command (C/BE# value in the address phase)
    input  wire [3:0]  e_be,             // byte enables, active high
    input  wire [7:0]  e_tag,
    input  wire [7:0]  e_flags,          // b0 no auto-retry, b7:4 extra address-stepping clocks
    input  wire [31:0] e_addr,
    input  wire [31:0] e_data,
    // reply out
    output reg         r_valid,
    input  wire        r_ready,
    output reg  [7:0]  r_tag,
    output reg  [7:0]  r_status,
    output reg  [7:0]  r_retries,
    output reg  [7:0]  r_lat,
    output reg  [31:0] r_data,
    // arbiter
    output reg         m_req,
    input  wire        m_gnt,
    // control / local RAM / status
    output reg         ctl_wr,
    output reg  [31:0] ctl_data,
    output reg         loc_we,
    output reg         loc_re,
    output reg  [LOC_AW-1:0] loc_addr,
    output reg  [31:0] loc_wdata,
    input  wire [31:0] loc_rdata,        // one clock after loc_re
    input  wire [31:0] stat_word,
    output reg         wd_fault,         // pulse
    // PCI pins (raw inputs sampled at the edge; registered outputs)
    input  wire [31:0] ad_i,
    input  wire        frame_n,
    input  wire        irdy_n,
    input  wire        trdy_n,
    input  wire        devsel_n,
    input  wire        stop_n,
    output reg  [31:0] ad_o,
    output reg         ad_oe,
    output reg  [3:0]  cbe_o,
    output reg         cbe_oe,
    output reg         frame_o,
    output reg         frame_oe,
    output reg         irdy_o,
    output reg         irdy_oe,
    output reg         par_o,             // PAR (master: address phase, write data phases)
    output reg         par_oe,
    output wire        busy,              // an entry is in progress (for the core's status)
    output wire [3:0]  state              // the state register (debug trace)
);
    localparam S_IDLE = 4'd0, S_BUS = 4'd1, S_STEP = 4'd2, S_ADDR = 4'd3, S_DATA = 4'd4,
               S_END = 4'd5, S_GAP = 4'd6, S_REPLY = 4'd7, S_DELAY = 4'd8, S_LOC = 4'd9,
               S_LOC2 = 4'd10, S_LREL = 4'd11;
    localparam [7:0] ST_OK = 8'd0, ST_MABORT = 8'd1, ST_TABORT = 8'd2, ST_RETRY = 8'd3,
                     ST_WD = 8'd4, ST_REFUSED = 8'd5, ST_BADOP = 8'd6, ST_NOGNT = 8'd7;

    reg [3:0]  st;
    reg [7:0]  op, flags;
    reg [3:0]  cmd, be;
    reg [31:0] addr, data;
    reg [31:0] cnt;
    reg [7:0]  nd;                // edges since the address phase
    reg [2:0]  dlat;
    reg        dseen;
    reg [7:0]  res;               // result of the PCI attempt (ST_*)
    reg        par_data;          // parity of the write data and its byte enables

    assign e_ready = (st == S_IDLE) && !rst;
    assign busy    = (st != S_IDLE);
    assign state   = st;
    wire is_write  = cmd[0];      // 0111 mem write, 1011 cfg write, 0011 io write, 1111 MWI
    // in a started transaction (FRAME# asserted or about to be at this edge's address phase)
    wire in_xact   = (st == S_ADDR) || (st == S_DATA) || (st == S_END);
    // grant timeout (S_BUS / S_LOC count in cnt, cleared on entry)
    wire gnt_to    = (GNT_CLKS > 0) && !m_gnt && (cnt[23:0] == GNT_CLKS[23:0]);

    // synthesis translate_off
    initial begin
        st = S_IDLE; ad_oe = 1'b0; cbe_oe = 1'b0; frame_oe = 1'b0; irdy_oe = 1'b0;
        frame_o = 1'b1; irdy_o = 1'b1; m_req = 1'b0; r_valid = 1'b0; par_oe = 1'b0; par_o = 1'b0;
    end
    // synthesis translate_on

    task release_all;
        begin
            ad_oe <= 1'b0; cbe_oe <= 1'b0; frame_oe <= 1'b0; frame_o <= 1'b1;
            irdy_o <= 1'b1; par_oe <= 1'b0;
        end
    endtask

    always @(posedge clk) begin
        ctl_wr <= 1'b0; loc_we <= 1'b0; loc_re <= 1'b0; wd_fault <= 1'b0;
        if (rst) begin
            st <= S_IDLE; m_req <= 1'b0; r_valid <= 1'b0;
            release_all; irdy_oe <= 1'b0;
        end else if ((kill || (soft && !in_xact)) && st != S_IDLE && st != S_REPLY) begin
            // (also ends a delay, op 2: since pciprobe revision 2)
            // fault: let go at once (no s/t/s courtesy: another driver is on a line we drive).
            // soft, before the address phase: FRAME#/IRDY# have been driven high for a clock already
            release_all; irdy_oe <= 1'b0; m_req <= 1'b0;
            r_status <= ST_WD; r_data <= 32'hffffffff; r_valid <= 1'b1; st <= S_REPLY;
        end else if (gnt_to && (st == S_BUS || st == S_LOC)) begin
            m_req <= 1'b0;                // nothing driven yet
            r_status <= ST_NOGNT; r_data <= 32'hffffffff; r_valid <= 1'b1; st <= S_REPLY;
        end else case (st)
        S_IDLE: if (e_valid) begin
            op <= e_op; cmd <= e_cmd; be <= e_be; r_tag <= e_tag; flags <= e_flags;
            addr <= e_addr; data <= e_data;
            r_retries <= 8'd0; r_lat <= 8'd0; r_data <= 32'd0; r_status <= ST_OK;
            cnt <= 32'd0;                 // grant timeout count (op 2 loads its delay below)
            case (e_op)
            8'd1: if (!pci_en || kill || soft) begin r_status <= ST_REFUSED; r_data <= 32'hffffffff; r_valid <= 1'b1; st <= S_REPLY; end
                  else begin m_req <= 1'b1; st <= S_BUS; end
            8'd2: begin cnt <= e_data; st <= S_DELAY; end
            8'd3: begin ctl_wr <= 1'b1; ctl_data <= e_data; r_valid <= 1'b1; st <= S_REPLY; end
            8'd4, 8'd5: if (!pci_en || kill || soft) begin r_status <= ST_REFUSED; r_valid <= 1'b1; st <= S_REPLY; end
                  else begin m_req <= 1'b1; st <= S_LOC; end
            8'd6: begin r_data <= stat_word; r_valid <= 1'b1; st <= S_REPLY; end
            default: begin r_status <= ST_BADOP; r_valid <= 1'b1; st <= S_REPLY; end
            endcase
        end
        S_DELAY: begin
            if (cnt == 32'd0) begin r_valid <= 1'b1; st <= S_REPLY; end
            else cnt <= cnt - 32'd1;
        end
        S_LOC: if (m_gnt) begin           // bus is ours: the target and its RAM port are idle
            loc_addr <= addr[LOC_AW+1:2]; loc_wdata <= data;
            if (op == 8'd4) loc_we <= 1'b1; else loc_re <= 1'b1;
            st <= S_LOC2; cnt <= 32'd0;
        end else cnt <= cnt + 32'd1;
        S_LOC2: begin                     // the RAM reads at the first S_LOC2 edge, data valid at the second
            if (cnt[0]) begin
                if (op == 8'd5) r_data <= loc_rdata;
                m_req <= 1'b0; r_valid <= 1'b1; st <= S_REPLY;
            end
            cnt <= cnt + 32'd1;
        end
        S_BUS: if (m_gnt) begin
            ad_o <= addr; ad_oe <= 1'b1; cbe_o <= cmd; cbe_oe <= 1'b1;
            frame_o <= 1'b1; frame_oe <= 1'b1; irdy_o <= 1'b1; irdy_oe <= 1'b1;
            cnt <= {28'd0, flags[7:4]};
            st <= S_STEP;
        end else cnt <= cnt + 32'd1;
        S_STEP: begin
            if (cnt == 32'd0) begin frame_o <= 1'b0; st <= S_ADDR; end
            else cnt <= cnt - 32'd1;
        end
        S_ADDR: begin                     // this edge is the address phase
            frame_o <= 1'b1; irdy_o <= 1'b0; cbe_o <= ~be;
            // PAR for the address phase, valid at A+1: even parity over AD and C/BE#
            par_o <= ^{addr, cmd} ^ par_flip[0]; par_oe <= 1'b1; par_data <= ^{data, ~be} ^ par_flip[1];
            if (is_write) ad_o <= data; else ad_oe <= 1'b0;
            nd <= 8'd0; dseen <= 1'b0; dlat <= 3'd0;
            st <= S_DATA;
        end
        S_DATA: begin
            nd <= nd + 8'd1;              // nd + 1 = edges after A, this one included
            // PAR from A+1: the write data's parity (held to the clock after the last data phase), or
            // released on a read (the target drives PAR one clock after its data: turnaround)
            if (nd == 8'd0) begin
                if (is_write) par_o <= par_data; else par_oe <= 1'b0;
            end
            if (!devsel_n && !dseen) begin
                dseen <= 1'b1; dlat <= (nd >= 8'd3) ? 3'd4 : nd[2:0] + 3'd1;
            end
            if ((!trdy_n && !devsel_n) || !stop_n || (devsel_n && !dseen && nd == 8'd4) ||
                (nd == WD_CLKS[7:0])) begin
                irdy_o <= 1'b1; ad_oe <= 1'b0; cbe_oe <= 1'b0; frame_oe <= 1'b0;
                st <= S_END;
                r_lat[7:3] <= (nd >= 8'd30) ? 5'd31 : nd[4:0] + 5'd1;
                if (!trdy_n && !devsel_n) begin
                    res <= ST_OK;
                    if (!is_write) r_data <= ad_i;
                end else if (!stop_n && !devsel_n) res <= ST_RETRY;
                else if (!stop_n) res <= ST_TABORT;
                else if (devsel_n && !dseen) begin res <= ST_MABORT; r_data <= 32'hffffffff; end
                else begin res <= ST_WD; r_data <= 32'hffffffff; end
            end
        end
        S_END: begin                      // IRDY# was driven high for one clock: release it
            irdy_oe <= 1'b0;
            par_oe <= 1'b0;               // a write's PAR covered the last data phase up to here
            m_req <= 1'b0;
            r_lat[2:0] <= dseen ? dlat : 3'd0;
            if (res == ST_RETRY && !flags[0] && !soft && r_retries != RETRY_MAX[7:0]) begin
                r_retries <= r_retries + 8'd1;
                cnt <= RETRY_GAP; st <= S_GAP;
            end else begin
                if (res == ST_WD && !soft) wd_fault <= 1'b1;
                r_status <= res; r_valid <= 1'b1; st <= S_REPLY;
            end
        end
        S_GAP: begin
            if (cnt == 32'd0) begin m_req <= 1'b1; st <= S_BUS; end
            else cnt <= cnt - 32'd1;
        end
        default: begin                    // S_REPLY
            if (r_ready) begin r_valid <= 1'b0; st <= S_IDLE; end
        end
        endcase
    end
endmodule
