#include "dxbc_validate.hpp"
#include <cstring>

namespace d3d12mtl {

bool parse_d3mr(const std::vector<uint8_t> &blob, ParsedRootSignature &out) {
  if (blob.size() < sizeof(RootSigBlobHeader) || memcmp(blob.data(), kRootSigBlobMagic, 4)) return false;
  RootSigBlobHeader h;
  memcpy(&h, blob.data(), sizeof(h));
  size_t need = sizeof(h) + h.num_params * sizeof(d3dmtl_root_param) + h.num_ranges * sizeof(d3dmtl_descriptor_range) +
                h.num_static_samplers * sizeof(D3D12_STATIC_SAMPLER_DESC);
  if (h.version != 1 || blob.size() < need) return false;
  out.flags = h.flags;
  out.params.resize(h.num_params);
  out.ranges.resize(h.num_ranges);
  out.samplers.resize(h.num_static_samplers);
  const uint8_t *r = blob.data() + sizeof(h);
  if (h.num_params) memcpy(out.params.data(), r, h.num_params * sizeof(out.params[0]));
  r += h.num_params * sizeof(out.params[0]);
  if (h.num_ranges) memcpy(out.ranges.data(), r, h.num_ranges * sizeof(out.ranges[0]));
  r += h.num_ranges * sizeof(out.ranges[0]);
  if (h.num_static_samplers) memcpy(out.samplers.data(), r, h.num_static_samplers * sizeof(out.samplers[0]));
  return true;
}

size_t dxbc_effective_size(const void *ptr, size_t max_size) {
  const auto *b = static_cast<const uint8_t *>(ptr);
  if (!b || max_size < 32 || memcmp(b, "DXBC", 4) != 0) return max_size;
  uint32_t total = 0;
  memcpy(&total, b + 24, 4);
  return (total >= 32 && (size_t)total <= max_size) ? (size_t)total : max_size;
}

uint32_t dxbc_cs_thread_count(const void *ptr, size_t size) {
  const auto *b = static_cast<const uint8_t *>(ptr);
  if (!b || size < 32 || memcmp(b, "DXBC", 4) != 0) return 0;
  uint32_t total = 0, count = 0;
  memcpy(&total, b + 24, 4);
  memcpy(&count, b + 28, 4);
  if (total < 32 || (size_t)total > size) return 0;
  const size_t lim = (size_t)total;
  if (32 + (size_t)count * 4 > lim) return 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t off = 0, sz = 0;
    memcpy(&off, b + 32 + i * 4, 4);
    if ((size_t)off + 8 > lim) continue;
    memcpy(&sz, b + off + 4, 4);
    if ((size_t)off + 8 + sz > lim) continue;
    if (memcmp(b + off, "SHEX", 4) == 0 || memcmp(b + off, "SHDR", 4) == 0) {
      const uint32_t nwords = sz / 4;
      if (nwords < 2) continue;
      const uint8_t *p = b + off + 8;
      uint32_t pos = 2;
      while (pos < nwords) {
        uint32_t tok = 0;
        memcpy(&tok, p + pos * 4, 4);
        const uint32_t op = tok & 0x7ffu;
        const uint32_t len = (tok >> 24) & 0x7fu;
        if (len == 0 || pos + len > nwords) break;
        if (op == 0x9bu && len >= 4) {
          uint32_t x = 1, y = 1, z = 1;
          memcpy(&x, p + (pos + 1) * 4, 4);
          memcpy(&y, p + (pos + 2) * 4, 4);
          memcpy(&z, p + (pos + 3) * 4, 4);
          return x * y * z;
        }
        pos += len;
      }
    } else if (memcmp(b + off, "PSV0", 4) == 0 && sz >= 52) {
      const uint8_t *p = b + off + 8;
      uint32_t info_sz = 0;
      memcpy(&info_sz, p, 4);
      if (info_sz >= 48 && (uint64_t)4 + info_sz <= sz) {
        uint32_t x = 0, y = 0, z = 0;
        memcpy(&x, p + 4 + 36, 4);
        memcpy(&y, p + 4 + 40, 4);
        memcpy(&z, p + 4 + 44, 4);
        if (x && y && z) return x * y * z;
      }
    }
  }
  return 0;
}

const uint8_t *find_rts0(const uint8_t *blob, size_t max_size, size_t *chunk_size) {
  if (!blob || max_size < 32 || memcmp(blob, "DXBC", 4)) return nullptr;
  uint32_t total = 0, count = 0;
  memcpy(&total, blob + 24, 4);
  memcpy(&count, blob + 28, 4);
  if (total < 32 || (size_t)total > max_size) return nullptr;
  const size_t size = (size_t)total;
  if (32 + (size_t)count * 4 > size) return nullptr;
  const size_t table_end = 32 + (size_t)count * 4;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t off;
    memcpy(&off, blob + 32 + i * 4, 4);
    if ((size_t)off < table_end || (size_t)off + 8 > size) return nullptr;
    uint32_t sz;
    memcpy(&sz, blob + off + 4, 4);
    if ((size_t)off + 8 + sz > size) return nullptr;
    if (!memcmp(blob + off, "RTS0", 4) && sz > 0) {
      *chunk_size = sz;
      return blob + off + 8;
    }
  }
  return nullptr;
}

namespace {

void dxbc_md5_block(uint32_t state[4], const uint8_t *block) {
  static const uint32_t shifts[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
  static const uint32_t sines[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  uint32_t words[16], a = state[0], b = state[1], c = state[2], d = state[3];
  memcpy(words, block, sizeof(words));
  for (uint32_t i = 0; i < 64; i++) {
    const uint32_t round = i / 16;
    uint32_t mixed, word;
    if (round == 0) mixed = (b & c) | (~b & d), word = i;
    else if (round == 1) mixed = (d & b) | (~d & c), word = (5 * i + 1) % 16;
    else if (round == 2) mixed = b ^ c ^ d, word = (3 * i + 5) % 16;
    else mixed = c ^ (b | ~d), word = (7 * i) % 16;
    const uint32_t sum = a + mixed + sines[i] + words[word], shift = shifts[round][i % 4];
    a = d; d = c; c = b;
    b += (sum << shift) | (sum >> (32 - shift));
  }
  state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

bool all_hash_byte(const uint8_t *h, uint8_t v) {
  for (int i = 0; i < 16; i++)
    if (h[i] != v) return false;
  return true;
}

}

std::array<uint8_t, 16> compute_dxbc_retail_hash(const uint8_t *container, size_t size) {
  uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  const uint8_t *bytes = container + 20;
  const size_t length = size > 20 ? size - 20 : 0, rest = length % 64;
  for (size_t at = 0; at + 64 <= length; at += 64) dxbc_md5_block(state, bytes + at);
  const uint32_t bits = (uint32_t)(length * 8), ending = (bits >> 2) | 1u;
  uint8_t last[2][64] = {};
  const bool alone = rest >= 56;
  uint8_t *block = last[alone];
  if (alone) {
    memcpy(last[0], bytes + length - rest, rest);
    last[0][rest] = 0x80;
    dxbc_md5_block(state, last[0]);
    memcpy(block, &bits, 4);
  } else {
    memcpy(block, &bits, 4);
    memcpy(block + 4, bytes + length - rest, rest);
    block[4 + rest] = 0x80;
  }
  memcpy(block + 60, &ending, 4);
  dxbc_md5_block(state, block);
  std::array<uint8_t, 16> out;
  memcpy(out.data(), state, 16);
  return out;
}

bool validate_dxbc_container(const void *ptr, size_t max_size, bool allow_preview) {
  const auto *b = static_cast<const uint8_t *>(ptr);
  if (!b || max_size < 32 || memcmp(b, "DXBC", 4) != 0) return false;
  uint32_t total = 0, parts = 0;
  memcpy(&total, b + 24, 4);
  memcpy(&parts, b + 28, 4);
  if ((size_t)total != max_size) return false;
  const size_t size = (size_t)total;
  if (parts > 256 || 32 + (size_t)parts * 4 > size) return false;
  static const bool skip_hash = getenv_any("D3D12MTL_NO_HASH_CHECK") != nullptr;
  if (!skip_hash) {
    const uint8_t *h = b + 4;
    if (all_hash_byte(h, 0x01)) {
    } else if (all_hash_byte(h, 0x02) || all_hash_byte(h, 0x00)) {
      if (!allow_preview) return false;
    } else {
      auto want = compute_dxbc_retail_hash(b, size);
      if (memcmp(h, want.data(), 16) != 0) return false;
    }
  }
  const size_t table_end = 32 + (size_t)parts * 4;
  for (uint32_t i = 0; i < parts; i++) {
    uint32_t off = 0, psz = 0;
    memcpy(&off, b + 32 + i * 4, 4);
    if ((size_t)off < table_end || (size_t)off + 8 > size) return false;
    memcpy(&psz, b + off + 4, 4);
    if ((size_t)off + 8 + (size_t)psz > size) return false;
  }
  return true;
}

bool validate_shader_container(const D3D12_SHADER_BYTECODE &bc, bool required, bool allow_preview) {
  if (!bc.pShaderBytecode && !bc.BytecodeLength) return !required;
  if (!bc.pShaderBytecode || !bc.BytecodeLength) return false;
  if (!validate_dxbc_container(bc.pShaderBytecode, bc.BytecodeLength, allow_preview)) return false;
  const auto *b = static_cast<const uint8_t *>(bc.pShaderBytecode);
  uint32_t parts = 0;
  memcpy(&parts, b + 28, 4);
  bool has_code = false;
  for (uint32_t i = 0; i < parts; i++) {
    uint32_t off = 0, psz = 0;
    memcpy(&off, b + 32 + i * 4, 4);
    memcpy(&psz, b + off + 4, 4);
    const char *tag = reinterpret_cast<const char *>(b + off);
    const uint8_t *d = b + off + 8;
    if (!memcmp(tag, "DXIL", 4) || !memcmp(tag, "ILDB", 4)) {
      if (psz < 24) return false;
      uint32_t words = 0, bc_off = 0, bc_sz = 0;
      memcpy(&words, d + 4, 4);
      memcpy(&bc_off, d + 16, 4);
      memcpy(&bc_sz, d + 20, 4);
      if ((uint64_t)words * 4 > psz || memcmp(d + 8, "DXIL", 4) != 0) return false;
      if (bc_off < 16 || 8ull + bc_off + bc_sz > psz || bc_sz < 16 || (bc_sz & 3u) != 0) return false;
      if (memcmp(d + 8 + bc_off, "BC\xc0\xde", 4) != 0) return false;
      has_code = true;
    } else if (!memcmp(tag, "SHDR", 4) || !memcmp(tag, "SHEX", 4)) {
      if (psz < 8) return false;
      uint32_t len = 0;
      memcpy(&len, d + 4, 4);
      if (len < 2 || (uint64_t)len * 4 > psz) return false;
      for (uint32_t k = 2; k < len;) {
        uint32_t tok = 0;
        memcpy(&tok, d + k * 4, 4);
        const uint32_t op = tok & 0x7ffu;
        uint32_t n = (tok >> 24) & 0x7fu;
        if (op == 53u) {
          if (k + 1 >= len) return false;
          memcpy(&n, d + (k + 1) * 4, 4);
        }
        if (n == 0 || k + n > len) return false;
        k += n;
      }
      has_code = true;
    } else if (!memcmp(tag, "SFI0", 4)) {
      if (psz >= 8) {
        uint64_t sfi0 = 0;
        memcpy(&sfi0, d, 8);
        static const bool fp64_emu = getenv_any("D3D12MTL_FP64_EMU") && getenv_any("D3D12MTL_FP64_EMU")[0] == '1';
        if ((sfi0 & 0x1ull) && !fp64_emu) return false;
      }
    } else if (!memcmp(tag, "PSV0", 4)) {
      if (psz >= 28) {
        uint32_t info_sz = 0, wmin = 0, wmax = 0;
        memcpy(&info_sz, d, 4);
        if (info_sz >= 24 && (uint64_t)4 + info_sz <= psz) {
          memcpy(&wmin, d + 4 + 16, 4);
          memcpy(&wmax, d + 4 + 20, 4);
          if ((wmin != 0 && wmin > 32u) || (wmax != 0 && wmax != 0xffffffffu && wmax < 32u)) return false;
        }
      }
    } else if (!memcmp(tag, "ISG1", 4) || !memcmp(tag, "OSG1", 4) || !memcmp(tag, "PSG1", 4) ||
               !memcmp(tag, "ISGN", 4) || !memcmp(tag, "OSGN", 4) || !memcmp(tag, "PCSG", 4)) {
      if (psz < 8) return false;
      uint32_t cnt = 0, hdr = 0;
      memcpy(&cnt, d, 4);
      memcpy(&hdr, d + 4, 4);
      const size_t elem_sz = (!memcmp(tag, "ISG1", 4) || !memcmp(tag, "OSG1", 4) || !memcmp(tag, "PSG1", 4)) ? 32u : 24u;
      if (hdr < 8 || cnt > 64u || (uint64_t)hdr + (uint64_t)cnt * elem_sz > psz) return false;
      const uint64_t str_start = (uint64_t)hdr + (uint64_t)cnt * elem_sz;
      for (uint32_t k = 0; k < cnt; k++) {
        const uint8_t *el = d + hdr + k * elem_sz;
        uint32_t stream = 0, name_off = 0, sys_val = 0, comp_type = 0, reg = 0, min_prec = 0;
        uint8_t mask = 0, rw_mask = 0, pad0 = 0, pad1 = 0;
        if (elem_sz == 32u) {
          memcpy(&stream, el + 0, 4);
          memcpy(&name_off, el + 4, 4);
          memcpy(&sys_val, el + 12, 4);
          memcpy(&comp_type, el + 16, 4);
          memcpy(&reg, el + 20, 4);
          mask = el[24];
          rw_mask = el[25];
          pad0 = el[26];
          pad1 = el[27];
          memcpy(&min_prec, el + 28, 4);
          if (stream > 3u || min_prec > 5u) return false;
        } else {
          memcpy(&name_off, el + 0, 4);
          memcpy(&sys_val, el + 8, 4);
          memcpy(&comp_type, el + 12, 4);
          memcpy(&reg, el + 16, 4);
          mask = el[20];
          rw_mask = el[21];
          pad0 = el[22];
          pad1 = el[23];
        }
        if (name_off < str_start || name_off >= psz) return false;
        const void *nul = memchr(d + name_off, 0, psz - name_off);
        if (!nul) return false;
        const size_t nlen = (size_t)((const uint8_t *)nul - (d + name_off));
        if (nlen == 0 || nlen > 128u) return false;
        for (size_t ci = 0; ci < nlen; ci++) {
          uint8_t ch = d[name_off + ci];
          if (ch < 0x20 || ch > 0x7e) return false;
        }
        const bool sv_ok = (sys_val <= 25u) || (sys_val >= 64u && sys_val <= 70u);
        if (!sv_ok || comp_type < 1u || comp_type > 9u) return false;
        if (reg >= 32u && reg != 0xffffffffu) return false;
        if ((mask & ~0xfu) != 0 || (rw_mask & ~0xfu) != 0 || pad0 != 0 || pad1 != 0) return false;
      }
    }
  }
  return has_code;
}

bool parse_rts0(const uint8_t *d, size_t n, ParsedRootSignature &out) {
  auto u32 = [&](size_t off, uint32_t *v) {
    if (off + 4 > n) return false;
    memcpy(v, d + off, 4);
    return true;
  };
  uint32_t version, np, poff, ns, soff, flags;
  if (!u32(0, &version) || !u32(4, &np) || !u32(8, &poff) || !u32(12, &ns) || !u32(16, &soff) || !u32(20, &flags)) return false;
  if (version < 1 || version > 3) return false;
  if ((flags & ~0xfffu) != 0) return false;
  if (np > 0 && (poff < 24 || (uint64_t)poff + (uint64_t)np * 12 > n)) return false;
  out.flags = flags;
  for (uint32_t i = 0; i < np; i++) {
    uint32_t type, vis, payload;
    if (!u32(poff + i * 12, &type) || !u32(poff + i * 12 + 4, &vis) || !u32(poff + i * 12 + 8, &payload)) return false;
    if (type > D3DMTL_ROOT_PARAM_UAV || vis > 7 || payload < 24) return false;
    d3dmtl_root_param p = {};
    p.type = type;
    p.visibility = vis;
    if (type == D3DMTL_ROOT_PARAM_TABLE) {
      uint32_t nr, roff;
      if (!u32(payload, &nr) || !u32(payload + 4, &roff)) return false;
      if (nr > 0 && roff < 24) return false;
      p.num_ranges = nr;
      p.ranges = out.ranges.size();
      size_t stride = version == 1 ? 20 : 24;
      if ((uint64_t)roff + (uint64_t)nr * stride > n) return false;
      for (uint32_t k = 0; k < nr; k++) {
        size_t o = roff + k * stride;
        d3dmtl_descriptor_range r = {};
        if (!u32(o, &r.type) || !u32(o + 4, &r.num_descriptors) || !u32(o + 8, &r.base_register) ||
            !u32(o + 12, &r.register_space))
          return false;
        if (r.type > 3 || r.num_descriptors == 0) return false;
        if (version == 1) {
          if (!u32(o + 16, &r.offset_from_table_start)) return false;
        } else if (!u32(o + 16, &r.flags) || !u32(o + 20, &r.offset_from_table_start)) {
          return false;
        }
        out.ranges.push_back(r);
      }
    } else if (type == D3DMTL_ROOT_PARAM_CONSTANTS) {
      if (!u32(payload, &p.shader_register) || !u32(payload + 4, &p.register_space) || !u32(payload + 8, &p.num_32bit_values))
        return false;
    } else {
      if (!u32(payload, &p.shader_register) || !u32(payload + 4, &p.register_space)) return false;
    }
    out.params.push_back(p);
  }
  size_t sstride = version >= 3 ? 56 : 52;
  if (ns > 0 && (soff < 24 || (uint64_t)soff + (uint64_t)ns * sstride > n)) return false;
  for (uint32_t i = 0; i < ns; i++) {
    d3dmtl_static_sampler s;
    memcpy(&s, d + soff + i * sstride, sizeof(s));
    if (s.visibility > 7 || s.address_u < 1 || s.address_u > 5 || s.address_v < 1 || s.address_v > 5 ||
        s.address_w < 1 || s.address_w > 5)
      return false;
    out.samplers.push_back(s);
  }
  return true;
}

bool same_parsed_rs(const ParsedRootSignature &a, const ParsedRootSignature &b) {
  if (a.flags != b.flags || a.params.size() != b.params.size() || a.ranges.size() != b.ranges.size() ||
      a.samplers.size() != b.samplers.size())
    return false;
  for (size_t i = 0; i < a.params.size(); i++)
    if (memcmp(&a.params[i], &b.params[i], sizeof(d3dmtl_root_param)) != 0) return false;
  for (size_t i = 0; i < a.ranges.size(); i++)
    if (memcmp(&a.ranges[i], &b.ranges[i], sizeof(d3dmtl_descriptor_range)) != 0) return false;
  for (size_t i = 0; i < a.samplers.size(); i++)
    if (memcmp(&a.samplers[i], &b.samplers[i], sizeof(d3dmtl_static_sampler)) != 0) return false;
  return true;
}

uint8_t ps_declared_rt_mask(const D3D12_SHADER_BYTECODE &bc) {
  if (!bc.pShaderBytecode || bc.BytecodeLength < 32) return 0;
  const auto *b = static_cast<const uint8_t *>(bc.pShaderBytecode);
  const size_t n = bc.BytecodeLength;
  if (memcmp(b, "DXBC", 4) != 0) return 0;
  uint32_t count = 0;
  memcpy(&count, b + 28, 4);
  for (uint32_t i = 0; i < count && 32 + (size_t)i * 4 + 4 <= n; i++) {
    uint32_t off = 0;
    memcpy(&off, b + 32 + i * 4, 4);
    if ((size_t)off + 8 > n) continue;
    const bool is_osg1 = memcmp(b + off, "OSG1", 4) == 0;
    const bool is_osgn = memcmp(b + off, "OSGN", 4) == 0;
    if (!is_osg1 && !is_osgn) continue;
    uint32_t csz = 0;
    memcpy(&csz, b + off + 4, 4);
    if ((size_t)off + 8 + csz > n || csz < 8) continue;
    const uint8_t *p = b + off + 8;
    uint32_t ne = 0;
    memcpy(&ne, p, 4);
    const size_t stride = is_osg1 ? 32 : 24;
    uint8_t mask = 0;
    for (uint32_t e = 0; e < ne && 8 + (size_t)(e + 1) * stride <= csz; e++) {
      const uint8_t *el = p + 8 + (size_t)e * stride;
      uint32_t noff = 0, sidx = 0, sysval = 0, rw = 0;
      if (is_osg1) {
        memcpy(&noff, el + 4, 4);
        memcpy(&sidx, el + 8, 4);
        memcpy(&sysval, el + 12, 4);
        memcpy(&rw, el + 24, 4);
      } else {
        memcpy(&noff, el + 0, 4);
        memcpy(&sidx, el + 4, 4);
        memcpy(&sysval, el + 8, 4);
        memcpy(&rw, el + 20, 4);
      }
      if ((rw & 0xfu) == 0 || sidx >= 8 || noff >= csz) continue;
      const char *nm = reinterpret_cast<const char *>(p + noff);
      size_t ml = strnlen(nm, csz - noff);
      if ((sysval == 0 && ml == 9 && !strncasecmp(nm, "SV_Target", 9)) ||
          (ml == 9 && !strncasecmp(nm, "SV_Target", 9)))
        mask |= (uint8_t)(1u << sidx);
    }
    return mask;
  }
  return 0;
}

int shader_bytecode_stage(const D3D12_SHADER_BYTECODE &bc) {
  if (!bc.pShaderBytecode || bc.BytecodeLength < 32) return -1;
  const auto *b = static_cast<const uint8_t *>(bc.pShaderBytecode);
  const size_t n = bc.BytecodeLength;
  if (memcmp(b, "DXBC", 4) != 0) return -1;
  uint32_t count = 0;
  memcpy(&count, b + 28, 4);
  for (uint32_t i = 0; i < count && 32 + (size_t)i * 4 + 4 <= n; i++) {
    uint32_t off = 0;
    memcpy(&off, b + 32 + i * 4, 4);
    if ((size_t)off + 8 > n) continue;
    uint32_t csz = 0;
    memcpy(&csz, b + off + 4, 4);
    if ((size_t)off + 8 + csz > n) continue;
    if ((memcmp(b + off, "DXIL", 4) == 0 || memcmp(b + off, "ILDB", 4) == 0) && csz >= 4) {
      uint32_t ver = 0;
      memcpy(&ver, b + off + 8, 4);
      return (int)(ver >> 16);
    }
    if ((memcmp(b + off, "SHEX", 4) == 0 || memcmp(b + off, "SHDR", 4) == 0) && csz >= 4) {
      uint32_t ver = 0;
      memcpy(&ver, b + off + 8, 4);
      return (int)(ver >> 16);
    }
  }
  return -1;
}

}
