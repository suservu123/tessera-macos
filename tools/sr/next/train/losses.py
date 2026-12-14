# SPDX-License-Identifier: LGPL-2.1-or-later
"""Composite perceptual + anti-grain loss functions for DXM-SR Next (MLX)."""

import mlx.core as mx
from model import rgb_to_luma


def charbonnier_loss(pred_srgb: mx.array, gt_srgb: mx.array, eps: float = 1e-3) -> mx.array:
    """Edge-preserving robust L1 loss (sharper than pure L2 MSE)."""
    diff = pred_srgb - gt_srgb
    return mx.mean(mx.sqrt(diff * diff + eps * eps))


def sobel_gradient_loss(pred_srgb: mx.array, gt_srgb: mx.array) -> mx.array:
    """L1 loss on horizontal + vertical spatial gradients to keep foliage/railings crisp."""
    lp = rgb_to_luma(pred_srgb)
    lg = rgb_to_luma(gt_srgb)
    p_gx = lp[:, :, 1:, :] - lp[:, :, :-1, :]
    g_gx = lg[:, :, 1:, :] - lg[:, :, :-1, :]
    p_gy = lp[:, 1:, :, :] - lp[:, :-1, :, :]
    g_gy = lg[:, 1:, :, :] - lg[:, :-1, :, :]
    return 0.5 * (mx.mean(mx.abs(p_gx - g_gx)) + mx.mean(mx.abs(p_gy - g_gy)))


def ssim_loss(pred_srgb: mx.array, gt_srgb: mx.array) -> mx.array:
    """Fast differentiable 3x3 windowed luma SSIM loss (1 - SSIM)."""
    x = rgb_to_luma(pred_srgb)
    y = rgb_to_luma(gt_srgb)

    def box3(t: mx.array) -> mx.array:
        return (
            t[:, 0:-2, 0:-2, :] + t[:, 0:-2, 1:-1, :] + t[:, 0:-2, 2:, :]
            + t[:, 1:-1, 0:-2, :] + t[:, 1:-1, 1:-1, :] + t[:, 1:-1, 2:, :]
            + t[:, 2:, 0:-2, :] + t[:, 2:, 1:-1, :] + t[:, 2:, 2:, :]
        ) * (1.0 / 9.0)

    mu_x = box3(x)
    mu_y = box3(y)
    var_x = mx.maximum(box3(x * x) - mu_x * mu_x, 0.0)
    var_y = mx.maximum(box3(y * y) - mu_y * mu_y, 0.0)
    cov_xy = box3(x * y) - mu_x * mu_y

    c1 = 0.01 * 0.01
    c2 = 0.03 * 0.03
    num = (2.0 * mu_x * mu_y + c1) * (2.0 * cov_xy + c2)
    den = (mu_x * mu_x + mu_y * mu_y + c1) * (var_x + var_y + c2)
    return mx.mean(1.0 - num / mx.maximum(den, 1e-6))


def grain_penalty_loss(pred_srgb: mx.array, gt_srgb: mx.array) -> mx.array:
    """Penalize excess high-frequency pixel chatter above ground truth (targets FSR 4-class low grain)."""
    lp = rgb_to_luma(pred_srgb)
    lg = rgb_to_luma(gt_srgb)

    def hf_energy(t: mx.array) -> mx.array:
        avg4 = 0.25 * (t[:, 0:-2, 1:-1, :] + t[:, 2:, 1:-1, :] + t[:, 1:-1, 0:-2, :] + t[:, 1:-1, 2:, :])
        return mx.abs(t[:, 1:-1, 1:-1, :] - avg4)

    excess_hf = mx.maximum(hf_energy(lp) - hf_energy(lg), 0.0)
    return mx.mean(excess_hf)


def halo_penalty_loss(pred_srgb: mx.array, gt_srgb: mx.array) -> mx.array:
    """Directly penalize luma overshoot beyond ground-truth 3x3 local [min, max] (zero halos)."""
    lp = rgb_to_luma(pred_srgb)
    lg = rgb_to_luma(gt_srgb)
    nb = [
        lg[:, 0:-2, 0:-2, :], lg[:, 0:-2, 1:-1, :], lg[:, 0:-2, 2:, :],
        lg[:, 1:-1, 0:-2, :], lg[:, 1:-1, 1:-1, :], lg[:, 1:-1, 2:, :],
        lg[:, 2:,   0:-2, :], lg[:, 2:,   1:-1, :], lg[:, 2:,   2:, :],
    ]
    lo = nb[0]
    hi = nb[0]
    for t in nb[1:]:
        lo = mx.minimum(lo, t)
        hi = mx.maximum(hi, t)
    c = lp[:, 1:-1, 1:-1, :]
    ov = mx.maximum(c - hi, 0.0) + mx.maximum(lo - c, 0.0)
    return mx.mean(ov)


def temporal_consistency_loss(pred_t: mx.array, warped_pred_prev: mx.array, valid_mask: mx.array) -> mx.array:
    """Phase 3 hook: L1 temporal stability loss across motion-warped consecutive frames."""
    return mx.mean(mx.abs(pred_t - warped_pred_prev) * valid_mask)


def composite_sr_loss(
    pred_srgb: mx.array,
    gt_srgb: mx.array,
    w_l2: float = 1.0,
    w_charb: float = 0.25,
    w_grad: float = 0.15,
    w_ssim: float = 0.10,
    w_grain: float = 0.20,
    w_halo: float = 0.0,
) -> mx.array:
    loss = mx.array(0.0)
    if w_l2 > 0.0:
        loss = loss + w_l2 * mx.mean((pred_srgb - gt_srgb) ** 2)
    if w_charb > 0.0:
        loss = loss + w_charb * charbonnier_loss(pred_srgb, gt_srgb)
    if w_grad > 0.0:
        loss = loss + w_grad * sobel_gradient_loss(pred_srgb, gt_srgb)
    if w_ssim > 0.0:
        loss = loss + w_ssim * ssim_loss(pred_srgb, gt_srgb)
    if w_grain > 0.0:
        loss = loss + w_grain * grain_penalty_loss(pred_srgb, gt_srgb)
    if w_halo > 0.0:
        loss = loss + w_halo * halo_penalty_loss(pred_srgb, gt_srgb)
    return loss
