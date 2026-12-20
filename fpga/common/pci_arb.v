// pci_arb: PCI arbiter for the FPGA-as-host on the Marvin boards (docs/reference/fpga-dv.md#arbiter-and-gnt-parking).
// Two bus masters: the FPGA's own tunnel master (m_req / m_gnt) and the FW3226 (GNT# on
// pad 125). REQ# of the FW3226 is not wired, so the FW3226 can only master while its GNT# is
// asserted: when `park_fw` is set, GNT# is parked on the FW3226 whenever the tunnel master does not
// need the bus. When `park_fw` is clear (the reset state) GNT# stays deasserted and the FW3226 can
// never start a transaction.
//
// All inputs are the raw pins sampled at the clock edge (the PCI convention). gnt_n is a register
// (an IOE output register; the pad is always driven).
//
// Taking the bus from the FW3226 (state REVOKE): GNT# is deasserted, then the bus must be seen idle
// (FRAME# and IRDY# deasserted, and the target signals too) at IDLE_MIN consecutive edges at which
// GNT# was already deasserted on the pin. The FW3226 samples GNT# deasserted at the first of those
// edges, so it cannot start after it; if it had started at the edge before, FRAME# is asserted at
// the first counted edge and the count restarts. A parked FW3226 releases AD/C/BE# after the first
// counted edge, so with IDLE_MIN = 2 the bus has had a full turnaround clock before m_gnt is set,
// and the master's first drive comes one more clock later. The FW3226 drives PAR one clock behind
// AD/C/BE# while parked, so PAR is free one counted edge later. IDLE_MIN is a parameter of pci_core
// (pciprobe 2, the proven value; the dv image 4, margin for the first runs against the real chip).
//
// `en` = 0 or `fault`: GNT# deasserted, m_gnt never set. After `en` rises the bus must be idle for
// IDLE_START edges first (the "never drive until observed idle" rule).
module pci_arb #(
    parameter integer IDLE_MIN   = 2,
    parameter integer IDLE_START = 16
) (
    input  wire clk,
    input  wire rst,
    input  wire en,              // PCI layer enabled (control bit)
    input  wire park_fw,         // GNT# parked on the FW3226 when the tunnel master is idle
    input  wire fault,           // sticky bus fault: everything released
    input  wire frame_n,         // raw pins
    input  wire irdy_n,
    input  wire trdy_n,
    input  wire devsel_n,
    input  wire stop_n,
    input  wire m_req,           // tunnel master wants the bus (held until it has released every pin)
    output reg  m_gnt,           // tunnel master may drive (bus idle, FW3226 off the bus)
    output reg  gnt_n,           // to the FW3226 (pad 125)
    output wire fw_may_master,   // the FW3226 may be mastering: our target may claim cycles
    output reg  [1:0] state
);
    localparam A_OFF = 2'd0, A_FW = 2'd1, A_REVOKE = 2'd2, A_M = 2'd3;
    wire idle = frame_n && irdy_n && trdy_n && devsel_n && stop_n;
    reg [4:0] icnt;              // consecutive idle edges with GNT# deasserted on the pin
    reg       started;           // IDLE_START satisfied since en rose

    assign fw_may_master = (state == A_FW) || (state == A_REVOKE);

    // synthesis translate_off
    initial begin gnt_n = 1'b1; m_gnt = 1'b0; state = A_OFF; icnt = 5'd0; started = 1'b0; end
    // synthesis translate_on

    always @(posedge clk) begin
        // idle counter: counts edges at which GNT# was deasserted during the clock before (gnt_n is
        // the value on the pin until this edge's update) and the bus is idle
        if (!gnt_n || !idle) icnt <= 5'd0;
        else if (icnt != 5'd31) icnt <= icnt + 5'd1;

        if (rst || !en || fault) begin
            gnt_n <= 1'b1; m_gnt <= 1'b0; state <= A_OFF;
            if (rst || !en) started <= 1'b0;
        end else begin
            if (icnt >= IDLE_START - 1) started <= 1'b1;
            case (state)
            A_OFF: begin
                if (m_req) begin
                    if (started && gnt_n && idle && icnt >= IDLE_MIN - 1) begin
                        m_gnt <= 1'b1; state <= A_M;
                    end
                end else if (park_fw && started) begin
                    gnt_n <= 1'b0; state <= A_FW;
                end
            end
            A_FW: begin
                if (m_req || !park_fw) begin
                    gnt_n <= 1'b1; state <= A_REVOKE;
                end
            end
            A_REVOKE: begin
                // counted edges need GNT# already high on the pin (gnt_n == 1 here)
                if (idle && icnt >= IDLE_MIN - 1) begin
                    if (m_req) begin m_gnt <= 1'b1; state <= A_M; end
                    else state <= A_OFF;
                end
            end
            default: begin   // A_M
                if (!m_req) begin
                    m_gnt <= 1'b0;
                    state <= A_OFF;          // A_OFF re-parks on the FW3226 next edge if park_fw
                end
            end
            endcase
        end
    end
endmodule
