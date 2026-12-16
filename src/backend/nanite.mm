#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "backend.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

std::atomic<uint64_t> g_exe_base{0};

namespace {

int nanite_check_mode() {
  static const int m = getenv("D3D12MTL_NANITE_CHECK") ? std::max(1, atoi(getenv("D3D12MTL_NANITE_CHECK"))) : 0;
  return m;
}

struct NaniteCopy { Queue *q; uint64_t submit; id<MTLBuffer> buf; const uint8_t *contents; uint64_t offset, size; };
std::mutex &nanite_lock = *new std::mutex;
std::vector<NaniteCopy> &nanite_copies = *new std::vector<NaniteCopy>;

template <class T> bool peek_mem(uint64_t addr, T *out) {
  vm_size_t got = 0;
  return addr && vm_read_overwrite(mach_task_self(), (vm_address_t)addr, sizeof(T), (vm_address_t)out, &got) == KERN_SUCCESS &&
         got == sizeof(T);
}

struct NaniteProfile { const char *game; uint64_t code; uint8_t bytes[22]; uint64_t mgr; };
const NaniteProfile kNaniteProfiles[] = {
    {"Clair Obscur: Expedition 33 (Steam build of 2026-11)", 0x3b7fe08,
     {0x48, 0x8b, 0x91, 0x40, 0x05, 0x00, 0x00, 0x48, 0x8b, 0xe9, 0xb9, 0xff, 0xff, 0x03, 0x00, 0x39, 0x0a, 0x0f, 0x42, 0x0a, 0x85, 0xc9},
     0x94d3968},
};

struct NaniteTable {
  struct Entry { uint64_t res; uint32_t id, base; uint64_t more; };
  static_assert(sizeof(Entry) == 24, "the game's resource table entry");
  std::vector<Entry> entries;
  std::unordered_map<uint32_t, int64_t> pages;
  bool ok = false;
  void load() {
    entries.clear();
    pages.clear();
    uint64_t mgr = nanite_mgr(), table = 0;
    uint32_t n = 0;
    ok = peek_mem(mgr + 0x10, &table) && peek_mem(mgr + 0x18, &n) && n <= 0x20000;
    if (!ok || !n) return;
    entries.resize(n);
    vm_size_t got = 0;
    ok = vm_read_overwrite(mach_task_self(), (vm_address_t)table, n * sizeof(Entry), (vm_address_t)entries.data(), &got) ==
             KERN_SUCCESS && got == n * sizeof(Entry);
  }

  int64_t page_count(uint32_t id) {
    if (!ok) return -2;
    uint32_t slot = id & 0x1ffff;
    if (slot >= entries.size()) return -1;
    const Entry &e = entries[slot];
    if (e.id != id || !e.res) return -1;
    auto it = pages.find(id);
    if (it != pages.end()) return it->second;
    uint32_t n = 0;
    int64_t r = peek_mem(e.res + 0x70, &n) ? (int64_t)n : -2;
    pages[id] = r;
    return r;
  }
};
NaniteTable &nanite_table = *new NaniteTable;
int64_t nanite_pages(uint32_t id) { return nanite_table.page_count(id); }

}

uint64_t nanite_mgr() {

  static std::atomic<uint64_t> found{0};
  static std::atomic<int> tries{0};
  static std::atomic<double> last{0};
  uint64_t f = found.load(std::memory_order_relaxed);
  if (f) return f;
  if (tries.load(std::memory_order_relaxed) > 600) return 0;
  double now = CACurrentMediaTime();
  if (now - last.load() < 0.5) return 0;
  last = now;
  int t = tries++;
  uint64_t a = [t]() -> uint64_t {
    if (const char *e = getenv("D3D12MTL_NANITE_MGR")) return (uint64_t)strtoull(e, nullptr, 16);
    if (const char *e = getenv("D3D12MTL_NANITE_FIX"); e && e[0] == '0') return (uint64_t)0;
    const uint64_t base = g_exe_base.load();
    if (!base) return (uint64_t)0;
    for (const NaniteProfile &p : kNaniteProfiles) {
      uint8_t got[sizeof(p.bytes)] = {};
      vm_size_t n = 0;
      kern_return_t kr = vm_read_overwrite(mach_task_self(), (vm_address_t)(base + p.code), sizeof(got), (vm_address_t)got, &n);
      if (kr != KERN_SUCCESS || n != sizeof(got) || memcmp(got, p.bytes, sizeof(got))) {
        if (kr == KERN_SUCCESS && got[0] == p.bytes[0] && got[1] == p.bytes[1])
          if (t < 3) BERR("Nanite request filter: %s's code at %#llx differs (another build?): left off", p.game, (unsigned long long)(base + p.code));
        continue;
      }
      BLOG("Nanite request filter on for %s (executable at %#llx): out-of-range page requests are dropped before the game "
           "reads them", p.game, (unsigned long long)base);
      return base + p.mgr;
    }
    return (uint64_t)0;
  }();
  if (a) found = a;
  else if (t == 0 && !getenv("D3D12MTL_NANITE_MGR")) {
    uint8_t got[4] = {};
    vm_size_t n = 0;
    kern_return_t kr = vm_read_overwrite(mach_task_self(), (vm_address_t)(g_exe_base.load() + kNaniteProfiles[0].code), 4,
                                         (vm_address_t)got, &n);
    BLOG("Nanite request filter: no known game yet (executable at %#llx; read %d: %02x %02x %02x %02x)",
         (unsigned long long)g_exe_base.load(), kr, got[0], got[1], got[2], got[3]);
  }
  return a;
}

bool nanite_check() { return nanite_check_mode() != 0 || nanite_mgr() != 0; }

void nanite_note_copy(Queue *q, id<MTLBuffer> dst, uint64_t offset, uint64_t size) {
  if (dst.storageMode != MTLStorageModeShared || size < 65536 || size % 12) return;
  std::lock_guard<std::mutex> g(nanite_lock);
  if (nanite_copies.size() < 256)
    nanite_copies.push_back({q, q->submits + 1, nanite_check_mode() == 3 ? nil : dst, (const uint8_t *)dst.contents, offset, size});
}

bool nanite_pending(Queue *q) {
  std::lock_guard<std::mutex> g(nanite_lock);
  for (const NaniteCopy &c : nanite_copies)
    if (c.q == q && c.submit <= q->submits) return true;
  return false;
}

void nanite_scan_done() {
  std::lock_guard<std::mutex> g(nanite_lock);
  static uint64_t scans, bad_total, defused_total;
  for (size_t i = 0; i < nanite_copies.size();) {
    NaniteCopy &c = nanite_copies[i];
    if (c.q->timeline.signaledValue < c.submit) { i++; continue; }
    if (nanite_mgr()) nanite_table.load();
    const uint32_t *w = (const uint32_t *)(c.contents + c.offset);
    uint32_t count = nanite_check_mode() == 2 ? 0 : std::min<uint32_t>(w[0], (uint32_t)(c.size / 12) - 1);
    uint32_t bad = 0, zero_pages = 0, stale = 0, same = 0;

    static std::map<const void *, std::vector<uint32_t>> &prev = *new std::map<const void *, std::vector<uint32_t>>;
    std::vector<uint32_t> &pv = prev[c.contents + c.offset];
    for (uint32_t k = 0; k < count; k++) {
      const uint32_t *e = w + 3 + k * 3;
      if (e[0] == 0xffffffffu) continue;
      uint32_t page = e[1] >> 3, num = e[1] & 7;
      if (num == 0) zero_pages++;
      if (pv.size() >= (size_t)(k + 2) * 3 && !memcmp(&pv[(k + 1) * 3], e, 12)) same++;
      int64_t pages = nanite_mgr() ? nanite_pages(e[0]) : -3;
      if (pages == -1) stale++;
      if (page > (1u << 16) || (pages >= 0 && page + std::max(num, 1u) > pages)) {
        if (bad_total + bad < 40) {
          const uint32_t *p = k ? e - 3 : e;
          BERR("nanite check: submit %llu buffer %p+%llu count %u: request %u = {id %#x, page %u, pages %u, prio %#x} "
               "for a resource of %lld pages; "
               "previous {%#x %#x %#x}; header {%#x %#x %#x}",
               (unsigned long long)c.submit, (__bridge void *)c.buf, (unsigned long long)c.offset, w[0], k, e[0], page, num, e[2], (long long)pages,
               p[0], p[1], p[2], w[0], w[1], w[2]);
        }

        for (uint32_t j = 0; j < count && bad_total + bad < 40; j++) {
          const uint32_t *f = w + 3 + j * 3;
          if (j != k && f[1] == e[1])
            BERR("nanite check:   same page field in request %u: {id %#x, prio %#x}, resource of %lld pages", j, f[0], f[2],
                 nanite_mgr() ? (long long)nanite_pages(f[0]) : -3ll);
        }
        bad++;

        if (pages >= 0) const_cast<uint32_t *>(e)[0] = 0xffffffffu, defused_total++;
      }
    }
    pv.assign(w, w + 3 * (size_t)(count + 1));
    bad_total += bad;
    if (++scans % 500 == 1 || bad)
      BLOG("nanite check: %llu scans, last: %u requests, %u implausible, %u with no pages, %u for unknown resources, %u unchanged "
           "slots (size %llu)", (unsigned long long)scans, count, bad, zero_pages, stale, same, (unsigned long long)c.size);
    nanite_copies.erase(nanite_copies.begin() + (long)i);
  }
}

}
