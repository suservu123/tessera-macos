# DXM-SR training tools (the learned CNN after MetalFX)

The shipped net is `dxm_clean_sr_v5` in `src/backend/metalfx_cnn.inc`, with weights generated into
`src/backend/metalfx_v5_weights.inc`. The data and the venv live in `~/projects/protium-release/testkit`.

1. `capture.sh` / `capture_hook.sh`: Expedition 33 at native resolution (DXM-SR off), frames from different views.
2. `mkpairs.sh` + `mfxpairs.mm`: what MetalFX outputs for a native frame, rendered point-sampled at 58.8 % (or `SCALE`)
   with Halton jitter; `NOISE=a` adds game-like per-pixel render noise (the shipped weights use 0.15-0.3).
3. `cleansr_eval.mm`: PSNR of MetalFX and of a kernel against native, GPU time; `KERNEL=dxm_clean_sr_v4 DUMPDIR=...`
   dumps the v4 base images the CNN is trained on top of.
4. `train5.py STEPS out.npz` (MLX; `TRAIN="pairs:v4dumps,..." VAL="a:b;c:d"`).
5. `export5.py w.npz w.bin`, then `gen_v5_weights.py w.bin > src/backend/metalfx_v5_weights.inc`.

The default net since 2026-12-07 is DXM-SR Next V4 (`D3D12MTL_MFX_NEXT=3`), not v5 (`MFX_NEXT=0`): its trainer, bench and
parity check are in `next/` (see `next/README.md`). `parity_v5.py` checks the legacy v5 kernel against numpy.
