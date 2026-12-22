# Handoff: dv's two free RAM blocks

Owner, 2026-12-22: leave this alone for now. Unchanged from the earlier version of this page; research it in its own
session.

**Question:** can dv use its 2 free M4K (1 KB) for something useful?

**Findings so far** (from our docs and build reports; nothing tried): the blocks are free, the logic to use them is
not. dv has 2,893 of 2,910 LEs (17 left) and routes only with some seeds.

| dv's RAM | M4K |
|---|---|
| stream-1 FIFO (DV / HDV data) | 8 (4 KB) |
| stream-0 FIFO (events, replies) | 1 |
| command queue | 1 |
| PCI target RAM | 1 |
| **free** | **2** |

- **Possible gain as buffer:** at 3.6 MB/s, 1 KB is ~0.28 ms on top of ~3.3 ms (FX2 1.1 + FPGA 1.1 + FW3226 1.1):
  about 8 %.
- **Need so far:** on hardware, 1 ms read pauses were lossless and 5 / 20 ms pauses mostly lossless, with 1-2
  overflows per run ([fpga-dv.md](../reference/fpga-dv.md#buffering-and-back-pressure)).
- DV and HDV are already compressed, so a coder like acap's is no option.
- dvout and aplay use all 13 blocks.

**Ideas:**

| Idea | For | Against |
|---|---|---|
| Stream-1 FIFO of 5 KB (4 + 1) | simplest gain; acap's FIFO may be reusable | an earlier 6 KB trial needed ~40 LEs more than a power-of-two FIFO; dv has 17 |
| **RAM in place of logic:** move registers or tables into one block | frees logic, which is what dv lacks | which ones? Candidate: the I2C reply copy 33-3a (~65 LEs, 8 bytes). Also look at the register read mux and latched counters |
| Both: one block frees the logic, the other gives a 4.5 KB FIFO | uses everything | +0.14 ms only |
| Stream-0 FIFO of 1 KB (1 block) | power of two, so almost free in logic; in dvout 512 B was too small with event hold | is it ever full in dv? |

**To find out:**

1. Is there a real problem? Read 9b (overflows) and 9c (longest Retry run) over long DV and HDV captures under load.
   Rev 8 of dv has these but has not run on hardware yet.
2. How many LEs does moving the reply copy into RAM really free? Build it; estimates are worth little at 99 %.
3. Can the stream-0 FIFO overflow or hold up the bus in practice?
4. How many of ~8 seeds route? A change that leaves only one working seed is not worth 0.28 ms.
5. If dv is rebuilt anyway, dvout's copies of `dv_core`, `pci_core` and `pci_target` could be folded back in
   (open-items).

"Leave it as it is" is an acceptable result if 1 shows no overflows.
