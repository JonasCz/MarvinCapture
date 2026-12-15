# PCB photo stitching / top-bottom registration (700-USB board)

Rerun everything (in the OrbStack VM "re"; paths are the Mac paths):
`orb -m re bash -c 'scripts/pcb/run.sh docs/board-photos-highres/png ~/pcb/work docs/board-photos-highres'`
(from the repo root). Results and method: `docs/board-photos-highres/align-notes.md` (not in git).
Hand-measured inputs: `top_chips.json` (IC corners/index dots) and `bottom_pairs.json`
(through-hole pairs) are in `*_m1.png` mosaic pixels, so they are only valid for this photo set.
