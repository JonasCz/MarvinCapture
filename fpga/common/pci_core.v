// pci_core: the shared PCI layer of the "dv" image (docs/reference/fpga-dv.md): tunnel master,
// arbiter, target, the entry assembler (command bytes from the OUT record parser), the record
// serializer (replies and DMA-write events into one stream FIFO), the control register and the
// readback fault check. Pins are split into in / out / oe; the image top level makes the pads.
//
// Command bytes (c_*): the payload of tunnel records (rec_out tag 1), 12-byte entries:
//   0 op, 1 b7:4 byte enables (active high) b3:0 PCI command, 2 tag, 3 flags, 4-7 addr LE, 8-11 data LE
// c_start (with the record header) restarts the entry assembly, so a short record cannot shift
// the next one.
// Records out (replies and events; the p_* producer port of a rec_fifo):
//   type 1 reply  (8 bytes): tag, status, retries, lat, data u32 LE
//   type 2 event  (9 bytes): addr u32 LE, byte enables, data u32 LE      (one DMA write quadlet)
//   type 3 event+ (4 bytes): data u32 LE: address = previous event's + 4, byte enables 0xf
// Control (op 3 data): b0 PCI layer enabled, b1 GNT# parked on the FW3226, b2 target enabled,
// b3 clear the fault (not stored), b4 readback check off (debug). Reset value 0: nothing driven
// but GNT# (high).
// SOFT_OFF = 1 (dv image): `off` and the fault code 6 it leaves are a "soft" switch-off: master and
// target end what they are doing by the PCI rules (sustained tri-state lines driven high for one
// clock before release; a started master transaction runs to its end; pci_master.v, pci_target.v);
// a readback fault (codes 2-5, 7) still releases everything at once, and may replace code 6 while
// the soft end is in progress. SOFT_OFF = 0 (pciprobe, as proven): `off` lets go at once.
// IDLE_MIN: idle edges with GNT# high before the tunnel master takes the bus from a parked FW3226
// (pci_arb). GNT_CLKS > 0: an entry that is not granted the bus within GNT_CLKS clocks gives up with
// reply status 7. bar_in: the host's last configuration write to BAR0 (function 0, register 0x10)
// put BAR0 inside the target window TGT_BASE[31:18] (only with a target): a host error, flagged.
// Fault (sticky until cleared by control b3): master watchdog, or a driven pin that reads back
// different from what we drive (another driver on the line; codes 2 AD, 3 C/BE#, 4 FRAME#/IRDY#,
// 5 TRDY#/DEVSEL#/STOP#, 7 PAR). PAR: the master's (address and write data) and the target's (read
// data), each one clock behind AD (pci_master.v, pci_target.v). On a fault every PCI output enable
// drops at the next edge, GNT# goes high and PCI ops are refused (status 5).
// `off` (from the image: FX2 PA3 high, host keep-alive expired, a host "off" command, ...): while it
// is high the master and target let go at once (as on a fault), GNT# goes high and control b0 is
// cleared; if b0 was set, the fault is raised with code 6, so the host sees that the layer was
// switched off under it.
// HAS_TARGET = 0 builds no target (no M4K; TRDY#/DEVSEL#/STOP# never driven, ops 4/5 return 0, control
// b2 ignored); ALLOW_PARK = 0 ignores control b1 (GNT# is never asserted, the FW3226 can never
// master). The pciprobe bring-up image uses both.
module pci_core #(
    parameter [31:0]  TGT_BASE = 32'h0100_0000,
    parameter integer RAM_AW   = 7,
    parameter integer RETRY_MAX = 255,
    parameter integer RETRY_GAP = 16,
    parameter integer WD_CLKS   = 255,
    parameter integer IDLE_START = 16,
    parameter integer HAS_TARGET = 1,
    parameter integer ALLOW_PARK = 1,
    parameter integer SOFT_OFF   = 0,
    parameter integer IDLE_MIN   = 2,
    parameter integer GNT_CLKS   = 0,
    parameter integer IR_SINK    = 0,   // pci_target IR_SINK (dv phase 2): region 3 = the IR sink
    parameter integer IT_SRC     = 0    // pci_target IT_SRC (dvout phase 3): region-3 reads, IT writebacks
) (
    input  wire        clk,
    input  wire        rst,
    input  wire        off,             // switch the layer off now (see above)
    input  wire [1:0]  par_flip,        // test only: invert the master's address (b0) / write data (b1) PAR
    // command bytes
    input  wire        c_start,
    input  wire        c_valid,
    input  wire [7:0]  c_data,
    output wire        c_ready,
    // record producer port (rec_fifo)
    output wire        p_start,
    output wire [12:0] p_len,
    input  wire        p_ok,
    output reg         p_en,
    output reg  [7:0]  p_data,
    output reg         p_commit,
    output wire        p_abort,
    // synthesized region of the target
    output wire [15:2] syn_addr,
    input  wire [31:0] syn_data,
    // IR sink (IR_SINK = 1; pci_target.v): ir_we = a region-3 write quadlet (data on ad_i), accepted
    // only while ir_ready; wb_drop = swallow region-0 writes below 0x100 (descriptor writebacks)
    input  wire        ir_ready,
    output wire        ir_we,
    input  wire        wb_drop,
    // IT_SRC = 1 (pci_target.v): syn_rgn = the region of syn_addr, wb_we = an IT status writeback
    // (region 0, >= 0x1000; data on ad_i, address in syn_addr) unless wb_fwd; tgt_active = the target
    // is in a cycle (decode to end)
    output wire [1:0]  syn_rgn,
    input  wire        wb_fwd,
    output wire        wb_we,
    output wire        tgt_active,
    output wire        tgt_ad_oe,       // the target drives AD (read data), rises at A+1 of a claimed read
    // the image's share of the target RAM (pci_target xm_*); xm_free = a write outside a claimed read may go
    input  wire [RAM_AW-1:0] xm_ra,
    input  wire        xm_we,
    input  wire [RAM_AW-1:0] xm_wa,
    input  wire [31:0] xm_wd,
    input  wire [3:0]  xm_be,
    output wire [31:0] xm_q,
    output wire        xm_free,
    // status
    output wire [31:0] stat_word,
    output reg         fault,
    output reg  [7:0]  ctl,
    output reg         bar_in,          // BAR0 configured inside the target window (see above)
    output wire [5:0]  dbg,             // {master state[3:0], arbiter state[1:0]} (trace)
    // PCI pins
    input  wire [31:0] ad_i,
    output wire [31:0] ad_o,
    output wire        ad_oe,
    input  wire [3:0]  cbe_i,
    output wire [3:0]  cbe_o,
    output wire        cbe_oe,
    input  wire        frame_i,
    output wire        frame_o,
    output wire        frame_oe,
    input  wire        irdy_i,
    output wire        irdy_o,
    output wire        irdy_oe,
    input  wire        trdy_i,
    output wire        trdy_o,
    output wire        trdy_oe,
    input  wire        devsel_i,
    output wire        devsel_o,
    output wire        devsel_oe,
    input  wire        stop_i,
    output wire        stop_o,
    output wire        stop_oe,
    input  wire        par_i,
    output wire        par_o,
    output wire        par_oe,
    output wire        gnt_o
);
    assign p_abort = 1'b0;
    reg  [3:0] fault_code;
    // soft: switched off (off, or the code 6 it left); hard: any other fault (or everything, SOFT_OFF 0)
    wire soft    = (SOFT_OFF != 0) && (off || (fault && fault_code == 4'd6));
    wire hard    = (SOFT_OFF != 0) ? (fault && fault_code != 4'd6) : (fault || off);
    wire kill    = fault || off;        // arbiter: GNT# high, no grant
    wire pci_en  = ctl[0];
    wire park_fw = ctl[1];
    wire tgt_en  = ctl[2];
    wire chk_off = ctl[4];

    // ---------------------------------------------------------------- entry assembler
    reg [95:0] ent;
    reg [3:0]  eidx;
    wire       e_valid = (eidx == 4'd12);
    wire       e_ready;
    assign c_ready = !e_valid;
    always @(posedge clk) begin
        if (rst || c_start) eidx <= 4'd0;
        else if (e_valid) begin if (e_ready) eidx <= 4'd0; end
        else if (c_valid) begin ent <= {c_data, ent[95:8]}; eidx <= eidx + 4'd1; end
    end
    // ent[7:0] = byte 0 once 12 bytes are in

    // ---------------------------------------------------------------- blocks
    wire        m_req, m_gnt, fw_may;
    wire [1:0]  arb_state;
    wire        r_valid; reg r_ready;
    wire [7:0]  r_tag, r_status, r_retries, r_lat;
    wire [31:0] r_data;
    wire        ctl_wr; wire [31:0] ctl_data;
    wire        loc_we, loc_re; wire [RAM_AW-1:0] loc_addr; wire [31:0] loc_wdata, loc_rdata;
    wire        wd_fault, m_busy;
    wire [31:0] m_ad_o; wire m_ad_oe;
    wire [31:0] t_ad_o; wire t_ad_oe;
    wire        m_par_o, m_par_oe, t_par_o, t_par_oe;
    wire        ev_valid; reg ev_take;
    wire [31:0] ev_addr, ev_data; wire [3:0] ev_be;
    wire [15:0] n_reads, n_writes, n_retries;
    wire        t_active;
    wire [3:0]  m_state;
    assign dbg = {m_state, arb_state};

    pci_arb #(.IDLE_START(IDLE_START), .IDLE_MIN(IDLE_MIN)) u_arb (
        .clk(clk), .rst(rst), .en(pci_en), .park_fw(park_fw), .fault(kill),
        .frame_n(frame_i), .irdy_n(irdy_i), .trdy_n(trdy_i), .devsel_n(devsel_i), .stop_n(stop_i),
        .m_req(m_req), .m_gnt(m_gnt), .gnt_n(gnt_o), .fw_may_master(fw_may), .state(arb_state));

    pci_master #(.RETRY_MAX(RETRY_MAX), .RETRY_GAP(RETRY_GAP), .WD_CLKS(WD_CLKS), .GNT_CLKS(GNT_CLKS),
                 .LOC_AW(RAM_AW)) u_m (
        .clk(clk), .rst(rst), .kill(hard), .soft(soft), .pci_en(pci_en), .par_flip(par_flip),
        .e_valid(e_valid), .e_ready(e_ready), .e_op(ent[7:0]), .e_cmd(ent[11:8]), .e_be(ent[15:12]),
        .e_tag(ent[23:16]), .e_flags(ent[31:24]), .e_addr(ent[63:32]), .e_data(ent[95:64]),
        .r_valid(r_valid), .r_ready(r_ready), .r_tag(r_tag), .r_status(r_status),
        .r_retries(r_retries), .r_lat(r_lat), .r_data(r_data),
        .m_req(m_req), .m_gnt(m_gnt),
        .ctl_wr(ctl_wr), .ctl_data(ctl_data),
        .loc_we(loc_we), .loc_re(loc_re), .loc_addr(loc_addr), .loc_wdata(loc_wdata), .loc_rdata(loc_rdata),
        .stat_word(stat_word), .wd_fault(wd_fault),
        .ad_i(ad_i), .frame_n(frame_i), .irdy_n(irdy_i), .trdy_n(trdy_i), .devsel_n(devsel_i), .stop_n(stop_i),
        .ad_o(m_ad_o), .ad_oe(m_ad_oe), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_o(frame_o), .frame_oe(frame_oe), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .par_o(m_par_o), .par_oe(m_par_oe), .busy(m_busy),
        .state(m_state));

    generate if (HAS_TARGET != 0) begin : g_tgt
    pci_target #(.TGT_BASE(TGT_BASE), .RAM_AW(RAM_AW), .IR_SINK(IR_SINK), .IT_SRC(IT_SRC)) u_t (
        .clk(clk), .rst(rst), .kill(hard), .soft(soft), .en(tgt_en && fw_may && pci_en),
        .ad_i(ad_i), .cbe_i(cbe_i), .frame_n(frame_i), .irdy_n(irdy_i),
        .ad_o(t_ad_o), .ad_oe(t_ad_oe), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_o(devsel_o), .devsel_oe(devsel_oe), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_o(t_par_o), .par_oe(t_par_oe),
        .syn_addr(syn_addr), .syn_rgn(syn_rgn), .syn_data(syn_data),
        .loc_we(loc_we), .loc_re(loc_re), .loc_addr(loc_addr), .loc_wdata(loc_wdata), .loc_rdata(loc_rdata),
        .ev_valid(ev_valid), .ev_take(ev_take), .ev_addr(ev_addr), .ev_be(ev_be), .ev_data(ev_data),
        .ir_ready((IR_SINK != 0) ? ir_ready : 1'b0), .ir_we(ir_we), .wb_drop((IR_SINK != 0) ? wb_drop : 1'b0),
        .wb_fwd((IT_SRC != 0) ? wb_fwd : 1'b0), .wb_we(wb_we),
        .xm_ra(xm_ra), .xm_we(xm_we), .xm_wa(xm_wa), .xm_wd(xm_wd), .xm_be(xm_be), 
        .n_reads(n_reads), .n_writes(n_writes), .n_retries(n_retries), .active(t_active));
    end else begin : g_notgt
        assign t_ad_o = 32'd0; assign t_ad_oe = 1'b0;
        assign trdy_o = 1'b1; assign trdy_oe = 1'b0; assign devsel_o = 1'b1; assign devsel_oe = 1'b0;
        assign stop_o = 1'b1; assign stop_oe = 1'b0;
        assign t_par_o = 1'b0; assign t_par_oe = 1'b0;
        assign syn_addr = 14'd0; assign loc_rdata = 32'd0;
        assign ev_valid = 1'b0; assign ev_addr = 32'd0; assign ev_be = 4'd0; assign ev_data = 32'd0;
        assign n_reads = 16'd0; assign n_writes = 16'd0; assign n_retries = 16'd0; assign t_active = 1'b0;
        assign ir_we = 1'b0; assign syn_rgn = 2'd0; assign wb_we = 1'b0;
    end endgenerate
    assign tgt_active = t_active;
    assign xm_q = loc_rdata;
    assign xm_free = !t_active && !loc_we;
    assign tgt_ad_oe = t_ad_oe;

    // AD is the only pin with two possible drivers inside the FPGA; the arbiter keeps them apart
    // (without a target: the master's registers straight to the pads, so they fit the IOE registers)
    assign ad_o  = (HAS_TARGET != 0 && !m_ad_oe) ? t_ad_o : m_ad_o;
    assign ad_oe = m_ad_oe || t_ad_oe;
    assign par_o  = (HAS_TARGET != 0 && !m_par_oe) ? t_par_o : m_par_o;
    assign par_oe = m_par_oe || t_par_oe;

    // ---------------------------------------------------------------- control + fault
    // readback: a pin we drove during the clock before this edge must read what we drove
    wire mis_ad   = ad_oe && (ad_i != ad_o);
    wire mis_cbe  = cbe_oe && (cbe_i != cbe_o);
    wire mis_fi   = (frame_oe && (frame_i != frame_o)) || (irdy_oe && (irdy_i != irdy_o));
    wire mis_par  = par_oe && (par_i != par_o);
    wire mis_tgt  = (trdy_oe && (trdy_i != trdy_o)) || (devsel_oe && (devsel_i != devsel_o)) ||
                    (stop_oe && (stop_i != stop_o));
    always @(posedge clk) begin
        if (rst) begin
            ctl <= 8'd0; fault <= 1'b0; fault_code <= 4'd0;
        end else begin
            if (ctl_wr) ctl <= {3'd0, ctl_data[4], 1'b0, (HAS_TARGET != 0) && ctl_data[2],
                                (ALLOW_PARK != 0) && ctl_data[1], ctl_data[0]};
            if (off) ctl[0] <= 1'b0;
            if (off && ctl[0] && !fault) begin
                fault <= 1'b1; fault_code <= 4'd6;
            end else if (ctl_wr && ctl_data[3]) begin
                fault <= 1'b0; fault_code <= 4'd0;
            end else if (!fault || (SOFT_OFF != 0 && fault_code == 4'd6)) begin
                // (SOFT_OFF: a readback fault during the soft end replaces code 6 and releases at once)
                if (wd_fault && !fault)          begin fault <= 1'b1; fault_code <= 4'd1; end
                else if (!chk_off && mis_ad)     begin fault <= 1'b1; fault_code <= 4'd2; end
                else if (!chk_off && mis_cbe)    begin fault <= 1'b1; fault_code <= 4'd3; end
                else if (!chk_off && mis_fi)     begin fault <= 1'b1; fault_code <= 4'd4; end
                else if (!chk_off && mis_tgt)    begin fault <= 1'b1; fault_code <= 4'd5; end
                else if (!chk_off && mis_par)    begin fault <= 1'b1; fault_code <= 4'd7; end
            end
        end
    end
    // BAR0 placement check: the last configuration write (cmd 1011) to function 0 register 0x10
    always @(posedge clk) begin
        if (rst || HAS_TARGET == 0) bar_in <= 1'b0;
        else if (e_valid && e_ready && ent[7:0] == 8'd1 && ent[11:8] == 4'b1011 && ent[42:32] == 11'h010)
            bar_in <= (ent[95:82] == TGT_BASE[31:18]);
    end
    assign stat_word = {n_reads[7:0], n_writes[7:0], n_retries[7:0],
                        t_active, arb_state, fault, fault_code};

    // ---------------------------------------------------------------- record serializer
    localparam Z_IDLE = 2'd0, Z_ARM = 2'd1, Z_WR = 2'd2;
    reg [1:0]  zst;
    reg [87:0] zb;              // record bytes, byte 0 in [7:0]
    reg [3:0]  zlen, zi;        // total record bytes, index
    reg [31:0] last_ev;
    reg        last_ok;
    assign p_len   = {9'd0, zlen};
    assign p_start = (zst == Z_ARM) && p_ok;
    wire   cont    = last_ok && (ev_be == 4'hf) && (ev_addr == last_ev + 32'd4);

    // synthesis translate_off
    initial begin zst = Z_IDLE; p_en = 1'b0; p_commit = 1'b0; r_ready = 1'b0; ev_take = 1'b0; end
    // synthesis translate_on

    always @(posedge clk) begin
        r_ready <= 1'b0; ev_take <= 1'b0; p_en <= 1'b0; p_commit <= 1'b0;
        if (rst) begin
            zst <= Z_IDLE; last_ok <= 1'b0;
        end else case (zst)
        Z_IDLE: begin
            if (r_valid && !r_ready) begin
                zb <= {8'd0, r_data, r_lat, r_retries, r_status, r_tag, 8'd8, 8'h10};
                zlen <= 4'd10; r_ready <= 1'b1; zst <= Z_ARM;
            end else if (ev_valid && !ev_take) begin
                if (cont) begin
                    zb <= {40'd0, ev_data, 8'd4, 8'h30}; zlen <= 4'd6;
                end else begin
                    zb <= {ev_data, 4'd0, ev_be, ev_addr, 8'd9, 8'h20}; zlen <= 4'd11;
                end
                last_ev <= ev_addr; last_ok <= (ev_be == 4'hf);
                ev_take <= 1'b1; zst <= Z_ARM;
            end
        end
        Z_ARM: if (p_ok) begin zi <= 4'd0; zst <= Z_WR; end
        default: begin
            p_en <= 1'b1; p_data <= zb[7:0]; zb <= {8'd0, zb[87:8]};
            zi <= zi + 4'd1;
            if (zi == zlen - 4'd1) begin p_commit <= 1'b1; zst <= Z_IDLE; end
        end
        endcase
    end

    // synthesis translate_off
    always @(posedge clk) if (m_ad_oe && t_ad_oe) begin
        $display("ERROR pci_core: master and target both enable AD at %0t", $time);
    end
    // synthesis translate_on
endmodule
