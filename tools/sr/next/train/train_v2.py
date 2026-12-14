# SPDX-License-Identifier: LGPL-2.1-or-later
"""Joint Two-Pass Multi-Frame Temporal + Teacher Distillation Trainer for DXM-SR Next v2 (TNR).

Trains BOTH Pass 1 (Quarter-Res Context Mini-UNet, 28x28 eff RF) AND Pass 2 (Full-Res Temporal
MS2L-C8 + Dual Head + YCoCg) end-to-end in MLX with:
  1. Multi-frame temporal unrolling (3 consecutive noisy/jittered frames per batch) so the network
     learns true temporal noise cancellation AND disocclusion/flicker suppression!
  2. FSR 4.1.2 / DLSS-class Clean Teacher Distillation (optional --teacher-blend 0..1) so flat
     surfaces & shadows become silky-smooth while edges stay razor-sharp!
  3. Composite Loss: MSE + SSIM + Edge Gradient + Anti-Grain + Halo Penalty + Temporal Stability!
"""

import argparse
import json
import os
import time

import mlx.core as mx
import mlx.nn as nn
import mlx.optimizers as optim
import numpy as np

from losses import composite_sr_loss
from make_teacher import make_clean_teacher_batch
from model import lin_to_srgb, rgb_to_luma, rgb_to_mulaw
from model_v2 import (
    ARCH_V2_CTX,
    ARCH_V2_TNR,
    DxmSrV2System,
    bilinear_sample_nhwc,
    pack_v2_ctx,
    pack_v2_tnr,
    write_bin,
    write_inc,
)
from train import load_pair_dirs, sample_batch, srgb_to_lin_mx


def infer_scale_norm(path: str) -> float:
    b = os.path.basename(path.rstrip("/")).lower()
    if "cp_q" in b:
        return 0.25
    if "cp_b" in b or b == "cp_val":
        return 0.36
    if "cp_p" in b or "n50" in b or "v50" in b or "p50" in b:
        return 0.50
    if "cp_u" in b or "val_u" in b:
        return 1.00
    if "dlaa" in b:
        return 0.00
    return 0.30


def load_pair_dirs_tagged(spec: str):
    items = []
    for d in spec.split(","):
        d = d.strip()
        if not d:
            continue
        sn = infer_scale_norm(d)
        for m_u8, g_u8 in load_pair_dirs(d):
            items.append((m_u8, g_u8, sn))
    return items


def sample_batch_tagged(data, rng: np.random.Generator, batch_size: int, patch: int, dlaa_frac: float = 0.0):
    ms, gs, sns = [], [], []
    for _ in range(batch_size):
        m_u8, g_u8, sn = data[int(rng.integers(len(data)))]
        h, w = m_u8.shape[:2]
        r = int(rng.integers(0, h - patch + 1))
        c = int(rng.integers(0, w - patch + 1))
        mc = m_u8[r : r + patch, c : c + patch]
        gc = g_u8[r : r + patch, c : c + patch]
        if rng.random() < 0.5:
            mc = mc[:, ::-1, :]
            gc = gc[:, ::-1, :]
        if rng.random() < 0.5:
            mc = mc[::-1, :, :]
            gc = gc[::-1, :, :]
        if dlaa_frac > 0.0 and rng.random() < dlaa_frac:
            ms.append(gc)
            gs.append(gc)
            sns.append(0.0)
        else:
            ms.append(mc)
            gs.append(gc)
            sns.append(sn)
    m_srgb = mx.array(np.stack(ms).astype(np.float32) * (1.0 / 255.0))
    g_srgb = mx.array(np.stack(gs).astype(np.float32) * (1.0 / 255.0))
    return srgb_to_lin_mx(m_srgb), g_srgb, mx.array(np.array(sns, dtype=np.float32))


def shift_batch_bilinear(img: mx.array, dx: float, dy: float) -> mx.array:
    _, h, w, _ = img.shape
    ys = mx.broadcast_to((mx.arange(h, dtype=mx.float32) + float(dy))[:, None], (h, w))
    xs = mx.broadcast_to((mx.arange(w, dtype=mx.float32) + float(dx))[None, :], (h, w))
    return bilinear_sample_nhwc(img, ys, xs)


def _render_chevron_frame(H: int, W: int, bg_rgb: np.ndarray, em_rgb: np.ndarray,
                          cx: float, cy_base: float, width: float, thick: float,
                          spacing: float, mode: int) -> np.ndarray:
    """Render crisp linear HDR scene with dark textured metal + bright animated chevron arrows / neon bars."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    img = bg_rgb.copy()
    mask = np.zeros((H, W), dtype=np.float32)
    if mode == 0:
        # Scrolling upward double/triple chevron arrows (^^) like Cyberpunk 2077 vending machines!
        dx = np.abs(xx - cx)
        for k in (-1, 0, 1):
            y_apex = cy_base + k * spacing
            # Chevron arms: y = y_apex + 0.85 * dx, thickness `thick`, horizontal half-width `width`
            dist_y = yy - (y_apex + 0.85 * dx)
            in_arm = (dx <= width) & (dist_y >= 0.0) & (dist_y <= thick)
            # Soft 0.75px anti-aliased edge for realistic native GT
            aa_x = np.clip((width - dx) * 1.5 + 0.5, 0.0, 1.0)
            aa_y = np.clip(np.minimum(dist_y + 0.5, thick - dist_y + 0.5) * 1.5, 0.0, 1.0)
            m = np.where(in_arm | ((dx <= width + 1.0) & (dist_y >= -0.7) & (dist_y <= thick + 0.7)), aa_x * aa_y, 0.0)
            mask = np.maximum(mask, m)
    else:
        # Thin glowing horizontal/vertical neon indicator bars & dashes
        for k in (-1, 0, 1):
            y0 = cy_base + k * spacing
            dy = np.abs(yy - y0)
            dx = np.abs(xx - cx)
            aa_y = np.clip((thick * 0.5 - dy) * 1.5 + 0.5, 0.0, 1.0)
            aa_x = np.clip((width - dx) * 1.5 + 0.5, 0.0, 1.0)
            mask = np.maximum(mask, aa_x * aa_y)
    # Emissive glow + crisp core
    img = img * (1.0 - mask[..., None]) + em_rgb[None, None, :] * mask[..., None]
    return img, mask


def _degrade_upscale(img_lin: np.ndarray, scale: float, rng: np.random.Generator) -> np.ndarray:
    """Simulate MetalFX low-res upscale (Quality 1.5x / Perf 2x / UltraPerf 3x) with bilinear blur + slight noise."""
    H, W, C = img_lin.shape
    lh = max(8, int(round(H / scale)))
    lw = max(8, int(round(W / scale)))
    # Box/bilinear downsample via index grid
    ys = np.linspace(0, H - 1, lh).astype(np.float32)
    xs = np.linspace(0, W - 1, lw).astype(np.float32)
    y0 = np.clip(np.floor(ys).astype(np.int32), 0, H - 1)
    x0 = np.clip(np.floor(xs).astype(np.int32), 0, W - 1)
    y1 = np.minimum(y0 + 1, H - 1)
    x1 = np.minimum(x0 + 1, W - 1)
    fy = (ys - y0)[:, None, None]
    fx = (xs - x0)[None, :, None]
    low = (
        (img_lin[y0][:, x0] * (1 - fx) + img_lin[y0][:, x1] * fx) * (1 - fy)
        + (img_lin[y1][:, x0] * (1 - fx) + img_lin[y1][:, x1] * fx) * fy
    )
    # Bilinear upsample back to HxW
    uy = np.linspace(0, lh - 1, H).astype(np.float32)
    ux = np.linspace(0, lw - 1, W).astype(np.float32)
    uy0 = np.clip(np.floor(uy).astype(np.int32), 0, lh - 1)
    ux0 = np.clip(np.floor(ux).astype(np.int32), 0, lw - 1)
    uy1 = np.minimum(uy0 + 1, lh - 1)
    ux1 = np.minimum(ux0 + 1, lw - 1)
    ufy = (uy - uy0)[:, None, None]
    ufx = (ux - ux0)[None, :, None]
    up = (
        (low[uy0][:, ux0] * (1 - ufx) + low[uy0][:, ux1] * ufx) * (1 - ufy)
        + (low[uy1][:, ux0] * (1 - ufx) + low[uy1][:, ux1] * ufx) * ufy
    )
    # Mild render noise on background
    noise = rng.uniform(-0.04, 0.04, size=(H, W, 1)).astype(np.float32)
    return np.maximum(up * (1.0 + noise), 0.0)


def sample_cyberpunk_emissive_batch(rng: np.random.Generator, batch: int, patch: int):
    """Generate 3-frame animated HDR emissive / scrolling chevron sequences (mv = 0) at 1.5x..3.0x upscale."""
    m0_l, m1_l, m2_l, g0_l, g2_l, sn_l = [], [], [], [], [], []
    palette = [
        np.array([1.0, 0.90, 0.18], dtype=np.float32),  # Cyberpunk vending yellow
        np.array([0.12, 0.95, 1.0], dtype=np.float32),  # Neon cyan
        np.array([1.0, 0.16, 0.55], dtype=np.float32),  # Neon magenta
        np.array([1.0, 0.55, 0.12], dtype=np.float32),  # Amber LED
        np.array([1.0, 0.98, 0.90], dtype=np.float32),  # Bright white sign
    ]
    for _ in range(batch):
        # Dark textured vending machine / indoor metal background
        base_col = rng.uniform(0.015, 0.14, size=(1, 1, 3)).astype(np.float32)
        tex = rng.normal(0.0, 0.008, size=(patch, patch, 1)).astype(np.float32)
        bg = np.clip(base_col + tex, 0.005, 0.25)
        em_col = palette[int(rng.integers(0, len(palette)))] * float(rng.uniform(2.5, 14.0))
        cx = float(rng.uniform(patch * 0.30, patch * 0.70))
        cy0 = float(rng.uniform(patch * 0.35, patch * 0.75))
        width = float(rng.uniform(8.0, 18.0))
        thick = float(rng.uniform(2.5, 6.0))
        spacing = float(rng.uniform(14.0, 24.0))
        dy = float(rng.uniform(-6.5, -2.0))  # upward scrolling speed (px/frame) with mv = 0!
        mode = 0 if rng.random() < 0.72 else 1
        scale = float(rng.choice([1.5, 2.0, 3.0]))

        gt0, _ = _render_chevron_frame(patch, patch, bg, em_col, cx, cy0, width, thick, spacing, mode)
        gt1, _ = _render_chevron_frame(patch, patch, bg, em_col, cx, cy0 + dy, width, thick, spacing, mode)
        gt2, _ = _render_chevron_frame(patch, patch, bg, em_col, cx, cy0 + 2.0 * dy, width, thick, spacing, mode)

        m0_l.append(_degrade_upscale(gt0, scale, rng))
        m1_l.append(_degrade_upscale(gt1, scale, rng))
        m2_l.append(_degrade_upscale(gt2, scale, rng))
        g0_l.append(gt0)
        g2_l.append(gt2)
        sn_l.append(float(np.clip((scale - 1.0) * 0.5, 0.0, 1.0)))

    return (
        mx.array(np.stack(m0_l, axis=0)),
        mx.array(np.stack(m1_l, axis=0)),
        mx.array(np.stack(m2_l, axis=0)),
        mx.array(np.stack(g0_l, axis=0)),
        mx.array(np.stack(g2_l, axis=0)),
        mx.array(np.array(sn_l, dtype=np.float32)),
    )


def eval_chevron_stress(sys_net: DxmSrV2System, temporal_w: float = 0.65):
    """Fixed 4-frame scrolling HDR yellow chevron stress test (mv = 0) at 2x Perf and 3x UltraPerf."""
    rng = np.random.default_rng(12345)
    H = W = 128
    bg = np.full((H, W, 3), [0.025, 0.055, 0.095], dtype=np.float32)  # Dark blue vending machine body
    em = np.array([1.0, 0.90, 0.18], dtype=np.float32) * 8.0          # Bright HDR yellow arrow
    ghost_errs = []
    psnrs = []
    for scale in (2.0, 3.0):
        prev = None
        prev_masks = []
        for t in range(4):
            gt, m = _render_chevron_frame(H, W, bg, em, 64.0, 80.0 - t * 5.0, 22.0, 6.0, 26.0, 0)
            inp = _degrade_upscale(gt, scale, rng)
            out, hist, _ = sys_net.forward_frame(mx.array(inp[None]), prev_lin=prev, temporal_weight=temporal_w)
            prev = hist
            if t == 3:
                o_srgb = np.array(lin_to_srgb(out))[0] * 255.0
                g_srgb = np.array(lin_to_srgb(mx.array(gt[None])))[0] * 255.0
                # Trailing region: pixels that were emissive at t=1 or t=2, now dark at t=3!
                trail = ((prev_masks[-1] > 0.5) | (prev_masks[-2] > 0.5)) & (m < 0.05)
                ghost_errs.append(float(np.abs(o_srgb[trail] - g_srgb[trail]).mean()) if np.any(trail) else 0.0)
                mse = float(((o_srgb - g_srgb) ** 2).mean())
                psnrs.append(10.0 * np.log10(65025.0 / max(mse, 1e-12)))
            prev_masks.append(m)
    return float(np.mean(ghost_errs)), float(np.mean(psnrs))


def add_render_noise_mx(m_lin: mx.array, amp: float, rng_key: mx.array) -> mx.array:
    """Add per-pixel multiplicative render noise (simulating stochastic dither/VSM/GI across frames)."""
    if amp <= 0.0:
        return m_lin
    u = mx.random.uniform(-amp, amp, shape=m_lin.shape[:-1] + (1,), key=rng_key)
    return mx.maximum(m_lin * (1.0 + u), 0.0)


def eval_v2_multi_frame(sys_net: DxmSrV2System, data, temporal_w: float = 0.65, sim_noise: float = 0.0, scale_norm: float = 0.35, max_frames: int = 12):
    se_1 = se_3 = n = 0.0
    gr_3 = flk = 0.0
    cnt = 0
    step = max(1, len(data) // max_frames) if max_frames > 0 else 1
    for idx, (m_u8, g_u8) in enumerate(data[::step]):
        m_lin0 = srgb_to_lin_mx(mx.array(m_u8.astype(np.float32)[None] * (1.0 / 255.0)))
        gt = g_u8.astype(np.float32)

        # Frame 0 (no history)
        out0, hist0, _ = sys_net.forward_frame(m_lin0, prev_lin=None, temporal_weight=temporal_w, scale_norm=scale_norm)
        o0 = np.round(np.array(lin_to_srgb(out0))[0] * 255.0)
        se_1 += float(((o0 - gt) ** 2).sum())

        # Unroll 2 more temporal frames (with fresh render noise if sim_noise > 0)
        prev = hist0
        o_prev = o0
        for t in range(1, 3):
            if sim_noise > 0.0:
                k = mx.random.key(idx * 17 + t)
                mt = add_render_noise_mx(m_lin0, sim_noise, k)
            else:
                mt = m_lin0
            out_t, hist_t, _ = sys_net.forward_frame(mt, prev_lin=prev, temporal_weight=temporal_w, scale_norm=scale_norm)
            prev = hist_t
            ot = np.round(np.array(lin_to_srgb(out_t))[0] * 255.0)
            if t == 2:
                se_3 += float(((ot - gt) ** 2).sum())
                l_cur = 0.25 * ot[..., 0] + 0.5 * ot[..., 1] + 0.25 * ot[..., 2]
                l_prv = 0.25 * o_prev[..., 0] + 0.5 * o_prev[..., 1] + 0.25 * o_prev[..., 2]
                a4 = 0.25 * (l_cur[:-2, 1:-1] + l_cur[2:, 1:-1] + l_cur[1:-1, :-2] + l_cur[1:-1, 2:])
                gr_3 += float(np.abs(l_cur[1:-1, 1:-1] - a4).mean())
                flk += float(np.abs(l_cur - l_prv).mean())
            o_prev = ot
        n += gt.size
        cnt += 1

    p1 = 10.0 * np.log10(65025.0 / max(se_1 / max(n, 1), 1e-12))
    p3 = 10.0 * np.log10(65025.0 / max(se_3 / max(n, 1), 1e-12))
    return p1, p3, gr_3 / max(cnt, 1), flk / max(cnt, 1)


def sample_memmap_batch(m_mm: np.ndarray, g_mm: np.ndarray, rng: np.random.Generator, batch_size: int, patch: int):
    """Low-RAM sampling from uint8 memmap (N, H, W, 3) with random H/V flip augmentation."""
    ms, gs = [], []
    n_tot, h, w = m_mm.shape[:3]
    for _ in range(batch_size):
        idx = int(rng.integers(n_tot))
        r = int(rng.integers(0, h - patch + 1))
        c = int(rng.integers(0, w - patch + 1))
        mc = m_mm[idx, r : r + patch, c : c + patch]
        gc = g_mm[idx, r : r + patch, c : c + patch]
        if rng.random() < 0.5:
            mc = mc[:, ::-1, :]
            gc = gc[:, ::-1, :]
        if rng.random() < 0.5:
            mc = mc[::-1, :, :]
            gc = gc[::-1, :, :]
        ms.append(mc)
        gs.append(gc)
    m_srgb = mx.array(np.stack(ms).astype(np.float32) * (1.0 / 255.0))
    g_srgb = mx.array(np.stack(gs).astype(np.float32) * (1.0 / 255.0))
    return srgb_to_lin_mx(m_srgb), g_srgb


def sample_memmap_triplet_batch(m_mm: np.ndarray, g_mm: np.ndarray, rng: np.random.Generator, batch_size: int, patch: int):
    """Low-RAM sampling of REAL 3-frame consecutive video triplets from uint8 memmap (N, 3, H, W, 3)."""
    m0s, m1s, m2s, g0s, g2s = [], [], [], [], []
    n_tot, _, h, w = m_mm.shape[:4]
    for _ in range(batch_size):
        idx = int(rng.integers(n_tot))
        r = int(rng.integers(0, h - patch + 1))
        c = int(rng.integers(0, w - patch + 1))
        mc = m_mm[idx, :, r : r + patch, c : c + patch, :]
        gc0 = g_mm[idx, 0, r : r + patch, c : c + patch, :]
        gc2 = g_mm[idx, 2, r : r + patch, c : c + patch, :]
        if rng.random() < 0.5:
            mc = mc[:, :, ::-1, :]
            gc0 = gc0[:, ::-1, :]
            gc2 = gc2[:, ::-1, :]
        if rng.random() < 0.5:
            mc = mc[:, ::-1, :, :]
            gc0 = gc0[::-1, :, :]
            gc2 = gc2[::-1, :, :]
        m0s.append(mc[0])
        m1s.append(mc[1])
        m2s.append(mc[2])
        g0s.append(gc0)
        g2s.append(gc2)
    s = 1.0 / 255.0
    m0 = srgb_to_lin_mx(mx.array(np.stack(m0s).astype(np.float32) * s))
    m1 = srgb_to_lin_mx(mx.array(np.stack(m1s).astype(np.float32) * s))
    m2 = srgb_to_lin_mx(mx.array(np.stack(m2s).astype(np.float32) * s))
    g0 = mx.array(np.stack(g0s).astype(np.float32) * s)
    g2 = mx.array(np.stack(g2s).astype(np.float32) * s)
    return m0, m1, m2, g0, g2


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--steps", type=int, default=4000)
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--patch", type=int, default=64)
    ap.add_argument("--lr", type=float, default=2.5e-3)
    ap.add_argument("--temporal-w", type=float, default=0.65)
    ap.add_argument("--teacher-blend", type=float, default=0.55, help="FSR4/DLSS clean teacher blend (0=raw GT, 0.55=clean)")
    ap.add_argument("--teacher-sigma", type=float, default=0.032)
    ap.add_argument("--sim-noise", type=float, default=0.12, help="Per-frame noise amplitude for temporal unrolling")
    ap.add_argument("--w-ssim", type=float, default=0.005)
    ap.add_argument("--w-grain", type=float, default=0.018)
    ap.add_argument("--w-halo", type=float, default=0.030)
    ap.add_argument("--w-temp", type=float, default=0.040, help="Frame-to-frame temporal flicker penalty")
    ap.add_argument("--init-ms2l", default="", help="Optional Stage-1 MS2L-C8 .npz checkpoint for warm-starting Pass 2 backbone")
    ap.add_argument("--init-v2", default="", help="Optional full V2 .npz checkpoint for fine-tuning (V2.1)")
    ap.add_argument("--emissive-frac", type=float, default=0.25, help="Fraction of batch using synthetic Cyberpunk HDR animated emissive sequences")
    ap.add_argument("--dlaa-frac", type=float, default=0.10, help="Fraction of real batch using clean GT->GT DLAA identity (scale_norm=0)")
    ap.add_argument("--pan-frac", type=float, default=0.35, help="Probability of sub-pixel pan temporal unrolling step")
    ap.add_argument("--extra-memmap", default="", help="Optional dir with train_mfx.u8, train_gt.u8, meta.json for low-RAM multi-genre 4K training")
    ap.add_argument("--extra-frac", type=float, default=0.0, help="Fraction of real batch sampled from --extra-memmap")
    ap.add_argument("--extra-weight", type=float, default=0.12, help="Loss weight on --extra-memmap slice to balance MSE gradient magnitude vs games")
    ap.add_argument("--extra-teacher-blend", type=float, default=0.25, help="Clean teacher blend for --extra-memmap 4K GT (already clean)")
    ap.add_argument("--eval-every", type=int, default=1000)
    ap.add_argument("--save-last", action="store_true", help="Save final cosine-annealed checkpoint instead of peak-PSNR step")
    ap.add_argument("--out-npz", required=True)
    ap.add_argument("--out-ctx", required=True)
    ap.add_argument("--out-tnr", required=True)
    args = ap.parse_args()

    train_spec = os.environ.get("TRAIN", "")
    val_spec = os.environ.get("VAL", "")
    if not train_spec or not val_spec:
        raise SystemExit("Please set TRAIN and VAL env vars.")

    t_load = time.time()
    tr = load_pair_dirs_tagged(train_spec)
    val_sets = [(os.path.basename(v.strip().rstrip("/")), load_pair_dirs(v.strip()), infer_scale_norm(v.strip())) for v in val_spec.split(";") if v.strip()]
    m_mm = g_mm = None
    mm_frames = 1
    if args.extra_memmap and args.extra_frac > 0.0:
        with open(os.path.join(args.extra_memmap, "meta.json")) as mf:
            mm_meta = json.load(mf)
        mm_frames = int(mm_meta.get("frames", 1))
        if mm_frames == 3:
            mm_shape = (int(mm_meta["count"]), 3, int(mm_meta["height"]), int(mm_meta["width"]), 3)
        else:
            mm_shape = (int(mm_meta["count"]), int(mm_meta["height"]), int(mm_meta["width"]), 3)
        m_mm = np.memmap(os.path.join(args.extra_memmap, "train_mfx.u8"), dtype=np.uint8, mode="r", shape=mm_shape)
        g_mm = np.memmap(os.path.join(args.extra_memmap, "train_gt.u8"), dtype=np.uint8, mode="r", shape=mm_shape)
        print(f"[V2-TNR] Mounted extra memmap: {mm_shape[0]} items (frames={mm_frames}, {mm_meta['height']}x{mm_meta['width']}), frac={args.extra_frac:.2f}", flush=True)
    print(f"[V2-TNR] Loaded {len(tr)} train frames in {time.time() - t_load:.1f}s (teacher_blend={args.teacher_blend})", flush=True)

    mx.random.seed(42)
    sys_net = DxmSrV2System()
    if args.init_v2 and os.path.exists(args.init_v2):
        zv = dict(np.load(args.init_v2))
        # Structured top-8 channel pruning warm-start if converting V3 InvB12 (12 ch) -> V4 InvB8 (8 ch)!
        pruned_info = ""
        if "tnr_p2_weight" in zv and "tnr_p3_weight" in zv:
            w2, w3 = zv["tnr_p2_weight"], zv["tnr_p3_weight"]
            if w2.shape == (12, 1, 1, 8) and w3.shape == (8, 1, 1, 12) and tuple(sys_net.tnr.p2.weight.shape) == (8, 1, 1, 8):
                imp = np.linalg.norm(w3[:, 0, 0, :], axis=0) * np.linalg.norm(w2[:, 0, 0, :], axis=1)
                idx8 = np.sort(np.argsort(-imp)[:8])
                zv["tnr_p2_weight"] = w2[idx8]
                zv["tnr_p2_bias"] = zv["tnr_p2_bias"][idx8]
                zv["tnr_p3_weight"] = w3[:, :, :, idx8]
                pruned_info = f", pruned InvB12->InvB8 top8={idx8.tolist()}"
        flat_params = []
        skipped = []
        for k, v in nn.utils.tree_flatten(sys_net.parameters()):
            fk = k.replace(".", "_")
            if fk in zv and tuple(zv[fk].shape) == tuple(v.shape):
                flat_params.append((k, mx.array(zv[fk].astype(np.float32))))
            elif fk in zv:
                skipped.append(f"{fk}{tuple(zv[fk].shape)}->{tuple(v.shape)}")
        sys_net.update(nn.utils.tree_unflatten(flat_params))
        print(f"[V4-TNR] Warm-started from {args.init_v2} ({len(flat_params)} matched{pruned_info}, skipped: {skipped})", flush=True)
    elif args.init_ms2l and os.path.exists(args.init_ms2l):
        z1 = dict(np.load(args.init_ms2l))
        # Warm-start Pass 2 backbone from trained Stage-1 MS2L-C8 weights!
        sys_net.tnr.c1.weight = mx.array(z1["c1_weight"])
        sys_net.tnr.c1.bias = mx.array(z1["c1_bias"])
        sys_net.tnr.d_lo.weight = mx.array(z1["d_lo_weight"])
        sys_net.tnr.d_lo.bias = mx.array(z1["d_lo_bias"])
        sys_net.tnr.d_hi.weight = mx.array(z1["d_hi_weight"])
        sys_net.tnr.d_hi.bias = mx.array(z1["d_hi_bias"])
        sys_net.tnr.p2.weight = mx.array(z1["p2_weight"])
        sys_net.tnr.p2.bias = mx.array(z1["p2_bias"])
        hw2 = np.array(sys_net.tnr.head.weight)
        hb2 = np.array(sys_net.tnr.head.bias)
        hw2[0] = z1["head_weight"][0]
        hb2[0] = z1["head_bias"][0]
        sys_net.tnr.head.weight = mx.array(hw2)
        sys_net.tnr.head.bias = mx.array(hb2)
        # Start ctx_detail near 1.0 (0.35 + sigmoid(0.62) ~= 1.0) and ctx_den low (-3.0)
        sys_net.ctx.head.bias = mx.array([0.62, -3.0, 0.5, 0.8], dtype=mx.float32)
        print(f"[V2-TNR] Warm-started Pass 2 backbone from {args.init_ms2l}", flush=True)
    mx.eval(sys_net.parameters())

    sched = optim.cosine_decay(args.lr, args.steps, 3e-5)
    opt = optim.Adam(learning_rate=sched)

    use_syn = args.emissive_frac > 0.0
    use_extra = m_mm is not None and args.extra_frac > 0.0
    b_syn = max(2, int(round(args.batch * args.emissive_frac))) if use_syn else 0
    b_real = max(2, args.batch - b_syn)
    b_extra = max(1, int(round(b_real * args.extra_frac))) if use_extra else 0
    b_game = max(1, b_real - b_extra) if use_extra else b_real
    if use_extra:
        print(f"[V2-TNR] Gradient-balanced batch: b_game={b_game}, b_extra={b_extra}, extra_weight={args.extra_weight:.3f}, extra_teacher={args.extra_teacher_blend:.2f}", flush=True)

    def _slice_loss(s0, s1, s2, t0s, t2s, add_temp=True, mv_px=None):
        l0 = composite_sr_loss(s0, t0s, w_l2=1.0, w_charb=0.0, w_grad=0.0,
                               w_ssim=args.w_ssim, w_grain=args.w_grain, w_halo=args.w_halo)
        l2 = composite_sr_loss(s2, t2s, w_l2=1.0, w_charb=0.0, w_grad=0.0,
                               w_ssim=args.w_ssim, w_grain=args.w_grain, w_halo=args.w_halo)
        if add_temp:
            s1_ref = shift_batch_bilinear(mx.stop_gradient(s1), mv_px[0], mv_px[1]) if mv_px is not None else mx.stop_gradient(s1)
            l_temp = mx.mean(mx.abs(rgb_to_luma(s2) - rgb_to_luma(s1_ref)))
            return 0.35 * l0 + 0.65 * l2 + args.w_temp * l_temp
        return 0.35 * l0 + 0.65 * l2

    def loss_fn_real(model: DxmSrV2System, m_lin0, m_lin1, m_lin2, target0_srgb, target2_srgb, scale_norm, mv_px):
        o0, h0, _ = model.forward_frame(m_lin0, prev_lin=None, temporal_weight=args.temporal_w, scale_norm=scale_norm, mv_px=None)
        o1, h1, _ = model.forward_frame(m_lin1, prev_lin=mx.stop_gradient(h0), temporal_weight=args.temporal_w, scale_norm=scale_norm, mv_px=mv_px)
        o2, _, _ = model.forward_frame(m_lin2, prev_lin=h1, temporal_weight=args.temporal_w, scale_norm=scale_norm, mv_px=mv_px)
        s0, s1, s2 = lin_to_srgb(o0), lin_to_srgb(o1), lin_to_srgb(o2)
        if use_extra:
            lg = _slice_loss(s0[:b_game], s1[:b_game], s2[:b_game], target0_srgb[:b_game], target2_srgb[:b_game], add_temp=True, mv_px=mv_px)
            le = _slice_loss(s0[b_game:], s1[b_game:], s2[b_game:], target0_srgb[b_game:], target2_srgb[b_game:], add_temp=(mm_frames != 3), mv_px=mv_px)
            return lg + args.extra_weight * le
        return _slice_loss(s0, s1, s2, target0_srgb, target2_srgb, add_temp=True, mv_px=mv_px)

    def loss_fn_syn(model: DxmSrV2System, m_lin0, m_lin1, m_lin2, target0_srgb, target2_srgb, scale_norm, mv_px,
                    em_m0, em_m1, em_m2, em_gt0_lin, em_gt2_lin, em_sn):
        loss_real = loss_fn_real(model, m_lin0, m_lin1, m_lin2, target0_srgb, target2_srgb, scale_norm, mv_px)
        eo0, eh0, _ = model.forward_frame(em_m0, prev_lin=None, temporal_weight=args.temporal_w, scale_norm=em_sn)
        eo1, eh1, _ = model.forward_frame(em_m1, prev_lin=mx.stop_gradient(eh0), temporal_weight=args.temporal_w, scale_norm=em_sn)
        eo2, _, _ = model.forward_frame(em_m2, prev_lin=eh1, temporal_weight=args.temporal_w, scale_norm=em_sn)
        eo2_1f, _, _ = model.forward_frame(em_m2, prev_lin=None, temporal_weight=args.temporal_w, scale_norm=em_sn)
        es2, es2_1f = lin_to_srgb(eo2), lin_to_srgb(mx.stop_gradient(eo2_1f))
        eg2 = lin_to_srgb(em_gt2_lin)
        dark_mask = mx.stop_gradient((rgb_to_mulaw(em_gt2_lin) < 0.35).astype(mx.float32))
        l_pure_ghost = mx.mean(dark_mask * ((es2 - es2_1f) ** 2))
        l_em_fid = mx.mean((es2 - eg2) ** 2) + 0.30 * mx.mean((rgb_to_mulaw(eo2) - rgb_to_mulaw(em_gt2_lin)) ** 2)
        return loss_real + 0.50 * l_pure_ghost + 0.004 * l_em_fid

    step_fn = nn.value_and_grad(sys_net, loss_fn_syn if use_syn else loss_fn_real)
    rng = np.random.default_rng(0)
    t0 = time.time()
    acc = 0.0
    best_score = -1e9
    best_flat = None

    for it in range(1, args.steps + 1):
        noise_amp = args.sim_noise if (it % 3 == 0) else 0.0
        k0, k1, k2 = mx.random.key(it * 3), mx.random.key(it * 3 + 1), mx.random.key(it * 3 + 2)
        do_pan = (args.pan_frac > 0.0) and (rng.random() < args.pan_frac)
        mv_px = None
        if do_pan:
            vx = float(rng.uniform(-1.75, 1.75))
            vy = float(rng.uniform(-1.75, 1.75))
            if abs(vx) < 0.15 and abs(vy) < 0.15:
                vx = 0.55
            mv_px = (vx, vy)

        if use_extra and mm_frames == 3:
            m_lin_g, g_srgb_g, sn_g = sample_batch_tagged(tr, rng, b_game, args.patch, dlaa_frac=args.dlaa_frac)
            m0_e, m1_e, m2_e, g0_e, g2_e = sample_memmap_triplet_batch(m_mm, g_mm, rng, b_extra, args.patch)
            sn_real = mx.concatenate([sn_g, mx.full((b_extra,), 0.50, dtype=mx.float32)], axis=0)
            mv_px = None  # memmap triplets already have native motion
            m0_g = add_render_noise_mx(m_lin_g, noise_amp, k0)
            m1_g = add_render_noise_mx(m_lin_g, noise_amp, k1)
            m2_g = add_render_noise_mx(m_lin_g, noise_amp, k2)
            m0 = mx.concatenate([m0_g, add_render_noise_mx(m0_e, noise_amp * 0.5, k0)], axis=0)
            m1 = mx.concatenate([m1_g, add_render_noise_mx(m1_e, noise_amp * 0.5, k1)], axis=0)
            m2 = mx.concatenate([m2_g, add_render_noise_mx(m2_e, noise_amp * 0.5, k2)], axis=0)
            t_g = make_clean_teacher_batch(g_srgb_g, sigma_range=args.teacher_sigma, blend=args.teacher_blend)
            t0_e = make_clean_teacher_batch(g0_e, sigma_range=args.teacher_sigma, blend=args.extra_teacher_blend)
            t2_e = make_clean_teacher_batch(g2_e, sigma_range=args.teacher_sigma, blend=args.extra_teacher_blend)
            target0 = mx.concatenate([t_g, t0_e], axis=0)
            target2 = mx.concatenate([t_g, t2_e], axis=0)
        elif use_extra:
            m_lin_g, g_srgb_g, sn_g = sample_batch_tagged(tr, rng, b_game, args.patch, dlaa_frac=args.dlaa_frac)
            m_lin_e, g_srgb_e = sample_memmap_batch(m_mm, g_mm, rng, b_extra, args.patch)
            sn_real = mx.concatenate([sn_g, mx.full((b_extra,), 0.50, dtype=mx.float32)], axis=0)
            m_lin = mx.concatenate([m_lin_g, m_lin_e], axis=0)
            t_g = make_clean_teacher_batch(g_srgb_g, sigma_range=args.teacher_sigma, blend=args.teacher_blend)
            t_e = make_clean_teacher_batch(g_srgb_e, sigma_range=args.teacher_sigma, blend=args.extra_teacher_blend)
            target2 = mx.concatenate([t_g, t_e], axis=0)
            if mv_px is not None:
                m0 = add_render_noise_mx(shift_batch_bilinear(m_lin, -2.0 * mv_px[0], -2.0 * mv_px[1]), noise_amp, k0)
                m1 = add_render_noise_mx(shift_batch_bilinear(m_lin, -1.0 * mv_px[0], -1.0 * mv_px[1]), noise_amp, k1)
                m2 = add_render_noise_mx(m_lin, noise_amp, k2)
                target0 = shift_batch_bilinear(target2, -2.0 * mv_px[0], -2.0 * mv_px[1])
            else:
                target0 = target2
                m0 = add_render_noise_mx(m_lin, noise_amp, k0)
                m1 = add_render_noise_mx(m_lin, noise_amp, k1)
                m2 = add_render_noise_mx(m_lin, noise_amp, k2)
        else:
            m_lin, g_srgb, sn_real = sample_batch_tagged(tr, rng, b_real, args.patch, dlaa_frac=args.dlaa_frac)
            # DLAA samples (sn==0): use clean GT directly (no bilateral teacher blur) + tiny 0.003 jitter!
            t_clean = make_clean_teacher_batch(g_srgb, sigma_range=args.teacher_sigma, blend=args.teacher_blend)
            is_dlaa = (sn_real <= 1e-4).reshape(-1, 1, 1, 1)
            target2 = mx.where(is_dlaa, g_srgb, t_clean)
            n_eff = mx.where(is_dlaa, 0.003, noise_amp)
            if mv_px is not None:
                m0_b = shift_batch_bilinear(m_lin, -2.0 * mv_px[0], -2.0 * mv_px[1])
                m1_b = shift_batch_bilinear(m_lin, -1.0 * mv_px[0], -1.0 * mv_px[1])
                m0 = mx.maximum(m0_b * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k0) * n_eff), 0.0)
                m1 = mx.maximum(m1_b * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k1) * n_eff), 0.0)
                m2 = mx.maximum(m_lin * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k2) * n_eff), 0.0)
                target0 = shift_batch_bilinear(target2, -2.0 * mv_px[0], -2.0 * mv_px[1])
            else:
                target0 = target2
                m0 = mx.maximum(m_lin * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k0) * n_eff), 0.0)
                m1 = mx.maximum(m_lin * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k1) * n_eff), 0.0)
                m2 = mx.maximum(m_lin * (1.0 + mx.random.uniform(-1.0, 1.0, shape=m_lin.shape[:-1] + (1,), key=k2) * n_eff), 0.0)

        if use_syn:
            em0, em1, em2, eg0, eg2, em_sn = sample_cyberpunk_emissive_batch(rng, b_syn, args.patch)
            loss, grads = step_fn(sys_net, m0, m1, m2, target0, target2, sn_real, mv_px, em0, em1, em2, eg0, eg2, em_sn)
        else:
            loss, grads = step_fn(sys_net, m0, m1, m2, target0, target2, sn_real, mv_px)
        opt.update(sys_net, grads)
        mx.eval(sys_net.parameters(), opt.state)
        acc += float(loss.item())

        if it % args.eval_every == 0 or it == args.steps:
            parts = []
            scores = []
            for name, vd, vsn in val_sets:
                p1, p3, gr3, flk = eval_v2_multi_frame(sys_net, vd, temporal_w=args.temporal_w, sim_noise=0.0, scale_norm=vsn)
                parts.append(f"{name} 1f:{p1:.2f}/3f:{p3:.2f}dB hf:{gr3:.2f} flk:{flk:.2f}")
                scores.append(0.4 * p1 + 0.6 * p3)
            avg_s = sum(scores) / len(scores)
            g_err, g_psnr = eval_chevron_stress(sys_net, temporal_w=args.temporal_w)
            parts.append(f"chev ghost:{g_err:.2f} psnr:{g_psnr:.2f}dB")
            if use_syn:
                avg_s -= 0.15 * g_err
            if avg_s > best_score:
                best_score = avg_s
                best_flat = {k.replace(".", "_"): np.array(v) for k, v in nn.utils.tree_flatten(sys_net.parameters())}
            print(f"step {it:5d}/{args.steps} | loss {acc / args.eval_every:.5f} | " + " | ".join(parts) + f" | {time.time() - t0:.1f}s", flush=True)
            acc = 0.0

    os.makedirs(os.path.dirname(os.path.abspath(args.out_npz)), exist_ok=True)
    if args.save_last or best_flat is None:
        best_flat = {k.replace(".", "_"): np.array(v) for k, v in nn.utils.tree_flatten(sys_net.parameters())}
    np.savez(args.out_npz, **best_flat)
    ctx_h = pack_v2_ctx(best_flat)
    tnr_h = pack_v2_tnr(best_flat)
    write_bin(args.out_ctx, ctx_h, ARCH_V2_CTX)
    write_bin(args.out_tnr, tnr_h, ARCH_V2_TNR)
    write_inc(os.path.splitext(args.out_ctx)[0] + "_weights.inc", "kDxmSrV2CtxWeightsBits", ctx_h)
    write_inc(os.path.splitext(args.out_tnr)[0] + "_weights.inc", "kDxmSrV2TnrWeightsBits", tnr_h)
    print(f"Saved best V2-TNR ({best_score:.3f} dB avg): {args.out_npz}")


if __name__ == "__main__":
    main()
