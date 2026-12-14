# SPDX-License-Identifier: LGPL-2.1-or-later
"""Training script for DXM-SR Next (S2D FasterNet-Partial) using MLX.

RAM-efficient: stores pairs as uint8 sRGB (~5.8 MB/frame) and decodes to linear on sampled patches.
Supports multiple validation sets separated by ';' in VAL.

Usage:
  TRAIN="dir1,dir2" VAL="val_clean;val_noisy" python train.py --steps 4000 --out build/s2d.npz
"""

import argparse
import glob
import os
import time

import mlx.core as mx
import mlx.nn as nn
import mlx.optimizers as optim
import numpy as np

from losses import composite_sr_loss
from model import DxmSrMS2LNet, DxmSrS2DNet, lin_to_srgb


def load_ppm_u8(path: str) -> np.ndarray:
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return np.frombuffer(parts[3], np.uint8)[: w * h * 3].reshape(h, w, 3).copy()


def srgb_to_lin_mx(v: mx.array) -> mx.array:
    return mx.where(v <= 0.04045, v / 12.92, mx.power(mx.maximum((v + 0.055) / 1.055, 1e-8), 2.4))


def load_pair_dirs(spec: str):
    items = []
    for d in spec.split(","):
        d = d.strip()
        if not d:
            continue
        for mp in sorted(glob.glob(os.path.join(d, "*.mfx.ppm"))):
            gp = mp[:-8] + ".gt.ppm"
            if not os.path.exists(gp):
                continue
            items.append((load_ppm_u8(mp), load_ppm_u8(gp)))
    return items


def sample_batch(data, rng: np.random.Generator, batch_size: int, patch: int):
    ms, gs = [], []
    for _ in range(batch_size):
        m_u8, g_u8 = data[int(rng.integers(len(data)))]
        h, w = m_u8.shape[:2]
        r = int(rng.integers(0, h - patch))
        c = int(rng.integers(0, w - patch))
        ms.append(m_u8[r : r + patch, c : c + patch])
        gs.append(g_u8[r : r + patch, c : c + patch])
    m_srgb = mx.array(np.stack(ms).astype(np.float32) * (1.0 / 255.0))
    g_srgb = mx.array(np.stack(gs).astype(np.float32) * (1.0 / 255.0))
    return srgb_to_lin_mx(m_srgb), g_srgb


def eval_metrics(net, data, arch: str, crisp: float = 0.0, max_frames: int = 16):
    """Evaluate PSNR (dB) and fast HF-grain proxy on up to max_frames."""
    se = 0.0
    n = 0
    grain_sum = 0.0
    cnt = 0
    step = max(1, len(data) // max_frames) if max_frames > 0 else 1
    for m_u8, g_u8 in data[::step]:
        m_srgb = mx.array(m_u8.astype(np.float32)[None] * (1.0 / 255.0))
        if arch == "s2d":
            out_lin = net(srgb_to_lin_mx(m_srgb), strength=1.0, denoise_strength=1.0, crisp=crisp)
        else:
            out_lin = net(srgb_to_lin_mx(m_srgb), strength=1.0, crisp=crisp, use_clamp=True)
        out_srgb = np.array(lin_to_srgb(out_lin))[0]
        out8 = np.round(out_srgb * 255.0)
        gt = g_u8.astype(np.float32)
        se += float(((out8 - gt) ** 2).sum())
        n += gt.size
        # Fast 4-neighbor HF chatter proxy (correlates tightly with median grain)
        luma = 0.25 * out8[..., 0] + 0.5 * out8[..., 1] + 0.25 * out8[..., 2]
        avg4 = 0.25 * (luma[:-2, 1:-1] + luma[2:, 1:-1] + luma[1:-1, :-2] + luma[1:-1, 2:])
        grain_sum += float(np.abs(luma[1:-1, 1:-1] - avg4).mean())
        cnt += 1
    psnr = 10.0 * np.log10(65025.0 / max(se / max(n, 1), 1e-12))
    return psnr, grain_sum / max(cnt, 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--arch", choices=["s2d", "ms2l_c8", "ms2l_c12"], default="ms2l_c8")
    ap.add_argument("--steps", type=int, default=6000)
    ap.add_argument("--batch", type=int, default=24)
    ap.add_argument("--patch", type=int, default=64)
    ap.add_argument("--lr", type=float, default=3e-3)
    ap.add_argument("--crisp", type=float, default=0.0)
    ap.add_argument("--w-l2", type=float, default=1.0)
    ap.add_argument("--w-charb", type=float, default=0.0)
    ap.add_argument("--w-grad", type=float, default=0.0)
    ap.add_argument("--w-ssim", type=float, default=0.005)
    ap.add_argument("--w-grain", type=float, default=0.008)
    ap.add_argument("--w-halo", type=float, default=0.0)
    ap.add_argument("--eval-every", type=int, default=1000)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    train_spec = os.environ.get("TRAIN", "")
    val_spec = os.environ.get("VAL", "")
    if not train_spec or not val_spec:
        raise SystemExit("Please set TRAIN='dir1,dir2' and VAL='val1;val2' environment variables.")

    t_load = time.time()
    tr = load_pair_dirs(train_spec)
    val_specs = [v.strip() for v in val_spec.split(";") if v.strip()]
    val_sets = [(os.path.basename(v.rstrip("/")), load_pair_dirs(v)) for v in val_specs]
    print(
        f"[{args.arch}] Loaded {len(tr)} train frames, "
        + ", ".join(f"{name}:{len(d)}" for name, d in val_sets)
        + f" in {time.time() - t_load:.1f}s",
        flush=True,
    )

    mx.random.seed(42)
    if args.arch == "s2d":
        net = DxmSrS2DNet()
    elif args.arch == "ms2l_c8":
        net = DxmSrMS2LNet(c_lo=4, c_hi=4)
    else:
        net = DxmSrMS2LNet(c_lo=4, c_hi=8)
    mx.eval(net.parameters())

    sched = optim.cosine_decay(args.lr, args.steps, 2e-5)
    opt = optim.Adam(learning_rate=sched)

    def loss_fn(model, m_lin, g_srgb):
        if args.arch == "s2d":
            pred_lin = model(m_lin, strength=1.0, denoise_strength=1.0, crisp=args.crisp)
        else:
            pred_lin = model(m_lin, strength=1.0, crisp=args.crisp, use_clamp=True)
        pred_srgb = lin_to_srgb(pred_lin)
        return composite_sr_loss(
            pred_srgb,
            g_srgb,
            w_l2=args.w_l2,
            w_charb=args.w_charb,
            w_grad=args.w_grad,
            w_ssim=args.w_ssim,
            w_grain=args.w_grain,
            w_halo=args.w_halo,
        )

    step_fn = nn.value_and_grad(net, loss_fn)
    rng = np.random.default_rng(0)
    t0 = time.time()
    acc = 0.0
    best_score = -1e9
    best_flat = None

    for it in range(1, args.steps + 1):
        m_lin, g_srgb = sample_batch(tr, rng, args.batch, args.patch)
        loss, grads = step_fn(net, m_lin, g_srgb)
        opt.update(net, grads)
        mx.eval(net.parameters(), opt.state)
        acc += float(loss.item())

        if it % args.eval_every == 0 or it == args.steps:
            parts = []
            psnr_list = []
            for name, vd in val_sets:
                p, g = eval_metrics(net, vd, arch=args.arch, crisp=args.crisp, max_frames=20)
                parts.append(f"{name} {p:.3f}dB/hf{g:.2f}")
                psnr_list.append(p)
            avg_psnr = sum(psnr_list) / len(psnr_list)
            if avg_psnr > best_score:
                best_score = avg_psnr
                best_flat = {k.replace(".", "_"): np.array(v) for k, v in nn.utils.tree_flatten(net.parameters())}
            print(
                f"step {it:5d}/{args.steps} | loss {acc / args.eval_every:.6f} | "
                + " | ".join(parts)
                + f" | {time.time() - t0:.1f}s",
                flush=True,
            )
            acc = 0.0

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    if best_flat is None:
        best_flat = {k.replace(".", "_"): np.array(v) for k, v in nn.utils.tree_flatten(net.parameters())}
    np.savez(args.out, **best_flat)
    print(f"Saved best checkpoint ({best_score:.3f} dB avg): {args.out}")


if __name__ == "__main__":
    main()
