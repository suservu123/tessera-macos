# SPDX-License-Identifier: LGPL-2.1-or-later
"""DXM-SR Next (Experimental) — MLX model matching experiment/shaders/dxm_sr_next.metal 1-to-1."""

import mlx.core as mx
import mlx.nn as nn

LOG_SCALE = 0.0813755
INV_LOG_SCALE = 12.288711


def lrelu(x: mx.array) -> mx.array:
    return mx.where(x >= 0.0, x, x * 0.125)


def smoothstep(e0: float, e1: float, x: mx.array) -> mx.array:
    t = mx.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def sanitize_hdr(rgb: mx.array) -> mx.array:
    return mx.where(rgb >= 0.0, mx.minimum(rgb, 64000.0), 0.0)


def rgb_to_luma(rgb: mx.array) -> mx.array:
    return 0.25 * rgb[..., 0:1] + 0.5 * rgb[..., 1:2] + 0.25 * rgb[..., 2:3]


def rgb_to_mulaw(rgb: mx.array) -> mx.array:
    yl = rgb_to_luma(sanitize_hdr(rgb))
    return mx.log2(150.0 * yl + 1.0) * LOG_SCALE


def lin_to_srgb(rgb: mx.array) -> mx.array:
    c = mx.clip(rgb, 0.0, 1.0)
    return mx.where(c <= 0.0031308, c * 12.92, 1.055 * mx.power(mx.maximum(c, 1e-8), 1.0 / 2.4) - 0.055)


def edge_pad_2d(x: mx.array, top: int, bottom: int, left: int, right: int) -> mx.array:
    """Edge-replicate pad NHWC array along H and W."""
    if top > 0:
        x = mx.concatenate([mx.repeat(x[:, 0:1, :, :], top, axis=1), x], axis=1)
    if bottom > 0:
        x = mx.concatenate([x, mx.repeat(x[:, -1:, :, :], bottom, axis=1)], axis=1)
    if left > 0:
        x = mx.concatenate([mx.repeat(x[:, :, 0:1, :], left, axis=2), x], axis=2)
    if right > 0:
        x = mx.concatenate([x, mx.repeat(x[:, :, -1:, :], right, axis=2)], axis=2)
    return x


def pixel_unshuffle_2x2(x: mx.array) -> mx.array:
    """Pack (N, 2*Hq, 2*Wq, 1) -> (N, Hq, Wq, 4) in [TL, TR, BL, BR] order."""
    tl = x[:, 0::2, 0::2, :]
    tr = x[:, 0::2, 1::2, :]
    bl = x[:, 1::2, 0::2, :]
    br = x[:, 1::2, 1::2, :]
    return mx.concatenate([tl, tr, bl, br], axis=-1)


def pixel_shuffle_2x2(x: mx.array) -> mx.array:
    """Unpack (N, Hq, Wq, 4) [TL, TR, BL, BR] -> (N, 2*Hq, 2*Wq, 1)."""
    n, hq, wq, _ = x.shape
    # Reshape [TL, TR, BL, BR] -> (N, Hq, Wq, 2, 2) -> transpose -> (N, Hq*2, Wq*2, 1)
    y = mx.reshape(x, (n, hq, wq, 2, 2))
    y = mx.transpose(y, (0, 1, 3, 2, 4))
    return mx.reshape(y, (n, hq * 2, wq * 2, 1))


class DxmSrS2DNet(nn.Module):
    """Fully-Fused Space-to-Depth 2x2 FasterNet-Partial Neural SR (matches dxm_sr_next_s2d)."""

    def __init__(self):
        super().__init__()
        # Layer 1: dw3x3(4) + pw(4 -> 8)
        self.d1 = nn.Conv2d(4, 4, 3, groups=4)
        self.p1 = nn.Conv2d(4, 8, 1)
        # Layer 2 (FasterNet Partial-Channel Mixing): dw3x3 ONLY on first 4 channels + pw(8 -> 8) + residual
        self.d2_part = nn.Conv2d(4, 4, 3, groups=4)
        self.p2 = nn.Conv2d(8, 8, 1)
        # Dual Head: 8 -> 8 ([0..3] = dv_detail, [4..7] = alpha_denoise logit)
        self.head = nn.Conv2d(8, 8, 1)

        # Gentle small-head init so gradients flow cleanly without early blow-up;
        # initialize denoise logit bias negative (-4.0) so initial denoise is light.
        self.head.weight = self.head.weight * 0.05
        self.head.bias = mx.array([0.0, 0.0, 0.0, 0.0, -4.0, -4.0, -4.0, -4.0], dtype=mx.float32)

    def predict_maps(self, y_mulaw: mx.array, strength: float = 1.0, denoise_strength: float = 1.0):
        """Given full-res mu-law luma (N, H, W, 1), return (dv, alpha_denoise) of shape (N, H, W, 1)."""
        _, h, w, _ = y_mulaw.shape
        pad_h = h % 2
        pad_w = w % 2

        # Edge-pad full-res luma by 4 px (2 half-res quads) on each side before 2x2 unshuffle.
        # This matches Metal's clamp(gx, 0, w-1) / clamp(gy, 0, h-1) exactly on both even and odd sizes.
        y_pad = edge_pad_2d(y_mulaw, 4, 4 + pad_h, 4, 4 + pad_w)
        q = pixel_unshuffle_2x2(y_pad)  # (N, Hq+4, Wq+4, 4)

        # Layer 1 on (Hq+2, Wq+2)
        d1_out = self.d1(q)
        f1 = lrelu(self.p1(d1_out))  # (N, Hq+2, Wq+2, 8)

        # Layer 2 (FasterNet Partial-Channel Mixing + Residual Skip) on (Hq, Wq)
        f1_lo = f1[..., :4]
        f1_hi = f1[..., 4:]
        d_part = self.d2_part(f1_lo)  # (N, Hq, Wq, 4)
        skip_lo = f1_lo[:, 1:-1, 1:-1, :]
        skip_hi = f1_hi[:, 1:-1, 1:-1, :]
        mixed_in = mx.concatenate([d_part, skip_hi], axis=-1)
        f2 = lrelu(self.p2(mixed_in) + mx.concatenate([skip_lo, skip_hi], axis=-1))

        # Dual Head
        raw = self.head(f2)  # (N, Hq, Wq, 8)
        raw_dv = raw[..., :4]
        raw_den = raw[..., 4:]

        dv_q = mx.clip(raw_dv * strength, -0.25, 0.25)
        den_q = mx.sigmoid(mx.clip(raw_den, -10.0, 10.0)) * denoise_strength

        dv = pixel_shuffle_2x2(dv_q)[:, :h, :w, :]
        den = pixel_shuffle_2x2(den_q)[:, :h, :w, :]
        return dv, den

    def apply_fused_landing(
        self,
        rgb_lin: mx.array,
        dv: mx.array,
        alpha_denoise: mx.array,
        crisp: float = 0.0,
        dark_guard: bool = True,
        spec_guard: bool = True,
    ) -> mx.array:
        """Differentiable 1-to-1 equivalent of finish_pixel_from_stencil in dxm_sr_next.metal."""
        rgb_s = sanitize_hdr(rgb_lin)
        yc = rgb_to_mulaw(rgb_s)  # (N, H, W, 1)
        yp = edge_pad_2d(yc, 1, 1, 1, 1)

        y_ul = yp[:, 0:-2, 0:-2, :]
        y_u  = yp[:, 0:-2, 1:-1, :]
        y_ur = yp[:, 0:-2, 2:,   :]
        y_l  = yp[:, 1:-1, 0:-2, :]
        y_r  = yp[:, 1:-1, 2:,   :]
        y_dl = yp[:, 2:,   0:-2, :]
        y_d  = yp[:, 2:,   1:-1, :]
        y_dr = yp[:, 2:,   2:,   :]

        mn_nb = mx.minimum(
            mx.minimum(mx.minimum(y_ul, y_u), mx.minimum(y_ur, y_l)),
            mx.minimum(mx.minimum(y_r, y_dl), mx.minimum(y_d, y_dr)),
        )
        mx_nb = mx.maximum(
            mx.maximum(mx.maximum(y_ul, y_u), mx.maximum(y_ur, y_l)),
            mx.maximum(mx.maximum(y_r, y_dl), mx.maximum(y_d, y_dr)),
        )
        mn = mx.minimum(mn_nb, yc)
        mx_v = mx.maximum(mx_nb, yc)
        rng = mx_v - mn

        yt = ((y_ul + 2.0 * y_u + y_ur) + 2.0 * (y_l + 2.0 * yc + y_r) + (y_dl + 2.0 * y_d + y_dr)) * 0.0625

        # 4-axis coherent line guard
        span = mx.maximum(yc - mn, mx_v - yc)
        thr_hi = mn + 0.45 * (yc - mn)
        thr_lo = mx_v - 0.45 * (mx_v - yc)
        bright_l = ((yc - mn) > (mx_v - yc)) & (
            (mx.minimum(y_l, y_r) >= thr_hi)
            | (mx.minimum(y_u, y_d) >= thr_hi)
            | (mx.minimum(y_ul, y_dr) >= thr_hi)
            | (mx.minimum(y_ur, y_dl) >= thr_hi)
        )
        dark_l = ((mx_v - yc) >= (yc - mn)) & (
            (mx.maximum(y_l, y_r) <= thr_lo)
            | (mx.maximum(y_u, y_d) <= thr_lo)
            | (mx.maximum(y_ul, y_dr) <= thr_lo)
            | (mx.maximum(y_ur, y_dl) <= thr_lo)
        )
        is_line = (span > 0.006) & (bright_l | dark_l)

        # 3x3 Sobel coherence
        gx = ((y_ur + 2.0 * y_r + y_dr) - (y_ul + 2.0 * y_l + y_dl)) * 0.25
        gy = ((y_dl + 2.0 * y_d + y_dr) - (y_ul + 2.0 * y_u + y_ur)) * 0.25
        gmag = mx.sqrt(gx * gx + gy * gy + 1e-12)
        coh = mx.clip(gmag / (0.45 * rng + 1e-4), 0.0, 1.0)

        spec_protect = smoothstep(0.55, 0.75, yt) if spec_guard else mx.zeros_like(yt)
        incoh = (1.0 - smoothstep(0.16, 0.44, coh)) * mx.where(is_line, 0.0, 1.0)

        yc_clean = yc
        if dark_guard:
            is_dark = yc < mn_nb
            is_bright_out = (yc > mx_nb) & (spec_protect < 0.5)
            outlier = (~is_line) & (is_dark | is_bright_out)
            clamped = mx.clip(yc, mn_nb, mx_nb)
            w_out = 0.75 * incoh * (1.0 - spec_protect)
            yc_clean = mx.where(outlier, yc * (1.0 - w_out) + clamped * w_out, yc)

        den_w = mx.clip(alpha_denoise, 0.0, 1.0) * (1.0 - spec_protect)
        v_base = yc_clean * (1.0 - den_w) + yt * den_w

        dy_crisp = mx.zeros_like(yc)
        if crisp > 0.0:
            sil_damp = smoothstep(0.14, 0.30, rng) * smoothstep(0.60, 0.86, coh)
            foliage_crisp = (
                (1.0 - den_w)
                * (1.0 - sil_damp)
                * smoothstep(0.012, 0.060, rng)
                * (1.0 - smoothstep(0.22, 0.36, rng))
            )
            dy_crisp = crisp * foliage_crisp * (yc - yt)

        e = mx.minimum(0.5 * rng, 0.02 + 0.25 * rng)
        v_new = mx.maximum(0.0, mx.clip(v_base + dy_crisp + dv, mn - e, mx_v + e))
        yl_new = (mx.exp(v_new * (INV_LOG_SCALE * 0.69314718056)) - 1.0) * (1.0 / 150.0)

        yl_old = rgb_to_luma(rgb_s)
        ratio = mx.where(yl_old > 1e-5, mx.clip(yl_new / mx.maximum(yl_old, 1e-5), 0.0, 8.0), 1.0)
        return mx.clip(rgb_s * ratio, 0.0, 64000.0)

    def __call__(
        self,
        rgb_lin: mx.array,
        strength: float = 1.0,
        denoise_strength: float = 1.0,
        crisp: float = 0.0,
        dark_guard: bool = True,
        spec_guard: bool = True,
    ) -> mx.array:
        y = rgb_to_mulaw(rgb_lin)
        dv, den = self.predict_maps(y, strength=strength, denoise_strength=denoise_strength)
        return self.apply_fused_landing(
            rgb_lin, dv, den, crisp=crisp, dark_guard=dark_guard, spec_guard=spec_guard
        )


class DxmSrMS2LNet(nn.Module):
    """Multi-Scale 2-Layer Full-Res CNN matching dxm_sr_next_ms2l_c8 (4+4) and dxm_sr_next_ms2l_c12 (4+8).

    Layer 1: 3x3 conv (1 -> C) at full resolution (exact 1-pixel translation equivariance).
    Layer 2: Split channels into:
      - c_lo (4 ch): dw 3x3 dilation=1 -> 5x5 RF (razor-sharp 1-pixel edge deconvolution)
      - c_hi (4 or 8 ch): dw 3x3 dilation=2 -> 7x7 RF (noise vs texture separation, long edges)
      Followed by pointwise C -> C + LeakyReLU(0.125) + 1x1 head C -> 1 (dv_detail).
    Fused epilogue: single-read RGB + halo_env clamp matching fast_halo_epilogue in Metal 1-to-1.
    """

    def __init__(self, c_lo: int = 4, c_hi: int = 4):
        super().__init__()
        self.c_lo = c_lo
        self.c_hi = c_hi
        self.C = c_lo + c_hi
        self.c1 = nn.Conv2d(1, self.C, 3)
        self.d_lo = nn.Conv2d(c_lo, c_lo, 3, dilation=1, groups=c_lo)
        self.d_hi = nn.Conv2d(c_hi, c_hi, 3, dilation=2, groups=c_hi)
        self.p2 = nn.Conv2d(self.C, self.C, 1)
        self.head = nn.Conv2d(self.C, 1, 1)
        self.head.weight = self.head.weight * 0.05
        self.head.bias = mx.zeros((1,), dtype=mx.float32)

    def predict_dv(self, y_mulaw: mx.array, strength: float = 1.0) -> mx.array:
        # Halo = 3 (1 from c1 + 2 from d_hi dil=2)
        f1 = lrelu(self.c1(edge_pad_2d(y_mulaw, 3, 3, 3, 3)))
        lo_in = f1[:, 1:-1, 1:-1, : self.c_lo]
        hi_in = f1[..., self.c_lo :]
        d_lo = self.d_lo(lo_in)
        d_hi = self.d_hi(hi_in)
        x = lrelu(self.p2(mx.concatenate([d_lo, d_hi], axis=-1)))
        return mx.clip(self.head(x) * strength, -0.25, 0.25)

    def apply_fast_halo(self, rgb_lin: mx.array, dv: mx.array, crisp: float = 0.0, use_clamp: bool = True) -> mx.array:
        """Exact 1-to-1 match with fast_halo_epilogue in dxm_sr_next.metal."""
        rgb_s = sanitize_hdr(rgb_lin)
        yc = rgb_to_mulaw(rgb_s)
        if use_clamp or crisp > 0.0:
            yp = edge_pad_2d(yc, 1, 1, 1, 1)
            y_ul = yp[:, 0:-2, 0:-2, :]
            y_u  = yp[:, 0:-2, 1:-1, :]
            y_ur = yp[:, 0:-2, 2:,   :]
            y_l  = yp[:, 1:-1, 0:-2, :]
            y_r  = yp[:, 1:-1, 2:,   :]
            y_dl = yp[:, 2:,   0:-2, :]
            y_d  = yp[:, 2:,   1:-1, :]
            y_dr = yp[:, 2:,   2:,   :]
            mn = mx.stop_gradient(mx.minimum(
                mx.minimum(mx.minimum(mx.minimum(y_ul, y_u), mx.minimum(y_ur, y_l)),
                           mx.minimum(mx.minimum(y_r, y_dl), mx.minimum(y_d, y_dr))),
                yc,
            ))
            mx_v = mx.stop_gradient(mx.maximum(
                mx.maximum(mx.maximum(mx.maximum(y_ul, y_u), mx.maximum(y_ur, y_l)),
                           mx.maximum(mx.maximum(y_r, y_dl), mx.maximum(y_d, y_dr))),
                yc,
            ))
            rng = mx.stop_gradient(mx_v - mn)
            v_base = yc
            if crisp > 0.0:
                yt = mx.stop_gradient(((y_ul + 2.0 * y_u + y_ur) + 2.0 * (y_l + 2.0 * yc + y_r) + (y_dl + 2.0 * y_d + y_dr)) * 0.0625)
                gate = mx.stop_gradient(smoothstep(0.012, 0.060, rng) * (1.0 - smoothstep(0.22, 0.36, rng)))
                v_base = yc + crisp * gate * (yc - yt)
            e = mx.stop_gradient(mx.minimum(0.5 * rng, 0.02 + 0.25 * rng))
            v_new = mx.maximum(0.0, mx.clip(v_base + dv, mn - e, mx_v + e))
        else:
            v_new = mx.maximum(0.0, yc + dv)

        yl_new = (mx.exp(v_new * (INV_LOG_SCALE * 0.69314718056)) - 1.0) * (1.0 / 150.0)
        yl_old = rgb_to_luma(rgb_s)
        ratio = mx.where(yl_old > 1e-5, mx.clip(yl_new / mx.maximum(yl_old, 1e-5), 0.0, 8.0), 1.0)
        return mx.clip(rgb_s * ratio, 0.0, 64000.0)

    def __call__(self, rgb_lin: mx.array, strength: float = 1.0, crisp: float = 0.0, use_clamp: bool = True) -> mx.array:
        y = rgb_to_mulaw(rgb_lin)
        dv = self.predict_dv(y, strength=strength)
        return self.apply_fast_halo(rgb_lin, dv, crisp=crisp, use_clamp=use_clamp)
