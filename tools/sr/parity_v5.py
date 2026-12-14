# Parity of the shipped DXM-SR v5 kernel (GPU, half) against a numpy fp32 reference of the same net. Needs no game.
#   mkdir -p par/in par/out && cd par
#   1. w.bin: the 396 halves of src/backend/metalfx_v5_weights.inc (little-endian uint16)
#   2. dv.inc: src/backend/metalfx_cnn.inc with the last line of dxm_clean_sr_v5 replaced by
#      dst.write(half4(half(dv), half(float(V.hb + dot(ol, V.hw[0]) + dot(oh, V.hw[1]))), 0.0h, 1.0h), gid2);   (green = unclamped dv)
#   3. clang++ -std=c++17 -O2 -fobjc-arc -framework Metal -framework Foundation tools/sr/cleansr_eval.mm -o cleansr_eval
#   4. in/NNN.mfx.ppm + in/NNN.gt.ppm = any 1728x1117 PPMs (same file twice); then
#      WEIGHTS=w.bin KERNEL=dxm_clean_sr_v5 DUMPDIR=out ./cleansr_eval in 1 dv.inc && python parity_v5.py
# 2026-12-14: GPU vs reference abs error mean 4.5e-5, max 8e-4 (mean |dv| 0.002-0.003); the +-0.25 clamp touches < 0.001 % of pixels.
# numpy reference of dxm_clean_sr_v5's CNN (weights from w.bin, DxmV5W layout) vs the GPU kernel's dv (dv.inc build)
import numpy as np
W, H = 1728, 1117
w = np.fromfile('w.bin', np.float16).astype(np.float32); o = 0
def take(n):
    global o; r = w[o:o + n]; o += n; return r
def taps(): return take(72).reshape(9, 8)
def vec(): return take(8)
def pw(): return take(64).reshape(8, 8)
c1 = taps(); c1b = vec(); d2 = taps(); d2b = vec(); p2 = pw(); p2b = vec(); d3 = taps(); d3b = vec(); p3 = pw(); p3b = vec(); hw = vec(); hb = take(1)[0]
LOG = 0.0813755
def dec(v): return np.where(v <= .04045, v / 12.92, ((v + .055) / 1.055) ** 2.4).astype(np.float32)
def load(p):
    d = open(p, 'rb').read(); parts = d.split(b'\n', 3); w_, h_ = map(int, parts[1].split())
    return np.frombuffer(parts[3], np.uint8)[:w_ * h_ * 3].reshape(h_, w_, 3) / 255.0
def lrelu(x): return np.where(x >= 0, x, x * 0.125)
def conv3(x, t, b, dw):
    h, w_ = x.shape[0] - 2, x.shape[1] - 2; out = np.zeros((h, w_, 8), np.float32) + b
    for k in range(9):
        ky, kx = divmod(k, 3); patch = x[ky:ky + h, kx:kx + w_]
        out += patch * t[k] if dw else patch[..., None] * t[k]
    return out
for n in range(4):
    img = load(f'in/{n:03d}.mfx.ppm'); lin = np.float16(dec(img.astype(np.float32))).astype(np.float32)
    y = 0.25 * lin[..., 0] + 0.5 * lin[..., 1] + 0.25 * lin[..., 2]
    m = np.float16(np.log2(150 * y + 1) * LOG).astype(np.float32)
    x = lrelu(conv3(np.pad(m, 3, mode='edge'), c1, c1b, False))
    x = lrelu(conv3(x, d2, d2b, True) @ p2.T + p2b)
    x = lrelu(conv3(x, d3, d3b, True) @ p3.T + p3b)
    dv = x @ hw + hb
    gpu = np.fromfile(f'out/{n:03d}.out.f16', np.float16).reshape(H, W, 4)[..., 1].astype(np.float32)
    e = np.abs(gpu - dv)
    print(f'frame {n}: ref |dv| mean {np.abs(dv).mean():.5f} max {np.abs(dv).max():.4f} | GPU vs ref abs err mean {e.mean():.2e} p99.9 {np.percentile(e, 99.9):.2e} max {e.max():.2e} | px with |dv|>0.25 (clamped in kernel) {(np.abs(dv) > 0.25).mean() * 100:.3f}%')
