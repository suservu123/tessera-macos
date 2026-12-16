static const char kTessRefMsl[] = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct TessRefCB {
  uint count;
  uint instances;
  uint start_vertex;
  uint start_instance;
  uint in_cp;
  uint out_cp;
  uint patches_per_inst;
  uint total_patches;
  uint domain;
  uint partitioning;
  uint output_prim;
  uint corners_per_prim;
  float max_tess_factor;
  uint gs_vertex_stride;
  uint max_points;
  uint max_verts;
  uint indexed;
  int base_vertex;
  uint ib_stride;
  uint ib_size;
  uint indirect_is_indexed;
  uint base_patch;
  uint pred_va_lo;
  uint pred_va_hi;
  uint pred_op;
  uint override_root_va_lo;
  uint override_root_va_hi;
  uint override_root_dwords;
  uint gs_instance_count;
};

struct TessIndirectOut {
  uint draw_vertex_count;
  uint draw_instance_count;
  uint draw_vertex_start;
  uint draw_base_instance;
  uint gs_grid_x;
  uint gs_grid_y;
  uint gs_grid_z;
  uint total_points;
  uint total_verts;
  uint total_prims;
  uint vs_grid_x;
  uint vs_grid_y;
  uint vs_grid_z;
  uint hs_grid_x;
  uint hs_grid_y;
  uint hs_grid_z;
  uint tess_grid_x;
  uint tess_grid_y;
  uint tess_grid_z;
  uint pad;
};

constant int kFixedRecip[65] = {
  -1,
  0x10000, 0x8000, 0x5555, 0x4000,
  0x3333, 0x2aab, 0x2492, 0x2000,
  0x1c72, 0x199a, 0x1746, 0x1555,
  0x13b1, 0x1249, 0x1111, 0x1000,
  0xf0f, 0xe39, 0xd79, 0xccd,
  0xc31, 0xba3, 0xb21, 0xaab,
  0xa3d, 0x9d9, 0x97b, 0x925,
  0x8d4, 0x889, 0x842, 0x800,
  0x7c2, 0x788, 0x750, 0x71c,
  0x6eb, 0x6bd, 0x690, 0x666,
  0x63e, 0x618, 0x5f4, 0x5d1,
  0x5b0, 0x591, 0x572, 0x555,
  0x539, 0x51f, 0x505, 0x4ec,
  0x4d5, 0x4be, 0x4a8, 0x492,
  0x47e, 0x46a, 0x457, 0x444,
  0x432, 0x421, 0x410, 0x400
};

constant int kFinalPos[33] = {
  0, 32, 16, 8, 17, 4, 18, 9, 19, 2, 20, 10, 21, 5, 22, 11, 23,
  1, 24, 12, 25, 6, 26, 13, 27, 3, 28, 14, 29, 7, 30, 15, 31
};

constant int kLoopStart[33] = {
  1, 1, 17, 9, 9, 5, 5, 5, 5, 3, 3, 3, 3, 3, 3, 3, 3,
  2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2
};

constant int kLoopEnd[33] = {
  0, 0, 17, 17, 25, 25, 25, 25, 29, 29, 29, 29, 29, 29, 29, 29, 31,
  31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 32
};

static inline bool rf_isnan(float a) {
  int u = as_type<int>(a);
  return ((u & 0x7f800000) == 0x7f800000) && ((u & 0x007fffff) != 0);
}

static inline bool rf_is_cull(float a) {
  uint b = as_type<uint>(a);
  return b == 0u || b > 0x7f800000u;
}

static inline float rf_flush(float a) {
  int u = as_type<int>(a);
  if ((u & 0x7fffffff) < 0x00800000) return as_type<float>(u & int(0x80000000u));
  return a;
}

static inline float rf_min(float a, float b) {
  float fa = rf_flush(a);
  float fb = rf_flush(b);
  if (rf_isnan(fb)) return a;
  if (fa == 0.0f && fb == 0.0f) return (as_type<uint>(fa) & 0x80000000u) ? a : b;
  return fa < fb ? a : b;
}

static inline float rf_max(float a, float b) {
  float fa = rf_flush(a);
  float fb = rf_flush(b);
  if (rf_isnan(fb)) return a;
  if (fa == 0.0f && fb == 0.0f) return (as_type<uint>(fb) & 0x80000000u) ? a : b;
  return fa >= fb ? a : b;
}

static inline int rf_float_to_fixed(float input) {
  int output = as_type<int>(input);
  int unbiased = ((output & 0x7f800000) >> 23) - 127;
  bool neg = (as_type<uint>(output) & 0x80000000u) != 0u;
  const int max_pos_f = (127 + 15) << 23;
  if (unbiased == 128 && (output & 0x007fffff) != 0) return 0;
  if (!neg && output >= max_pos_f) return int(0x7fffffff);
  if (neg && (output & 0x7fffffff) >= 0) return 0;
  if (unbiased < -17) return 0;
  output = (output & 0x007fffff) | 0x00800000;
  int extra = 23 - 16 - unbiased;
  if (extra >= 0) {
    int lsb = 1 << extra;
    int mask = lsb - 1;
    int half_lsb = lsb >> 1;
    if ((output & lsb) != 0 || (output & mask) > half_lsb) output += half_lsb;
    output >>= extra;
  } else {
    output <<= -extra;
  }
  return output;
}

static inline float rf_fixed_to_float(int x) {
  return float(x >> 16) + float(x & 0xffff) / 65536.0f;
}

static inline bool rf_is_even(float x) {
  return ((int(x)) & 1) == 0;
}

static inline int rf_fxp_ceil(int x) {
  return (x & 0xffff) ? ((x & 0x7fff0000) + 0x10000) : x;
}

static inline int rf_fxp_floor(int x) {
  return x & 0x7fff0000;
}

static inline int rf_remove_msb(int val) {
  uint u = uint(val);
  uint check;
  if (u <= 0x0000ffffu) check = (u <= 0x000000ffu) ? 0x00000080u : 0x00008000u;
  else check = (u <= 0x00ffffffu) ? 0x00800000u : 0x80000000u;
  for (int i = 0; i < 8; i++, check >>= 1) {
    if (u & check) return int(u & ~check);
  }
  return 0;
}

struct TessFactorCtx {
  int fxpHalfFrac;
  int fxpInvFloor;
  int fxpInvCeil;
  int splitPt;
  int numHalfPts;
};

struct PatchCtx1 {
  int inDelta;
  int inBad;
  int inRepl;
  int outBase;
  int outDelta;
  int outBad;
  int outRepl;
};

struct PatchCtx2 {
  int baseInvert;
  int cornerBad;
  int cornerRepl;
  int invertEnd;
};

struct TessState {
  uint part;
  uint orig_part;
  uint parity;
  uint orig_parity;
  uint out_prim;
  int num_points;
  int num_indices;
  bool use_p1;
  bool use_p2;
  PatchCtx1 p1;
  PatchCtx2 p2;
  bool emit;
  uint pt_base;
  uint idx_base;
  uint max_pts;
  uint max_verts;
  uint patch_global;
  uint local_patch;
  device float2 *pts_buf;
  device uint4 *verts_buf;
};

static inline bool hw_int_part(uint part) {
  return part == 1u || part == 2u;
}

static inline bool is_odd(thread const TessState &st) {
  return st.parity == 1u;
}

static inline int patch_idx(thread const TessState &st, int index) {
  if (st.use_p1) {
    if (index >= st.p1.outBase) {
      if (index == st.p1.outBad) return st.p1.outRepl;
      return index + st.p1.outDelta;
    } else {
      if (index == st.p1.inBad) return st.p1.inRepl;
      return index + st.p1.inDelta;
    }
  } else if (st.use_p2) {
    if (index >= st.p2.baseInvert) {
      if (index == st.p2.cornerBad) return st.p2.cornerRepl;
      return st.p2.invertEnd - index;
    } else if (index == st.p2.cornerBad) {
      return st.p2.cornerRepl;
    }
  }
  return index;
}

static inline void def_point(thread TessState &st, int fxpU, int fxpV, int off) {
  if (st.emit && st.pt_base + uint(off) < st.max_pts) {
    st.pts_buf[st.pt_base + uint(off)] = float2(rf_fixed_to_float(fxpU), rf_fixed_to_float(fxpV));
  }
}

static inline void def_index(thread TessState &st, int idx, int off) {
  if (st.emit && st.idx_base + uint(off) < st.max_verts) {
    int pi = patch_idx(st, idx);
    float2 uv = (st.pt_base + uint(pi) < st.max_pts) ? st.pts_buf[st.pt_base + uint(pi)] : float2(0.0f);
    st.verts_buf[st.idx_base + uint(off)] = uint4(as_type<uint>(uv.x), as_type<uint>(uv.y), st.patch_global, st.local_patch);
  }
}

static inline void def_cw_tri(thread TessState &st, int i0, int i1, int i2, int base) {
  if (!st.emit) return;
  def_index(st, i0, base);
  if (st.out_prim == 3u) {
    def_index(st, i1, base + 1);
    def_index(st, i2, base + 2);
  } else {
    def_index(st, i2, base + 1);
    def_index(st, i1, base + 2);
  }
}

static inline void dump_all_points(thread TessState &st) {
  if (!st.emit) {
    st.num_indices += st.num_points;
    return;
  }
  for (int p = 0; p < st.num_points; p++) {
    def_index(st, p, st.num_indices++);
  }
}

static inline void dump_all_lines(thread TessState &st) {
  if (!st.emit) {
    if (st.num_points > 1) st.num_indices += (st.num_points - 1) * 2;
    return;
  }
  for (int p = 1; p < st.num_points; p++) {
    def_index(st, p - 1, st.num_indices++);
    def_index(st, p, st.num_indices++);
  }
}

static inline int num_pts_for_tf(thread const TessState &st, int fxpTf) {
  if (is_odd(st)) {
    return (rf_fxp_ceil(0x8000 + ((fxpTf + 1) / 2)) * 2) >> 16;
  }
  return ((rf_fxp_ceil((fxpTf + 1) / 2) * 2) >> 16) + 1;
}

static inline void compute_tf_ctx(thread const TessState &st, int fxpTf, thread TessFactorCtx &ctx) {
  int fxpHalf = (fxpTf + 1) / 2;
  if (is_odd(st) || fxpHalf == 0x8000) fxpHalf += 0x8000;
  int fxpFl = rf_fxp_floor(fxpHalf);
  int fxpCl = rf_fxp_ceil(fxpHalf);
  ctx.fxpHalfFrac = fxpHalf - fxpFl;
  ctx.numHalfPts = fxpCl >> 16;
  if (fxpCl == fxpFl) {
    ctx.splitPt = ctx.numHalfPts + 1;
  } else if (is_odd(st)) {
    if (fxpFl == 0x10000) ctx.splitPt = 0;
    else ctx.splitPt = (rf_remove_msb((fxpFl >> 16) - 1) << 1) + 1;
  } else {
    ctx.splitPt = (rf_remove_msb(fxpFl >> 16) << 1) + 1;
  }
  int numFlSeg = (fxpFl * 2) >> 16;
  int numClSeg = (fxpCl * 2) >> 16;
  if (is_odd(st)) {
    numFlSeg -= 1;
    numClSeg -= 1;
  }
  ctx.fxpInvFloor = kFixedRecip[numFlSeg];
  ctx.fxpInvCeil = kFixedRecip[numClSeg];
}

static inline int place_pt_1d(thread const TessState &st, thread const TessFactorCtx &ctx, int point) {
  bool flip = false;
  if (point >= ctx.numHalfPts) {
    point = (ctx.numHalfPts << 1) - point;
    if (is_odd(st)) point -= 1;
    flip = true;
  }
  if (point == ctx.numHalfPts) return 0x8000;
  uint idxCl = uint(point);
  uint idxFl = idxCl;
  if (point > ctx.splitPt) idxFl -= 1u;
  int locFl = int(idxFl) * ctx.fxpInvFloor;
  int locCl = int(idxCl) * ctx.fxpInvCeil;
  int loc = locFl * (0x10000 - ctx.fxpHalfFrac) + locCl * ctx.fxpHalfFrac;
  loc = (loc + 0x8000) >> 16;
  if (flip) loc = 0x10000 - loc;
  return loc;
}

static inline void stitch_regular(thread TessState &st, bool trap, uint diag, int base, int numIn, int inBase, int outBase) {
  if (!st.emit) return;
  int inP = inBase;
  int outP = outBase;
  if (trap) {
    def_cw_tri(st, outP, outP + 1, inP, base);
    base += 3;
    outP++;
  }
  int p = 0;
  if (diag == 0u) {
    for (p = 0; p < numIn - 1; p++) {
      def_cw_tri(st, inP, outP, outP + 1, base);
      base += 3;
      def_cw_tri(st, inP, outP + 1, inP + 1, base);
      base += 3;
      inP++;
      outP++;
    }
  } else if (diag == 1u) {
    for (p = 0; p < numIn / 2 - 1; p++) {
      def_cw_tri(st, outP, outP + 1, inP, base);
      base += 3;
      def_cw_tri(st, inP, outP + 1, inP + 1, base);
      base += 3;
      inP++;
      outP++;
    }
    def_cw_tri(st, outP, inP + 1, inP, base);
    base += 3;
    def_cw_tri(st, outP, outP + 1, inP + 1, base);
    base += 3;
    inP++;
    outP++;
    p += 2;
    for (; p < numIn; p++) {
      def_cw_tri(st, outP, outP + 1, inP, base);
      base += 3;
      def_cw_tri(st, inP, outP + 1, inP + 1, base);
      base += 3;
      inP++;
      outP++;
    }
  } else {
    for (p = 0; p < numIn / 2; p++) {
      def_cw_tri(st, outP, inP + 1, inP, base);
      base += 3;
      def_cw_tri(st, outP, outP + 1, inP + 1, base);
      base += 3;
      inP++;
      outP++;
    }
    for (; p < numIn - 1; p++) {
      def_cw_tri(st, inP, outP, outP + 1, base);
      base += 3;
      def_cw_tri(st, inP, outP + 1, inP + 1, base);
      base += 3;
      inP++;
      outP++;
    }
  }
  if (trap) {
    def_cw_tri(st, outP, outP + 1, inP, base);
  }
}

static inline void stitch_transition(thread TessState &st, int base, int inBase, int inHalf, uint inPar,
                                     int outBase, int outHalf, uint outPar) {
  if (!st.emit) return;
  if (inPar == 1u) inHalf -= 1;
  if (outPar == 1u) outHalf -= 1;
  int outP = outBase;
  int inP = inBase;
  int iStart = min(kLoopStart[inHalf], kLoopStart[outHalf]);
  int iEnd = max(kLoopEnd[inHalf], kLoopEnd[outHalf]);
  if (kFinalPos[0] < outHalf) {
    def_cw_tri(st, outP, outP + 1, inP, base);
    base += 3;
    outP++;
  }
  for (int i = iStart; i <= iEnd; i++) {
    if (kFinalPos[i] < inHalf) {
      def_cw_tri(st, inP, outP, inP + 1, base);
      base += 3;
      inP++;
    }
    if (kFinalPos[i] < outHalf) {
      def_cw_tri(st, outP, outP + 1, inP, base);
      base += 3;
      outP++;
    }
  }
  if ((inPar != outPar) || (inPar == 1u)) {
    if (inPar == outPar) {
      def_cw_tri(st, inP, outP, inP + 1, base);
      base += 3;
      def_cw_tri(st, inP + 1, outP, outP + 1, base);
      base += 3;
      inP++;
      outP++;
    } else if (inPar == 0u) {
      def_cw_tri(st, inP, outP, outP + 1, base);
      base += 3;
      outP++;
    } else {
      def_cw_tri(st, inP, outP, inP + 1, base);
      base += 3;
      inP++;
    }
  }
  for (int i = iEnd; i >= iStart; i--) {
    if (kFinalPos[i] < outHalf) {
      def_cw_tri(st, outP, outP + 1, inP, base);
      base += 3;
      outP++;
    }
    if (kFinalPos[i] < inHalf) {
      def_cw_tri(st, inP, outP, inP + 1, base);
      base += 3;
      inP++;
    }
  }
  if (kFinalPos[0] < outHalf) {
    def_cw_tri(st, outP, outP + 1, inP, base);
  }
}

static inline void tess_quad(thread TessState &st, float tfU0, float tfV0, float tfU1, float tfV1,
                             float inU, float inV, float maxTf) {
  if (rf_is_cull(tfU0) || rf_is_cull(tfV0) || rf_is_cull(tfU1) || rf_is_cull(tfV1)) {
    st.num_points = 0;
    st.num_indices = 0;
    return;
  }
  float lo = 1.0f, hi = 64.0f;
  if (st.orig_part == 4u) { lo = 2.0f; hi = 64.0f; }
  else if (st.orig_part == 3u) { lo = 1.0f; hi = 63.0f; }
  hi = rf_min(hi, maxTf);
  tfU0 = rf_min(hi, rf_max(lo, tfU0));
  tfV0 = rf_min(hi, rf_max(lo, tfV0));
  tfU1 = rf_min(hi, rf_max(lo, tfU1));
  tfV1 = rf_min(hi, rf_max(lo, tfV1));
  if (hw_int_part(st.part)) {
    tfU0 = ceil(tfU0);
    tfV0 = ceil(tfV0);
    tfU1 = ceil(tfU1);
    tfV1 = ceil(tfV1);
  }
  if (st.orig_part == 3u) {
    const float eps = 0.0000152587890625f;
    const float thr = 1.0f + eps * 0.5f;
    if (tfU0 > thr || tfV0 > thr || tfU1 > thr || tfV1 > thr || inU > thr || inV > thr) {
      lo = 1.0f + eps;
    }
  }
  inU = rf_min(hi, rf_max(lo, inU));
  inV = rf_min(hi, rf_max(lo, inV));
  if (hw_int_part(st.part)) {
    inU = ceil(inU);
    inV = ceil(inV);
  }
  st.num_points = 0;
  st.num_indices = 0;
  float outF[4] = {tfU0, tfV0, tfU1, tfV1};
  float inF[2] = {inU, inV};
  uint outPar[4], inPar[2];
  if (hw_int_part(st.part)) {
    for (int e = 0; e < 4; e++) outPar[e] = rf_is_even(outF[e]) ? 0u : 1u;
    for (int a = 0; a < 2; a++) inPar[a] = (rf_is_even(inF[a]) || inF[a] == 1.0f) ? 0u : 1u;
  } else {
    for (int e = 0; e < 4; e++) outPar[e] = st.orig_parity;
    inPar[0] = inPar[1] = st.orig_parity;
  }
  int outFxp[4], inFxp[2];
  for (int e = 0; e < 4; e++) outFxp[e] = rf_float_to_fixed(outF[e]);
  for (int a = 0; a < 2; a++) inFxp[a] = rf_float_to_fixed(inF[a]);
  if (hw_int_part(st.part) || is_odd(st)) {
    if (inFxp[0] == 0x10000 && inFxp[1] == 0x10000 &&
        outFxp[0] == 0x10000 && outFxp[1] == 0x10000 &&
        outFxp[2] == 0x10000 && outFxp[3] == 0x10000) {
      def_point(st, 0, 0, 0);
      def_point(st, 0x10000, 0, 1);
      def_point(st, 0x10000, 0x10000, 2);
      def_point(st, 0, 0x10000, 3);
      st.num_points = 4;
      if (st.out_prim == 1u) dump_all_points(st);
      else if (st.out_prim == 2u) dump_all_lines(st);
      else {
        def_cw_tri(st, 0, 1, 3, 0);
        def_cw_tri(st, 1, 2, 3, 3);
        st.num_indices = 6;
      }
      return;
    }
  }
  TessFactorCtx outCtx[4], inCtx[2];
  for (int e = 0; e < 4; e++) {
    st.parity = outPar[e];
    compute_tf_ctx(st, outFxp[e], outCtx[e]);
  }
  for (int a = 0; a < 2; a++) {
    st.parity = inPar[a];
    compute_tf_ctx(st, inFxp[a], inCtx[a]);
  }
  int numOut[4], numIn[2];
  for (int e = 0; e < 4; e++) {
    st.parity = outPar[e];
    numOut[e] = num_pts_for_tf(st, outFxp[e]);
    st.num_points += numOut[e];
  }
  st.num_points -= 4;
  for (int a = 0; a < 2; a++) {
    st.parity = inPar[a];
    numIn[a] = num_pts_for_tf(st, inFxp[a]);
    int mn = (inPar[a] == 1u) ? 4 : 3;
    if (numIn[a] < mn) numIn[a] = mn;
  }
  int insideBase = st.num_points;
  st.num_points += (numIn[0] - 2) * (numIn[1] - 2);

  if (st.emit) {
    int ptOff = 0;
    for (int e = 0; e < 4; e++) {
      int par = e & 1;
      int endP = numOut[e] - 1;
      st.parity = outPar[e];
      for (int p = 0; p < endP; p++, ptOff++) {
        int q = (e == 1 || e == 2) ? p : (endP - p);
        int fp = place_pt_1d(st, outCtx[e], q);
        if (par) def_point(st, fp, (e == 3) ? 0x10000 : 0, ptOff);
        else def_point(st, (e == 2) ? 0x10000 : 0, fp, ptOff);
      }
    }
    int minIn = min(numIn[0], numIn[1]);
    int nRings = minIn >> 1;
    for (int ring = 1; ring < nRings; ring++) {
      int ep[2] = {numIn[0] - 1 - ring, numIn[1] - 1 - ring};
      for (int e = 0; e < 4; e++) {
        int p0 = e & 1, p1 = (e + 1) & 1;
        int perpPt = (e < 2) ? ring : ep[p0];
        st.parity = inPar[p0];
        int fPerp = place_pt_1d(st, inCtx[p0], perpPt);
        st.parity = inPar[p1];
        for (int p = ring; p < ep[p1]; p++, ptOff++) {
          int q = (e == 1 || e == 2) ? p : (ep[p1] - (p - ring));
          int fp = place_pt_1d(st, inCtx[p1], q);
          if (p1) def_point(st, fPerp, fp, ptOff);
          else def_point(st, fp, fPerp, ptOff);
        }
      }
    }
    if (numIn[0] > numIn[1] && inPar[1] == 0u) {
      int sp = nRings, ep = numIn[0] - 1 - sp;
      st.parity = inPar[0];
      for (int p = sp; p <= ep; p++, ptOff++) {
        int fp = place_pt_1d(st, inCtx[0], p);
        def_point(st, fp, 0x8000, ptOff);
      }
    } else if (numIn[1] >= numIn[0] && inPar[0] == 0u) {
      int sp = nRings, ep = numIn[1] - 1 - sp;
      st.parity = inPar[1];
      for (int p = ep; p >= sp; p--, ptOff++) {
        int fp = place_pt_1d(st, inCtx[1], p);
        def_point(st, 0x8000, fp, ptOff);
      }
    }
  }

  if (st.out_prim == 1u) { dump_all_points(st); return; }
  if (st.out_prim == 2u) { dump_all_lines(st); return; }

  int rowsToCenter[2] = {(numIn[0] + 1) >> 1, (numIn[1] + 1) >> 1};
  int nRings = min(rowsToCenter[0], rowsToCenter[1]);
  int degRing[2] = {
    (inPar[1] == 0u) ? (rowsToCenter[1] - 1) : -1,
    (inPar[0] == 0u) ? (rowsToCenter[0] - 1) : -1
  };
  int curOutNum[4] = {numOut[0], numOut[1], numOut[2], numOut[3]};
  int outHalf[4] = {outCtx[0].numHalfPts, outCtx[1].numHalfPts, outCtx[2].numHalfPts, outCtx[3].numHalfPts};
  uint curOutPar[4] = {outPar[0], outPar[1], outPar[2], outPar[3]};
  int inEdgeBase = insideBase;
  int outEdgeBase = 0;
  for (int ring = 1; ring < nRings; ring++) {
    int nInEdge[2] = {numIn[0] - 2 * ring, numIn[1] - 2 * ring};
    int e0In = inEdgeBase;
    int e0Out = outEdgeBase;
    for (int e = 0; e < 4; e++) {
      int par = (e + 1) & 1;
      int nTris = nInEdge[par] + curOutNum[e] - 2;
      int iBase = inEdgeBase;
      int oBase = outEdgeBase;
      if (e == 3) {
        if (ring == degRing[par]) {
          st.p2.baseInvert = inEdgeBase + 1;
          st.p2.cornerBad = outEdgeBase + curOutNum[e] - 1;
          st.p2.cornerRepl = e0Out;
          st.p2.invertEnd = (st.p2.baseInvert << 1) - 1;
          iBase = st.p2.baseInvert;
          oBase = outEdgeBase;
          st.use_p2 = true;
        } else {
          st.p1.inDelta = inEdgeBase;
          st.p1.inBad = nInEdge[par] - 1;
          st.p1.inRepl = e0In;
          st.p1.outBase = st.p1.inBad + 1;
          st.p1.outDelta = outEdgeBase - st.p1.outBase;
          st.p1.outBad = st.p1.outBase + curOutNum[e] - 1;
          st.p1.outRepl = e0Out;
          iBase = 0;
          oBase = st.p1.outBase;
          st.use_p1 = true;
        }
      } else if (e == 2 && ring == degRing[par]) {
        st.p2.baseInvert = inEdgeBase;
        st.p2.cornerBad = -1;
        st.p2.cornerRepl = -1;
        st.p2.invertEnd = st.p2.baseInvert << 1;
        iBase = st.p2.baseInvert;
        oBase = outEdgeBase;
        st.use_p2 = true;
      }
      if (ring == 1) {
        stitch_transition(st, st.num_indices, iBase, inCtx[par].numHalfPts, inPar[par],
                          oBase, outHalf[e], curOutPar[e]);
      } else {
        stitch_regular(st, true, 2u, st.num_indices, nInEdge[par], iBase, oBase);
      }
      st.use_p1 = false;
      st.use_p2 = false;
      st.num_indices += nTris * 3;
      outEdgeBase += curOutNum[e] - 1;
      if (e == 2 && ring == degRing[par]) inEdgeBase -= nInEdge[par] - 1;
      else inEdgeBase += nInEdge[par] - 1;
      curOutNum[e] = nInEdge[par];
    }
    if (ring == 1) {
      for (int e = 0; e < 4; e++) {
        outHalf[e] = inCtx[e & 1].numHalfPts;
        curOutPar[e] = inPar[e & 1];
      }
    }
  }
  if (numIn[0] > numIn[1] && inPar[1] == 1u) {
    st.use_p2 = true;
    int sq = (((numIn[0] >> 1) - (numIn[1] >> 1)) << 1) + ((inPar[0] == 0u) ? 2 : 1);
    st.p2.baseInvert = outEdgeBase + sq + 2;
    st.p2.cornerBad = st.p2.baseInvert;
    st.p2.cornerRepl = outEdgeBase;
    st.p2.invertEnd = st.p2.baseInvert + st.p2.baseInvert + sq;
    stitch_regular(st, false, 0u, st.num_indices, sq + 1, st.p2.baseInvert, outEdgeBase + 1);
    st.use_p2 = false;
    st.num_indices += sq * 6;
  } else if (numIn[1] >= numIn[0] && inPar[0] == 1u) {
    st.use_p2 = true;
    int sq = (((numIn[1] >> 1) - (numIn[0] >> 1)) << 1) + ((inPar[1] == 0u) ? 2 : 1);
    st.p2.baseInvert = outEdgeBase + sq + 1;
    st.p2.cornerBad = -1;
    st.p2.cornerRepl = -1;
    st.p2.invertEnd = st.p2.baseInvert + st.p2.baseInvert + sq;
    uint diag = (inPar[1] == 0u) ? 0u : 1u;
    stitch_regular(st, false, diag, st.num_indices, sq + 1, st.p2.baseInvert, outEdgeBase);
    st.use_p2 = false;
    st.num_indices += sq * 6;
  }
}

static inline void tess_tri(thread TessState &st, float tfU0, float tfV0, float tfW0, float inTf, float maxTf) {
  if (rf_is_cull(tfU0) || rf_is_cull(tfV0) || rf_is_cull(tfW0)) {
    st.num_points = 0;
    st.num_indices = 0;
    return;
  }
  float lo = 1.0f, hi = 64.0f;
  if (st.orig_part == 4u) { lo = 2.0f; hi = 64.0f; }
  else if (st.orig_part == 3u) { lo = 1.0f; hi = 63.0f; }
  hi = rf_min(hi, maxTf);
  tfU0 = rf_min(hi, rf_max(lo, tfU0));
  tfV0 = rf_min(hi, rf_max(lo, tfV0));
  tfW0 = rf_min(hi, rf_max(lo, tfW0));
  if (hw_int_part(st.part)) {
    tfU0 = ceil(tfU0);
    tfV0 = ceil(tfV0);
    tfW0 = ceil(tfW0);
  }
  if (st.orig_part == 3u) {
    const float eps = 0.0000152587890625f;
    const float thr = 1.0f + eps * 0.5f;
    if (tfU0 > thr || tfV0 > thr || tfW0 > thr) lo = 1.0f + eps;
  }
  inTf = rf_min(hi, rf_max(lo, inTf));
  if (hw_int_part(st.part)) inTf = ceil(inTf);
  st.num_points = 0;
  st.num_indices = 0;
  float outF[3] = {tfU0, tfV0, tfW0};
  uint outPar[3], inPar;
  if (hw_int_part(st.part)) {
    for (int e = 0; e < 3; e++) outPar[e] = rf_is_even(outF[e]) ? 0u : 1u;
    inPar = (rf_is_even(inTf) || inTf == 1.0f) ? 0u : 1u;
  } else {
    for (int e = 0; e < 3; e++) outPar[e] = st.orig_parity;
    inPar = st.orig_parity;
  }
  int outFxp[3], inFxp;
  for (int e = 0; e < 3; e++) outFxp[e] = rf_float_to_fixed(outF[e]);
  inFxp = rf_float_to_fixed(inTf);
  if (hw_int_part(st.part) || is_odd(st)) {
    if (inFxp == 0x10000 && outFxp[0] == 0x10000 && outFxp[1] == 0x10000 && outFxp[2] == 0x10000) {
      def_point(st, 0, 0x10000, 0);
      def_point(st, 0, 0, 1);
      def_point(st, 0x10000, 0, 2);
      st.num_points = 3;
      if (st.out_prim == 1u) dump_all_points(st);
      else if (st.out_prim == 2u) dump_all_lines(st);
      else {
        def_cw_tri(st, 0, 1, 2, 0);
        st.num_indices = 3;
      }
      return;
    }
  }
  TessFactorCtx outCtx[3], inCtx;
  for (int e = 0; e < 3; e++) {
    st.parity = outPar[e];
    compute_tf_ctx(st, outFxp[e], outCtx[e]);
  }
  st.parity = inPar;
  compute_tf_ctx(st, inFxp, inCtx);
  int numOut[3];
  for (int e = 0; e < 3; e++) {
    st.parity = outPar[e];
    numOut[e] = num_pts_for_tf(st, outFxp[e]);
    st.num_points += numOut[e];
  }
  st.num_points -= 3;
  st.parity = inPar;
  int numIn = num_pts_for_tf(st, inFxp);
  int mn = is_odd(st) ? 4 : 3;
  if (numIn < mn) numIn = mn;
  int insideBase = st.num_points;
  int nIntRings = (numIn >> 1) - 1;
  int nIntPts = is_odd(st) ? (3 * (nIntRings * (nIntRings + 1) - nIntRings))
                           : (3 * (nIntRings * (nIntRings + 1)) + 1);
  st.num_points += nIntPts;

  if (st.emit) {
    int ptOff = 0;
    for (int e = 0; e < 3; e++) {
      int par = e & 1;
      int endP = numOut[e] - 1;
      st.parity = outPar[e];
      for (int p = 0; p < endP; p++, ptOff++) {
        int q = par ? p : (endP - p);
        int fp = place_pt_1d(st, outCtx[e], q);
        if (e == 0) def_point(st, 0, fp, ptOff);
        else def_point(st, fp, (e == 2) ? (0x10000 - fp) : 0, ptOff);
      }
    }
    st.parity = inPar;
    int nRings = numIn >> 1;
    for (int ring = 1; ring < nRings; ring++) {
      int endP = numIn - 1 - ring;
      for (int e = 0; e < 3; e++) {
        int par = e & 1;
        int fPerp = place_pt_1d(st, inCtx, ring);
        fPerp *= 0xaaaa;
        fPerp = (fPerp + 0x8000) >> 16;
        for (int p = ring; p < endP; p++, ptOff++) {
          int q = par ? p : (endP - (p - ring));
          int fp = place_pt_1d(st, inCtx, q);
          int hPerp = (fPerp + 1) >> 1;
          if (e == 0) def_point(st, fPerp, fp - hPerp, ptOff);
          else if (e == 1) def_point(st, fp - hPerp, fPerp, ptOff);
          else def_point(st, fp - hPerp, 0x10000 - (fp - hPerp) - fPerp, ptOff);
        }
      }
    }
    if (!is_odd(st)) def_point(st, 0x5555, 0x5555, ptOff);
  }

  if (st.out_prim == 1u) { dump_all_points(st); return; }
  if (st.out_prim == 2u) { dump_all_lines(st); return; }

  int nRings = (numIn + 1) >> 1;
  int curOutNum[3] = {numOut[0], numOut[1], numOut[2]};
  int outHalf[3] = {outCtx[0].numHalfPts, outCtx[1].numHalfPts, outCtx[2].numHalfPts};
  uint curOutPar[3] = {outPar[0], outPar[1], outPar[2]};
  int inEdgeBase = insideBase;
  int outEdgeBase = 0;
  for (int ring = 1; ring < nRings; ring++) {
    int nInEdge = numIn - 2 * ring;
    int e0In = inEdgeBase;
    int e0Out = outEdgeBase;
    for (int e = 0; e < 3; e++) {
      int nTris = nInEdge + curOutNum[e] - 2;
      int iBase = inEdgeBase;
      int oBase = outEdgeBase;
      if (e == 2) {
        st.p1.inDelta = inEdgeBase;
        st.p1.inBad = nInEdge - 1;
        st.p1.inRepl = e0In;
        st.p1.outBase = st.p1.inBad + 1;
        st.p1.outDelta = outEdgeBase - st.p1.outBase;
        st.p1.outBad = st.p1.outBase + curOutNum[e] - 1;
        st.p1.outRepl = e0Out;
        st.use_p1 = true;
        iBase = 0;
        oBase = st.p1.outBase;
      }
      if (ring == 1) {
        stitch_transition(st, st.num_indices, iBase, inCtx.numHalfPts, inPar,
                          oBase, outHalf[e], curOutPar[e]);
      } else {
        stitch_regular(st, true, 2u, st.num_indices, nInEdge, iBase, oBase);
      }
      if (e == 2) st.use_p1 = false;
      st.num_indices += nTris * 3;
      outEdgeBase += curOutNum[e] - 1;
      inEdgeBase += nInEdge - 1;
      curOutNum[e] = nInEdge;
    }
    if (ring == 1) {
      for (int e = 0; e < 3; e++) {
        outHalf[e] = inCtx.numHalfPts;
        curOutPar[e] = inPar;
      }
    }
  }
  st.parity = inPar;
  if (is_odd(st)) {
    def_cw_tri(st, outEdgeBase, outEdgeBase + 1, outEdgeBase + 2, st.num_indices);
    st.num_indices += 3;
  }
}

static inline void tess_isoline(thread TessState &st, float tfDensity, float tfDetail, float maxTf) {
  if (rf_is_cull(tfDensity) || rf_is_cull(tfDetail)) {
    st.num_points = 0;
    st.num_indices = 0;
    return;
  }
  float lo = 1.0f, hi = 64.0f;
  if (st.orig_part == 4u) { lo = 2.0f; hi = 64.0f; }
  else if (st.orig_part == 3u) { lo = 1.0f; hi = 63.0f; }
  hi = rf_min(hi, maxTf);
  tfDensity = rf_min(rf_min(64.0f, maxTf), rf_max(1.0f, tfDensity));
  tfDetail = rf_min(hi, rf_max(lo, tfDetail));
  st.num_points = 0;
  st.num_indices = 0;
  uint detPar;
  if (hw_int_part(st.part)) {
    tfDetail = ceil(tfDetail);
    detPar = rf_is_even(tfDetail) ? 0u : 1u;
  } else {
    detPar = st.orig_parity;
  }
  int fxpDet = rf_float_to_fixed(tfDetail);
  st.parity = detPar;
  TessFactorCtx detCtx;
  compute_tf_ctx(st, fxpDet, detCtx);
  int numPtsLine = num_pts_for_tf(st, fxpDet);

  st.part = 1u;
  tfDensity = ceil(tfDensity);
  uint denPar = rf_is_even(tfDensity) ? 0u : 1u;
  st.parity = denPar;
  int fxpDen = rf_float_to_fixed(tfDensity);
  TessFactorCtx denCtx;
  compute_tf_ctx(st, fxpDen, denCtx);
  int numLines = num_pts_for_tf(st, fxpDen) - 1;
  st.part = st.orig_part;

  st.num_points = numPtsLine * numLines;
  st.num_indices = (st.out_prim == 1u) ? st.num_points : (numLines * (numPtsLine - 1) * 2);

  if (!st.emit) return;
  int ptOff = 0;
  for (int line = 0; line < numLines; line++) {
    st.parity = denPar;
    int fV = place_pt_1d(st, denCtx, line);
    st.parity = detPar;
    for (int pt = 0; pt < numPtsLine; pt++) {
      int fU = place_pt_1d(st, detCtx, pt);
      def_point(st, fU, fV, ptOff++);
    }
  }
  int idxOff = 0;
  ptOff = 0;
  if (st.out_prim == 1u) {
    for (int line = 0; line < numLines; line++) {
      for (int pt = 0; pt < numPtsLine; pt++) def_index(st, ptOff++, idxOff++);
    }
  } else {
    for (int line = 0; line < numLines; line++) {
      for (int pt = 0; pt < numPtsLine; pt++) {
        if (pt > 0) {
          def_index(st, ptOff - 1, idxOff++);
          def_index(st, ptOff, idxOff++);
        }
        ptOff++;
      }
    }
  }
}

static inline void run_patch_tess(thread TessState &st, constant TessRefCB &cb, device const float *factors_buf, uint pid) {
  st.part = cb.partitioning;
  st.orig_part = cb.partitioning;
  st.parity = (cb.partitioning == 3u) ? 1u : 0u;
  st.orig_parity = st.parity;
  st.out_prim = cb.output_prim;
  st.num_points = 0;
  st.num_indices = 0;
  st.use_p1 = false;
  st.use_p2 = false;
  uint fbase = pid * 8u;
  if (cb.domain == 1u) {
    tess_isoline(st, factors_buf[fbase + 0u], factors_buf[fbase + 1u], cb.max_tess_factor);
  } else if (cb.domain == 2u) {
    tess_tri(st, factors_buf[fbase + 0u], factors_buf[fbase + 1u], factors_buf[fbase + 2u],
             factors_buf[fbase + 4u], cb.max_tess_factor);
  } else {
    tess_quad(st, factors_buf[fbase + 0u], factors_buf[fbase + 1u], factors_buf[fbase + 2u],
              factors_buf[fbase + 3u], factors_buf[fbase + 4u], factors_buf[fbase + 5u], cb.max_tess_factor);
  }
}

kernel void tess_ref_prep_indirect(
    device TessRefCB *cb [[buffer(0)]],
    device const uint *ind_args [[buffer(1)]],
    device TessIndirectOut *out [[buffer(2)]],
    device uint *vs_root [[buffer(3)]],
    device uint *hscp_root [[buffer(4)]],
    device uint *hspc_root [[buffer(5)]],
    device uint *ds_root [[buffer(6)]]) {
  if (cb->override_root_dwords && (cb->override_root_va_lo || cb->override_root_va_hi)) {
    uint64_t rva = (uint64_t(cb->override_root_va_hi) << 32) | uint64_t(cb->override_root_va_lo);
    device const uint *src = (device const uint *)rva;
    uint n = cb->override_root_dwords;
    for (uint i = 0u; i < n; i++) {
      uint v = src[i];
      vs_root[i] = v;
      hscp_root[i] = v;
      hspc_root[i] = v;
      ds_root[i] = v;
    }
  }
  uint count = ind_args[0];
  uint instances = ind_args[1];
  uint start_v = ind_args[2];
  int base_v = cb->indirect_is_indexed ? int(ind_args[3]) : 0;
  uint start_i = cb->indirect_is_indexed ? ind_args[4] : ind_args[3];
  uint in_cp = cb->in_cp ? cb->in_cp : 1u;
  uint ppi = count / in_cp;
  uint tot = ppi * instances;
  uint bp = cb->base_patch;
  uint rem = (tot > bp) ? (tot - bp) : 0u;
  uint chunk = cb->total_patches ? min(rem, cb->total_patches) : rem;
  cb->count = count;
  cb->instances = instances;
  cb->start_vertex = start_v;
  cb->start_instance = start_i;
  cb->base_vertex = base_v;
  cb->patches_per_inst = ppi;
  cb->total_patches = chunk;
  uint vs_inv = chunk * in_cp;
  out->vs_grid_x = vs_inv ? ((vs_inv + 63u) / 64u) : 0u;
  out->vs_grid_y = vs_inv ? 1u : 0u;
  out->vs_grid_z = 1u;
  out->hs_grid_x = chunk;
  out->hs_grid_y = chunk ? 1u : 0u;
  out->hs_grid_z = 1u;
  out->tess_grid_x = chunk ? ((chunk + 63u) / 64u) : 0u;
  out->tess_grid_y = chunk ? 1u : 0u;
  out->tess_grid_z = 1u;
}

kernel void tess_ref_count(
    constant TessRefCB &cb [[buffer(0)]],
    device const float *factors_buf [[buffer(1)]],
    device uint2 *counts [[buffer(2)]],
    uint tid [[thread_position_in_grid]]) {
  if (tid >= cb.total_patches) return;
  TessState st;
  st.emit = false;
  st.pt_base = 0u;
  st.idx_base = 0u;
  st.max_pts = 0u;
  st.max_verts = 0u;
  st.patch_global = tid;
  uint pg_abs = cb.base_patch + tid;
  st.local_patch = cb.patches_per_inst ? (pg_abs % cb.patches_per_inst) : 0u;
  st.pts_buf = nullptr;
  st.verts_buf = nullptr;
  run_patch_tess(st, cb, factors_buf, tid);
  counts[tid] = uint2(uint(st.num_points), uint(st.num_indices));
}

kernel void tess_ref_scan(
    constant TessRefCB &cb [[buffer(0)]],
    device const uint2 *counts [[buffer(1)]],
    device uint2 *offsets [[buffer(2)]],
    device TessIndirectOut *out [[buffer(3)]],
    uint lid [[thread_position_in_threadgroup]]) {
  threadgroup uint2 sh[256];
  uint pt_run = 0u;
  uint idx_run = 0u;
  uint n = cb.total_patches;
  for (uint base = 0u; base < n; base += 256u) {
    uint i = base + lid;
    uint2 v = (i < n) ? counts[i] : uint2(0u, 0u);
    sh[lid] = v;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 1u; s < 256u; s <<= 1u) {
      uint2 prev = (lid >= s) ? sh[lid - s] : uint2(0u, 0u);
      threadgroup_barrier(mem_flags::mem_threadgroup);
      sh[lid] += prev;
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    uint2 excl = (lid > 0u) ? sh[lid - 1u] : uint2(0u, 0u);
    if (i < n) offsets[i] = uint2(pt_run + excl.x, idx_run + excl.y);
    uint2 blk = sh[255];
    pt_run += blk.x;
    idx_run += blk.y;
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  if (lid == 0u) {
    uint capped_verts = min(idx_run, cb.max_verts);
    uint64_t pva = (uint64_t(cb.pred_va_hi) << 32) | uint64_t(cb.pred_va_lo);
    if (pva) {
      uint64_t pv = *(const device uint64_t *)pva;
      bool skip = (cb.pred_op == 0u) ? (pv == 0ull) : (pv != 0ull);
      if (skip) capped_verts = 0u;
    }
    out->total_points = pt_run;
    out->total_verts = capped_verts;
    out->total_prims = cb.corners_per_prim ? (capped_verts / cb.corners_per_prim) : 0u;
    out->draw_vertex_count = capped_verts;
    uint inst_c = cb.gs_instance_count ? cb.gs_instance_count : 1u;
    out->draw_instance_count = capped_verts ? inst_c : 0u;
    out->draw_vertex_start = 0u;
    out->draw_base_instance = 0u;
    uint gs_tgs = (capped_verts && cb.gs_vertex_stride) ? ((capped_verts + cb.gs_vertex_stride - 1u) / cb.gs_vertex_stride) : 0u;
    out->gs_grid_x = gs_tgs;
    out->gs_grid_y = gs_tgs ? 1u : 0u;
    out->gs_grid_z = 1u;
  }
}

kernel void tess_ref_emit(
    constant TessRefCB &cb [[buffer(0)]],
    device const float *factors_buf [[buffer(1)]],
    device const uint2 *offsets [[buffer(2)]],
    device float2 *pts_buf [[buffer(3)]],
    device uint4 *verts_buf [[buffer(4)]],
    uint tid [[thread_position_in_grid]]) {
  if (tid >= cb.total_patches) return;
  TessState st;
  st.emit = true;
  uint2 off = offsets[tid];
  st.pt_base = off.x;
  st.idx_base = off.y;
  st.max_pts = cb.max_points;
  st.max_verts = cb.max_verts;
  st.patch_global = tid;
  uint pg_abs = cb.base_patch + tid;
  st.local_patch = cb.patches_per_inst ? (pg_abs % cb.patches_per_inst) : 0u;
  st.pts_buf = pts_buf;
  st.verts_buf = verts_buf;
  run_patch_tess(st, cb, factors_buf, tid);
}
)MSL";
