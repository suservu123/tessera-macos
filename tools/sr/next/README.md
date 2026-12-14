# DXM-SR Next V4 (the default `D3D12MTL_MFX_NEXT=3`): training, parity and bench

Copied on 2026-12-14 from the local sandbox `experiment/` (git-ignored) so the shipped net can be retrained from the repo.
`weights/v4_final_tnr.npz` is the checkpoint behind `src/backend/metalfx_next_weights.inc` (checked: the exported
`kDxmSrV2CtxWeightsBits` / `kDxmSrV2TnrWeightsBits` are identical to `v4_final_*_weights.inc`). Pass 1 `dxm_sr_v2_context`
(quarter-res, 16 ch, FiLM on scale) and pass 2 `dxm_sr_v2_tnr` (full-res, temporal, motion-adaptive) are trained jointly.

- `train/model_v2.py`: MLX twin of `shaders/dxm_sr_v2.metal`, `.bin` / `.inc` export, `--verify-parity`.
- `train/train_v2.py`: trainer (`--out-npz --out-ctx --out-tnr`; losses in `losses.py`, teacher in `make_teacher.py`,
  helpers from `model.py` / `train.py`). Data is NOT in the repo: MetalFX pairs (`mfx` + `gt` PPMs, `TRAIN="dir1,dir2"`),
  optional 4K / video memmaps (`--extra-memmap`), see NOTES 2026-12-07/08 for the sets used.
- `bench/v2_bench.mm`, `shaders/dxm_sr_v2.metal`, `include/dxm_sr_exp.h`: GPU timing, PSNR/SSIM/halo/grain/flicker, parity dumps.
- `shaders/dxm_sr_v2.metal` is the sandbox copy of the kernels in `src/backend/metalfx_cnn.inc`; keep them in step.

Parity (no game needed; compile with an ABSOLUTE source path, the bench finds its shaders from `__FILE__`):

    N=$PWD/tools/sr/next
    clang++ -std=c++17 -O2 -fobjc-arc -framework Metal -framework Foundation $N/bench/v2_bench.mm -o /tmp/v2_bench
    cd $N/train && python model_v2.py --verify-parity --bench /tmp/v2_bench

2026-12-14 run: static Pass 1 mean 1.3e-4, Pass 2 mean 2.3e-4 (max 3.0e-3); sub-pixel pan Pass 2 mean 2.3e-4: PASSED.
(Python needs `mlx` and `numpy`: `~/projects/protium-release/testkit/venv`.)
