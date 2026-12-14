# DXM-SR v5: a small luma CNN that predicts a mu-law luma residual on top of the v4 landing output.
# usage: train5.py STEPS out.npz  (env TRAIN="pairs_dir:v4_dir,..." VAL="pairs_dir:v4_dir[;...]")
# Input  : mu-law luma of the MetalFX output, 22x22 halo for a 16x16 output (3 valid 3x3 layers).
# Output : dv added to the v4 output's mu-law luma; RGB scaled by the luma ratio (as the shader does).
# Loss   : MSE in sRGB-encoded RGB against the native frame (the PSNR metric of cleansr_eval).
import os, sys, glob, time
import numpy as np
import mlx.core as mx, mlx.nn as nn, mlx.optimizers as optim

LOG, INVLOG = 0.0813755, 12.288711
def load_ppm(p):
    d = open(p, 'rb').read(); parts = d.split(b'\n', 3); w, h = map(int, parts[1].split())
    return np.frombuffer(parts[3], np.uint8)[: w * h * 3].reshape(h, w, 3).astype(np.float32) / 255.0
def dec(v): return np.where(v <= .04045, v / 12.92, ((v + .055) / 1.055) ** 2.4).astype(np.float32)
def luma(rgb): return .25 * rgb[..., 0] + .5 * rgb[..., 1] + .25 * rgb[..., 2]
def mulaw(y): return np.log2(150 * np.maximum(y, 0) + 1) * LOG

def load_set(spec):
    out = []
    for part in spec.split(','):
        pd, vd = part.split(':')
        for mp in sorted(glob.glob(pd + '/*.mfx.ppm')):
            b = os.path.basename(mp)[:-8]
            m = dec(load_ppm(mp)); g = load_ppm(mp[:-8] + '.gt.ppm'); H, W, _ = m.shape
            v4 = np.fromfile(vd + '/' + b + '.out.f16', np.float16).reshape(H, W, 4)[..., :3].astype(np.float32)
            out.append((mulaw(luma(m))[..., None].astype(np.float16), np.maximum(v4, 0).astype(np.float16), (g * 255).astype(np.uint8)))
    return out

def lrelu(x): return mx.where(x >= 0, x, x * 0.125)
class Net(nn.Module):
    # sep8 (v5): 3x3 1->8, 2x [dw3x3 + pw 8x8], 1x1 8->1 (valid convs: a 3-pixel halo)
    def __init__(s, C=8):
        super().__init__()
        s.c1 = nn.Conv2d(1, C, 3)
        s.dw = [nn.Conv2d(C, C, 3, groups=C) for _ in range(2)]
        s.pw = [nn.Conv2d(C, C, 1) for _ in range(2)]
        s.halo = 3
        s.head = nn.Conv2d(C, 1, 1)
        s.head.weight = s.head.weight * 0.05; s.head.bias = mx.zeros_like(s.head.bias)
    def __call__(s, y):  # y: N,H,W,1 mu-law luma -> dv: N,H-6,W-6,1
        x = lrelu(s.c1(y))
        for d, p in zip(s.dw, s.pw): x = lrelu(p(d(x)))
        return s.head(x)

def apply(dv, v4):  # dv N,h,w,1 ; v4 N,h,w,3 linear -> sRGB-encoded
    y4 = .25 * v4[..., 0:1] + .5 * v4[..., 1:2] + .25 * v4[..., 2:3]
    vn = mx.log2(150 * y4 + 1) * LOG + dv
    yn = (mx.exp(vn * (INVLOG * 0.6931472)) - 1) / 150
    rgb = mx.clip(v4 * (yn / mx.maximum(y4, 1e-5)), 0, 1)
    return mx.where(rgb <= .0031308, rgb * 12.92, 1.055 * mx.power(mx.maximum(rgb, 1e-8), 1 / 2.4) - .055)

def batch(data, rng, n, P, R=3):
    ys, vs, gs = [], [], []
    for _ in range(n):
        y, v4, g = data[rng.integers(len(data))]; H, W = y.shape[:2]
        r = rng.integers(0, H - P - 2 * R); c = rng.integers(0, W - P - 2 * R)
        ys.append(y[r:r + P + 2 * R, c:c + P + 2 * R]); vs.append(v4[r + R:r + R + P, c + R:c + R + P]); gs.append(g[r + R:r + R + P, c + R:c + R + P])
    return (mx.array(np.stack(ys).astype(np.float32)), mx.array(np.stack(vs).astype(np.float32)),
            mx.array(np.stack(gs).astype(np.float32) / 255))

def psnr_full(net, data):
    se = n = se0 = 0.0
    for y, v4, g in data:
        y = y.astype(np.float32); v4 = v4.astype(np.float32); g = g.astype(np.float32) / 255
        dv = net(mx.array(np.pad(y, ((net.halo, net.halo), (net.halo, net.halo), (0, 0)), mode='edge')[None]))
        o = np.array(apply(dv, mx.array(v4[None])))[0]
        o8 = np.round(o * 255) / 255
        v8 = np.round(np.array(apply(mx.zeros_like(dv), mx.array(v4[None])))[0] * 255) / 255
        se += float(((o8 - g) ** 2).sum()); se0 += float(((v8 - g) ** 2).sum()); n += g.size
    return 10 * np.log10(1 / (se / n)), 10 * np.log10(1 / (se0 / n))

if __name__ == '__main__':
    steps, outp = int(sys.argv[1]), sys.argv[2]
    tr = load_set(os.environ['TRAIN']); vas = [load_set(v) for v in os.environ['VAL'].split(';')]; va = vas[0]
    print(len(tr), 'train', len(va), 'val', flush=True)
    mx.random.seed(1); net = Net(); mx.eval(net.parameters())
    sched = optim.cosine_decay(2e-3, steps, 1e-5)
    opt = optim.Adam(learning_rate=sched)
    def loss_fn(m, y, v4, g): return mx.mean((apply(m(y), v4) - g) ** 2)
    step = nn.value_and_grad(net, loss_fn)
    rng = np.random.default_rng(0); t0 = time.time(); acc = 0
    for it in range(1, steps + 1):
        y, v4, g = batch(tr, rng, 32, 64, net.halo)
        l, gr = step(net, y, v4, g); opt.update(net, gr); mx.eval(net.parameters(), opt.state); acc += l.item()
        if it % int(os.environ.get('EVAL', '1000')) == 0 or it == steps:
            r = ' | '.join(f'{p:.3f} dB (v4 {p0:.3f}, {p - p0:+.3f})' for p, p0 in (psnr_full(net, v) for v in vas))
            print(f'{it} loss {acc / int(os.environ.get('EVAL', '1000')):.6f} val {r} {time.time() - t0:.0f}s', flush=True); acc = 0
    flat = dict((k.replace('.', '_'), np.array(v)) for k, v in nn.utils.tree_flatten(net.parameters()))
    np.savez(outp, **flat)
