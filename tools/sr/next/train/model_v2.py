# SPDX-License-Identifier: LGPL-2.1-or-later
"""DXM-SR Next v2 (TNR) — Differentiable MLX twin of experiment/shaders/dxm_sr_v2.metal.

Matches BOTH passes 1-to-1:
  - Pass 1 (V2ContextNet): Quarter-Res Mini-UNet (28x28 eff RF) -> (detail_gain, denoise, temporal, chroma)
  - Pass 2 (V2TNRNet): Full-Res Temporal MS2L-C8 + Dual Head + YCoCg chroma stabilization + Halo clamp
Includes packed fp16 .bin/.inc exporter and 2-pass MLX-vs-Metal GPU parity verifier.
"""

import argparse
import os
import struct
import subprocess
import tempfile

import mlx.core as mx
import mlx.nn as nn
import numpy as np

from model import (
    INV_LOG_SCALE,
    LOG_SCALE,
    edge_pad_2d,
    lin_to_srgb,
    lrelu,
    rgb_to_luma,
    rgb_to_mulaw,
    sanitize_hdr,
    smoothstep,
)

MAGIC = 0x534D5844
VERSION = 1
ARCH_V2_CTX = 6
ARCH_V2_TNR = 7


def rgb_to_ycocg_norm(rgb: mx.array):
    yl = rgb_to_luma(rgb)
    inv_y = mx.where(yl > 1e-4, 1.0 / (yl + 0.01), 0.0)
    co = (rgb[..., 0:1] - rgb[..., 2:3]) * inv_y
    cg = (rgb[..., 1:2] - 0.5 * (rgb[..., 0:1] + rgb[..., 2:3])) * inv_y
    return yl, co, cg


def ycocg_norm_to_rgb(yl_new: mx.array, co_norm: mx.array, cg_norm: mx.array) -> mx.array:
    scale = yl_new + 0.01
    co = co_norm * scale
    cg = cg_norm * scale
    tmp = yl_new - 0.5 * cg
    r = tmp + 0.5 * co
    g = yl_new + 0.5 * cg
    b = tmp - 0.5 * co
    return mx.clip(mx.concatenate([r, g, b], axis=-1), 0.0, 64000.0)


def bilinear_sample_nhwc(img: mx.array, coords_y: mx.array, coords_x: mx.array) -> mx.array:
    """Exact Metal normalized filter::linear + clamp_to_edge sampling on NHWC tensor.
    coords_y, coords_x are pixel-space positions (0..H-1, 0..W-1 where pixel center is i + 0.5 -> index i).
    """
    _, h, w, _ = img.shape
    y = mx.clip(coords_y, 0.0, float(h - 1))
    x = mx.clip(coords_x, 0.0, float(w - 1))
    y0 = mx.floor(y).astype(mx.int32)
    x0 = mx.floor(x).astype(mx.int32)
    y1 = mx.minimum(y0 + 1, h - 1)
    x1 = mx.minimum(x0 + 1, w - 1)
    fy = (y - y0.astype(mx.float32))[None, :, :, None]
    fx = (x - x0.astype(mx.float32))[None, :, :, None]

    # Gather via advanced indexing on H, W
    v00 = img[:, y0, x0, :]
    v10 = img[:, y0, x1, :]
    v01 = img[:, y1, x0, :]
    v11 = img[:, y1, x1, :]
    return (v00 * (1.0 - fx) + v10 * fx) * (1.0 - fy) + (v01 * (1.0 - fx) + v11 * fx) * fy


def build_quarter_summary(curr_lin: mx.array, prev_lin: mx.array = None) -> mx.array:
    """Exact 4-channel MLX twin of V4 dxm_sr_v2_context input tile."""
    curr_s = sanitize_hdr(curr_lin)
    _, fh, fw, _ = curr_s.shape
    qw = (fw + 3) // 4
    qh = (fh + 3) // 4

    qy = mx.arange(qh, dtype=mx.float32)[:, None] * 4.0
    qx = mx.arange(qw, dtype=mx.float32)[None, :] * 4.0
    gy = mx.broadcast_to(qy, (qh, qw))
    gx = mx.broadcast_to(qx, (qh, qw))

    s00 = bilinear_sample_nhwc(curr_s, gy + 0.5, gx + 0.5)
    s10 = bilinear_sample_nhwc(curr_s, gy + 0.5, gx + 2.5)
    s01 = bilinear_sample_nhwc(curr_s, gy + 2.5, gx + 0.5)
    s11 = bilinear_sample_nhwc(curr_s, gy + 2.5, gx + 2.5)

    y00 = rgb_to_mulaw(s00)
    y10 = rgb_to_mulaw(s10)
    y01 = rgb_to_mulaw(s01)
    y11 = rgb_to_mulaw(s11)

    mean_y = (y00 + y10 + y01 + y11) * 0.25
    contrast_y = (mx.abs(y00 - mean_y) + mx.abs(y10 - mean_y) + mx.abs(y01 - mean_y) + mx.abs(y11 - mean_y)) * 0.5
    dark_weight = 1.0 - smoothstep(0.20, 0.55, mean_y)

    avg_rgb = (s00 + s10 + s01 + s11) * 0.25
    _, co_avg, cg_avg = rgb_to_ycocg_norm(avg_rgb)
    chroma_e = mx.clip(mx.abs(co_avg) + mx.abs(cg_avg), 0.0, 4.0) * 0.25

    return mx.stop_gradient(mx.concatenate([mean_y, contrast_y, dark_weight, chroma_e], axis=-1))


class V2ContextNet(nn.Module):
    """Pass 1 (V4): Quarter-Resolution 4-ch -> 16-ch Context Mini-UNet + ScalarFiLM scale head."""

    def __init__(self):
        super().__init__()
        self.d1 = nn.Conv2d(4, 4, 3, groups=4)
        self.p1 = nn.Conv2d(4, 16, 1)
        self.d2 = nn.Conv2d(16, 16, 3, groups=16)
        self.head = nn.Conv2d(16, 4, 1)
        self.head.weight = self.head.weight * 0.05
        # Priors: detail_gain ~= 1.0 (0.35 + sigmoid(0.62)), denoise low, temporal/chroma moderate
        self.head.bias = mx.array([0.62, -2.5, 0.8, 0.9], dtype=mx.float32)
        # Zero-initialized uniform scale_norm FiLM + additive bias (0 extra textures, maxTG=1024!)
        self.scale_bias = mx.zeros((4,), dtype=mx.float32)
        self.scale_film = mx.zeros((4,), dtype=mx.float32)

    def __call__(self, q0: mx.array, scale_norm=0.35) -> mx.array:
        qp = edge_pad_2d(q0, 2, 2, 2, 2)
        f1 = lrelu(self.p1(self.d1(qp)))
        f2 = lrelu(self.d2(f1))
        base_logits = self.head(f2)
        if isinstance(scale_norm, mx.array):
            sn = mx.clip(scale_norm.reshape(-1, 1, 1, 1), 0.0, 1.0)
        else:
            sn = float(np.clip(scale_norm, 0.0, 1.0))
        aux_mul = mx.clip(sn * self.scale_film, -0.5, 0.5)
        logits = base_logits * (1.0 + aux_mul) + sn * self.scale_bias
        sig = mx.sigmoid(mx.clip(logits, -10.0, 10.0))
        return mx.concatenate([0.35 + sig[..., 0:1], sig[..., 1:4]], axis=-1)


class V2TNRNet(nn.Module):
    """Pass 2 (V4): Full-Res MS2L-C8-InvB12 (4 dil=1 + 4 dil=2, 7x7 RF + 8->12->8 MLP + ResSkip) + Motion-Adaptive hb.zw."""

    def __init__(self):
        super().__init__()
        self.c1 = nn.Conv2d(1, 8, 3)
        self.d_lo = nn.Conv2d(4, 4, 3, groups=4, dilation=1)
        self.d_hi = nn.Conv2d(4, 4, 3, groups=4, dilation=2)
        self.p2 = nn.Conv2d(8, 12, 1)
        self.p3 = nn.Conv2d(12, 8, 1)
        self.head = nn.Conv2d(8, 2, 1)  # [0]=dv_detail, [1]=local_denoise logit
        self.mv_mod_w = mx.zeros((2,), dtype=mx.float32)  # [0]=mv_temp_w (hb.z), [1]=mv_dv_w (hb.w)
        self.p2.weight = self.p2.weight * 0.3
        self.p3.weight = self.p3.weight * 0.3
        self.head.weight = self.head.weight * 0.05
        self.head.bias = mx.array([0.0, -1.5], dtype=mx.float32)

    def __call__(
        self,
        curr_lin: mx.array,
        ctx_qtr: mx.array,
        prev_lin: mx.array = None,
        strength: float = 1.0,
        temporal_weight: float = 0.65,
        denoise_weight: float = 1.0,
        chroma_weight: float = 0.85,
        spec_guard: bool = True,
        mv_px: tuple = None,
    ) -> mx.array:
        curr_s = sanitize_hdr(curr_lin)
        _, h, w, _ = curr_s.shape
        yc = rgb_to_mulaw(curr_s)

        # V3 MS2L-C8-InvB12 backbone (matches 2-barrier 6.60 KB SRAM Metal kernel 1-to-1)
        f1 = lrelu(self.c1(edge_pad_2d(yc, 3, 3, 3, 3)))
        f1_lo = f1[:, 1:-1, 1:-1, 0:4]
        f1_hi = f1[:, :, :, 4:8]
        d2 = mx.concatenate([self.d_lo(f1_lo), self.d_hi(f1_hi)], axis=-1)
        e_feat = lrelu(self.p2(d2))
        o_feat = f1[:, 2:-2, 2:-2, :] + lrelu(self.p3(e_feat))
        raw = self.head(o_feat)
        dv_raw = mx.clip(raw[..., 0:1], -0.25, 0.25)
        den_local = mx.sigmoid(mx.clip(raw[..., 1:2], -10.0, 10.0))

        # 3x3 local neighborhood from yc (stop_gradient on input-only stats for fast MLX training)
        yp = edge_pad_2d(yc, 1, 1, 1, 1)
        y_ul, y_u, y_ur = yp[:, 0:-2, 0:-2, :], yp[:, 0:-2, 1:-1, :], yp[:, 0:-2, 2:, :]
        y_l, y_r = yp[:, 1:-1, 0:-2, :], yp[:, 1:-1, 2:, :]
        y_dl, y_d, y_dr = yp[:, 2:, 0:-2, :], yp[:, 2:, 1:-1, :], yp[:, 2:, 2:, :]
        mn = mx.stop_gradient(
            mx.minimum(
                mx.minimum(mx.minimum(mx.minimum(y_ul, y_u), mx.minimum(y_ur, y_l)),
                           mx.minimum(mx.minimum(y_r, y_dl), mx.minimum(y_d, y_dr))),
                yc,
            )
        )
        mx_v = mx.stop_gradient(
            mx.maximum(
                mx.maximum(mx.maximum(mx.maximum(y_ul, y_u), mx.maximum(y_ur, y_l)),
                           mx.maximum(mx.maximum(y_r, y_dl), mx.maximum(y_d, y_dr))),
                yc,
            )
        )
        rng = mx.stop_gradient(mx_v - mn)
        g_h = mx.abs(y_l - y_r)
        g_v = mx.abs(y_u - y_d)
        g_d1 = mx.abs(y_ul - y_dr)
        g_d2 = mx.abs(y_ur - y_dl)
        wh, wv = 1.0 / (g_h + 0.02), 1.0 / (g_v + 0.02)
        wd1, wd2 = 1.0 / (g_d1 + 0.02), 1.0 / (g_d2 + 0.02)
        y_dir = (wh * 0.5 * (y_l + y_r) + wv * 0.5 * (y_u + y_d) +
                 wd1 * 0.5 * (y_ul + y_dr) + wd2 * 0.5 * (y_ur + y_dl)) / (wh + wv + wd1 + wd2)
        yt = mx.stop_gradient(0.5 * yc + 0.5 * y_dir)
        mu = mx.stop_gradient((y_ul + y_u + y_ur + y_l + yc + y_r + y_dl + y_d + y_dr) * (1.0 / 9.0))
        var = mx.stop_gradient(
            ((y_ul - mu) ** 2 + (y_u - mu) ** 2 + (y_ur - mu) ** 2 +
             (y_l - mu) ** 2 + (yc - mu) ** 2 + (y_r - mu) ** 2 +
             (y_dl - mu) ** 2 + (y_d - mu) ** 2 + (y_dr - mu) ** 2) * (1.0 / 9.0)
        )
        sigma = mx.stop_gradient(mx.sqrt(mx.maximum(var, 1e-6)))

        # Bilinear upsample ctx_qtr (N, QH, QW, 4) -> (N, H, W, 4) matching Metal normalized sampler
        _, qh, qw, _ = ctx_qtr.shape
        fy = ((mx.arange(h, dtype=mx.float32) + 0.5) / float(h)) * float(qh) - 0.5
        fx = ((mx.arange(w, dtype=mx.float32) + 0.5) / float(w)) * float(qw) - 0.5
        ctx_full = bilinear_sample_nhwc(
            ctx_qtr,
            mx.broadcast_to(fy[:, None], (h, w)),
            mx.broadcast_to(fx[None, :], (h, w)),
        )
        ctx_detail = ctx_full[..., 0:1]
        ctx_den = ctx_full[..., 1:2]
        ctx_temp = ctx_full[..., 2:3]
        ctx_chroma = ctx_full[..., 3:4]

        # YCoCg temporal stabilization with strict variance clipping + capped disocclusion + chroma & HDR emissive guards
        _, co_c, cg_c = rgb_to_ycocg_norm(curr_s)
        y_acc = yc
        co_acc = co_c
        cg_acc = cg_c
        mv_mag = 0.0
        if mv_px is not None:
            mvx, mvy = float(mv_px[0]), float(mv_px[1])
            mv_mag = min(1.0, float(np.hypot(mvx, mvy)) / 16.0)

        if prev_lin is not None and temporal_weight > 0.0:
            prev_s = sanitize_hdr(prev_lin)
            if mv_px is not None:
                mvx, mvy = float(mv_px[0]), float(mv_px[1])
                uv_y = mx.broadcast_to(((mx.arange(h, dtype=mx.float32) + 0.5 + mvy) / float(h))[:, None], (h, w))
                uv_x = mx.broadcast_to(((mx.arange(w, dtype=mx.float32) + 0.5 + mvx) / float(w))[None, :], (h, w))
                in_b = ((uv_x >= 0.0) & (uv_x <= 1.0) & (uv_y >= 0.0) & (uv_y <= 1.0)).astype(mx.float32)[None, :, :, None]
                prev_s = bilinear_sample_nhwc(prev_s, uv_y * float(h) - 0.5, uv_x * float(w) - 0.5)
            else:
                in_b = 1.0
            y_prev = rgb_to_mulaw(prev_s)
            c_lo = mx.maximum(mn, mu - 1.15 * sigma)
            c_hi = mx.minimum(mx_v, mu + 1.15 * sigma)
            y_prev_c = mx.clip(y_prev, c_lo, c_hi)
            disocc = mx.abs(y_prev - yc)
            rng_c = mx.minimum(rng, 0.16)
            disocc_gate = 1.0 - smoothstep(0.025 + 0.18 * rng_c, 0.080 + 0.40 * rng_c, disocc)
            _, co_p, cg_p = rgb_to_ycocg_norm(prev_s)
            c_diff = mx.abs(co_p - co_c) + mx.abs(cg_p - cg_c)
            chroma_gate = 1.0 - smoothstep(0.15, 0.45, c_diff)
            emissive_edge = smoothstep(0.56, 0.76, mx.maximum(yc, y_prev)) * smoothstep(0.12, 0.30, rng)
            mv_mod = mx.clip(1.0 + self.mv_mod_w[0] * mv_mag, 0.25, 1.25)
            w_t = mx.clip(temporal_weight * ctx_temp * mv_mod * disocc_gate * chroma_gate * (1.0 - 0.90 * emissive_edge), 0.0, 0.85) * in_b
            y_acc = yc * (1.0 - w_t) + y_prev_c * w_t
            if chroma_weight > 0.0:
                w_c = mx.clip(w_t * ctx_chroma * chroma_weight, 0.0, 0.85)
                co_acc = co_c * (1.0 - w_c) + co_p * w_c
                cg_acc = cg_c * (1.0 - w_c) + cg_p * w_c

        em_spatial = mx.stop_gradient(smoothstep(0.56, 0.76, mx_v) * smoothstep(0.12, 0.30, rng))
        spec_protect = mx.stop_gradient(mx.maximum(smoothstep(0.58, 0.78, yt), 0.85 * em_spatial)) if spec_guard else mx.zeros_like(yt)
        w_den = mx.clip(denoise_weight * (0.5 * ctx_den + 0.5 * den_local), 0.0, 0.85) * (1.0 - spec_protect)
        v_clean = y_acc * (1.0 - w_den) + yt * w_den

        e = mx.stop_gradient(mx.minimum(0.5 * rng, 0.02 + 0.25 * rng) * (1.0 - 0.70 * em_spatial))
        dv_mv_mod = mx.clip(1.0 + self.mv_mod_w[1] * mv_mag, 0.50, 1.50)
        v_new = mx.maximum(0.0, mx.clip(v_clean + dv_raw * ctx_detail * dv_mv_mod * strength, mn - e, mx_v + e))
        yl_hist = (mx.exp(mx.maximum(0.0, y_acc) * (INV_LOG_SCALE * 0.69314718056)) - 1.0) * (1.0 / 150.0)
        hist_lin = ycocg_norm_to_rgb(yl_hist, co_acc, cg_acc)
        yl_new = (mx.exp(v_new * (INV_LOG_SCALE * 0.69314718056)) - 1.0) * (1.0 / 150.0)
        out_lin = ycocg_norm_to_rgb(yl_new, co_acc, cg_acc)
        return out_lin, hist_lin


class DxmSrV2System(nn.Module):
    """Joint Two-Pass DXM-SR Next v2 System (Pass 1 Context + Pass 2 Temporal TNR)."""

    def __init__(self):
        super().__init__()
        self.ctx = V2ContextNet()
        self.tnr = V2TNRNet()

    def forward_frame(
        self,
        curr_lin: mx.array,
        prev_lin: mx.array = None,
        strength: float = 1.0,
        temporal_weight: float = 0.65,
        denoise_weight: float = 1.0,
        chroma_weight: float = 0.85,
        scale_norm: float = 0.35,
        mv_px: tuple = None,
    ):
        q0 = build_quarter_summary(curr_lin, prev_lin)
        ctx_map = self.ctx(q0, scale_norm=scale_norm)
        out_lin, hist_lin = self.tnr(
            curr_lin,
            ctx_map,
            prev_lin=prev_lin,
            strength=strength,
            temporal_weight=temporal_weight,
            denoise_weight=denoise_weight,
            chroma_weight=chroma_weight,
            mv_px=mv_px,
        )
        return out_lin, hist_lin, ctx_map


def pack_v2_ctx(z: dict) -> np.ndarray:
    out = []
    # d1: (4,3,3,1) -> [9] half4 + d1b half4
    w = z["ctx_d1_weight"]
    for ky in range(3):
        for kx in range(3):
            out.extend(w[:, ky, kx, 0])
    out.extend(z["ctx_d1_bias"])
    # p1: (16,1,1,4) -> [16] half4 + p1b[4] half4
    w = z["ctx_p1_weight"]
    for o in range(16):
        out.extend(w[o, 0, 0, :])
    out.extend(z["ctx_p1_bias"])
    # d2: (16,3,3,1) -> [9][4] half4 + d2b[4] half4
    w = z["ctx_d2_weight"]
    for ky in range(3):
        for kx in range(3):
            out.extend(w[:, ky, kx, 0])
    out.extend(z["ctx_d2_bias"])
    # head: (4,1,1,16) -> [4][4] half4 + hb half4
    w = z["ctx_head_weight"]
    for o in range(4):
        out.extend(w[o, 0, 0, :])
    out.extend(z["ctx_head_bias"])
    # scale_bias (4,) + scale_film (4,) + pad (4,) -> total 360 halves = 720 B
    out.extend(z.get("ctx_scale_bias", np.zeros((4,), dtype=np.float32)))
    out.extend(z.get("ctx_scale_film", np.zeros((4,), dtype=np.float32)))
    out.extend([0.0, 0.0, 0.0, 0.0])
    arr = np.array(out, dtype=np.float16)
    assert arr.size == 360, arr.size
    return arr


def pack_v2_tnr(z: dict) -> np.ndarray:
    out = []
    # c1: (8,3,3,1) -> [9][2] half4 + c1b[2]
    w = z["tnr_c1_weight"]
    for ky in range(3):
        for kx in range(3):
            v = w[:, ky, kx, 0]
            out.extend(v[0:4]); out.extend(v[4:8])
    b = z["tnr_c1_bias"]
    out.extend(b[0:4]); out.extend(b[4:8])
    # d2: d_lo (4,3,3,1) + d_hi (4,3,3,1) -> [9][2] half4 + d2b[2]
    dw_lo = z["tnr_d_lo_weight"]
    dw_hi = z["tnr_d_hi_weight"]
    for ky in range(3):
        for kx in range(3):
            out.extend(dw_lo[:, ky, kx, 0]); out.extend(dw_hi[:, ky, kx, 0])
    out.extend(z["tnr_d_lo_bias"]); out.extend(z["tnr_d_hi_bias"])
    # p2_col: column-major [in 0..7][out_group 0..2] (8 -> 12) + p2b[3]
    pw2 = z["tnr_p2_weight"]
    for i in range(8):
        col = pw2[:, 0, 0, i]
        out.extend(col[0:4]); out.extend(col[4:8]); out.extend(col[8:12])
    pb2 = z["tnr_p2_bias"]
    out.extend(pb2[0:4]); out.extend(pb2[4:8]); out.extend(pb2[8:12])
    # p3_col: column-major [in 0..11][out_group 0..1] (12 -> 8) + p3b[2]
    pw3 = z["tnr_p3_weight"]
    for i in range(12):
        col = pw3[:, 0, 0, i]
        out.extend(col[0:4]); out.extend(col[4:8])
    pb3 = z["tnr_p3_bias"]
    out.extend(pb3[0:4]); out.extend(pb3[4:8])
    # Dual head: (2,1,1,8) -> hw_dv[2] + hw_den[2] + hb(dv_b, den_b, mv_temp_w, mv_dv_w) + pad[2] (8 zeros)
    hw = z["tnr_head_weight"]
    out.extend(hw[0, 0, 0, 0:4]); out.extend(hw[0, 0, 0, 4:8])
    out.extend(hw[1, 0, 0, 0:4]); out.extend(hw[1, 0, 0, 4:8])
    hb = z["tnr_head_bias"]
    mv_w = z.get("tnr_mv_mod_w", np.zeros((2,), dtype=np.float32))
    out.extend([hb[0], hb[1], mv_w[0], mv_w[1]])
    out.extend([0.0] * 8)
    arr = np.array(out, dtype=np.float16)
    assert arr.size == 400, arr.size
    return arr


def write_bin(path: str, halves: np.ndarray, arch_id: int):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    payload = halves.tobytes()
    hdr = struct.pack("<IIII", MAGIC, VERSION, arch_id, len(payload))
    with open(path, "wb") as f:
        f.write(hdr)
        f.write(payload)
    print(f"Wrote {path}: arch={arch_id}, {halves.size} halves ({len(payload)} B + 16 B hdr)")


def write_inc(path: str, sym_name: str, halves: np.ndarray):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    bits = struct.unpack(f"<{halves.size}H", halves.tobytes())
    lines = [
        f"// Generated by experiment/train/model_v2.py ({sym_name}). Do not edit.",
        f"alignas(16) static const uint16_t {sym_name}[{halves.size}] = {{",
    ]
    for i in range(0, len(bits), 12):
        lines.append("  " + ", ".join(f"0x{x:04x}" for x in bits[i : i + 12]) + ",")
    lines.append("};")
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"Wrote C header {path} ({halves.size} halves)")


def verify_v2_parity(bench_exe: str, width: int = 132, height: int = 100):
    mx.random.seed(7)
    sys_net = DxmSrV2System()
    rng = np.random.default_rng(19)
    flat = []
    for k, v in nn.utils.tree_flatten(sys_net.parameters()):
        vals = rng.normal(0.0, 0.15, size=v.shape).astype(np.float16).astype(np.float32)
        flat.append((k, mx.array(vals)))
    sys_net.update(nn.utils.tree_unflatten(flat))
    mx.eval(sys_net.parameters())

    z = {k.replace(".", "_"): np.array(v) for k, v in nn.utils.tree_flatten(sys_net.parameters())}
    ctx_h = pack_v2_ctx(z)
    tnr_h = pack_v2_tnr(z)

    curr_rgb = rng.uniform(0.05, 0.90, size=(height, width, 3)).astype(np.float16)
    prev_rgb = np.clip(curr_rgb.astype(np.float32) + rng.normal(0.0, 0.04, size=(height, width, 3)), 0.02, 0.95).astype(np.float16)
    curr_rgba = np.concatenate([curr_rgb, np.ones((height, width, 1), np.float16)], axis=-1)
    prev_rgba = np.concatenate([prev_rgb, np.ones((height, width, 1), np.float16)], axis=-1)

    for mode_name, mv_px, extra_flags in [
        ("static", None, []),
        ("subpixel_pan", (0.40, -0.35), ["--subpixel-pan"]),
    ]:
        out_mlx, _, ctx_mlx = sys_net.forward_frame(
            mx.array(curr_rgb.astype(np.float32)[None]),
            mx.array(prev_rgb.astype(np.float32)[None]),
            strength=1.0,
            temporal_weight=0.65,
            denoise_weight=1.0,
            chroma_weight=0.85,
            scale_norm=0.50,
            mv_px=mv_px,
        )
        out_mlx_np = np.array(out_mlx)[0]
        ctx_mlx_np = np.array(ctx_mlx)[0]

        with tempfile.TemporaryDirectory() as td:
            cw, tw = f"{td}/ctx.bin", f"{td}/tnr.bin"
            ci, pi = f"{td}/c.f16", f"{td}/p.f16"
            co, oo = f"{td}/ctx.f16", f"{td}/out.f16"
            write_bin(cw, ctx_h, ARCH_V2_CTX)
            write_bin(tw, tnr_h, ARCH_V2_TNR)
            curr_rgba.tofile(ci)
            prev_rgba.tofile(pi)

            subprocess.run(
                [bench_exe, "--ctx-weights", cw, "--tnr-weights", tw,
                 "--temporal-w", "0.65", "--scale-norm", "0.50", *extra_flags,
                 "--parity-v2", ci, pi, str(width), str(height), co, oo],
                check=True,
            )
            qh, qw = (height + 3) // 4, (width + 3) // 4
            ctx_gpu = np.fromfile(co, np.float16).reshape(qh, qw, 4).astype(np.float32)
            out_gpu = np.fromfile(oo, np.float16).reshape(height, width, 4)[..., :3].astype(np.float32)

        dc = np.abs(ctx_gpu - ctx_mlx_np)
        do = np.abs(out_gpu - out_mlx_np)
        print(f"V4 [{mode_name}] Pass 1 (Context {qw}x{qh}) parity: mean={dc.mean():.6f}, p99={np.percentile(dc,99):.6f}, max={dc.max():.6f}")
        print(f"V4 [{mode_name}] Pass 2 (TNR     {width}x{height}) parity: mean={do.mean():.6f}, p99={np.percentile(do,99):.6f}, max={do.max():.6f}")
        if dc.mean() > 3e-3 or do.mean() > 3e-3:
            raise SystemExit(f"V4 PARITY FAILED ({mode_name})!")
    print("V4 TWO-PASS PARITY PASSED (static + sub-pixel pan)!")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--npz", help="Input V2 .npz checkpoint")
    ap.add_argument("--out-ctx", help="Output Pass 1 context .bin")
    ap.add_argument("--out-tnr", help="Output Pass 2 TNR .bin")
    ap.add_argument("--verify-parity", action="store_true")
    ap.add_argument("--bench", default="build/v2_bench")
    args = ap.parse_args()

    if args.verify_parity:
        verify_v2_parity(args.bench)
        return
    if args.npz and args.out_ctx and args.out_tnr:
        z = dict(np.load(args.npz))
        write_bin(args.out_ctx, pack_v2_ctx(z), ARCH_V2_CTX)
        write_bin(args.out_tnr, pack_v2_tnr(z), ARCH_V2_TNR)
        return
    ap.print_help()


if __name__ == "__main__":
    main()
