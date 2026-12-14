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

} // namespace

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
  if (parts == 0 || parts > 256 || 32 + (size_t)parts * 4 > size) return false;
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
    } else if (!memcmp(tag, "ISG1", 4) || !memcmp(tag, "OSG1", 4) || !memcmp(tag, "PSG1", 4) ||
               !memcmp(tag, "ISGN", 4) || !memcmp(tag, "OSGN", 4) || !memcmp(tag, "PCSG", 4)) {
      if (psz < 8) return false;
      uint32_t cnt = 0, hdr = 0;
      memcpy(&cnt, d, 4);
      memcpy(&hdr, d + 4, 4);
      const size_t elem_sz = (!memcmp(tag, "ISG1", 4) || !memcmp(tag, "OSG1", 4) || !memcmp(tag, "PSG1", 4)) ? 32u : 24u;
      if (hdr < 8 || (uint64_t)hdr + (uint64_t)cnt * elem_sz > psz) return false;
      for (uint32_t k = 0; k < cnt; k++) {
        uint32_t name_off = 0;
        memcpy(&name_off, d + hdr + k * elem_sz + (elem_sz == 32u ? 8u : 0u), 4);
        if (name_off >= psz || !memchr(d + name_off, 0, psz - name_off)) return false;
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

} // namespace d3d12mtl
