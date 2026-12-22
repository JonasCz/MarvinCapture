// tb_acap: the whole acap image against fx2_model, an I2C master, a VPO stimulus file and an AC'97
// codec model, the FX2's CPU (acap_cpu_model.v). Checked offline by check_acap.py (packets.txt + the stimulus).
//
// plusargs: +stim=FILE   bytes for VPO, one per LLC, from just before the streams are switched on
//                        (none: VPO = 0x80, e.g. with the generator)
//           +audio=FILE  s16 L, R per AC-link frame for the codec model (none: a counter pattern)
//           +mode=HEX    image register 20 (default 00)    +line=N  register 21-22 (default 1440)
//           +lpairs=N    register 23-24 line_pairs (default: keep 864)
//           +rawp4=N     register 2b raw_pairs / 4 (default: keep 108)  +run=US  streaming time (default 50000)
//           +stall_at=US +stall=US  host stall (nothing taken from EP2, EP6, EP1) after stall_at us of streaming;
//                        +stall_n=N +stall_gap=US  N of them, US apart (default 1)
//           +cut_sweep=N a late cut (`room` forced low) in every 4th record with video, its place moving by N
//                        from record to record: 64 .. 1 input bytes before the record's last one, then
//                        0 .. 95 clocks after its end (the coder drains), and again
//           (DIRECT = 1: audio straight into EP6, video on EP2 only (register 05 b4 = 1); no CPU)
//           +cpu_busy_at=US +cpu_busy=US  the FX2's CPU serves no audio meanwhile
//           +cpu_hang=N +cpu_hang_us=US   the CPU stops in the handshake of its N-th packet (PA7 high)
//           +inv=N       codec marks slots 3/4 invalid in frames N..N+4
//           +restart=US  streams off and on again after US of streaming (a new session)
//           +coder=HEX   register 2a (araw's coder: b1:0 level, b2 NTSC chroma, b3 Y = 2nd byte)
//           +coder_at=US register 2a = +coder only after US of streaming (the host's start: coder
//                        off until it knows the Y / C phase)
//           +llc_glitch=N an extra LLC edge at the FPGA pin (a 3 ns pulse in the low phase) every N
//                        LLC periods (the 500's glitch, docs/reference/fpga-acap.md#yc-order); the SAA7113 side
//                        (the VPO stimulus) does not see it
//           +llc_miss=N  one LLC rising edge missing at the FPGA pin every N periods
//           +llc_stop_at=US +llc_stop=US  LLC stops (low) for US after US of streaming (SAA7113 reset)
//           (DIAG = 1, acap_diag:) +inject=HEX register 3c (FD injector) before the stream
//           +llc_jump=N +jump_k=K the step detector's edge counter alone jumps by K every N periods
//           +dthresh=N register 39 (detection threshold)   +trig_man=US a manual trace trigger (3a b1)
//           after US of streaming. The bench logs each injected LLC edge fault with the LLC side's
//           period index and edge count (GLITCH / MISS p dbc), arms the trace (3a = 0d) before the
//           stream, reads 36-3c and one trace page over I2C after it (REG / TPAGE lines) and dumps the
//           whole ring (TRACE lines, by hierarchy) for check_acapdiag.py.
//           AC-link (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk): +bclk_hi=PS BIT_CLK high time (default half of 81.38 ns;
//           EMP202 36-45 ns) +bclk_jit=PS random +-jitter per half period +bclk_seed=N;
//           +runt_every=N one runt pulse on BIT_CLK at the FPGA pin only (the codec does not see it) in
//           every N-th codec frame, at frame bits 10, 30, 60, 85, 150 in turn (+runt_bits=B: always B),
//           +runt_w=PS its width (default 3000), in BIT_CLK's low phase (a false rising edge); logged
//           as RUNT <codec frame> <bit>; +runt_sweep=1 puts it 1..18 ns before the next rising edge
//           instead; +dip_every=N a dip (low for +runt_w) 0..20 ns after a rising edge, logged DIP;
//           +bclk_stop_hi=1 the pin floats high while the codec's BIT_CLK is stopped; +sdi_tco=PS the
//           codec's SDATA_IN clock-to-output (default 5000). +tco=PS: SYNC / SDATA_OUT reach the codec this much after the
//           FPGA's register (default 13000: the STA's ifclk / ac_bitclk -> pad times); the bench checks
//           the codec's 10 ns setup / hold at its falling edges (ERROR ... SETUP / HOLD).
// LLC_PLL (parameter): the image's LLC clock direct from the pin (0, the default images) or through
// PLL1 (1, the _pll images; acap_pll_model.v);
// SLIP_GUARD: araw's raw slip guard (acap_llc.v) built (1) or not.
// Writes packets.txt (fx2_model) and tb.txt (LLCSTART, codec frame counts, registers at the end).
`timescale 1ns/1ps
module tb_acap;
    localparam integer IFCLK_MHZ = 48;
    parameter integer HOST_CYC  = 600;       // IFCLK per packet the host takes (600 at 48 MHz = 41 MB/s)
    // the image: acap (defaults: design 2, BT.656 + generator) or araw (DESIGN=4 HAS_656=0 HAS_RAW=1
    // HAS_GEN=0: raw + line coder); line-coder build options as the images have them
    parameter integer DESIGN = 2, HAS_656 = 1, HAS_GEN = 1, HAS_RAW = 0;
    parameter integer CODER_2D = 1, CODER_CSETS = 3, CODER_DECI = 1;
    parameter integer LLC_PLL = 0, SLIP_GUARD = 1;
    parameter integer DIAG = 0;
    parameter integer DIRECT = 0;
    localparam T = 1250;                     // quarter of a 200 kHz I2C bit
    localparam real IFH = 500.0 / IFCLK_MHZ;
    reg ifclk = 0, llc = 0, bclk_osc = 0;
    always #(IFH) ifclk = ~ifclk;
    // LLC: 27 MHz, or off by +llc_ppm=N (parts per million, may be negative) with a random jitter of
    // +-llc_jit=PS picoseconds per half period (+llc_seed=N): every LLC / IFCLK phase, not just the
    // 9:16 grid of the exact ratio (hardware: LLC is line-locked, IFCLK the FX2's crystal)
    integer llc_ppm = 0, llc_jit = 0, llc_seed = 1;
    real    llc_half = 18.5185;
    initial begin
        if (!$value$plusargs("llc_ppm=%d", llc_ppm)) llc_ppm = 0;
        if (!$value$plusargs("llc_jit=%d", llc_jit)) llc_jit = 0;
        if (!$value$plusargs("llc_seed=%d", llc_seed)) llc_seed = 1;
        llc_half = 18.5185 * (1.0 + llc_ppm / 1000000.0);
    end
    reg llc_stopped = 0;
    always begin
        if (llc_jit != 0) #(llc_half + ($random(llc_seed) % (llc_jit + 1)) / 1000.0); else #(llc_half);
        if (llc_stopped && !llc) wait (!llc_stopped);
        llc = ~llc;
    end
    // the FPGA's LLC pin: the SAA7113's LLC plus injected glitch edges / minus suppressed edges
    integer llc_glitch = 0, llc_miss = 0, n_glitch = 0, n_miss = 0, lp_cnt = 0;
    reg gl = 0, sup = 0;
    wire llc_pin = (llc && !sup) || gl;
    initial begin
        if (!$value$plusargs("llc_glitch=%d", llc_glitch)) llc_glitch = 0;
        if (!$value$plusargs("llc_miss=%d", llc_miss)) llc_miss = 0;
    end
    integer fh;
    // powers up 0 on the FPGA (ALLOW_POWER_UP_DONT_CARE OFF)
    initial dut.u_ac97.crw = 1'b0;           // SDATA_OUT's command slot bits
    // DIAG: the LLC side's period index (period starts since its reset) for the fault log
    integer np = 0;
    generate if (DIAG != 0) begin : g_np
        always @(dut.pst_tog) if (!dut.llc_hold) np = np + 1;
        always @(posedge dut.llc_hold) np = 0;
        // +llc_jump=N +jump_k=K: every N LLC periods the edge counter of the step detector alone
        // (acap.v lgray) advances by K extra counts, the data path does not: a large step (a burst of
        // K edges seen only by the counter, or a partially clocked binary counter as before the true
        // Gray counter). Detected with D = K B (D8 saturates at 127); L nominal, dN = L + K.
        integer llc_jump = 0, jump_k = 9, ljc = 0;
        reg [3:0] jb;
        initial begin
            if (!$value$plusargs("llc_jump=%d", llc_jump)) llc_jump = 0;
            if (!$value$plusargs("jump_k=%d", jump_k)) jump_k = 9;
        end
        always @(negedge llc) if (llc_jump != 0) begin
            ljc = ljc + 1;
            if (ljc % llc_jump == llc_jump / 3) begin
                jb = {dut.g_diag.lgray[3], ^dut.g_diag.lgray[3:2], ^dut.g_diag.lgray[3:1], ^dut.g_diag.lgray[3:0]} + jump_k;
                dut.g_diag.lgray = jb ^ (jb >> 1);
                if (!dut.llc_hold) $fwrite(fh, "JUMP %0d %0d %0d\n", np, dut.u_llc.dbc, jump_k);
            end
        end
    end endgenerate
    always @(negedge llc) begin
        lp_cnt = lp_cnt + 1;
        sup = 0;
        if (llc_miss != 0 && lp_cnt % llc_miss == llc_miss / 2) begin
            sup = 1; n_miss = n_miss + 1;
            if (DIAG != 0 && !dut.llc_hold) $fwrite(fh, "MISS %0d %0d\n", np, dut.u_llc.dbc);
        end
        if (llc_glitch != 0 && lp_cnt % llc_glitch == 0) begin
            #(llc_half / 2.0 + (lp_cnt % 7)) gl = 1;  // somewhere in the low phase
            if (DIAG != 0 && !dut.llc_hold) $fwrite(fh, "GLITCH %0d %0d\n", np, dut.u_llc.dbc);
            #3 gl = 0; n_glitch = n_glitch + 1;
        end
    end
    // BIT_CLK: 81.38 ns (562.5 LLC per 256 BIT_CLK, as on the board), high time +bclk_hi, jitter +bclk_jit
    integer bclk_hi = 40690, bclk_jit = 0, bclk_seed = 7;
    initial begin
        if (!$value$plusargs("bclk_hi=%d", bclk_hi)) bclk_hi = 40690;
        if (!$value$plusargs("bclk_jit=%d", bclk_jit)) bclk_jit = 0;
        if (!$value$plusargs("bclk_seed=%d", bclk_seed)) bclk_seed = 7;
    end
    always begin
        #((bclk_osc ? bclk_hi : 81380 - bclk_hi) / 1000.0 +
          (bclk_jit != 0 ? ($random(bclk_seed) % (bclk_jit + 1)) / 1000.0 : 0.0));
        bclk_osc = ~bclk_osc;
    end

    wire flaga, flagb, flagc, flagd, pa7;    // (the image gets PA7 as FLAGD; the model's flagd is unused)
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    wire [7:0] fd; wire slrd, slwr, sloe, pktend; wire [1:0] fifoadr;
    reg  pa3 = 0;
    reg  [7:0] vpo = 8'h80;
    wire sdo, sync;
    reg  sdi = 0;
    reg  stall = 0;
    // codec RESET# (FX2 PD3 on the board): BIT_CLK stops while it is low; SYNC or SDATA_OUT high at
    // its release puts the EMP202 into a test mode in which BIT_CLK does not start (AC'97 2.x 5.2;
    // hardware 2026-12-18: BIT_CLK missing after 5 of ~40 resets). Changes on BIT_CLK low phases.
    reg  codec_rstn = 1, codec_test = 0, codec_run = 1;
    always @(negedge bclk_osc) codec_run <= codec_rstn && !codec_test;
    always @(posedge codec_rstn) if (sync === 1'b1 || sdo === 1'b1) begin
        codec_test = 1; $display("  codec: RESET# released with SYNC %b SDATA_OUT %b: test mode, no BIT_CLK", sync, sdo);
    end
    wire bclk = bclk_osc && codec_run;
    // the FPGA's BIT_CLK pin: the codec's BIT_CLK plus injected runts (+runt_every) and dips
    // (+dip_every); +bclk_stop_hi: the pin reads high while the codec's BIT_CLK is stopped (floating)
    reg  runt = 0, dip = 0;
    integer stop_hi = 0;
    initial if (!$value$plusargs("bclk_stop_hi=%d", stop_hi)) stop_hi = 0;
    wire bclk_pin = codec_run ? (bclk && !dip) || runt : stop_hi != 0;
    // SYNC / SDATA_OUT as the codec sees them (+tco after the FPGA's registers)
    integer tco = 13000;
    initial if (!$value$plusargs("tco=%d", tco)) tco = 13000;
    reg sync_c = 0, sdo_c = 0;
    always @(sync) sync_c <= #(tco / 1000.0) sync;
    always @(sdo)  sdo_c  <= #(tco / 1000.0) sdo;
    // the codec's setup / hold (EMP202: 10 / 10 ns at its falling edge), from the stream start on; a
    // pad change made by the AC-link gate (register 20 b6, an I2C write: asynchronous to BIT_CLK by
    // design, only around the codec's RESET#) is not a link output and not checked
    realtime t_cfall = -1000.0, t_cchg = -1000.0, t_gate = -1000.0;
    always @(dut.r_mode[6]) t_gate = $realtime + tco / 1000.0;
    integer n_setup = 0, n_hold = 0;
    reg chk_on = 0, runt_on = 0;
    always @(sync_c or sdo_c) begin
        t_cchg = $realtime;
        if (chk_on && codec_run && t_cchg - t_cfall < 10.0 && (t_cchg - t_gate > 0.5 || t_cchg - t_gate < -0.5)) begin
            n_hold = n_hold + 1;
            if (n_hold <= 5) $display("ERROR AC-link HOLD: SYNC / SDATA_OUT changed %0.1f ns after the codec's falling edge", t_cchg - t_cfall);
        end
    end
    always @(negedge bclk) begin
        t_cfall = $realtime;
        if (chk_on && t_cfall - t_cchg < 10.0 && (t_cchg - t_gate > 0.5 || t_cchg - t_gate < -0.5)) begin
            n_setup = n_setup + 1;
            if (n_setup <= 5) $display("ERROR AC-link SETUP: SYNC / SDATA_OUT changed %0.1f ns before the codec's falling edge", t_cfall - t_cchg);
        end
    end
    integer fails = 0, j;
    integer coder = 0, coder_at = -1;
    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];

    acap #(.DESIGN(DESIGN), .HAS_656(HAS_656), .HAS_GEN(HAS_GEN),
           .HAS_RAW(HAS_RAW), .CODER_2D(CODER_2D),
           .CODER_CSETS(CODER_CSETS), .CODER_DECI(CODER_DECI), .LLC_PLL(LLC_PLL), .SLIP_GUARD(SLIP_GUARD),
           .DIAG(DIAG), .CODER_A(DIAG != 0 ? 0 : 1)) dut (
        .ifclk(ifclk), .llc(llc_pin), .ac_bitclk(bclk_pin), .fd(fd), .slrd(slrd), .slwr(slwr), .sloe(sloe),
        .fifoadr(fifoadr), .pktend(pktend), .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(pa7),
        .fx2_pa3(pa3), .vpo(vpo), .ac_sdata_out(sdo), .ac_sdata_in(sdi), .ac_sync(sync),
        .i2c_scl(m_scl), .i2c_sda(sda));

    // the CPU route: PA7 is the FX2's FLAGD pin; SLRD is read by the CPU only (IN endpoints ignore it)
    reg  cpu_on = 0, cpu_busy = 0;
    integer hang_n = 0, hang_us = 0;
    acap_cpu_model cpu (.clk(ifclk), .on(cpu_on), .slrd(slrd), .slwr(slwr), .fd(fd), .stall(stall),
        .busy(cpu_busy), .hang_n(hang_n), .hang_cyc(hang_us * IFCLK_MHZ), .pa7(pa7));

    fx2_model #(.FLAG_DLY(4), .PARTIAL_OK(DIRECT)) fx2 (
        .ifclk(ifclk), .fd(fd), .slwr(slwr), .slrd(1'b0), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(pa3), .stall_all(stall), .stall_ep2(1'b0), .stall_ep6(1'b0), .host_cyc(HOST_CYC[15:0]));

    `include "i2c_master.vh"
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask

    // ------------------------------------------------------------ VPO stimulus
    integer sf = 0, sk = 0, c;
    reg     s_eof = 0, s_play = 0;
    always @(posedge llc) begin
        if (sf != 0 && !s_eof && s_play) begin
            c = $fgetc(sf);
            if (c < 0) begin s_eof = 1; vpo <= 8'h80; end
            else begin vpo <= #10 c; sk = sk + 1; end   // 10 ns after LLC (SAA7113 tPD 4-22 ns)
        end
    end
    // stimulus byte index seen by the LLC side when its reset releases (vpo_r holds byte sk - 2)
    reg llc_rst_d = 1;
    always @(posedge llc) begin
        llc_rst_d <= dut.u_llc.rst;
        if (llc_rst_d && !dut.u_llc.rst) $fwrite(fh, "LLCSTART %0d\n", sk - 1);
    end

    // ------------------------------------------------------------ AC'97 codec model
    // SYNC sampled on the falling edge; slot 0 bit 15 driven on the rising edge after SYNC rose.
    integer af = 0, cframes = 0, inv = -100;
    reg     sync_d = 0, run = 0;
    integer cb = 0;
    reg [255:0] fr;
    reg [15:0]  sl, sr;
    always @(negedge bclk) begin
        if (sync_c && !sync_d) begin
            // build the next frame
            if (af != 0) begin
                sl[7:0] = $fgetc(af); sl[15:8] = $fgetc(af); sr[7:0] = $fgetc(af); sr[15:8] = $fgetc(af);
            end else begin
                sl = cframes[15:0]; sr = ~cframes[15:0];
            end
            fr = 256'd0;
            fr[255] = 1'b1;                                   // codec ready
            fr[252] = !(cframes >= inv && cframes < inv + 5); // slot 3 valid
            fr[251] = !(cframes >= inv && cframes < inv + 5); // slot 4 valid
            fr[255-56 -: 16] = sl;                            // slot 3 bits 19:4
            fr[255-76 -: 16] = sr;                            // slot 4 bits 19:4
            if (fr[252] == 1'b0) begin fr[255-56 -: 16] = 16'h0; fr[255-76 -: 16] = 16'h0; end
            cframes = cframes + 1;
            run = 1; cb = 0;
        end
        sync_d <= sync_c;
    end
    // (declared before use: iverilog 13; the plusargs below set them)
    integer runt_every = 0, runt_bits = -1, runt_w = 3000, n_runt = 0, rsel = 0, rbit, runt_sweep = 0,
            dip_every = 0, n_dip = 0, dsel = 0, dbit, sdi_tco = 5000;
    always @(posedge bclk) begin
        if (run) begin
            sdi <= #(sdi_tco / 1000.0) fr[255 - cb];   // EMP202 tco <= 15 ns
            cb = cb + 1;
            if (cb == 256) run = 0;
        end else sdi <= #(sdi_tco / 1000.0) 1'b0;
    end
    // runts: a false rising edge in BIT_CLK's low phase at the FPGA pin, during codec frame bit B
    // (the bit the codec launched at the last rising edge: cb - 1)
    // +runt_sweep=1: the runt ends 1..18 ns (stepping 1.3 ns per runt) before the codec's next rising
    // edge instead of 15..19 ns after the falling one (the sampler's last pre-edge samples)
    // dips: +dip_every=N (frames, as runt_every; at the same bits, one per bit list entry) BIT_CLK low
    // for +runt_w at the pin, 0..20 ns (stepping 1.7 ns) after the codec's rising edge; logged DIP
    // sdi: +sdi_tco=PS the codec's SDATA_IN clock-to-output (default 5000; EMP202 <= 15 ns)
    initial begin
        if (!$value$plusargs("runt_every=%d", runt_every)) runt_every = 0;
        if (!$value$plusargs("runt_bits=%d", runt_bits)) runt_bits = -1;
        if (!$value$plusargs("runt_w=%d", runt_w)) runt_w = 3000;
        if (!$value$plusargs("runt_sweep=%d", runt_sweep)) runt_sweep = 0;
        if (!$value$plusargs("dip_every=%d", dip_every)) dip_every = 0;
        if (!$value$plusargs("sdi_tco=%d", sdi_tco)) sdi_tco = 5000;
    end
    always @(negedge bclk) if (runt_every != 0 && run && runt_on && cframes % runt_every == runt_every / 2) begin
        rbit = runt_bits >= 0 ? runt_bits : (rsel == 0 ? 10 : rsel == 1 ? 30 : rsel == 2 ? 60 : rsel == 3 ? 85 : 150);
        if (cb - 1 == rbit) begin
            if (runt_sweep != 0)
                #((81380 - bclk_hi - runt_w - 1000 - (n_runt * 1300) % 18000) / 1000.0);
            else
                #(15.0 + (n_runt % 5));
            runt = 1;
            #(runt_w / 1000.0); runt = 0;
            $fwrite(fh, "RUNT %0d %0d\n", cframes - 1, rbit);
            n_runt = n_runt + 1; rsel = (rsel + 1) % 5;
        end
    end
    // (decided at the falling edge before it, as the runts: cb is updated at the rising edges)
    always @(negedge bclk) if (dip_every != 0 && run && runt_on && cframes % dip_every == dip_every / 2) begin
        dbit = runt_bits >= 0 ? runt_bits : (dsel == 0 ? 10 : dsel == 1 ? 30 : dsel == 2 ? 60 : dsel == 3 ? 85 : 150);
        if (cb == dbit) begin
            @(posedge bclk);
            #(((n_dip * 1700) % 20400) / 1000.0); dip = 1;
            #(runt_w / 1000.0); dip = 0;
            $fwrite(fh, "DIP %0d %0d\n", cframes - 1, dbit);
            n_dip = n_dip + 1; dsel = (dsel + 1) % 5;
        end
    end

    // ------------------------------------------------------------ CDC FIFO fill (LLC side's view)
    integer cdc_max = 0;
    always @(posedge llc) if (dut.on && dut.cdc_used > cdc_max) cdc_max = dut.cdc_used;

    // ------------------------------------------------------------ PKTEND / SLOE never asserted, SLRD only for the CPU
    integer pk_bad = 0;
    always @(posedge ifclk) if (!dut.rst && (pktend !== 1'b0 || sloe !== 1'b0 || ^slrd === 1'bx || (slrd && direct))) pk_bad = pk_bad + 1;

    reg [8*256-1:0] stimname, audname;
    reg [7:0] r35;
    // ------------------------------------------------------------ +cut_sweep
    integer cut_sweep = 0, cs_rec = 0, cs_pos = 0, cs_end = 0, n_cut = 0;
    reg     cs_arm = 0, cs_on = 0;
    always @(negedge ifclk) if (cut_sweep != 0 && dut.on) begin
        if (dut.u_vp.st == 4'd2 && dut.u_vp.room && (HAS_RAW != 0 || dut.u_vp.win_ok)) begin   // S_ADM
            cs_rec = cs_rec + 1; cs_end = 0; cs_arm = cs_rec % 4 == 0;
        end
        if (dut.u_vp.st == 4'd5 || dut.u_vp.st == 4'd6) cs_end = cs_end + 1;                   // S_PAD, S_DRN
        if (cs_arm && (cs_pos < 64 ? dut.u_vp.st == 4'd4 && dut.u_vp.left <= 64 - cs_pos : cs_end > cs_pos - 64)) begin
            cs_arm = 0; cs_on = 1; force dut.u_vp.room = 1'b0;
        end
        if (cs_on && (dut.u_vp.cut || dut.u_vp.st >= 4'd7)) begin
            release dut.u_vp.room; cs_on = 0; n_cut = n_cut + dut.u_vp.cut;
        end
        if (dut.u_vp.commit && cs_rec % 4 == 0 && cs_rec != 0 && dut.u_vp.pay) cs_pos = (cs_pos + cut_sweep) % 160;
    end

    // ------------------------------------------------------------ the record FIFO's fill at each packet start
    // counted here from the commits and pops: now and 2 clocks before (a commit counts 1-2 clocks later)
    integer mf = 0, mf1 = 0, mf2 = 0;
    always @(posedge ifclk) begin
        if (dut.u_pkt.start && !dut.u_pkt.clr) $fwrite(fh, "FILL %0d %0d\n", mf, mf2);
        mf2 = mf1; mf1 = mf;
        if (!dut.on) mf = 0;
        else mf = mf + (dut.v_commit ? dut.v_clen : 0) - (dut.v_pop ? 1 : 0);
    end
    integer creset = 0;                      // +codec_reset=1 (gated, the host's sequence) / 2 (gate open)
    integer mode = 0, line = 1440, seg = -1, chunk = -1, run_us = 50000, stall_at = -1,
            stall_us = 0, restart = -1, llc_stop_at = -1, llc_stop = 0;
    integer stall_n = 1, stall_gap = 1000, busy_at = -1, busy_us = 0, direct = 0;
    event   go;                              // streams on (each session)
    always @(go) if (stall_at >= 0) begin
        #(stall_at * 1000);
        repeat (stall_n) begin
            stall = 1; $fwrite(fh, "STALL %0t\n", $time);
            #(stall_us * 1000);
            stall = 0; $fwrite(fh, "STALLEND %0t\n", $time);
            #(stall_gap * 1000);
        end
    end
    always @(go) if (busy_at >= 0) begin
        #(busy_at * 1000) cpu_busy = 1;
        #(busy_us * 1000) cpu_busy = 0;
    end
    integer inject = 0, dthresh = -1, trig_man = -1, k, tpage;

    task rd16(input [7:0] r, input [8*8-1:0] name);
        begin i2c_read(r, 2); $fwrite(fh, "REG %0s %0d\n", name, {rbuf[1], rbuf[0]}); end
    endtask

    initial begin
        fh = $fopen("tb.txt", "w");
        fx2.open_file("packets.txt");
        if ($value$plusargs("stim=%s", stimname)) sf = $fopen(stimname, "rb");
        if ($value$plusargs("audio=%s", audname)) af = $fopen(audname, "rb");
        if (!$value$plusargs("mode=%h", mode)) mode = 0;
        if (!$value$plusargs("line=%d", line)) line = 1440;
        if (!$value$plusargs("lpairs=%d", seg)) seg = -1;
        if (!$value$plusargs("rawp4=%d", chunk)) chunk = -1;
        if (!$value$plusargs("run=%d", run_us)) run_us = 50000;
        if (!$value$plusargs("stall_at=%d", stall_at)) stall_at = -1;
        if (!$value$plusargs("stall=%d", stall_us)) stall_us = 0;
        if (!$value$plusargs("inv=%d", inv)) inv = -100;
        if (!$value$plusargs("restart=%d", restart)) restart = -1;
        if (!$value$plusargs("coder=%h", coder)) coder = 0;
        if (!$value$plusargs("coder_at=%d", coder_at)) coder_at = -1;
        if (!$value$plusargs("stall_n=%d", stall_n)) stall_n = 1;
        if (!$value$plusargs("stall_gap=%d", stall_gap)) stall_gap = 1000;
        if (!$value$plusargs("cpu_busy_at=%d", busy_at)) busy_at = -1;
        if (!$value$plusargs("cpu_busy=%d", busy_us)) busy_us = 0;
        if (!$value$plusargs("cpu_hang=%d", hang_n)) hang_n = 0;
        if (!$value$plusargs("cpu_hang_us=%d", hang_us)) hang_us = 0;
        direct = DIRECT;
        if (!$value$plusargs("cut_sweep=%d", cut_sweep)) cut_sweep = 0;
        cpu.fh = fx2.fh;
        if (!$value$plusargs("codec_reset=%d", creset)) creset = 0;
        if (!$value$plusargs("llc_stop_at=%d", llc_stop_at)) llc_stop_at = -1;
        if (!$value$plusargs("llc_stop=%d", llc_stop)) llc_stop = 0;
        if (!$value$plusargs("inject=%h", inject)) inject = 0;
        if (!$value$plusargs("dthresh=%d", dthresh)) dthresh = -1;
        if (!$value$plusargs("trig_man=%d", trig_man)) trig_man = -1;
        #200000;
        chk_on = 1;
        i2c_read(8'h00, 4);
        $display("  id: %02x %02x %02x %02x", rbuf[0], rbuf[1], rbuf[2], rbuf[3]);
        if (rbuf[0] != 8'h4d || rbuf[1] != DESIGN || rbuf[2] != 8'h02 || rbuf[3] != 8'h08) begin $display("ERROR identity registers"); fails = fails + 1; end
        i2c_read(8'h33, 1);
        if (rbuf[0] != (HAS_RAW != 0 || DIAG != 0 ? 8'h88 : 8'h8b)) begin $display("ERROR register 33 = %02x", rbuf[0]); fails = fails + 1; end
        i2c_read(8'h3d, 2);
        if (rbuf[1] != (HAS_RAW != 0 ? 1 : DIAG != 0 ? 0 : 2)) begin $display("ERROR register 3e = %02x", rbuf[1]); fails = fails + 1; end
        i2c_read(8'h20, 12);
        $display("  defaults 20-2b: %02x %02x%02x %02x%02x %02x%02x %02x%02x %02x %02x %02x", rbuf[0], rbuf[2], rbuf[1],
                 rbuf[4], rbuf[3], rbuf[6], rbuf[5], rbuf[8], rbuf[7], rbuf[9], rbuf[10], rbuf[11]);
        // register 20 b6: the AC-link gate (the host opens it once BIT_CLK runs)
        if (creset != 0) begin
            // the codec runs with the link open (a previous session), then the host resets it: the
            // reset lands while SYNC is high (the hazard). 1: the host's sequence (gate closed, RESET#
            // pulse, BIT_CLK checked, gate opened); 2: the old sequence (gate open throughout)
            wr1(8'h20, mode | 8'h40);
            #30000;
            if (creset == 1) wr1(8'h20, mode);
            @(posedge dut.ac_sync_r); #200;
            codec_rstn = 0; $display("  codec: RESET# low with SYNC (link side) %b, pad %b", dut.ac_sync_r, sync);
            #4000000;
            i2c_read(8'h30, 1);                // BIT_CLK stopped (low, or floating high: +bclk_stop_hi)
            if ((rbuf[0] & 8'h04) != 0) begin
                $display("ERROR status 30 = %02x: BIT_CLK running while the codec is in reset", rbuf[0]); fails = fails + 1;
            end
            #1000000;
            codec_rstn = 1;
            #200000;
            i2c_read(8'h30, 1);
            $fwrite(fh, "REG status_after_reset %0d\n", rbuf[0]);
            if (creset == 2) begin
                if (!codec_test) begin $display("ERROR the ungated reset did not reproduce the test mode"); fails = fails + 1; end
                else $display("  reproduced: no BIT_CLK after the ungated reset (status 30 = %02x)", rbuf[0]);
                // the bench goes on as the hardware recovery did (fw-power cycle): a clean reset
                wr1(8'h20, mode); codec_test = 0; codec_rstn = 0; #1000000; codec_rstn = 1; #200000;
            end else if ((rbuf[0] & 8'h04) == 0) begin
                $display("ERROR BIT_CLK not running after the gated reset (status 30 = %02x)", rbuf[0]); fails = fails + 1;
            end
        end
        wr1(8'h20, mode | 8'h40);
        wbuf[0] = line[7:0]; wbuf[1] = line[15:8]; i2c_write(8'h21, 2);
        if (seg >= 0) begin wbuf[0] = seg[7:0]; wbuf[1] = seg[15:8]; i2c_write(8'h23, 2); end
        if (chunk >= 0) wr1(8'h2b, chunk);
        if (coder != 0 && coder_at < 0) wr1(8'h2a, coder);
        i2c_read(8'h20, 12);
        for (j = 0; j < 12; j = j + 1) $fwrite(fh, "R%02x %02x\n", 8'h20 + j, rbuf[j]);
        i2c_read(8'h30, 1);                  // LLC and BIT_CLK run before the streams are on
        if ((rbuf[0] & 8'h0c) != 8'h0c) begin $display("ERROR status 30 = %02x before streaming (LLC, BIT_CLK running)", rbuf[0]); fails = fails + 1; end
        if (DIAG != 0) begin
            i2c_read(8'h3d, 1);
            if ((rbuf[0] & 8'h10) == 0) begin $display("ERROR register 3d = %02x: no DIAG bit", rbuf[0]); fails = fails + 1; end
            if (dthresh >= 0) wr1(8'h39, dthresh);
            if (inject != 0) wr1(8'h3c, inject);
            wr1(8'h3a, 8'h0d);               // arm the trace, trigger on + and - detections
        end
        if (direct != 0) begin
            wr1(8'h05, 8'h10); i2c_read(8'h05, 1);
            if (rbuf[0] != 8'h10) begin $display("ERROR register 05 = %02x", rbuf[0]); fails = fails + 1; end
        end
        cpu_on = direct == 0;                // op AUDIO before the streams
        s_play = 1;
        $fwrite(fh, "START %0t\n", $time);
        wr1(8'h04, 8'h01);                   // streams on
        -> go;
        runt_on = 1;
        if (trig_man >= 0) begin
            #(trig_man * 1000);
            wr1(8'h3a, 8'h02); $fwrite(fh, "TRIGMAN %0t\n", $time);
            #((run_us - trig_man) * 1000);
        end else if (restart >= 0) begin
            #(restart * 1000);
            cpu_on = 0; #30000;                // op AUDIO off, then the streams
            $fwrite(fh, "STREAMOFF %0t\n", $time);
            wr1(8'h04, 8'h00);
            #600000;                           // the host drains the FX2, then its FIFORESET: the direct
            pa3 = 1; #20000; pa3 = 0; #20000;  // route leaves a part of a USB packet in EP6
            $fwrite(fx2.fh, "N\n");
            $fwrite(fh, "RESTART %0t\n", $time);
            cpu_on = direct == 0;
            wr1(8'h04, 8'h01);
            #((run_us - restart) * 1000);
        end else if (llc_stop_at >= 0) begin
            #(llc_stop_at * 1000);
            llc_stopped = 1; $fwrite(fh, "LLCSTOP %0t\n", $time);
            #(llc_stop * 1000);
            llc_stopped = 0; $fwrite(fh, "LLCRUN %0t\n", $time);
            #((run_us - llc_stop_at - llc_stop) * 1000);
        end else if (coder_at >= 0) begin
            #(coder_at * 1000);
            wr1(8'h2a, coder); $fwrite(fh, "CODER %0t\n", $time);
            #((run_us - coder_at) * 1000);
        end else
            #(run_us * 1000);
        i2c_read(8'h30, 1);
        $fwrite(fh, "REG status %0d\n", rbuf[0]);
        if ((rbuf[0] & 8'h0d) != 8'h0d) begin $display("ERROR status 30 = %02x (codec ready, BIT_CLK, LLC)", rbuf[0]); fails = fails + 1; end
        // streams off as an alt-setting change does it: PA3 high (interlock + FX2 FIFO reset), then 04 = 0
        #500000;                             // let the host take what is committed
        cpu_on = 0; #30000;
        $fwrite(fh, "STREAMOFF %0t\n", $time);
        pa3 = 1; #20000;
        wr1(8'h04, 8'h00);
        pa3 = 0;
        #500000;
        runt_on = 0;
        i2c_read(8'h35, 1); r35 = rbuf[0]; $fwrite(fh, "REG pll %0d\n", rbuf[0]);
        i2c_read(8'h3f, 1); $fwrite(fh, "REG glitch %0d\nREG runts %0d\nREG dips %0d\n", rbuf[0], n_runt, n_dip);
        $display("  AC-link: %0d runts, %0d dips injected, register 3f %0d; codec setup / hold violations %0d / %0d",
                 n_runt, n_dip, rbuf[0], n_setup, n_hold);
        $display("  register 35 (PLL): %0d LLC-side restarts, %0d lock drops; LLC pin: %0d glitch edges, %0d missing edges",
                 r35 >> 4, r35 & 15, n_glitch, n_miss);
        if (LLC_PLL != 0 && llc_stop_at < 0 && r35 != 0) begin $display("ERROR PLL lock lost (register 35 = %02x)", r35); fails = fails + 1; end
        if (LLC_PLL != 0 && llc_stop_at >= 0 && (r35 >> 4) == 0) begin $display("ERROR no LLC-side restart after the LLC stop"); fails = fails + 1; end
        if (DIAG != 0) begin
            i2c_read(8'h36, 7);
            $fwrite(fh, "REG det_p %0d\nREG det_n %0d\nREG dthresh %0d\nREG dstatus %0d\nREG dwa %0d\n",
                    {rbuf[1], rbuf[0]}, rbuf[2], rbuf[3], rbuf[4], {rbuf[6][7], rbuf[5]});
            $display("  diag: %0d + / %0d - detections, trace status %02x, write address %0d",
                     {rbuf[1], rbuf[0]}, rbuf[2], rbuf[4], {rbuf[6][7], rbuf[5]});
            // the page with the newest entries before the oldest (the trigger is half a ring back)
            tpage = (({rbuf[6][7], rbuf[5]} + 256) % 512) / 32;
            wr1(8'h3b, tpage);
            i2c_read(8'h80, 64);
            for (k = 0; k < 64; k = k + 1) $fwrite(fh, "TPAGE %0d %0d %0d\n", tpage, k, rbuf[k]);
            i2c_read(8'hc0, 64);
            for (k = 0; k < 64; k = k + 1) $fwrite(fh, "TPAGE %0d %0d %0d\n", tpage, 64 + k, rbuf[k]);
            for (k = 0; k < 512; k = k + 1) $fwrite(fh, "TRACE %0d %0d\n", k, dut.g_diag.u_diag.mem[k]);
        end
        i2c_read(8'h10, 4); $fwrite(fh, "REG drops %0d\n", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]});
        i2c_read(8'h0c, 4); $fwrite(fh, "REG packets %0d\n", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]});
        $fwrite(fh, "CODEC %0d\n", cframes);
        $fwrite(fh, "CDCMAX %0d\n", cdc_max);
        $display("  CDC FIFO max fill %0d of %0d words", cdc_max, 1 << 8);
        if (pk_bad != 0) begin $display("ERROR PKTEND/SLOE/SLRD wrong in %0d cycles", pk_bad); fails = fails + 1; end
        $fclose(fh); $fclose(fx2.fh);
        $display("packets EP2 %0d EP6 %0d, model errors %0d, stimulus bytes %0d, codec frames %0d",
                 fx2.pkts2, fx2.pkts6, fx2.errors, sk, cframes);
        $display("  audio: CPU took %0d packets, ring max %0d, longest wait for the bus %0d clocks, %0d errors",
                 cpu.taken, cpu.rmax, cpu.maxwait, cpu.errors);
        if (direct == 0 && cpu.taken == 0) begin $display("ERROR the CPU got no audio packet"); fails = fails + 1; end
        if (cut_sweep != 0) $display("  cut sweep: %0d records cut", n_cut);
        if (cut_sweep != 0 && n_cut < 40) begin $display("ERROR only %0d records cut", n_cut); fails = fails + 1; end
        if (fx2.errors != 0 || cpu.errors != 0 || fails != 0) $display("TB FAIL"); else $display("TB PASS");
        $finish;
    end
endmodule
