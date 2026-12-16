#include "present_gdi.hpp"
#include "../common/formats.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

namespace {

std::string trim_gdi(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

bool parse_bool_gdi(const std::string &s) {
  std::string v = trim_gdi(s);
  for (char &c : v) c = (char)std::tolower((unsigned char)c);
  return v == "true" || v == "1" || v == "yes";
}

float fp16_to_f32_gdi(uint16_t h) {
  uint32_t s = (uint32_t)(h & 0x8000u) << 16;
  uint32_t e = (h >> 10) & 0x1fu;
  uint32_t m = h & 0x3ffu;
  uint32_t out = 0;
  if (e == 0) {
    if (m == 0) out = s;
    else {
      e = 127 - 14;
      while ((m & 0x400u) == 0) { m <<= 1; e--; }
      m &= 0x3ffu;
      out = s | (e << 23) | (m << 13);
    }
  } else if (e == 31) {
    out = s | 0x7f800000u | (m << 13);
  } else {
    out = s | ((e + (127 - 15)) << 23) | (m << 13);
  }
  float f = 0.0f;
  memcpy(&f, &out, 4);
  return f;
}

double read_texel_channel(float v) {
  if (std::isnan(v)) return 0.0;
  return std::clamp<double>(v, 0.0, 1.0);
}

double encode_srgb_gdi(double v) {
  if (v <= 0.0031308) return v * 12.92;
  return 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
}

void read_texel_rgb(const uint8_t *buf, UINT pitch, DXGI_FORMAT fmt, UINT x, UINT y, double out[3]) {
  const uint8_t *row = buf + (size_t)y * pitch;
  switch (fmt) {
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
    const uint8_t *p = row + (size_t)x * 4;
    out[0] = p[2] / 255.0;
    out[1] = p[1] / 255.0;
    out[2] = p[0] / 255.0;
    break;
  }
  case DXGI_FORMAT_R10G10B10A2_UNORM: {
    uint32_t v = 0;
    memcpy(&v, row + (size_t)x * 4, 4);
    out[0] = (v & 0x3ffu) / 1023.0;
    out[1] = ((v >> 10) & 0x3ffu) / 1023.0;
    out[2] = ((v >> 20) & 0x3ffu) / 1023.0;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_FLOAT: {
    uint16_t h[4] = {};
    memcpy(h, row + (size_t)x * 8, 8);
    out[0] = read_texel_channel(fp16_to_f32_gdi(h[0]));
    out[1] = read_texel_channel(fp16_to_f32_gdi(h[1]));
    out[2] = read_texel_channel(fp16_to_f32_gdi(h[2]));
    break;
  }
  default: {
    const uint8_t *p = row + (size_t)x * 4;
    out[0] = p[0] / 255.0;
    out[1] = p[1] / 255.0;
    out[2] = p[2] / 255.0;
    break;
  }
  }
}

uint8_t to_u8_gdi(double v) {
  if (std::isnan(v)) return 0;
  int i = (int)std::lround(std::clamp(v, 0.0, 1.0) * 255.0);
  return (uint8_t)std::clamp(i, 0, 255);
}

struct RetainedCanvas {
  UINT w = 0;
  UINT h = 0;
  std::vector<uint8_t> eye[2];
};

std::unordered_map<void *, RetainedCanvas> g_retained;

void blit_job_to_gdi(const GdiPresentJob &job) {
  if (!job.hwnd || !IsWindow(job.hwnd) || !job.texture || !job.tex_w || !job.tex_h) return;
  RECT rc = {};
  if (!GetClientRect(job.hwnd, &rc)) return;
  const UINT cw = (UINT)std::max<LONG>(0, rc.right - rc.left);
  const UINT ch = (UINT)std::max<LONG>(0, rc.bottom - rc.top);
  if (!cw || !ch) return;

  const FormatInfo fi = format_info(job.format);
  const UINT bpp = fi.bytes ? fi.bytes : 4u;
  const UINT src_pitch = job.tex_w * bpp;
  const UINT eyes = job.stereo ? 2u : 1u;
  const bool linear_to_srgb = (job.color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
  const bool partial = job.has_scroll || !job.dirty_rects.empty();
  const UINT sw = std::clamp(job.src_w ? job.src_w : job.tex_w, 1u, job.tex_w);
  const UINT sh = std::clamp(job.src_h ? job.src_h : job.tex_h, 1u, job.tex_h);
  const UINT quarters = (job.rotation >= DXGI_MODE_ROTATION_IDENTITY && job.rotation <= DXGI_MODE_ROTATION_ROTATE270)
                            ? (UINT)(job.rotation - DXGI_MODE_ROTATION_IDENTITY)
                            : 0u;
  const UINT disp_w = (quarters & 1u) ? sh : sw;
  const UINT disp_h = (quarters & 1u) ? sw : sh;
  const bool stretch = job.scaling != DXGI_SCALING_NONE;
  const bool direct_1to1 = (sw == cw && sh == ch && quarters == 0 && sw == job.tex_w && sh == job.tex_h);

  std::vector<uint8_t> raw_eye[2];
  for (UINT eye = 0; eye < eyes; eye++) {
    raw_eye[eye].assign((size_t)src_pitch * job.tex_h, 0);
    d3dmtl_texture_subresource_io io = {};
    io.device = job.device;
    io.texture = job.texture;
    io.level = 0;
    io.slice = eye;
    io.x = 0; io.y = 0; io.z = 0;
    io.w = job.tex_w; io.h = job.tex_h; io.d = 1;
    io.row_pitch = src_pitch;
    io.depth_pitch = src_pitch * job.tex_h;
    io.block_size = 1;
    io.block_bytes = bpp;
    io.data_ptr = (uint64_t)(uintptr_t)raw_eye[eye].data();
    if (backend_call(D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE, &io) != D3DMTL_OK) return;
  }

  auto &ret = g_retained[job.tag];
  if (ret.w != job.tex_w || ret.h != job.tex_h) {
    ret.w = job.tex_w;
    ret.h = job.tex_h;
    ret.eye[0].clear();
    ret.eye[1].clear();
  }

  auto convert_full = [&](UINT eye, std::vector<uint8_t> &dst) {
    dst.resize((size_t)job.tex_w * job.tex_h * 4);
    for (UINT y = 0; y < job.tex_h; y++) {
      uint8_t *row_out = dst.data() + (size_t)y * job.tex_w * 4;
      for (UINT x = 0; x < job.tex_w; x++) {
        double rgb[3];
        read_texel_rgb(raw_eye[eye].data(), src_pitch, job.format, x, y, rgb);
        if (linear_to_srgb) {
          rgb[0] = encode_srgb_gdi(rgb[0]);
          rgb[1] = encode_srgb_gdi(rgb[1]);
          rgb[2] = encode_srgb_gdi(rgb[2]);
        }
        uint8_t *px = row_out + (size_t)x * 4;
        px[0] = to_u8_gdi(rgb[2]);
        px[1] = to_u8_gdi(rgb[1]);
        px[2] = to_u8_gdi(rgb[0]);
        px[3] = 255;
      }
    }
  };

  for (UINT eye = 0; eye < eyes; eye++) {
    std::vector<uint8_t> curr;
    convert_full(eye, curr);
    if (partial && ret.eye[eye].size() == curr.size()) {
      std::vector<uint8_t> next = ret.eye[eye];
      if (job.has_scroll) {
        LONG y0 = std::max<LONG>(0, job.scroll_rect.top);
        LONG y1 = std::min<LONG>((LONG)job.tex_h, job.scroll_rect.bottom);
        LONG x0 = std::max<LONG>(0, job.scroll_rect.left);
        LONG x1 = std::min<LONG>((LONG)job.tex_w, job.scroll_rect.right);
        for (LONG y = y0; y < y1; y++) {
          LONG sy = y - job.scroll_offset.y;
          if (sy < 0 || sy >= (LONG)job.tex_h) continue;
          for (LONG x = x0; x < x1; x++) {
            LONG sx = x - job.scroll_offset.x;
            if (sx < 0 || sx >= (LONG)job.tex_w) continue;
            memcpy(&next[((size_t)y * job.tex_w + (size_t)x) * 4],
                   &ret.eye[eye][((size_t)sy * job.tex_w + (size_t)sx) * 4], 4);
          }
        }
      }
      for (const RECT &r : job.dirty_rects) {
        LONG y0 = std::max<LONG>(0, r.top);
        LONG y1 = std::min<LONG>((LONG)job.tex_h, r.bottom);
        LONG x0 = std::max<LONG>(0, r.left);
        LONG x1 = std::min<LONG>((LONG)job.tex_w, r.right);
        for (LONG y = y0; y < y1; y++) {
          for (LONG x = x0; x < x1; x++) {
            memcpy(&next[((size_t)y * job.tex_w + (size_t)x) * 4],
                   &curr[((size_t)y * job.tex_w + (size_t)x) * 4], 4);
          }
        }
      }
      ret.eye[eye] = std::move(next);
    } else {
      ret.eye[eye] = std::move(curr);
    }
  }

  const UINT show_eye = (job.stereo && job.eye_slice == 1) ? 1u : 0u;
  std::vector<uint8_t> dib;
  if (direct_1to1) {
    dib = ret.eye[show_eye];
  } else {
    const UINT eff_w = (stretch && (disp_w & 1u) && cw == disp_w + 1u) ? disp_w : cw;
    const UINT eff_h = (stretch && (disp_h & 1u) && ch == disp_h + 1u) ? disp_h : ch;
    const uint8_t bg_r = to_u8_gdi(job.bg.r);
    const uint8_t bg_g = to_u8_gdi(job.bg.g);
    const uint8_t bg_b = to_u8_gdi(job.bg.b);
    dib.assign((size_t)cw * ch * 4, 0);
    for (UINT y = 0; y < ch; y++) {
      uint8_t *dst_row = dib.data() + (size_t)y * cw * 4;
      const UINT sy = std::min(y, eff_h - 1u);
      for (UINT x = 0; x < cw; x++) {
        uint8_t *px = dst_row + (size_t)x * 4;
        const bool inside = stretch || (x < disp_w && y < disp_h);
        if (!inside) {
          px[0] = bg_b;
          px[1] = bg_g;
          px[2] = bg_r;
          px[3] = 255;
          continue;
        }
        const UINT sx = std::min(x, eff_w - 1u);
        const float u = ((float)sx + 0.5f) / (float)(stretch ? eff_w : disp_w);
        const float v = ((float)sy + 0.5f) / (float)(stretch ? eff_h : disp_h);
        float bu = u, bv = v;
        if (quarters == 1) { bu = 1.0f - v; bv = u; }
        else if (quarters == 2) { bu = 1.0f - u; bv = 1.0f - v; }
        else if (quarters == 3) { bu = v; bv = 1.0f - u; }
        const float fx = bu * (float)sw - 0.5f;
        const float fy = bv * (float)sh - 0.5f;
        const int x0 = std::clamp((int)std::floor(fx), 0, (int)sw - 1);
        const int y0 = std::clamp((int)std::floor(fy), 0, (int)sh - 1);
        const int x1 = std::clamp(x0 + 1, 0, (int)sw - 1);
        const int y1 = std::clamp(y0 + 1, 0, (int)sh - 1);
        const float tx = std::clamp(fx - (float)x0, 0.0f, 1.0f);
        const float ty = std::clamp(fy - (float)y0, 0.0f, 1.0f);
        double c00[3], c10[3], c01[3], c11[3];
        if (partial) {
          auto read_ret = [&](UINT rx, UINT ry, double out[3]) {
            const uint8_t *p = &ret.eye[show_eye][((size_t)ry * job.tex_w + (size_t)rx) * 4];
            out[0] = p[2] / 255.0;
            out[1] = p[1] / 255.0;
            out[2] = p[0] / 255.0;
          };
          read_ret((UINT)x0, (UINT)y0, c00);
          read_ret((UINT)x1, (UINT)y0, c10);
          read_ret((UINT)x0, (UINT)y1, c01);
          read_ret((UINT)x1, (UINT)y1, c11);
        } else {
          read_texel_rgb(raw_eye[show_eye].data(), src_pitch, job.format, (UINT)x0, (UINT)y0, c00);
          read_texel_rgb(raw_eye[show_eye].data(), src_pitch, job.format, (UINT)x1, (UINT)y0, c10);
          read_texel_rgb(raw_eye[show_eye].data(), src_pitch, job.format, (UINT)x0, (UINT)y1, c01);
          read_texel_rgb(raw_eye[show_eye].data(), src_pitch, job.format, (UINT)x1, (UINT)y1, c11);
        }
        double rgb[3];
        for (int c = 0; c < 3; c++) {
          double top = c00[c] * (1.0 - tx) + c10[c] * tx;
          double bot = c01[c] * (1.0 - tx) + c11[c] * tx;
          rgb[c] = top * (1.0 - ty) + bot * ty;
          if (!partial && linear_to_srgb) rgb[c] = encode_srgb_gdi(rgb[c]);
        }
        px[0] = to_u8_gdi(rgb[2]);
        px[1] = to_u8_gdi(rgb[1]);
        px[2] = to_u8_gdi(rgb[0]);
        px[3] = 255;
      }
    }
  }

  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = (LONG)cw;
  bmi.bmiHeader.biHeight = -(LONG)ch;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  HDC dc = GetDC(job.hwnd);
  if (dc) {
    SetDIBitsToDevice(dc, 0, 0, cw, ch, 0, 0, 0, ch, dib.data(), &bmi, DIB_RGB_COLORS);
    ReleaseDC(job.hwnd, dc);
  }
}

class GdiPresentWorker {
public:
  static GdiPresentWorker &instance() {
    static auto *w = new GdiPresentWorker();
    return *w;
  }

  void enqueue(GdiPresentJob &&job) {
    std::lock_guard<std::mutex> g(mu_);
    if (!started_) {
      started_ = true;
      std::thread([this] { run(); }).detach();
    }
    q_.push_back(std::move(job));
    cv_.notify_one();
  }

  void drain_tag(void *tag) {
    std::unique_lock<std::mutex> g(mu_);
    done_cv_.wait(g, [&] {
      if (active_tag_ == tag) return false;
      for (const auto &j : q_)
        if (j.tag == tag) return false;
      return true;
    });
  }

  void reset_tag(void *tag) {
    drain_tag(tag);
    std::lock_guard<std::mutex> g(mu_);
    g_retained.erase(tag);
  }

private:
  void run() {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
      GdiPresentJob job;
      {
        std::unique_lock<std::mutex> g(mu_);
        cv_.wait(g, [&] { return !q_.empty(); });
        job = std::move(q_.front());
        q_.pop_front();
        active_tag_ = job.tag;
      }
      if (job.fence && job.fence_val > 0 && job.fence->GetCompletedValue() < job.fence_val) {
        if (ev) {
          if (SUCCEEDED(job.fence->SetEventOnCompletion(job.fence_val, ev)))
            WaitForSingleObject(ev, 30000);
        } else {
          job.fence->SetEventOnCompletion(job.fence_val, nullptr);
        }
      }
      bool skip_blit = job.skip_gdi;
      if (!skip_blit && !job.has_scroll && job.dirty_rects.empty()) {
        std::lock_guard<std::mutex> g(mu_);
        if (!q_.empty()) {
          const auto &nxt = q_.front();
          if (nxt.tag == job.tag && !nxt.skip_gdi && nxt.hwnd == job.hwnd &&
              !nxt.has_scroll && nxt.dirty_rects.empty() && nxt.fence &&
              nxt.fence->GetCompletedValue() >= nxt.fence_val) {
            skip_blit = true;
          }
        }
      }
      if (!skip_blit) blit_job_to_gdi(job);
      if (job.latency_sem) ReleaseSemaphore(job.latency_sem, 1, nullptr);
      if (job.done_fence && job.done_val > 0) job.done_fence->Signal(job.done_val);
      if (job.done_fence) job.done_fence->Release();
      if (job.fence) job.fence->Release();
      {
        std::lock_guard<std::mutex> g(mu_);
        active_tag_ = nullptr;
        done_cv_.notify_all();
      }
      if (job.owner) job.owner->Release();
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable done_cv_;
  std::deque<GdiPresentJob> q_;
  void *active_tag_ = nullptr;
  bool started_ = false;
};

}

bool present_through_gdi_enabled() {
  char buf[4096] = {};
  DWORD n = GetEnvironmentVariableA("MULLION_CONFIG", buf, sizeof(buf));
  if (!n || n >= sizeof(buf)) return false;
  std::string cfg(buf, n);
  size_t pos = 0;
  bool enabled = false;
  while (pos < cfg.size()) {
    size_t end = cfg.find_first_of(";\r\n", pos);
    if (end == std::string::npos) end = cfg.size();
    std::string line = trim_gdi(cfg.substr(pos, end - pos));
    pos = end + 1;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = trim_gdi(line.substr(0, eq));
    if (key == "dxgi.presentThroughGDI") enabled = parse_bool_gdi(line.substr(eq + 1));
  }
  return enabled;
}

void gdi_present_enqueue(GdiPresentJob &&job) { GdiPresentWorker::instance().enqueue(std::move(job)); }

void gdi_present_drain_tag(void *tag) { GdiPresentWorker::instance().drain_tag(tag); }

void gdi_present_reset_tag(void *tag) { GdiPresentWorker::instance().reset_tag(tag); }

}
