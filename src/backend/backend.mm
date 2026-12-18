#include "backend.hpp"
#include "diag_capture.hpp"
#include "ps_rootconst_spec.hpp"
#include "memory_keeper.hpp"
#include "pso_batch_promote.hpp"
#include "pso_qos.hpp"
#include "gpu_guard.hpp"
#include "dead_draw_elide.hpp"
#include "rt_pool.hpp"
#include "vblank_sync.hpp"
#import <IOKit/IOKitLib.h>
#include "dxr_pipeline.hpp"
#include "depth_bounds.hpp"
#include "dsv_ro_state.hpp"
#include "depth_copy.hpp"
#include "rgb32_copy.hpp"
#include "resolve_compute.hpp"
#include "pred_ops.hpp"
#include "ia_index_emu.hpp"
#include "ia_strip_expand.hpp"
#include "so_runtime.hpp"
#include "pstat_runtime.hpp"
#include "pso_format_variants.hpp"
#include "clear_color_quant.hpp"
#include "blit_ts_sync.hpp"
#include "min_lod_shadow.hpp"
#include "bc_cast_shadow.hpp"
#include "bc_snorm_shadow.hpp"
#include "vb_bounds.hpp"
#include "desc_sidecar_bk.hpp"
#include "atomic64_locks.hpp"
#include "sampler_feedback.hpp"
#include "vrs_tier2.hpp"
#include "depth_bias_emu.hpp"
#include "viewport_reach.hpp"
#include "msaa_sample_pos.hpp"
#include "tir_forced_samples.hpp"
#include "tess_ref.hpp"
#include "shared_sync.hpp"
#import <QuartzCore/QuartzCore.h>
#import <MetalFX/MetalFX.h>
#include "../common/formats.hpp"
#include "../common/stages.hpp"
#include "../common/flight_recorder.h"
#include "../common/metal4_safety.h"
#import <objc/runtime.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <cmath>
#include <vector>
#include <string>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <malloc/malloc.h>
#include <CommonCrypto/CommonDigest.h>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <cstring>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/task_policy.h>
#include <mach/thread_policy.h>
#include <atomic>
#include <dlfcn.h>
#include <signal.h>
#include <sys/ucontext.h>

using namespace d3d12mtl::backend;

@interface TesseraSharedCompilerBox : NSObject {
@public
  id<MTL4Compiler> compiler;
  std::shared_ptr<d3d12mtl::backend::PsoArchiveState> archive_state;
}
@end
@implementation TesseraSharedCompilerBox
@end

#define D3DMTL_CHECK_FMT(name, value) static_assert(value == MTLPixelFormat##name, #name);
D3DMTL_PIXEL_FORMATS(D3DMTL_CHECK_FMT)
#undef D3DMTL_CHECK_FMT

namespace s = d3d12mtl::mtlstage;
static_assert(s::Vertex == MTLStageVertex && s::Fragment == MTLStageFragment && s::Tile == MTLStageTile);
static_assert(s::Object == MTLStageObject && s::Mesh == MTLStageMesh && s::ResourceState == MTLStageResourceState);
static_assert(s::Dispatch == MTLStageDispatch && s::Blit == MTLStageBlit);
static_assert(s::AccelerationStructure == MTLStageAccelerationStructure && s::MachineLearning == MTLStageMachineLearning);
static_assert(s::All == (uint64_t)MTLStageAll);
static_assert(s::VisibilityNone == MTL4VisibilityOptionNone && s::VisibilityDevice == MTL4VisibilityOptionDevice);
static_assert(s::VisibilityResourceAlias == MTL4VisibilityOptionResourceAlias);

static_assert(MTLCullModeNone == 0 && MTLCullModeFront == 1 && MTLCullModeBack == 2);
static_assert(MTLWindingClockwise == 0 && MTLWindingCounterClockwise == 1);
static_assert(MTLTriangleFillModeFill == 0 && MTLTriangleFillModeLines == 1);
static_assert(MTLDepthClipModeClip == 0 && MTLDepthClipModeClamp == 1);
static_assert(MTLPrimitiveTypePoint == 0 && MTLPrimitiveTypeLine == 1 && MTLPrimitiveTypeLineStrip == 2 &&
              MTLPrimitiveTypeTriangle == 3 && MTLPrimitiveTypeTriangleStrip == 4);
static_assert(MTLPrimitiveTopologyClassUnspecified == 0 && MTLPrimitiveTopologyClassPoint == 1 &&
              MTLPrimitiveTopologyClassLine == 2 && MTLPrimitiveTopologyClassTriangle == 3);

static_assert(sizeof(d3dmtl_cmd_header) == 8);
static_assert(sizeof(d3dmtl_cmd_barrier) % 8 == 0 && sizeof(d3dmtl_cmd_clear_rtv) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_copy_buffer) % 8 == 0 && sizeof(d3dmtl_cmd_copy_tex_buf) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_copy_tex_tex) % 8 == 0 && sizeof(d3dmtl_cmd_set_pso) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_set_render_targets) % 8 == 0 && sizeof(d3dmtl_cmd_set_viewports) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_set_scissors) % 8 == 0 && sizeof(d3dmtl_cmd_set_root_args) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_draw) % 8 == 0 && sizeof(d3dmtl_cmd_dispatch) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_set_index_buffer) % 8 == 0 && sizeof(d3dmtl_cmd_set_vertex_buffers) % 8 == 0 &&
              sizeof(d3dmtl_cmd_set_so_targets) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_draw_indexed) % 8 == 0 && sizeof(d3dmtl_cmd_set_blend_factor) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_set_stencil_ref) % 8 == 0 && sizeof(d3dmtl_cmd_clear_dsv) % 8 == 0);
static_assert(sizeof(d3dmtl_cmd_execute_indirect) % 8 == 0 && sizeof(d3dmtl_cmd_fill_u64) % 8 == 0);
static_assert(sizeof(MTLDrawPrimitivesIndirectArguments) == 16 && sizeof(MTLDrawIndexedPrimitivesIndirectArguments) == 20 &&
              sizeof(MTLDispatchThreadgroupsIndirectArguments) == 12);
static_assert(sizeof(d3dmtl_cmd_set_descriptor_heaps) % 8 == 0 && sizeof(d3dmtl_cmd_set_compute_pso) % 8 == 0);
static_assert(sizeof(d3dmtl_descriptor) == D3DMTL_DESCRIPTOR_SIZE);
static_assert(MTLCompareFunctionNever == 0 && MTLCompareFunctionAlways == 7);
namespace vx = d3d12mtl::mtlvtx;
static_assert(vx::UChar4 == MTLVertexFormatUChar4 && vx::UChar2Normalized == MTLVertexFormatUChar2Normalized);
static_assert(vx::UChar4Normalized == MTLVertexFormatUChar4Normalized && vx::UShort2Normalized == MTLVertexFormatUShort2Normalized);
static_assert(vx::UShort4Normalized == MTLVertexFormatUShort4Normalized && vx::Short2Normalized == MTLVertexFormatShort2Normalized);
static_assert(vx::Short4Normalized == MTLVertexFormatShort4Normalized && vx::Half2 == MTLVertexFormatHalf2);
static_assert(vx::Half4 == MTLVertexFormatHalf4 && vx::Float == MTLVertexFormatFloat && vx::Float2 == MTLVertexFormatFloat2);
static_assert(vx::Float3 == MTLVertexFormatFloat3 && vx::Float4 == MTLVertexFormatFloat4 && vx::Int == MTLVertexFormatInt);
static_assert(vx::Int2 == MTLVertexFormatInt2 && vx::Int3 == MTLVertexFormatInt3 && vx::Int4 == MTLVertexFormatInt4);
static_assert(vx::UInt == MTLVertexFormatUInt && vx::UInt2 == MTLVertexFormatUInt2 && vx::UInt3 == MTLVertexFormatUInt3);
static_assert(vx::UInt4 == MTLVertexFormatUInt4 && vx::UInt1010102Normalized == MTLVertexFormatUInt1010102Normalized);
static_assert(vx::UChar4Normalized_BGRA == MTLVertexFormatUChar4Normalized_BGRA && vx::Half == MTLVertexFormatHalf);
static_assert(vx::FloatRG11B10 == MTLVertexFormatFloatRG11B10);
static_assert(vx::UChar2 == MTLVertexFormatUChar2 && vx::Char2 == MTLVertexFormatChar2 && vx::Char4 == MTLVertexFormatChar4);
static_assert(vx::Char2Normalized == MTLVertexFormatChar2Normalized && vx::Char4Normalized == MTLVertexFormatChar4Normalized);
static_assert(vx::UShort2 == MTLVertexFormatUShort2 && vx::UShort4 == MTLVertexFormatUShort4 && vx::Short2 == MTLVertexFormatShort2);
static_assert(vx::Short4 == MTLVertexFormatShort4 && vx::UChar == MTLVertexFormatUChar && vx::Char == MTLVertexFormatChar);
static_assert(vx::UCharNormalized == MTLVertexFormatUCharNormalized && vx::CharNormalized == MTLVertexFormatCharNormalized);
static_assert(vx::UShort == MTLVertexFormatUShort && vx::Short == MTLVertexFormatShort);
static_assert(vx::UShortNormalized == MTLVertexFormatUShortNormalized && vx::ShortNormalized == MTLVertexFormatShortNormalized);
static_assert(MTLIndexTypeUInt16 == 0 && MTLIndexTypeUInt32 == 1);
namespace tx = d3d12mtl::mtltex;
static_assert(tx::Type1D == MTLTextureType1D && tx::Type1DArray == MTLTextureType1DArray && tx::Type2D == MTLTextureType2D);
static_assert(tx::Type2DArray == MTLTextureType2DArray && tx::Type2DMultisample == MTLTextureType2DMultisample);
static_assert(tx::TypeCube == MTLTextureTypeCube && tx::TypeCubeArray == MTLTextureTypeCubeArray && tx::Type3D == MTLTextureType3D);
static_assert(tx::Type2DMultisampleArray == MTLTextureType2DMultisampleArray);

namespace {

MTLClearColor clear_color(MTLPixelFormat f, const float c[4]) {
  return d3d12mtl::backend::make_d3d_clear_color(f, c);
}

constexpr NSUInteger kIRDescriptorHeapBindPoint = 0;
constexpr NSUInteger kIRSamplerHeapBindPoint = 1;
constexpr NSUInteger kIRArgumentBufferBindPoint = 2;
constexpr NSUInteger kIRArgumentBufferDrawArgumentsBindPoint = 4;
constexpr NSUInteger kIRArgumentBufferUniformsBindPoint = 5;
constexpr NSUInteger kIRVertexBufferBindPoint = 6;

class Uploader {
public:
  explicit Uploader(Queue *q) : q_(q) {}
  void set_done_at(uint64_t v) { done_at_ = v; }
  ~Uploader() {
    const uint64_t done = done_at_ ? done_at_ : q_->submits + 1;
    const double now = CACurrentMediaTime();
    for (id<MTLBuffer> b : used_) q_->chunks.push_back({b, done, now});
  }

  uint64_t alloc_in(uint64_t size, uint64_t align, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
    uint64_t gpu = alloc(size, align, cpu);
    if (buf) *buf = cur_;
    if (off) *off = gpu - cur_gpu_;
    return gpu;
  }

  uint64_t alloc(uint64_t size, uint64_t align, void **cpu) {
    offset_ = (offset_ + align - 1) & ~(align - 1);
    if (!cur_ || offset_ + size > cur_len_) {
      cur_ = q_->acquire_chunk(size);
      cur_cpu_ = (uint8_t *)cur_.contents;
      cur_gpu_ = cur_.gpuAddress;
      cur_len_ = cur_.length;
      used_.push_back(cur_);
      offset_ = 0;
    }
    if (cpu) *cpu = cur_cpu_ + offset_;
    uint64_t gpu = cur_gpu_ + offset_;
    offset_ += size;
    return gpu;
  }

private:
  Queue *q_;
  id<MTLBuffer> cur_ = nil;
  uint8_t *cur_cpu_ = nullptr;
  uint64_t cur_gpu_ = 0;
  uint64_t cur_len_ = 0;
  uint64_t offset_ = 0;
  uint64_t done_at_ = 0;
  std::vector<id<MTLBuffer>> used_;
};

inline bool conformance_mode_on() {
  static const bool on = live_value("D3D12MTL_CONFORMANCE_SIDECAR", 1.0) > 0.0;
  return on;
}

std::atomic<uint32_t> g_enc_start[6];
std::atomic<uint32_t> g_late_passes;
std::atomic<uint32_t> g_late_vs_barriers;
std::atomic<uint32_t> g_lists_continued;

std::atomic<uint32_t> g_render_list_ends, g_render_merge_candidates, g_render_lists_continued, g_render_bar_merged;
std::atomic<uint32_t> g_render_kept, g_render_not_kept_uav, g_render_block_op[64];

bool list_merge() {
  static const bool on = !getenv("D3D12MTL_LIST_MERGE") || atoi(getenv("D3D12MTL_LIST_MERGE")) != 0;
  return on;
}

bool render_list_merge() {
  static const bool on = list_merge() && !(getenv("D3D12MTL_LIST_MERGE") && atoi(getenv("D3D12MTL_LIST_MERGE")) == 2);
  return on;
}

std::atomic<uint32_t> g_att_stored, g_att_store_then_clear, g_att_store_then_clear_later;
bool profile_on();

struct SubmitSummary {
  uint32_t draws = 0, dispatches = 0, indirect = 0;
  uint32_t encoders = 0, render_encoders = 0, barriers = 0, ei_commands = 0;
  uint32_t deferred_clears = 0;
  std::vector<const Pipeline *> psos;
  void use(const Pipeline *p) {
    if (!p || psos.size() >= 64) return;
    if (!psos.empty() && psos.back() == p) return;
    if (std::find(psos.begin(), psos.end(), p) == psos.end()) psos.push_back(p);
  }
  std::string str() const {
    std::string s = std::to_string(draws) + " draws, " + std::to_string(dispatches) + " dispatches, " +
                    std::to_string(indirect) + " indirect; PSOs";
    for (const Pipeline *p : psos) s += " #" + std::to_string(p->id) + " " + p->name;
    return s;
  }
};

bool sync_all();
std::atomic<uint32_t> g_pass_end_by[64];

std::atomic<uint32_t> g_clear_why[64], g_clears_batched, g_rect_clears_in_pass;

std::atomic<uint32_t> g_pass_barrier_kept, g_pass_barrier_target, g_pass_barrier_uav;

static bool pass_barrier_keep() { return live_value("D3D12MTL_PASS_BARRIER_KEEP", 1) != 0; }

bool skipped(const Pipeline *p) {
  static const char *env0 = getenv("D3D12MTL_SKIP");
  static const char *file = getenv("D3D12MTL_SKIP_FILE");
  if ((!env0 && !file) || !p) return false;
  std::string live;
  if (file) {
    static std::mutex m;
    static std::string &cur = *new std::string;
    static double next = 0;
    std::lock_guard<std::mutex> g(m);
    double now = CACurrentMediaTime();
    if (now >= next) {
      next = now + 0.5;
      std::string v;
      if (FILE *f = fopen(file, "r")) {
        char buf[1024];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        v.assign(buf, n);
        while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
      }
      if (v != cur) BLOG("skip list: \"%s\"", v.c_str());
      cur = v;
    }
    live = cur;
  }
  if (env0) live = live.empty() ? std::string(env0) : std::string(env0) + "|" + live;
  if (live.empty()) return false;
  const char *env = live.c_str();
  for (const char *q = env; *q;) {
    const char *e = strchr(q, '|');
    std::string tok(q, e ? (size_t)(e - q) : strlen(q));

    if (!tok.empty() && (tok[0] == '=' ? p->name == tok.substr(1)
                         : tok[0] == '#' ? tok.substr(1) == std::to_string(p->id)
                                         : p->name.find(tok) != std::string::npos)) return true;
    if (!e) break;
    q = e + 1;
  }
  return false;
}
id<MTLComputePipelineState> probe_pipeline(Device *d);

id<MTLRenderPipelineState> clear_pipeline(Device *d, MTLPixelFormat format, NSUInteger samples);
id<MTLRenderPipelineState> dsv_clear_pipeline(Device *d, NSUInteger samples);
id<MTLDepthStencilState> dsv_clear_state(Device *d, uint32_t flags);
id<MTLRasterizationRateMap> vrs_rate_map(Device *d, uint32_t w, uint32_t h, uint8_t rx, uint8_t ry);
id<MTLRenderPipelineState> clear_pipeline_in_pass(Device *d, const MTLPixelFormat *fmts, uint32_t index, NSUInteger samples);
id<MTLComputePipelineState> clear_uav_cs_pipeline(Device *d, int type_idx, int elem_idx);

std::atomic<uint64_t> g_cmp_bar_skipped{0}, g_cmp_bar_scoped{0};
std::atomic<uint64_t> g_q_bar_all{0}, g_q_bar_frag{0}, g_q_bar_scoped{0};
std::atomic<uint64_t> g_stage_bar_overlap{0}, g_stage_bar_frag{0}, g_frag_uav_overlap{0};
std::atomic<uint64_t> g_ei_rej_disp{0}, g_ei_rej_cnt{0}, g_ei_rej_patch{0}, g_ei_rej_mesh{0}, g_ei_rej_pred{0}, g_ei_rej_align{0};
std::atomic<uint64_t> g_clear_uav_cs{0}, g_fill_u64_fast{0};
std::atomic<uint64_t> g_ei_fused{0}, g_tbdr_load_dc{0}, g_tbdr_store_dc{0}, g_copy_buf_hoisted{0}, g_rt_remapped{0};
std::atomic<uint64_t> g_waits_skipped{0}, g_waits_self_skipped{0}, g_cb_batches{0}, g_cb_batched_cbs{0};

std::atomic<uint64_t> g_ei_unhoisted{0};

std::atomic<uint64_t> g_enc_site[12];
const char *const kEncSiteName[12] = {"write-immediate", "clear by pass", "resolve", "clear RTV", "clear DSV", "render pass",
                                      "hoisted EI pre-pass", "own EI pre-pass", "compute", "MetalFX", "interpolate", "peek"};
std::atomic<uint64_t> g_fill_n{0}, g_fill_bytes{0}, g_fill_cpu{0};
std::atomic<uint64_t> g_queries{0}, g_query_splits{0}, g_query_resolves{0};
std::mutex g_dl_lock;
std::map<std::string, uint64_t> g_dl, g_rc;
std::atomic<uint32_t> g_rc_next_binds;
static uint32_t counter_slice_size(const char *env, uint32_t def) {
  const char *e = getenv(env);
  if (!e || !*e) return def;
  uint32_t v = (uint32_t)strtoul(e, nullptr, 10);
  if (v <= 512) return 512;
  if (v <= 1024) return 1024;
  if (v <= 2048) return 2048;
  return 4096;
}
static bool pass_profile_precise() {
  static const bool p = getenv("D3D12MTL_PASS_PROFILE_PRECISE") && getenv("D3D12MTL_PASS_PROFILE_PRECISE")[0] == '1';
  return p;
}
thread_local std::vector<uint32_t> t_ts_pending;
bool pass_profile_on(Queue *) {
  return diag_is_recording() || live_value("D3D12MTL_PASS_PROFILE", 0) != 0;
}

bool flush_queue_deferred_locked(Queue *q, bool force_all);

class Replayer {
public:
  Replayer(Queue *q, id<MTL4CommandBuffer> cb, Uploader &up, SubmitSummary *sum = nullptr)
      : sum_(sum ? sum : &own_sum_), queue_(q), cb_(cb), up_(up) {
    if (tsprof_) ts_mark("start");
    wi_pending_.swap(q->wi_carry);
  }

  const bool tsprof_ = pass_profile_on(nullptr);
  std::string ts_what_;
  uint64_t ts_ops_ = 0;
  void ts_mark(const std::string &label) {
    Queue *q = queue_;
    if (q->ts_failed) return;
    if (!q->ts_slice) {
      const uint32_t cap = counter_slice_size("D3D12MTL_TS_SLICE", 1024u);
      NSError *err = nil;
      q->ts_slice = q->device->counter_pool.acquire(q->device->mtl, cap, &err);
      if (!q->ts_slice) {
        BERR("pass profile: no counter heap slice (%s)", err ? err.localizedDescription.UTF8String : "pool full");
        q->ts_failed = true;
        return;
      }
      q->ts_labels.assign(q->ts_slice.count, std::string());
    }
    const uint32_t i = q->ts_next++ % q->ts_slice.count;
    q->ts_labels[i] = label;
    [cb_ writeTimestampIntoHeap:q->ts_slice.heap atIndex:q->ts_slice.base + i];
    t_ts_pending.push_back(i);
  }
  void ts_mark_enc(id<MTL4ComputeCommandEncoder> enc, const std::string &label) {
    Queue *q = queue_;
    if (q->ts_failed || !q->ts_slice) { ts_mark("start"); if (!q->ts_slice) return; }
    const uint32_t i = q->ts_next++ % q->ts_slice.count;
    q->ts_labels[i] = label;
    const MTL4TimestampGranularity gran =
        pass_profile_precise() ? MTL4TimestampGranularityPrecise : MTL4TimestampGranularityRelaxed;
    [enc writeTimestampWithGranularity:gran intoHeap:q->ts_slice.heap atIndex:q->ts_slice.base + i];
    t_ts_pending.push_back(i);
  }
  const bool dispatch_prof_ = live_value("D3D12MTL_DISPATCH_PROFILE", 0) != 0;

  std::function<id<MTL4CommandBuffer>(id<MTL4CommandBuffer>)> flush;
  id<MTL4CommandBuffer> command_buffer() const { return cb_; }
  bool has_deferred_rt_end_bar() const { return deferred_rt_end_bar_; }
  double chunk_us = -1, chunk_t0 = 0;
  uint32_t chunk_encoders = 0;
  SubmitSummary own_sum_;
  SubmitSummary *sum_;
  uint32_t noattach_w_ = 0, noattach_h_ = 0;
  bool noattach_has_depth_ = false;
  id<MTLTexture> noattach_fbf_tex_ = nil;

  bool is_cpu_fill(const d3dmtl_cmd_fill_u64 *c) const {
    if (!c->count || c->stride < 8) return true;
    if (!fill_cpu_) return false;
    id<MTLBuffer> dst = borrow<id<MTLBuffer>>(c->dst);
    return dst && dst.storageMode == MTLStorageModeShared &&
           c->dst_offset + (uint64_t)c->count * c->stride <= dst.length;
  }

  static bool is_emulated_pso(const Pipeline *ps) {
    if (ps && ps->async) {
      if (Pipeline *r = ps->async->ready()) ps = r;
    }
    return ps && (ps->gs || ps->tess || ps->async || ps->gs_inst_mult > 1 || ps->vi_count > 0);
  }

  bool is_only_trailing_end_rt(const uint8_t *p, const uint8_t *end) const {
    while (p < end) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end) return false;
      switch (h->op) {
      case D3DMTL_CMD_BARRIER: {
        auto *bar = reinterpret_cast<const d3dmtl_cmd_barrier *>(h);
        if (!(bar->flags & D3DMTL_BARRIER_END_RT_ONLY)) return false;
        break;
      }
      case D3DMTL_CMD_WRITE_IMMEDIATE:
        if (!clear_batch()) return false;
        break;
      case D3DMTL_CMD_SET_PSO: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
      case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO:
      case D3DMTL_CMD_SET_RT_PSO:
      case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
      case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_SET_SHADING_RATE:
      case D3DMTL_CMD_SET_PREDICATION: case D3DMTL_CMD_QUERY:
        break;
      default:
        return false;
      }
      p += h->size;
    }
    return true;
  }

  void flush_deferred_rt_end_bar() {
    if (!deferred_rt_end_bar_) return;
    deferred_rt_end_bar_ = false;
    app_barrier_ = true;
    if (deferred_rt_end_cmd_.flags & D3DMTL_BARRIER_VS_TRANS) pending_vs_trans_ = true;
    if (profile_on() && kind_ == Kind::Render) g_pass_barrier_target++;
    end_encoder();
    pending_after_ |= (MTLStages)deferred_rt_end_cmd_.after_stages;
    pending_before_ |= (MTLStages)deferred_rt_end_cmd_.before_stages;
    pending_vis_ |= (MTL4VisibilityOptions)deferred_rt_end_cmd_.visibility;
  }

  bool list_continues_pass(const uint8_t *p, const uint8_t *end, uint32_t *out_lead_bars = nullptr) const {
    bool targets = false;
    bool cur_emulated = false;
    uint64_t begin_hash = 0;
    uint32_t lead_bars = 0;
    while (p < end) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end) return false;
      switch (h->op) {
      case D3DMTL_CMD_BARRIER: {
        auto *bar = reinterpret_cast<const d3dmtl_cmd_barrier *>(h);
        if (pass_merge_barrier_ && (bar->flags & D3DMTL_BARRIER_BEGIN_RT_ONLY)) {
          begin_hash ^= bar->rt_hash;
          lead_bars++;
          break;
        }
        g_render_block_op[D3DMTL_CMD_BARRIER]++;
        return false;
      }
      case D3DMTL_CMD_SET_RENDER_TARGETS: {
        auto *rt_cmd = reinterpret_cast<const d3dmtl_cmd_set_render_targets *>(h);
        if (!same_targets(*rt_cmd, pass_rts_) &&
            !(rt_remap_ && !noattach_w_ && !deferred_rt_end_bar_ &&
              can_remap_targets(*rt_cmd, pass_rts_, nullptr, nullptr, nullptr))) {
          g_render_block_op[63]++;
          return false;
        }
        targets = true;
        break;
      }
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) {
          g_render_block_op[D3DMTL_CMD_FILL_U64]++;
          return false;
        }
        break;
      case D3DMTL_CMD_SET_PSO:
        cur_emulated = is_emulated_pso(reinterpret_cast<const Pipeline *>((uintptr_t)reinterpret_cast<const d3dmtl_cmd_set_pso *>(h)->pso));
        break;
      case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS: case D3DMTL_CMD_SET_ROOT_ARGS:
      case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS:
      case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS: case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR:
      case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS:
      case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_QUERY:
        break;
      case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: {
        auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate_image *>(h);
        if (s->texture != 0 && s->texture != gfx_.vrs_image) { g_render_block_op[D3DMTL_CMD_SET_SHADING_RATE_IMAGE]++; return false; }
        break;
      }
      case D3DMTL_CMD_NOP:
        break;
      case D3DMTL_CMD_DISCARD: {
        auto *dc = reinterpret_cast<const d3dmtl_cmd_discard *>(h);
        if (dc->texture) {
          const bool has_sub = (dc->pad & (1u << 31)) != 0;
          const uint32_t dlvl = dc->pad & 0xffu, dsl = (dc->pad >> 8) & 0x7fffu;
          bool bound = pass_rts_.dsv.texture == dc->texture &&
                       (!has_sub || (pass_rts_.dsv.level == dlvl && pass_rts_.dsv.slice == dsl));
          for (uint32_t i = 0; i < pass_rts_.num_rts && i < D3DMTL_MAX_RTS && !bound; i++)
            if (pass_rts_.rt[i].texture == dc->texture &&
                (!has_sub || (pass_rts_.rt[i].level == dlvl && pass_rts_.rt[i].slice == dsl)))
              bound = true;
          if (bound) { g_render_block_op[D3DMTL_CMD_DISCARD]++; return false; }
        }
        break;
      }
      case D3DMTL_CMD_RESOLVE_QUERIES: {
        if (!query_defer_ || ts_resolve_pending_.size() >= 512) {
          g_render_block_op[D3DMTL_CMD_RESOLVE_QUERIES]++;
          return false;
        }
        break;
      }
      case D3DMTL_CMD_WRITE_IMMEDIATE:
        if (!clear_batch()) return false;
        break;
      case D3DMTL_CMD_SET_SHADING_RATE: {
        if (live_value("D3D12MTL_VRS_VRR", 0) != 0) {
          auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
          const uint8_t rx = std::max<uint8_t>(1, s->rate_x), ry = std::max<uint8_t>(1, s->rate_y);
          if (rx != gfx_.vrs_x || ry != gfx_.vrs_y) { g_render_block_op[D3DMTL_CMD_SET_SHADING_RATE]++; return false; }
        }
        break;
      }
      case D3DMTL_CMD_SET_PREDICATION: {
        auto *pr = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
        if (pr->enabled != 0 && pr->va != 0) { g_render_block_op[D3DMTL_CMD_SET_PREDICATION]++; return false; }
        break;
      }
      case D3DMTL_CMD_EXECUTE_INDIRECT: {
        auto *ei = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
        if (ei->kind == D3DMTL_EI_DISPATCH || ei->kind == D3DMTL_EI_DISPATCH_RAYS ||
            (!can_ei_direct_at(ei, cur_emulated, false, false) && !is_hoisted_ei(ei))) {
          g_render_block_op[D3DMTL_CMD_EXECUTE_INDIRECT]++;
          return false;
        }
        if (!targets) { g_render_block_op[62]++; return false; }
        if (deferred_rt_end_bar_ ? (lead_bars == 0 || begin_hash != deferred_rt_end_cmd_.rt_hash) : (lead_bars != 0)) {
          if (deferred_rt_end_bar_) g_render_block_op[60]++;
          return false;
        }
        if (out_lead_bars) *out_lead_bars = lead_bars;
        return true;
      }
      case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH:
        if (!targets) { g_render_block_op[62]++; return false; }
        if (deferred_rt_end_bar_ ? (lead_bars == 0 || begin_hash != deferred_rt_end_cmd_.rt_hash) : (lead_bars != 0)) {
          if (deferred_rt_end_bar_) g_render_block_op[60]++;
          return false;
        }
        if (out_lead_bars) *out_lead_bars = lead_bars;
        return true;
      default:
        g_render_block_op[std::min<uint32_t>(h->op, 61)]++;
        return false;
      }
      p += h->size;
    }
    return false;
  }

  void finish(bool open_batch_flush = false) {
    finishing_open_batch_ = open_batch_flush;
    flush_deferred_rt_end_bar();
    if (vis_state_.has_pending()) flush_vis_accum(true);
    if (!rq_pending_.empty()) flush_resolves();
    flush_pstat_state();
    flush_clears(61);
    bool markers_only = wi_pending_.size() < 4096 && live_value("D3D12MTL_MARKER_CARRY", 1) != 0;
    for (size_t i = 0; i < wi_pending_.size() && markers_only; i++) markers_only = wi_pending_[i].mode != 0;
    if (!wi_pending_.empty() && (!markers_only || !open_batch_flush)) {
      if (kind_ == Kind::Render) end_encoder();
      must_barrier_ = true;
      compute();
      flush_write_immediate();
    }
    end_encoder();
  }

  void stream(const uint8_t *p, uint64_t size, bool keep_compute = false,
              const d3dmtl_stream *next_streams = nullptr, uint32_t next_stream_count = 0) {
    struct NextStreamsGuard {
      Replayer *r;
      ~NextStreamsGuard() { r->next_streams_ = nullptr; r->next_stream_count_ = 0; }
    } ns_guard{this};
    next_streams_ = next_streams;
    next_stream_count_ = next_stream_count;
    stream_keep_open_ = keep_compute;
    pred_cache_valid_ = false;

    bool cont_render = false;
    skip_leading_begin_bars_ = 0;
    if (kind_ == Kind::Render && pclears_.empty() && !pass_has_dontcare_store_) {
      uint32_t lead_bars = 0;
      cont_render = list_continues_pass(p, p + size, &lead_bars);
      if (cont_render) {
        if (deferred_rt_end_bar_) {
          deferred_rt_end_bar_ = false;
          g_render_bar_merged++;
        }
        skip_leading_begin_bars_ = lead_bars;
        g_render_lists_continued++;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) BLOG("command lists now continue a render pass across lists of one submit");
      } else {
        if (deferred_rt_end_bar_) flush_deferred_rt_end_bar();
        else end_encoder();
      }
    } else if (deferred_rt_end_bar_) {
      flush_deferred_rt_end_bar();
    }
    const d3dmtl_cmd_set_render_targets kept_rts = gfx_.rts;
    const uint8_t kept_vrs_x = gfx_.vrs_x, kept_vrs_y = gfx_.vrs_y;

    const bool cont_compute = (kind_ == Kind::Compute);
    if (cont_compute) {
      const MTLStages st = MTLStageDispatch | MTLStageBlit;
      const MTLStages kComp = st | rt_stages();
      if (!cmp_synced_queue_) {
        const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile | kComp;
        [compute_ barrierAfterQueueStages:kAll beforeStages:kComp visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
        unsynced_render_ = false;
      }
      [compute_ barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(st, st);
      cmp_synced_queue_ = true;
      sum_->barriers++;
      if (g_lists_continued++ == 0) BLOG("command lists now continue a compute encoder across lists of one submit");
    }
    const bool fenced_from_prev = std::exchange(prev_list_fenced_, false) && !sync_all();
    if (!cont_render && !cont_compute) {
      encoders_ = 0;
      pending_after_ = MTLStageAll;
      pending_before_ = MTLStageAll;
      pending_vs_trans_ = true;
      pending_vis_ = MTL4VisibilityOptionDevice;
      list_synced_render_ = fenced_from_prev;
      list_synced_compute_ = fenced_from_prev;
      unsynced_render_ = false;
      unsynced_compute_ = false;
      must_barrier_ = !fenced_from_prev;
    } else if (cont_compute) {
      if (encoders_ == 0) encoders_ = 1;
      list_synced_render_ = true;
      list_synced_compute_ = true;
      unsynced_render_ = false;
      unsynced_compute_ = true;
      must_barrier_ = false;
      pending_after_ = MTLStageDispatch | MTLStageBlit;
      pending_before_ = 0;
      pending_vs_trans_ = false;
      pending_vis_ = MTL4VisibilityOptionDevice;
    }
    gfx_ = {};
    last_use_vrs_ = false;
    last_use_db_emu_ = false;
    last_vp_reach_key_ = 0;
    cmp_ = {};
    rt_pso_ = nullptr;
    heaps_ = {};
    pclears_from_prev_list_ = !pclears_.empty();
    if (!cont_render) {
      hoisted_.clear();
      hoisted_pos_ = 0;
    }
    hoisted_c_.clear();
    hoisted_c_pos_ = 0;
    hoisted_copies_.clear();
    hoisted_copy_pos_ = 0;
    if (cont_render) {
      gfx_.rts = kept_rts;
      gfx_.vrs_x = kept_vrs_x;
      gfx_.vrs_y = kept_vrs_y;
      gfx_.rts_dirty = false;
      continuing_pass_ = true;
    }

    const uint8_t *end = p + size;
    while (p < end) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end) {
        BERR("corrupt command stream (op %u size %u)", h->op, h->size);
        break;
      }
      next_ = p + h->size;
      end_ = end;
      cur_op_ = h->op;
      if (tsprof_ && h->op < 64) ts_ops_ |= 1ull << h->op;
      dispatch(h);
      p += h->size;
      if (flush && kind_ != Kind::Render) {
        const uint32_t enc_delta = sum_->encoders - chunk_encoders;
        const bool over_enc = enc_delta >= 512u;
        const bool over_us = chunk_us >= 0 && kind_ == Kind::None && enc_delta > 0 &&
                             (CACurrentMediaTime() - chunk_t0) * 1e6 >= chunk_us;
        if (over_enc || over_us) {
          if (vis_state_.has_pending()) flush_vis_accum(true);
          end_encoder();
          cb_ = flush(cb_);
          prev_list_fenced_ = false;
          pending_after_ = pending_before_ = MTLStageAll;
          pending_vis_ = MTL4VisibilityOptionDevice;
          must_barrier_ = true;
          if (tsprof_) ts_mark("start");
          chunk_t0 = CACurrentMediaTime();
          chunk_encoders = sum_->encoders;
        }
      }
    }
    hoisted_copies_.clear();
    hoisted_copy_pos_ = 0;
    if (next_stream_count_ == 0) {
      hoisted_.clear();
      hoisted_pos_ = 0;
    }
    if (vis_state_.has_pending() && (!keep_compute || !list_merge())) flush_vis_accum(true);
    if (!rq_pending_.empty() && (!keep_compute || !list_merge())) flush_resolves();
    if (!keep_compute || !list_merge() || !cross_list_clear_) flush_clears(61);
    if (profile_on()) {
      last_list_render_ = kind_ == Kind::Render;
      if (last_list_render_) { last_list_rts_ = gfx_.rts; g_render_list_ends++; }
    }
    const bool keep = keep_compute && list_merge() &&
                      (kind_ == Kind::Compute ||
                       (kind_ == Kind::Render && render_list_merge() &&
                        (!pass_uav_ || render_list_uav_) &&
                        (gfx_.rts.num_rts || gfx_.rts.dsv.texture)));
    if (profile_on() && kind_ == Kind::Render && keep_compute) (keep ? g_render_kept : g_render_not_kept_uav)++;

    bool markers_only = wi_pending_.size() < 4096 && marker_carry_;
    for (size_t i = 0; i < wi_pending_.size() && markers_only; i++) markers_only = wi_pending_[i].mode != 0;
    if (!wi_pending_.empty() && !markers_only && (!keep || kind_ != Kind::Render)) {
      if (kind_ == Kind::Render) end_encoder();
      must_barrier_ = true;
      compute();
      flush_write_immediate();
      if (keep) { prev_list_fenced_ = false; return; }
    }
    if (!keep) {
      if (deferred_rt_end_bar_) flush_deferred_rt_end_bar();
      if (stage_barriers_ && (kind_ == Kind::Compute || kind_ == Kind::Render)) {
        const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                               MTLStageDispatch | MTLStageBlit | rt_stages();
        id<MTL4CommandEncoder> enc = kind_ == Kind::Compute ? (id<MTL4CommandEncoder>)compute_ : (id<MTL4CommandEncoder>)render_;
        [enc barrierAfterStages:kAll beforeQueueStages:kAll visibilityOptions:MTL4VisibilityOptionDevice];
        prev_list_fenced_ = (kind_ == Kind::Compute) ? (!unsynced_render_ && cmp_synced_queue_) : !unsynced_compute_;
      } else {
        prev_list_fenced_ = false;
      }
      end_encoder();
    } else {
      prev_list_fenced_ = false;
    }
  }

private:
  enum class Kind { None, Compute, Render };

  struct GfxState {
    GraphicsPipeline *pso = nullptr;
    d3dmtl_cmd_set_pso pso_cmd = {};
    d3dmtl_cmd_set_render_targets rts = {};
    d3dmtl_cmd_set_viewports vps = {};
    d3dmtl_cmd_set_scissors scs = {};
    uint64_t root_args = 0;
    uint32_t root_size = 16;
    uint32_t root_raw_size = 0;
    const uint8_t *root_args_cpu = nullptr;
    bool pso_dirty = false, rts_dirty = true, vps_dirty = true, scs_dirty = true;
    d3dmtl_cmd_set_index_buffer ib = {};
    d3dmtl_vertex_buffer vbs[D3DMTL_MAX_VERTEX_BUFFERS] = {};
    d3dmtl_so_target so_targets[D3DMTL_MAX_SO_SLOTS] = {};
    uint32_t so_written_bytes[D3DMTL_MAX_SO_SLOTS] = {};
    float blend[4] = {0, 0, 0, 0};
    uint32_t stencil_ref = 0;
    uint32_t stencil_back_ref = 0;
    float db_min = 0.0f, db_max = 1.0f;
    uint32_t view_mask = 0;
    bool dyn_dirty = true;
    uint8_t vrs_x = 1, vrs_y = 1;
    uint32_t vrs_base_rate = 0;
    uint8_t vrs_c0 = 0, vrs_c1 = 0;
    d3dmtl_handle vrs_image = 0;
    uint32_t vrs_img_w = 0, vrs_img_h = 0;
    uint64_t vrs_img_va = 0;
    uint32_t vrs_img_row = 0;
    bool vrs_img_dirty = false;
    uint64_t vrs_img_stamp = 0;
  };
  bool last_use_vrs_ = false;
  bool last_use_db_emu_ = false;
  uint64_t last_vp_reach_key_ = 0;
  MsaaPosMode pass_msaa_pos_mode_ = MsaaPosMode::Standard;
  bool tir_cov_active_ = false;
  bool tir_eval_active_ = false;
  uint32_t tir_cov_shift_ = 0;
  uint32_t tir_cov_w_ = 0;
  uint32_t tir_cov_h_ = 0;
  uint64_t tir_cov_va_ = 0;
  MsaaPosMode tir_cov_pos_ = MsaaPosMode::Standard;
  uint64_t tir_eval_cov_va_ = 0;
  uint32_t tir_eval_w_ = 0;
  bool msaa8_twopass_active_ = false;
  MsaaPosMode msaa8_twopass_pos_ = MsaaPosMode::Standard;

  template <typename Fn>
  void run_tir_wrapped(Fn &&fn) {
    if (!gfx_.pso || !gfx_.pso->tir_state || tir_cov_active_ || tir_eval_active_ || msaa8_twopass_active_) {
      fn();
      return;
    }
    if (pred_enabled_ && pred_va_) {
      fn();
      return;
    }
    const auto st = gfx_.pso->tir_state;
    if (st->sample_freq_twopass) {
      const size_t saved_hoist = hoisted_pos_;
      for (uint32_t pi = 0; pi < 2u; pi++) {
        hoisted_pos_ = saved_hoist;
        msaa8_twopass_active_ = true;
        msaa8_twopass_pos_ = (pi == 0u) ? MsaaPosMode::Standard8Lo : MsaaPosMode::Standard8Hi;
        gfx_.rts_dirty = true;
        gfx_.pso_dirty = true;
        gfx_.vps_dirty = true;
        gfx_.scs_dirty = true;
        fn();
        end_encoder();
        must_barrier_ = true;
      }
      msaa8_twopass_active_ = false;
      gfx_.rts_dirty = true;
      gfx_.pso_dirty = true;
      gfx_.vps_dirty = true;
      gfx_.scs_dirty = true;
      gfx_.dyn_dirty = true;
      return;
    }
    uint32_t tw = 0, th = 0;
    rt_size(&tw, &th);
    if (!tw || !th) noattach_size(&tw, &th);
    if (!tw || !th) return;
    id<MTLBuffer> cov = tir_ensure_cov_buffer(queue_->device, tw, th);
    if (!cov) return;
    const size_t cov_bytes = ((size_t)tw * th * 4u + 255u) & ~255ull;
    [compute() fillBuffer:cov range:NSMakeRange(0, cov_bytes) value:0];
    must_barrier_ = true;
    const uint32_t npass = (st->forced_samples == 8u) ? 2u : 1u;
    const size_t saved_hoist = hoisted_pos_;
    for (uint32_t pi = 0; pi < npass; pi++) {
      hoisted_pos_ = saved_hoist;
      tir_cov_active_ = true;
      tir_cov_shift_ = pi * 4u;
      tir_cov_w_ = tw;
      tir_cov_h_ = th;
      tir_cov_va_ = cov.gpuAddress;
      tir_cov_pos_ = (st->forced_samples == 8u)
                         ? (pi == 0u ? MsaaPosMode::Standard8Lo : MsaaPosMode::Standard8Hi)
                         : MsaaPosMode::Standard;
      gfx_.rts_dirty = true;
      gfx_.pso_dirty = true;
      gfx_.vps_dirty = true;
      gfx_.scs_dirty = true;
      fn();
      end_encoder();
      must_barrier_ = true;
    }
    tir_cov_active_ = false;
    tir_eval_active_ = true;
    tir_eval_cov_va_ = cov.gpuAddress;
    tir_eval_w_ = tw;
    gfx_.rts_dirty = true;
    if (begin_render_pass()) {
      if (must_barrier_) {
        [render_ barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll
                       visibilityOptions:MTL4VisibilityOptionDevice];
        must_barrier_ = false;
      }
      [render_ setRenderPipelineState:st->eval_pso];
      [render_ setCullMode:MTLCullModeNone];
      [render_ setFrontFacingWinding:MTLWindingClockwise];
      [render_ setTriangleFillMode:MTLTriangleFillModeFill];
      [render_ setDepthClipMode:MTLDepthClipModeClamp];
      [render_ setDepthStencilState:default_noop_depth_stencil(queue_->device->mtl)];
      [render_ setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
      MTLViewport evp = {0.0, 0.0, (double)tw, (double)th, 0.0, 1.0};
      MTLScissorRect esr = {0, 0, (NSUInteger)tw, (NSUInteger)th};
      [render_ setViewports:&evp count:1];
      [render_ setScissorRects:&esr count:1];
      bind_heaps();
      bind_sidecar_args(false, &st->eval_sc_layout);
      [render_ setArgumentTable:queue_->args atStages:MTLRenderStageFragment];
      [render_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      pass_drew_ = true;
      pass_draws_++;
    }
    tir_eval_active_ = false;
    tir_eval_cov_va_ = 0;
    tir_eval_w_ = 0;
    gfx_.pso_dirty = true;
    gfx_.vps_dirty = true;
    gfx_.scs_dirty = true;
    gfx_.dyn_dirty = true;
    bound_root_args_ = 0;
  }
  id<MTLTexture> db_mask_tex_ = nil;
  bool db_mask_valid_ = false;
  bool db_mask_bound_ = false;
  bool last_db_stencil_ = false;
  uint64_t db_mask_dsv_ = 0;
  uint32_t db_mask_dsv_level_ = 0;
  uint32_t db_mask_dsv_slice_ = 0;
  float db_mask_min_ = 0.0f, db_mask_max_ = 1.0f;
  uint64_t pred_va_ = 0;
  uint32_t pred_op_ = 0;
  bool pred_enabled_ = false;
  uint64_t so_stat_va_[4] = {};
  struct ActivePstatSlot {
    id<MTLBuffer> buf = nil;
    uint64_t off = 0;
    uint64_t va = 0;
    uint32_t stride = 88;
    uint64_t pending[14] = {};
    bool dirty = false;
    bool needs_zero = true;
  };
  struct PstatDeferredWrite {
    id<MTLBuffer> buf = nil;
    uint64_t off = 0;
    uint64_t va = 0;
    uint32_t stride = 88;
    uint64_t delta[14] = {};
    bool overwrite = false;
  };
  std::vector<ActivePstatSlot> active_pstats_;
  std::vector<PstatDeferredWrite> pstat_deferred_;
  bool pred_cache_valid_ = false;
  uint64_t pred_cache_va_ = 0;
  uint32_t pred_cache_op_ = 0;
  uint32_t pred_cache_words_ = 0;
  uint32_t pred_cache_vals_[6] = {};
  uint64_t pred_cache_dst_ = 0;
  struct ComputeState {
    Pipeline *pso = nullptr;
    uint64_t root_args = 0;
    uint32_t root_size = 16;
    uint32_t root_raw_size = 0;
    const uint8_t *root_args_cpu = nullptr;
    bool pso_dirty = false;
  };
  uint64_t bound_res_heap_ = 0, bound_smp_heap_ = 0, bound_root_args_ = 0;
  d3dmtl_vertex_buffer bound_vbs_[kMetalVertexBufferSlots] = {};
  uint32_t vb_dirty_mask_ = ~0u;
  bool bound_high_vb_ = false;
  uint32_t pso_unbound_vb_mask_ = 0;
  VbBoundsCache vb_bounds_;
  const bool pass_merge_barrier_ = live_value("D3D12MTL_PASS_MERGE_BARRIER", 1) != 0;
  bool deferred_rt_end_bar_ = false;
  d3dmtl_cmd_barrier deferred_rt_end_cmd_ = {};
  uint32_t skip_leading_begin_bars_ = 0;
  bool stream_keep_open_ = false;
  void invalidate_args_cache() {
    bound_res_heap_ = bound_smp_heap_ = bound_root_args_ = 0;
    memset(bound_vbs_, 0xff, sizeof(bound_vbs_));
    vb_dirty_mask_ = ~0u;
    bound_high_vb_ = false;
    pso_unbound_vb_mask_ = 0;
  }
  void note_barrier_diag(const d3dmtl_cmd_barrier *c) {
    uint8_t next_kind = 3;
    bool saw_rts = false;
    bool same_rt = true;
    uint8_t first_non_bar = 0;
    for (const uint8_t *p = next_; p && p < end_;) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end_) break;
      if (!first_non_bar && h->op != D3DMTL_CMD_BARRIER) first_non_bar = (uint8_t)std::min<uint16_t>(h->op, 127);
      if (h->op == D3DMTL_CMD_SET_RENDER_TARGETS) {
        saw_rts = true;
        same_rt = same_targets(*reinterpret_cast<const d3dmtl_cmd_set_render_targets *>(h), gfx_.rts);
      } else if (h->op == D3DMTL_CMD_DRAW || h->op == D3DMTL_CMD_DRAW_INDEXED || h->op == D3DMTL_CMD_DISPATCH_MESH) {
        next_kind = (!saw_rts || same_rt) ? 0 : 1;
        break;
      } else if (h->op == D3DMTL_CMD_EXECUTE_INDIRECT) {
        auto *ei = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
        next_kind = (ei->kind == D3DMTL_EI_DISPATCH || ei->kind == D3DMTL_EI_DISPATCH_RAYS) ? 2 : ((!saw_rts || same_rt) ? 0 : 1);
        break;
      } else if (h->op == D3DMTL_CMD_CLEAR_RTV || h->op == D3DMTL_CMD_CLEAR_DSV) {
        next_kind = 1;
        break;
      } else if (h->op == D3DMTL_CMD_DISPATCH || h->op == D3DMTL_CMD_DISPATCH_RAYS || h->op == D3DMTL_CMD_COPY_BUFFER || h->op == D3DMTL_CMD_COPY_TEX_TO_BUF ||
                 h->op == D3DMTL_CMD_COPY_BUF_TO_TEX || h->op == D3DMTL_CMD_COPY_TEX_TO_TEX || h->op == D3DMTL_CMD_RESOLVE ||
                 h->op == D3DMTL_CMD_CLEAR_UAV) {
        next_kind = 2;
        break;
      }
      p += h->size;
    }
    uint32_t rw = 0, rh = 0;
    rt_size(&rw, &rh);
    const uint8_t trail_info = (next_kind == 3) ? (uint8_t)((pass_uav_ ? 0x80u : 0u) | (first_non_bar & 0x7fu)) : 0u;
    using Key = std::tuple<uint64_t, uint64_t, uint32_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t>;
    static std::mutex &m = *new std::mutex;
    static std::map<Key, uint64_t> &hist = *new std::map<Key, uint64_t>;
    static std::map<Key, std::string> &pso_names = *new std::map<Key, std::string>;
    static double t0 = 0.0;
    std::lock_guard<std::mutex> g(m);
    const double now = CACurrentMediaTime();
    if (t0 == 0.0) t0 = now;
    const Key key{c->after_stages, c->before_stages, c->flags, next_kind, trail_info, rw, rh, gfx_.rts.num_rts,
                  (uint8_t)(gfx_.rts.dsv.texture != 0)};
    hist[key]++;
    if (!pso_names.count(key)) pso_names[key] = gfx_.pso ? gfx_.pso->name.substr(0, 32) : "-";
    if (now - t0 >= 5.0) {
      std::vector<std::pair<uint64_t, Key>> v;
      v.reserve(hist.size());
      uint64_t total = 0;
      for (auto &e : hist) { v.push_back({e.second, e.first}); total += e.second; }
      std::sort(v.rbegin(), v.rend());
      static const char *kKind[] = {"same_rt", "diff_rt", "cmp_copy", "list_end"};
      std::string out;
      for (size_t i = 0; i < v.size() && i < 15; i++) {
        auto &[af, bf, fl, nk, tr, w, h, nrt, dsv] = v[i].second;
        const char *pn = pso_names.count(v[i].second) ? pso_names[v[i].second].c_str() : "-";
        char b[288];
        if (nk == 3) {
          snprintf(b, sizeof(b), "\n  %6llu  next=%-8s  %ux%u rts=%u dsv=%u  flags=%#x uav=%u trail=%u after=%#llx before=%#llx pso=%s",
                   (unsigned long long)v[i].first, kKind[nk & 3], w, h, nrt, (unsigned)dsv,
                   fl, (unsigned)(tr >> 7), (unsigned)(tr & 0x7fu), (unsigned long long)af, (unsigned long long)bf, pn);
        } else {
          snprintf(b, sizeof(b), "\n  %6llu  next=%-8s  %ux%u rts=%u dsv=%u  flags=%#x after=%#llx before=%#llx pso=%s",
                   (unsigned long long)v[i].first, kKind[nk & 3], w, h, nrt, (unsigned)dsv,
                   fl, (unsigned long long)af, (unsigned long long)bf, pn);
        }
        out += b;
      }
      BLOG("barrier diag (ended a target, %llu in %.1fs):%s", (unsigned long long)total, now - t0, out.c_str());
      hist.clear();
      pso_names.clear();
      t0 = now;
    }
  }

  static bool keeps_clear_uav_pending(uint16_t op) {
    switch (op) {
    case D3DMTL_CMD_CLEAR_UAV: case D3DMTL_CMD_BARRIER:
    case D3DMTL_CMD_SET_PSO: case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
    case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO:
    case D3DMTL_CMD_SET_RT_PSO:
    case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
    case D3DMTL_CMD_DISCARD: case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: case D3DMTL_CMD_SET_PREDICATION:
      return true;
    default:
      return false;
    }
  }

  void note_cmp_stage(MTLStages st) {
    cmp_dirty_disp_ |= st;
    cmp_dirty_blit_ |= st;
    cmp_dirty_rt_ |= st;
  }

  void note_cmp_barrier(MTLStages after, MTLStages before) {
    if (before & MTLStageDispatch) cmp_dirty_disp_ &= ~after;
    if (before & MTLStageBlit) {
      cmp_dirty_blit_ &= ~after;
      cmp_uav_needs_blit_sync_ &= ~after;
    }
    if (before & rt_stages()) cmp_dirty_rt_ &= ~after;
    if ((after & MTLStageBlit) && (before & MTLStageDispatch)) cmp_had_blit_clear_ = false;
  }

  static bool keeps_resolve_pending_in_compute(uint16_t op) {
    switch (op) {
    case D3DMTL_CMD_RESOLVE_QUERIES:
    case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_RT_PSO:
    case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_PSO:
    case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
    case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK:
    case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: case D3DMTL_CMD_SET_PREDICATION:
      return true;
    default: return false;
    }
  }

  void dispatch(const d3dmtl_cmd_header *h) {
    if (clear_uav_pending_ && (cmp_barrier_scope_ ? !keeps_clear_uav_pending(h->op) : h->op != D3DMTL_CMD_CLEAR_UAV))
      flush_clear_uav_barrier();
    if (!rq_pending_.empty()) {
      if (kind_ == Kind::Compute && !keeps_resolve_pending_in_compute(h->op)) {
        flush_resolves();
      } else if (pred_enabled_ && (h->op == D3DMTL_CMD_DRAW || h->op == D3DMTL_CMD_DRAW_INDEXED ||
                                   h->op == D3DMTL_CMD_DISPATCH_MESH || h->op == D3DMTL_CMD_EXECUTE_INDIRECT)) {
        flush_resolves();
      }
    }
    switch (h->op) {
    case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH: case D3DMTL_CMD_DISPATCH_RAYS: case D3DMTL_CMD_EXECUTE_INDIRECT: case D3DMTL_CMD_DISPATCH_MESH:
    case D3DMTL_CMD_COPY_BUFFER: case D3DMTL_CMD_COPY_TEX_TO_BUF: case D3DMTL_CMD_COPY_BUF_TO_TEX:
    case D3DMTL_CMD_COPY_TEX_TO_TEX: case D3DMTL_CMD_RESOLVE: case D3DMTL_CMD_RESOLVE_FEEDBACK: work_stamp_++; ts_work_seq_++; break;
    case D3DMTL_CMD_CLEAR_UAV: case D3DMTL_CMD_BUILD_AS: case D3DMTL_CMD_COPY_AS:
    case D3DMTL_CMD_EMIT_AS_POSTBUILD: case D3DMTL_CMD_METALFX_UPSCALE: case D3DMTL_CMD_METALFX_DENOISE:
    case D3DMTL_CMD_RESOLVE_QUERIES: case D3DMTL_CMD_WRITE_IMMEDIATE: ts_work_seq_++; break;
    case D3DMTL_CMD_CLEAR_RTV: case D3DMTL_CMD_CLEAR_DSV:
      ts_work_seq_++;
      if (profile_on() && !stored_.empty()) {
        void *t = h->op == D3DMTL_CMD_CLEAR_RTV ? (void *)(uintptr_t)reinterpret_cast<const d3dmtl_cmd_clear_rtv *>(h)->texture
                                                : (void *)(uintptr_t)reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(h)->dsv.texture;
        auto it = stored_.find(t);
        if (it != stored_.end()) {
          (it->second == work_stamp_ ? g_att_store_then_clear : g_att_store_then_clear_later)++;
          stored_.erase(it);
        }
      }
      break;
    default: break;
    }
    if (!pclears_.empty() && !keeps_pending_clears(h)) flush_clears();
    switch (h->op) {
    case D3DMTL_CMD_BARRIER: {
      pred_cache_valid_ = false;
      auto *c = reinterpret_cast<const d3dmtl_cmd_barrier *>(h);
      if ((c->flags & D3DMTL_BARRIER_BC_UAV) || live_value("D3D12MTL_CONFORMANCE_SIDECAR", 1.0) > 0.0)
        sync_bc_cast_shadows_out(nil);
      if (smart_clear_flush_ && !pclears_.empty() &&
          (pclears_from_prev_list_ || (c->flags & D3DMTL_BARRIER_CLEARED_TEX))) {
        flush_clears(D3DMTL_CMD_BARRIER);
      }
      if (skip_leading_begin_bars_ > 0 && (c->flags & D3DMTL_BARRIER_BEGIN_RT_ONLY)) {
        skip_leading_begin_bars_--;
        break;
      }
      if (!rq_pending_.empty() && (c->flags & D3DMTL_BARRIER_BUFFER)) flush_resolves( kind_ == Kind::Compute);
      if (kind_ == Kind::Render && !pass_uav_ && !pass_dropped_rt_ && !unsynced_compute_ && pass_merge_barrier_ && render_list_merge() &&
          stream_keep_open_ && (c->flags & D3DMTL_BARRIER_END_RT_ONLY) && is_only_trailing_end_rt(next_, end_)) {
        if (!deferred_rt_end_bar_) {
          deferred_rt_end_bar_ = true;
          deferred_rt_end_cmd_ = *c;
        } else {
          deferred_rt_end_cmd_.after_stages |= c->after_stages;
          deferred_rt_end_cmd_.before_stages |= c->before_stages;
          deferred_rt_end_cmd_.visibility |= c->visibility;
          deferred_rt_end_cmd_.flags |= c->flags;
          deferred_rt_end_cmd_.rt_hash ^= c->rt_hash;
        }
        break;
      }
      if (deferred_rt_end_bar_) flush_deferred_rt_end_bar();
      app_barrier_ = true;
      if (c->flags & D3DMTL_BARRIER_VS_TRANS) pending_vs_trans_ = true;

      if (kind_ == Kind::Compute) {
        static const bool heap_alias_on = !getenv("D3D12MTL_HEAP_ALIAS") || getenv("D3D12MTL_HEAP_ALIAS")[0] != '0';
        const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
        const MTL4VisibilityOptions raw_vis = heap_alias_on
            ? (MTL4VisibilityOptions)c->visibility
            : ((MTL4VisibilityOptions)c->visibility & ~MTL4VisibilityOptionResourceAlias);
        const bool is_alias = (raw_vis & MTL4VisibilityOptionResourceAlias) != 0;
        const bool alias_hits_cmp = is_alias && (((MTLStages)c->before_stages & kComp) != 0);
        const MTL4VisibilityOptions vis = raw_vis | MTL4VisibilityOptionDevice;
        const MTLStages q_bb = (cmp_barrier_scope_ && !alias_hits_cmp) ? ((MTLStages)c->before_stages & kComp) : kComp;

        if ((!cmp_synced_queue_ && ((MTLStages)c->after_stages & ~kComp) && q_bb) ||
            (alias_hits_cmp && (!cmp_synced_queue_ || ((MTLStages)c->after_stages & ~kComp)))) {
          const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile | kComp;
          [compute_ barrierAfterQueueStages:kAll beforeStages:q_bb visibilityOptions:vis];
          sum_->barriers++;
          if ((q_bb & (MTLStageDispatch | MTLStageBlit)) == (MTLStageDispatch | MTLStageBlit)) {
            cmp_synced_queue_ = true;
            unsynced_render_ = false;
          }
        }
        if (!cmp_barrier_scope_ || alias_hits_cmp) {
          [compute_ barrierAfterEncoderStages:kComp beforeEncoderStages:kComp visibilityOptions:vis];
          note_cmp_barrier(kComp, kComp);
          sum_->barriers++;
          pending_after_ |= (MTLStages)c->after_stages | kComp;
          pending_before_ |= (MTLStages)c->before_stages;
          pending_vis_ |= vis;
        } else {

          MTLStages prop_after = (MTLStages)c->after_stages;
          if (cmp_had_blit_clear_ && (prop_after & MTLStageDispatch)) prop_after |= MTLStageBlit;
          pending_after_ |= prop_after;
          pending_before_ |= (MTLStages)c->before_stages;
          pending_vis_ |= vis;

          MTLStages ba = (MTLStages)c->after_stages & kComp;
          MTLStages bb = (MTLStages)c->before_stages & kComp;
          if (cmp_had_blit_clear_ && (ba & MTLStageDispatch)) ba |= MTLStageBlit;
          if (clear_uav_pending_ && (bb & MTLStageDispatch)) {

            ba |= clear_uav_stage_;
            bb |= MTLStageDispatch | MTLStageBlit;
            clear_uav_pending_ = false;
            clear_uav_last_dst_ = 0;
            clear_uav_stage_ = 0;
          }
          MTLStages actual_after = 0;
          if (bb & MTLStageDispatch) actual_after |= ba & cmp_dirty_disp_;
          if (bb & MTLStageBlit)     actual_after |= ba & cmp_dirty_blit_;
          if (bb & rt_stages())      actual_after |= ba & cmp_dirty_rt_;
          if (actual_after && bb) {
            [compute_ barrierAfterEncoderStages:actual_after beforeEncoderStages:bb visibilityOptions:vis];
            sum_->barriers++;
            g_cmp_bar_scoped++;
            note_cmp_barrier(actual_after, bb);

            if ((bb & MTLStageDispatch) && !(bb & MTLStageBlit)) cmp_uav_needs_blit_sync_ |= actual_after;
          } else {
            g_cmp_bar_skipped++;
          }
        }
      } else if (kind_ == Kind::Render && !pass_uav_ && !pass_dropped_rt_ &&
                 (!unsynced_compute_ || (keep_late_pass_ && late_pass_)) &&
                 (!(c->flags & D3DMTL_BARRIER_PASS) ||
                  ((c->flags & D3DMTL_BARRIER_UNNAMED_ALIAS) && render_targets_all_committed())) &&
                 pass_barrier_keep()) {

        if (unsynced_compute_ && !late_vs_synced_ &&
            ((MTLStages)c->before_stages & (MTLStageVertex | MTLStageObject | MTLStageMesh))) {
          if (c->flags & D3DMTL_BARRIER_VS_TRANS) {
            [render_ barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageVertex | MTLStageObject | MTLStageMesh
                           visibilityOptions:MTL4VisibilityOptionDevice];
            late_vs_synced_ = true;
            late_vs_barrier_ = false;
            unsynced_compute_ = false;
            sum_->barriers++;
            g_late_vs_barriers++;
          } else {
            late_vs_barrier_ = true;
          }
        }
        pending_after_ |= (MTLStages)c->after_stages;
        pending_before_ |= (MTLStages)c->before_stages;
        pending_vis_ |= (MTL4VisibilityOptions)c->visibility;
        if (profile_on()) g_pass_barrier_kept++;
      } else {

        if (kind_ == Kind::Render && (c->flags & D3DMTL_BARRIER_PASS) && live_value("D3D12MTL_BARRIER_DIAG", 0) != 0)
          note_barrier_diag(c);
        if (profile_on() && kind_ == Kind::Render) (c->flags & D3DMTL_BARRIER_PASS ? g_pass_barrier_target : g_pass_barrier_uav)++;
        end_encoder();
        pending_after_ |= (MTLStages)c->after_stages;
        pending_before_ |= (MTLStages)c->before_stages;
        pending_vis_ |= (MTL4VisibilityOptions)c->visibility;
      }
      break;
    }
    case D3DMTL_CMD_CLEAR_RTV: clear_rtv(reinterpret_cast<const d3dmtl_cmd_clear_rtv *>(h)); break;
    case D3DMTL_CMD_COPY_BUFFER: {
      pred_cache_valid_ = false;
      if (!active_pstats_.empty() || !pstat_deferred_.empty()) flush_pstat_state();
      if (hoisted_copy_pos_ < hoisted_copies_.size() && hoisted_copies_[hoisted_copy_pos_] == h) {
        hoisted_copy_pos_++;
        break;
      }
      if (tsprof_ && ts_what_.find("copy buffer") == std::string::npos) ts_what_ += " copy buffer";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_buffer *>(h);
      if (nanite_check()) nanite_note_copy(queue_, borrow<id<MTLBuffer>>(c->dst), c->dst_offset, c->size);
      id<MTLBuffer> csrc = borrow<id<MTLBuffer>>(c->src), cdst = borrow<id<MTLBuffer>>(c->dst);
      id<MTL4ComputeCommandEncoder> benc = compute();
      if (cmp_dirty_blit_ & MTLStageDispatch) {
        [benc barrierAfterEncoderStages:MTLStageDispatch
                    beforeEncoderStages:MTLStageBlit
                      visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageDispatch, MTLStageBlit);
      }
      sync_blit_hazard(benc, c->src, 0, c->dst);
      if (pred_enabled_ && csrc && cdst &&
          encode_pred_copy_buffer(queue_->device, queue_, benc, csrc.gpuAddress + c->src_offset,
                                  cdst.gpuAddress + c->dst_offset, c->size, pred_va_, pred_op_,
                                  ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                    return up_.alloc_in(sz, al, cpu, buf, off);
                                  })) {
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageDispatch);
      } else {
        [benc copyFromBuffer:csrc sourceOffset:c->src_offset
                    toBuffer:cdst destinationOffset:c->dst_offset size:c->size];
        note_cmp_stage(MTLStageBlit);
      }
      if (csrc && cdst) {
        Device *d = queue_->device;
        const uint64_t sva = csrc.gpuAddress + c->src_offset;
        const uint64_t dva = cdst.gpuAddress + c->dst_offset;
        std::lock_guard<std::mutex> g(d->as_lock);
        auto it = d->ser_as_by_va.find(sva);
        if (it != d->ser_as_by_va.end()) d->ser_as_by_va[dva] = it->second;
      }
      break;
    }
    case D3DMTL_CMD_COPY_TEX_TO_BUF: {
      if (tsprof_ && ts_what_.find("copy tex->buf") == std::string::npos) ts_what_ += " copy tex->buf";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_buf *>(h);
      id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
      sync_bc_cast_shadows_out(tex);
      const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
      if (plane == 0 && tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 && is_d24_depth_texture(tex)) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        if (copy_d24_tex_to_buf(queue_->device, enc, queue_->aux_args, tex, slice, c->level, c->x, c->y, c->z,
                                c->width, c->height, c->depth, borrow<id<MTLBuffer>>(c->buffer), c->buffer_offset,
                                c->bytes_per_row, c->bytes_per_image,
                                ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                  return up_.alloc_in(sz, al, cpu, buf, off);
                                })) {
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          note_cmp_stage(MTLStageBlit);
          break;
        }
      }
      if (is_rgb32_texture(tex)) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        if (copy_rgb32_tex_to_buf(queue_->device, enc, queue_->aux_args, tex, slice, c->level, c->x, c->y, c->z,
                                  c->width, c->height, c->depth, borrow<id<MTLBuffer>>(c->buffer), c->buffer_offset,
                                  c->bytes_per_row, c->bytes_per_image,
                                  ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                    return up_.alloc_in(sz, al, cpu, buf, off);
                                  })) {
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          note_cmp_stage(MTLStageBlit);
          break;
        }
      }
      if (atomic64_has_shadow(queue_->device, tex)) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        if (atomic64_copy_shadow_to_buf(queue_->device, enc, queue_->aux_args, tex, slice, c->x, c->y, c->z,
                                        c->width, c->height, c->depth, borrow<id<MTLBuffer>>(c->buffer),
                                        c->buffer_offset, c->bytes_per_row, c->bytes_per_image,
                                        ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                          return up_.alloc_in(sz, al, cpu, buf, off);
                                        })) {
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          note_cmp_stage(MTLStageBlit);
          break;
        }
      }
      MTLBlitOption opts = MTLBlitOptionNone;
      if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
        opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
      id<MTL4ComputeCommandEncoder> benc = compute();
      sync_blit_hazard(benc, c->texture, 0, c->buffer);
      if (pred_enabled_ &&
          encode_pred_copy_tex_to_buf(queue_->device, queue_, benc, c, tex, borrow<id<MTLBuffer>>(c->buffer),
                                      pred_va_, pred_op_,
                                      ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                        return up_.alloc_in(sz, al, cpu, buf, off);
                                      })) {
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageBlit);
        note_cmp_stage(MTLStageDispatch);
        break;
      }
      [benc copyFromTexture:tex sourceSlice:slice sourceLevel:c->level
               sourceOrigin:MTLOriginMake(c->x, c->y, c->z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                   toBuffer:borrow<id<MTLBuffer>>(c->buffer) destinationOffset:c->buffer_offset
         destinationBytesPerRow:c->bytes_per_row destinationBytesPerImage:c->bytes_per_image options:opts];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_COPY_BUF_TO_TEX: {
      if (tsprof_ && ts_what_.find("copy buf->tex") == std::string::npos) ts_what_ += " copy buf->tex";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_buf *>(h);
      const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
      erase_discarded(c->texture, c->level, slice);
      if (db_mask_valid_ && c->texture == db_mask_dsv_) db_mask_valid_ = false;
      id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
      if (plane == 0 && tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 && is_d24_depth_texture(tex)) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        if (copy_d24_buf_to_tex(queue_->device, enc, queue_->aux_args, borrow<id<MTLBuffer>>(c->buffer),
                                c->buffer_offset, c->bytes_per_row, c->bytes_per_image, c->width, c->height, c->depth,
                                tex, slice, c->level, c->x, c->y, c->z,
                                ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                  return up_.alloc_in(sz, al, cpu, buf, off);
                                })) {
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          note_cmp_stage(MTLStageBlit);
          break;
        }
      }
      if (is_rgb32_texture(tex)) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        if (copy_rgb32_buf_to_tex(queue_->device, enc, queue_->aux_args, borrow<id<MTLBuffer>>(c->buffer),
                                  c->buffer_offset, c->bytes_per_row, c->bytes_per_image, c->width, c->height, c->depth,
                                  tex, slice, c->level, c->x, c->y, c->z,
                                  ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                    return up_.alloc_in(sz, al, cpu, buf, off);
                                  })) {
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          note_cmp_stage(MTLStageBlit);
          break;
        }
      }
      MTLBlitOption opts = MTLBlitOptionNone;
      if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
        opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
      id<MTL4ComputeCommandEncoder> benc = compute();
      sync_blit_hazard(benc, c->buffer, 0, c->texture);
      if (pred_enabled_ &&
          encode_pred_copy_buf_to_tex(queue_->device, queue_, benc, c, borrow<id<MTLBuffer>>(c->buffer), tex,
                                      pred_va_, pred_op_,
                                      ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                        return up_.alloc_in(sz, al, cpu, buf, off);
                                      })) {
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageBlit);
        note_cmp_stage(MTLStageDispatch);
        break;
      }
      [benc copyFromBuffer:borrow<id<MTLBuffer>>(c->buffer) sourceOffset:c->buffer_offset
               sourceBytesPerRow:c->bytes_per_row sourceBytesPerImage:c->bytes_per_image
                      sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                       toTexture:tex destinationSlice:slice
                destinationLevel:c->level destinationOrigin:MTLOriginMake(c->x, c->y, c->z) options:opts];
      if (atomic64_has_shadow(queue_->device, tex)) {
        if (atomic64_copy_buf_to_shadow(queue_->device, benc, queue_->aux_args, borrow<id<MTLBuffer>>(c->buffer),
                                        c->buffer_offset, c->bytes_per_row, c->bytes_per_image, c->width, c->height,
                                        c->depth, tex, slice, c->x, c->y, c->z,
                                        ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                          return up_.alloc_in(sz, al, cpu, buf, off);
                                        })) {
          [benc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
        }
      }
      d3d12mtl::backend::min_lod_shadow_mark_dirty(queue_->device, tex);
      d3d12mtl::backend::bc_cast_shadow_mark_src_written(queue_->device, tex);
      d3d12mtl::backend::bc_snorm_shadow_mark_src_written(queue_->device, tex);
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_COPY_TEX_TO_TEX: {
      if (tsprof_ && ts_what_.find("copy tex->tex") == std::string::npos) ts_what_ += " copy tex->tex";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_tex *>(h);
      erase_discarded(c->dst, c->dst_level, c->dst_slice & 0xffffu);
      if (db_mask_valid_ && c->dst == db_mask_dsv_) db_mask_valid_ = false;
      sync_bc_cast_shadows_out(borrow<id<MTLTexture>>(c->src));
      d3d12mtl::backend::min_lod_shadow_mark_dirty(queue_->device, borrow<id<MTLTexture>>(c->dst));
      d3d12mtl::backend::bc_cast_shadow_mark_src_written(queue_->device, borrow<id<MTLTexture>>(c->dst));
      d3d12mtl::backend::bc_snorm_shadow_mark_src_written(queue_->device, borrow<id<MTLTexture>>(c->dst));
      if (copy_bc_reinterpret(c)) { note_cmp_stage(MTLStageBlit); break; }
      id<MTL4ComputeCommandEncoder> benc = compute();
      if (cmp_dirty_blit_ & MTLStageDispatch) {
        [benc barrierAfterEncoderStages:MTLStageDispatch
                    beforeEncoderStages:MTLStageBlit
                      visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageDispatch, MTLStageBlit);
      }
      sync_blit_hazard(benc, c->src, 0, c->dst);
      if (pred_enabled_ &&
          encode_pred_copy_tex_to_tex(queue_->device, queue_, benc, c, borrow<id<MTLTexture>>(c->src),
                                      borrow<id<MTLTexture>>(c->dst), pred_va_, pred_op_,
                                      ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                        return up_.alloc_in(sz, al, cpu, buf, off);
                                      })) {
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageBlit);
        note_cmp_stage(MTLStageDispatch);
        break;
      }
      [benc copyFromTexture:borrow<id<MTLTexture>>(c->src) sourceSlice:(c->src_slice & 0xffffu) sourceLevel:c->src_level
                     sourceOrigin:MTLOriginMake(c->src_x, c->src_y, c->src_z)
                       sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                        toTexture:borrow<id<MTLTexture>>(c->dst) destinationSlice:(c->dst_slice & 0xffffu)
                 destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z)];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_RESOLVE: resolve(reinterpret_cast<const d3dmtl_cmd_resolve *>(h)); break;
    case D3DMTL_CMD_RESOLVE_FEEDBACK: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_resolve_feedback *>(h);
      id<MTL4ComputeCommandEncoder> enc = compute();
      feedback_resolve(queue_->device, enc, queue_->aux_args, c,
                       ^(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                         return up_.alloc_in(sz, al, cpu, buf, off);
                       });
      note_cmp_stage(MTLStageDispatch | MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_SET_PSO: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_pso *>(h);
      GraphicsPipeline *next_pso = reinterpret_cast<GraphicsPipeline *>((uintptr_t)c->pso);

      if (next_pso && next_pso->async) next_pso = resolve_pso(next_pso, !next_pso->writes_uav);
      if (next_pso == gfx_.pso && !gfx_.pso_dirty && memcmp(&gfx_.pso_cmd, c, sizeof(*c)) == 0) break;
      gfx_.pso = next_pso;
      gfx_.pso_cmd = *c;
      gfx_.pso_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_RENDER_TARGETS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_render_targets *>(h);
      if (kind_ == Kind::Render && !gfx_.rts_dirty) {

        if (same_targets(*c, pass_rts_)) {
          gfx_.rts = *c;
          if (pass_remapped_) {
            [render_ setColorAttachmentMap:nil];
            pass_remapped_ = false;
            g_rt_remapped++;
          }
          pass_dropped_rt_ = false;
          pass_map_conflict_mask_ = 0;
          break;
        }

        uint8_t map_arr[D3DMTL_MAX_RTS] = {};
        bool dropped = false;
        uint8_t conflict_mask = 0;
        if (rt_remap_ && !noattach_w_ && can_remap_targets(*c, pass_rts_, map_arr, &dropped, &conflict_mask)) {
          gfx_.rts = *c;
          apply_color_attachment_map(map_arr);
          pass_dropped_rt_ = dropped;
          pass_map_conflict_mask_ = conflict_mask;
          g_rt_remapped++;
          break;
        }
      }
      if (!vis_state_.has_active() && !same_targets(*c, gfx_.rts)) vis_want_ = nil;
      gfx_.rts = *c;
      gfx_.rts_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_VIEWPORTS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_viewports *>(h);
      if (!gfx_.vps_dirty && memcmp(&gfx_.vps, c, sizeof(*c)) == 0) break;
      gfx_.vps = *c;
      if (noattach_w_ && !noattach_fbf_tex_) {
        uint32_t w = 0, hh = 0;
        noattach_size(&w, &hh);
        if (w > noattach_w_ || hh > noattach_h_) gfx_.rts_dirty = true;
      }
      gfx_.vps_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_SCISSORS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_scissors *>(h);
      if (!gfx_.scs_dirty && memcmp(&gfx_.scs, c, sizeof(*c)) == 0) break;
      gfx_.scs = *c;
      gfx_.scs_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_ROOT_ARGS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
      if (gfx_.root_args_cpu && c->size == gfx_.root_raw_size &&
          (c->size == 0 || memcmp(gfx_.root_args_cpu, c + 1, c->size) == 0))
        break;
      void *cpu = nullptr;
      gfx_.root_size = (std::max<uint32_t>(c->size, 16) + 15) & ~15u;
      gfx_.root_args = up_.alloc(gfx_.root_size, 16, &cpu);
      memcpy(cpu, c + 1, c->size);
      if (gfx_.root_size > c->size) memset(static_cast<uint8_t *>(cpu) + c->size, 0, gfx_.root_size - c->size);
      gfx_.root_args_cpu = static_cast<const uint8_t *>(cpu);
      gfx_.root_raw_size = c->size;
      break;
    }
    case D3DMTL_CMD_DRAW: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_draw *>(h);
      run_tir_wrapped([&]() { draw(c, nullptr); });
      break;
    }
    case D3DMTL_CMD_DISPATCH_MESH: dispatch_mesh(reinterpret_cast<const d3dmtl_cmd_dispatch *>(h)); break;
    case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS:
      heaps_ = *reinterpret_cast<const d3dmtl_cmd_set_descriptor_heaps *>(h);
      break;
    case D3DMTL_CMD_SET_COMPUTE_PSO: {
      Pipeline *next_pso = reinterpret_cast<Pipeline *>((uintptr_t)reinterpret_cast<const d3dmtl_cmd_set_compute_pso *>(h)->pso);
      if (next_pso && next_pso->async) next_pso = resolve_pso(next_pso, false);
      if (next_pso == cmp_.pso && !cmp_.pso_dirty) break;
      cmp_.pso = next_pso;
      cmp_.pso_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
      if (cmp_.root_args_cpu && c->size == cmp_.root_raw_size &&
          (c->size == 0 || memcmp(cmp_.root_args_cpu, c + 1, c->size) == 0))
        break;
      void *cpu = nullptr;
      cmp_.root_size = (std::max<uint32_t>(c->size, 16) + 15) & ~15u;
      cmp_.root_args = up_.alloc(cmp_.root_size, 16, &cpu);
      memcpy(cpu, c + 1, c->size);
      if (cmp_.root_size > c->size) memset(static_cast<uint8_t *>(cpu) + c->size, 0, cmp_.root_size - c->size);
      cmp_.root_args_cpu = static_cast<const uint8_t *>(cpu);
      cmp_.root_raw_size = c->size;
      break;
    }
    case D3DMTL_CMD_DISPATCH:
      clear_all_discarded();
      sync_min_lod_shadows();
      dispatch_compute(reinterpret_cast<const d3dmtl_cmd_dispatch *>(h));
      d3d12mtl::backend::bc_cast_shadow_mark_uav_written(queue_->device);
      break;
    case D3DMTL_CMD_SET_RT_PSO:
      rt_pso_ = reinterpret_cast<RtStateObject *>((uintptr_t)reinterpret_cast<const d3dmtl_cmd_set_rt_pso *>(h)->rt_pso);
      break;
    case D3DMTL_CMD_DISPATCH_RAYS: {
      clear_all_discarded();
      sync_min_lod_shadows();
      auto *c = reinterpret_cast<const d3dmtl_cmd_dispatch_rays *>(h);
      id<MTL4ComputeCommandEncoder> enc = compute();
      if (cmp_dirty_disp_ & (MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure)) {
        [enc barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure
                   beforeEncoderStages:MTLStageDispatch
                     visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, MTLStageDispatch);
      }
      auto alloc_cb = [](void *ctx, size_t sz, size_t al, void **cpu) -> uint64_t {
        return static_cast<Uploader *>(ctx)->alloc(sz, al, cpu);
      };
      dxr_dispatch_rays(queue_->device, queue_, enc, rt_pso_, c, cmp_.root_args, heaps_.resource_heap,
                        heaps_.sampler_heap, pred_enabled_ ? pred_va_ : 0ull, pred_op_, alloc_cb, &up_);
      cmp_.pso_dirty = true;
      bound_root_args_ = 0;
      note_cmp_stage(MTLStageDispatch);
      d3d12mtl::backend::bc_cast_shadow_mark_uav_written(queue_->device);
      break;
    }
    case D3DMTL_CMD_SET_INDEX_BUFFER:
      gfx_.ib = *reinterpret_cast<const d3dmtl_cmd_set_index_buffer *>(h);
      break;
    case D3DMTL_CMD_SET_VERTEX_BUFFERS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_vertex_buffers *>(h);
      for (uint32_t i = 0; i < c->count && c->start + i < D3DMTL_MAX_VERTEX_BUFFERS; i++) {
        const uint32_t slot = c->start + i;
        gfx_.vbs[slot] = c->vb[i];
        vb_dirty_mask_ |= (1u << slot);
      }
      break;
    }
    case D3DMTL_CMD_SET_SO_TARGETS: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_so_targets *>(h);
      for (uint32_t i = 0; i < c->count && c->start + i < D3DMTL_MAX_SO_SLOTS; i++) {
        const uint32_t slot = c->start + i;
        gfx_.so_targets[slot] = c->targets[i];
        gfx_.so_written_bytes[slot] = 0;
      }
      break;
    }
    case D3DMTL_CMD_SET_BLEND_FACTOR: {
      const float *rgba = reinterpret_cast<const d3dmtl_cmd_set_blend_factor *>(h)->rgba;
      if (!gfx_.dyn_dirty && memcmp(gfx_.blend, rgba, sizeof(gfx_.blend)) == 0) break;
      memcpy(gfx_.blend, rgba, sizeof(gfx_.blend));
      gfx_.dyn_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_STENCIL_REF: {
      const auto *sr = reinterpret_cast<const d3dmtl_cmd_set_stencil_ref *>(h);
      const uint32_t fref = sr->ref & 0xffu;
      const uint32_t bref = (sr->pad & 0x100u) ? (sr->pad & 0xffu) : fref;
      if (!gfx_.dyn_dirty && gfx_.stencil_ref == fref && gfx_.stencil_back_ref == bref) break;
      gfx_.stencil_ref = fref;
      gfx_.stencil_back_ref = bref;
      gfx_.dyn_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_DEPTH_BOUNDS: {
      const auto *db = reinterpret_cast<const d3dmtl_cmd_set_depth_bounds *>(h);
      gfx_.db_min = db->min_depth;
      gfx_.db_max = db->max_depth;
      if (db_mask_valid_ && (memcmp(&db_mask_min_, &gfx_.db_min, 4) != 0 || memcmp(&db_mask_max_, &gfx_.db_max, 4) != 0))
        db_mask_valid_ = false;
      break;
    }
    case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: {
      gfx_.view_mask = reinterpret_cast<const d3dmtl_cmd_set_view_instance_mask *>(h)->mask;
      break;
    }
    case D3DMTL_CMD_SET_SHADING_RATE: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
      const uint8_t rx = std::max<uint8_t>(1, c->rate_x), ry = std::max<uint8_t>(1, c->rate_y);
      gfx_.vrs_base_rate = c->base_rate;
      gfx_.vrs_c0 = c->combiner0;
      gfx_.vrs_c1 = c->combiner1;
      if (rx != gfx_.vrs_x || ry != gfx_.vrs_y) {
        gfx_.vrs_x = rx;
        gfx_.vrs_y = ry;
        if (live_value("D3D12MTL_VRS_VRR", 0) != 0 && kind_ == Kind::Render) gfx_.rts_dirty = true;
      }
      break;
    }
    case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_shading_rate_image *>(h);
      gfx_.vrs_image = c->texture;
      gfx_.vrs_img_w = c->width;
      gfx_.vrs_img_h = c->height;
      gfx_.vrs_img_dirty = (c->texture != 0);
      if (!c->texture) { gfx_.vrs_img_va = 0; gfx_.vrs_img_row = 0; }
      break;
    }
    case D3DMTL_CMD_NOP:
      break;
    case D3DMTL_CMD_SET_PREDICATION: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
      if (pred_va_ != c->va || pred_op_ != c->op || pred_enabled_ != (c->enabled != 0 && c->va != 0))
        pred_cache_valid_ = false;
      pred_va_ = c->va;
      pred_op_ = c->op;
      pred_enabled_ = c->enabled != 0 && c->va != 0;
      break;
    }
    case D3DMTL_CMD_CLEAR_DSV: clear_dsv(reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(h)); break;
    case D3DMTL_CMD_DRAW_INDEXED: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_draw_indexed *>(h);
      run_tir_wrapped([&]() { draw(nullptr, c); });
      break;
    }
    case D3DMTL_CMD_EXECUTE_INDIRECT: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
      if (c->kind == D3DMTL_EI_DRAW || c->kind == D3DMTL_EI_DRAW_INDEXED) {
        run_tir_wrapped([&]() { execute_indirect(c); });
      } else {
        execute_indirect(c);
      }
      break;
    }
    case D3DMTL_CMD_FILL_U64: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h);
      if (!c->count || c->stride < 8) break;
      g_fill_n++;
      g_fill_bytes += (uint64_t)c->count * c->stride;

      if (fill_cpu_) {
        id<MTLBuffer> dst = borrow<id<MTLBuffer>>(c->dst);
        if (dst.storageMode == MTLStorageModeShared && c->dst_offset + (uint64_t)c->count * c->stride <= dst.length) {
          uint8_t *p8 = static_cast<uint8_t *>(dst.contents) + c->dst_offset;
          if (c->stride > 8) memset(p8, 0, (size_t)c->count * c->stride);
          for (uint32_t i = 0; i < c->count; i++) {
            uint64_t v = c->value + i * c->step;
            memcpy(p8 + (size_t)i * c->stride, &v, 8);
          }
          g_fill_cpu++;
          break;
        }
      }
      id<MTLBuffer> dst = borrow<id<MTLBuffer>>(c->dst);
      const uint64_t total_bytes = (uint64_t)c->count * c->stride;
      if (c->step == 0 && (c->value == 0 || (c->stride == 8 && c->value == (uint64_t)(uint8_t)c->value * 0x0101010101010101ull))) {
        [compute() fillBuffer:dst range:NSMakeRange(c->dst_offset, total_bytes) value:(uint8_t)c->value];
        note_cmp_stage(MTLStageBlit);
        g_fill_u64_fast++;
        break;
      }
      void *cpu = nullptr;
      id<MTLBuffer> buf = nil;
      uint64_t off = 0;
      up_.alloc_in(total_bytes, 16, &cpu, &buf, &off);
      if (c->stride > 8) memset(cpu, 0, (size_t)total_bytes);
      for (uint32_t i = 0; i < c->count; i++) {
        uint64_t v = c->value + i * c->step;
        memcpy(static_cast<uint8_t *>(cpu) + (size_t)i * c->stride, &v, 8);
      }
      [compute() copyFromBuffer:buf sourceOffset:off toBuffer:dst destinationOffset:c->dst_offset size:total_bytes];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_WRITE_IMMEDIATE: {

      auto *c = reinterpret_cast<const d3dmtl_cmd_write_immediate *>(h);
      if (!c->count) break;
      const auto *w = reinterpret_cast<const d3dmtl_write_immediate *>(c + 1);
      wi_pending_.insert(wi_pending_.end(), w, w + c->count);
      if (kind_ == Kind::Compute) flush_write_immediate();
      break;
    }
    case D3DMTL_CMD_QUERY: query(reinterpret_cast<const d3dmtl_cmd_query *>(h)); break;
    case D3DMTL_CMD_RESOLVE_QUERIES: resolve_queries(reinterpret_cast<const d3dmtl_cmd_resolve_queries *>(h)); break;
    case D3DMTL_CMD_CLEAR_UAV: clear_all_discarded(); clear_uav(reinterpret_cast<const d3dmtl_cmd_clear_uav *>(h)); break;
    case D3DMTL_CMD_PEEK: peek_uav(reinterpret_cast<const d3dmtl_cmd_peek *>(h)); break;
    case D3DMTL_CMD_METALFX_UPSCALE: clear_all_discarded(); metalfx_upscale(reinterpret_cast<const d3dmtl_cmd_metalfx_upscale *>(h)); break;
    case D3DMTL_CMD_BUILD_AS: build_as(reinterpret_cast<const d3dmtl_cmd_build_as *>(h)); break;
    case D3DMTL_CMD_COPY_AS: copy_as(reinterpret_cast<const d3dmtl_cmd_copy_as *>(h)); break;
    case D3DMTL_CMD_EMIT_AS_POSTBUILD: emit_as_postbuild(reinterpret_cast<const d3dmtl_cmd_emit_as_postbuild *>(h)); break;
    case D3DMTL_CMD_METALFX_DENOISE: clear_all_discarded(); metalfx_denoise(reinterpret_cast<const d3dmtl_cmd_metalfx_denoise *>(h)); break;
    case D3DMTL_CMD_DISCARD: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_discard *>(h);
      if (c->texture) {
        const bool has_sub = (c->pad & (1u << 31)) != 0;
        const uint32_t dlvl = c->pad & 0xffu, dsl = (c->pad >> 8) & 0x7fffu;
        if (kind_ == Kind::Render) {
          bool bound = pass_rts_.dsv.texture == c->texture &&
                       (!has_sub || (pass_rts_.dsv.level == dlvl && pass_rts_.dsv.slice == dsl));
          for (uint32_t i = 0; i < pass_rts_.num_rts && i < D3DMTL_MAX_RTS && !bound; i++)
            if (pass_rts_.rt[i].texture == c->texture &&
                (!has_sub || (pass_rts_.rt[i].level == dlvl && pass_rts_.rt[i].slice == dsl)))
              bound = true;
          if (bound) end_encoder();
        }
        if (has_sub) {
          if (!is_discarded(c->texture, dlvl, dsl)) discarded_sub_.emplace_back(c->texture, dlvl, dsl);
        } else {
          discarded_.insert(c->texture);
        }
        if (!pclears_.empty()) {
          pclears_.erase(std::remove_if(pclears_.begin(), pclears_.end(), [&](const PendingClear &pc) {
            const d3dmtl_handle pt = pc.depth ? pc.dsv.dsv.texture : pc.rtv.texture;
            if (pt != c->texture) return false;
            if (!has_sub) return true;
            const uint32_t plvl = pc.depth ? pc.dsv.dsv.level : pc.rtv.level;
            const uint32_t psl = pc.depth ? pc.dsv.dsv.slice : pc.rtv.slice;
            return plvl == dlvl && psl == dsl;
          }), pclears_.end());
        }
      }
      break;
    }
    case D3DMTL_CMD_METALFX_FG_PREPARE: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_metalfx_fg_prepare *>(h);
      id<MTLTexture> depth = borrow<id<MTLTexture>>(c->depth), motion = borrow<id<MTLTexture>>(c->motion);
      id<MTLTexture> hudless = c->hudless ? borrow<id<MTLTexture>>(c->hudless) : nil;
      fg_record(c, depth, motion, hudless);
      break;
    }
    default:
      BERR("unknown command op %u", h->op);
      break;
    }
  }

  void pattern_block(const d3dmtl_cmd_clear_uav *c, uint64_t bytes, id<MTLBuffer> *buf, uint64_t *off) {
    void *cpu = nullptr;
    up_.alloc_in(bytes, 16, &cpu, buf, off);
    auto *p = static_cast<uint8_t *>(cpu);
    uint32_t ps = std::max<uint32_t>(1, std::min<uint32_t>(c->pattern_size, 16));
    uint64_t have = std::min<uint64_t>(ps, bytes);
    memcpy(p, c->pattern, (size_t)have);
    while (have < bytes) {
      uint64_t n = std::min(have, bytes - have);
      memcpy(p + have, p, (size_t)n);
      have += n;
    }
  }

  bool clear_texture_by_pass(const d3dmtl_cmd_clear_uav *c, id<MTLTexture> tex) {
    if (!(tex.usage & MTLTextureUsageRenderTarget)) return false;
    for (uint32_t i = 0; i < std::min<uint32_t>(c->pattern_size, 16); i++)
      if (c->pattern[i]) return false;
    switch (tex.pixelFormat) {
    case MTLPixelFormatDepth16Unorm: case MTLPixelFormatDepth32Float: case MTLPixelFormatStencil8:
    case MTLPixelFormatDepth32Float_Stencil8: case MTLPixelFormatX32_Stencil8:
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    case MTLPixelFormatDepth24Unorm_Stencil8: case MTLPixelFormatX24_Stencil8:
#pragma clang diagnostic pop
      return false;
    default: break;
    }
    end_encoder();
    bool is3d = tex.textureType == MTLTextureType3D;
    uint32_t layers = is3d ? c->depth : std::max<uint32_t>(1, c->num_slices);
    for (uint32_t l = 0; l < layers; l++) {
      MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
      pass.colorAttachments[0].texture = tex;
      pass.colorAttachments[0].level = c->level;
      if (is3d)
        pass.colorAttachments[0].depthPlane = l;
      else
        pass.colorAttachments[0].slice = c->first_slice + l;
      pass.colorAttachments[0].loadAction = MTLLoadActionClear;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
      id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
      g_enc_site[1]++;
      must_barrier_ = true;
      apply_pending_barrier(enc);
      [enc endEncoding];
      must_barrier_ = true;
    }
    return true;
  }

  void resolve(const d3dmtl_cmd_resolve *c) {
    id<MTLTexture> src = borrow<id<MTLTexture>>(c->src), dst = borrow<id<MTLTexture>>(c->dst);
    if (!src || !dst || !c->width || !c->height) return;
    id<MTL4ComputeCommandEncoder> cenc = compute();
    bool used_disp = false, used_blit = false;
    auto alloc_fn = [&](size_t sz, size_t al, void **out) { return up_.alloc(sz, al, out); };
    if (d3d12mtl::backend::encode_compute_resolve(queue_->device, queue_, cenc, c, pred_enabled_, pred_va_, pred_op_,
                                                  alloc_fn, &used_disp, &used_blit)) {
      if (used_disp) {
        cmp_.pso_dirty = true;
        bound_root_args_ = 0;
        note_cmp_stage(MTLStageDispatch);
      }
      if (used_blit) note_cmp_stage(MTLStageBlit);
      return;
    }
    if (src.sampleCount <= 1) {
      [cenc copyFromTexture:src sourceSlice:c->src_slice sourceLevel:c->src_level sourceOrigin:MTLOriginMake(c->src_x, c->src_y, 0)
                      sourceSize:MTLSizeMake(c->width, c->height, 1) toTexture:dst destinationSlice:c->dst_slice
                destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0)];
      note_cmp_stage(MTLStageBlit);
      return;
    }
    const NSUInteger sw = std::max<NSUInteger>(1, src.width >> c->src_level), sh = std::max<NSUInteger>(1, src.height >> c->src_level);
    const bool whole = !c->src_x && !c->src_y && c->width == sw && c->height == sh && !c->dst_x && !c->dst_y &&
                       std::max<NSUInteger>(1, dst.width >> c->dst_level) == sw && std::max<NSUInteger>(1, dst.height >> c->dst_level) == sh;
    const bool direct = whole && (dst.usage & MTLTextureUsageRenderTarget) && dst.pixelFormat == src.pixelFormat &&
                        (dst.textureType == MTLTextureType2D || dst.textureType == MTLTextureType2DArray);
    id<MTLTexture> target = dst;
    if (!direct) {
      auto &t = queue_->resolve_scratch[{(uint32_t)src.pixelFormat, (uint32_t)sw, (uint32_t)sh}];
      if (!t) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:sw height:sh mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        t = [queue_->device->mtl newTextureWithDescriptor:td];
        if (!t) return;
        queue_->device->add(t);
        queue_->device->commit_residency();
      }
      target = t;
    }
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    const bool depth = has_depth(src.pixelFormat), stencil_only = !depth && has_stencil(src.pixelFormat);
    MTLRenderPassAttachmentDescriptor *at = depth ? (MTLRenderPassAttachmentDescriptor *)pass.depthAttachment
                                            : stencil_only ? (MTLRenderPassAttachmentDescriptor *)pass.stencilAttachment
                                                           : (MTLRenderPassAttachmentDescriptor *)pass.colorAttachments[0];
    at.texture = src;
    at.level = c->src_level;
    at.slice = c->src_slice;
    at.loadAction = MTLLoadActionLoad;
    at.storeAction = MTLStoreActionMultisampleResolve;
    at.resolveTexture = target;
    at.resolveLevel = direct ? c->dst_level : 0;
    at.resolveSlice = direct ? c->dst_slice : 0;
    if (depth)
      pass.depthAttachment.depthResolveFilter = c->mode == D3DMTL_RESOLVE_MIN ? MTLMultisampleDepthResolveFilterMin
                                              : c->mode == D3DMTL_RESOLVE_MAX ? MTLMultisampleDepthResolveFilterMax
                                                                              : MTLMultisampleDepthResolveFilterSample0;
    pass.renderTargetWidth = sw;
    pass.renderTargetHeight = sh;
    id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
    g_enc_site[2]++;
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc endEncoding];
    must_barrier_ = true;
    if (!direct) {
      [compute() copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(c->src_x, c->src_y, 0)
                      sourceSize:MTLSizeMake(c->width, c->height, 1) toTexture:dst destinationSlice:c->dst_slice
                destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0)];
      note_cmp_stage(MTLStageBlit);
    }
    static std::atomic<int> logged{0};
    if (logged++ < 5)
      BLOG("resolve: %lux%lu format %lu, %lu samples -> %s", (unsigned long)c->width, (unsigned long)c->height,
           (unsigned long)src.pixelFormat, (unsigned long)src.sampleCount, direct ? "the target directly" : "scratch + copy");
  }

  id<MTLBuffer> vis_buf_ = nil;
  id<MTLBuffer> vis_want_ = nil;
  OcclusionState vis_state_;

  id<MTLBuffer> ensure_vis_scratch() {
    if (!queue_->vis_scratch) {
      queue_->vis_scratch = [queue_->device->mtl
          newBufferWithLength:kVisScratchBytes
                      options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      memset(queue_->vis_scratch.contents, 0, kVisScratchBytes);
      queue_->device->add(queue_->vis_scratch);
      queue_->device->commit_residency();
      queue_->vis_scratch_next = 0;
    }
    return queue_->vis_scratch;
  }

  bool vis_flushing_ = false;
  void flush_vis_accum(bool reset_scratch = false) {
    if (vis_flushing_) return;
    const uint32_t used_slots = queue_->vis_scratch_next;
    const bool do_zero = reset_scratch && queue_->vis_scratch && used_slots > 0;
    if (!vis_state_.has_pending() && !do_zero) return;
    vis_flushing_ = true;
    std::vector<PendingVisDest> local_pending;
    local_pending.swap(vis_state_.pending);
    vis_state_.pending_idx.clear();
    end_encoder();
    pending_after_ |= MTLStageFragment;
    pending_before_ |= MTLStageDispatch | MTLStageBlit;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
    id<MTL4ComputeCommandEncoder> enc = compute();
    bool ran_disp = false;
    if (!local_pending.empty()) {
      id<MTLComputePipelineState> pso =
          ensure_vis_accum_pso(queue_->device->mtl, queue_->device->compiler, queue_->device->vis_lock,
                               queue_->device->vis_accum_pso);
      if (pso) {
        const uint32_t num_jobs = (uint32_t)local_pending.size();
        uint64_t total_slots = 0;
        for (const auto &d : local_pending) total_slots += d.slots.size();
        VisDestJob *jobs_cpu = nullptr;
        const uint64_t jobs_va = up_.alloc((uint64_t)num_jobs * sizeof(VisDestJob), 16, (void **)&jobs_cpu);
        uint32_t *slots_cpu = nullptr;
        const uint64_t slots_va =
            up_.alloc(std::max<uint64_t>(16, total_slots * sizeof(uint32_t)), 16, (void **)&slots_cpu);
        uint32_t cur = 0;
        for (uint32_t i = 0; i < num_jobs; i++) {
          const auto &d = local_pending[i];
          jobs_cpu[i] = {d.dst_va, cur, (uint32_t)d.slots.size(), d.reset_first ? 1u : 0u, d.binary ? 1u : 0u};
          if (!d.slots.empty()) {
            memcpy(slots_cpu + cur, d.slots.data(), d.slots.size() * sizeof(uint32_t));
            cur += (uint32_t)d.slots.size();
          }
        }
        VisBatchHeader *hdr = nullptr;
        const uint64_t hdr_va = up_.alloc(sizeof(VisBatchHeader), 16, (void **)&hdr);
        hdr->jobs_va = jobs_va;
        hdr->slots_va = slots_va;
        hdr->scratch_va = queue_->vis_scratch ? queue_->vis_scratch.gpuAddress : 0ull;
        hdr->num_jobs = num_jobs;
        hdr->pad = 0;
        [enc setComputePipelineState:pso];
        [queue_->aux_args setAddress:hdr_va atIndex:0];
        [enc setArgumentTable:queue_->aux_args];
        const NSUInteger tg = std::min<NSUInteger>(num_jobs, 64u);
        [enc dispatchThreads:MTLSizeMake(num_jobs, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
        note_cmp_stage(MTLStageDispatch);
        ran_disp = true;
      }
    }
    if (do_zero) {
      if (ran_disp) {
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageDispatch, MTLStageBlit);
      }
      const uint64_t zbytes = std::min<uint64_t>((uint64_t)used_slots * 8ull, kVisScratchBytes);
      [enc fillBuffer:queue_->vis_scratch range:NSMakeRange(0, zbytes) value:0];
      queue_->vis_scratch_next = 0;
      note_cmp_stage(MTLStageBlit);
    }
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
    note_cmp_barrier(st, st);
    [enc setArgumentTable:queue_->args];
    cmp_.pso_dirty = true;
    pending_after_ |= st;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
    vis_flushing_ = false;
  }

  struct PendingTsResolve { uint32_t slot; uint64_t dst_va; };
  std::vector<PendingTsResolve> ts_resolve_pending_;
  std::vector<d3d12mtl::backend::TsBcastJob> ts_bcast_pending_;
  uint64_t ts_work_seq_ = 1;
  uint64_t last_ts_work_seq_ = 0;
  uint64_t last_ts_dst_va_ = 0;
  bool ts_bcast_flushing_ = false;

  void flush_ts_bcasts() {
    if (ts_bcast_pending_.empty() || ts_bcast_flushing_) return;
    ts_bcast_flushing_ = true;
    std::vector<d3d12mtl::backend::TsBcastJob> jobs;
    jobs.swap(ts_bcast_pending_);
    last_ts_work_seq_ = 0;
    last_ts_dst_va_ = 0;
    if (id<MTLComputePipelineState> pso = d3d12mtl::backend::get_ts_bcast_pso(queue_->device)) {
      const size_t n = jobs.size();
      void *cpu = nullptr;
      const uint64_t jobs_va = up_.alloc((uint64_t)n * sizeof(d3d12mtl::backend::TsBcastJob), 16, &cpu);
      memcpy(cpu, jobs.data(), n * sizeof(d3d12mtl::backend::TsBcastJob));
      id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
      const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                             MTLStageDispatch | MTLStageBlit | rt_stages();
      [enc barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
      [enc setComputePipelineState:pso];
      [queue_->aux_args setAddress:jobs_va atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      [enc dispatchThreadgroups:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
      [enc endEncoding];
      pending_after_ |= MTLStageDispatch;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      late_ready_ = false;
    }
    ts_bcast_flushing_ = false;
  }

  void flush_ts_resolves() {
    if (ts_resolve_pending_.empty() || !queue_->query_ts_slice) return;
    const size_t n = ts_resolve_pending_.size();
    for (size_t i = 0; i < n;) {
      size_t j = i + 1;
      while (j < n && ts_resolve_pending_[j].slot == ts_resolve_pending_[j - 1].slot + 1u &&
             ts_resolve_pending_[j].dst_va == ts_resolve_pending_[j - 1].dst_va + 8ull)
        j++;
      const size_t cnt = j - i;
      [cb_ resolveCounterHeap:queue_->query_ts_slice.heap
                    withRange:NSMakeRange(ts_resolve_pending_[i].slot, cnt)
                   intoBuffer:MTL4BufferRangeMake(ts_resolve_pending_[i].dst_va, cnt * 8ull)
                    waitFence:nil
                  updateFence:nil];
      i = j;
    }
    ts_resolve_pending_.clear();
  }

  void query(const d3dmtl_cmd_query *c) {
    id<MTLBuffer> b = borrow<id<MTLBuffer>>(c->buffer);
    if (!b) return;
    if (c->pad >= D3DMTL_QUERY_KIND_SO_STAT0 && c->pad <= D3DMTL_QUERY_KIND_SO_STAT3) {
      const uint32_t st = c->pad - D3DMTL_QUERY_KIND_SO_STAT0;
      if (c->begin) {
        if (c->offset + 16 > b.length) return;
        so_stat_va_[st] = b.gpuAddress + c->offset;
        end_encoder();
        id<MTL4ComputeCommandEncoder> enc = compute();
        [enc fillBuffer:b range:NSMakeRange(c->offset, 16) value:0];
        note_cmp_stage(MTLStageBlit);
        end_encoder();
        pending_after_ |= MTLStageBlit;
        pending_before_ |= MTLStageAll;
        pending_vis_ |= MTL4VisibilityOptionDevice;
        must_barrier_ = true;
      } else {
        so_stat_va_[st] = 0ull;
      }
      return;
    }
    if (c->pad == D3DMTL_QUERY_KIND_PSTAT || c->pad == D3DMTL_QUERY_KIND_PSTAT1) {
      const uint32_t st = c->pad == D3DMTL_QUERY_KIND_PSTAT1 ? 112u : 88u;
      if (c->offset + st > b.length) return;
      const uint64_t va = b.gpuAddress + c->offset;
      if (c->begin) {
        pstat_deferred_.erase(std::remove_if(pstat_deferred_.begin(), pstat_deferred_.end(),
                                             [&](const PstatDeferredWrite &w) { return w.va == va; }),
                              pstat_deferred_.end());
        for (auto &e : active_pstats_) {
          if (e.va == va) {
            memset(e.pending, 0, sizeof(e.pending));
            e.dirty = false;
            e.needs_zero = true;
            return;
          }
        }
        ActivePstatSlot slot;
        slot.buf = b;
        slot.off = c->offset;
        slot.va = va;
        slot.stride = st;
        slot.needs_zero = true;
        active_pstats_.push_back(slot);
      } else {
        for (auto it = active_pstats_.begin(); it != active_pstats_.end(); ++it) {
          if (it->va == va) {
            if (it->needs_zero || it->dirty) {
              PstatDeferredWrite w;
              w.buf = it->buf;
              w.off = it->off;
              w.va = it->va;
              w.stride = it->stride;
              memcpy(w.delta, it->pending, sizeof(w.delta));
              w.overwrite = it->needs_zero;
              pstat_deferred_.push_back(w);
            }
            active_pstats_.erase(it);
            break;
          }
        }
      }
      return;
    }

    if (c->pad == D3DMTL_QUERY_KIND_TIMESTAMP) {
      if (c->offset + 8 > b.length) return;
      for (auto &r : rq_pending_)
        if (r.src == c->buffer && c->offset >= r.src_offset && c->offset < r.src_offset + (uint64_t)r.count * 8) {
          flush_resolves();
          break;
        }
      static const bool force_cbtime = []() -> bool {
        const char *m = getenv("D3D12MTL_TS_MODE");
        if (m && (!strcmp(m, "cbtime") || !strcmp(m, "completion"))) return true;
        const char *nc = getenv("D3D12MTL_NO_COUNTER_HEAPS");
        return nc && nc[0] != '0';
      }();
      auto emit_cbtime = [&]() {
        static const uint64_t freq = [queue_->device->mtl queryTimestampFrequency];
        const uint64_t now_ticks = (uint64_t)(CACurrentMediaTime() * (double)freq);
        const uint64_t gpu_end = queue_->last_gpu_end_ticks.load(std::memory_order_relaxed);
        const uint64_t gpu_dur = queue_->last_gpu_dur_ticks.load(std::memory_order_relaxed);
        const uint64_t step = std::max<uint64_t>(1ull, gpu_dur / 64ull);
        uint64_t base = std::max<uint64_t>(gpu_end, now_ticks);
        uint64_t prev = queue_->cbtime_last_ticks.load(std::memory_order_relaxed);
        uint64_t val = (base > prev) ? base : (prev + step);
        while (!queue_->cbtime_last_ticks.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {
          val = (base > prev) ? base : (prev + step);
        }
        void *cpu = nullptr;
        const uint64_t src_va = up_.alloc(8, 8, &cpu);
        memcpy(cpu, &val, 8);
        id<MTLBuffer> src_buf = nil;
        uint64_t src_off = 0;
        if (queue_->device->find_buffer(src_va, &src_buf, &src_off) && src_buf) {
          id<MTL4ComputeCommandEncoder> ce = compute();
          [ce copyFromBuffer:src_buf sourceOffset:src_off toBuffer:b destinationOffset:c->offset size:8];
          note_cmp_stage(MTLStageBlit);
        }
      };
      if (force_cbtime || queue_->query_ts_failed) {
        emit_cbtime();
        return;
      }
      const uint64_t dst_va = b.gpuAddress + c->offset;
      if (ts_work_seq_ == last_ts_work_seq_ && last_ts_dst_va_ != 0) {
        if (dst_va != last_ts_dst_va_) {
          if (!ts_bcast_pending_.empty() && ts_bcast_pending_.back().src_va == last_ts_dst_va_ &&
              ts_bcast_pending_.back().dst_va + (uint64_t)ts_bcast_pending_.back().count * 8ull == dst_va) {
            ts_bcast_pending_.back().count++;
          } else {
            ts_bcast_pending_.push_back({last_ts_dst_va_, dst_va, 1u, 0u});
          }
        }
        return;
      }
      if (!queue_->query_ts_slice) {
        const uint32_t cap = counter_slice_size("D3D12MTL_QUERY_TS_SLICE", 1024u);
        NSError *err = nil;
        queue_->query_ts_slice = queue_->device->counter_pool.acquire(queue_->device->mtl, cap, &err);
        if (!queue_->query_ts_slice) {
          BERR("GPU timestamp counter heap slice failed: %s; falling back to cbtime",
               err ? err.localizedDescription.UTF8String : "pool full");
          queue_->query_ts_failed = true;
          emit_cbtime();
          return;
        }
      }
      if (ts_resolve_pending_.size() >= queue_->query_ts_slice.count) {
        end_encoder();
        flush_ts_resolves();
      }
      const uint32_t local_slot = queue_->query_ts_next++ & (queue_->query_ts_slice.count - 1u);
      const uint32_t slot = queue_->query_ts_slice.base + local_slot;
      last_ts_work_seq_ = ts_work_seq_;
      last_ts_dst_va_ = dst_va;
      if (kind_ == Kind::Render && render_) {
        [render_ writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLStageFragment
                                      intoHeap:queue_->query_ts_slice.heap atIndex:slot];
        ts_resolve_pending_.push_back({slot, dst_va});
      } else if (kind_ == Kind::Compute && compute_ && !cmp_dirty_blit_) {
        [compute_ writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                       intoHeap:queue_->query_ts_slice.heap atIndex:slot];
        ts_resolve_pending_.push_back({slot, dst_va});
      } else if (kind_ == Kind::Compute && compute_ && cmp_dirty_blit_) {
        if (id<MTLComputePipelineState> nop = d3d12mtl::backend::get_ts_nop_pso(queue_->device)) {
          [compute_ barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                            visibilityOptions:MTL4VisibilityOptionDevice];
          [compute_ setComputePipelineState:nop];
          [compute_ dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
          cmp_.pso_dirty = true;
          note_cmp_barrier(MTLStageBlit, MTLStageDispatch);
          note_cmp_stage(MTLStageDispatch);
          [compute_ writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                         intoHeap:queue_->query_ts_slice.heap atIndex:slot];
          ts_resolve_pending_.push_back({slot, dst_va});
        } else {
          std::vector<PendingTsResolve> saved;
          saved.swap(ts_resolve_pending_);
          end_encoder();
          ts_resolve_pending_.swap(saved);
          [cb_ writeTimestampIntoHeap:queue_->query_ts_slice.heap atIndex:slot];
          ts_resolve_pending_.push_back({slot, dst_va});
        }
      } else if (kind_ == Kind::None) {
        id<MTL4ComputeCommandEncoder> ce = compute();
        if (!queue_->query_ts_warmed) {
          queue_->query_ts_warmed = true;
          if (!queue_->query_ts_warm_buf) {
            id<MTLBuffer> wb = [queue_->device->mtl newBufferWithLength:65536
                                                                options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
            if (wb) {
              queue_->device->add(wb);
              queue_->device->commit_residency();
              queue_->query_ts_warm_buf = wb;
            }
          }
          if (queue_->query_ts_warm_buf) {
            [ce fillBuffer:queue_->query_ts_warm_buf range:NSMakeRange(0, 65536) value:0];
            [ce barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                        visibilityOptions:MTL4VisibilityOptionDevice];
          }
          if (id<MTLComputePipelineState> nop = d3d12mtl::backend::get_ts_nop_pso(queue_->device)) {
            [ce setComputePipelineState:nop];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            cmp_.pso_dirty = true;
            note_cmp_stage(MTLStageDispatch);
            [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                        visibilityOptions:MTL4VisibilityOptionDevice];
          }
        }
        [ce writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                 intoHeap:queue_->query_ts_slice.heap atIndex:slot];
        [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                    visibilityOptions:MTL4VisibilityOptionDevice];
        ts_resolve_pending_.push_back({slot, dst_va});
      } else {
        if (kind_ == Kind::Compute) {
          std::vector<PendingTsResolve> saved;
          saved.swap(ts_resolve_pending_);
          end_encoder();
          ts_resolve_pending_.swap(saved);
        }
        [cb_ writeTimestampIntoHeap:queue_->query_ts_slice.heap atIndex:slot];
        ts_resolve_pending_.push_back({slot, dst_va});
      }
      d3d12mtl::tessera_flight_log(d3d12mtl::FLIGHT_TIMESTAMP, slot, dst_va, 0);
      return;
    }
    if (c->offset >= 262144) {
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true))
        BERR("occlusion query offset %llu exceeds Apple Silicon 256 KB visibility buffer limit",
             (unsigned long long)c->offset);
    }
    if (c->begin) {
      g_queries++;
      for (auto &r : rq_pending_)
        if (r.src == c->buffer && c->offset >= r.src_offset && c->offset < r.src_offset + (uint64_t)r.count * 8) { flush_resolves(); break; }
      vis_state_.slot_open = false;
      vis_state_.span_est_samples = 0;
      const uint64_t dst_va = b.gpuAddress + c->offset;
      const bool is_bin = (c->pad == D3DMTL_QUERY_KIND_BINARY_OCCLUSION);
      vis_state_.note_begin_dest(dst_va, is_bin);
      vis_state_.active.push_back({b, c->buffer, c->offset, dst_va, is_bin});
      id<MTLBuffer> want_b = ensure_vis_scratch();
      vis_want_ = want_b;
      if (kind_ == Kind::Render && !gfx_.rts_dirty && vis_buf_ != want_b) {
        gfx_.rts_dirty = true;
        g_query_splits++;
      }
    } else {
      vis_state_.slot_open = false;
      vis_state_.span_est_samples = 0;
      for (auto it = vis_state_.active.begin(); it != vis_state_.active.end(); ++it) {
        if (it->handle == c->buffer && it->offset == c->offset) {
          vis_state_.active.erase(it);
          break;
        }
      }
      if (vis_state_.active.empty() && kind_ == Kind::Render && vis_state_.enc_counting) {
        [render_ setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        vis_state_.enc_counting = false;
      }
    }
  }

  std::vector<d3dmtl_cmd_resolve_queries> rq_pending_;
  struct ResolveItem {
    uint64_t src, dst;
    uint32_t n, binary, freq_lo, freq_hi;
  };
  static bool ranges_overlap(uint64_t a0, uint64_t alen, uint64_t b0, uint64_t blen) {
    return a0 < b0 + blen && b0 < a0 + alen;
  }
  void flush_resolves(bool defer_bar = false) {
    if (rq_pending_.empty()) return;
    std::vector<d3dmtl_cmd_resolve_queries> v;
    v.swap(rq_pending_);
    if (vis_state_.has_pending()) {
      bool any_occ = false;
      for (const auto &r : v)
        if (!(r.binary & D3DMTL_RESOLVE_TIMESTAMP)) { any_occ = true; break; }
      if (any_occ) flush_vis_accum(true);
    }
    resolve_batch(v.data(), v.size(), defer_bar);
  }
  void flush_pstat_state() {
    bool any = !pstat_deferred_.empty();
    for (const auto &e : active_pstats_) any |= (e.needs_zero || e.dirty);
    if (!any) return;
    id<MTLComputePipelineState> bpso = get_pstat_batch_add_pso(queue_->device);
    id<MTLComputePipelineState> apso = bpso ? nil : get_pstat_add_pso(queue_->device);
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    bool did_fill = false;
    for (const auto &w : pstat_deferred_) {
      if (w.overwrite && w.buf) {
        [enc fillBuffer:w.buf range:NSMakeRange(w.off, w.stride) value:0];
        did_fill = true;
      }
    }
    for (auto &e : active_pstats_) {
      if (e.needs_zero && e.buf) {
        [enc fillBuffer:e.buf range:NSMakeRange(e.off, e.stride) value:0];
        e.needs_zero = false;
        did_fill = true;
      }
    }
    if (did_fill && (bpso || apso)) {
      [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                   visibilityOptions:MTL4VisibilityOptionDevice];
    }
    if (bpso) {
      std::vector<PstatBatchEntry> merged;
      auto push_entry = [&](uint64_t va, uint32_t stride, const uint64_t delta[14]) {
        bool nz = false;
        for (int f = 0; f < 14; f++) if (delta[f]) { nz = true; break; }
        if (!nz || !va) return;
        for (auto &m : merged) {
          if (m.va == va) {
            if (stride > m.stride) m.stride = stride;
            for (int f = 0; f < 14; f++) m.delta[f] += delta[f];
            return;
          }
        }
        PstatBatchEntry ent{};
        ent.va = va;
        ent.stride = stride;
        memcpy(ent.delta, delta, sizeof(ent.delta));
        merged.push_back(ent);
      };
      for (const auto &w : pstat_deferred_) push_entry(w.va, w.stride, w.delta);
      for (auto &e : active_pstats_) {
        if (e.dirty) {
          push_entry(e.va, e.stride, e.pending);
          memset(e.pending, 0, sizeof(e.pending));
          e.dirty = false;
        }
      }
      if (!merged.empty()) {
        void *ev_cpu = nullptr;
        const uint64_t ev_va = up_.alloc(merged.size() * sizeof(PstatBatchEntry), 16, &ev_cpu);
        memcpy(ev_cpu, merged.data(), merged.size() * sizeof(PstatBatchEntry));
        PstatBatchParams *bp = nullptr;
        const uint64_t bp_va = up_.alloc(sizeof(PstatBatchParams), 16, (void **)&bp);
        bp->entries_va = ev_va;
        bp->count = (uint32_t)merged.size();
        bp->pad = 0;
        [enc setComputePipelineState:bpso];
        [queue_->aux_args setAddress:bp_va atIndex:0];
        [enc setArgumentTable:queue_->aux_args];
        const uint32_t tg = std::min<uint32_t>(64u, bp->count);
        [enc dispatchThreads:MTLSizeMake(bp->count, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
      }
    } else if (apso) {
      [enc setComputePipelineState:apso];
      auto emit_add = [&](uint64_t va, uint32_t stride, const uint64_t delta[14]) {
        bool nz = false;
        for (int f = 0; f < 14; f++) if (delta[f]) { nz = true; break; }
        if (!nz) return;
        PstatAddParams *ap = nullptr;
        const uint64_t ap_va = up_.alloc(sizeof(PstatAddParams), 16, (void **)&ap);
        memset(ap, 0, sizeof(PstatAddParams));
        ap->targets[0] = va;
        ap->num_targets = 1u;
        ap->target_stride = stride;
        memcpy(ap->delta, delta, sizeof(ap->delta));
        [queue_->aux_args setAddress:ap_va atIndex:0];
        [enc setArgumentTable:queue_->aux_args];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      };
      for (const auto &w : pstat_deferred_) emit_add(w.va, w.stride, w.delta);
      for (auto &e : active_pstats_) {
        if (e.dirty) {
          emit_add(e.va, e.stride, e.pending);
          memset(e.pending, 0, sizeof(e.pending));
          e.dirty = false;
        }
      }
    }
    pstat_deferred_.clear();
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch | MTLStageBlit;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  bool render_targets_all_committed() const {
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
      if (gfx_.rts.rt[i].texture) {
        id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
        if (t && t.heap != nil) return false;
      }
    }
    if (gfx_.rts.dsv.texture) {
      id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
      if (t && t.heap != nil) return false;
    }
    return true;
  }

  uint32_t pstat_flags_for_gfx() const {
    const Pipeline *p = gfx_.pso;
    if (!p) return kPstatFlagRasterized;
    uint32_t f = 0;
    if (p->has_ps) f |= kPstatFlagHasPs;
    if (p->gs) f |= kPstatFlagHasGs;
    if (p->tess) f |= kPstatFlagHasHs | kPstatFlagHasDs;
    if (!p->so_no_raster) f |= kPstatFlagRasterized;
    if (p->gs && p->stream_out && p->so_gs_two_pass) f |= kPstatFlagGsSoTwoPass;
    return f;
  }

  void pstat_clipped_rect(uint32_t *ox0, uint32_t *oy0, uint32_t *ox1, uint32_t *oy1) {
    uint32_t w = 0, h = 0;
    rt_size(&w, &h);
    if (!w || !h) noattach_size(&w, &h);
    int32_t x0 = 0, y0 = 0, x1 = (int32_t)w, y1 = (int32_t)h;
    if (gfx_.vps.count > 0) {
      const float *v = gfx_.vps.vp[0];
      x0 = std::max<int32_t>(x0, (int32_t)std::floor(v[0]));
      y0 = std::max<int32_t>(y0, (int32_t)std::floor(v[1]));
      x1 = std::min<int32_t>(x1, (int32_t)std::ceil(v[0] + v[2]));
      y1 = std::min<int32_t>(y1, (int32_t)std::ceil(v[1] + v[3]));
    }
    if (gfx_.scs.count > 0) {
      const int32_t *r = gfx_.scs.rect[0];
      x0 = std::max<int32_t>(x0, r[0]);
      y0 = std::max<int32_t>(y0, r[1]);
      x1 = std::min<int32_t>(x1, r[2]);
      y1 = std::min<int32_t>(y1, r[3]);
    }
    if (x1 <= x0 || y1 <= y0) {
      *ox0 = *oy0 = *ox1 = *oy1 = 0u;
      return;
    }
    *ox0 = (uint32_t)x0;
    *oy0 = (uint32_t)y0;
    *ox1 = (uint32_t)x1;
    *oy1 = (uint32_t)y1;
  }

  uint32_t pstat_est_ps_quad() {
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    pstat_clipped_rect(&x0, &y0, &x1, &y1);
    return (x1 - x0) * (y1 - y0);
  }

  void note_pstat_draw(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci) {
    if (active_pstats_.empty()) return;
    const uint32_t cnt = c ? c->vertex_count : ci->index_count;
    const uint32_t inst = c ? c->instance_count : ci->instance_count;
    if (!cnt || !inst) return;
    const uint32_t raw_prim = c ? c->primitive : ci->primitive;
    const uint32_t cut_mode = gfx_.pso ? gfx_.pso->ib_strip_cut : 0u;
    const bool is_cut_strip = ci && cut_mode != 0u &&
                              (raw_prim == 2u || raw_prim == 4u || raw_prim == 6u || raw_prim == 8u);
    const uint32_t fl = pstat_flags_for_gfx();
    const bool db_early_ps = gfx_.rts.dsv.texture && !gfx_.rts.dsv_has_stencil && gfx_.pso && gfx_.pso->depth_bounds &&
                             !gfx_.pso->depth_stencil_desc.stencil_enable && gfx_.pso->ps_early_depth &&
                             (fl & kPstatFlagHasPs) && (fl & kPstatFlagRasterized);
    const uint32_t est_q = db_early_ps ? 0u : pstat_est_ps_quad();
    if (!pred_enabled_ && !is_cut_strip) {
      const uint64_t verts = (uint64_t)cnt * (uint64_t)inst;
      const uint64_t prims = (uint64_t)so_gs_in_prims(raw_prim, cnt) * (uint64_t)inst;
      uint64_t d[14] = {};
      d[0] = verts;
      d[1] = prims;
      d[2] = verts;
      if (fl & kPstatFlagHasGs) {
        d[3] = prims;
        if (!(fl & kPstatFlagGsSoTwoPass)) d[4] = prims;
      }
      if (fl & kPstatFlagHasHs) d[8] = prims;
      if (fl & kPstatFlagHasDs) d[9] = verts;
      if (fl & kPstatFlagRasterized) {
        d[5] = prims;
        d[6] = prims;
        if ((fl & kPstatFlagHasPs) && prims > 0 && est_q > 0) {
          const uint64_t quads = (raw_prim == 3u || raw_prim == 4u || raw_prim == 7u || raw_prim == 8u)
                                     ? ((prims + 1ull) / 2ull)
                                     : prims;
          d[7] = quads * (uint64_t)est_q;
        }
      }
      for (auto &e : active_pstats_) {
        for (int f = 0; f < 14; f++) e.pending[f] += d[f];
        e.dirty = true;
      }
      if (db_early_ps && prims > 0) {
        uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        pstat_clipped_rect(&x0, &y0, &x1, &y1);
        if (x1 > x0 && y1 > y0) {
          if (!pclears_.empty()) flush_clears();
          flush_pstat_state();
          end_encoder();
          id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
          must_barrier_ = true;
          apply_pending_barrier(enc);
          uint64_t tgts[kPstatMaxActive] = {};
          const uint32_t nt = (uint32_t)std::min<size_t>(active_pstats_.size(), kPstatMaxActive);
          for (uint32_t i = 0; i < nt; i++) tgts[i] = active_pstats_[i].va;
          auto alloc_cb = [](void *ctx, size_t sz, size_t al, void **cpu) -> uint64_t {
            return static_cast<Uploader *>(ctx)->alloc(sz, al, cpu);
          };
          depth_bounds_count_pstat(queue_->device, queue_, enc, borrow<id<MTLTexture>>(gfx_.rts.dsv.texture),
                                   gfx_.rts.dsv.level, gfx_.rts.dsv.slice, gfx_.db_min, gfx_.db_max, x0, y0, x1, y1,
                                   tgts, nt, 0ull, 0u, alloc_cb, &up_);
          [enc endEncoding];
          pending_after_ |= MTLStageDispatch;
          pending_before_ |= MTLStageAll;
          pending_vis_ |= MTL4VisibilityOptionDevice;
          must_barrier_ = true;
        }
      }
      return;
    }
    flush_pstat_state();
    id<MTLComputePipelineState> dpso = get_pstat_draw_pso(queue_->device);
    if (!dpso) return;
    PstatDrawParams *dp = nullptr;
    const uint64_t dp_va = up_.alloc(sizeof(PstatDrawParams), 16, (void **)&dp);
    memset(dp, 0, sizeof(PstatDrawParams));
    const uint32_t nt = (uint32_t)std::min<size_t>(active_pstats_.size(), kPstatMaxActive);
    for (uint32_t i = 0; i < nt; i++) dp->targets[i] = active_pstats_[i].va;
    dp->num_targets = nt;
    dp->target_stride = active_pstats_[0].stride;
    dp->pred_va = pred_enabled_ ? pred_va_ : 0ull;
    dp->pred_op = pred_enabled_ ? pred_op_ : 0u;
    uint32_t eff_ib_len = gfx_.ib.size;
    dp->ib_va = (ci && gfx_.ib.va) ? vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, &eff_ib_len) : 0ull;
    dp->ib_size = dp->ib_va ? eff_ib_len : 0u;
    dp->isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u;
    dp->prim = raw_prim;
    dp->cut_mode = cut_mode;
    dp->indexed = ci ? 1u : 0u;
    dp->in_count = cnt;
    dp->instances = inst;
    dp->start_loc = ci ? ci->start_index : c->start_vertex;
    dp->flags = fl;
    dp->est_ps_quad = est_q;
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:dpso];
    [queue_->aux_args setAddress:dp_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    const uint32_t draw_tg = dp->indirect ? std::min<uint32_t>(64u, std::max<uint32_t>(1u, dp->max_count)) : 1u;
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(draw_tg, 1, 1)];
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void note_pstat_dispatch(const d3dmtl_cmd_dispatch *c) {
    if (active_pstats_.empty() || !cmp_.pso || !c->x || !c->y || !c->z) return;
    const uint64_t tg = (uint64_t)cmp_.pso->threads.width * (uint64_t)cmp_.pso->threads.height *
                        (uint64_t)cmp_.pso->threads.depth;
    const uint64_t inv = (uint64_t)c->x * (uint64_t)c->y * (uint64_t)c->z * tg;
    if (!pred_enabled_) {
      for (auto &e : active_pstats_) {
        e.pending[10] += inv;
        e.dirty = true;
      }
      return;
    }
    flush_pstat_state();
    id<MTLComputePipelineState> apso = get_pstat_add_pso(queue_->device);
    if (!apso) return;
    PstatAddParams *ap = nullptr;
    const uint64_t ap_va = up_.alloc(sizeof(PstatAddParams), 16, (void **)&ap);
    memset(ap, 0, sizeof(PstatAddParams));
    const uint32_t nt = (uint32_t)std::min<size_t>(active_pstats_.size(), kPstatMaxActive);
    for (uint32_t i = 0; i < nt; i++) ap->targets[i] = active_pstats_[i].va;
    ap->num_targets = nt;
    ap->target_stride = active_pstats_[0].stride;
    ap->pred_va = pred_va_;
    ap->pred_op = pred_op_;
    ap->delta[10] = inv;
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:apso];
    [queue_->aux_args setAddress:ap_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void note_pstat_ei(const d3dmtl_cmd_execute_indirect *c) {
    if (active_pstats_.empty() || !c->max_count || !c->args_va) return;
    const bool is_disp = (c->kind == D3DMTL_EI_DISPATCH);
    if (!is_disp && c->kind != D3DMTL_EI_DRAW && c->kind != D3DMTL_EI_DRAW_INDEXED) return;
    if (is_disp && !cmp_.pso) return;
    flush_pstat_state();
    id<MTLComputePipelineState> dpso = get_pstat_draw_pso(queue_->device);
    if (!dpso) return;
    PstatDrawParams *dp = nullptr;
    const uint64_t dp_va = up_.alloc(sizeof(PstatDrawParams), 16, (void **)&dp);
    memset(dp, 0, sizeof(PstatDrawParams));
    const uint32_t nt = (uint32_t)std::min<size_t>(active_pstats_.size(), kPstatMaxActive);
    for (uint32_t i = 0; i < nt; i++) dp->targets[i] = active_pstats_[i].va;
    dp->num_targets = nt;
    dp->target_stride = active_pstats_[0].stride;
    dp->pred_va = pred_enabled_ ? pred_va_ : 0ull;
    dp->pred_op = pred_enabled_ ? pred_op_ : 0u;
    dp->args_va = c->args_va;
    dp->count_va = c->count_va;
    dp->indirect = 1u;
    dp->max_count = c->max_count;
    dp->stride = c->stride;
    dp->action_offset = c->action_offset;
    dp->has_ib_arg = c->has_ib_arg;
    dp->ib_offset = c->ib_offset;
    if (is_disp) {
      dp->flags = kPstatFlagDispatch;
      dp->cs_threads = (uint32_t)(cmp_.pso->threads.width * cmp_.pso->threads.height * cmp_.pso->threads.depth);
    } else {
      uint32_t eff_ib_len = gfx_.ib.size;
      dp->ib_va = (c->kind == D3DMTL_EI_DRAW_INDEXED && gfx_.ib.va)
                      ? vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, &eff_ib_len)
                      : 0ull;
      dp->ib_size = dp->ib_va ? eff_ib_len : 0u;
      dp->isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u;
      dp->prim = c->primitive;
      dp->cut_mode = gfx_.pso ? gfx_.pso->ib_strip_cut : 0u;
      dp->indexed = c->kind == D3DMTL_EI_DRAW_INDEXED ? 1u : 0u;
      dp->flags = pstat_flags_for_gfx();
      dp->est_ps_quad = pstat_est_ps_quad();
    }
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:dpso];
    [queue_->aux_args setAddress:dp_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    const uint32_t ei_tg = std::min<uint32_t>(64u, std::max<uint32_t>(1u, dp->max_count));
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(ei_tg, 1, 1)];
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void resolve_queries(const d3dmtl_cmd_resolve_queries *c) {
    if (!c->count) return;
    pred_cache_valid_ = false;
    if (c->binary == D3DMTL_RESOLVE_PSTAT_GS || c->binary == D3DMTL_RESOLVE_PSTAT1_GS) {
      if (!rq_pending_.empty()) flush_resolves();
      id<MTLBuffer> src = borrow<id<MTLBuffer>>(c->src), dst = borrow<id<MTLBuffer>>(c->dst);
      id<MTLComputePipelineState> pso = get_pstat_patch_gs_pso(queue_->device);
      if (!src || !dst || !pso) return;
      const uint32_t dstride = c->binary == D3DMTL_RESOLVE_PSTAT1_GS ? 112u : 88u;
      PstatPatchGsParams *pp = nullptr;
      const uint64_t pp_va = up_.alloc(sizeof(PstatPatchGsParams), 16, (void **)&pp);
      *pp = {src.gpuAddress + c->src_offset, dst.gpuAddress + c->dst_offset, c->count, dstride};
      end_encoder();
      id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
      must_barrier_ = true;
      apply_pending_barrier(enc);
      [enc setComputePipelineState:pso];
      [queue_->aux_args setAddress:pp_va atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      const uint32_t tg = std::min<uint32_t>(64u, std::max<uint32_t>(1u, c->count));
      [enc dispatchThreads:MTLSizeMake(c->count, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
      [enc endEncoding];
      pending_after_ |= MTLStageDispatch;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      return;
    }
    if (query_defer_) {
      if ((c->binary & D3DMTL_RESOLVE_TIMESTAMP) && ts_resolve_pending_.size() >= 512 && kind_ != Kind::None)
        end_encoder();
      rq_pending_.push_back(*c);
      return;
    }
    if (vis_state_.has_pending() && !(c->binary & D3DMTL_RESOLVE_TIMESTAMP))
      flush_vis_accum(true);
    resolve_batch(c, 1, false);
  }
  void resolve_batch(const d3dmtl_cmd_resolve_queries *cmds, size_t count, bool defer_bar = false) {
    static const uint64_t gpu_ts_freq = [queue_->device->mtl queryTimestampFrequency];
    const uint32_t freq_lo = (uint32_t)(gpu_ts_freq & 0xffffffffu);
    const uint32_t freq_hi = (uint32_t)(gpu_ts_freq >> 32);
    struct Prepared {
      ResolveItem item;
      bool is_ts;
    };
    std::vector<Prepared> prep;
    prep.reserve(count);
    bool any_ts = false;
    bool any_occ = false;
    for (size_t k = 0; k < count; k++) {
      const auto &c = cmds[k];
      if (!c.count) continue;
      id<MTLBuffer> src = borrow<id<MTLBuffer>>(c.src), dst = borrow<id<MTLBuffer>>(c.dst);
      if (!src || !dst || c.dst_offset + (uint64_t)c.count * 8 > dst.length) continue;
      const bool is_ts = (c.binary & D3DMTL_RESOLVE_TIMESTAMP) != 0;
      any_ts |= is_ts;
      any_occ |= !is_ts;
      uint32_t bin = is_ts ? D3DMTL_RESOLVE_TIMESTAMP : (c.binary ? 1u : 0u);
      if (!is_ts && occ_fake_) bin |= 2u;
      prep.push_back({{src.gpuAddress + c.src_offset, dst.gpuAddress + c.dst_offset, c.count, bin, freq_lo, freq_hi}, is_ts});
    }
    if (prep.empty()) return;
    g_query_resolves += prep.size();

    if (any_ts && (!ts_resolve_pending_.empty() || !ts_bcast_pending_.empty())) end_encoder();
    if (kind_ != Kind::Compute) must_barrier_ = true;
    id<MTL4ComputeCommandEncoder> enc = compute();
    if (!cmp_synced_queue_) {
      if (any_ts) {
        const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                               MTLStageDispatch | MTLStageBlit | rt_stages();
        [enc barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
        cmp_synced_queue_ = true;
        unsynced_render_ = false;
      } else {
        [enc barrierAfterQueueStages:MTLStageFragment | MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
      }
    }
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    size_t pos = 0;
    while (pos < prep.size()) {
      size_t end = pos + 1;

      while (end < prep.size() && (end - pos) < 256) {
        const auto &cur = prep[end];
        const uint64_t c_len = (uint64_t)cur.item.n * 8;
        bool clash = false;
        for (size_t j = pos; j < end; j++) {
          const auto &prev = prep[j];
          const uint64_t p_len = (uint64_t)prev.item.n * 8;

          if (ranges_overlap(cur.item.dst, c_len, prev.item.dst, p_len) ||
              ranges_overlap(cur.item.dst, c_len, prev.item.src, p_len) ||
              ranges_overlap(cur.item.src, c_len, prev.item.dst, p_len) ||
              ((!prev.is_ts || !cur.is_ts) && ranges_overlap(cur.item.src, c_len, prev.item.src, p_len))) {
            clash = true;
            break;
          }
        }
        if (clash) break;
        end++;
      }
      const size_t n = end - pos;
      void *cpu = nullptr;
      const uint64_t base = up_.alloc(sizeof(ResolveItem) * n, 16, &cpu);
      auto *out = static_cast<ResolveItem *>(cpu);
      for (size_t j = 0; j < n; j++) out[j] = prep[pos + j].item;
      [queue_->aux_args setAddress:base atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      if (n == 1 && prep[pos].item.n <= 64) {
        [enc setComputePipelineState:queue_->resolve_queries];
        [enc dispatchThreads:MTLSizeMake(prep[pos].item.n, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(prep[pos].item.n, 1, 1)];
      } else {
        [enc setComputePipelineState:queue_->resolve_queries_batch];
        [enc dispatchThreadgroups:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
      }
      if (defer_bar && end == prep.size()) {
        note_cmp_stage(MTLStageDispatch);
        clear_uav_pending_ = true;
        clear_uav_last_dst_ = 0;
        clear_uav_stage_ |= MTLStageDispatch;
      } else {
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
        note_cmp_barrier(MTLStageDispatch, st);
      }
      pos = end;
    }
    [enc setArgumentTable:queue_->args];
    if (any_occ) must_barrier_ = true;
    cmp_.pso_dirty = true;
  }

  void clear_uav(const d3dmtl_cmd_clear_uav *c) {
    if (clear_uav_pending_ && c->dst == clear_uav_last_dst_) flush_clear_uav_barrier();
    MTLStages st = 0;
    if (!clear_uav_impl(c, &st)) return;

    clear_uav_pending_ = true;
    clear_uav_last_dst_ = c->dst;
    clear_uav_stage_ |= st;
  }

  void flush_clear_uav_barrier() {
    if (!clear_uav_pending_) return;
    const MTLStages after_st = (cmp_barrier_scope_ && clear_uav_stage_) ? clear_uav_stage_ : (MTLStageDispatch | MTLStageBlit);
    clear_uav_pending_ = false;
    clear_uav_last_dst_ = 0;
    clear_uav_stage_ = 0;
    if (kind_ == Kind::Compute) {
      const MTLStages st = MTLStageDispatch | MTLStageBlit;
      [compute_ barrierAfterEncoderStages:after_st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      sum_->barriers++;
      note_cmp_barrier(after_st, st);
    }
    pending_after_ |= after_st;
    pending_before_ |= MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile;
    pending_vis_ |= MTL4VisibilityOptionDevice;
  }
  bool clear_uav_pending_ = false;
  d3dmtl_handle clear_uav_last_dst_ = 0;
  MTLStages clear_uav_stage_ = 0;

  static int unpack_clear_uav_pattern(MTLPixelFormat fmt, const uint8_t pat[16], bool zero, uint32_t uval[4], float fval[4]) {
    uval[0] = uval[1] = uval[2] = uval[3] = 0;
    fval[0] = fval[1] = fval[2] = fval[3] = 0.0f;
    if (zero) {
      switch (fmt) {
      case MTLPixelFormatR8Uint: case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatR32Uint:
      case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG32Uint:
      case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA32Uint:
        return 1;
      case MTLPixelFormatR8Sint: case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatR32Sint:
      case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Sint:
      case MTLPixelFormatRGBA32Sint:
        return 2;
      case MTLPixelFormatA8Unorm:
      case MTLPixelFormatR8Unorm: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatBGRA8Unorm:
      case MTLPixelFormatR8Snorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRGBA8Snorm:
      case MTLPixelFormatR16Unorm: case MTLPixelFormatRG16Unorm: case MTLPixelFormatRGBA16Unorm:
      case MTLPixelFormatR16Snorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRGBA16Snorm:
      case MTLPixelFormatR16Float: case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA16Float:
      case MTLPixelFormatR32Float: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA32Float:
      case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB10A2Unorm:
        return 0;
      default:
        return -1;
      }
    }
    auto rd_u16 = [&](int i) { uint16_t v; memcpy(&v, pat + i * 2, 2); return v; };
    auto rd_u32 = [&](int i) { uint32_t v; memcpy(&v, pat + i * 4, 4); return v; };
    auto rd_f16 = [&](int i) { _Float16 v; memcpy(&v, pat + i * 2, 2); return (float)v; };
    auto rd_f32 = [&](int i) { float v; memcpy(&v, pat + i * 4, 4); return v; };
    switch (fmt) {
    case MTLPixelFormatR8Uint:      uval[0] = pat[0]; return 1;
    case MTLPixelFormatRG8Uint:     uval[0] = pat[0]; uval[1] = pat[1]; return 1;
    case MTLPixelFormatRGBA8Uint:   for (int i = 0; i < 4; i++) uval[i] = pat[i]; return 1;
    case MTLPixelFormatR16Uint:     uval[0] = rd_u16(0); return 1;
    case MTLPixelFormatRG16Uint:    uval[0] = rd_u16(0); uval[1] = rd_u16(1); return 1;
    case MTLPixelFormatRGBA16Uint:  for (int i = 0; i < 4; i++) uval[i] = rd_u16(i); return 1;
    case MTLPixelFormatR32Uint:     uval[0] = rd_u32(0); return 1;
    case MTLPixelFormatRG32Uint:    uval[0] = rd_u32(0); uval[1] = rd_u32(1); return 1;
    case MTLPixelFormatRGBA32Uint:  for (int i = 0; i < 4; i++) uval[i] = rd_u32(i); return 1;
    case MTLPixelFormatR8Sint:      uval[0] = (uint32_t)(int32_t)(int8_t)pat[0]; return 2;
    case MTLPixelFormatRG8Sint:     uval[0] = (uint32_t)(int32_t)(int8_t)pat[0]; uval[1] = (uint32_t)(int32_t)(int8_t)pat[1]; return 2;
    case MTLPixelFormatRGBA8Sint:   for (int i = 0; i < 4; i++) uval[i] = (uint32_t)(int32_t)(int8_t)pat[i]; return 2;
    case MTLPixelFormatR16Sint:     uval[0] = (uint32_t)(int32_t)(int16_t)rd_u16(0); return 2;
    case MTLPixelFormatRG16Sint:    uval[0] = (uint32_t)(int32_t)(int16_t)rd_u16(0); uval[1] = (uint32_t)(int32_t)(int16_t)rd_u16(1); return 2;
    case MTLPixelFormatRGBA16Sint:  for (int i = 0; i < 4; i++) uval[i] = (uint32_t)(int32_t)(int16_t)rd_u16(i); return 2;
    case MTLPixelFormatR32Sint:     uval[0] = rd_u32(0); return 2;
    case MTLPixelFormatRG32Sint:    uval[0] = rd_u32(0); uval[1] = rd_u32(1); return 2;
    case MTLPixelFormatRGBA32Sint:  for (int i = 0; i < 4; i++) uval[i] = rd_u32(i); return 2;
    case MTLPixelFormatA8Unorm:     fval[3] = pat[0] / 255.0f; return 0;
    case MTLPixelFormatR8Unorm:     fval[0] = pat[0] / 255.0f; return 0;
    case MTLPixelFormatRG8Unorm:    fval[0] = pat[0] / 255.0f; fval[1] = pat[1] / 255.0f; return 0;
    case MTLPixelFormatRGBA8Unorm:  for (int i = 0; i < 4; i++) fval[i] = pat[i] / 255.0f; return 0;
    case MTLPixelFormatR16Unorm:    fval[0] = rd_u16(0) / 65535.0f; return 0;
    case MTLPixelFormatRG16Unorm:   fval[0] = rd_u16(0) / 65535.0f; fval[1] = rd_u16(1) / 65535.0f; return 0;
    case MTLPixelFormatRGBA16Unorm: for (int i = 0; i < 4; i++) fval[i] = rd_u16(i) / 65535.0f; return 0;
    case MTLPixelFormatR16Float:
      if ((rd_u16(0) & 0x7c00u) == 0x7c00u && (rd_u16(0) & 0x03ffu) != 0) return -1;
      fval[0] = rd_f16(0); return 0;
    case MTLPixelFormatRG16Float:
      for (int i = 0; i < 2; i++) if ((rd_u16(i) & 0x7c00u) == 0x7c00u && (rd_u16(i) & 0x03ffu) != 0) return -1;
      fval[0] = rd_f16(0); fval[1] = rd_f16(1); return 0;
    case MTLPixelFormatRGBA16Float:
      for (int i = 0; i < 4; i++) if ((rd_u16(i) & 0x7c00u) == 0x7c00u && (rd_u16(i) & 0x03ffu) != 0) return -1;
      for (int i = 0; i < 4; i++) fval[i] = rd_f16(i);
      return 0;
    case MTLPixelFormatR32Float:
      if ((rd_u32(0) & 0x7f800000u) == 0x7f800000u && (rd_u32(0) & 0x007fffffu) != 0) return -1;
      fval[0] = rd_f32(0); return 0;
    case MTLPixelFormatRG32Float:
      for (int i = 0; i < 2; i++) if ((rd_u32(i) & 0x7f800000u) == 0x7f800000u && (rd_u32(i) & 0x007fffffu) != 0) return -1;
      fval[0] = rd_f32(0); fval[1] = rd_f32(1); return 0;
    case MTLPixelFormatRGBA32Float:
      for (int i = 0; i < 4; i++) if ((rd_u32(i) & 0x7f800000u) == 0x7f800000u && (rd_u32(i) & 0x007fffffu) != 0) return -1;
      for (int i = 0; i < 4; i++) fval[i] = rd_f32(i);
      return 0;
    default: return -1;
    }
  }

  void sync_before_blit_clear(id<MTL4ComputeCommandEncoder> enc) {
    if (cmp_barrier_scope_ && cmp_uav_needs_blit_sync_) {
      [enc barrierAfterEncoderStages:cmp_uav_needs_blit_sync_ beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
      sum_->barriers++;
      note_cmp_barrier(cmp_uav_needs_blit_sync_, MTLStageBlit);
    }
  }

  bool clear_uav_impl(const d3dmtl_cmd_clear_uav *c, MTLStages *stage_out) {
    uint32_t ps = std::max<uint32_t>(1, std::min<uint32_t>(c->pattern_size, 16));
    const uint32_t nrects = c->h.size > sizeof(*c) ? (uint32_t)((c->h.size - sizeof(*c)) / 16u) : 0u;
    const int32_t *rects = nrects ? reinterpret_cast<const int32_t *>(c + 1) : nullptr;
    if (!c->is_texture) {
      if (!c->size) return false;
      id<MTLBuffer> dst = borrow<id<MTLBuffer>>(c->dst);
      id<MTL4ComputeCommandEncoder> enc = compute();
      sync_before_blit_clear(enc);
      bool same = true;
      for (uint32_t i = 1; i < ps; i++) same &= c->pattern[i] == c->pattern[0];
      auto clear_buf_range = [&](uint64_t boff, uint64_t bsz) {
        if (!bsz) return;
        if (pred_enabled_) {
          if (encode_pred_clear_uav_buf(queue_->device, queue_, enc, dst.gpuAddress + boff, bsz, c->pattern, ps,
                                        pred_va_, pred_op_,
                                        ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                          return up_.alloc_in(sz, al, cpu, buf, off);
                                        })) {
            cmp_.pso_dirty = true;
            return;
          }
        }
        if (same) {
          [enc fillBuffer:dst range:NSMakeRange(boff, bsz) value:c->pattern[0]];
        } else {
          uint64_t block = std::min<uint64_t>(bsz, (1u << 20) / ps * ps);
          id<MTLBuffer> src = nil;
          uint64_t off = 0;
          pattern_block(c, block, &src, &off);
          for (uint64_t done = 0; done < bsz; done += block)
            [enc copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:boff + done
                           size:std::min<uint64_t>(block, bsz - done)];
        }
      };
      if (nrects) {
        const uint64_t es = c->width ? (uint64_t)c->width : (uint64_t)ps;
        const uint64_t max_elems = c->size / es;
        for (uint32_t r = 0; r < nrects; r++) {
          int32_t x0 = std::max<int32_t>(0, rects[r * 4 + 0]);
          int32_t x1 = std::min<int32_t>((int32_t)std::min<uint64_t>(max_elems, (uint64_t)INT32_MAX), rects[r * 4 + 2]);
          int32_t y0 = rects[r * 4 + 1], y1 = rects[r * 4 + 3];
          if (x1 <= x0 || y1 <= y0 || y0 >= 1 || y1 <= 0) continue;
          clear_buf_range(c->offset + (uint64_t)x0 * es, (uint64_t)(x1 - x0) * es);
        }
      } else {
        clear_buf_range(c->offset, c->size);
      }
      note_cmp_stage(pred_enabled_ ? MTLStageDispatch : MTLStageBlit);
      cmp_had_blit_clear_ = true;
      *stage_out = pred_enabled_ ? MTLStageDispatch : MTLStageBlit;
      return true;
    }
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dst);
    erase_discarded_all(c->dst);
    if (pred_enabled_) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      sync_before_blit_clear(enc);
      if (encode_pred_clear_uav_tex(queue_->device, queue_, enc, c, tex, pred_va_, pred_op_,
                                    ^uint64_t(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
                                      return up_.alloc_in(sz, al, cpu, buf, off);
                                    })) {
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageBlit);
        note_cmp_stage(MTLStageDispatch);
        *stage_out = MTLStageBlit | MTLStageDispatch;
        return true;
      }
    }
    static const bool pass_clear = getenv("D3D12MTL_PASS_CLEAR") != nullptr;
    if (!nrects && pass_clear && clear_texture_by_pass(c, tex)) return false;
    uint64_t row = (uint64_t)c->width * ps, plane = row * c->height;
    bool zero = true;
    for (uint32_t i = 0; i < ps; i++) zero &= c->pattern[i] == 0;

    if (!nrects && zero && tex.buffer != nil && c->level == 0 && c->first_slice == 0 && c->num_slices <= 1 && c->depth <= 1) {
      const uint64_t bytes = (uint64_t)tex.bufferBytesPerRow * c->height;
      if (tex.bufferOffset + bytes <= tex.buffer.length) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        sync_before_blit_clear(enc);
        [enc fillBuffer:tex.buffer range:NSMakeRange(tex.bufferOffset, bytes) value:0];
        note_cmp_stage(MTLStageBlit);
        cmp_had_blit_clear_ = true;
        *stage_out = MTLStageBlit;
        return true;
      }
    }

    if (!nrects && clear_uav_cs_ > 0 && c->level == 0 && tex.buffer == nil && (tex.usage & MTLTextureUsageShaderWrite)) {
      const uint32_t ns = std::max<uint32_t>(1, c->num_slices);
      const uint32_t nd = std::max<uint32_t>(1, c->depth);
      const uint64_t texels = (uint64_t)c->width * c->height * nd * ns;
      int type_idx = -1;
      if (tex.textureType == MTLTextureType2D && c->first_slice == 0 && ns == 1) type_idx = 0;
      else if (tex.textureType == MTLTextureType2DArray) type_idx = 1;
      else if (tex.textureType == MTLTextureType3D) type_idx = 2;
      if (type_idx >= 0 && (clear_uav_cs_ >= 2 || !zero || texels >= 65536)) {
        struct ClearUavParams { uint32_t uval[4]; float fval[4]; uint32_t w, h, d, first_slice; };
        ClearUavParams cp = {};
        int elem_idx = unpack_clear_uav_pattern(tex.pixelFormat, c->pattern, zero, cp.uval, cp.fval);
        if (elem_idx >= 0) {
          id<MTLComputePipelineState> pso = clear_uav_cs_pipeline(queue_->device, type_idx, elem_idx);
          if (pso) {
            cp.w = c->width;
            cp.h = c->height;
            const uint32_t d3d_z = (nd > c->first_slice) ? std::min<uint32_t>(ns, nd - c->first_slice) : 0u;
            cp.d = (type_idx == 1) ? ns : d3d_z;
            cp.first_slice = c->first_slice;
            if (cp.d == 0) return true;
            void *pcpu = nullptr;
            uint64_t pva = up_.alloc(sizeof(cp), 16, &pcpu);
            memcpy(pcpu, &cp, sizeof(cp));
            id<MTL4ComputeCommandEncoder> enc = compute();
            [enc setComputePipelineState:pso];
            [queue_->aux_args setTexture:tex.gpuResourceID atIndex:0];
            [queue_->aux_args setAddress:pva atIndex:0];
            [enc setArgumentTable:queue_->aux_args];
            if (type_idx == 2) {
              [enc dispatchThreadgroups:MTLSizeMake((c->width + 7) / 8, (c->height + 7) / 8, (cp.d + 3) / 4)
                  threadsPerThreadgroup:MTLSizeMake(8, 8, 4)];
            } else {
              [enc dispatchThreadgroups:MTLSizeMake((c->width + 15) / 16, (c->height + 7) / 8, type_idx == 1 ? ns : 1)
                  threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            }
            [enc setArgumentTable:queue_->args];
            cmp_.pso_dirty = true;
            note_cmp_stage(MTLStageDispatch);
            g_clear_uav_cs++;
            *stage_out = MTLStageDispatch;
            return true;
          }
        }
      }
    }

    id<MTLBuffer> src = nil;
    uint64_t off = 0;
    if (zero)
      src = queue_->device->zeros(plane);
    else
      pattern_block(c, plane, &src, &off);
    id<MTL4ComputeCommandEncoder> enc = compute();
    sync_before_blit_clear(enc);
    const bool is_3d = tex.textureType == MTLTextureType3D;
    const uint32_t ns_raw = std::max<uint32_t>(1, c->num_slices);
    const uint32_t slice_start = is_3d ? 0u : c->first_slice;
    const uint32_t slice_cnt = is_3d ? 1u : ns_raw;
    const uint32_t z_start = is_3d ? c->first_slice : 0u;
    const uint32_t z_cnt = is_3d ? ((c->depth > c->first_slice) ? std::min<uint32_t>(ns_raw, c->depth - c->first_slice) : 0u)
                                 : std::max<uint32_t>(1, c->depth);
    if (nrects) {
      for (uint32_t r = 0; r < nrects; r++) {
        int32_t x0 = std::max<int32_t>(0, rects[r * 4 + 0]);
        int32_t y0 = std::max<int32_t>(0, rects[r * 4 + 1]);
        int32_t x1 = std::min<int32_t>((int32_t)c->width, rects[r * 4 + 2]);
        int32_t y1 = std::min<int32_t>((int32_t)c->height, rects[r * 4 + 3]);
        if (x1 <= x0 || y1 <= y0) continue;
        const uint32_t rw = (uint32_t)(x1 - x0), rh = (uint32_t)(y1 - y0);
        const uint64_t rrow = (uint64_t)rw * ps, rplane = rrow * rh;
        for (uint32_t s = 0; s < slice_cnt; s++)
          for (uint32_t z = 0; z < z_cnt; z++)
            [enc copyFromBuffer:src sourceOffset:off sourceBytesPerRow:rrow sourceBytesPerImage:rplane
                     sourceSize:MTLSizeMake(rw, rh, 1) toTexture:tex
               destinationSlice:slice_start + s destinationLevel:c->level destinationOrigin:MTLOriginMake(x0, y0, z_start + z)];
      }
    } else {
      for (uint32_t s = 0; s < slice_cnt; s++)
        for (uint32_t z = 0; z < z_cnt; z++)
          [enc copyFromBuffer:src sourceOffset:off sourceBytesPerRow:row sourceBytesPerImage:plane
                   sourceSize:MTLSizeMake(c->width, c->height, 1) toTexture:tex
             destinationSlice:slice_start + s destinationLevel:c->level destinationOrigin:MTLOriginMake(0, 0, z_start + z)];
    }
    note_cmp_stage(MTLStageBlit);
    cmp_had_blit_clear_ = true;
    *stage_out = MTLStageBlit;
    return true;
  }

  struct PendingClear {
    bool depth;
    d3dmtl_cmd_clear_rtv rtv;
    d3dmtl_cmd_clear_dsv dsv;
    std::vector<int32_t> rects;
  };
  std::vector<PendingClear> pclears_;
  std::vector<d3dmtl_handle> rc_tex_;

  static bool defer_clears() {
    static const bool on = getenv("D3D12MTL_NO_DEFER_CLEAR") == nullptr;
    return on;
  }

  bool copy_buf_aliases_clear(const d3dmtl_cmd_copy_buffer *c) const {
    id<MTLBuffer> sb = c->src ? borrow<id<MTLBuffer>>(c->src) : nil;
    id<MTLBuffer> db = c->dst ? borrow<id<MTLBuffer>>(c->dst) : nil;
    id<MTLHeap> sh = sb ? sb.heap : nil;
    id<MTLHeap> dh = db ? db.heap : nil;
    for (const auto &pc : pclears_) {
      const d3dmtl_handle th = pc.depth ? pc.dsv.dsv.texture : pc.rtv.texture;
      if (!th) continue;
      id<MTLTexture> t = borrow<id<MTLTexture>>(th);
      if (!t) continue;
      if (t.buffer != nil && (t.buffer == sb || t.buffer == db)) return true;
      id<MTLHeap> thp = t.heap;
      if (thp != nil && (thp == sh || thp == dh)) return true;
    }
    return false;
  }

  bool pclears_has_tex(d3dmtl_handle tex) const {
    if (!tex) return false;
    auto root_tex = [](id<MTLTexture> t) -> id<MTLTexture> {
      while (t && t.parentTexture) t = t.parentTexture;
      return t;
    };
    id<MTLTexture> target_root = root_tex(borrow<id<MTLTexture>>(tex));
    for (const auto &pc : pclears_) {
      const d3dmtl_handle pt = pc.depth ? pc.dsv.dsv.texture : pc.rtv.texture;
      if (pt == tex) return true;
      if (target_root && root_tex(borrow<id<MTLTexture>>(pt)) == target_root) return true;
    }
    return false;
  }

  bool keeps_pending_clears(const d3dmtl_cmd_header *h) const {
    switch (h->op) {
    case D3DMTL_CMD_BARRIER: case D3DMTL_CMD_CLEAR_RTV: case D3DMTL_CMD_CLEAR_DSV: case D3DMTL_CMD_SET_PSO:
    case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
    case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO:
    case D3DMTL_CMD_SET_RT_PSO:
    case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_DISCARD:
    case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION: case D3DMTL_CMD_WRITE_IMMEDIATE:
    case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH:
      return true;
    case D3DMTL_CMD_COPY_BUFFER:
      return !copy_buf_aliases_clear(reinterpret_cast<const d3dmtl_cmd_copy_buffer *>(h));
    case D3DMTL_CMD_RESOLVE_QUERIES:
      return query_defer_;
    case D3DMTL_CMD_DISPATCH:
      return smart_clear_flush_ && !pclears_from_prev_list_;
    case D3DMTL_CMD_DISPATCH_RAYS:
      return false;
    case D3DMTL_CMD_EXECUTE_INDIRECT:
      if (reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h)->kind == D3DMTL_EI_DISPATCH_RAYS) return false;
      if (smart_clear_flush_ && !pclears_from_prev_list_) return true;
      return reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h)->kind != D3DMTL_EI_DISPATCH;
    case D3DMTL_CMD_CLEAR_UAV:
      if (smart_clear_flush_ && !pclears_from_prev_list_) {
        auto *cu = reinterpret_cast<const d3dmtl_cmd_clear_uav *>(h);
        return !cu->is_texture || !pclears_has_tex(cu->dst);
      }
      return false;
    case D3DMTL_CMD_COPY_TEX_TO_TEX:
      if (smart_clear_flush_ && !pclears_from_prev_list_) {
        auto *ct = reinterpret_cast<const d3dmtl_cmd_copy_tex_tex *>(h);
        return !pclears_has_tex(ct->src) && !pclears_has_tex(ct->dst);
      }
      return false;
    case D3DMTL_CMD_COPY_TEX_TO_BUF:
    case D3DMTL_CMD_COPY_BUF_TO_TEX:
      if (smart_clear_flush_ && !pclears_from_prev_list_) {
        auto *ctb = reinterpret_cast<const d3dmtl_cmd_copy_tex_buf *>(h);
        return !pclears_has_tex(ctb->texture);
      }
      return false;
    case D3DMTL_CMD_FILL_U64:
      return is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h));
    default:
      return false;
    }
  }

  void apply_clear_barrier(id<MTL4RenderCommandEncoder> enc, bool skip_incoming, bool pure_load_clear) {
    if (skip_incoming && stage_barriers_ && !sync_all() && pure_load_clear) {
      encoders_++;
      sum_->encoders++;
      return;
    }
    const bool sparse = queue_->sparse_dirty.load(std::memory_order_acquire);
    if (pure_load_clear && stage_barriers_ && !sync_all() && encoders_ > 0 && !must_barrier_ && !sparse &&
        !(pending_vis_ & MTL4VisibilityOptionResourceAlias)) {
      const MTLStages kRender = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile;
      const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
      const MTLStages kAll = kRender | kComp;
      MTLStages q_after = pending_after_;
      if (unsynced_render_) q_after |= kRender;
      if (unsynced_compute_) q_after |= kComp;
      if (!list_synced_render_) q_after = kAll;
      encoders_++;
      sum_->encoders++;
      if (q_after) {
        const MTL4VisibilityOptions vis = pending_vis_ | MTL4VisibilityOptionDevice;
        sum_->barriers++;
        if ((q_after & kAll) == kAll) g_q_bar_all++;
        else g_q_bar_scoped++;
        [enc barrierAfterQueueStages:q_after beforeStages:MTLStageFragment | MTLStageTile visibilityOptions:vis];
        if (q_after & kComp) unsynced_compute_ = false;
      }
      pending_after_ = 0;
      pending_before_ = 0;
      pending_vs_trans_ = false;
      pending_vis_ = MTL4VisibilityOptionNone;
      unsynced_render_ = true;
      list_synced_render_ = true;
      return;
    }
    must_barrier_ = true;
    apply_pending_barrier(enc);
  }

  void mark_after_clear() {
    const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
    const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile | kComp;
    if (stage_barriers_ && !sync_all() && fine_barriers_) {
      pending_after_ |= MTLStageFragment | MTLStageTile;
      pending_before_ |= kAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      app_barrier_ = true;
      unsynced_render_ = true;
      list_synced_render_ = true;
      must_barrier_ = false;
    } else {
      must_barrier_ = true;
    }
  }

  void flush_clears(int why = -1) {
    std::vector<PendingClear> list;
    list.swap(pclears_);
    pclears_from_prev_list_ = false;
    if (profile_on() && !list.empty()) g_clear_why[why >= 0 ? why : std::min<uint32_t>(cur_op_, 60)] += (uint32_t)list.size();

    d3dmtl_handle seen_tex[64];
    uint32_t seen_n = 0;
    auto check_and_mark = [&](d3dmtl_handle th) -> bool {
      for (uint32_t s = 0; s < seen_n; s++)
        if (seen_tex[s] == th) return true;
      if (seen_n < 64u) seen_tex[seen_n++] = th;
      return false;
    };
    bool first_clear = true;
    std::vector<bool> done(list.size());
    for (size_t i = 0; i < list.size(); i++) {
      if (done[i]) continue;
      done[i] = true;
      if (list[i].depth || !clear_batch() || list[i].rtv.num_rects || list[i].rtv.layers > 1) {
        const d3dmtl_handle th = list[i].depth ? list[i].dsv.dsv.texture : list[i].rtv.texture;
        const bool dup = check_and_mark(th);
        const bool skip_in = !first_clear && !dup;
        first_clear = false;
        if (list[i].depth) clear_dsv_slice(&list[i].dsv, nullptr, 0, skip_in);
        else if (list[i].rtv.layers > 1 && !list[i].rtv.num_rects && list[i].rtv.slice == 0) clear_rtv_layered(&list[i].rtv, skip_in);
        else clear_rtv_slice(&list[i].rtv, list[i].rtv.slice, list[i].rects.empty() ? nullptr : list[i].rects.data(), 0, skip_in);
        continue;
      }
      const d3dmtl_cmd_clear_rtv *group[D3DMTL_MAX_RTS] = {&list[i].rtv};
      uint32_t n = 1;
      id<MTLTexture> t0 = borrow<id<MTLTexture>>(list[i].rtv.texture);
      const NSUInteger w0 = std::max<NSUInteger>(1, t0.width >> list[i].rtv.level), h0 = std::max<NSUInteger>(1, t0.height >> list[i].rtv.level);
      for (size_t j = i + 1; j < list.size() && n < D3DMTL_MAX_RTS; j++) {
        if (done[j] || list[j].depth || list[j].rtv.num_rects || list[j].rtv.layers > 1) continue;
        id<MTLTexture> t = borrow<id<MTLTexture>>(list[j].rtv.texture);
        bool fits = std::max<NSUInteger>(1, t.width >> list[j].rtv.level) == w0 && std::max<NSUInteger>(1, t.height >> list[j].rtv.level) == h0 &&
                    t.sampleCount == t0.sampleCount;
        for (uint32_t k = 0; k < n && fits; k++) fits = group[k]->texture != list[j].rtv.texture;
        if (!fits) continue;
        done[j] = true;
        group[n++] = &list[j].rtv;
      }
      bool any_dup = false;
      for (uint32_t k = 0; k < n; k++) any_dup |= check_and_mark(group[k]->texture);
      const bool skip_in = !first_clear && !any_dup;
      first_clear = false;
      if (n == 1) { clear_rtv_slice(group[0], group[0]->slice, nullptr, 0, skip_in); continue; }
      end_encoder();
      MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
      for (uint32_t k = 0; k < n; k++) {
        id<MTLTexture> t = borrow<id<MTLTexture>>(group[k]->texture);
        pass.colorAttachments[k].texture = t;
        pass.colorAttachments[k].level = group[k]->level;
        if (t.textureType == MTLTextureType3D) pass.colorAttachments[k].depthPlane = group[k]->slice;
        else pass.colorAttachments[k].slice = group[k]->slice;
        pass.colorAttachments[k].loadAction = MTLLoadActionClear;
        pass.colorAttachments[k].storeAction = MTLStoreActionStore;
        pass.colorAttachments[k].clearColor = clear_color(t.pixelFormat, group[k]->color);
      }
      id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
      g_enc_site[3]++;
      if (profile_on()) g_clears_batched += n - 1;
      apply_clear_barrier(enc, skip_in, true);
      [enc endEncoding];
      mark_after_clear();
    }
  }

  static bool clear_batch() { return live_value("D3D12MTL_CLEAR_BATCH", 1) != 0; }

  static bool layered_clear_on() { return live_value("D3D12MTL_LAYERED_CLEAR", 1) != 0; }
  static uint32_t tex_max_layers(id<MTLTexture> t, uint32_t level) {
    if (t.textureType == MTLTextureType3D) return (uint32_t)std::max<NSUInteger>(1, t.depth >> level);
    const uint32_t mult = (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray) ? 6u : 1u;
    return (uint32_t)(t.arrayLength * mult);
  }

  void defer(const PendingClear &pc) {

    for (auto it = pclears_.begin(); it != pclears_.end(); ++it) {
      bool same = it->depth == pc.depth &&
                  (pc.depth ? it->dsv.dsv.texture == pc.dsv.dsv.texture && it->dsv.dsv.level == pc.dsv.dsv.level &&
                                  it->dsv.dsv.slice == pc.dsv.dsv.slice
                            : it->rtv.texture == pc.rtv.texture && it->rtv.level == pc.rtv.level && it->rtv.slice == pc.rtv.slice &&
                                  std::max<uint32_t>(1, it->rtv.layers) == std::max<uint32_t>(1, pc.rtv.layers));
      if (same && !pc.depth && pc.rtv.num_rects) continue;
      if (same) {
        if (pc.depth) {
          PendingClear m = pc;
          if (!(pc.dsv.flags & D3DMTL_CLEAR_DEPTH) && (it->dsv.flags & D3DMTL_CLEAR_DEPTH)) {
            m.dsv.flags |= D3DMTL_CLEAR_DEPTH;
            m.dsv.depth = it->dsv.depth;
          }
          if (!(pc.dsv.flags & D3DMTL_CLEAR_STENCIL) && (it->dsv.flags & D3DMTL_CLEAR_STENCIL)) {
            m.dsv.flags |= D3DMTL_CLEAR_STENCIL;
            m.dsv.stencil = it->dsv.stencil;
          }
          pclears_.erase(it);
          pclears_.push_back(m);
          return;
        }

        pclears_.erase(it);
        defer(pc);
        return;
      }
    }
    pclears_.push_back(pc);
  }

  static bool rects_whole(const d3dmtl_cmd_clear_rtv *c, id<MTLTexture> tex) {
    if (!c->num_rects) return true;
    const int32_t *rects = reinterpret_cast<const int32_t *>(c + 1);
    const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> c->level), lh = std::max<int64_t>(1, (int64_t)tex.height >> c->level);
    for (uint32_t i = 0; i < c->num_rects; i++)
      if (rects[i * 4] <= 0 && rects[i * 4 + 1] <= 0 && rects[i * 4 + 2] >= lw && rects[i * 4 + 3] >= lh) return true;
    return false;
  }

  void clear_rtv(const d3dmtl_cmd_clear_rtv *c) {
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
    if (pred_enabled_) {
      flush_clears();
      const uint32_t vals[4] = {3u, 1u, 0u, 0u};
      const uint64_t pred_ind = emit_pred_args(4, vals, false);
      for (uint32_t l = 0; l < std::max<uint32_t>(1, c->layers); l++)
        clear_rtv_slice(c, c->slice + l, reinterpret_cast<const int32_t *>(c + 1), pred_ind);
      return;
    }
    const bool whole = !c->num_rects || (clear_batch() && rects_whole(c, tex));
    const bool layered_ok = layered_clear_on() && whole && c->slice == 0 && c->layers > 1 && c->layers <= tex_max_layers(tex, c->level);

    if (defer_clears() && (c->layers <= 1 || layered_ok) && (whole || (clear_batch() && live_value("D3D12MTL_RECT_CLEAR_DEFER", 1) != 0))) {
      if (kind_ == Kind::Render) end_encoder();
      for (const auto &e : pclears_) {
        if (!e.depth && e.rtv.texture == c->texture && e.rtv.level == c->level &&
            (e.rtv.layers > 1 || layered_ok) &&
            (e.rtv.slice != c->slice || std::max<uint32_t>(1, e.rtv.layers) != std::max<uint32_t>(1, c->layers))) {
          flush_clears();
          break;
        }
      }
      PendingClear pc = {};
      pc.rtv = *c;
      if (whole) pc.rtv.num_rects = 0;
      else {
        const int32_t *r = reinterpret_cast<const int32_t *>(c + 1);
        pc.rects.assign(r, r + 4 * c->num_rects);
      }
      defer(pc);
      return;
    }
    flush_clears();
    if (layered_ok) {
      clear_rtv_layered(c);
      return;
    }
    if (profile_on()) {
      g_clear_why[63] += std::max<uint32_t>(1, c->layers);
      const int32_t *r = reinterpret_cast<const int32_t *>(c + 1);
      char k[160];
      snprintf(k, sizeof(k), "rtv %lux%lu fmt %lu layers %u rects %u first %d,%d-%d,%d", (unsigned long)(tex.width >> c->level),
               (unsigned long)(tex.height >> c->level), (unsigned long)tex.pixelFormat, c->layers, c->num_rects,
               c->num_rects ? r[0] : 0, c->num_rects ? r[1] : 0, c->num_rects ? r[2] : 0, c->num_rects ? r[3] : 0);
      { std::lock_guard<std::mutex> g(g_dl_lock); g_rc[k]++; }
      rc_tex_.push_back(c->texture);
    }
    for (uint32_t l = 0; l < std::max<uint32_t>(1, c->layers); l++) clear_rtv_slice(c, c->slice + l, reinterpret_cast<const int32_t *>(c + 1));
  }

  void draw_clear_rects(id<MTL4RenderCommandEncoder> enc, id<MTLRenderPipelineState> pso, id<MTLTexture> tex, uint32_t level,
                        const float color[4], const int32_t *rects, uint32_t num_rects, uint64_t pred_ind = 0) {
    const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> level), lh = std::max<int64_t>(1, (int64_t)tex.height >> level);
    [enc setRenderPipelineState:pso];
    [enc setViewport:(MTLViewport){0, 0, (double)lw, (double)lh, 0, 1}];
    void *cpu;
    uint64_t va = up_.alloc(16, 16, &cpu);
    const MTLClearColor cc = clear_color(tex.pixelFormat, color);
    const float col[4] = {(float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha};
    memcpy(cpu, col, 16);
    [queue_->aux_args setAddress:va atIndex:0];
    [enc setArgumentTable:queue_->aux_args atStages:MTLRenderStageFragment];
    for (uint32_t i = 0; i < num_rects; i++) {
      int64_t x0 = std::clamp<int64_t>(rects[i * 4], 0, lw), y0 = std::clamp<int64_t>(rects[i * 4 + 1], 0, lh);
      int64_t x1 = std::clamp<int64_t>(rects[i * 4 + 2], 0, lw), y1 = std::clamp<int64_t>(rects[i * 4 + 3], 0, lh);
      if (x1 <= x0 || y1 <= y0) continue;
      [enc setScissorRect:(MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}];
      if (pred_ind) [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:pred_ind];
      else [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
  }

  void clear_rtv_layered(const d3dmtl_cmd_clear_rtv *c, bool skip_in_bar = false) {
    erase_discarded_all(c->texture);
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].level = c->level;
    if (tex.textureType == MTLTextureType3D) pass.colorAttachments[0].depthPlane = 0;
    else pass.colorAttachments[0].slice = 0;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = clear_color(tex.pixelFormat, c->color);
    pass.renderTargetArrayLength = c->layers;
    id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
    g_enc_site[3]++;
    apply_clear_barrier(enc, skip_in_bar, true);
    [enc endEncoding];
    mark_after_clear();
  }

  void clear_rtv_slice(const d3dmtl_cmd_clear_rtv *c, uint32_t slice, const int32_t *rects = nullptr,
                       uint64_t pred_ind = 0, bool skip_in_bar = false) {
    erase_discarded(c->texture, c->level, slice);
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].level = c->level;
    if (tex.textureType == MTLTextureType3D)
      pass.colorAttachments[0].depthPlane = slice;
    else
      pass.colorAttachments[0].slice = slice;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = clear_color(tex.pixelFormat, c->color);

    const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> c->level), lh = std::max<int64_t>(1, (int64_t)tex.height >> c->level);
    bool whole = !pred_ind && (!c->num_rects || !rects);
    for (uint32_t i = 0; i < c->num_rects && !whole && !pred_ind; i++)
      whole = rects[i * 4] <= 0 && rects[i * 4 + 1] <= 0 && rects[i * 4 + 2] >= lw && rects[i * 4 + 3] >= lh;
    id<MTLRenderPipelineState> pso = whole ? nil : clear_pipeline(queue_->device, tex.pixelFormat, tex.sampleCount);
    if (!whole && pso) pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    else if (!whole) BERR("ClearRenderTargetView with rects: no clear pipeline for format %lu; clearing the whole view",
                          (unsigned long)tex.pixelFormat);
    id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
    g_enc_site[3]++;
    apply_clear_barrier(enc, skip_in_bar, whole && !pred_ind);
    const int32_t full_rect[4] = {0, 0, (int32_t)lw, (int32_t)lh};
    const int32_t *use_rects = (c->num_rects && rects) ? rects : full_rect;
    const uint32_t use_nrects = (c->num_rects && rects) ? c->num_rects : 1u;
    if (!whole && pso) draw_clear_rects(enc, pso, tex, c->level, c->color, use_rects, use_nrects, pred_ind);
    [enc endEncoding];
    mark_after_clear();
  }

  void clear_dsv(const d3dmtl_cmd_clear_dsv *c) {
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dsv.texture);
    const int32_t *rects = c->num_rects ? reinterpret_cast<const int32_t *>(c + 1) : nullptr;
    if (pred_enabled_) {
      flush_clears();
      const uint32_t vals[4] = {3u, 1u, 0u, 0u};
      const uint64_t pred_ind = emit_pred_args(4, vals, false);
      for (uint32_t l = 0; l < std::max<uint32_t>(1, c->dsv.layers); l++) {
        d3dmtl_cmd_clear_dsv one = *c;
        one.dsv.slice = c->dsv.slice + l;
        clear_dsv_slice(&one, rects, pred_ind);
      }
      return;
    }
    const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> c->dsv.level);
    const int64_t lh = std::max<int64_t>(1, (int64_t)tex.height >> c->dsv.level);
    bool whole = !c->num_rects || !rects;
    for (uint32_t i = 0; i < c->num_rects && !whole; i++)
      whole = rects[i * 4] <= 0 && rects[i * 4 + 1] <= 0 && rects[i * 4 + 2] >= lw && rects[i * 4 + 3] >= lh;
    if (whole && defer_clears() && c->dsv.layers <= 1) {
      if (kind_ == Kind::Render) end_encoder();
      PendingClear pc = {};
      pc.depth = true;
      pc.dsv = *c;
      pc.dsv.num_rects = 0;
      defer(pc);
      return;
    }
    flush_clears();
    if (profile_on()) {
      g_clear_why[63] += std::max<uint32_t>(1, c->dsv.layers);
      char k[96];
      snprintf(k, sizeof(k), "dsv layers %u flags %u rects %u", c->dsv.layers, c->flags, c->num_rects);
      std::lock_guard<std::mutex> g(g_dl_lock);
      g_rc[k]++;
    }
    for (uint32_t l = 0; l < std::max<uint32_t>(1, c->dsv.layers); l++) {
      d3dmtl_cmd_clear_dsv one = *c;
      one.dsv.slice = c->dsv.slice + l;
      if (whole) one.num_rects = 0;
      clear_dsv_slice(&one, whole ? nullptr : rects);
    }
  }

  void clear_dsv_slice(const d3dmtl_cmd_clear_dsv *c, const int32_t *rects = nullptr,
                       uint64_t pred_ind = 0, bool skip_in_bar = false) {
    erase_discarded(c->dsv.texture, c->dsv.level, c->dsv.slice);
    if (db_mask_valid_ && (c->flags & D3DMTL_CLEAR_DEPTH) && c->dsv.texture == db_mask_dsv_) db_mask_valid_ = false;
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dsv.texture);
    const bool partial = pred_ind != 0 || (c->num_rects > 0 && rects != nullptr);
    pass.depthAttachment.texture = tex;
    pass.depthAttachment.level = c->dsv.level;
    pass.depthAttachment.slice = c->dsv.slice;
    pass.depthAttachment.loadAction = (!partial && (c->flags & D3DMTL_CLEAR_DEPTH)) ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    double cd = std::clamp<double>(c->depth, 0.0, 1.0);
    if (is_d24_depth_texture(tex)) cd = std::floor(cd * 16777215.0 + 0.5) / 16777215.0;
    else if (tex.pixelFormat == MTLPixelFormatDepth16Unorm) {
      double q = std::floor(cd * 65535.0 + 0.5);
      cd = q <= 0.0 ? 0.0 : (q >= 65535.0 ? 1.0 : (q + 0.25) / 65535.0);
    }
    pass.depthAttachment.clearDepth = cd;
    if (c->has_stencil) {
      pass.stencilAttachment.texture = tex;
      pass.stencilAttachment.level = c->dsv.level;
      pass.stencilAttachment.slice = c->dsv.slice;
      pass.stencilAttachment.loadAction = (!partial && (c->flags & D3DMTL_CLEAR_STENCIL)) ? MTLLoadActionClear : MTLLoadActionLoad;
      pass.stencilAttachment.storeAction = MTLStoreActionStore;
      pass.stencilAttachment.clearStencil = c->stencil;
    }
    id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
    g_enc_site[4]++;
    apply_clear_barrier(enc, skip_in_bar, !partial);
    if (partial) {
      id<MTLRenderPipelineState> pso = dsv_clear_pipeline(queue_->device, tex.sampleCount);
      id<MTLDepthStencilState> dss = dsv_clear_state(queue_->device, c->flags);
      if (pso && dss) {
        const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> c->dsv.level);
        const int64_t lh = std::max<int64_t>(1, (int64_t)tex.height >> c->dsv.level);
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setStencilReferenceValue:c->stencil];
        [enc setViewport:(MTLViewport){0, 0, (double)lw, (double)lh, 0, 1}];
        void *cpu = nullptr;
        uint64_t va = up_.alloc(16, 16, &cpu);
        float z = (float)cd;
        memcpy(cpu, &z, 4);
        [queue_->aux_args setAddress:va atIndex:0];
        [enc setArgumentTable:queue_->aux_args atStages:MTLRenderStageVertex];
        const int32_t full_rect[4] = {0, 0, (int32_t)lw, (int32_t)lh};
        const int32_t *use_rects = (c->num_rects && rects) ? rects : full_rect;
        const uint32_t use_nrects = (c->num_rects && rects) ? c->num_rects : 1u;
        for (uint32_t i = 0; i < use_nrects; i++) {
          int64_t x0 = std::clamp<int64_t>(use_rects[i * 4], 0, lw), y0 = std::clamp<int64_t>(use_rects[i * 4 + 1], 0, lh);
          int64_t x1 = std::clamp<int64_t>(use_rects[i * 4 + 2], 0, lw), y1 = std::clamp<int64_t>(use_rects[i * 4 + 3], 0, lh);
          if (x1 <= x0 || y1 <= y0) continue;
          [enc setScissorRect:(MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}];
          if (pred_ind) [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:pred_ind];
          else [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
      }
    }
    [enc endEncoding];
    mark_after_clear();
  }

  void noattach_size(uint32_t *w, uint32_t *h) {
    *w = *h = 0;
    for (uint32_t i = 0; i < std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS); i++) {
      const float *v = gfx_.vps.vp[i];
      *w = std::max<uint32_t>(*w, (uint32_t)std::ceil(std::max(0.0f, v[0] + v[2])));
      *h = std::max<uint32_t>(*h, (uint32_t)std::ceil(std::max(0.0f, v[1] + v[3])));
    }
    *w = std::min<uint32_t>(*w, 16384);
    *h = std::min<uint32_t>(*h, 16384);
  }

  id<MTLTexture> resolve_a64_fbf_texture() {
    if (!gfx_.pso || !gfx_.pso->a64_fbf) return nil;
    if (!gfx_.root_args_cpu || gfx_.pso->a64_fbf_top + 8 > gfx_.root_size) return nil;
    uint64_t entry_va = 0;
    memcpy(&entry_va, gfx_.root_args_cpu + gfx_.pso->a64_fbf_top, 8);
    if (!entry_va) return nil;
    uint64_t uav_va = entry_va;
    if (gfx_.pso->a64_fbf_index >= 0) {
      uint64_t desc_va = entry_va + (uint64_t)gfx_.pso->a64_fbf_index * D3DMTL_DESCRIPTOR_SIZE;
      id<MTLBuffer> heap_buf = nil;
      uint64_t off = 0;
      if (!queue_->device->find_buffer(desc_va, &heap_buf, &off)) return nil;
      if (!heap_buf || heap_buf.storageMode != MTLStorageModeShared || off + sizeof(d3dmtl_descriptor) > heap_buf.length)
        return nil;
      const auto *desc = reinterpret_cast<const d3dmtl_descriptor *>(static_cast<const uint8_t *>(heap_buf.contents) + off);
      uav_va = desc->gpu_va;
    }
    return queue_->device->find_a64_texture(uav_va);
  }

  bool rt_size(uint32_t *w, uint32_t *h) {
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
      if (gfx_.rts.rt[i].texture) {
        id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
        *w = std::max<uint32_t>(1, (uint32_t)t.width >> gfx_.rts.rt[i].level);
        *h = std::max<uint32_t>(1, (uint32_t)t.height >> gfx_.rts.rt[i].level);
        return true;
      }
    }
    if (gfx_.rts.dsv.texture) {
      id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
      *w = std::max<uint32_t>(1, (uint32_t)t.width >> gfx_.rts.dsv.level);
      *h = std::max<uint32_t>(1, (uint32_t)t.height >> gfx_.rts.dsv.level);
      return true;
    }
    if (noattach_w_ && noattach_h_) {
      *w = noattach_w_;
      *h = noattach_h_;
      return true;
    }
    return false;
  }

  bool pass_uav_ = false;
  bool pass_drew_ = false;
  uint32_t pass_draws_ = 0;

  const int late_vertex_ = (int)live_value("D3D12MTL_LATE_VERTEX", 1);
  bool late_ready_ = false;
  const int late_force_ = (int)live_value("D3D12MTL_LATE_FORCE", 1);
  bool late_vs_barrier_ = false;
  bool late_vs_synced_ = true;
  bool late_vs_owed_ = false;
  const bool late_chain_ = live_value("D3D12MTL_LATE_CHAIN", 1) != 0;
  bool late_pass_ = false;

  static bool same_targets(const d3dmtl_cmd_set_render_targets &a, const d3dmtl_cmd_set_render_targets &b) {
    if (a.num_rts != b.num_rts || a.dsv_has_stencil != b.dsv_has_stencil) return false;
    if (memcmp(&a.dsv, &b.dsv, sizeof(a.dsv))) return false;
    for (uint32_t i = 0; i < a.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (memcmp(&a.rt[i], &b.rt[i], sizeof(a.rt[i]))) return false;
    return true;
  }

  static bool can_remap_targets(const d3dmtl_cmd_set_render_targets &want, const d3dmtl_cmd_set_render_targets &phys,
                                uint8_t out_map[D3DMTL_MAX_RTS], bool *out_dropped, uint8_t *out_conflict_mask) {
    if (want.dsv_has_stencil != phys.dsv_has_stencil) return false;
    if (memcmp(&want.dsv, &phys.dsv, sizeof(want.dsv)) != 0) return false;
    uint32_t phys_layers = 1, want_layers = 1;
    bool phys_any = phys.dsv.texture != 0, want_any = want.dsv.texture != 0;
    if (phys.dsv.texture) phys_layers = std::max<uint32_t>(phys_layers, phys.dsv.layers);
    if (want.dsv.texture) want_layers = std::max<uint32_t>(want_layers, want.dsv.layers);
    const uint32_t pn = std::min<uint32_t>(phys.num_rts, D3DMTL_MAX_RTS);
    const uint32_t wn = std::min<uint32_t>(want.num_rts, D3DMTL_MAX_RTS);
    for (uint32_t p = 0; p < pn; p++) {
      if (phys.rt[p].texture) {
        phys_any = true;
        phys_layers = std::max<uint32_t>(phys_layers, phys.rt[p].layers);
      }
    }
    for (uint32_t i = 0; i < wn; i++) {
      if (want.rt[i].texture) {
        want_any = true;
        want_layers = std::max<uint32_t>(want_layers, want.rt[i].layers);
      }
    }
    if (!phys_any || !want_any || want_layers != phys_layers) return false;
    bool used_phys[D3DMTL_MAX_RTS] = {};
    uint8_t map_arr[D3DMTL_MAX_RTS];
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) map_arr[i] = 0xff;
    for (uint32_t i = 0; i < wn; i++) {
      if (!want.rt[i].texture) continue;
      int found = -1;
      for (uint32_t p = 0; p < pn; p++) {
        if (!used_phys[p] && memcmp(&want.rt[i], &phys.rt[p], sizeof(want.rt[i])) == 0) {
          found = (int)p;
          break;
        }
      }
      if (found < 0) return false;
      used_phys[found] = true;
      map_arr[i] = (uint8_t)found;
    }
    bool dropped = false;
    for (uint32_t p = 0; p < pn; p++)
      if (phys.rt[p].texture && !used_phys[p]) { dropped = true; break; }
    uint8_t conflict_mask = 0;
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
      if (map_arr[i] != 0xff) continue;
      int slot = -1;
      for (uint32_t q = 0; q < D3DMTL_MAX_RTS; q++) {
        if (!used_phys[q] && (q >= pn || !phys.rt[q].texture)) { slot = (int)q; break; }
      }
      if (slot < 0) {
        for (uint32_t q = 0; q < D3DMTL_MAX_RTS; q++)
          if (!used_phys[q]) { slot = (int)q; break; }
        conflict_mask |= (uint8_t)(1u << i);
      }
      used_phys[slot] = true;
      map_arr[i] = (uint8_t)slot;
    }
    if (out_map) memcpy(out_map, map_arr, D3DMTL_MAX_RTS);
    if (out_dropped) *out_dropped = dropped;
    if (out_conflict_mask) *out_conflict_mask = conflict_mask;
    return true;
  }

  void apply_color_attachment_map(const uint8_t map_arr[D3DMTL_MAX_RTS]) {
    bool identity = true;
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++)
      if (map_arr[i] != i) { identity = false; break; }
    if (identity) {
      if (pass_remapped_) {
        [render_ setColorAttachmentMap:nil];
        pass_remapped_ = false;
      }
      return;
    }
    MTLLogicalToPhysicalColorAttachmentMap *m = [MTLLogicalToPhysicalColorAttachmentMap new];
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) [m setPhysicalIndex:map_arr[i] forLogicalIndex:i];
    [render_ setColorAttachmentMap:m];
    pass_remapped_ = true;
  }

  int scan_overwritten_before_read(const uint8_t *p, const uint8_t *end, d3dmtl_handle tex, bool is_depth,
                                   uint32_t level, uint32_t slice, bool &in_cur_pass) const {
    while (p < end) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end) return -1;
      if (in_cur_pass) {
        bool stays = false;
        switch (h->op) {
        case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH:
        case D3DMTL_CMD_SET_PSO: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
        case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_INDEX_BUFFER:
        case D3DMTL_CMD_SET_VERTEX_BUFFERS: case D3DMTL_CMD_SET_SO_TARGETS:
        case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF:
        case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK:
        case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION:
        case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE: case D3DMTL_CMD_NOP:
          stays = true; break;
        case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: {
          auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate_image *>(h);
          if (s->texture == tex) return -1;
          stays = (s->texture == 0 || s->texture == gfx_.vrs_image);
          break;
        }
        case D3DMTL_CMD_EXECUTE_INDIRECT: {
          uint32_t ek = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h)->kind;
          stays = ek != D3DMTL_EI_DISPATCH && ek != D3DMTL_EI_DISPATCH_RAYS;
          break;
        }
        case D3DMTL_CMD_FILL_U64:
          stays = is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h)); break;
        default: break;
        }
        if (stays) { p += h->size; continue; }
        in_cur_pass = false;
      }
      switch (h->op) {
      case D3DMTL_CMD_DISCARD: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_discard *>(h);
        if (c->texture == tex) {
          const bool has_sub = (c->pad & (1u << 31)) != 0;
          if (!has_sub || ((c->pad & 0xffu) == level && ((c->pad >> 8) & 0x7fffu) == slice)) return 1;
        }
        break;
      }
      case D3DMTL_CMD_CLEAR_RTV: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_clear_rtv *>(h);
        if (!is_depth && c->texture == tex && c->level == level && c->slice == slice && c->num_rects == 0) return 1;
        break;
      }
      case D3DMTL_CMD_CLEAR_DSV: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(h);
        if (is_depth && c->dsv.texture == tex && c->dsv.level == level && c->dsv.slice == slice &&
            (c->flags & D3DMTL_CLEAR_DEPTH))
          return 1;
        break;
      }
      case D3DMTL_CMD_BARRIER: case D3DMTL_CMD_SET_PSO: case D3DMTL_CMD_SET_RENDER_TARGETS:
      case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS: case D3DMTL_CMD_SET_ROOT_ARGS:
      case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS:
      case D3DMTL_CMD_SET_RT_PSO: case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION:
      case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS: case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_NOP:
      case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
        break;
      case D3DMTL_CMD_SET_SHADING_RATE_IMAGE: {
        auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate_image *>(h);
        if (s->texture == tex) return -1;
        break;
      }
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) return -1;
        break;
      default:
        return -1;
      }
      p += h->size;
    }
    return 0;
  }

  bool will_be_overwritten_before_read(d3dmtl_handle tex, bool is_depth, uint32_t level, uint32_t slice) const {
    if (!tex || !next_ || !end_) return false;
    bool in_cur_pass = true;
    int r = scan_overwritten_before_read(next_, end_, tex, is_depth, level, slice, in_cur_pass);
    if (r != 0) return r > 0;
    in_cur_pass = false;
    for (uint32_t i = 0; i < next_stream_count_; i++) {
      const uint8_t *sp = reinterpret_cast<const uint8_t *>((uintptr_t)next_streams_[i].data);
      if (!sp || !next_streams_[i].size) continue;
      r = scan_overwritten_before_read(sp, sp + next_streams_[i].size, tex, is_depth, level, slice, in_cur_pass);
      if (r != 0) return r > 0;
    }
    return false;
  }

  bool begin_render_pass() {
    if (profile_on() && encoders_ == 0 && last_list_render_ && !app_barrier_ && pclears_.empty()) {
      const auto &a = last_list_rts_, &b = gfx_.rts;
      bool same = a.num_rts == b.num_rts && !memcmp(&a.dsv, &b.dsv, sizeof(a.dsv)) &&
                  !memcmp(a.rt, b.rt, sizeof(a.rt[0]) * std::min<uint32_t>(a.num_rts, D3DMTL_MAX_RTS));
      if (same) g_render_merge_candidates++;
    }
    if (encoders_ == 0) last_list_render_ = false;
    if (kind_ == Kind::Render) end_encoder();
    pass_uav_ = false;
    pass_drew_ = false;
    pass_draws_ = 0;
    db_mask_bound_ = false;

    uint32_t pass_layers = 1;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (gfx_.rts.rt[i].texture) pass_layers = std::max<uint32_t>(pass_layers, gfx_.rts.rt[i].layers);
    if (gfx_.rts.dsv.texture) pass_layers = std::max<uint32_t>(pass_layers, gfx_.rts.dsv.layers);
    const uint8_t pso_rt_mask = (conformance_mode_on() && gfx_.pso) ? gfx_.pso->rt_mask : 0xffu;
    const PendingClear *rt_clear[D3DMTL_MAX_RTS] = {};
    const PendingClear *ds_clear = nullptr;
    std::vector<PendingClear> taken;
    if (!pclears_.empty()) {
      taken.reserve(pclears_.size());
      std::vector<PendingClear> rest;
      for (auto &pc : pclears_) {
        bool used = false;
        if (pc.depth) {
          const d3dmtl_rt_binding &b = gfx_.rts.dsv;
          used = b.texture && b.texture == pc.dsv.dsv.texture && b.level == pc.dsv.dsv.level &&
                 b.slice == pc.dsv.dsv.slice && b.layers <= 1;
        } else {
          const uint32_t pcl = std::max<uint32_t>(1, pc.rtv.layers);
          for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS && !used; i++) {
            if (!(pso_rt_mask & (1u << i))) continue;
            const d3dmtl_rt_binding &b = gfx_.rts.rt[i];
            const uint32_t bl = std::max<uint32_t>(1, b.layers);
            used = b.texture && b.texture == pc.rtv.texture && b.level == pc.rtv.level && b.slice == pc.rtv.slice &&
                   bl == pcl && (pcl <= 1 || pass_layers == pcl);
          }
        }
        (used ? taken : rest).push_back(pc);
      }
      pclears_.swap(rest);
      if (!smart_clear_flush_ || pclears_from_prev_list_) flush_clears(62);
      else if (pclears_.empty()) pclears_from_prev_list_ = false;
      for (auto &pc : taken) {
        if (pc.depth) { ds_clear = &pc; continue; }
        if (pc.rtv.num_rects) continue;
        const uint32_t pcl = std::max<uint32_t>(1, pc.rtv.layers);
        for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
          if (gfx_.rts.rt[i].texture == pc.rtv.texture && gfx_.rts.rt[i].level == pc.rtv.level &&
              gfx_.rts.rt[i].slice == pc.rtv.slice && std::max<uint32_t>(1, gfx_.rts.rt[i].layers) == pcl)
            rt_clear[i] = &pc;
      }
      sum_->deferred_clears += (uint32_t)taken.size();
    }
    if (profile_on() && !rc_tex_.empty()) {
      for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
        for (auto t : rc_tex_)
          if (gfx_.rts.rt[i].texture == t) g_rc_next_binds++;
      rc_tex_.clear();
    }
    if (tir_cov_active_) {
      end_encoder();
      MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
      pass.renderTargetWidth = tir_cov_w_;
      pass.renderTargetHeight = tir_cov_h_;
      pass.defaultRasterSampleCount = 4;
      msaa_apply_sample_positions(queue_->device->mtl, pass, 4, tir_cov_pos_);
      render_ = [cb_ renderCommandEncoderWithDescriptor:pass];
      noattach_w_ = tir_cov_w_;
      noattach_h_ = tir_cov_h_;
      noattach_has_depth_ = false;
      noattach_fbf_tex_ = nil;
      pass_bound_rt_mask_ = 0;
      pass_dummy_rt_mask_ = 0;
      pass_dummy_depth_ = false;
      pass_remapped_ = false;
      pass_dropped_rt_ = false;
      pass_has_dontcare_store_ = false;
      pass_msaa_pos_mode_ = tir_cov_pos_;
      sum_->render_encoders++;
      kind_ = Kind::Render;
      apply_pending_barrier(render_);
      [render_ setArgumentTable:queue_->args
                       atStages:MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject | MTLRenderStageMesh];
      last_use_db_emu_ = false;
      last_vp_reach_key_ = 0;
      gfx_.rts_dirty = false;
      gfx_.pso_dirty = gfx_.vps_dirty = gfx_.scs_dirty = gfx_.dyn_dirty = true;
      return true;
    }
    hoist_copy_buffers();
    hoist_ei_prepass();
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    bool any = false;
    bool has_dc_store = false;
    uint8_t attached_rt_mask = 0;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
      const d3dmtl_rt_binding &b = gfx_.rts.rt[i];
      if (!b.texture || !(pso_rt_mask & (1u << i))) continue;
      attached_rt_mask |= (uint8_t)(1u << i);
      id<MTLTexture> t = borrow<id<MTLTexture>>(b.texture);
      uint32_t att_lvl = b.level, att_slice = b.slice;
      if (b.layers > 1 && b.slice > 0 && t.textureType != MTLTextureType3D &&
          b.slice + b.layers <= t.arrayLength && b.level < t.mipmapLevelCount) {
        id<MTLTexture> sv = [t newTextureViewWithPixelFormat:t.pixelFormat
                                                 textureType:t.textureType
                                                      levels:NSMakeRange(b.level, 1)
                                                      slices:NSMakeRange(b.slice, b.layers)];
        if (sv) { t = sv; att_lvl = 0; att_slice = 0; }
      }
      pass.colorAttachments[i].texture = t;
      pass.colorAttachments[i].level = att_lvl;
      if (t.textureType == MTLTextureType3D) pass.colorAttachments[i].depthPlane = att_slice;
      else pass.colorAttachments[i].slice = att_slice;
      pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
      pass.colorAttachments[i].storeAction = MTLStoreActionStore;
      if (rt_clear[i]) {
        const float *col = rt_clear[i]->rtv.color;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].clearColor = clear_color(t.pixelFormat, col);
      } else if (tbdr_dontcare_ && is_discarded(b.texture, b.level, b.slice)) {
        pass.colorAttachments[i].loadAction = MTLLoadActionDontCare;
        g_tbdr_load_dc++;
      }
      if (tbdr_dontcare_ && b.layers <= 1 && will_be_overwritten_before_read(b.texture, false, b.level, b.slice)) {
        pass.colorAttachments[i].storeAction = MTLStoreActionDontCare;
        has_dc_store = true;
        g_tbdr_store_dc++;
      }
      erase_discarded(b.texture, b.level, b.slice);
      any = true;
    }
    if (gfx_.rts.dsv.texture) {
      id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
      pass.depthAttachment.texture = t;
      pass.depthAttachment.level = gfx_.rts.dsv.level;
      pass.depthAttachment.slice = gfx_.rts.dsv.slice;
      pass.depthAttachment.loadAction = MTLLoadActionLoad;
      pass.depthAttachment.storeAction = MTLStoreActionStore;
      if (ds_clear && (ds_clear->dsv.flags & D3DMTL_CLEAR_DEPTH)) {
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        double cd = std::clamp<double>(ds_clear->dsv.depth, 0.0, 1.0);
        if (is_d24_depth_texture(t)) cd = std::floor(cd * 16777215.0 + 0.5) / 16777215.0;
        else if (t.pixelFormat == MTLPixelFormatDepth16Unorm) {
          double q = std::floor(cd * 65535.0 + 0.5);
          cd = q <= 0.0 ? 0.0 : (q >= 65535.0 ? 1.0 : (q + 0.25) / 65535.0);
        }
        pass.depthAttachment.clearDepth = cd;
      } else if (tbdr_dontcare_ && is_discarded(gfx_.rts.dsv.texture, gfx_.rts.dsv.level, gfx_.rts.dsv.slice)) {
        pass.depthAttachment.loadAction = MTLLoadActionDontCare;
        g_tbdr_load_dc++;
      }
      if (tbdr_dontcare_ && gfx_.rts.dsv.layers <= 1 &&
          will_be_overwritten_before_read(gfx_.rts.dsv.texture, true, gfx_.rts.dsv.level, gfx_.rts.dsv.slice)) {
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        has_dc_store = true;
        g_tbdr_store_dc++;
      }
      if (gfx_.rts.dsv_has_stencil) {
        pass.stencilAttachment.texture = t;
        pass.stencilAttachment.level = gfx_.rts.dsv.level;
        pass.stencilAttachment.slice = gfx_.rts.dsv.slice;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        if (ds_clear && (ds_clear->dsv.flags & D3DMTL_CLEAR_STENCIL) && ds_clear->dsv.has_stencil) {
          pass.stencilAttachment.loadAction = MTLLoadActionClear;
          pass.stencilAttachment.clearStencil = ds_clear->dsv.stencil;
        } else if (tbdr_dontcare_ && is_discarded(gfx_.rts.dsv.texture, gfx_.rts.dsv.level, gfx_.rts.dsv.slice)) {
          pass.stencilAttachment.loadAction = MTLLoadActionDontCare;
        }
      } else if (gfx_.pso && gfx_.pso->depth_bounds && !gfx_.pso->depth_stencil_desc.stencil_enable &&
                 gfx_.rts.dsv.layers <= 1 && db_mask_tex_) {
        pass.stencilAttachment.texture = db_mask_tex_;
        pass.stencilAttachment.level = 0;
        pass.stencilAttachment.slice = 0;
        pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        db_mask_bound_ = true;
      }
      erase_discarded(gfx_.rts.dsv.texture, gfx_.rts.dsv.level, gfx_.rts.dsv.slice);
      any = true;
    }

    if (profile_on() && pass.depthAttachment.texture && pass.depthAttachment.loadAction == MTLLoadActionLoad) {
      bool colour = false;
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) colour |= pass.colorAttachments[i].texture != nil;
      if (!colour) {
        id<MTLTexture> t = pass.depthAttachment.texture;
        const float *v = gfx_.vps.vp[0];
        const int32_t *r = gfx_.scs.rect[0];
        char k[160];
        snprintf(k, sizeof(k), "%lux%lu fmt %lu slices %lu, viewport %.0fx%.0f at %.0f,%.0f, scissor %dx%d",
                 (unsigned long)(t.width >> gfx_.rts.dsv.level), (unsigned long)(t.height >> gfx_.rts.dsv.level), (unsigned long)t.pixelFormat,
                 (unsigned long)t.arrayLength, v[2], v[3], v[0], v[1], r[2] - r[0], r[3] - r[1]);
        std::lock_guard<std::mutex> g(g_dl_lock);
        g_dl[k]++;
      }
    }

    uint32_t layers = 1;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (gfx_.rts.rt[i].texture && (attached_rt_mask & (1u << i))) layers = std::max<uint32_t>(layers, gfx_.rts.rt[i].layers);
    if (gfx_.rts.dsv.texture) layers = std::max<uint32_t>(layers, gfx_.rts.dsv.layers);
    uint8_t dummy_rt_mask = 0;
    uint32_t dummy_rt_fmt[D3DMTL_MAX_RTS] = {};
    uint32_t dummy_w = 0, dummy_h = 0;
    bool dummy_depth = false;
    const bool want_dummy_depth = !pass.depthAttachment.texture && gfx_.pso && gfx_.pso->vpd_depth;
    if ((gfx_.pso && (gfx_.pso->rt_mask & ~attached_rt_mask) != 0) || want_dummy_depth) {
      uint32_t dw = 0, dh = 0, dsamples = std::max<uint32_t>(1, gfx_.pso->samples);
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
        if (pass.colorAttachments[i].texture) {
          id<MTLTexture> t = pass.colorAttachments[i].texture;
          dw = std::max<uint32_t>(1, (uint32_t)(t.width >> pass.colorAttachments[i].level));
          dh = std::max<uint32_t>(1, (uint32_t)(t.height >> pass.colorAttachments[i].level));
          dsamples = (uint32_t)t.sampleCount;
          break;
        }
      }
      if (!dw && pass.depthAttachment.texture) {
        id<MTLTexture> t = pass.depthAttachment.texture;
        dw = std::max<uint32_t>(1, (uint32_t)(t.width >> pass.depthAttachment.level));
        dh = std::max<uint32_t>(1, (uint32_t)(t.height >> pass.depthAttachment.level));
        dsamples = (uint32_t)t.sampleCount;
      }
      if (!dw || !dh) noattach_size(&dw, &dh);
      if (!dw || !dh) {
        for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
          if (gfx_.rts.rt[i].texture) {
            id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
            dw = std::max<uint32_t>(1, (uint32_t)(t.width >> gfx_.rts.rt[i].level));
            dh = std::max<uint32_t>(1, (uint32_t)(t.height >> gfx_.rts.rt[i].level));
            break;
          }
        }
      }
      if (dw && dh) {
        Device *dev = queue_->device;
        auto get_dummy = [&](uint32_t fmt) -> id<MTLTexture> {
          std::lock_guard<std::mutex> g(dev->dummy_rt_lock);
          for (const auto &e : dev->dummy_rt_pool)
            if (e.w == dw && e.h == dh && e.fmt == fmt && e.samples == dsamples && e.layers == layers) return e.tex;
          if (dev->dummy_rt_pool.size() >= 64) dev->dummy_rt_pool.clear();
          MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)fmt
                                                                                        width:dw height:dh mipmapped:NO];
          td.storageMode = MTLStorageModeMemoryless;
          td.usage = MTLTextureUsageRenderTarget;
          if (dsamples > 1) {
            td.textureType = layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
            td.sampleCount = dsamples;
            if (layers > 1) td.arrayLength = layers;
          } else if (layers > 1) {
            td.textureType = MTLTextureType2DArray;
            td.arrayLength = layers;
          }
          id<MTLTexture> dt = [dev->mtl newTextureWithDescriptor:td];
          if (dt) dev->dummy_rt_pool.push_back({dw, dh, fmt, dsamples, layers, dt});
          return dt;
        };
        for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
          if ((gfx_.pso->rt_mask & (1u << i)) && !pass.colorAttachments[i].texture && gfx_.pso->rt_format[i]) {
            if (id<MTLTexture> dt = get_dummy(gfx_.pso->rt_format[i])) {
              pass.colorAttachments[i].texture = dt;
              pass.colorAttachments[i].level = 0;
              pass.colorAttachments[i].slice = 0;
              pass.colorAttachments[i].loadAction = MTLLoadActionDontCare;
              pass.colorAttachments[i].storeAction = MTLStoreActionDontCare;
              dummy_rt_mask |= (uint8_t)(1u << i);
              dummy_rt_fmt[i] = gfx_.pso->rt_format[i];
              dummy_w = dw;
              dummy_h = dh;
              any = true;
            }
          }
        }
        if (want_dummy_depth) {
          if (id<MTLTexture> dt = get_dummy((uint32_t)MTLPixelFormatDepth32Float_Stencil8)) {
            pass.depthAttachment.texture = dt;
            pass.depthAttachment.level = 0;
            pass.depthAttachment.slice = 0;
            pass.depthAttachment.loadAction = MTLLoadActionDontCare;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            pass.stencilAttachment.texture = dt;
            pass.stencilAttachment.level = 0;
            pass.stencilAttachment.slice = 0;
            pass.stencilAttachment.loadAction = MTLLoadActionDontCare;
            pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
            dummy_depth = true;
            dummy_w = dw;
            dummy_h = dh;
            any = true;
          }
        }
      }
    }
    if (layers > 1) pass.renderTargetArrayLength = layers;
    if (!any) {

      id<MTLTexture> fbf_tex = (gfx_.pso && gfx_.pso->a64_fbf) ? resolve_a64_fbf_texture() : nil;
      uint32_t w = 0, h = 0;
      if (fbf_tex) {
        w = (uint32_t)fbf_tex.width;
        h = (uint32_t)fbf_tex.height;
        pass.colorAttachments[0].texture = fbf_tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        noattach_fbf_tex_ = fbf_tex;
      } else {
        noattach_size(&w, &h);
        if (!w || !h) rt_size(&w, &h);
        noattach_fbf_tex_ = nil;
        if ((!w || !h) && gfx_.pso && (gfx_.pso->stream_out || gfx_.pso->mesh || gfx_.pso->writes_uav)) { w = 1; h = 1; }
      }
      if (!w || !h) {
        static std::atomic<int> logged{0};
        if (logged++ < 10)
          BERR("draw without render targets, depth or viewport (PSO #%u %s)",
               gfx_.pso ? gfx_.pso->id : 0u, gfx_.pso ? gfx_.pso->name.c_str() : "none");
        return false;
      }
      const uint32_t samples = tir_eval_active_ ? 1u
                                                : (fbf_tex ? (uint32_t)fbf_tex.sampleCount
                                                           : (gfx_.pso ? std::max<uint32_t>(1, gfx_.pso->samples) : 1));
      const bool want_hsr = gfx_.pso && a64_hsr_live_ &&
                            (gfx_.pso->a64_hsr || fbf_tex != nil);
      noattach_has_depth_ = false;
      if (want_hsr) {
        id<MTLTexture> dt = nil;
        {
          Device *dev = queue_->device;
          const uint64_t key = ((uint64_t)w << 32) | ((uint64_t)h << 8) | samples;
          std::lock_guard<std::mutex> g(dev->hsr_depth_lock);
          auto it = dev->hsr_depth_pool.find(key);
          if (it != dev->hsr_depth_pool.end()) {
            dt = it->second;
          } else {
            if (dev->hsr_depth_pool.size() >= 32) dev->hsr_depth_pool.clear();
            MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                           width:w height:h mipmapped:NO];
            dtd.storageMode = MTLStorageModeMemoryless;
            dtd.usage = MTLTextureUsageRenderTarget;
            if (samples > 1) { dtd.textureType = MTLTextureType2DMultisample; dtd.sampleCount = samples; }
            dt = [dev->mtl newTextureWithDescriptor:dtd];
            if (dt) dev->hsr_depth_pool[key] = dt;
          }
        }
        if (dt) {
          pass.depthAttachment.texture = dt;
          pass.depthAttachment.loadAction = MTLLoadActionClear;
          pass.depthAttachment.clearDepth = 0.0;
          pass.depthAttachment.storeAction = MTLStoreActionDontCare;
          noattach_has_depth_ = true;
        }
      }
      if (!fbf_tex && !noattach_has_depth_) {
        pass.renderTargetWidth = w;
        pass.renderTargetHeight = h;
        pass.defaultRasterSampleCount = samples;
      }
      noattach_w_ = w;
      noattach_h_ = h;
    } else {
      if (attached_rt_mask == 0 && !gfx_.rts.dsv.texture && dummy_w && dummy_h) {
        noattach_w_ = dummy_w;
        noattach_h_ = dummy_h;
      } else {
        noattach_w_ = noattach_h_ = 0;
      }
      noattach_has_depth_ = false;
      noattach_fbf_tex_ = nil;
      if (layers <= 1 && (gfx_.vrs_x > 1 || gfx_.vrs_y > 1) && live_value("D3D12MTL_VRS_VRR", 0) != 0) {
        uint32_t rw = 0, rh = 0;
        rt_size(&rw, &rh);
        if (rw && rh) {
          if (id<MTLRasterizationRateMap> rrm = vrs_rate_map(queue_->device, rw, rh, gfx_.vrs_x, gfx_.vrs_y))
            pass.rasterizationRateMap = rrm;
        }
      }
    }
    peek_tex_ = nil;
    nan_extra_rts_.clear();
    const bool do_peek = peek_active.load(std::memory_order_relaxed);
    const bool do_nan = nan_scan_active.load(std::memory_order_relaxed);
    if ((do_peek || do_nan) && gfx_.rts.num_rts && gfx_.rts.rt[0].texture) {
      peek_tex_ = borrow<id<MTLTexture>>(gfx_.rts.rt[0].texture);
      peek_level_ = gfx_.rts.rt[0].level;
      peek_slice_ = gfx_.rts.rt[0].slice;
      peek_names_ = "[tex " + std::to_string((uint64_t)gfx_.rts.rt[0].texture % 100000) + "] ";
      if (do_nan) {
        for (uint32_t i = 1; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
          if (!gfx_.rts.rt[i].texture) continue;
          id<MTLTexture> rt = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
          if (rt && nan_scan_is_float_format(rt.pixelFormat))
            nan_extra_rts_.push_back({rt, gfx_.rts.rt[i].level, gfx_.rts.rt[i].slice, i});
        }
      }
    }
    if (profile_on()) {
      auto check = [&](id<MTLTexture> t, MTLLoadAction la) {
        if (!t || la != MTLLoadActionClear) return;
        auto it = stored_.find((__bridge void *)t);
        if (it == stored_.end()) return;
        (it->second == work_stamp_ ? g_att_store_then_clear : g_att_store_then_clear_later)++;
        stored_.erase(it);
      };
      cur_att_.clear();
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++)
        if (pass.colorAttachments[i].texture) {
          check(pass.colorAttachments[i].texture, pass.colorAttachments[i].loadAction);
          cur_att_.push_back((__bridge void *)pass.colorAttachments[i].texture);
        }
      if (pass.depthAttachment.texture) {
        check(pass.depthAttachment.texture, pass.depthAttachment.loadAction);
        cur_att_.push_back((__bridge void *)pass.depthAttachment.texture);
      }
    }
    if (vis_state_.has_active()) vis_want_ = ensure_vis_scratch();
    vis_buf_ = vis_want_;
    if (vis_buf_) {
      pass.visibilityResultBuffer = vis_buf_;
      pass.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    }
    if (rt_remap_pso_on()) pass.supportColorAttachmentMapping = YES;
    NSUInteger pass_sc = pass.defaultRasterSampleCount ? pass.defaultRasterSampleCount : 1;
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
      if (pass.colorAttachments[i].texture) { pass_sc = pass.colorAttachments[i].texture.sampleCount; break; }
    }
    if (pass_sc <= 1 && pass.depthAttachment.texture) pass_sc = pass.depthAttachment.texture.sampleCount;
    const MsaaPosMode want_msaa_pos =
        msaa8_twopass_active_
            ? msaa8_twopass_pos_
            : ((!tir_eval_active_ && gfx_.pso &&
                (gfx_.pso->centered_msaa || (gfx_.pso->conservative_raster && pass_sc > 1) ||
                 (gfx_.pso->forced_sample_count == 1u && pass_sc > 1)))
                   ? MsaaPosMode::Centered
                   : MsaaPosMode::Standard);
    msaa_apply_sample_positions(queue_->device->mtl, pass, pass_sc, want_msaa_pos);
    pass_msaa_pos_mode_ = want_msaa_pos;
    render_ = [cb_ renderCommandEncoderWithDescriptor:pass];
    vis_state_.on_new_render_pass(vis_buf_);
    pass_rts_ = gfx_.rts;
    pass_bound_rt_mask_ = attached_rt_mask;
    pass_dummy_rt_mask_ = dummy_rt_mask;
    pass_dummy_depth_ = dummy_depth;
    memcpy(pass_dummy_rt_fmt_, dummy_rt_fmt, sizeof(pass_dummy_rt_fmt_));
    pass_remapped_ = false;
    pass_dropped_rt_ = false;
    pass_has_dontcare_store_ = has_dc_store;
    pass_map_conflict_mask_ = 0;
    g_enc_site[5]++;
    sum_->render_encoders++;
    kind_ = Kind::Render;
    if (noattach_fbf_tex_) {

      pending_after_ |= MTLStageAll;
      pending_before_ |= MTLStageFragment | MTLStageTile;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
    }
    apply_pending_barrier(render_);
    for (auto &pc : taken) {
      if (pc.depth || !pc.rtv.num_rects) continue;
      if (profile_on()) g_rect_clears_in_pass++;
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true)) BLOG("rect clears are now drawn in the render pass that binds their target");
      for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
        if (gfx_.rts.rt[i].texture != pc.rtv.texture || gfx_.rts.rt[i].level != pc.rtv.level || gfx_.rts.rt[i].slice != pc.rtv.slice) continue;
        MTLPixelFormat fmts[D3DMTL_MAX_RTS + 2] = {};
        for (uint32_t k = 0; k < D3DMTL_MAX_RTS; k++) fmts[k] = pass.colorAttachments[k].texture ? pass.colorAttachments[k].texture.pixelFormat : MTLPixelFormatInvalid;
        fmts[D3DMTL_MAX_RTS] = pass.depthAttachment.texture ? pass.depthAttachment.texture.pixelFormat : MTLPixelFormatInvalid;
        fmts[D3DMTL_MAX_RTS + 1] = pass.stencilAttachment.texture ? pass.stencilAttachment.texture.pixelFormat : MTLPixelFormatInvalid;
        id<MTLTexture> t = pass.colorAttachments[i].texture;
        id<MTLRenderPipelineState> pso = clear_pipeline_in_pass(queue_->device, fmts, i, t.sampleCount);
        if (pso) draw_clear_rects(render_, pso, t, pc.rtv.level, pc.rtv.color, pc.rects.data(), pc.rtv.num_rects);
        else BERR("rect clear in a pass: no pipeline for attachment %u", i);
        break;
      }
    }
    [render_ setArgumentTable:queue_->args
                     atStages:MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject | MTLRenderStageMesh];
    last_use_db_emu_ = false;
    last_vp_reach_key_ = 0;
    gfx_.rts_dirty = false;
    gfx_.pso_dirty = gfx_.vps_dirty = gfx_.scs_dirty = gfx_.dyn_dirty = true;
    return true;
  }

  bool draw_outputs_overwritten_before_read() const {
    if (live_value("D3D12MTL_SKIP_OVERWRITTEN_DRAWS", 1) == 0) return false;
    if (!gfx_.pso || gfx_.pso->writes_uav || gfx_.pso->stream_out || gfx_.pso->a64_fbf || gfx_.pso->gs || gfx_.pso->tess)
      return false;
    if (!active_pstats_.empty() || vis_state_.has_active()) return false;
    uint32_t checked = 0;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
      const auto &rt = gfx_.rts.rt[i];
      if (!rt.texture || !(gfx_.pso->rt_mask & (1u << i))) continue;
      if (rt.layers > 1) return false;
      if (!will_be_overwritten_before_read(rt.texture, false, rt.level, rt.slice)) return false;
      checked++;
    }
    if (gfx_.rts.dsv.texture) {
      const auto &dsv = gfx_.rts.dsv;
      const bool writes_depth = gfx_.pso->depth_stencil_desc.depth_write != 0;
      const bool writes_stencil = gfx_.pso->depth_stencil_desc.stencil_enable != 0 &&
                                  gfx_.pso->depth_stencil_desc.stencil_write_mask != 0;
      if (writes_stencil) return false;
      if (writes_depth) {
        if (dsv.layers > 1) return false;
        if (!will_be_overwritten_before_read(dsv.texture, true, dsv.level, dsv.slice)) return false;
        checked++;
      }
    }
    return checked > 0;
  }

  bool prepare_draw(bool force_vs_barrier = false, uint32_t ei_vb_slot_mask = 0) {
    if (!gfx_.pso) { BERR("draw without a pipeline state"); return false; }
    if (gfx_.pso->async) {
      if (Pipeline *r = gfx_.pso->async->ready()) { gfx_.pso = r; gfx_.pso_dirty = true; }
    }
    if (gfx_.pso->placeholder || skipped(gfx_.pso)) return false;
    if (draw_outputs_overwritten_before_read()) return false;
    ps_spec_observe_draw(queue_->device, gfx_.pso, gfx_.root_args_cpu, gfx_.root_raw_size);
    const bool no_rt = !gfx_.rts.num_rts && !gfx_.rts.dsv.texture;
    id<MTLTexture> want_fbf = (no_rt && gfx_.pso->a64_fbf) ? resolve_a64_fbf_texture() : nil;
    if (no_rt && gfx_.pso->a64_fbf && !want_fbf) {
      static std::atomic<int> logged{0};
      if (logged++ < 20)
        BERR("64-bit atomic FBF: could not resolve target texture for PSO #%u (%s, top=%u idx=%d)",
             gfx_.pso->id, gfx_.pso->name.c_str(), gfx_.pso->a64_fbf_top, gfx_.pso->a64_fbf_index);
      return false;
    }
    if (kind_ == Kind::Render && noattach_w_) {
      if (want_fbf != noattach_fbf_tex_)
        gfx_.rts_dirty = true;
      else if (!noattach_has_depth_ && !pass_drew_ && gfx_.pso->a64_hsr && a64_hsr_live_)
        gfx_.rts_dirty = true;
    }
    uint8_t cur_bound_mask = 0;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (gfx_.rts.rt[i].texture) cur_bound_mask |= (uint8_t)(1u << i);
    const uint8_t want_att_mask = (uint8_t)(cur_bound_mask & gfx_.pso->rt_mask);
    const uint8_t want_dummy_mask = (uint8_t)(gfx_.pso->rt_mask & ~want_att_mask);
    bool dummy_fmt_mismatch = want_dummy_mask != pass_dummy_rt_mask_;
    if (!dummy_fmt_mismatch && want_dummy_mask) {
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++)
        if ((want_dummy_mask & (1u << i)) && pass_dummy_rt_fmt_[i] != gfx_.pso->rt_format[i]) {
          dummy_fmt_mismatch = true;
          break;
        }
    }
    const MsaaPosMode cur_want_msaa_pos =
        (gfx_.pso->centered_msaa || (gfx_.pso->conservative_raster && gfx_.pso->samples > 1) ||
         (gfx_.pso->forced_sample_count == 1u && gfx_.pso->storage_sample_count > 1u))
            ? MsaaPosMode::Centered
            : MsaaPosMode::Standard;
    const bool conf_sc_pass = conformance_mode_on();
    if (kind_ == Kind::Render && !gfx_.rts_dirty && !tir_cov_active_ && !tir_eval_active_ &&
        ((pass_remapped_ && !gfx_.pso->rt_remap_inherited) ||
         (pass_dropped_rt_ && (gfx_.pso->rt_mask & pass_map_conflict_mask_) != 0) ||
         (!pass_remapped_ && ((conf_sc_pass ? (want_att_mask != pass_bound_rt_mask_) : ((want_att_mask & ~pass_bound_rt_mask_) != 0)) || dummy_fmt_mismatch)) ||
         (pass_remapped_ && ((cur_bound_mask & ~gfx_.pso->rt_mask) != 0 || want_dummy_mask != 0)) ||
         (!gfx_.rts.dsv.texture && gfx_.pso->vpd_depth && !pass_dummy_depth_ && !noattach_has_depth_) ||
         (cur_want_msaa_pos != pass_msaa_pos_mode_) ||
         (conf_sc_pass && pass_draws_ >= 512u && !pass_has_dontcare_store_))) {
      gfx_.rts_dirty = true;
    }
    if (gfx_.pso->writes_uav) clear_all_discarded();
    if (vis_state_.has_active()) {
      if (!vis_state_.slot_open && queue_->vis_scratch_next >= kVisScratchSlots) flush_vis_accum(true);
      id<MTLBuffer> want_b = ensure_vis_scratch();
      vis_want_ = want_b;
      if (kind_ == Kind::Render && !gfx_.rts_dirty && vis_buf_ != want_b) {
        gfx_.rts_dirty = true;
        g_query_splits++;
      }
    }
    if (conformance_mode_on()) {
      bool need_bcopy = vb_bounds_.needs_ib(queue_->device, gfx_.ib.va, gfx_.ib.size, work_stamp_);
      if (!need_bcopy) {
        for (uint32_t i = 0; i < D3DMTL_MAX_VERTEX_BUFFERS; i++) {
          if (vb_bounds_.needs_vb(queue_->device, gfx_.vbs[i], work_stamp_)) { need_bcopy = true; break; }
        }
      }
      if (need_bcopy) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        for (uint32_t i = 0; i < D3DMTL_MAX_VERTEX_BUFFERS; i++)
          vb_bounds_.prepare_vb(queue_->device, enc, gfx_.vbs[i], work_stamp_);
        vb_bounds_.prepare_ib(queue_->device, enc, gfx_.ib.va, gfx_.ib.size, work_stamp_);
        memset(bound_vbs_, 0xff, sizeof(bound_vbs_));
        vb_dirty_mask_ = ~0u;
        must_barrier_ = true;
      }
    }
    const bool want_db = gfx_.rts.dsv.texture && !gfx_.rts.dsv_has_stencil && gfx_.rts.dsv.layers <= 1 &&
                         gfx_.pso->depth_bounds && !gfx_.pso->depth_stencil_desc.stencil_enable;
    if (want_db) {
      const bool stale = !db_mask_valid_ || !db_mask_tex_ || db_mask_dsv_ != gfx_.rts.dsv.texture ||
                         db_mask_dsv_level_ != gfx_.rts.dsv.level || db_mask_dsv_slice_ != gfx_.rts.dsv.slice ||
                         memcmp(&db_mask_min_, &gfx_.db_min, 4) != 0 || memcmp(&db_mask_max_, &gfx_.db_max, 4) != 0;
      if (stale) {
        if (!pclears_.empty()) flush_clears();
        end_encoder();
        auto alloc_cb = [](void *ctx, size_t sz, size_t al, void **cpu) -> uint64_t {
          return static_cast<Uploader *>(ctx)->alloc(sz, al, cpu);
        };
        id<MTLTexture> dt = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
        if (depth_bounds_update_mask(queue_->device, queue_, cb_, dt, gfx_.rts.dsv.level, gfx_.rts.dsv.slice,
                                     gfx_.db_min, gfx_.db_max, alloc_cb, &up_, &db_mask_tex_)) {
          db_mask_valid_ = true;
          db_mask_dsv_ = gfx_.rts.dsv.texture;
          db_mask_dsv_level_ = gfx_.rts.dsv.level;
          db_mask_dsv_slice_ = gfx_.rts.dsv.slice;
          db_mask_min_ = gfx_.db_min;
          db_mask_max_ = gfx_.db_max;
          pending_after_ |= MTLStageFragment;
          pending_before_ |= MTLStageAll;
          pending_vis_ |= MTL4VisibilityOptionDevice;
          must_barrier_ = true;
          gfx_.rts_dirty = true;
        }
      } else if (kind_ == Kind::Render && !db_mask_bound_) {
        gfx_.rts_dirty = true;
      }
    }
    if (gfx_.vrs_image && gfx_.vrs_img_w && gfx_.vrs_img_h &&
        (gfx_.vrs_img_dirty || gfx_.vrs_img_stamp != work_stamp_ || !gfx_.vrs_img_va)) {
      if (!pclears_.empty()) flush_clears();
      if (kind_ == Kind::Render) { end_encoder(); gfx_.rts_dirty = true; }
      id<MTLTexture> vt = borrow<id<MTLTexture>>(gfx_.vrs_image);
      if (vt && vrs_prepare_image_buffer(queue_->device, compute(), vt, gfx_.vrs_img_w, gfx_.vrs_img_h,
                                         &gfx_.vrs_img_va, &gfx_.vrs_img_row)) {
        gfx_.vrs_img_dirty = false;
        gfx_.vrs_img_stamp = work_stamp_;
        note_cmp_stage(MTLStageBlit);
        must_barrier_ = true;
      }
    }
    if ((kind_ != Kind::Render || gfx_.rts_dirty) && !begin_render_pass()) return false;
    if (vis_state_.has_active()) {
      if (!vis_state_.slot_open) {
        if (queue_->vis_scratch_next >= kVisScratchSlots) {
          flush_vis_accum(true);
          if (!begin_render_pass()) return false;
        }
        const uint32_t slot = queue_->vis_scratch_next++;
        const uint64_t off = (uint64_t)slot * 8ull;
        [render_ setVisibilityResultMode:MTLVisibilityResultModeCounting offset:off];
        vis_state_.enc_counting = true;
        vis_state_.enc_off = off;
        vis_state_.slot_open = true;
        vis_state_.slot_idx = slot;
        vis_state_.span_est_samples = 0;
        vis_state_.note_slot_for_active(slot);
      }
    } else if (vis_state_.enc_counting) {
      [render_ setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
      vis_state_.enc_counting = false;
    }
    uint32_t w = 1, h = 1;
    if (gfx_.vps_dirty || gfx_.scs_dirty) rt_size(&w, &h);

    uint32_t cur_unbound_vb = 0;
    if (gfx_.pso->fmt_variants && gfx_.pso->fmt_variants->vb_used_mask) {
      const uint32_t used = gfx_.pso->fmt_variants->vb_used_mask;
      for (uint32_t phys = 0; phys < kMetalVertexBufferSlots; phys++) {
        if (!(used & (1u << phys))) continue;
        const uint32_t d3d_slot = gfx_.pso->has_high_vb ? gfx_.pso->vb_phys_to_d3d[phys] : phys;
        if (!gfx_.vbs[d3d_slot].va && !(ei_vb_slot_mask & (1u << d3d_slot))) cur_unbound_vb |= (1u << phys);
      }
    }
    const bool use_db_stencil = want_db && db_mask_bound_;
    if (use_db_stencil != last_db_stencil_) {
      gfx_.pso_dirty = true;
      gfx_.dyn_dirty = true;
      last_db_stencil_ = use_db_stencil;
    }
    const bool use_vrs_lazy =
        gfx_.pso && !gfx_.pso->vrs_outputs_depth && !gfx_.pso->vrs_baked && !gfx_.pso->stream_out &&
        gfx_.pso->vrs_state != nullptr &&
        (gfx_.vrs_base_rate != 0 || (gfx_.vrs_c0 != 0 && gfx_.pso->vrs_prim_row >= 0) ||
         (gfx_.vrs_c1 != 0 && gfx_.vrs_image != 0));
    if (use_vrs_lazy != last_use_vrs_) {
      gfx_.pso_dirty = true;
      last_use_vrs_ = use_vrs_lazy;
    }
    uint32_t db_emu_mode = 0u;
    float db_emu_unit = 0.0f;
    id<MTLTexture> cur_dsv_tex = gfx_.rts.dsv.texture ? borrow<id<MTLTexture>>(gfx_.rts.dsv.texture) : nil;
    const bool use_db_emu = depth_bias_needs_emu(gfx_.pso, cur_dsv_tex, gfx_.pso_cmd.depth_clip_mode,
                                                 gfx_.vps,
                                                 gfx_.pso_cmd.depth_bias, gfx_.pso_cmd.depth_bias_slope,
                                                 gfx_.pso_cmd.depth_bias_clamp, &db_emu_mode, &db_emu_unit);
    if (use_db_emu != last_use_db_emu_) {
      gfx_.pso_dirty = true;
      last_use_db_emu_ = use_db_emu;
    }
    ViewportReachParams vp_reach_params{};
    const bool use_vp_reach = !use_db_emu && !use_vrs_lazy &&
                              viewport_reach_compute(gfx_.pso, gfx_.vps, (uint32_t)w, (uint32_t)h, &vp_reach_params);
    const uint64_t vp_reach_key = use_vp_reach ? vp_reach_params.key : 0ull;
    if (vp_reach_key != last_vp_reach_key_) {
      gfx_.pso_dirty = true;
      gfx_.vps_dirty = true;
      last_vp_reach_key_ = vp_reach_key;
    }
    if (cur_unbound_vb != pso_unbound_vb_mask_) gfx_.pso_dirty = true;
    if (gfx_.pso_dirty) {
      uint32_t bound_fmts[D3DMTL_MAX_RTS] = {};
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
        if (gfx_.rts.rt[i].texture) {
          id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
          if (t) bound_fmts[i] = (uint32_t)t.pixelFormat;
        }
      }
      if (ensure_tbo_graphics(queue_->device, gfx_.pso)) gfx_.pso_dirty = true;
      id<MTLRenderPipelineState> rpso = nil;
      if (tir_cov_active_ && gfx_.pso->tir_state) rpso = gfx_.pso->tir_state->cov_pso;
      if (!rpso && use_db_emu) rpso = depth_bias_get_or_compile_pso(queue_->device, gfx_.pso);
      if (!rpso && use_vrs_lazy) rpso = vrs_get_or_compile_pso(queue_->device, gfx_.pso);
      if (!rpso && use_vp_reach) rpso = viewport_reach_get_or_compile_pso(queue_->device, gfx_.pso, vp_reach_params);
      if (!rpso) rpso = resolve_pso_for_pass(queue_->device, gfx_.pso, bound_fmts, cur_unbound_vb);
      [render_ setRenderPipelineState:rpso];
      if (!use_db_emu && !tir_cov_active_) [render_ setArgumentTable:queue_->args atStages:MTLRenderStageFragment];
      pso_unbound_vb_mask_ = cur_unbound_vb;
      const bool rl = gfx_.pso && gfx_.pso->raster_line_emu;
      const bool cr = gfx_.pso && gfx_.pso->conservative_raster;
      [render_ setCullMode:(rl || cr) ? MTLCullModeNone : (MTLCullMode)gfx_.pso_cmd.cull_mode];
      [render_ setFrontFacingWinding:(MTLWinding)gfx_.pso_cmd.winding];
      [render_ setTriangleFillMode:rl ? MTLTriangleFillModeFill : (MTLTriangleFillMode)gfx_.pso_cmd.fill_mode];
      [render_ setDepthClipMode:(rl || cr) ? MTLDepthClipModeClamp : (MTLDepthClipMode)gfx_.pso_cmd.depth_clip_mode];
      const bool no_dsv = !gfx_.rts.dsv.texture && !noattach_has_depth_;
      bool dsv_has_stencil = false;
      if (gfx_.rts.dsv.texture) {
        id<MTLTexture> dt = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
        if (dt) {
          const MTLPixelFormat df = dt.pixelFormat;
          dsv_has_stencil = (df == MTLPixelFormatDepth32Float_Stencil8 || df == MTLPixelFormatStencil8 ||
                             df == MTLPixelFormatX32_Stencil8);
        }
      }
      const uint32_t dsv_ro_flags = (gfx_.rts.dsv.pad & 3u) | (dsv_has_stencil ? 0u : 4u) | (use_db_stencil ? 8u : 0u);
      id<MTLDepthStencilState> ds =
          (no_dsv || (noattach_w_ && !noattach_has_depth_ && gfx_.pso->a64_hsr))
              ? default_noop_depth_stencil(queue_->device->mtl)
              : resolve_depth_stencil_state(queue_->device->mtl, gfx_.pso, dsv_ro_flags);
      [render_ setDepthStencilState:ds];
      if (use_db_emu || rl) {
        [render_ setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
      } else {
        float db = gfx_.pso_cmd.depth_bias;
        float dbs = gfx_.pso_cmd.depth_bias_slope;
        float dbc = gfx_.pso_cmd.depth_bias_clamp;
        if (std::isnan(db) || std::isnan(dbs)) {
          db = (!std::isnan(dbc) && dbc > 0.0f) ? INFINITY : -INFINITY;
          dbs = 0.0f;
        } else if (cur_dsv_tex && cur_dsv_tex.pixelFormat == MTLPixelFormatDepth16Unorm && std::isfinite(db)) {
          if (db >= 2.0f) db -= 1.0f;
          else if (db <= -2.0f) db += 1.0f;
        }
        [render_ setDepthBias:db slopeScale:dbs clamp:dbc];
      }
      gfx_.pso_dirty = false;
    }
    if (gfx_.dyn_dirty) {
      [render_ setBlendColorRed:gfx_.blend[0] green:gfx_.blend[1] blue:gfx_.blend[2] alpha:gfx_.blend[3]];
      const uint32_t sf = use_db_stencil ? 1u : gfx_.stencil_ref;
      const uint32_t sb = use_db_stencil ? 1u : gfx_.stencil_back_ref;
      [render_ setStencilFrontReferenceValue:sf backReferenceValue:sb];
      gfx_.dyn_dirty = false;
    }
    if (gfx_.rts.dsv.texture && gfx_.pso->depth_stencil_desc.depth_enable &&
        gfx_.pso->depth_stencil_desc.depth_write && !(gfx_.rts.dsv.pad & 1u)) {
      db_mask_valid_ = false;
    }
    if (gfx_.vps_dirty) {
      MTLViewport vp[D3DMTL_MAX_VIEWPORTS];
      uint32_t n = std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS);
      for (uint32_t i = 0; i < n; i++) {
        const float *v = gfx_.vps.vp[i];
        if (use_vp_reach && i == 0) {
          vp[i] = (MTLViewport){vp_reach_params.mtl_x, vp_reach_params.mtl_y,
                                vp_reach_params.mtl_w, vp_reach_params.mtl_h, v[4], v[5]};
        } else {
          vp[i] = (MTLViewport){v[0], v[1], v[2], v[3], v[4], v[5]};
        }
      }
      for (uint32_t i = n; i < D3DMTL_MAX_VIEWPORTS; i++) {
        vp[i] = (MTLViewport){0, 0, 0, 0, 0, 1};
      }
      [render_ setViewports:vp count:D3DMTL_MAX_VIEWPORTS];
      gfx_.vps_dirty = false;
      gfx_.scs_dirty = true;
    }
    if (gfx_.scs_dirty) {
      MTLScissorRect sr[D3DMTL_MAX_VIEWPORTS];
      uint32_t n = std::min<uint32_t>(gfx_.scs.count, D3DMTL_MAX_VIEWPORTS);
      uint32_t vn = std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS);
      for (uint32_t i = 0; i < n; i++) {
        const int32_t *r = gfx_.scs.rect[i];
        int32_t vl = 0, vt = 0, vr = w, vb = h;
        if (i < vn) {
          const float *v = gfx_.vps.vp[i];
          double fx0 = std::floor((double)v[0]);
          double fy0 = std::floor((double)v[1]);
          double fx1 = std::floor((double)v[0] + (double)v[2]);
          double fy1 = std::floor((double)v[1] + (double)v[3]);
          vl = (int32_t)std::clamp<double>(fx0, 0.0, (double)w);
          vt = (int32_t)std::clamp<double>(fy0, 0.0, (double)h);
          vr = (int32_t)std::clamp<double>(fx1, (double)vl, (double)w);
          vb = (int32_t)std::clamp<double>(fy1, (double)vt, (double)h);
        }
        int32_t l = std::clamp<int32_t>(r[0], vl, vr), t = std::clamp<int32_t>(r[1], vt, vb);
        int32_t rr = std::clamp<int32_t>(r[2], l, vr), b = std::clamp<int32_t>(r[3], t, vb);
        sr[i] = (MTLScissorRect){(NSUInteger)l, (NSUInteger)t, (NSUInteger)(rr - l), (NSUInteger)(b - t)};
      }
      for (uint32_t i = n; i < D3DMTL_MAX_VIEWPORTS; i++) {
        sr[i] = (MTLScissorRect){0, 0, 0, 0};
      }
      [render_ setScissorRects:sr count:D3DMTL_MAX_VIEWPORTS];
      gfx_.scs_dirty = false;
    }

    if (!gfx_.root_args) {
      void *cpu = nullptr;
      gfx_.root_args = up_.alloc(16, 16, &cpu);
      memset(cpu, 0, 16);
    }
    bind_heaps();
    if (use_vrs_lazy && gfx_.pso->vrs_state && gfx_.pso->vrs_state->pso) {
      bind_sidecar_args(false, &gfx_.pso->vrs_state->sc_layout);
    } else if (gfx_.pso->uses_sidecar && !gfx_.pso->stream_out) {
      bind_sidecar_args(false);
    } else if (gfx_.pso->vpd_depth && !gfx_.pso->stream_out) {
      bind_vpd_args();
    } else if (gfx_.pso->mesh_grid_cb) {
      bind_mesh_grid_args(0, 0, 0);
    } else if (gfx_.root_args != bound_root_args_) {
      [queue_->args setAddress:gfx_.root_args atIndex:kIRArgumentBufferBindPoint];
      bound_root_args_ = gfx_.root_args;
    }
    if (!gfx_.pso->has_high_vb) {
      if (bound_high_vb_) {
        bound_high_vb_ = false;
        memset(bound_vbs_, 0xff, sizeof(bound_vbs_));
        vb_dirty_mask_ = ~0u;
      }
      uint32_t m = vb_dirty_mask_ & ((1u << kMetalVertexBufferSlots) - 1u);
      vb_dirty_mask_ = 0;
      while (m) {
        const uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= m - 1u;
        const auto &vb = gfx_.vbs[i];
        if (vb.va != bound_vbs_[i].va || vb.size != bound_vbs_[i].size || vb.stride != bound_vbs_[i].stride) {
          if (vb.va && vb.size) {
            const uint64_t eff_va = vb_bounds_.lookup_vb(vb.va, vb.size, work_stamp_);
            [queue_->args setAddress:eff_va attributeStride:vb.stride atIndex:kIRVertexBufferBindPoint + i];
          } else {
            [queue_->args setAddress:queue_->zero_vb.gpuAddress attributeStride:0 atIndex:kIRVertexBufferBindPoint + i];
          }
          bound_vbs_[i] = vb;
        }
      }
    } else {
      bound_high_vb_ = true;
      vb_dirty_mask_ = 0;
      for (uint32_t phys = 0; phys < kMetalVertexBufferSlots; phys++) {
        const uint32_t d3d_slot = gfx_.pso->vb_phys_to_d3d[phys];
        const auto &vb = gfx_.vbs[d3d_slot];
        if (vb.va != bound_vbs_[phys].va || vb.size != bound_vbs_[phys].size || vb.stride != bound_vbs_[phys].stride) {
          if (vb.va && vb.size) {
            const uint64_t eff_va = vb_bounds_.lookup_vb(vb.va, vb.size, work_stamp_);
            [queue_->args setAddress:eff_va attributeStride:vb.stride atIndex:kIRVertexBufferBindPoint + phys];
          } else {
            [queue_->args setAddress:queue_->zero_vb.gpuAddress attributeStride:0 atIndex:kIRVertexBufferBindPoint + phys];
          }
          bound_vbs_[phys] = vb;
        }
      }
    }

    if (late_pass_ && !late_vs_synced_ &&
        (force_vs_barrier || ((late_vs_barrier_ || unsynced_compute_) && (gfx_.pso->vs_reads || gfx_.pso->gs || gfx_.pso->tess || gfx_.pso->mesh)))) {
      late_vs_barrier_ = false;
      late_vs_synced_ = true;
      if (keep_late_pass_) unsynced_compute_ = false;
      g_late_vs_barriers++;
      [render_ barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageVertex | MTLStageObject | MTLStageMesh
                     visibilityOptions:MTL4VisibilityOptionDevice];
    }
    if (tir_cov_active_) {
      struct TirCovCBHost { uint64_t cov; uint32_t width, height, shift, pad; };
      void *tc_cpu = nullptr;
      uint64_t tc_va = up_.alloc(sizeof(TirCovCBHost), 16, &tc_cpu);
      TirCovCBHost cb = {tir_cov_va_, tir_cov_w_, tir_cov_h_, tir_cov_shift_, 0u};
      memcpy(tc_cpu, &cb, sizeof(cb));
      [queue_->db_emu_args setAddress:tc_va atIndex:0];
      [render_ setArgumentTable:queue_->db_emu_args atStages:MTLRenderStageFragment];
    } else if (use_db_emu) {
      void *db_cpu = nullptr;
      uint64_t db_va = up_.alloc(sizeof(DepthBiasEmuCB), 16, &db_cpu);
      depth_bias_fill_cb(static_cast<DepthBiasEmuCB *>(db_cpu), gfx_.pso, gfx_.vps,
                         gfx_.pso_cmd.depth_bias, gfx_.pso_cmd.depth_bias_slope, gfx_.pso_cmd.depth_bias_clamp,
                         db_emu_mode, db_emu_unit);
      [queue_->db_emu_args setAddress:db_va atIndex:0];
      [render_ setArgumentTable:queue_->db_emu_args atStages:MTLRenderStageFragment];
    }
    pass_drew_ = true;
    pass_draws_++;
    return true;
  }

  uint64_t draw_uniforms_va(uint16_t index_mode) const {
    return queue_->zero_vb.gpuAddress + 16ull * (1u + (index_mode <= 2u ? index_mode : 0u));
  }

  struct PredParams {
    uint64_t pred_va, dst_va;
    uint32_t op, words;
    uint32_t vals[6];
  };

  uint64_t emit_pred_args(uint32_t words, const uint32_t *vals, bool in_compute) {
    const uint32_t nw = std::min<uint32_t>(words, 6u);
    if (pred_cache_valid_ && pred_cache_va_ == pred_va_ && pred_cache_op_ == pred_op_ &&
        pred_cache_words_ == nw && memcmp(pred_cache_vals_, vals, nw * sizeof(uint32_t)) == 0) {
      return pred_cache_dst_;
    }
    void *dcpu = nullptr;
    uint64_t dst_va = up_.alloc(32, 16, &dcpu);
    memset(dcpu, 0, 32);
    PredParams *pp = nullptr;
    uint64_t p_va = up_.alloc(sizeof(PredParams), 16, (void **)&pp);
    memset(pp, 0, sizeof(*pp));
    pp->pred_va = pred_va_;
    pp->dst_va = dst_va;
    pp->op = pred_op_;
    pp->words = nw;
    for (uint32_t k = 0; k < nw; k++) pp->vals[k] = vals[k];
    if (!in_compute) end_encoder();
    const bool was_compute = kind_ == Kind::Compute;
    id<MTL4ComputeCommandEncoder> enc = compute();
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    if (was_compute || (cmp_dirty_disp_ | cmp_dirty_blit_)) {
      [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(st, st);
    }
    [enc setComputePipelineState:queue_->eval_predication];
    [queue_->aux_args setAddress:p_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    note_cmp_stage(MTLStageDispatch);
    if (in_compute) {
      [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(st, st);
      [enc setArgumentTable:queue_->args];
      cmp_.pso_dirty = true;
    } else {
      must_barrier_ = true;
      pending_vs_trans_ = true;
    }
    pred_cache_valid_ = true;
    pred_cache_va_ = pred_va_;
    pred_cache_op_ = pred_op_;
    pred_cache_words_ = nw;
    memcpy(pred_cache_vals_, vals, nw * sizeof(uint32_t));
    pred_cache_dst_ = dst_va;
    return dst_va;
  }

  uint64_t emit_ia_rewrite(uint64_t ib_va, uint32_t ib_size, uint32_t isize, uint32_t start_index, uint32_t in_count,
                           uint32_t prim, bool indexed, uint32_t *out_count_ptr) {
    const uint32_t mode = ia_is_adjacency(prim) ? prim : 0u;
    const uint32_t out_count = mode ? ia_adj_out_count(mode, in_count) : in_count;
    *out_count_ptr = out_count;
    if (!out_count) return 0;
    void *dcpu = nullptr;
    const uint64_t dst_va = up_.alloc((uint64_t)out_count * 4ull, 16, &dcpu);
    IaIndexRewriteParams *pp = nullptr;
    const uint64_t p_va = up_.alloc(sizeof(IaIndexRewriteParams), 16, (void **)&pp);
    pp->src_va = ib_va;
    pp->dst_va = dst_va;
    pp->ib_size = ib_size;
    pp->isize = isize;
    pp->start_index = start_index;
    pp->in_count = in_count;
    pp->out_count = out_count;
    pp->mode = mode;
    pp->indexed = indexed ? 1u : 0u;
    pp->_pad = 0;
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = compute();
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    if (cmp_dirty_disp_ | cmp_dirty_blit_) {
      [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(st, st);
    }
    [enc setComputePipelineState:queue_->ia_rewrite_indices];
    [queue_->aux_args setAddress:p_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(out_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>(out_count, 64u), 1, 1)];
    note_cmp_stage(MTLStageDispatch);
    must_barrier_ = true;
    pending_vs_trans_ = true;
    return dst_va;
  }

  void bind_mesh_grid_args(uint32_t ox, uint32_t oy, uint32_t oz) {
    const Pipeline *p = gfx_.pso;
    void *mg_cpu = nullptr;
    const uint64_t mg_va = up_.alloc(p->mg_top_size, 16, &mg_cpu);
    memset(mg_cpu, 0, p->mg_top_size);
    if (gfx_.root_args_cpu && gfx_.root_raw_size) {
      const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, p->mg_orig_size);
      memcpy(mg_cpu, gfx_.root_args_cpu, ncopy);
    }
    if (p->mg_static_offset != UINT32_MAX && p->mg_static_va)
      memcpy(static_cast<uint8_t *>(mg_cpu) + p->mg_static_offset, &p->mg_static_va, 8);
    const uint32_t off[4] = {ox, oy, oz, 0u};
    memcpy(static_cast<uint8_t *>(mg_cpu) + p->mg_cb_offset, off, sizeof(off));
    [queue_->args setAddress:mg_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void bind_vpd_args() {
    const Pipeline *p = gfx_.pso;
    void *vpd_cpu = nullptr;
    const uint64_t vpd_va = up_.alloc(p->vpd_top_size, 16, &vpd_cpu);
    memset(vpd_cpu, 0, p->vpd_top_size);
    if (gfx_.root_args_cpu && gfx_.root_raw_size) {
      const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, p->vpd_orig_size);
      memcpy(vpd_cpu, gfx_.root_args_cpu, ncopy);
    }
    if (p->vpd_static_offset != UINT32_MAX && p->vpd_static_va)
      memcpy(static_cast<uint8_t *>(vpd_cpu) + p->vpd_static_offset, &p->vpd_static_va, 8);
    void *cb_cpu = nullptr;
    const uint64_t cb_va = up_.alloc(512, 256, &cb_cpu);
    auto *rows = static_cast<float *>(cb_cpu);
    const uint32_t n = std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS);
    for (uint32_t i = 0; i < D3DMTL_MAX_VIEWPORTS; i++) {
      float lo = 0.0f, hi = 1.0f;
      if (i < n) {
        const float z0 = gfx_.vps.vp[i][4], z1 = gfx_.vps.vp[i][5];
        lo = std::min(z0, z1);
        hi = std::max(z0, z1);
      }
      rows[i * 4 + 0] = lo;
      rows[i * 4 + 1] = hi;
      rows[i * 4 + 2] = 0.0f;
      rows[i * 4 + 3] = 0.0f;
    }
    rows[16 * 4 + 0] = gfx_.blend[0];
    rows[16 * 4 + 1] = gfx_.blend[1];
    rows[16 * 4 + 2] = gfx_.blend[2];
    rows[16 * 4 + 3] = gfx_.blend[3];
    if (p->uses_float_blend) {
      memcpy(static_cast<uint8_t *>(cb_cpu) + 17 * 16, p->float_blend_rows, sizeof(p->float_blend_rows));
    }
    memcpy(static_cast<uint8_t *>(vpd_cpu) + p->vpd_cb_offset, &cb_va, 8);
    [queue_->args setAddress:vpd_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void bind_sidecar_args(bool is_compute, const Pipeline::SidecarLayout *override_sc = nullptr,
                         uint32_t cs_bgx = 0, uint32_t cs_bgy = 0, uint32_t cs_bgz = 0) {
    const Pipeline *p = is_compute ? cmp_.pso : gfx_.pso;
    const auto &sc = override_sc ? *override_sc : p->sc_layout;
    const uint8_t *raw_cpu = is_compute ? cmp_.root_args_cpu : gfx_.root_args_cpu;
    const uint32_t raw_size = is_compute ? cmp_.root_raw_size : gfx_.root_raw_size;
    void *top_cpu = nullptr;
    const uint64_t top_va = up_.alloc(sc.total_size, 16, &top_cpu);
    memset(top_cpu, 0, sc.total_size);
    if (raw_cpu && raw_size) {
      const size_t ncopy = std::min<size_t>(raw_size, sc.orig_size);
      memcpy(top_cpu, raw_cpu, ncopy);
    }
    if (sc.static_offset != UINT32_MAX && sc.static_va)
      memcpy(static_cast<uint8_t *>(top_cpu) + sc.static_offset, &sc.static_va, 8);

    uint64_t srv_sc_va = 0, smp_sc_va = 0;
    uint32_t srv_slots = 0, smp_slots = 0;
    sidecar_lookup_heap(queue_->device, heaps_.resource_heap, &srv_sc_va, &srv_slots);
    sidecar_lookup_heap(queue_->device, heaps_.sampler_heap, &smp_sc_va, &smp_slots);
    const uint64_t res_pool_va = sidecar_residency_pool_va(queue_->device);
    const uint64_t zero_va = queue_->zero_vb.gpuAddress;

    void *cb_cpu = nullptr;
    const uint64_t cb_va = up_.alloc(512, 256, &cb_cpu);
    auto *w = static_cast<uint32_t *>(cb_cpu);
    memset(w, 0, 512);
    for (uint32_t i = 0; i < sc.num_params && i < 32u; i++) {
      if (!sc.param_is_table[i] || !raw_cpu || sc.param_offsets[i] + 8u > raw_size) continue;
      if (sc.param_is_table[i] == 2u) {
        uint64_t srv_va = 0;
        memcpy(&srv_va, raw_cpu + sc.param_offsets[i], 8);
        uint32_t poff = D3DMTL_RESIDENCY_NONE, boff = 0;
        sidecar_lookup_sparse_buf(queue_->device, srv_va, &poff, &boff);
        w[i] = poff;
        w[64u + i] = boff;
        continue;
      }
      uint64_t tbl_va = 0;
      memcpy(&tbl_va, raw_cpu + sc.param_offsets[i], 8);
      const uint64_t hbase = sc.param_is_sampler[i] ? heaps_.sampler_heap : heaps_.resource_heap;
      if (tbl_va && hbase && tbl_va >= hbase) {
        w[i] = (uint32_t)((tbl_va - hbase) / D3DMTL_DESCRIPTOR_SIZE);
      }
    }
    w[32] = srv_slots;
    w[33] = smp_slots;
    w[34] = (uint32_t)metal_sample_count(queue_->device->mtl, 8);
    w[35] = sc.num_static_samplers;
    w[36] = gfx_.vrs_base_rate;
    w[37] = gfx_.vrs_c0;
    w[38] = gfx_.vrs_c1;
    w[39] = (gfx_.vrs_image && gfx_.vrs_img_va) ? gfx_.vrs_img_w : 0u;
    w[40] = (gfx_.vrs_image && gfx_.vrs_img_va) ? gfx_.vrs_img_h : 0u;
    w[41] = gfx_.vrs_img_row;
    w[42] = (!is_compute && gfx_.pso && gfx_.pso->samples > 0) ? (uint32_t)gfx_.pso->samples : 1u;
    w[43] = cs_bgx;
    w[44] = cs_bgy;
    w[45] = cs_bgz;
    if (!is_compute) {
      float vp_cb[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, gfx_.pso_cmd.depth_bias_slope, gfx_.pso_cmd.depth_bias_clamp};
      if (gfx_.vps.count > 0u) {
        for (uint32_t k = 0; k < 6u; k++) vp_cb[k] = gfx_.vps.vp[0][k];
      }
      memcpy(&w[48], vp_cb, sizeof(vp_cb));
      if (tir_eval_cov_va_) w[56] = tir_eval_w_;
    }

    const uint64_t v_t0 = srv_sc_va ? srv_sc_va : zero_va;
    const uint64_t v_t1 = smp_sc_va ? smp_sc_va : zero_va;
    const uint64_t v_t2 = res_pool_va ? res_pool_va : zero_va;
    const uint64_t v_t3 = sc.static_smp_sc_va ? sc.static_smp_sc_va : zero_va;
    memcpy(static_cast<uint8_t *>(top_cpu) + sc.cb_offset, &cb_va, 8);
    memcpy(static_cast<uint8_t *>(top_cpu) + sc.srv_sc_offset, &v_t0, 8);
    memcpy(static_cast<uint8_t *>(top_cpu) + sc.smp_sc_offset, &v_t1, 8);
    memcpy(static_cast<uint8_t *>(top_cpu) + sc.res_pool_offset, &v_t2, 8);
    memcpy(static_cast<uint8_t *>(top_cpu) + sc.static_smp_sc_offset, &v_t3, 8);
    if (sc.vrs_img_offset != UINT32_MAX) {
      const uint64_t v_t4 = tir_eval_cov_va_ ? tir_eval_cov_va_
                                             : ((gfx_.vrs_image && gfx_.vrs_img_va) ? gfx_.vrs_img_va : zero_va);
      memcpy(static_cast<uint8_t *>(top_cpu) + sc.vrs_img_offset, &v_t4, 8);
    }
    if (sc.a64_lock_offset != UINT32_MAX) {
      const uint64_t a64_va = atomic64_lock_buffer_va(queue_->device);
      const uint64_t v_a64 = a64_va ? a64_va : zero_va;
      memcpy(static_cast<uint8_t *>(top_cpu) + sc.a64_lock_offset, &v_a64, 8);
    }

    if (!is_compute && sc.vpd_cb_offset != UINT32_MAX) {
      void *vcb_cpu = nullptr;
      const uint64_t vcb_va = up_.alloc(512, 256, &vcb_cpu);
      auto *rows = static_cast<float *>(vcb_cpu);
      const uint32_t nv = std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS);
      for (uint32_t i = 0; i < D3DMTL_MAX_VIEWPORTS; i++) {
        float lo = 0.0f, hi = 1.0f;
        if (i < nv) {
          lo = std::min(gfx_.vps.vp[i][4], gfx_.vps.vp[i][5]);
          hi = std::max(gfx_.vps.vp[i][4], gfx_.vps.vp[i][5]);
        }
        rows[i * 4 + 0] = lo;
        rows[i * 4 + 1] = hi;
        rows[i * 4 + 2] = 0.0f;
        rows[i * 4 + 3] = 0.0f;
      }
      rows[16 * 4 + 0] = gfx_.blend[0];
      rows[16 * 4 + 1] = gfx_.blend[1];
      rows[16 * 4 + 2] = gfx_.blend[2];
      rows[16 * 4 + 3] = gfx_.blend[3];
      if (p->uses_float_blend) {
        memcpy(static_cast<uint8_t *>(vcb_cpu) + 17 * 16, p->float_blend_rows, sizeof(p->float_blend_rows));
      }
      memcpy(static_cast<uint8_t *>(top_cpu) + sc.vpd_cb_offset, &vcb_va, 8);
    }

    [queue_->args setAddress:top_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void bind_so_args(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci) {
    const Pipeline *p = gfx_.pso;
    void *so_cpu = nullptr;
    const uint64_t so_va = up_.alloc(p->so_top_size, 16, &so_cpu);
    memset(so_cpu, 0, p->so_top_size);
    if (gfx_.root_args_cpu && gfx_.root_raw_size) {
      const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, p->so_orig_size);
      memcpy(so_cpu, gfx_.root_args_cpu, ncopy);
    }
    if (p->so_static_offset != UINT32_MAX && p->so_static_va)
      memcpy(static_cast<uint8_t *>(so_cpu) + p->so_static_offset, &p->so_static_va, 8);
    uint32_t so_cb[16] = {};
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      so_cb[s] = gfx_.so_targets[s].va ? (uint32_t)std::min<uint64_t>(gfx_.so_targets[s].size, UINT32_MAX) : 0u;
      so_cb[4 + s] = p->so_strides[s];
      so_cb[8 + s] = gfx_.so_written_bytes[s];
      const uint64_t uav_va = gfx_.so_targets[s].va ? gfx_.so_targets[s].va : queue_->zero_vb.gpuAddress;
      memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[s], &uav_va, 8);
    }
    so_cb[12] = c ? c->vertex_count : ci->index_count;
    so_cb[13] = c ? c->start_vertex : 0u;
    so_cb[14] = c ? c->start_instance : ci->start_instance;
    so_cb[15] = 0u;
    void *cb_cpu = nullptr;
    const uint64_t cb_va = up_.alloc(64, 16, &cb_cpu);
    memcpy(cb_cpu, so_cb, sizeof(so_cb));
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_cb_offset, &cb_va, 8);
    const uint64_t vid_va = queue_->zero_vb.gpuAddress;
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_vid_srv_offset, &vid_va, 8);
    [queue_->args setAddress:so_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void run_vs_so_draw(uint32_t raw_prim, bool indexed, bool indirect,
                      uint32_t in_count, uint32_t instances, uint32_t start_loc, int32_t base_vertex, uint32_t start_instance,
                      uint64_t in_args_va, uint32_t est_in_count, uint64_t ib_va_in, uint32_t ib_size_in, uint32_t ib_type_in,
                      uint64_t override_root_va, bool allow_pred) {
    if (!wi_pending_.empty()) { compute(); end_encoder(); }
    const Pipeline *p = gfx_.pso;
    id<MTLComputePipelineState> ppso = get_so_vs_prep_pso(queue_->device);
    if (!ppso) return;
    const uint32_t isize = ib_type_in == MTLIndexTypeUInt32 ? 4u : 2u;
    uint32_t eff_ib_len = ib_size_in;
    const uint64_t eff_ib_va = (indexed && ib_va_in) ? vb_bounds_.lookup_ib(ib_va_in, ib_size_in, work_stamp_, &eff_ib_len) : 0ull;
    const bool need_map = so_vs_needs_vid_map(raw_prim, indexed);
    const uint32_t count_est = indirect ? std::max<uint32_t>(1u, est_in_count) : in_count;
    const uint32_t max_out = need_map ? so_vs_max_out_verts(raw_prim, std::max<uint32_t>(1u, count_est)) : 1u;

    void *tmp = nullptr;
    const uint64_t out_vid_va = need_map ? up_.alloc((uint64_t)max_out * 4ull, 16, &tmp) : queue_->zero_vb.gpuAddress;
    const uint64_t out_cb_va = up_.alloc(64, 16, &tmp);
    memset(tmp, 0, 64);
    const uint64_t out_draw_args_va = up_.alloc(32, 16, &tmp);
    memset(tmp, 0, 32);
    const uint64_t out_meta_va = (need_map && p->so_per_vertex_vb_mask) ? up_.alloc(16, 16, &tmp) : 0ull;
    if (out_meta_va) memset(tmp, 0, 16);

    SoVsPrepParams *sp = nullptr;
    const uint64_t sp_va = up_.alloc(sizeof(SoVsPrepParams), 16, (void **)&sp);
    memset(sp, 0, sizeof(SoVsPrepParams));
    sp->ib_va = eff_ib_va;
    sp->out_vid_va = out_vid_va;
    sp->in_args_va = in_args_va;
    sp->out_draw_args_va = out_draw_args_va;
    sp->out_cb_va = out_cb_va;
    sp->stats_va = so_stat_va_[0];
    sp->pred_va = (allow_pred && pred_enabled_) ? pred_va_ : 0ull;
    sp->pred_op = (allow_pred && pred_enabled_) ? pred_op_ : 0u;
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      sp->filled_va[s] = gfx_.so_targets[s].filled_size_va;
      sp->slot_size[s] = gfx_.so_targets[s].va ? (uint32_t)std::min<uint64_t>(gfx_.so_targets[s].size, UINT32_MAX) : 0u;
      sp->slot_stride[s] = p->so_strides[s];
      sp->slot_active[s] = (p->so_strides[s] != 0u && gfx_.so_targets[s].va != 0ull) ? 1u : 0u;
    }
    sp->ib_size = eff_ib_va ? eff_ib_len : 0u;
    sp->isize = isize;
    sp->prim = raw_prim;
    sp->cut_mode = p->ib_strip_cut;
    sp->indexed = indexed ? 1u : 0u;
    sp->indirect = indirect ? 1u : 0u;
    sp->in_count = in_count;
    sp->instances = instances;
    sp->start_loc = start_loc;
    sp->base_vertex = base_vertex;
    sp->start_instance = start_instance;
    sp->max_out = max_out;
    sp->no_raster = p->so_no_raster ? 1u : 0u;
    sp->out_meta_va_lo = (uint32_t)(out_meta_va & 0xffffffffull);
    sp->out_meta_va_hi = (uint32_t)(out_meta_va >> 32);

    struct ExpandedVb { uint32_t phys; uint64_t va; uint32_t stride; };
    std::vector<ExpandedVb> exp_vbs;

    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:ppso];
    [queue_->aux_args setAddress:sp_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];

    if (need_map && p->so_per_vertex_vb_mask) {
      id<MTLComputePipelineState> epso = get_so_expand_vb_pso(queue_->device);
      if (epso) {
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                     visibilityOptions:MTL4VisibilityOptionDevice];
        [enc setComputePipelineState:epso];
        for (uint32_t m = 0; m < kMetalVertexBufferSlots; m++) {
          if (!(p->so_per_vertex_vb_mask & (1u << m))) continue;
          const uint32_t d3d_s = p->has_high_vb ? p->vb_phys_to_d3d[m] : m;
          const auto &vb = gfx_.vbs[d3d_s];
          if (!vb.stride) continue;
          const uint64_t dst_va = up_.alloc((uint64_t)max_out * vb.stride, 16, &tmp);
          const uint64_t eff_vb_va = vb.va ? vb_bounds_.lookup_vb(vb.va, vb.size, work_stamp_) : 0ull;
          SoExpandVbParams *ep = nullptr;
          const uint64_t ep_va = up_.alloc(sizeof(SoExpandVbParams), 16, (void **)&ep);
          *ep = {eff_vb_va, dst_va, out_vid_va, out_meta_va, eff_vb_va ? vb.size : 0u, vb.stride, max_out, 0u};
          [queue_->aux_args setAddress:ep_va atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          const uint32_t tg = std::min<uint32_t>(64u, std::max<uint32_t>(1u, max_out));
          [enc dispatchThreads:MTLSizeMake(max_out, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
          exp_vbs.push_back({m, dst_va, vb.stride});
        }
      }
    }
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;

    if (!prepare_draw(true)) return;
    sum_->draws++;
    sum_->use(gfx_.pso);
    peek_after_draw_ = true;
    pass_uav_ = true;

    void *so_cpu = nullptr;
    const uint64_t so_va = up_.alloc(p->so_top_size, 16, &so_cpu);
    memset(so_cpu, 0, p->so_top_size);
    if (override_root_va) {
      id<MTLBuffer> rbuf = nil;
      uint64_t roff = 0;
      if (queue_->device->find_buffer(override_root_va, &rbuf, &roff) && rbuf && rbuf.storageMode == MTLStorageModeShared) {
        const size_t ncopy = std::min<size_t>(p->so_orig_size, (size_t)(rbuf.length - roff));
        memcpy(so_cpu, static_cast<const uint8_t *>(rbuf.contents) + roff, ncopy);
      }
    } else if (gfx_.root_args_cpu && gfx_.root_raw_size) {
      const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, p->so_orig_size);
      memcpy(so_cpu, gfx_.root_args_cpu, ncopy);
    }
    if (p->so_static_offset != UINT32_MAX && p->so_static_va)
      memcpy(static_cast<uint8_t *>(so_cpu) + p->so_static_offset, &p->so_static_va, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_cb_offset, &out_cb_va, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_vid_srv_offset, &out_vid_va, 8);
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      const uint64_t uav_va = gfx_.so_targets[s].va ? gfx_.so_targets[s].va : queue_->zero_vb.gpuAddress;
      memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[s], &uav_va, 8);
    }
    [queue_->args setAddress:so_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;

    for (const auto &ev : exp_vbs) {
      [queue_->args setAddress:ev.va attributeStride:ev.stride atIndex:kIRVertexBufferBindPoint + ev.phys];
      bound_vbs_[ev.phys] = {UINT64_MAX, 0, 0};
    }
    if (!exp_vbs.empty()) vb_dirty_mask_ = ~0u;

    const uint32_t list_prim = so_vs_expanded_list_prim(raw_prim);
    const MTLPrimitiveType draw_prim = (MTLPrimitiveType)ia_metal_primitive(list_prim);
    [queue_->args setAddress:out_draw_args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
    [queue_->args setAddress:draw_uniforms_va(0u) atIndex:kIRArgumentBufferUniformsBindPoint];
    [render_ drawPrimitives:draw_prim indirectBuffer:out_draw_args_va];
    end_encoder();
    pending_after_ |= MTLStageVertex | MTLStageDispatch;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  struct SoGsRunCtx {
    uint64_t cb_va = 0;
    uint64_t state_va = 0;
    uint64_t stage_va = 0;
    uint64_t counts_va = 0;
    uint32_t max_inv = 0;
  };

  SoGsRunCtx begin_so_gs(uint32_t eff_prim, bool indirect, uint32_t in_count, uint32_t instances,
                         uint64_t in_args_va, uint32_t max_inv, bool allow_pred) {
    if (!wi_pending_.empty()) { compute(); end_encoder(); }
    SoGsRunCtx ctx;
    const Pipeline *p = gfx_.pso;
    id<MTLComputePipelineState> ppso = get_so_gs_prep_pso(queue_->device);
    if (!p || !ppso || !max_inv) return ctx;
    const SoGsPlan &pl = p->so_gs_plan;
    const uint64_t stage_bytes = (uint64_t)max_inv * (uint64_t)pl.max_verts * (uint64_t)(1u + pl.stage_words) * 4ull;
    const uint64_t counts_bytes = (uint64_t)max_inv * 4ull;
    void *tmp = nullptr;
    ctx.cb_va = up_.alloc(64, 16, &tmp);
    memset(tmp, 0, 64);
    ctx.state_va = up_.alloc(sizeof(SoGsCompactState), 16, &tmp);
    memset(tmp, 0, sizeof(SoGsCompactState));
    ctx.stage_va = up_.alloc(std::max<uint64_t>(16ull, stage_bytes), 16, &tmp);
    void *cnt_cpu = nullptr;
    ctx.counts_va = up_.alloc(std::max<uint64_t>(16ull, counts_bytes), 16, &cnt_cpu);
    memset(cnt_cpu, 0, std::max<uint64_t>(16ull, counts_bytes));
    ctx.max_inv = max_inv;

    SoGsPrepParams *pp = nullptr;
    const uint64_t pp_va = up_.alloc(sizeof(SoGsPrepParams), 16, (void **)&pp);
    *pp = {
        in_args_va, ctx.cb_va, ctx.state_va,
        (allow_pred && pred_enabled_) ? pred_va_ : 0ull,
        eff_prim, indirect ? 1u : 0u, in_count, instances,
        std::max<uint32_t>(1u, pl.gs_inst_count), std::max<uint32_t>(1u, pl.max_verts),
        max_inv, (allow_pred && pred_enabled_) ? pred_op_ : 0u,
    };

    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:ppso];
    [queue_->aux_args setAddress:pp_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch | MTLStageBlit;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
    return ctx;
  }

  void bind_so_gs_args(const SoGsRunCtx &ctx, uint64_t override_root_va) {
    const Pipeline *p = gfx_.pso;
    void *so_cpu = nullptr;
    const uint64_t so_va = up_.alloc(p->so_top_size, 16, &so_cpu);
    memset(so_cpu, 0, p->so_top_size);
    if (override_root_va) {
      id<MTLBuffer> rbuf = nil;
      uint64_t roff = 0;
      if (queue_->device->find_buffer(override_root_va, &rbuf, &roff) && rbuf && rbuf.storageMode == MTLStorageModeShared) {
        const size_t ncopy = std::min<size_t>(p->so_orig_size, (size_t)(rbuf.length - roff));
        memcpy(so_cpu, static_cast<const uint8_t *>(rbuf.contents) + roff, ncopy);
      }
    } else if (gfx_.root_args_cpu && gfx_.root_raw_size) {
      const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, p->so_orig_size);
      memcpy(so_cpu, gfx_.root_args_cpu, ncopy);
    }
    if (p->so_static_offset != UINT32_MAX && p->so_static_va)
      memcpy(static_cast<uint8_t *>(so_cpu) + p->so_static_offset, &p->so_static_va, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_cb_offset, &ctx.cb_va, 8);
    const uint64_t zva = queue_->zero_vb.gpuAddress;
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_vid_srv_offset, &zva, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[0], &ctx.stage_va, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[1], &ctx.counts_va, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[2], &zva, 8);
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_uav_offset[3], &zva, 8);
    [queue_->args setAddress:so_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void finish_so_gs(const SoGsRunCtx &ctx) {
    const Pipeline *p = gfx_.pso;
    if (!p || !ctx.max_inv) return;
    id<MTLComputePipelineState> cpso = get_so_gs_count_pso(queue_->device);
    id<MTLComputePipelineState> ppso = get_so_gs_prefix_pso(queue_->device);
    id<MTLComputePipelineState> spso = get_so_gs_scatter_pso(queue_->device);
    if (!cpso || !ppso || !spso) return;
    pass_uav_ = true;
    end_encoder();
    pending_after_ |= MTLStageMesh | MTLStageObject;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;

    if (!active_pstats_.empty()) flush_pstat_state();
    const SoGsPlan &pl = p->so_gs_plan;
    void *tmp = nullptr;
    const uint64_t inv_prims_va = up_.alloc((uint64_t)ctx.max_inv * 16ull, 16, &tmp);
    const uint64_t inv_base_va = up_.alloc((uint64_t)ctx.max_inv * 16ull, 16, &tmp);
    SoGsCompactParams *cp = nullptr;
    const uint64_t cp_va = up_.alloc(sizeof(SoGsCompactParams), 16, (void **)&cp);
    memset(cp, 0, sizeof(SoGsCompactParams));
    cp->stage_va = ctx.stage_va;
    cp->counts_va = ctx.counts_va;
    cp->inv_prims_va = inv_prims_va;
    cp->inv_base_va = inv_base_va;
    cp->state_va = ctx.state_va;
    cp->pstat_gs_va = active_pstats_.empty() ? 0ull : active_pstats_[0].va;
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      cp->slot_va[s] = gfx_.so_targets[s].va;
      cp->filled_va[s] = gfx_.so_targets[s].filled_size_va;
      cp->stats_va[s] = so_stat_va_[s];
      cp->slot_size[s] = gfx_.so_targets[s].va ? (uint32_t)std::min<uint64_t>(gfx_.so_targets[s].size, UINT32_MAX) : 0u;
      cp->slot_stride[s] = pl.slot_strides[s];
      cp->slot_stream[s] = pl.slot_stream[s];
      cp->slot_active[s] = ((pl.slot_active_mask & (1u << s)) && pl.slot_strides[s] && gfx_.so_targets[s].va) ? 1u : 0u;
    }
    cp->max_verts = pl.max_verts;
    cp->stage_words = pl.stage_words;
    cp->out_vpp = pl.out_vpp;
    cp->max_inv = ctx.max_inv;
    cp->num_copies = (uint32_t)std::min<size_t>(pl.copies.size(), kSoGsMaxCopies);
    for (uint32_t i = 0; i < cp->num_copies; i++) {
      const auto &e = pl.copies[i];
      cp->copies[i * 2u] = (uint32_t)e.stream | ((uint32_t)e.slot << 8) | ((uint32_t)e.dst_byte_off << 16);
      cp->copies[i * 2u + 1u] = (uint32_t)e.stage_word;
    }

    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [queue_->aux_args setAddress:cp_va atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    const uint32_t tg = std::min<uint32_t>(64u, std::max<uint32_t>(1u, ctx.max_inv));
    [enc setComputePipelineState:cpso];
    [enc dispatchThreads:MTLSizeMake(ctx.max_inv, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setComputePipelineState:ppso];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setComputePipelineState:spso];
    [enc dispatchThreads:MTLSizeMake(ctx.max_inv, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    [enc endEncoding];
    pending_after_ |= MTLStageDispatch | MTLStageMesh;
    pending_before_ |= MTLStageAll;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void finish_so_draw(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci, MTLStages producer_stage) {
    const Pipeline *p = gfx_.pso;
    const uint32_t count = c ? c->vertex_count : ci->index_count;
    const uint32_t instances = c ? c->instance_count : ci->instance_count;
    uint64_t prims = count;
    if (p->gs) {
      const uint32_t prim = c ? c->primitive : ci->primitive;
      if (prim == 1) prims = count / 2;
      else if (prim == 2) prims = count > 1 ? count - 1 : 0;
      else if (prim == 3) prims = count / 3;
      else if (prim == 4) prims = count > 2 ? count - 2 : 0;
    }
    const uint64_t verts_out = prims * std::max<uint32_t>(1u, p->so_max_verts) * (uint64_t)instances;
    bool wrote_filled = false;
    for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
      if (!gfx_.so_targets[s].va || !p->so_strides[s]) continue;
      const uint64_t next_b = std::min<uint64_t>((uint64_t)gfx_.so_written_bytes[s] + verts_out * p->so_strides[s],
                                                 gfx_.so_targets[s].size);
      gfx_.so_written_bytes[s] = (uint32_t)std::min<uint64_t>(next_b, UINT32_MAX);
      if (gfx_.so_targets[s].filled_size_va) {
        wi_pending_.push_back({gfx_.so_targets[s].filled_size_va, (uint32_t)(next_b & 0xffffffffu), 0u});
        wrote_filled = true;
      }
    }
    pass_uav_ = true;
    end_encoder();
    pending_after_ |= producer_stage;
    pending_before_ |= MTLStageAll;
    must_barrier_ = true;
    if (wrote_filled) {
      compute();
      flush_write_immediate();
      [compute_ barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch | MTLStageBlit
                        visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(MTLStageDispatch, MTLStageDispatch | MTLStageBlit);
      pending_after_ |= MTLStageDispatch;
      pending_before_ |= MTLStageAll;
      must_barrier_ = true;
    }
  }

  void sync_bc_cast_shadows_out(id<MTLTexture> src_filter) {
    if (!d3d12mtl::backend::bc_cast_shadow_any_dirty_out(queue_->device, src_filter)) return;
    if (kind_ != Kind::None) end_encoder();
    if (d3d12mtl::backend::bc_cast_shadow_sync_out(queue_->device, cb_, src_filter)) {
      pending_after_ |= MTLStageBlit;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      late_ready_ = false;
    }
  }

  void sync_min_lod_shadows() {
    const bool need_ml = d3d12mtl::backend::min_lod_shadow_any_dirty(queue_->device);
    const bool need_bc = d3d12mtl::backend::bc_cast_shadow_any_dirty_in(queue_->device);
    const bool need_sn = d3d12mtl::backend::bc_snorm_shadow_any_dirty(queue_->device);
    if (!need_ml && !need_bc && !need_sn) return;
    if (kind_ != Kind::None) end_encoder();
    bool synced = false;
    if (need_ml && d3d12mtl::backend::min_lod_shadow_sync(queue_->device, cb_)) synced = true;
    if (need_bc && d3d12mtl::backend::bc_cast_shadow_sync_in(queue_->device, cb_)) synced = true;
    if (need_sn && d3d12mtl::backend::bc_snorm_shadow_sync(queue_->device, cb_, queue_->aux_args)) synced = true;
    if (synced) {
      pending_after_ |= MTLStageBlit | MTLStageDispatch;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      late_ready_ = false;
    }
  }

  template <typename Fn>
  void run_view_instanced(Fn &&fn) {
    if (!pclears_.empty()) flush_clears();
    Pipeline *orig = gfx_.pso;
    const uint8_t nviews = orig->vi_count;
    const bool masking = orig->vi_masking;
    const bool w_vpi = orig->vi_writes_vpi;
    const bool w_rtai = orig->vi_writes_rtai;
    const auto saved_vps = gfx_.vps;
    const auto saved_scs = gfx_.scs;
    const auto saved_rts = gfx_.rts;
    orig->vi_count = 0;
    for (uint8_t v = 0; v < nviews; v++) {
      if (masking && !(gfx_.view_mask & (1u << v))) continue;
      Pipeline *vp = orig->vi_variants[v];
      if (!vp) continue;
      gfx_.pso = vp;
      gfx_.pso_dirty = true;
      if (!w_vpi) {
        const uint8_t vi_idx = orig->vi_vp[v];
        gfx_.vps.count = 1;
        if (vi_idx < saved_vps.count && vi_idx < D3DMTL_MAX_VIEWPORTS)
          memcpy(gfx_.vps.vp[0], saved_vps.vp[vi_idx], sizeof(gfx_.vps.vp[0]));
        else
          memset(gfx_.vps.vp[0], 0, sizeof(gfx_.vps.vp[0]));
        gfx_.scs.count = 1;
        if (vi_idx < saved_scs.count && vi_idx < D3DMTL_MAX_VIEWPORTS)
          memcpy(gfx_.scs.rect[0], saved_scs.rect[vi_idx], sizeof(gfx_.scs.rect[0]));
        else
          memset(gfx_.scs.rect[0], 0, sizeof(gfx_.scs.rect[0]));
        gfx_.vps_dirty = true;
        gfx_.scs_dirty = true;
      }
      if (!w_rtai) {
        const uint8_t rt_off = orig->vi_rt[v];
        gfx_.rts = saved_rts;
        for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
          if (gfx_.rts.rt[i].texture) {
            gfx_.rts.rt[i].slice += rt_off;
            gfx_.rts.rt[i].layers = 1;
          }
        }
        if (gfx_.rts.dsv.texture) {
          gfx_.rts.dsv.slice += rt_off;
          gfx_.rts.dsv.layers = 1;
        }
        gfx_.rts_dirty = true;
      }
      fn();
    }
    orig->vi_count = nviews;
    gfx_.pso = orig;
    gfx_.pso_dirty = true;
    if (!w_vpi) {
      gfx_.vps = saved_vps;
      gfx_.scs = saved_scs;
      gfx_.vps_dirty = true;
      gfx_.scs_dirty = true;
    }
    if (!w_rtai) {
      gfx_.rts = saved_rts;
      gfx_.rts_dirty = true;
    }
  }

  void run_tess_ref_draw(bool indexed, bool indirect,
                         uint32_t count, uint32_t instances, uint32_t start_vertex, int32_t base_vertex, uint32_t start_instance,
                         uint64_t ib_va, uint32_t ib_size, uint32_t ib_type,
                         uint64_t indirect_args_va, uint32_t est_patches, uint64_t override_root_va, bool allow_pred) {
    if (!wi_pending_.empty()) { compute(); end_encoder(); }
    Pipeline *p = gfx_.pso;
    if (!p || !p->tess_ref) return;
    const TessRefState &st = *p->tess_ref;
    const uint32_t in_cp = std::max<uint32_t>(1u, st.plan.in_cp);
    const uint32_t list_prim = (st.plan.output_prim == 1u) ? 0u : (st.plan.output_prim == 2u) ? 1u : 3u;
    const MTLPrimitiveType mtl_prim = (MTLPrimitiveType)ia_metal_primitive(list_prim);
    const uint32_t ib_stride = (ib_type == MTLIndexTypeUInt32) ? 4u : 2u;
    uint32_t eff_ib_len = ib_size;
    const uint64_t eff_ib_va = (indexed && ib_va) ? vb_bounds_.lookup_ib(ib_va, ib_size, work_stamp_, &eff_ib_len) : 0ull;

    IRDrawInfo info = {};
    MTLSize obj = MTLSizeMake(1, 1, 1), mesh = MTLSizeMake(1, 1, 1);
    uint32_t overlap = 0;
    uint32_t gs_vstride = 0;
    if (p->gs) {
      if (!mesh_setup(list_prim, false, 1u, &info, &obj, &mesh, &overlap)) return;
      gs_vstride = info.objectThreadgroupVertexStride;
    }

    uint32_t total_patches = 0;
    uint32_t chunk_cap = 1;
    if (!indirect) {
      const uint32_t ppi = count / in_cp;
      total_patches = ppi * instances;
      if (!total_patches) return;
      const uint32_t bytes_pp = in_cp * st.plan.vs_stride_dwords * 4u +
                                std::max<uint32_t>(1u, st.plan.out_cp) * st.plan.cp_stride_dwords * 4u +
                                st.plan.pc_stride_dwords * 4u + 64u;
      const uint32_t mf = (uint32_t)std::clamp<float>(std::ceil(st.plan.max_tess_factor), 1.0f, 64.0f);
      const uint32_t max_pts_pp = (st.plan.domain == 1u) ? (mf * (mf + 1u))
                                : (st.plan.domain == 2u) ? (1u + 3u * (mf / 2u + 1u) * (mf / 2u + 2u))
                                                         : ((mf + 1u) * (mf + 1u));
      const uint32_t max_verts_pp = (st.plan.output_prim == 1u) ? max_pts_pp
                                  : (st.plan.output_prim == 2u) ? (mf * mf * 2u + 64u)
                                                                : (mf * mf * 6u + 64u);
      const uint32_t verts_cap = (4u << 20) / std::max<uint32_t>(1u, max_verts_pp);
      const uint32_t pts_cap = (4u << 20) / std::max<uint32_t>(1u, max_pts_pp);
      chunk_cap = std::max<uint32_t>(1u, std::min<uint32_t>({2048u, (32u << 20) / std::max<uint32_t>(256u, bytes_pp), verts_cap, pts_cap}));
      if (p->gs) chunk_cap = std::min<uint32_t>(chunk_cap, 7u);
    } else {
      total_patches = std::max<uint32_t>(1u, est_patches);
      chunk_cap = (p->gs && total_patches <= 256u) ? std::min<uint32_t>(total_patches, 7u) : total_patches;
    }

    const uint64_t pred_va = (allow_pred && pred_enabled_) ? pred_va_ : 0ull;
    const uint32_t pred_op = (allow_pred && pred_enabled_) ? pred_op_ : 0u;

    for (uint32_t bp = 0; bp < total_patches; bp += chunk_cap) {
      const uint32_t chunk = std::min<uint32_t>(chunk_cap, total_patches - bp);
      end_encoder();
      id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
      pending_after_ |= MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageDispatch | MTLStageFragment;
      pending_before_ |= MTLStageDispatch;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      apply_pending_barrier(enc);
      TessRefPrepassOut pre;
      const auto up_alloc = [&](size_t sz, size_t al, void **cpu) -> uint64_t { return up_.alloc(sz, al, cpu); };
      const bool pok = tess_ref_encode_prepass(
          queue_->device, enc, queue_->aux_args, queue_->zero_vb, up_alloc, st,
          gfx_.root_args_cpu, gfx_.root_raw_size, override_root_va,
          heaps_.resource_heap, heaps_.sampler_heap,
          indexed, indirect, count, instances, bp, chunk,
          start_vertex, base_vertex, start_instance,
          eff_ib_va, eff_ib_va ? eff_ib_len : 0u, ib_stride,
          indirect_args_va, gs_vstride, pred_va, pred_op, &pre);
      [enc endEncoding];
      pending_after_ |= MTLStageDispatch;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      if (!pok) return;

      struct RootGuard {
        GfxState &g;
        uint64_t &bound;
        uint64_t old_va;
        const uint8_t *old_cpu;
        uint32_t old_sz, old_raw;
        ~RootGuard() {
          g.root_args = old_va;
          g.root_args_cpu = old_cpu;
          g.root_size = old_sz;
          g.root_raw_size = old_raw;
          bound = 0;
        }
      } rg{gfx_, bound_root_args_, gfx_.root_args, gfx_.root_args_cpu, gfx_.root_size, gfx_.root_raw_size};
      gfx_.root_args = pre.ds_root_va;
      gfx_.root_args_cpu = pre.ds_root_cpu;
      gfx_.root_size = st.ds_layout.total_size;
      gfx_.root_raw_size = st.ds_layout.total_size;
      bound_root_args_ = 0;

      if (p->so_cull_companion) {
        Pipeline *orig = gfx_.pso;
        gfx_.pso = orig->so_cull_companion;
        gfx_.pso_dirty = true;
        run_vs_so_draw(list_prim, false, true, 0u, 1u, 0u, 0, 0u,
                       pre.draw_args_va, pre.max_verts, 0ull, 0u, 0u, 0ull, false);
        gfx_.pso = orig;
        gfx_.pso_dirty = true;
      }

      if (p->stream_out && !p->gs) {
        run_vs_so_draw(list_prim, false, true, 0u, 1u, 0u, 0, 0u,
                       pre.draw_args_va, pre.max_verts, 0ull, 0u, 0u, 0ull, false);
      } else if (p->stream_out && p->gs && p->so_gs_two_pass) {
        const uint32_t max_inv = std::max<uint32_t>(1u, pre.max_prims * p->so_gs_plan.gs_inst_count);
        SoGsRunCtx ctx = begin_so_gs(list_prim, true, 0u, 0u, pre.draw_args_va, max_inv, false);
        if (prepare_draw(true)) {
          sum_->draws++;
          sum_->use(gfx_.pso);
          peek_after_draw_ = true;
          pass_uav_ = true;
          bind_mesh_draw(info, pre.draw_args_va);
          bind_so_gs_args(ctx, 0ull);
          struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
          [render_ drawMeshThreadgroupsWithIndirectBuffer:pre.gs_grid_va
                              threadsPerObjectThreadgroup:obj
                                threadsPerMeshThreadgroup:mesh];
          finish_so_gs(ctx);
        }
      } else if (p->gs) {
        if (prepare_draw(true)) {
          sum_->draws++;
          sum_->use(gfx_.pso);
          peek_after_draw_ = true;
          if (p->writes_uav) pass_uav_ = true;
          bind_mesh_draw(info, pre.draw_args_va);
          struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
          [render_ drawMeshThreadgroupsWithIndirectBuffer:pre.gs_grid_va
                              threadsPerObjectThreadgroup:obj
                                threadsPerMeshThreadgroup:mesh];
        }
      } else {
        if (prepare_draw(true)) {
          sum_->draws++;
          sum_->use(gfx_.pso);
          peek_after_draw_ = true;
          if (p->writes_uav) pass_uav_ = true;
          [queue_->args setAddress:pre.draw_args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [queue_->args setAddress:draw_uniforms_va(0u) atIndex:kIRArgumentBufferUniformsBindPoint];
          [render_ drawPrimitives:mtl_prim indirectBuffer:pre.draw_args_va];
        }
      }
      if (bp + chunk < total_patches) {
        end_encoder();
        pending_after_ |= MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment;
        pending_before_ |= MTLStageDispatch;
        pending_vis_ |= MTL4VisibilityOptionDevice;
        must_barrier_ = true;
      }
    }
  }

  void draw(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci) {
    const uint32_t draw_vcnt = c ? c->vertex_count : ci->index_count;
    const uint32_t draw_icnt = c ? c->instance_count : ci->instance_count;
    if (!draw_vcnt || !draw_icnt) return;
    sync_min_lod_shadows();
    uint64_t pred_indirect = 0;
    if (gfx_.pso && gfx_.pso->async) {
      if (Pipeline *r = gfx_.pso->async->ready()) gfx_.pso = r;
    }
    if (gfx_.pso && gfx_.pso->vi_count > 0) {
      run_view_instanced([&]() { draw(c, ci); });
      return;
    }
    note_pstat_draw(c, ci);
    if (gfx_.pso && gfx_.pso->split_rt_hi) {
      Pipeline *orig = gfx_.pso;
      Pipeline *hi = orig->split_rt_hi;
      orig->split_rt_hi = nullptr;
      draw(c, ci);
      orig->split_rt_hi = hi;
      gfx_.pso = hi;
      gfx_.pso_dirty = true;
      gfx_.rts_dirty = true;
      draw(c, ci);
      gfx_.pso = orig;
      gfx_.pso_dirty = true;
      gfx_.rts_dirty = true;
      return;
    }
    if (gfx_.pso && gfx_.pso->tess_ref) {
      run_tess_ref_draw(ci != nullptr, false,
                        c ? c->vertex_count : ci->index_count,
                        c ? c->instance_count : ci->instance_count,
                        c ? c->start_vertex : ci->start_index,
                        ci ? ci->base_vertex : 0,
                        c ? c->start_instance : ci->start_instance,
                        gfx_.ib.va, gfx_.ib.size, gfx_.ib.index_type,
                        0ull, 0u, 0ull, true);
      return;
    }
    if (gfx_.pso && gfx_.pso->so_cull_companion) {
      Pipeline *orig = gfx_.pso;
      const uint32_t raw_p = c ? c->primitive : ci->primitive;
      const uint32_t imult = std::max<uint32_t>(1u, orig->so_cull_companion->gs_inst_mult);
      gfx_.pso = orig->so_cull_companion;
      gfx_.pso_dirty = true;
      run_vs_so_draw(raw_p, ci != nullptr, false,
                     c ? c->vertex_count : ci->index_count,
                     (c ? c->instance_count : ci->instance_count) * imult,
                     c ? c->start_vertex : ci->start_index,
                     ci ? ci->base_vertex : 0,
                     c ? c->start_instance : ci->start_instance,
                     0ull, 0u, gfx_.ib.va, gfx_.ib.size, gfx_.ib.index_type, 0ull, true);
      gfx_.pso = orig;
      gfx_.pso_dirty = true;
    }
    const uint32_t raw_prim = c ? c->primitive : ci->primitive;
    const MTLPrimitiveType mtl_prim = (MTLPrimitiveType)ia_metal_primitive(raw_prim);
    const uint32_t isize_pre = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u;
    uint64_t ia_ib_va = 0;
    uint32_t ia_out_count = 0;
    const bool no_gs_tess = !(gfx_.pso && (gfx_.pso->gs || gfx_.pso->tess));
    if (no_gs_tess && gfx_.pso && gfx_.pso->stream_out && !gfx_.pso->mesh) {
      const uint32_t imult = std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult);
      run_vs_so_draw(raw_prim, ci != nullptr, false,
                     c ? c->vertex_count : ci->index_count,
                     (c ? c->instance_count : ci->instance_count) * imult,
                     c ? c->start_vertex : ci->start_index,
                     ci ? ci->base_vertex : 0,
                     c ? c->start_instance : ci->start_instance,
                     0ull, 0u, gfx_.ib.va, gfx_.ib.size, gfx_.ib.index_type, 0ull, true);
      return;
    }
    if (no_gs_tess) {
      if (ci && (raw_prim == kIaPrimLineStripAdj || raw_prim == kIaPrimTriStripAdj) &&
          gfx_.pso && gfx_.pso->ib_strip_cut != 0u && !pred_enabled_) {
        id<MTLComputePipelineState> epso = get_ia_strip_expand_pso(queue_->device);
        if (epso && gfx_.ib.va && ci->index_count && ci->instance_count) {
          const uint32_t list_prim = ia_expanded_list_prim(raw_prim, true);
          const MTLPrimitiveType lmtl = (MTLPrimitiveType)ia_metal_primitive(list_prim);
          const uint32_t max_out = ia_expanded_max_indices(raw_prim, ci->index_count, true);
          void *tmp = nullptr;
          const uint64_t out_ib_va = up_.alloc((uint64_t)max_out * 4ull, 16, &tmp);
          const uint64_t out_args_va = up_.alloc(32, 16, &tmp);
          memset(tmp, 0, 32);
          const uint64_t out_grid_va = up_.alloc(16, 16, &tmp);
          memset(tmp, 0, 16);
          IaStripExpandParams *ep = nullptr;
          const uint64_t ep_va = up_.alloc(sizeof(IaStripExpandParams), 16, (void **)&ep);
          *ep = {
              gfx_.ib.va, out_ib_va, 0ull, out_args_va, out_grid_va,
              gfx_.ib.size, isize_pre, raw_prim, gfx_.pso->ib_strip_cut, 1u, 0u,
              ci->index_count, ci->instance_count, ci->start_index, ci->base_vertex, ci->start_instance,
              1u, max_out, 1u,
          };
          end_encoder();
          id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
          must_barrier_ = true;
          apply_pending_barrier(enc);
          [enc setComputePipelineState:epso];
          [queue_->aux_args setAddress:ep_va atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
          [enc endEncoding];
          must_barrier_ = true;
          if (!prepare_draw(true)) return;
          sum_->draws++;
          sum_->use(gfx_.pso);
          peek_after_draw_ = true;
          if (gfx_.pso->writes_uav) pass_uav_ = true;
          [queue_->args setAddress:draw_uniforms_va(2u) atIndex:kIRArgumentBufferUniformsBindPoint];
          [queue_->args setAddress:out_args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawIndexedPrimitives:lmtl indexType:MTLIndexTypeUInt32 indexBuffer:out_ib_va
                       indexBufferLength:(uint64_t)max_out * 4ull indirectBuffer:out_args_va];
          return;
        }
      }
      if (ci && ia_indexed_needs_rewrite(raw_prim, gfx_.ib.va, gfx_.ib.size, isize_pre, ci->start_index, ci->index_count)) {
        ia_ib_va = emit_ia_rewrite(gfx_.ib.va, gfx_.ib.size, isize_pre, ci->start_index, ci->index_count, raw_prim, true, &ia_out_count);
        if (!ia_out_count) return;
      } else if (c && ia_is_adjacency(raw_prim)) {
        ia_ib_va = emit_ia_rewrite(0, 0, 4u, c->start_vertex, c->vertex_count, raw_prim, false, &ia_out_count);
        if (!ia_out_count) return;
      }
    }
    const uint32_t pred_imult =
        (gfx_.pso && !gfx_.pso->gs && !gfx_.pso->tess) ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult) : 1u;
    if (pred_enabled_ && no_gs_tess) {
      if (ia_ib_va) {
        const uint32_t vals[5] = {ia_out_count, (c ? c->instance_count : ci->instance_count) * pred_imult, 0u,
                                  (uint32_t)(ci ? ci->base_vertex : 0), c ? c->start_instance : ci->start_instance};
        pred_indirect = emit_pred_args(5, vals, false);
      } else if (c) {
        const uint32_t vals[4] = {c->vertex_count, c->instance_count * pred_imult, c->start_vertex, c->start_instance};
        pred_indirect = emit_pred_args(4, vals, false);
      } else {
        const uint32_t vals[5] = {ci->index_count, ci->instance_count * pred_imult, ci->start_index, (uint32_t)ci->base_vertex,
                                  ci->start_instance};
        pred_indirect = emit_pred_args(5, vals, false);
      }
    }
    uint64_t vis_draw_est = 0;
    if (vis_state_.has_active() && !pred_indirect) {
      uint32_t rw = 1, rh = 1;
      rt_size(&rw, &rh);
      uint32_t sc = 1;
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++)
        if (gfx_.rts.rt[i].texture) {
          id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
          if (t && t.sampleCount > sc) sc = (uint32_t)t.sampleCount;
          break;
        }
      if (sc == 1 && gfx_.rts.dsv.texture) {
        id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
        if (t && t.sampleCount > sc) sc = (uint32_t)t.sampleCount;
      }
      const uint32_t raw_inst = c ? c->instance_count : ci->instance_count;
      vis_draw_est = (uint64_t)rw * (uint64_t)rh * (uint64_t)sc * (uint64_t)std::max<uint32_t>(1u, raw_inst);
      if (vis_state_.slot_open && vis_state_.span_est_samples + vis_draw_est >= (1ull << 31)) {
        vis_state_.slot_open = false;
        vis_state_.span_est_samples = 0;
      }
    }
    if (!prepare_draw( pred_indirect != 0)) return;
    if (vis_state_.has_active() && !pred_indirect) vis_state_.span_est_samples += vis_draw_est;
    sum_->draws++;
    sum_->use(gfx_.pso);
    peek_after_draw_ = true;
    if (gfx_.pso->writes_uav) pass_uav_ = true;
    if (peek_tex_ && gfx_.pso && peek_names_.size() < 300 && peek_names_.find(gfx_.pso->name) == std::string::npos)
      peek_names_ += "#" + std::to_string(gfx_.pso->id) + " " + gfx_.pso->name + " ";
    auto ensure_zero_ib = [&](uint64_t need_bytes, uint64_t *out_len) -> uint64_t {
      if (!queue_->zero_ib) {
        queue_->zero_ib = [queue_->device->mtl
            newBufferWithLength:65536
                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        memset(queue_->zero_ib.contents, 0, 65536);
        queue_->device->add(queue_->zero_ib);
      }
      if (need_bytes <= queue_->zero_ib.length) {
        *out_len = queue_->zero_ib.length;
        return queue_->zero_ib.gpuAddress;
      }
      void *zcpu = nullptr;
      uint64_t zva = up_.alloc(need_bytes, 4, &zcpu);
      memset(zcpu, 0, need_bytes);
      *out_len = need_bytes;
      return zva;
    };
    if (pred_indirect) {
      if (gfx_.pso->mesh) { BERR("a draw with a mesh shader pipeline (skipped)"); return; }
      if (ia_ib_va) {
        [queue_->args setAddress:pred_indirect atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
        [queue_->args setAddress:draw_uniforms_va(2) atIndex:kIRArgumentBufferUniformsBindPoint];
        [render_ drawIndexedPrimitives:mtl_prim indexType:MTLIndexTypeUInt32
                           indexBuffer:ia_ib_va indexBufferLength:(uint64_t)ia_out_count * 4ull indirectBuffer:pred_indirect];
        return;
      }
      const bool null_ib = ci && !gfx_.ib.va;
      const uint16_t index_mode = ci ? (uint16_t)((null_ib ? 0u : gfx_.ib.index_type) + 1) : 0;
      [queue_->args setAddress:pred_indirect atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
      [queue_->args setAddress:draw_uniforms_va(index_mode) atIndex:kIRArgumentBufferUniformsBindPoint];
      if (c) {
        [render_ drawPrimitives:mtl_prim indirectBuffer:pred_indirect];
        return;
      }
      if (null_ib) {
        uint64_t zlen = 0;
        uint64_t zva = ensure_zero_ib(std::max<uint64_t>(65536ull, (uint64_t)ci->index_count * 2ull), &zlen);
        [render_ drawIndexedPrimitives:mtl_prim indexType:MTLIndexTypeUInt16
                           indexBuffer:zva indexBufferLength:zlen indirectBuffer:pred_indirect];
        return;
      }
      [render_ drawIndexedPrimitives:mtl_prim indexType:(MTLIndexType)gfx_.ib.index_type
                         indexBuffer:gfx_.ib.va indexBufferLength:gfx_.ib.size indirectBuffer:pred_indirect];
      return;
    }

    void *cpu = nullptr;
    uint64_t params = up_.alloc(32, 16, &cpu);
    uint32_t *dp = static_cast<uint32_t *>(cpu);
    uint16_t index_mode = 0;
    const uint32_t imult =
        (gfx_.pso && !gfx_.pso->gs && !gfx_.pso->tess) ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult) : 1u;
    const uint32_t isize_chk = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4 : 2;
    const bool oob_or_null_ib = ci && !ia_ib_va && (!gfx_.ib.va || (uint64_t)ci->start_index * isize_chk >= gfx_.ib.size);
    if (ia_ib_va) {
      dp[0] = ia_out_count;
      dp[1] = (c ? c->instance_count : ci->instance_count) * imult;
      dp[2] = 0u;
      dp[3] = (uint32_t)(ci ? ci->base_vertex : 0);
      dp[4] = c ? c->start_instance : ci->start_instance;
      index_mode = 2u;
    } else if (c) {
      dp[0] = c->vertex_count;
      dp[1] = c->instance_count * imult;
      dp[2] = c->start_vertex;
      dp[3] = c->start_instance;
    } else {
      dp[0] = ci->index_count;
      dp[1] = ci->instance_count * imult;
      dp[2] = oob_or_null_ib ? 0u : ci->start_index;
      dp[3] = (uint32_t)ci->base_vertex;
      dp[4] = ci->start_instance;
      index_mode = (uint16_t)((oob_or_null_ib ? 0u : gfx_.ib.index_type) + 1);
    }
    if (gfx_.pso->gs || gfx_.pso->tess) { draw_mesh(c, ci, params); return; }
    if (gfx_.pso->mesh) { BERR("a draw with a mesh shader pipeline (skipped)"); return; }
    const bool is_so = gfx_.pso->stream_out;
    if (is_so) bind_so_args(c, ci);
    auto finish_so = [&]() { if (is_so) finish_so_draw(c, ci, MTLStageVertex); };
    [queue_->args setAddress:params atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
    [queue_->args setAddress:draw_uniforms_va(index_mode) atIndex:kIRArgumentBufferUniformsBindPoint];
    if (ia_ib_va) {
      [render_ drawIndexedPrimitives:mtl_prim indexCount:ia_out_count
                           indexType:MTLIndexTypeUInt32 indexBuffer:ia_ib_va
                   indexBufferLength:(uint64_t)ia_out_count * 4ull
                       instanceCount:(c ? c->instance_count : ci->instance_count) * imult
                          baseVertex:(ci ? ci->base_vertex : 0)
                        baseInstance:(c ? c->start_instance : ci->start_instance)];
      finish_so();
      return;
    }
    if (c) {
      [render_ drawPrimitives:mtl_prim vertexStart:c->start_vertex vertexCount:c->vertex_count
                instanceCount:c->instance_count * imult baseInstance:c->start_instance];
      finish_so();
      return;
    }
    if (oob_or_null_ib) {
      if (!ci->index_count) { finish_so(); return; }
      uint64_t zlen = 0;
      uint64_t zva = ensure_zero_ib((uint64_t)ci->index_count * 2ull, &zlen);
      [render_ drawIndexedPrimitives:mtl_prim indexCount:ci->index_count
                           indexType:MTLIndexTypeUInt16 indexBuffer:zva
                   indexBufferLength:zlen instanceCount:ci->instance_count * imult
                          baseVertex:ci->base_vertex baseInstance:ci->start_instance];
      finish_so();
      return;
    }
    uint32_t isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4 : 2;
    uint64_t first = (uint64_t)ci->start_index * isize;
    uint32_t eff_ib_len = gfx_.ib.size;
    const uint64_t eff_ib_base = vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, &eff_ib_len);
    const uint64_t ib_va = eff_ib_base + first;

    if ((ib_va & 3ull) != 0ull && gfx_.ib.index_type == MTLIndexTypeUInt16 && ib_va >= eff_ib_base + 2ull) {
      const uint64_t aligned_va = ib_va - 2ull;
      void *icpu = nullptr;
      const uint64_t ind_va = up_.alloc(sizeof(MTLDrawIndexedPrimitivesIndirectArguments), 16, &icpu);
      auto *ia = static_cast<MTLDrawIndexedPrimitivesIndirectArguments *>(icpu);
      ia->indexCount = ci->index_count;
      ia->instanceCount = ci->instance_count * imult;
      ia->indexStart = 1u;
      ia->baseVertex = ci->base_vertex;
      ia->baseInstance = ci->start_instance;
      [render_ drawIndexedPrimitives:mtl_prim
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:aligned_va
                   indexBufferLength:eff_ib_len - (aligned_va - eff_ib_base)
                      indirectBuffer:ind_va];
      finish_so();
      return;
    }
    [render_ drawIndexedPrimitives:mtl_prim indexCount:ci->index_count
                         indexType:(MTLIndexType)gfx_.ib.index_type indexBuffer:ib_va
                 indexBufferLength:eff_ib_len - first instanceCount:ci->instance_count * imult
                        baseVertex:ci->base_vertex baseInstance:ci->start_instance];
    finish_so();
  }

  void dispatch_mesh(const d3dmtl_cmd_dispatch *c) {
    if (!c->x || !c->y || !c->z) return;
    sync_min_lod_shadows();
    if (gfx_.pso && gfx_.pso->async) {
      if (Pipeline *r = gfx_.pso->async->ready()) gfx_.pso = r;
    }
    if (gfx_.pso && gfx_.pso->vi_count > 0) {
      run_view_instanced([&]() { dispatch_mesh(c); });
      return;
    }
    uint64_t pred_indirect = 0;
    if (pred_enabled_) {
      const uint32_t vals[3] = {c->x, c->y, c->z};
      pred_indirect = emit_pred_args(3, vals, false);
    }
    if (!prepare_draw( pred_indirect != 0)) return;
    if (!gfx_.pso->mesh) { BERR("DispatchMesh without a mesh shader pipeline (skipped)"); return; }
    sum_->draws++;
    sum_->use(gfx_.pso);
    pass_uav_ = true;
    if (pred_indirect) {
      [render_ drawMeshThreadgroupsWithIndirectBuffer:pred_indirect threadsPerObjectThreadgroup:mesh_object_threads()
                            threadsPerMeshThreadgroup:gfx_.pso->mesh_threads];
      return;
    }
    const uint64_t total_g = (uint64_t)c->x * (uint64_t)c->y * (uint64_t)c->z;
    const bool has_as = gfx_.pso->object_threads.width > 0;
    const uint64_t max_metal_groups = has_as ? 65535ull : 1048575ull;
    const uint32_t max_dim_x = has_as ? 32768u : 65535u;
    if ((total_g > max_metal_groups || c->x > max_dim_x) && gfx_.pso->mesh_grid_cb) {
      const MTLSize ot = mesh_object_threads();
      const MTLSize mt = gfx_.pso->mesh_threads;
      const uint32_t dx = std::min<uint32_t>(c->x, max_dim_x);
      const uint32_t dy = (uint32_t)std::max<uint64_t>(1ull, std::min<uint64_t>(c->y, max_metal_groups / dx));
      const uint32_t dz =
          (uint32_t)std::max<uint64_t>(1ull, std::min<uint64_t>(c->z, max_metal_groups / ((uint64_t)dx * dy)));
      for (uint32_t oz = 0; oz < c->z; oz += dz) {
        const uint32_t cz = std::min<uint32_t>(dz, c->z - oz);
        for (uint32_t oy = 0; oy < c->y; oy += dy) {
          const uint32_t cy = std::min<uint32_t>(dy, c->y - oy);
          for (uint32_t ox = 0; ox < c->x; ox += dx) {
            const uint32_t cx = std::min<uint32_t>(dx, c->x - ox);
            bind_mesh_grid_args(ox, oy, oz);
            [render_ drawMeshThreadgroups:MTLSizeMake(cx, cy, cz) threadsPerObjectThreadgroup:ot
                threadsPerMeshThreadgroup:mt];
          }
        }
      }
      return;
    }
    [render_ drawMeshThreadgroups:MTLSizeMake(c->x, c->y, c->z) threadsPerObjectThreadgroup:mesh_object_threads()
        threadsPerMeshThreadgroup:gfx_.pso->mesh_threads];
  }
  MTLSize mesh_object_threads() const {
    const MTLSize o = gfx_.pso->object_threads;
    return o.width ? o : MTLSizeMake(1, 1, 1);
  }

  struct IRDrawInfo {
    uint16_t indexType;
    uint8_t primitiveTopology, threadsPerPatch;
    uint16_t maxInputPrimitivesPerMeshThreadgroup, objectThreadgroupVertexStride, meshThreadgroupPrimitiveStride;
    uint16_t gsInstanceCount, patchesPerObjectThreadgroup, inputControlPointsPerPatch;
    uint64_t indexBuffer;
  };
  static_assert(sizeof(IRDrawInfo) == 24);
  struct IRVertexBuffer { uint64_t addr; uint32_t length, stride; };

  void bind_mesh_draw(const IRDrawInfo &info, uint64_t params) {
    void *cpu = nullptr;
    uint64_t at = up_.alloc(sizeof(IRDrawInfo) + 31 * sizeof(IRVertexBuffer), 16, &cpu);
    memcpy(cpu, &info, sizeof(info));
    auto *vbs = reinterpret_cast<IRVertexBuffer *>(static_cast<uint8_t *>(cpu) + sizeof(IRDrawInfo));
    memset(vbs, 0, 31 * sizeof(IRVertexBuffer));
    for (uint32_t i = 0; i < D3DMTL_MAX_VERTEX_BUFFERS && i < 31; i++)
      vbs[i] = {gfx_.vbs[i].va, gfx_.vbs[i].size, gfx_.vbs[i].stride};
    [queue_->args setAddress:params atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
    [queue_->args setAddress:at atIndex:kIRArgumentBufferUniformsBindPoint];
    [queue_->args setAddress:at + sizeof(IRDrawInfo) atIndex:kIRVertexBufferBindPoint];
  }

  bool mesh_setup(uint32_t prim, bool indexed, uint32_t instances, IRDrawInfo *info, MTLSize *obj, MTLSize *mesh,
                  uint32_t *overlap, bool allow_null_ib = false) {
    const Pipeline *p = gfx_.pso;
    *info = {};
    info->indexType = indexed ? (uint16_t)(gfx_.ib.index_type + 1) : 0;
    if (indexed) {
      if (!gfx_.ib.va && !allow_null_ib) { BERR("indexed draw without an index buffer"); return false; }
      info->indexBuffer = gfx_.ib.va ? vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, nullptr) : 0ull;
    }
    *mesh = MTLSizeMake(p->gs_max_prims, 1, 1);
    if (p->tess) {
      const uint32_t tg_overlap = p->tess_prim == 1 ? 0 : p->tess_prim == 2 ? 1 : 2;
      info->primitiveTopology = 3;
      info->threadsPerPatch = (uint8_t)p->tess_threads_per_patch;
      info->maxInputPrimitivesPerMeshThreadgroup = (uint16_t)p->gs_max_prims;
      info->objectThreadgroupVertexStride = (uint16_t)(p->tess_patches * p->tess_control_points);
      info->meshThreadgroupPrimitiveStride =
          (uint16_t)std::max<uint32_t>(1u, p->gs_max_prims > tg_overlap ? p->gs_max_prims - tg_overlap : 1u);
      info->gsInstanceCount = (uint16_t)std::max<uint32_t>(1u, p->gs_instance_count);
      info->patchesPerObjectThreadgroup = (uint16_t)p->tess_patches;
      info->inputControlPointsPerPatch = (uint16_t)p->tess_control_points;
      *obj = MTLSizeMake(p->tess_patches * p->tess_threads_per_patch, 1, 1);
      *overlap = 0;
      return true;
    }

    uint32_t ir_prim = prim;
    if (prim == kIaPrimLineListAdj) ir_prim = 5;
    else if (prim == kIaPrimTriListAdj || prim == kIaPrimTriStripAdj) ir_prim = 6;
    else if (prim == kIaPrimLineStripAdj) ir_prim = 7;
    uint32_t verts = ir_prim == 0 ? 1 : (ir_prim == 1 || ir_prim == 2) ? 2 : (ir_prim == 3 || ir_prim == 4) ? 3 :
                     (ir_prim == 5 || ir_prim == 7) ? 4 : 6;
    *overlap = ir_prim == 2 ? 1 : ir_prim == 4 ? 2 : ir_prim == 7 ? 3 : 0;
    const uint32_t payload = 16384 - 32;
    const uint32_t max_v_total = payload / std::max<uint32_t>(1, p->gs_vertex_size);
    const uint32_t max_v_usable = max_v_total > *overlap ? max_v_total - *overlap : 0u;
    uint32_t max_verts = (max_v_usable / verts) * verts;
    const uint32_t max_mesh_per_obj = std::max<uint32_t>(1u, 1024u / std::max<uint32_t>(1u, p->gs_instance_count));
    uint32_t prims = std::min(max_verts / verts, max_mesh_per_obj * p->gs_max_prims);
    const uint32_t max_t_usable = 256u > *overlap ? 256u - *overlap : 0u;
    prims = std::min(prims, max_t_usable / verts);
    if (p->gs_point_safe && ir_prim == 0u) prims = std::min(prims, 4u);
    if (p->tess_ref && p->gs) prims = 1u;
    prims = std::max<uint32_t>(1u, prims);

    if (prims > p->gs_max_prims) prims -= prims % p->gs_max_prims;
    info->primitiveTopology = (uint8_t)ir_prim;
    info->threadsPerPatch = (uint8_t)verts;
    info->maxInputPrimitivesPerMeshThreadgroup = (uint16_t)p->gs_max_prims;
    info->objectThreadgroupVertexStride = (uint16_t)(prims * verts);
    info->meshThreadgroupPrimitiveStride = (uint16_t)p->gs_max_prims;
    (void)instances;
    info->gsInstanceCount = (uint16_t)std::max<uint32_t>(1u, p->gs_instance_count);
    info->patchesPerObjectThreadgroup = (uint16_t)prims;
    info->inputControlPointsPerPatch = (uint8_t)verts;
    *obj = MTLSizeMake(prims * verts + *overlap, 1, 1);
    return true;
  }

  void bind_tess_extras() {
    [queue_->args setAddress:gfx_.root_args atIndex:kIRArgumentBufferBindPoint + 1];
    [queue_->args setAddress:queue_->device->tess_tables.gpuAddress atIndex:kIRVertexBufferBindPoint + 1];
    if (!heaps_.resource_heap) [queue_->args setAddress:queue_->zero_vb.gpuAddress atIndex:kIRDescriptorHeapBindPoint];
    if (!heaps_.sampler_heap) [queue_->args setAddress:queue_->zero_vb.gpuAddress atIndex:kIRSamplerHeapBindPoint];
    [render_ setObjectThreadgroupMemoryLength:15360 atIndex:0];
  }

  void draw_mesh(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci, uint64_t params) {
    uint32_t count = c ? c->vertex_count : ci->index_count, instances = c ? c->instance_count : ci->instance_count;
    if (!count || !instances) return;
    const uint32_t raw_prim = c ? c->primitive : ci->primitive;
    const bool synth_gs = gfx_.pso->vs_cull_gs || gfx_.pso->raster_line_emu;
    if (!gfx_.pso->tess && ia_gs_needs_strip_expand(raw_prim, ci != nullptr, gfx_.pso->ib_strip_cut, synth_gs)) {
      if (ci && !gfx_.ib.va) { BERR("indexed draw without an index buffer"); return; }
      const uint32_t list_prim = ia_expanded_list_prim(raw_prim, synth_gs);
      IRDrawInfo info;
      MTLSize obj, mesh;
      uint32_t overlap;
      if (!mesh_setup(list_prim, false, instances, &info, &obj, &mesh, &overlap)) return;
      const uint32_t max_out = ia_expanded_max_indices(raw_prim, count, synth_gs);
      void *tmp = nullptr;
      const uint64_t out_ib_va = up_.alloc((uint64_t)max_out * 4ull, 16, &tmp);
      const uint64_t out_args_va = up_.alloc(32, 16, &tmp);
      memset(tmp, 0, 32);
      const uint64_t out_grid_va = up_.alloc(16, 16, &tmp);
      memset(tmp, 0, 16);
      IaStripExpandParams *ep = nullptr;
      const uint64_t ep_va = up_.alloc(sizeof(IaStripExpandParams), 16, (void **)&ep);
      *ep = {
          ci ? gfx_.ib.va : 0ull,
          out_ib_va,
          0ull,
          out_args_va,
          out_grid_va,
          ci ? gfx_.ib.size : 0u,
          gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u,
          raw_prim,
          gfx_.pso->ib_strip_cut,
          ci ? 1u : 0u,
          0u,
          count,
          instances,
          c ? c->start_vertex : ci->start_index,
          ci ? ci->base_vertex : 0,
          c ? c->start_instance : ci->start_instance,
          info.objectThreadgroupVertexStride,
          max_out,
          synth_gs ? ((gfx_.pso->vs_cull_gs && !gfx_.pso->vs_cull_has_flat) ? 2u : 1u) : 0u,
      };
      id<MTLComputePipelineState> epso = get_ia_strip_expand_pso(queue_->device);
      if (epso) {
        end_encoder();
        id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
        must_barrier_ = true;
        apply_pending_barrier(enc);
        [enc setComputePipelineState:epso];
        [queue_->aux_args setAddress:ep_va atIndex:0];
        [enc setArgumentTable:queue_->aux_args];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        must_barrier_ = true;
        const bool is_so = gfx_.pso->stream_out;
        if (is_so && gfx_.pso->so_gs_two_pass) {
          const uint32_t max_inv = std::max<uint32_t>(1u, so_gs_in_prims(list_prim, max_out) * instances * gfx_.pso->so_gs_plan.gs_inst_count);
          SoGsRunCtx ctx = begin_so_gs(list_prim, true, 0u, 0u, out_args_va, max_inv, true);
          if (!prepare_draw(true)) return;
          info.indexType = 2u;
          info.indexBuffer = out_ib_va;
          bind_mesh_draw(info, out_args_va);
          bind_so_gs_args(ctx, 0ull);
          struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
          [render_ drawMeshThreadgroupsWithIndirectBuffer:out_grid_va threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
          finish_so_gs(ctx);
          return;
        }
        if (!prepare_draw(true)) return;
        info.indexType = 2u;
        info.indexBuffer = out_ib_va;
        bind_mesh_draw(info, out_args_va);
        if (is_so) bind_so_args(c, ci);
        struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
        [render_ drawMeshThreadgroupsWithIndirectBuffer:out_grid_va threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
        if (is_so) finish_so_draw(c, ci, MTLStageMesh);
        return;
      }
    }
    IRDrawInfo info;
    MTLSize obj, mesh;
    uint32_t overlap;
    if (!mesh_setup(raw_prim, !c, instances, &info, &obj, &mesh, &overlap)) return;
    const bool is_so = gfx_.pso->stream_out;
    if (is_so && gfx_.pso->gs && gfx_.pso->so_gs_two_pass) {
      const uint32_t stride = info.objectThreadgroupVertexStride;
      const uint32_t tgs = (count - std::min(count, overlap) + stride - 1) / stride;
      if (!tgs) return;
      const uint32_t nip = so_gs_in_prims(raw_prim, count);
      const uint32_t max_inv = std::max<uint32_t>(1u, nip * instances * gfx_.pso->so_gs_plan.gs_inst_count);
      SoGsRunCtx ctx = begin_so_gs(raw_prim, false, count, instances, 0ull, max_inv, true);
      if (!prepare_draw(true)) return;
      bind_mesh_draw(info, params);
      bind_so_gs_args(ctx, 0ull);
      struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
      [render_ drawMeshThreadgroups:MTLSizeMake(tgs, instances, 1) threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
      finish_so_gs(ctx);
      return;
    }
    const uint32_t stride = info.objectThreadgroupVertexStride;
    const uint32_t tgs = (count - std::min(count, overlap) + stride - 1) / stride;
    if (!tgs) return;
    if (pred_enabled_) {
      const uint32_t gvals[3] = {tgs, instances, 1u};
      const uint64_t pred_grid = emit_pred_args(3, gvals, false);
      if (!prepare_draw(true)) return;
      bind_mesh_draw(info, params);
      if (gfx_.pso->tess) bind_tess_extras();
      if (is_so) bind_so_args(c, ci);
      [render_ drawMeshThreadgroupsWithIndirectBuffer:pred_grid threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
      if (is_so) finish_so_draw(c, ci, MTLStageMesh);
      return;
    }
    bind_mesh_draw(info, params);
    if (gfx_.pso->tess) bind_tess_extras();
    if (is_so) bind_so_args(c, ci);
    struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
    if (gfx_.pso->tess && !is_so) {
      const uint32_t prim = c ? c->primitive : ci->primitive;
      const uint32_t patch_cp = (prim >= 33u && prim <= 64u) ? (prim - 32u) : (gfx_.pso->tess_control_points ? gfx_.pso->tess_control_points : stride);
      const uint32_t total_patches = patch_cp ? (count / patch_cp) : 0u;
      if (total_patches > 512u && patch_cp >= 3u) {
        const uint32_t patch_chunk = std::min<uint32_t>(total_patches, 8u);
        const uint32_t inst_chunk = std::max<uint32_t>(1u, 8u / patch_chunk);
        for (uint32_t base_i = 0; base_i < instances; base_i += inst_chunk) {
          const uint32_t chunk = std::min<uint32_t>(inst_chunk, instances - base_i);
          for (uint32_t base_p = 0; base_p < total_patches; base_p += patch_chunk) {
            const uint32_t pch = std::min<uint32_t>(patch_chunk, total_patches - base_p);
            const uint32_t v_off = base_p * patch_cp;
            const uint32_t v_cnt = pch * patch_cp;
            const uint32_t sub_tgs = (v_cnt - std::min(v_cnt, overlap) + stride - 1) / stride;
            if (!sub_tgs) continue;
            void *cp = nullptr;
            uint64_t cparams = up_.alloc(32, 16, &cp);
            uint32_t *dp = static_cast<uint32_t *>(cp);
            memset(dp, 0, 32);
            if (c) {
              dp[0] = v_cnt;
              dp[1] = chunk;
              dp[2] = c->start_vertex + v_off;
              dp[3] = c->start_instance + base_i;
            } else {
              dp[0] = v_cnt;
              dp[1] = chunk;
              dp[2] = ci->start_index + v_off;
              dp[3] = (uint32_t)ci->base_vertex;
              dp[4] = ci->start_instance + base_i;
            }
            [queue_->args setAddress:cparams atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
            [render_ drawMeshThreadgroups:MTLSizeMake(sub_tgs, chunk, 1) threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
          }
        }
        return;
      }
    }
    if (gfx_.pso->gs && !gfx_.pso->tess && !is_so && instances > 1u) {
      const uint32_t mp = std::max<uint32_t>(1u, gfx_.pso->gs_max_prims);
      const uint32_t gi = std::max<uint32_t>(1u, gfx_.pso->gs_instance_count);
      const uint64_t per_obj = ((uint64_t)info.patchesPerObjectThreadgroup + mp - 1ull) / mp * gi;
      const uint64_t per_inst = (uint64_t)tgs * per_obj;
      constexpr uint64_t kGsMeshBudget = 262144ull;
      if (per_inst > 0 && per_inst * instances > kGsMeshBudget) {
        const uint32_t inst_chunk = (uint32_t)std::max<uint64_t>(1ull, kGsMeshBudget / per_inst);
        for (uint32_t base_i = 0; base_i < instances; base_i += inst_chunk) {
          const uint32_t chunk = std::min<uint32_t>(inst_chunk, instances - base_i);
          void *cp = nullptr;
          uint64_t cparams = up_.alloc(32, 16, &cp);
          uint32_t *dp = static_cast<uint32_t *>(cp);
          memset(dp, 0, 32);
          if (c) {
            dp[0] = c->vertex_count;
            dp[1] = chunk;
            dp[2] = c->start_vertex;
            dp[3] = c->start_instance + base_i;
          } else {
            dp[0] = ci->index_count;
            dp[1] = chunk;
            dp[2] = ci->start_index;
            dp[3] = (uint32_t)ci->base_vertex;
            dp[4] = ci->start_instance + base_i;
          }
          [queue_->args setAddress:cparams atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawMeshThreadgroups:MTLSizeMake(tgs, chunk, 1) threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
        }
        return;
      }
    }
    [render_ drawMeshThreadgroups:MTLSizeMake(tgs, instances, 1) threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
    if (is_so) finish_so_draw(c, ci, MTLStageMesh);
  }

  struct EiParams {
    uint64_t src, count, act_out, root_src, root_out;
    uint32_t stride, max, act_off, act_words, root_size, npatch;
    uint32_t patch[D3DMTL_MAX_EI_PATCHES * 3];
    uint32_t kind;
    uint32_t inst_mult;
    uint64_t stats;
    uint32_t slot;
    uint32_t pred_op;
    uint64_t pred_va;
  };
  void encode_ei_prepass(id<MTL4ComputeCommandEncoder> enc, const d3dmtl_cmd_execute_indirect *c, uint64_t root_src,
                         uint32_t root_size, uint64_t *act_out_ret, uint64_t *root_base_ret) {
    EiParams *pp;
    uint64_t params = up_.alloc(sizeof(EiParams), 16, (void **)&pp);
    const uint32_t imult = (c->kind != D3DMTL_EI_DISPATCH && c->kind != D3DMTL_EI_DISPATCH_MESH && gfx_.pso &&
                            !gfx_.pso->gs && !gfx_.pso->tess)
                               ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult)
                               : 1u;
    fill_ei_params(pp, c, root_src, root_size, act_out_ret, root_base_ret, imult);
    [enc setComputePipelineState:queue_->ei_prepare];
    [queue_->aux_args setAddress:params atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(c->max_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  void fill_ei_params(EiParams *pp, const d3dmtl_cmd_execute_indirect *c, uint64_t root_src, uint32_t root_size,
                      uint64_t *act_out_ret, uint64_t *root_base_ret, uint32_t inst_mult = 1) {
    bool dispatch = c->kind == D3DMTL_EI_DISPATCH;
    uint32_t act_size = c->kind == D3DMTL_EI_DRAW ? 16 : c->kind == D3DMTL_EI_DRAW_INDEXED ? 20 : 12;
    if (!root_src) {
      void *cpu = nullptr;
      root_src = up_.alloc(16, 16, &cpu);
      memset(cpu, 0, 16);
    }
    void *cpu = nullptr;
    uint64_t act_out = up_.alloc((uint64_t)c->max_count * 32, 16, &cpu), root_base = 0;
    if (c->num_patches) root_base = up_.alloc((uint64_t)c->max_count * root_size, 16, &cpu);
    *pp = {c->args_va, c->count_va, act_out, root_src, root_base, c->stride, c->max_count, c->action_offset,
           act_size / 4, c->num_patches ? root_size : 0, std::min<uint32_t>(c->num_patches, D3DMTL_MAX_EI_PATCHES), {},
           dispatch || c->kind == D3DMTL_EI_DISPATCH_MESH ? 2u : c->kind == D3DMTL_EI_DRAW_INDEXED ? 1u : 0u,
           std::max<uint32_t>(1u, inst_mult), 0, 0, 0, 0};
    if (queue_->ei_stats) {
      uint32_t slot = queue_->ei_next++ % Queue::kEiSlots;
      memset((uint8_t *)queue_->ei_stats.contents + slot * 16, 0, 16);
      const Pipeline *ps = dispatch ? cmp_.pso : gfx_.pso;
      queue_->ei_info[slot] = {queue_->submits + 1, ps ? ps->id : 0, (uint32_t)c->kind, c->max_count};
      pp->stats = queue_->ei_stats.gpuAddress;
      pp->slot = slot;
    }
    for (uint32_t k = 0; k < pp->npatch; k++) {
      pp->patch[k * 3 + 0] = c->patches[k].src_offset;
      pp->patch[k * 3 + 1] = c->patches[k].dst_offset;
      pp->patch[k * 3 + 2] = c->patches[k].size;
    }
    pp->pred_op = pred_op_;
    pp->pred_va = pred_enabled_ ? pred_va_ : 0;
    *act_out_ret = act_out;
    *root_base_ret = root_base;
  }

  struct HoistedEi { const void *cmd; uint64_t act, root_base; };
  std::vector<HoistedEi> hoisted_;
  size_t hoisted_pos_ = 0;
  const uint8_t *next_ = nullptr, *end_ = nullptr;

  std::vector<HoistedEi> hoisted_c_;
  size_t hoisted_c_pos_ = 0;
  const d3dmtl_cmd_execute_indirect *hoist_first_ = nullptr;
  const bool ei_hoist_first_ = live_value("D3D12MTL_EI_HOIST_FIRST", 1) != 0;
  const bool fill_cpu_ = live_value("D3D12MTL_FILL_CPU", 1) != 0;
  const bool cross_list_clear_ = live_value("D3D12MTL_CROSS_LIST_CLEAR", 1) != 0;
  const bool ei_cbatch_ = live_value("D3D12MTL_EI_COMPUTE_BATCH", 1) != 0;

  const bool ei_direct_ = live_value("D3D12MTL_EI_DIRECT", 1) != 0;
  const bool ei_direct_disp_ = live_value("D3D12MTL_EI_DIRECT_DISPATCH", 1) != 0;
  const bool cmp_barrier_scope_ = live_value("D3D12MTL_CMP_BARRIER_SCOPE", 1) != 0;

  const bool stage_barriers_ = live_value("D3D12MTL_STAGE_BARRIERS", 1) != 0;
  const bool fine_barriers_ = live_value("D3D12MTL_FINE_BARRIERS", 1) != 0;
  const int clear_uav_cs_ = (int)live_value("D3D12MTL_CLEAR_UAV_CS", 2);

  const bool frag_only_fix_ = live_value("D3D12MTL_FRAG_ONLY_FIX", 1) != 0;
  const bool fuse_ei_prepass_ = live_value("D3D12MTL_FUSE_EI_PREPASS", 1) != 0;
  const bool tbdr_dontcare_ = live_value("D3D12MTL_TBDR_DONTCARE", 1) != 0;
  const bool keep_late_pass_ = live_value("D3D12MTL_KEEP_LATE_PASS", 1) != 0;
  const bool query_defer_ = live_value("D3D12MTL_QUERY_DEFER", 1) != 0;
  const bool occ_fake_ = live_value("D3D12MTL_OCCLUSION_FAKE", 0) != 0;
  const bool a64_hsr_live_ = live_value("D3D12MTL_A64_HSR", a64_hsr() ? 1 : 0) != 0;
  const bool marker_carry_ = live_value("D3D12MTL_MARKER_CARRY", 1) != 0;
  const bool render_list_uav_ = live_value("D3D12MTL_RENDER_LIST_UAV", 1) != 0;
  std::vector<const void *> hoisted_copies_;
  size_t hoisted_copy_pos_ = 0;
  const bool hoist_copy_buf_ = live_value("D3D12MTL_HOIST_COPY_BUF", 1) != 0;
  const bool smart_clear_flush_ = live_value("D3D12MTL_SMART_CLEAR_FLUSH", 1) != 0;
  const bool ei_hoist_xlist_ = live_value("D3D12MTL_EI_HOIST_XLIST", 1) != 0;
  bool pclears_from_prev_list_ = false;
  bool is_hoisted_ei(const void *cmd) const {
    for (size_t k = hoisted_pos_; k < hoisted_.size(); k++)
      if (hoisted_[k].cmd == cmd) return true;
    return false;
  }
  bool can_ei_direct_at(const d3dmtl_cmd_execute_indirect *c, bool emulated_mesh, bool pred_on, bool count_stats) const {
    if (!ei_direct_ || queue_->ei_stats) return false;
    if (pred_on) { if (count_stats && profile_on()) g_ei_rej_pred++; return false; }
    if (c->kind == D3DMTL_EI_DISPATCH) {
      if (!ei_direct_disp_) {
        if (count_stats && profile_on()) g_ei_rej_disp++;
        return false;
      }
    }
    if (!c->max_count || !c->args_va) return false;
    if (c->count_va) { if (count_stats && profile_on()) g_ei_rej_cnt++; return false; }
    if (c->num_patches) { if (count_stats && profile_on()) g_ei_rej_patch++; return false; }
    if (emulated_mesh) { if (count_stats && profile_on()) g_ei_rej_mesh++; return false; }
    if (((c->args_va + c->action_offset) & 3u) != 0 || (c->stride & 3u) != 0) { if (count_stats && profile_on()) g_ei_rej_align++; return false; }
    return true;
  }
  bool can_ei_direct(const d3dmtl_cmd_execute_indirect *c, bool emulated_mesh) const {
    return can_ei_direct_at(c, emulated_mesh, pred_enabled_, true);
  }
  void hoist_ei_dispatches(const d3dmtl_cmd_execute_indirect *first) {
    hoisted_c_.clear();
    hoisted_c_pos_ = 0;
    if (!next_ || !end_) return;
    struct Item { const d3dmtl_cmd_execute_indirect *c; uint64_t root; uint32_t rsize; };
    std::vector<Item> items;
    uint64_t root = cmp_.root_args;
    uint32_t rsize = cmp_.root_size;
    const d3dmtl_cmd_set_root_args *pending_root = nullptr;
    auto materialize_root = [&]() {
      if (!pending_root) return;
      void *cpu = nullptr;
      rsize = (std::max<uint32_t>(pending_root->size, 16) + 15) & ~15u;
      root = up_.alloc(rsize, 16, &cpu);
      memcpy(cpu, pending_root + 1, pending_root->size);
      if (rsize > pending_root->size) memset(static_cast<uint8_t *>(cpu) + pending_root->size, 0, rsize - pending_root->size);
      pending_root = nullptr;
    };
    if (first->max_count && first->args_va && !can_ei_direct_at(first, false, pred_enabled_, false)) items.push_back({first, root, rsize});
    bool stop = false;
    for (const uint8_t *p = next_; p < end_ && !stop;) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end_) break;
      switch (h->op) {
      case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS:
        pending_root = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
        break;
      case D3DMTL_CMD_EXECUTE_INDIRECT: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
        if (c->kind != D3DMTL_EI_DISPATCH) { stop = true; break; }
        if (c->max_count && c->args_va && !can_ei_direct_at(c, false, pred_enabled_, false)) {
          if (c->num_patches) materialize_root();
          items.push_back({c, root, rsize});
        }
        break;
      }
      case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_DISPATCH:
      case D3DMTL_CMD_SET_PSO: case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
      case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
      case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DEPTH_BOUNDS: case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK: case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_DISCARD:
        break;
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) stop = true;
        break;
      default:
        stop = true;
        break;
      }
      p += h->size;
    }
    if (items.empty()) return;
    const bool was_compute = kind_ == Kind::Compute;
    id<MTL4ComputeCommandEncoder> enc = compute();
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    if (was_compute) {
      if (cmp_barrier_scope_) {
        if (cmp_dirty_disp_) {
          [enc barrierAfterEncoderStages:cmp_dirty_disp_ beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
          note_cmp_barrier(cmp_dirty_disp_, MTLStageDispatch);
          sum_->barriers++;
        }
      } else {
        [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(st, st);
      }
    }
    EiParams *arr;
    uint64_t base = up_.alloc(sizeof(EiParams) * items.size(), 16, (void **)&arr);
    uint32_t widest = 1;
    uint64_t total_cmds = 0;
    for (size_t i = 0; i < items.size(); i++) {
      HoistedEi e{items[i].c, 0, 0};
      fill_ei_params(&arr[i], items[i].c, items[i].root, items[i].rsize, &e.act, &e.root_base);
      widest = std::max(widest, items[i].c->max_count);
      total_cmds += items[i].c->max_count;
      hoisted_c_.push_back(e);
    }
    if (total_cmds > 0 && (uint64_t)widest * (uint64_t)items.size() > total_cmds * 2 && total_cmds <= (1ull << 20) &&
        queue_->ei_prepare_batch_flat) {
      struct FlatEi { uint32_t item, idx; };
      FlatEi *fl = nullptr;
      const uint64_t fl_va = up_.alloc(sizeof(FlatEi) * total_cmds, 16, (void **)&fl);
      size_t out_k = 0;
      for (uint32_t i = 0; i < (uint32_t)items.size(); i++)
        for (uint32_t j = 0; j < items[i].c->max_count; j++) fl[out_k++] = {i, j};
      [enc setComputePipelineState:queue_->ei_prepare_batch_flat];
      [queue_->aux_args setAddress:base atIndex:0];
      [queue_->aux_args setAddress:fl_va atIndex:1];
      [enc setArgumentTable:queue_->aux_args];
      [enc dispatchThreads:MTLSizeMake(total_cmds, 1, 1)
          threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(total_cmds, 64), 1, 1)];
    } else {
      [enc setComputePipelineState:queue_->ei_prepare_batch];
      [queue_->aux_args setAddress:base atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      const NSUInteger tx = std::min<NSUInteger>(widest, 64);
      [enc dispatchThreads:MTLSizeMake(widest, items.size(), 1) threadsPerThreadgroup:MTLSizeMake(tx, std::max<NSUInteger>(1, 64 / tx), 1)];
    }
    if (cmp_barrier_scope_) {
      note_cmp_stage(MTLStageDispatch);
      [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(MTLStageDispatch, MTLStageDispatch);
      sum_->barriers++;
    } else {
      [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(st, st);
    }
    [enc setArgumentTable:queue_->args];
    cmp_.pso_dirty = true;
  }

  void hoist_copy_buffers() {
    if (!hoist_copy_buf_ || !next_ || !end_ || hoisted_copy_pos_ < hoisted_copies_.size()) return;
    hoisted_copies_.clear();
    hoisted_copy_pos_ = 0;
    const Pipeline *cur_pso = gfx_.pso;
    if (cur_pso && cur_pso->async) {
      if (Pipeline *r = cur_pso->async->ready()) cur_pso = r;
    }
    if (!cur_pso || cur_pso->async || cur_pso->writes_uav) return;

    d3dmtl_vertex_buffer vbs[D3DMTL_MAX_VERTEX_BUFFERS];
    memcpy(vbs, gfx_.vbs, sizeof(vbs));
    d3dmtl_cmd_set_index_buffer ib = gfx_.ib;
    const uint8_t *root_ptr = gfx_.root_args_cpu;
    uint32_t root_len = gfx_.root_raw_size;

    struct VaRange { uint64_t lo, hi; };
    struct CopyDst { d3dmtl_handle buf; uint64_t off, end, va_lo, va_hi; };
    std::vector<VaRange> read_vas;
    std::vector<uint64_t> read_root_vas;
    std::vector<CopyDst> hoisted_dsts;
    std::vector<const d3dmtl_cmd_copy_buffer *> pending;
    bool saw_draw = false;

    auto ranges_overlap = [](uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
      return a0 < b1 && b0 < a1;
    };
    auto record_draw_reads = [&]() {
      for (uint32_t i = 0; i < D3DMTL_MAX_VERTEX_BUFFERS; i++) {
        if (vbs[i].va && vbs[i].size) read_vas.push_back({vbs[i].va, vbs[i].va + vbs[i].size});
      }
      if (ib.va && ib.size) read_vas.push_back({ib.va, ib.va + ib.size});
      if (root_ptr && root_len >= 8) {
        for (uint32_t off = 0; off + 8 <= root_len; off += 8) {
          uint64_t w = 0;
          memcpy(&w, root_ptr + off, 8);
          if (w >= 0x10000ull) read_root_vas.push_back(w);
        }
      }
      saw_draw = true;
    };
    auto is_bound_rt = [&](d3dmtl_handle tex) -> bool {
      if (!tex) return false;
      for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
        if (gfx_.rts.rt[i].texture == tex) return true;
      return gfx_.rts.dsv.texture == tex;
    };

    record_draw_reads();
    if (hoist_first_) {
      if (hoist_first_->args_va && hoist_first_->max_count && hoist_first_->stride) {
        const uint64_t span = (uint64_t)hoist_first_->max_count * hoist_first_->stride;
        read_vas.push_back({hoist_first_->args_va, hoist_first_->args_va + span});
      }
      if (hoist_first_->count_va) read_vas.push_back({hoist_first_->count_va, hoist_first_->count_va + 4});
    }

    bool stop = false;
    for (const uint8_t *p = next_; p < end_ && !stop;) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end_) break;
      switch (h->op) {
      case D3DMTL_CMD_SET_PSO: {
        auto *sp = reinterpret_cast<const d3dmtl_cmd_set_pso *>(h);
        cur_pso = reinterpret_cast<const Pipeline *>((uintptr_t)sp->pso);
        if (cur_pso && cur_pso->async) {
          if (Pipeline *r = cur_pso->async->ready()) cur_pso = r;
        }
        break;
      }
      case D3DMTL_CMD_SET_VERTEX_BUFFERS: {
        auto *sv = reinterpret_cast<const d3dmtl_cmd_set_vertex_buffers *>(h);
        for (uint32_t i = 0; i < sv->count && sv->start + i < D3DMTL_MAX_VERTEX_BUFFERS; i++)
          vbs[sv->start + i] = sv->vb[i];
        break;
      }
      case D3DMTL_CMD_SET_INDEX_BUFFER:
        ib = *reinterpret_cast<const d3dmtl_cmd_set_index_buffer *>(h);
        break;
      case D3DMTL_CMD_SET_ROOT_ARGS: {
        auto *sr = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
        root_ptr = reinterpret_cast<const uint8_t *>(sr + 1);
        root_len = sr->size;
        break;
      }
      case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS:
      case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF:
      case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_RT_PSO:
      case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
        break;
      case D3DMTL_CMD_SET_SHADING_RATE: {
        if (live_value("D3D12MTL_VRS_VRR", 0) != 0) {
          auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
          if (std::max<uint8_t>(1, s->rate_x) != gfx_.vrs_x || std::max<uint8_t>(1, s->rate_y) != gfx_.vrs_y) stop = true;
        }
        break;
      }
      case D3DMTL_CMD_SET_PREDICATION: {
        auto *pr = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
        if (pr->enabled != 0 && pr->va != 0) stop = true;
        break;
      }
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) stop = true;
        break;
      case D3DMTL_CMD_DISCARD: {
        auto *dc = reinterpret_cast<const d3dmtl_cmd_discard *>(h);
        if (is_bound_rt(dc->texture)) stop = true;
        break;
      }
      case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH:
        if (!cur_pso || cur_pso->async || cur_pso->writes_uav) { stop = true; break; }
        record_draw_reads();
        break;
      case D3DMTL_CMD_EXECUTE_INDIRECT: {
        auto *ei = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
        if (ei->kind == D3DMTL_EI_DISPATCH || !cur_pso || cur_pso->async || cur_pso->writes_uav) { stop = true; break; }
        record_draw_reads();
        if (ei->args_va && ei->max_count && ei->stride)
          read_vas.push_back({ei->args_va, ei->args_va + (uint64_t)ei->max_count * ei->stride});
        if (ei->count_va) read_vas.push_back({ei->count_va, ei->count_va + 4});
        break;
      }
      case D3DMTL_CMD_BARRIER: {
        auto *b = reinterpret_cast<const d3dmtl_cmd_barrier *>(h);
        if ((b->flags & D3DMTL_BARRIER_PASS) ||
            ((b->after_stages & (MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh)) &&
             (b->before_stages & MTLStageBlit))) {
          stop = true;
        }
        break;
      }
      case D3DMTL_CMD_COPY_BUFFER: {
        if (pred_enabled_ || !active_pstats_.empty() || !pstat_deferred_.empty()) { stop = true; break; }
        auto *c = reinterpret_cast<const d3dmtl_cmd_copy_buffer *>(h);
        if (!c->src || !c->dst || !c->size ||
            c->src_offset + c->size < c->src_offset || c->dst_offset + c->size < c->dst_offset) {
          stop = true;
          break;
        }
        id<MTLBuffer> src_buf = borrow<id<MTLBuffer>>(c->src);
        id<MTLBuffer> dst_buf = borrow<id<MTLBuffer>>(c->dst);
        if (!src_buf || !dst_buf) { stop = true; break; }
        const uint64_t src_va0 = src_buf.gpuAddress + c->src_offset, src_va1 = src_va0 + c->size;
        const uint64_t dst_va0 = dst_buf.gpuAddress + c->dst_offset, dst_va1 = dst_va0 + c->size;
        const uint64_t dst_base = dst_buf.gpuAddress, dst_end = dst_base + dst_buf.length;
        bool hazard = false;
        for (const auto &d : hoisted_dsts) {
          if ((c->src == d.buf && ranges_overlap(c->src_offset, c->src_offset + c->size, d.off, d.end)) ||
              ranges_overlap(src_va0, src_va1, d.va_lo, d.va_hi) ||
              (c->dst == d.buf && ranges_overlap(c->dst_offset, c->dst_offset + c->size, d.off, d.end)) ||
              ranges_overlap(dst_va0, dst_va1, d.va_lo, d.va_hi)) {
            hazard = true;
            break;
          }
        }
        if (!hazard && saw_draw) {
          for (const auto &r : read_vas) {
            if (ranges_overlap(dst_va0, dst_va1, r.lo, r.hi)) { hazard = true; break; }
          }
          if (!hazard) {
            for (uint64_t w : read_root_vas) {
              if (w >= dst_base && w < dst_end && ranges_overlap(dst_va0, dst_va1, w, w + 65536ull)) {
                hazard = true;
                break;
              }
            }
          }
        }
        if (hazard) { stop = true; break; }
        pending.push_back(c);
        hoisted_dsts.push_back({c->dst, c->dst_offset, c->dst_offset + c->size, dst_va0, dst_va1});
        break;
      }
      default:
        stop = true;
        break;
      }
      p += h->size;
    }

    if (pending.empty()) return;
    const bool was_compute = kind_ == Kind::Compute;
    id<MTL4ComputeCommandEncoder> enc = compute();
    if (was_compute) {
      if (!cmp_synced_queue_) {
        const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                               MTLStageDispatch | MTLStageBlit | rt_stages();
        [enc barrierAfterQueueStages:kAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
      }
      const MTLStages dirty = cmp_dirty_blit_ | cmp_dirty_disp_ | cmp_dirty_rt_;
      if (dirty) {
        [enc barrierAfterEncoderStages:dirty beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(dirty, MTLStageBlit);
        sum_->barriers++;
      }
    }
    for (const d3dmtl_cmd_copy_buffer *c : pending) {
      if (nanite_check()) nanite_note_copy(queue_, borrow<id<MTLBuffer>>(c->dst), c->dst_offset, c->size);
      [enc copyFromBuffer:borrow<id<MTLBuffer>>(c->src) sourceOffset:c->src_offset
                 toBuffer:borrow<id<MTLBuffer>>(c->dst) destinationOffset:c->dst_offset size:c->size];
      hoisted_copies_.push_back(c);
    }
    note_cmp_stage(MTLStageBlit);
    pending_after_ |= MTLStageBlit;
    pending_before_ |= MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    pending_vs_trans_ = true;
    must_barrier_ = true;
    g_copy_buf_hoisted.fetch_add(pending.size(), std::memory_order_relaxed);
  }

  void hoist_ei_prepass() {
    hoisted_.clear();
    hoisted_pos_ = 0;
    if (!next_ || !end_) return;
    uint64_t root = gfx_.root_args;
    uint32_t rsize = gfx_.root_size;
    const d3dmtl_cmd_set_root_args *pending_root = nullptr;
    auto materialize_root = [&]() {
      if (!pending_root) return;
      void *cpu = nullptr;
      rsize = (std::max<uint32_t>(pending_root->size, 16) + 15) & ~15u;
      root = up_.alloc(rsize, 16, &cpu);
      memcpy(cpu, pending_root + 1, pending_root->size);
      if (rsize > pending_root->size) memset(static_cast<uint8_t *>(cpu) + pending_root->size, 0, rsize - pending_root->size);
      pending_root = nullptr;
    };
    auto pso_imult = [](const Pipeline *ps) -> uint32_t {
      if (ps && ps->async) {
        if (Pipeline *r = ps->async->ready()) ps = r;
      }
      return (ps && !ps->gs && !ps->tess) ? std::max<uint32_t>(1u, ps->gs_inst_mult) : 1u;
    };
    auto pso_writes_uav = [](const Pipeline *ps) -> bool {
      if (ps && ps->async) {
        if (Pipeline *r = ps->async->ready()) ps = r;
      }
      return ps && ps->writes_uav;
    };
    const Pipeline *cur_pso = gfx_.pso;
    bool cur_emulated = is_emulated_pso(cur_pso);
    bool saw_uav_write = pso_writes_uav(cur_pso);
    struct Item { const d3dmtl_cmd_execute_indirect *c; uint64_t root; uint32_t rsize; uint32_t inst_mult; };
    std::vector<Item> items;
    if (hoist_first_ && hoist_first_->max_count && hoist_first_->args_va &&
        !can_ei_direct_at(hoist_first_, cur_emulated, pred_enabled_, false))
      items.push_back({hoist_first_, root, rsize, pso_imult(cur_pso)});
    bool stop = false;
    for (const uint8_t *p = next_; p < end_ && !stop;) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(*h) || p + h->size > end_) break;
      switch (h->op) {
      case D3DMTL_CMD_SET_ROOT_ARGS:
        pending_root = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
        break;
      case D3DMTL_CMD_SET_PSO: {
        auto *sp = reinterpret_cast<const d3dmtl_cmd_set_pso *>(h);
        cur_pso = reinterpret_cast<const Pipeline *>((uintptr_t)sp->pso);
        cur_emulated = is_emulated_pso(cur_pso);
        if (pso_writes_uav(cur_pso)) saw_uav_write = true;
        break;
      }
      case D3DMTL_CMD_EXECUTE_INDIRECT: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
        if (c->kind == D3DMTL_EI_DISPATCH) { stop = true; break; }
        if (c->max_count && c->args_va && !can_ei_direct_at(c, cur_emulated, pred_enabled_, false)) {
          if (c->num_patches) materialize_root();
          items.push_back({c, root, rsize, pso_imult(cur_pso)});
        }
        break;
      }
      case D3DMTL_CMD_BARRIER: case D3DMTL_CMD_SET_RENDER_TARGETS:
        stop = true;
        break;
      case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH: case D3DMTL_CMD_SET_VIEWPORTS:
      case D3DMTL_CMD_SET_SCISSORS: case D3DMTL_CMD_SET_VERTEX_BUFFERS: case D3DMTL_CMD_SET_INDEX_BUFFER:
      case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS:
      case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_RT_PSO: case D3DMTL_CMD_QUERY:
      case D3DMTL_CMD_DISCARD:
        break;
      case D3DMTL_CMD_WRITE_IMMEDIATE:
        if (!clear_batch()) stop = true;
        break;
      case D3DMTL_CMD_RESOLVE_QUERIES:
        if (!query_defer_ || ts_resolve_pending_.size() >= 512) stop = true;
        break;
      case D3DMTL_CMD_COPY_BUFFER: {
        bool was_hoisted = false;
        for (size_t k = hoisted_copy_pos_; k < hoisted_copies_.size(); k++) {
          if (hoisted_copies_[k] == h) { was_hoisted = true; break; }
        }
        if (!was_hoisted) stop = true;
        break;
      }
      case D3DMTL_CMD_SET_SHADING_RATE: {
        if (live_value("D3D12MTL_VRS_VRR", 0) != 0) {
          auto *s = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
          if (std::max<uint8_t>(1, s->rate_x) != gfx_.vrs_x || std::max<uint8_t>(1, s->rate_y) != gfx_.vrs_y) stop = true;
        }
        break;
      }
      case D3DMTL_CMD_SET_PREDICATION: {
        auto *pr = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
        if (pr->enabled != 0 && pr->va != 0) stop = true;
        break;
      }
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) stop = true;
        break;
      default:
        stop = true;
        break;
      }
      p += h->size;
    }

    if (ei_hoist_xlist_ && !stop && !saw_uav_write && pclears_.empty() && stream_keep_open_ &&
        render_list_merge() && list_merge() && next_streams_ && next_stream_count_ > 0 &&
        (gfx_.rts.num_rts || gfx_.rts.dsv.texture)) {
      for (uint32_t s = 0; s < next_stream_count_ && !stop && !saw_uav_write; s++) {
        const uint8_t *sp = reinterpret_cast<const uint8_t *>((uintptr_t)next_streams_[s].data);
        if (!sp || !next_streams_[s].size) break;
        const uint8_t *send = sp + next_streams_[s].size;
        cur_pso = nullptr;
        cur_emulated = false;
        root = 0;
        rsize = 16;
        pending_root = nullptr;
        bool saw_matching_rt = false;
        bool saw_action = false;
        const size_t mark = items.size();
        for (const uint8_t *p = sp; p < send && !stop;) {
          auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
          if (h->size < sizeof(*h) || p + h->size > send) { stop = true; break; }
          switch (h->op) {
          case D3DMTL_CMD_SET_RENDER_TARGETS: {
            auto *rt_cmd = reinterpret_cast<const d3dmtl_cmd_set_render_targets *>(h);
            if (!same_targets(*rt_cmd, gfx_.rts)) { stop = true; break; }
            saw_matching_rt = true;
            break;
          }
          case D3DMTL_CMD_SET_ROOT_ARGS:
            pending_root = reinterpret_cast<const d3dmtl_cmd_set_root_args *>(h);
            break;
          case D3DMTL_CMD_SET_PSO: {
            auto *sp_cmd = reinterpret_cast<const d3dmtl_cmd_set_pso *>(h);
            cur_pso = reinterpret_cast<const Pipeline *>((uintptr_t)sp_cmd->pso);
            cur_emulated = is_emulated_pso(cur_pso);
            if (pso_writes_uav(cur_pso)) saw_uav_write = true;
            break;
          }
          case D3DMTL_CMD_EXECUTE_INDIRECT: {
            auto *c = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h);
            if (c->kind == D3DMTL_EI_DISPATCH || !saw_matching_rt || saw_uav_write) { stop = true; break; }
            saw_action = true;
            if (c->max_count && c->args_va && !can_ei_direct_at(c, cur_emulated, false, false)) {
              if (c->num_patches) materialize_root();
              items.push_back({c, root, rsize, pso_imult(cur_pso)});
            }
            break;
          }
          case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH:
            if (!saw_matching_rt || saw_uav_write) { stop = true; break; }
            saw_action = true;
            break;
          case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
          case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_SO_TARGETS:
          case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS:
          case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_RT_PSO: case D3DMTL_CMD_QUERY:
          case D3DMTL_CMD_DISCARD:
            break;
          case D3DMTL_CMD_WRITE_IMMEDIATE:
            if (!clear_batch()) stop = true;
            break;
          case D3DMTL_CMD_RESOLVE_QUERIES:
            if (!query_defer_ || ts_resolve_pending_.size() >= 512) stop = true;
            break;
          case D3DMTL_CMD_SET_SHADING_RATE: {
            if (live_value("D3D12MTL_VRS_VRR", 0) != 0) {
              auto *sr = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
              if (std::max<uint8_t>(1, sr->rate_x) != gfx_.vrs_x || std::max<uint8_t>(1, sr->rate_y) != gfx_.vrs_y) stop = true;
            }
            break;
          }
          case D3DMTL_CMD_SET_PREDICATION: {
            auto *pr = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
            if (pr->enabled != 0 && pr->va != 0) stop = true;
            break;
          }
          case D3DMTL_CMD_FILL_U64:
            if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) stop = true;
            break;
          default:
            stop = true;
            break;
          }
          p += h->size;
        }
        if (!saw_matching_rt || !saw_action) {
          items.resize(mark);
          break;
        }
      }
    }
    if (items.empty()) return;
    const bool fuse = fuse_ei_prepass_ && kind_ == Kind::Compute;
    id<MTL4ComputeCommandEncoder> enc = nil;
    if (fuse) {
      enc = compute_;
      if (!cmp_synced_queue_) {
        const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                               MTLStageDispatch | MTLStageBlit | rt_stages();
        [enc barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch | MTLStageBlit | rt_stages()
                   visibilityOptions:MTL4VisibilityOptionDevice];
        sum_->barriers++;
        cmp_synced_queue_ = true;
        unsynced_render_ = false;
      }
      const MTLStages st = MTLStageDispatch | MTLStageBlit;
      if (cmp_barrier_scope_) {
        if (cmp_dirty_disp_) {
          [enc barrierAfterEncoderStages:cmp_dirty_disp_ beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
          note_cmp_barrier(cmp_dirty_disp_, MTLStageDispatch);
          sum_->barriers++;
        }
      } else {
        [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(st, st);
        sum_->barriers++;
      }
      g_ei_fused++;
    } else {
      end_encoder();
      enc = [cb_ computeCommandEncoder];
      g_enc_site[6]++;
      must_barrier_ = true;
      apply_pending_barrier(enc);
    }

    EiParams *arr;
    uint64_t base = up_.alloc(sizeof(EiParams) * items.size(), 16, (void **)&arr);
    uint32_t widest = 1;
    uint64_t total_cmds = 0;
    for (size_t i = 0; i < items.size(); i++) {
      HoistedEi e{items[i].c, 0, 0};
      fill_ei_params(&arr[i], items[i].c, items[i].root, items[i].rsize, &e.act, &e.root_base, items[i].inst_mult);
      widest = std::max(widest, items[i].c->max_count);
      total_cmds += items[i].c->max_count;
      hoisted_.push_back(e);
    }
    if (total_cmds > 0 && (uint64_t)widest * (uint64_t)items.size() > total_cmds * 2 && total_cmds <= (1ull << 20) &&
        queue_->ei_prepare_batch_flat) {
      struct FlatEi { uint32_t item, idx; };
      FlatEi *fl = nullptr;
      const uint64_t fl_va = up_.alloc(sizeof(FlatEi) * total_cmds, 16, (void **)&fl);
      size_t out_k = 0;
      for (uint32_t i = 0; i < (uint32_t)items.size(); i++)
        for (uint32_t j = 0; j < items[i].c->max_count; j++) fl[out_k++] = {i, j};
      [enc setComputePipelineState:queue_->ei_prepare_batch_flat];
      [queue_->aux_args setAddress:base atIndex:0];
      [queue_->aux_args setAddress:fl_va atIndex:1];
      [enc setArgumentTable:queue_->aux_args];
      [enc dispatchThreads:MTLSizeMake(total_cmds, 1, 1)
          threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(total_cmds, 64), 1, 1)];
    } else {
      [enc setComputePipelineState:queue_->ei_prepare_batch];
      [queue_->aux_args setAddress:base atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      const NSUInteger tx = std::min<NSUInteger>(widest, 64);
      [enc dispatchThreads:MTLSizeMake(widest, items.size(), 1) threadsPerThreadgroup:MTLSizeMake(tx, std::max<NSUInteger>(1, 64 / tx), 1)];
    }
    if (fuse) {
      [enc setArgumentTable:queue_->args];
      cmp_.pso_dirty = true;
      note_cmp_stage(MTLStageDispatch);
    } else {
      [enc endEncoding];
    }
    must_barrier_ = true;
  }

  void execute_indirect_mesh(const d3dmtl_cmd_execute_indirect *c, uint64_t act_base, uint64_t act_stride, uint64_t root_base) {
    struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
    const bool indexed = c->kind == D3DMTL_EI_DRAW_INDEXED;
    const bool synth_gs = gfx_.pso->vs_cull_gs || gfx_.pso->raster_line_emu;
    if (act_stride == 32 && !gfx_.pso->tess &&
        ia_gs_needs_strip_expand(c->primitive, indexed, gfx_.pso->ib_strip_cut, synth_gs)) {
      if (indexed && !gfx_.ib.va) { BERR("indexed draw without an index buffer"); return; }
      const uint32_t list_prim = ia_expanded_list_prim(c->primitive, synth_gs);
      IRDrawInfo info;
      MTLSize obj, mesh;
      uint32_t overlap;
      if (!mesh_setup(list_prim, false, 1, &info, &obj, &mesh, &overlap)) return;
      id<MTLComputePipelineState> epso = get_ia_strip_expand_pso(queue_->device);
      if (epso) {
        const uint32_t isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u;
        uint32_t est_in = indexed ? std::min<uint32_t>(gfx_.ib.size / isize, 65536u) : 65536u;
        if (!c->count_va && c->max_count <= 256u) {
          id<MTLBuffer> abuf = nil;
          uint64_t aoff = 0;
          if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
            const uint8_t *sh = static_cast<const uint8_t *>(abuf.contents) + aoff;
            const uint64_t avail = abuf.length - aoff;
            uint32_t max_vc = 0;
            bool ok_vc = true;
            for (uint32_t i = 0; i < c->max_count; i++) {
              const uint64_t off = (uint64_t)i * c->stride + c->action_offset;
              if (off + 4 <= avail) {
                uint32_t vc = 0;
                memcpy(&vc, sh + off, 4);
                if (vc > max_vc) max_vc = vc;
              } else {
                ok_vc = false;
                break;
              }
            }
            if (ok_vc) est_in = std::min<uint32_t>(est_in, std::max<uint32_t>(1u, max_vc));
          }
        }
        const uint32_t max_out = ia_expanded_max_indices(c->primitive, std::max<uint32_t>(1u, est_in), synth_gs);
        struct ExpSlot { uint64_t ib_va, args_va, grid_va, info_va; };
        std::vector<ExpSlot> slots(c->max_count);
        end_encoder();
        id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
        must_barrier_ = true;
        apply_pending_barrier(enc);
        [enc setComputePipelineState:epso];
        for (uint32_t i = 0; i < c->max_count; i++) {
          void *tmp = nullptr;
          uint64_t out_ib_va = 0;
          const uint64_t need_bytes = std::max<uint64_t>(256ull, (uint64_t)max_out * 4ull);
          if (c->max_count == 1u) {
            if (!queue_->ia_expand_ib || queue_->ia_expand_ib.length < need_bytes) {
              if (queue_->ia_expand_ib) queue_->device->remove(queue_->ia_expand_ib);
              const uint64_t alloc_sz = std::max<uint64_t>(need_bytes, 65536ull);
              queue_->ia_expand_ib = [queue_->device->mtl newBufferWithLength:alloc_sz
                                                                      options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
              if (queue_->ia_expand_ib) queue_->device->add(queue_->ia_expand_ib);
            }
            out_ib_va = queue_->ia_expand_ib ? queue_->ia_expand_ib.gpuAddress : up_.alloc(need_bytes, 16, &tmp);
          } else {
            out_ib_va = up_.alloc(need_bytes, 16, &tmp);
          }
          const uint64_t out_args_va = up_.alloc(32, 16, &tmp);
          memset(tmp, 0, 32);
          const uint64_t out_grid_va = up_.alloc(16, 16, &tmp);
          memset(tmp, 0, 16);
          IRDrawInfo di = info;
          di.indexType = 2u;
          di.indexBuffer = out_ib_va;
          const uint64_t info_va = up_.alloc(sizeof(IRDrawInfo), 16, &tmp);
          memcpy(tmp, &di, sizeof(IRDrawInfo));
          slots[i] = {out_ib_va, out_args_va, out_grid_va, info_va};
          IaStripExpandParams *ep = nullptr;
          const uint64_t ep_va = up_.alloc(sizeof(IaStripExpandParams), 16, (void **)&ep);
          *ep = {
              indexed ? gfx_.ib.va : 0ull,
              out_ib_va,
              act_base + (uint64_t)i * act_stride,
              out_args_va,
              out_grid_va,
              indexed ? gfx_.ib.size : 0u,
              isize,
              c->primitive,
              gfx_.pso->ib_strip_cut,
              indexed ? 1u : 0u,
              1u,
              0u,
              0u,
              0u,
              0,
              0u,
              info.objectThreadgroupVertexStride,
              max_out,
              synth_gs ? ((gfx_.pso->vs_cull_gs && !gfx_.pso->vs_cull_has_flat) ? 2u : 1u) : 0u,
          };
          [queue_->aux_args setAddress:ep_va atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [enc endEncoding];
        must_barrier_ = true;
        const bool is_so_gs = gfx_.pso->gs && gfx_.pso->stream_out && gfx_.pso->so_gs_two_pass;
        if (is_so_gs) {
          const uint8_t *sh_args = nullptr;
          uint64_t sh_avail = 0;
          {
            id<MTLBuffer> abuf = nil;
            uint64_t aoff = 0;
            if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
              sh_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
              sh_avail = abuf.length - aoff;
            }
          }
          for (uint32_t i = 0; i < c->max_count; i++) {
            uint32_t max_inv = 131072u;
            const uint64_t cmd_off = (uint64_t)i * c->stride;
            if (sh_args && cmd_off + c->action_offset + 8 <= sh_avail) {
              uint32_t da[2];
              memcpy(da, sh_args + cmd_off + c->action_offset, 8);
              max_inv = std::max<uint32_t>(1u, so_gs_in_prims(c->primitive, da[0]) * da[1] * gfx_.pso->so_gs_plan.gs_inst_count);
            }
            SoGsRunCtx so_ctx = begin_so_gs(list_prim, true, 0u, 0u, slots[i].args_va, max_inv, false);
            if (!prepare_draw(true)) return;
            pass_uav_ = true;
            bind_mesh_draw(info, 0);
            bind_so_gs_args(so_ctx, root_base ? (root_base + (uint64_t)i * gfx_.root_size) : 0ull);
            [queue_->args setAddress:slots[i].args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
            [queue_->args setAddress:slots[i].info_va atIndex:kIRArgumentBufferUniformsBindPoint];
            [render_ drawMeshThreadgroupsWithIndirectBuffer:slots[i].grid_va threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
            finish_so_gs(so_ctx);
          }
          return;
        }
        if (!prepare_draw(true)) return;
        if (gfx_.pso->writes_uav) pass_uav_ = true;
        bind_mesh_draw(info, 0);
        for (uint32_t i = 0; i < c->max_count; i++) {
          if (root_base) {
            [queue_->args setAddress:root_base + (uint64_t)i * gfx_.root_size atIndex:kIRArgumentBufferBindPoint];
          }
          [queue_->args setAddress:slots[i].args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [queue_->args setAddress:slots[i].info_va atIndex:kIRArgumentBufferUniformsBindPoint];
          [render_ drawMeshThreadgroupsWithIndirectBuffer:slots[i].grid_va threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
        }
        return;
      }
    }
    IRDrawInfo info;
    MTLSize obj, mesh;
    uint32_t overlap;
    if (act_stride != 32 || !mesh_setup(c->primitive, indexed, 1, &info, &obj, &mesh, &overlap, c->has_ib_arg != 0)) return;
    struct MeshParams { uint64_t act, out; uint32_t max, stride, overlap, gs; IRDrawInfo info; } *mp;
    static_assert(sizeof(MeshParams) == 56);
    const uint64_t params = up_.alloc(sizeof(MeshParams), 16, (void **)&mp);
    void *cpu = nullptr;
    const uint64_t out = up_.alloc((uint64_t)c->max_count * 48, 16, &cpu);
    *mp = {act_base, out, c->max_count, info.objectThreadgroupVertexStride, overlap, gfx_.pso->gs ? 1u : 0u, info};
    end_encoder();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc setComputePipelineState:queue_->ei_mesh];
    [queue_->aux_args setAddress:params atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(c->max_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    must_barrier_ = true;
    const bool is_so_gs = gfx_.pso->gs && gfx_.pso->stream_out && gfx_.pso->so_gs_two_pass;
    if (!is_so_gs) {
      if (!prepare_draw()) return;
      if (gfx_.pso->writes_uav) pass_uav_ = true;
      bind_mesh_draw(info, 0);
      if (gfx_.pso->tess) bind_tess_extras();
    }
    const uint8_t *shared_args = nullptr;
    uint64_t shared_avail = 0;
    if (c->num_vb_args > 0 || c->has_ib_arg || is_so_gs) {
      id<MTLBuffer> abuf = nil;
      uint64_t aoff = 0;
      if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
        shared_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
        shared_avail = abuf.length - aoff;
      }
    }
    const bool has_vb = (shared_args && c->num_vb_args > 0);
    for (uint32_t i = 0; i < c->max_count; i++) {
      SoGsRunCtx so_ctx;
      if (is_so_gs) {
        uint32_t max_inv = 131072u;
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        if (shared_args && cmd_off + c->action_offset + 8 <= shared_avail) {
          uint32_t da[2];
          memcpy(da, shared_args + cmd_off + c->action_offset, 8);
          max_inv = std::max<uint32_t>(1u, so_gs_in_prims(c->primitive, da[0]) * da[1] * gfx_.pso->so_gs_plan.gs_inst_count);
        }
        so_ctx = begin_so_gs(c->primitive, true, 0u, 0u, act_base + (uint64_t)i * act_stride, max_inv, false);
        if (!prepare_draw(true)) return;
        pass_uav_ = true;
        bind_mesh_draw(info, 0);
        bind_so_gs_args(so_ctx, root_base ? (root_base + (uint64_t)i * gfx_.root_size) : 0ull);
      } else if (root_base) {
        [queue_->args setAddress:root_base + (uint64_t)i * gfx_.root_size atIndex:kIRArgumentBufferBindPoint];
        if (gfx_.pso->tess) [queue_->args setAddress:root_base + (uint64_t)i * gfx_.root_size atIndex:kIRArgumentBufferBindPoint + 1];
      }
      if (has_vb) {
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        void *vb_cpu = nullptr;
        uint64_t vb_at = up_.alloc(31 * sizeof(IRVertexBuffer), 16, &vb_cpu);
        auto *vbs = reinterpret_cast<IRVertexBuffer *>(vb_cpu);
        memset(vbs, 0, 31 * sizeof(IRVertexBuffer));
        for (uint32_t s = 0; s < D3DMTL_MAX_VERTEX_BUFFERS && s < 31; s++)
          vbs[s] = {gfx_.vbs[s].va, gfx_.vbs[s].size, gfx_.vbs[s].stride};
        for (uint32_t v = 0; v < c->num_vb_args && v < D3DMTL_MAX_EI_VBS; v++) {
          if (cmd_off + c->vb_offsets[v] + 16 <= shared_avail && c->vb_slots[v] < 31) {
            struct { uint64_t va; uint32_t size; uint32_t stride; } vbv;
            memcpy(&vbv, shared_args + cmd_off + c->vb_offsets[v], 16);
            vbs[c->vb_slots[v]] = {vbv.va, vbv.size, vbv.stride};
          }
        }
        [queue_->args setAddress:vb_at atIndex:kIRVertexBufferBindPoint];
      }
      [queue_->args setAddress:act_base + i * act_stride atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
      if (indexed && c->has_ib_arg && shared_args) {
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        if (cmd_off + c->ib_offset + 16 <= shared_avail) {
          struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
          memcpy(&ibv, shared_args + cmd_off + c->ib_offset, 16);
          IRDrawInfo di = info;
          di.indexType = (ibv.fmt == 42u) ? 2u : 1u;
          di.indexBuffer = ibv.va ? vb_bounds_.lookup_ib(ibv.va, ibv.size, work_stamp_, nullptr) : 0ull;
          void *di_cpu = nullptr;
          uint64_t di_va = up_.alloc(sizeof(IRDrawInfo), 16, &di_cpu);
          memcpy(di_cpu, &di, sizeof(IRDrawInfo));
          [queue_->args setAddress:di_va atIndex:kIRArgumentBufferUniformsBindPoint];
        } else {
          [queue_->args setAddress:out + i * 48 atIndex:kIRArgumentBufferUniformsBindPoint];
        }
      } else {
        [queue_->args setAddress:out + i * 48 atIndex:kIRArgumentBufferUniformsBindPoint];
      }
      [render_ drawMeshThreadgroupsWithIndirectBuffer:out + i * 48 + 32 threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
      if (is_so_gs) finish_so_gs(so_ctx);
    }
  }

  void execute_indirect(const d3dmtl_cmd_execute_indirect *c) {
    if (!c->max_count || !c->args_va) return;
    if (c->kind == D3DMTL_EI_DISPATCH_RAYS) {
      clear_all_discarded();
      sync_min_lod_shadows();
      id<MTL4ComputeCommandEncoder> enc = compute();
      if (cmp_dirty_disp_ & (MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure)) {
        [enc barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure
                   beforeEncoderStages:MTLStageDispatch
                     visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, MTLStageDispatch);
      }
      auto alloc_cb = [](void *ctx, size_t sz, size_t al, void **cpu) -> uint64_t {
        return static_cast<Uploader *>(ctx)->alloc(sz, al, cpu);
      };
      dxr_execute_indirect_rays(queue_->device, queue_, enc, rt_pso_, c, cmp_.root_args, cmp_.root_size,
                                heaps_.resource_heap, heaps_.sampler_heap, pred_enabled_ ? pred_va_ : 0ull, pred_op_,
                                alloc_cb, &up_);
      cmp_.pso_dirty = true;
      bound_root_args_ = 0;
      note_cmp_stage(MTLStageDispatch);
      d3d12mtl::backend::bc_cast_shadow_mark_uav_written(queue_->device);
      return;
    }
    sync_min_lod_shadows();
    if (c->kind != D3DMTL_EI_DISPATCH && gfx_.pso && gfx_.pso->async) {
      if (Pipeline *r = gfx_.pso->async->ready()) gfx_.pso = r;
    }
    if (c->kind != D3DMTL_EI_DISPATCH && gfx_.pso && gfx_.pso->vi_count > 0) {
      run_view_instanced([&]() { execute_indirect(c); });
      return;
    }
    note_pstat_ei(c);
    if (c->kind != D3DMTL_EI_DISPATCH && gfx_.pso && gfx_.pso->so_cull_companion) {
      Pipeline *orig = gfx_.pso;
      gfx_.pso = orig->so_cull_companion;
      gfx_.pso_dirty = true;
      execute_indirect(c);
      gfx_.pso = orig;
      gfx_.pso_dirty = true;
    }
    if (c->kind != D3DMTL_EI_DISPATCH && gfx_.pso && gfx_.pso->split_rt_hi) {
      Pipeline *orig = gfx_.pso;
      Pipeline *hi = orig->split_rt_hi;
      orig->split_rt_hi = nullptr;
      execute_indirect(c);
      orig->split_rt_hi = hi;
      gfx_.pso = hi;
      gfx_.pso_dirty = true;
      gfx_.rts_dirty = true;
      execute_indirect(c);
      gfx_.pso = orig;
      gfx_.pso_dirty = true;
      gfx_.rts_dirty = true;
      return;
    }
    sum_->indirect++;
    sum_->ei_commands += c->max_count;
    sum_->use(c->kind == D3DMTL_EI_DISPATCH ? cmp_.pso : gfx_.pso);
    bool dispatch = c->kind == D3DMTL_EI_DISPATCH;
    if (dispatch) clear_all_discarded();
    const bool emulated = !dispatch && is_emulated_pso(gfx_.pso);
    const bool direct = can_ei_direct(c, emulated);
    if (!dispatch && peek_tex_ && gfx_.pso && peek_names_.size() < 300)
      peek_names_ += "EI#" + std::to_string(gfx_.pso->id) + " " + gfx_.pso->name + " ";
    uint64_t root_src = dispatch ? cmp_.root_args : gfx_.root_args;
    uint32_t root_size = dispatch ? cmp_.root_size : gfx_.root_size;
    if (!dispatch && gfx_.pso && gfx_.pso->mesh_grid_cb && c->num_patches) {
      const Pipeline *mp = gfx_.pso;
      void *mg_cpu = nullptr;
      root_src = up_.alloc(mp->mg_top_size, 16, &mg_cpu);
      memset(mg_cpu, 0, mp->mg_top_size);
      if (gfx_.root_args_cpu && gfx_.root_raw_size) {
        const size_t ncopy = std::min<size_t>(gfx_.root_raw_size, mp->mg_orig_size);
        memcpy(mg_cpu, gfx_.root_args_cpu, ncopy);
      }
      if (mp->mg_static_offset != UINT32_MAX && mp->mg_static_va)
        memcpy(static_cast<uint8_t *>(mg_cpu) + mp->mg_static_offset, &mp->mg_static_va, 8);
      root_size = mp->mg_top_size;
    }
    uint64_t act_base = c->args_va + c->action_offset, act_stride = c->stride;
    uint64_t root_base = 0;

    if (!direct) {
      const HoistedEi *pre = nullptr;

      if (!dispatch && ei_hoist_first_ && (kind_ != Kind::Render || gfx_.rts_dirty) && gfx_.pso && !gfx_.pso->async &&
          !gfx_.pso->placeholder && !skipped(gfx_.pso)) {
        hoist_first_ = c;
        begin_render_pass();
        hoist_first_ = nullptr;
      }

      if (!dispatch && kind_ == Kind::Render && !gfx_.rts_dirty) {
        while (hoisted_pos_ < hoisted_.size() && hoisted_[hoisted_pos_].cmd != c) hoisted_pos_++;
        if (hoisted_pos_ < hoisted_.size()) pre = &hoisted_[hoisted_pos_++];
      }
      if (dispatch && ei_cbatch_) {
        while (hoisted_c_pos_ < hoisted_c_.size() && hoisted_c_[hoisted_c_pos_].cmd != c) hoisted_c_pos_++;
        if (hoisted_c_pos_ >= hoisted_c_.size()) {
          hoist_ei_dispatches(c);
          while (hoisted_c_pos_ < hoisted_c_.size() && hoisted_c_[hoisted_c_pos_].cmd != c) hoisted_c_pos_++;
        }
        if (hoisted_c_pos_ < hoisted_c_.size()) pre = &hoisted_c_[hoisted_c_pos_++];
      }
      if (pre) {
        act_base = pre->act;
        act_stride = 32;
        root_base = pre->root_base;
      } else {

        if (!root_src) {
          void *cpu = nullptr;
          root_src = up_.alloc(16, 16, &cpu);
          memset(cpu, 0, 16);
        }
        EiParams *pp;
        uint64_t params = up_.alloc(sizeof(EiParams), 16, (void **)&pp);
        const uint32_t imult = (!dispatch && c->kind != D3DMTL_EI_DISPATCH_MESH && gfx_.pso && !gfx_.pso->gs && !gfx_.pso->tess)
                                   ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult)
                                   : 1u;
        fill_ei_params(pp, c, root_src, root_size, &act_base, &root_base, imult);
        if (dispatch) {

          const bool was_compute = kind_ == Kind::Compute;
          id<MTL4ComputeCommandEncoder> enc = compute();
          const MTLStages st = MTLStageDispatch | MTLStageBlit;
          if (was_compute) {
            [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
            note_cmp_barrier(st, st);
          }
          [enc setComputePipelineState:queue_->ei_prepare];
          [queue_->aux_args setAddress:params atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          [enc dispatchThreads:MTLSizeMake(c->max_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
          note_cmp_barrier(st, st);
          [enc setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
        } else {
          g_ei_unhoisted++;
          invalidate_args_cache();
          end_encoder();
          id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
          g_enc_site[7]++;
          must_barrier_ = true;
          apply_pending_barrier(enc);
          [enc setComputePipelineState:queue_->ei_prepare];
          [queue_->aux_args setAddress:params atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          [enc dispatchThreads:MTLSizeMake(c->max_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [enc endEncoding];
          must_barrier_ = true;

        }
        act_stride = 32;
      }
    }

    if (dispatch) {
      if (cmp_.pso && (cmp_.pso->placeholder || skipped(cmp_.pso))) return;
      if (!cmp_.pso || !cmp_.pso->compute) { BERR("ExecuteIndirect dispatch without a compute pipeline"); return; }
      if (ensure_tbo_compute(queue_->device, cmp_.pso)) cmp_.pso_dirty = true;
      id<MTL4ComputeCommandEncoder> enc = compute();
      if (direct && (cmp_dirty_disp_ & MTLStageBlit)) {
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        note_cmp_barrier(MTLStageBlit, MTLStageDispatch);
        sum_->barriers++;
      }
      if (cmp_.pso_dirty) {
        [enc setComputePipelineState:cmp_.pso->compute];
        cmp_.pso_dirty = false;
      }
      [enc setArgumentTable:queue_->args];
      if (!root_src) {
        void *cpu = nullptr;
        root_src = cmp_.root_args = up_.alloc(16, 16, &cpu);
        memset(cpu, 0, 16);
      }
      bind_heaps();
      const bool dprof = tsprof_ && dispatch_prof_;
      if (dprof) ts_mark_enc(enc, "(before indirect)");
      const bool sc_indirect = !root_base && cmp_.pso->uses_sidecar;
      if (sc_indirect) bind_sidecar_args(true);
      for (uint32_t i = 0; i < c->max_count; i++) {
        if (!sc_indirect) {
          const uint64_t rva = root_base ? root_base + (uint64_t)i * root_size : root_src;
          if (rva != bound_root_args_) {
            [queue_->args setAddress:rva atIndex:kIRArgumentBufferBindPoint];
            bound_root_args_ = rva;
          }
        }
        [enc dispatchThreadgroupsWithIndirectBuffer:act_base + i * act_stride threadsPerThreadgroup:cmp_.pso->threads];
      }
      if (root_base) bound_root_args_ = 0;
      note_cmp_stage(MTLStageDispatch);
      if (dprof) ts_mark_enc(enc, "DI #" + std::to_string(cmp_.pso->id) + " " + cmp_.pso->name.substr(0, 40));
      return;
    }

    if (gfx_.pso && gfx_.pso->tess_ref &&
        (c->kind == D3DMTL_EI_DRAW || c->kind == D3DMTL_EI_DRAW_INDEXED)) {
      const bool indexed = (c->kind == D3DMTL_EI_DRAW_INDEXED);
      const uint8_t *sh_args = nullptr;
      uint64_t sh_avail = 0;
      {
        id<MTLBuffer> abuf = nil;
        uint64_t aoff = 0;
        if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
          sh_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
          sh_avail = abuf.length - aoff;
        }
      }
      const uint32_t in_cp = std::max<uint32_t>(1u, gfx_.pso->tess_ref->plan.in_cp);
      for (uint32_t i = 0; i < c->max_count; i++) {
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        uint64_t ib_va = gfx_.ib.va;
        uint32_t ib_size = gfx_.ib.size;
        uint32_t ib_type = gfx_.ib.index_type;
        if (sh_args && c->has_ib_arg && cmd_off + c->ib_offset + 16 <= sh_avail) {
          struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
          memcpy(&ibv, sh_args + cmd_off + c->ib_offset, 16);
          ib_va = ibv.va;
          ib_size = ibv.size;
          ib_type = (ibv.fmt == 42u) ? (uint32_t)MTLIndexTypeUInt32 : (uint32_t)MTLIndexTypeUInt16;
        }
        uint32_t est_p = 2048u;
        if (sh_args && cmd_off + c->action_offset + 8 <= sh_avail) {
          uint32_t da[2] = {};
          memcpy(da, sh_args + cmd_off + c->action_offset, 8);
          est_p = std::max<uint32_t>(1u, (da[0] / in_cp) * std::max<uint32_t>(1u, da[1]));
        }
        run_tess_ref_draw(indexed, true, 0u, 0u, 0u, 0, 0u,
                          ib_va, ib_size, ib_type,
                          act_base + (uint64_t)i * act_stride, est_p,
                          root_base ? (root_base + (uint64_t)i * root_size) : 0ull, direct);
      }
      if (root_base) bound_root_args_ = 0;
      if (c->has_ib_arg) gfx_.ib = {};
      return;
    }

    if (gfx_.pso && (gfx_.pso->gs || gfx_.pso->tess)) { execute_indirect_mesh(c, act_base, act_stride, root_base); return; }
    if (gfx_.pso && gfx_.pso->stream_out && !gfx_.pso->mesh &&
        (c->kind == D3DMTL_EI_DRAW || c->kind == D3DMTL_EI_DRAW_INDEXED)) {
      const bool indexed = (c->kind == D3DMTL_EI_DRAW_INDEXED);
      const uint8_t *sh_args = nullptr;
      uint64_t sh_avail = 0;
      {
        id<MTLBuffer> abuf = nil;
        uint64_t aoff = 0;
        if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
          sh_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
          sh_avail = abuf.length - aoff;
        }
      }
      for (uint32_t i = 0; i < c->max_count; i++) {
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        if (sh_args && c->num_vb_args > 0) {
          for (uint32_t v = 0; v < c->num_vb_args && v < D3DMTL_MAX_EI_VBS; v++) {
            if (cmd_off + c->vb_offsets[v] + 16 <= sh_avail && c->vb_slots[v] < D3DMTL_MAX_VERTEX_BUFFERS) {
              struct { uint64_t va; uint32_t size; uint32_t stride; } vbv;
              memcpy(&vbv, sh_args + cmd_off + c->vb_offsets[v], 16);
              gfx_.vbs[c->vb_slots[v]] = {vbv.va, vbv.size, vbv.stride};
              vb_dirty_mask_ |= (1u << c->vb_slots[v]);
            }
          }
        }
        uint64_t ib_va = gfx_.ib.va;
        uint32_t ib_size = gfx_.ib.size;
        uint32_t ib_type = gfx_.ib.index_type;
        if (sh_args && c->has_ib_arg && cmd_off + c->ib_offset + 16 <= sh_avail) {
          struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
          memcpy(&ibv, sh_args + cmd_off + c->ib_offset, 16);
          ib_va = ibv.va;
          ib_size = ibv.size;
          ib_type = (ibv.fmt == 42u) ? (uint32_t)MTLIndexTypeUInt32 : (uint32_t)MTLIndexTypeUInt16;
        }
        const uint32_t isz = ib_type == MTLIndexTypeUInt32 ? 4u : 2u;
        uint32_t est_in = indexed ? std::max<uint32_t>(1024u, std::min<uint32_t>(ib_size / isz, 65536u)) : 16384u;
        if (sh_args && cmd_off + c->action_offset + 4 <= sh_avail) {
          uint32_t cnt = 0;
          memcpy(&cnt, sh_args + cmd_off + c->action_offset, 4);
          est_in = std::max<uint32_t>(1u, cnt);
        }
        run_vs_so_draw(c->primitive, indexed, true, 0u, 0u, 0u, 0, 0u,
                       act_base + (uint64_t)i * act_stride, est_in, ib_va, ib_size, ib_type,
                       root_base ? (root_base + (uint64_t)i * root_size) : 0ull, direct);
      }
      if (root_base) bound_root_args_ = 0;
      if (c->has_ib_arg) gfx_.ib = {};
      if (sh_args && c->num_vb_args > 0) {
        memset(bound_vbs_, 0xff, sizeof(bound_vbs_));
        vb_dirty_mask_ = ~0u;
      }
      return;
    }
    if (!(gfx_.pso && gfx_.pso->mesh) && !c->has_ib_arg && !c->num_vb_args &&
        (c->kind == D3DMTL_EI_DRAW || c->kind == D3DMTL_EI_DRAW_INDEXED) && ia_is_adjacency(c->primitive)) {
      const bool indexed = (c->kind == D3DMTL_EI_DRAW_INDEXED);
      if (indexed && !gfx_.ib.va) { BERR("ExecuteIndirect: indexed adjacency without index buffer"); return; }
      id<MTLComputePipelineState> epso = get_ia_strip_expand_pso(queue_->device);
      if (epso) {
        const uint32_t list_prim = ia_expanded_list_prim(c->primitive, true);
        const MTLPrimitiveType mtl_prim = (MTLPrimitiveType)ia_metal_primitive(list_prim);
        const uint32_t isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4u : 2u;
        const uint8_t *sh_args = nullptr;
        uint64_t sh_avail = 0;
        if (!c->count_va) {
          id<MTLBuffer> abuf = nil;
          uint64_t aoff = 0;
          if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
            sh_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
            sh_avail = abuf.length - aoff;
          }
        }
        struct AdjSlot { uint64_t ib_va, args_va; uint32_t max_out; };
        std::vector<AdjSlot> slots(c->max_count);
        end_encoder();
        id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
        must_barrier_ = true;
        apply_pending_barrier(enc);
        [enc setComputePipelineState:epso];
        for (uint32_t i = 0; i < c->max_count; i++) {
          uint32_t est_in = indexed ? std::min<uint32_t>(gfx_.ib.size / isize, 16384u) : 16384u;
          if (sh_args && (uint64_t)i * c->stride + c->action_offset + 4 <= sh_avail) {
            uint32_t cnt = 0;
            memcpy(&cnt, sh_args + (uint64_t)i * c->stride + c->action_offset, 4);
            est_in = std::max<uint32_t>(1u, cnt);
          }
          const uint32_t max_out = ia_expanded_max_indices(c->primitive, std::max<uint32_t>(1u, est_in), true);
          void *tmp = nullptr;
          const uint64_t out_ib_va = up_.alloc((uint64_t)max_out * 4ull, 16, &tmp);
          const uint64_t out_args_va = up_.alloc(32, 16, &tmp);
          memset(tmp, 0, 32);
          const uint64_t out_grid_va = up_.alloc(16, 16, &tmp);
          memset(tmp, 0, 16);
          slots[i] = {out_ib_va, out_args_va, max_out};
          IaStripExpandParams *ep = nullptr;
          const uint64_t ep_va = up_.alloc(sizeof(IaStripExpandParams), 16, (void **)&ep);
          *ep = {
              indexed ? gfx_.ib.va : 0ull,
              out_ib_va,
              act_base + (uint64_t)i * act_stride,
              out_args_va,
              out_grid_va,
              indexed ? gfx_.ib.size : 0u,
              isize,
              c->primitive,
              gfx_.pso->ib_strip_cut,
              indexed ? 1u : 0u,
              1u,
              0u,
              0u,
              0u,
              0,
              0u,
              1u,
              max_out,
              1u,
          };
          [queue_->aux_args setAddress:ep_va atIndex:0];
          [enc setArgumentTable:queue_->aux_args];
          [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [enc endEncoding];
        must_barrier_ = true;
        if (!prepare_draw(true)) return;
        if (gfx_.pso->writes_uav) pass_uav_ = true;
        [queue_->args setAddress:draw_uniforms_va(2u) atIndex:kIRArgumentBufferUniformsBindPoint];
        for (uint32_t i = 0; i < c->max_count; i++) {
          if (root_base) [queue_->args setAddress:root_base + (uint64_t)i * root_size atIndex:kIRArgumentBufferBindPoint];
          [queue_->args setAddress:slots[i].args_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawIndexedPrimitives:mtl_prim indexType:MTLIndexTypeUInt32 indexBuffer:slots[i].ib_va
                       indexBufferLength:(uint64_t)slots[i].max_out * 4ull indirectBuffer:slots[i].args_va];
        }
        if (root_base) bound_root_args_ = 0;
        return;
      }
    }
    struct EiIaRewrite { uint64_t ib_va = 0; uint32_t out_count = 0; uint64_t act_va = 0; bool skip = false; };
    EiIaRewrite ei_rw[4];
    bool any_ei_rw = false;
    const uint8_t *shared_args = nullptr;
    uint64_t shared_avail = 0;
    const bool is_so = gfx_.pso && gfx_.pso->stream_out && (c->kind == D3DMTL_EI_DRAW || c->kind == D3DMTL_EI_DRAW_INDEXED);
    if (c->num_vb_args > 0 || c->has_ib_arg || is_so || (c->kind == D3DMTL_EI_DRAW_INDEXED && !c->count_va && c->max_count <= 4)) {
      id<MTLBuffer> abuf = nil;
      uint64_t aoff = 0;
      if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
        shared_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
        shared_avail = abuf.length - aoff;
      }
    }
    if (shared_args && c->kind == D3DMTL_EI_DRAW_INDEXED && !c->count_va && c->max_count <= 4 && !(gfx_.pso && gfx_.pso->mesh)) {
      for (uint32_t i = 0; i < c->max_count; i++) {
        const uint64_t cmd_off = (uint64_t)i * c->stride;
        if (cmd_off + c->action_offset + 20 > shared_avail) continue;
        uint32_t da[5];
        memcpy(da, shared_args + cmd_off + c->action_offset, 20);
        uint64_t ib_va = gfx_.ib.va;
        uint32_t ib_size = gfx_.ib.size;
        uint32_t ib_type = gfx_.ib.index_type;
        if (c->has_ib_arg && cmd_off + c->ib_offset + 16 <= shared_avail) {
          struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
          memcpy(&ibv, shared_args + cmd_off + c->ib_offset, 16);
          ib_va = ibv.va;
          ib_size = ibv.size;
          ib_type = (ibv.fmt == 42u) ? (uint32_t)MTLIndexTypeUInt32 : (uint32_t)MTLIndexTypeUInt16;
        }
        const uint32_t isz = ib_type == MTLIndexTypeUInt32 ? 4u : 2u;
        if (ia_indexed_needs_rewrite(c->primitive, ib_va, ib_size, isz, da[2], da[0]) || (!ib_va && da[0] > 0)) {
          uint32_t out_n = 0;
          uint64_t new_ib = emit_ia_rewrite(ib_va, ib_size, isz, da[2], da[0], c->primitive, true, &out_n);
          if (!out_n) { ei_rw[i].skip = true; any_ei_rw = true; continue; }
          void *acpu = nullptr;
          uint64_t new_act = up_.alloc(20, 16, &acpu);
          uint32_t nda[5] = {out_n, da[1], 0u, da[3], da[4]};
          memcpy(acpu, nda, 20);
          ei_rw[i] = {new_ib, out_n, new_act, false};
          any_ei_rw = true;
        }
      }
    }
    uint32_t ei_vb_mask = 0;
    if (c->num_vb_args > 0) {
      for (uint32_t v = 0; v < c->num_vb_args && v < D3DMTL_MAX_EI_VBS; v++) {
        if (c->vb_slots[v] < 32u) ei_vb_mask |= (1u << c->vb_slots[v]);
      }
    }
    if (!prepare_draw(direct && !any_ei_rw, ei_vb_mask)) return;
    if (gfx_.pso->writes_uav) pass_uav_ = true;
    if (c->kind == D3DMTL_EI_DISPATCH_MESH || gfx_.pso->mesh) {
      if (c->kind != D3DMTL_EI_DISPATCH_MESH || !gfx_.pso->mesh) { BERR("ExecuteIndirect: mesh dispatch and pipeline do not match (skipped)"); return; }
      for (uint32_t i = 0; i < c->max_count; i++) {
        if (root_base) [queue_->args setAddress:root_base + (uint64_t)i * root_size atIndex:kIRArgumentBufferBindPoint];
        [render_ drawMeshThreadgroupsWithIndirectBuffer:act_base + i * act_stride threadsPerObjectThreadgroup:mesh_object_threads()
                              threadsPerMeshThreadgroup:gfx_.pso->mesh_threads];
      }
      if (root_base) bound_root_args_ = 0;
      return;
    }
    const uint16_t default_index_mode = c->kind == D3DMTL_EI_DRAW_INDEXED ? (uint16_t)(gfx_.ib.index_type + 1) : 0;
    [queue_->args setAddress:draw_uniforms_va(default_index_mode) atIndex:kIRArgumentBufferUniformsBindPoint];
    if (c->kind == D3DMTL_EI_DRAW_INDEXED && !gfx_.ib.va && !(c->has_ib_arg && shared_args) && !any_ei_rw) {
      BERR("ExecuteIndirect: indexed draws without an index buffer");
      return;
    }
    const bool has_root = (root_base != 0);
    const bool has_vb = (shared_args && c->num_vb_args > 0);
    const bool has_ib = (shared_args && c->has_ib_arg);
    const MTLPrimitiveType prim = (MTLPrimitiveType)ia_metal_primitive(c->primitive);
    id<MTL4ArgumentTable> args_tbl = queue_->args;
    if (!has_root && !has_vb && !has_ib && !any_ei_rw && !is_so) {
      if (c->kind == D3DMTL_EI_DRAW) {
        if (c->max_count >= 4) {
          using SetAddrFn = void (*)(id, SEL, uint64_t, NSUInteger);
          using DrawIndFn = void (*)(id, SEL, MTLPrimitiveType, uint64_t);
          SEL s_set = @selector(setAddress:atIndex:);
          SEL s_draw = @selector(drawPrimitives:indirectBuffer:);
          auto fn_set = (SetAddrFn)class_getMethodImplementation(object_getClass(args_tbl), s_set);
          auto fn_draw = (DrawIndFn)class_getMethodImplementation(object_getClass(render_), s_draw);
          if (fn_set && fn_draw) {
            for (uint32_t i = 0; i < c->max_count; i++) {
              const uint64_t act = act_base + (uint64_t)i * act_stride;
              fn_set(args_tbl, s_set, act, kIRArgumentBufferDrawArgumentsBindPoint);
              fn_draw(render_, s_draw, prim, act);
            }
            return;
          }
        }
        for (uint32_t i = 0; i < c->max_count; i++) {
          const uint64_t act = act_base + (uint64_t)i * act_stride;
          [args_tbl setAddress:act atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawPrimitives:prim indirectBuffer:act];
        }
      } else if (gfx_.ib.va) {
        const MTLIndexType idx_type = (MTLIndexType)gfx_.ib.index_type;
        uint32_t ib_size = gfx_.ib.size;
        uint64_t ib_va = vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, &ib_size);
        if (!gfx_.ib.size) {
          ib_va = queue_->zero_vb.gpuAddress;
          ib_size = (uint32_t)queue_->zero_vb.length;
        }
        if (c->max_count >= 4) {
          using SetAddrFn = void (*)(id, SEL, uint64_t, NSUInteger);
          using DrawIdxIndFn = void (*)(id, SEL, MTLPrimitiveType, MTLIndexType, uint64_t, NSUInteger, uint64_t);
          SEL s_set = @selector(setAddress:atIndex:);
          SEL s_draw = @selector(drawIndexedPrimitives:indexType:indexBuffer:indexBufferLength:indirectBuffer:);
          auto fn_set = (SetAddrFn)class_getMethodImplementation(object_getClass(args_tbl), s_set);
          auto fn_draw = (DrawIdxIndFn)class_getMethodImplementation(object_getClass(render_), s_draw);
          if (fn_set && fn_draw) {
            for (uint32_t i = 0; i < c->max_count; i++) {
              const uint64_t act = act_base + (uint64_t)i * act_stride;
              fn_set(args_tbl, s_set, act, kIRArgumentBufferDrawArgumentsBindPoint);
              fn_draw(render_, s_draw, prim, idx_type, ib_va, ib_size, act);
            }
            return;
          }
        }
        for (uint32_t i = 0; i < c->max_count; i++) {
          const uint64_t act = act_base + (uint64_t)i * act_stride;
          [args_tbl setAddress:act atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawIndexedPrimitives:prim indexType:idx_type
                             indexBuffer:ib_va indexBufferLength:ib_size indirectBuffer:act];
        }
      }
      return;
    }
    for (uint32_t i = 0; i < c->max_count; i++) {
      const uint64_t act = act_base + (uint64_t)i * act_stride;
      if (has_root) [args_tbl setAddress:root_base + (uint64_t)i * root_size atIndex:kIRArgumentBufferBindPoint];
      const uint64_t cmd_off = (uint64_t)i * c->stride;
      if (has_vb) {
        for (uint32_t v = 0; v < c->num_vb_args && v < D3DMTL_MAX_EI_VBS; v++) {
          if (cmd_off + c->vb_offsets[v] + 16 <= shared_avail) {
            struct { uint64_t va; uint32_t size; uint32_t stride; } vbv;
            memcpy(&vbv, shared_args + cmd_off + c->vb_offsets[v], 16);
            if (c->vb_slots[v] < D3DMTL_MAX_VERTEX_BUFFERS && vbv.va) {
              uint32_t phys = c->vb_slots[v];
              if (gfx_.pso->has_high_vb) {
                phys = kMetalVertexBufferSlots;
                for (uint32_t m = 0; m < kMetalVertexBufferSlots; m++)
                  if (gfx_.pso->vb_phys_to_d3d[m] == c->vb_slots[v]) { phys = m; break; }
              }
              if (phys < kMetalVertexBufferSlots)
                [args_tbl setAddress:vbv.va attributeStride:vbv.stride atIndex:kIRVertexBufferBindPoint + phys];
            }
          }
        }
      }
      uint32_t ib_size = gfx_.ib.size;
      uint64_t ib_va = gfx_.ib.va ? vb_bounds_.lookup_ib(gfx_.ib.va, gfx_.ib.size, work_stamp_, &ib_size) : 0;
      uint32_t ib_type = gfx_.ib.index_type;
      if (has_ib && cmd_off + c->ib_offset + 16 <= shared_avail) {
        struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
        memcpy(&ibv, shared_args + cmd_off + c->ib_offset, 16);
        ib_va = ibv.va;
        ib_size = ibv.size;
        ib_type = (ibv.fmt == 42u) ? (uint32_t)MTLIndexTypeUInt32 : (uint32_t)MTLIndexTypeUInt16;
        [args_tbl setAddress:draw_uniforms_va((uint16_t)(ib_type + 1)) atIndex:kIRArgumentBufferUniformsBindPoint];
      }
      d3dmtl_cmd_draw so_d = {};
      d3dmtl_cmd_draw_indexed so_di = {};
      bool so_bound = false;
      if (is_so && shared_args && cmd_off + c->action_offset + (c->kind == D3DMTL_EI_DRAW ? 16u : 20u) <= shared_avail) {
        if (c->kind == D3DMTL_EI_DRAW) {
          uint32_t da[4];
          memcpy(da, shared_args + cmd_off + c->action_offset, 16);
          so_d.primitive = c->primitive;
          so_d.vertex_count = da[0];
          so_d.instance_count = da[1];
          so_d.start_vertex = da[2];
          so_d.start_instance = da[3];
          bind_so_args(&so_d, nullptr);
          so_bound = true;
        } else {
          uint32_t da[5];
          memcpy(da, shared_args + cmd_off + c->action_offset, 20);
          so_di.primitive = c->primitive;
          so_di.index_count = da[0];
          so_di.instance_count = da[1];
          so_di.start_index = da[2];
          so_di.base_vertex = (int32_t)da[3];
          so_di.start_instance = da[4];
          bind_so_args(nullptr, &so_di);
          so_bound = true;
        }
      }
      if (any_ei_rw && i < 4) {
        if (ei_rw[i].skip) continue;
        if (ei_rw[i].ib_va) {
          [args_tbl setAddress:draw_uniforms_va(2) atIndex:kIRArgumentBufferUniformsBindPoint];
          [args_tbl setAddress:ei_rw[i].act_va atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
          [render_ drawIndexedPrimitives:prim indexType:MTLIndexTypeUInt32
                             indexBuffer:ei_rw[i].ib_va indexBufferLength:(uint64_t)ei_rw[i].out_count * 4ull
                          indirectBuffer:ei_rw[i].act_va];
          if (so_bound) finish_so_draw(c->kind == D3DMTL_EI_DRAW ? &so_d : nullptr, c->kind == D3DMTL_EI_DRAW ? nullptr : &so_di, MTLStageVertex);
          continue;
        }
      }
      [args_tbl setAddress:act atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
      if (c->kind == D3DMTL_EI_DRAW)
        [render_ drawPrimitives:prim indirectBuffer:act];
      else if (ib_va)
        [render_ drawIndexedPrimitives:prim indexType:(MTLIndexType)ib_type
                           indexBuffer:ib_va indexBufferLength:ib_size indirectBuffer:act];
      if (so_bound) finish_so_draw(c->kind == D3DMTL_EI_DRAW ? &so_d : nullptr, c->kind == D3DMTL_EI_DRAW ? nullptr : &so_di, MTLStageVertex);
    }
    if (has_root) bound_root_args_ = 0;
    if (c->has_ib_arg) gfx_.ib = {};
    if (has_vb) {
      memset(bound_vbs_, 0xff, sizeof(bound_vbs_));
      vb_dirty_mask_ = ~0u;
    }
  }

  static uint32_t bc_block_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB: case MTLPixelFormatBC4_RUnorm: case MTLPixelFormatBC4_RSnorm: return 8;
    case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB: case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC3_RGBA_sRGB:
    case MTLPixelFormatBC5_RGUnorm: case MTLPixelFormatBC5_RGSnorm: case MTLPixelFormatBC6H_RGBFloat: case MTLPixelFormatBC6H_RGBUfloat:
    case MTLPixelFormatBC7_RGBAUnorm: case MTLPixelFormatBC7_RGBAUnorm_sRGB: return 16;
    default: return 0;
    }
  }

  bool copy_bc_reinterpret(const d3dmtl_cmd_copy_tex_tex *c) {
    id<MTLTexture> src = borrow<id<MTLTexture>>(c->src), dst = borrow<id<MTLTexture>>(c->dst);
    const uint32_t sb = bc_block_bytes(src.pixelFormat), db = bc_block_bytes(dst.pixelFormat);
    const bool shared_exp_cross =
        sb == 0 && db == 0 && src.pixelFormat != dst.pixelFormat &&
        (src.pixelFormat == MTLPixelFormatRGB9E5Float || dst.pixelFormat == MTLPixelFormatRGB9E5Float);
    if (!shared_exp_cross && (sb != 0) == (db != 0)) return false;
    const uint32_t B = shared_exp_cross ? 4u : (sb ? sb : db);

    const uint32_t bw = sb ? (c->width + 3) / 4 : c->width, bh = sb ? (c->height + 3) / 4 : c->height;
    if (!bw || !bh) return true;
    const uint64_t bpr = (uint64_t)bw * B, size = bpr * bh * std::max<uint32_t>(1, c->depth);
    void *cpu; id<MTLBuffer> buf; uint64_t off;
    up_.alloc_in(size, 256, &cpu, &buf, &off);
    auto *enc = compute();
    sync_blit_hazard(enc, c->src, 0, c->dst);
    [enc copyFromTexture:src sourceSlice:(c->src_slice & 0xffffu) sourceLevel:c->src_level sourceOrigin:MTLOriginMake(c->src_x, c->src_y, c->src_z)
              sourceSize:MTLSizeMake(c->width, c->height, c->depth) toBuffer:buf destinationOffset:off
     destinationBytesPerRow:bpr destinationBytesPerImage:bpr * bh];
    [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];

    uint32_t w = bw, hh = bh;
    if (db) {
      const uint32_t mw = std::max<uint32_t>(1, (uint32_t)dst.width >> c->dst_level), mh = std::max<uint32_t>(1, (uint32_t)dst.height >> c->dst_level);
      w = std::min<uint32_t>(bw * 4, mw - std::min<uint32_t>(mw, c->dst_x));
      hh = std::min<uint32_t>(bh * 4, mh - std::min<uint32_t>(mh, c->dst_y));
    }
    [enc copyFromBuffer:buf sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpr * bh
             sourceSize:MTLSizeMake(w, hh, std::max<uint32_t>(1, c->depth)) toTexture:dst destinationSlice:(c->dst_slice & 0xffffu)
       destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z)];
    cmp_blit_written_.insert(c->dst);
    static std::atomic<int> logged{0};
    if (logged++ < 3) BLOG("texture copy between formats %lu and %lu (%ux%u blocks) through a buffer", (unsigned long)src.pixelFormat,
                           (unsigned long)dst.pixelFormat, bw, bh);
    return true;
  }

  id<MTL4ComputeCommandEncoder> compute() {
    if (kind_ != Kind::Compute) {
      end_encoder();
      if (!rq_pending_.empty()) must_barrier_ = true;
      compute_ = [cb_ computeCommandEncoder];
      g_enc_site[8]++;
      kind_ = Kind::Compute;
      cmp_dirty_disp_ = cmp_dirty_blit_ = cmp_dirty_rt_ = 0;
      cmp_blit_written_.clear();
      cmp_had_blit_clear_ = false;
      cmp_uav_needs_blit_sync_ = 0;
      apply_pending_barrier(compute_);
      [compute_ setArgumentTable:queue_->args];
      cmp_.pso_dirty = true;
      if (!wi_pending_.empty()) flush_write_immediate();
      if (!rq_pending_.empty() && !vis_flushing_) flush_resolves();
    }
    return compute_;
  }

  std::vector<d3dmtl_write_immediate> wi_pending_;
public:
  std::vector<d3dmtl_write_immediate> take_markers() { std::vector<d3dmtl_write_immediate> v; v.swap(wi_pending_); return v; }
private:
  void flush_write_immediate() {
    if (wi_pending_.empty() || kind_ != Kind::Compute) return;
    const MTLStages prior = cmp_dirty_disp_ | cmp_dirty_blit_ | cmp_dirty_rt_;
    if (prior) {
      [compute_ barrierAfterEncoderStages:prior beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(prior, MTLStageDispatch);
      sum_->barriers++;
    }
    const uint32_t n = (uint32_t)wi_pending_.size();
    void *cpu;
    const uint64_t base = up_.alloc(sizeof(d3dmtl_write_immediate) * n + 16, 16, &cpu);
    memcpy(cpu, wi_pending_.data(), sizeof(d3dmtl_write_immediate) * n);
    memcpy(static_cast<uint8_t *>(cpu) + sizeof(d3dmtl_write_immediate) * n, &n, 4);
    wi_pending_.clear();
    g_enc_site[0]++;
    [compute_ setComputePipelineState:queue_->write_immediate];
    [queue_->aux_args setAddress:base atIndex:0];
    [queue_->aux_args setAddress:base + sizeof(d3dmtl_write_immediate) * n atIndex:1];
    [compute_ setArgumentTable:queue_->aux_args];
    [compute_ dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    note_cmp_stage(MTLStageDispatch);
    [compute_ barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch | MTLStageBlit
                      visibilityOptions:MTL4VisibilityOptionDevice];
    note_cmp_barrier(MTLStageDispatch, MTLStageDispatch | MTLStageBlit);
    sum_->barriers++;
    [compute_ setArgumentTable:queue_->args];
    cmp_.pso_dirty = true;
  }

  void bind_heaps() {
    if (heaps_.resource_heap && heaps_.resource_heap != bound_res_heap_) {
      [queue_->args setAddress:heaps_.resource_heap atIndex:kIRDescriptorHeapBindPoint];
      bound_res_heap_ = heaps_.resource_heap;
    }
    if (heaps_.sampler_heap && heaps_.sampler_heap != bound_smp_heap_) {
      [queue_->args setAddress:heaps_.sampler_heap atIndex:kIRSamplerHeapBindPoint];
      bound_smp_heap_ = heaps_.sampler_heap;
    }
  }

  void dispatch_compute(const d3dmtl_cmd_dispatch *c) {
    peek_after_draw_ = false;
    if (cmp_.pso && (cmp_.pso->placeholder || skipped(cmp_.pso))) return;
    if (!c->x || !c->y || !c->z) return;
    note_pstat_dispatch(c);
    sum_->dispatches++;
    sum_->use(cmp_.pso);
    if (!cmp_.pso || !cmp_.pso->compute) { BERR("dispatch without a compute pipeline state"); return; }
    if (ensure_tbo_compute(queue_->device, cmp_.pso)) cmp_.pso_dirty = true;
    id<MTL4ComputeCommandEncoder> enc = compute();
    if (cmp_.pso_dirty) {
      [enc setComputePipelineState:cmp_.pso->compute];
      cmp_.pso_dirty = false;
    }
    [enc setArgumentTable:queue_->args];
    if (!cmp_.root_args) {
      void *cpu = nullptr;
      cmp_.root_args = up_.alloc(16, 16, &cpu);
      memset(cpu, 0, 16);
    }
    bind_heaps();
    if (cmp_.pso->uses_sidecar) {
      bind_sidecar_args(true);
    } else if (cmp_.root_args != bound_root_args_) {
      [queue_->args setAddress:cmp_.root_args atIndex:kIRArgumentBufferBindPoint];
      bound_root_args_ = cmp_.root_args;
    }

    const bool dprof = tsprof_ && dispatch_prof_;
    if (dprof) ts_mark_enc(enc, "(before a dispatch)");
    if (!pred_enabled_ && !gpu_guard_check_dispatch_limit(c->x, c->y, c->z, cmp_.pso->name.c_str())) {
      return;
    }
    if (pred_enabled_) {
      const uint32_t vals[3] = {c->x, c->y, c->z};
      uint64_t pred_indirect = emit_pred_args(3, vals, true);
      [enc setComputePipelineState:cmp_.pso->compute];
      cmp_.pso_dirty = false;
      bind_heaps();
      if (cmp_.pso->uses_sidecar) {
        bind_sidecar_args(true);
      } else if (cmp_.root_args != bound_root_args_) {
        [queue_->args setAddress:cmp_.root_args atIndex:kIRArgumentBufferBindPoint];
        bound_root_args_ = cmp_.root_args;
      }
      [enc dispatchThreadgroupsWithIndirectBuffer:pred_indirect threadsPerThreadgroup:cmp_.pso->threads];
    } else if (cmp_.pso->cs_coherent_loop) {
      const uint32_t tg = std::max<uint32_t>(1u, (uint32_t)(cmp_.pso->threads.width * cmp_.pso->threads.height * cmp_.pso->threads.depth));
      const uint32_t pso_max_tg = cmp_.pso->compute ? (uint32_t)std::max<NSUInteger>(1u, cmp_.pso->compute.maxTotalThreadsPerThreadgroup) : 1024u;
      const uint32_t raw_budget = queue_->device->coherent_threads_budget ? queue_->device->coherent_threads_budget : 16384u;
      const uint32_t scaled_budget = (uint32_t)std::min<uint64_t>(65536ull, std::max<uint64_t>(4096ull, ((uint64_t)raw_budget * pso_max_tg) / 1024ull));
      const uint32_t max_groups = std::max<uint32_t>(1u, scaled_budget / tg);
      const uint64_t total_groups = (uint64_t)c->x * (uint64_t)c->y * (uint64_t)c->z;
      if (total_groups <= max_groups) {
        [enc dispatchThreadgroups:MTLSizeMake(c->x, c->y, c->z) threadsPerThreadgroup:cmp_.pso->threads];
      } else {
        const uint32_t step_x = std::min<uint32_t>(c->x, max_groups);
        const uint32_t rem_y = std::max<uint32_t>(1u, max_groups / step_x);
        const uint32_t step_y = std::min<uint32_t>(c->y, rem_y);
        const uint32_t rem_z = std::max<uint32_t>(1u, max_groups / (step_x * step_y));
        const uint32_t step_z = std::min<uint32_t>(c->z, rem_z);
        bool first_chunk = true;
        for (uint32_t bz = 0; bz < c->z; bz += step_z) {
          const uint32_t nz = std::min<uint32_t>(step_z, c->z - bz);
          for (uint32_t by = 0; by < c->y; by += step_y) {
            const uint32_t ny = std::min<uint32_t>(step_y, c->y - by);
            for (uint32_t bx = 0; bx < c->x; bx += step_x) {
              const uint32_t nx = std::min<uint32_t>(step_x, c->x - bx);
              if (!first_chunk) {
                [enc barrierAfterEncoderStages:MTLStageDispatch
                           beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                if (cmp_.pso->uses_sidecar) bind_sidecar_args(true, nullptr, bx, by, bz);
              } else if (cmp_.pso->uses_sidecar && (bx || by || bz)) {
                bind_sidecar_args(true, nullptr, bx, by, bz);
              }
              first_chunk = false;
              [enc dispatchThreadgroups:MTLSizeMake(nx, ny, nz) threadsPerThreadgroup:cmp_.pso->threads];
            }
          }
        }
      }
    } else {
      [enc dispatchThreadgroups:MTLSizeMake(c->x, c->y, c->z) threadsPerThreadgroup:cmp_.pso->threads];
    }
    note_cmp_stage(MTLStageDispatch);
    if (dprof) ts_mark_enc(enc, "D #" + std::to_string(cmp_.pso->id) + " " + cmp_.pso->name.substr(0, 40));
    if (peek_active && cmp_.pso->probe) probe(enc, c);
    if (sync_all())
      [enc barrierAfterEncoderStages:MTLStageDispatch | MTLStageBlit beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  }

  void probe(id<MTL4ComputeCommandEncoder> enc, const d3dmtl_cmd_dispatch *c) {
    id<MTLComputePipelineState> pso = probe_pipeline(queue_->device);
    if (!pso) return;
    id<MTLBuffer> out = [queue_->device->mtl newBufferWithLength:256 options:MTLResourceStorageModeShared];
    memset(out.contents, 0xff, 256);
    queue_->device->add(out);
    queue_->device->commit_residency();
    void *cpu = nullptr;
    uint64_t params = up_.alloc(16, 16, &cpu);
    uint64_t pv[2] = {cmp_.root_args, out.gpuAddress};
    memcpy(cpu, pv, 16);
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setComputePipelineState:pso];
    [queue_->aux_args setAddress:params atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc barrierAfterEncoderStages:st beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setArgumentTable:queue_->args];
    cmp_.pso_dirty = true;
    [enc setComputePipelineState:cmp_.pso->compute];
    cmp_.pso_dirty = false;
    std::string names = "PROBE dispatch " + std::to_string(c->x) + "x" + std::to_string(c->y) + "x" + std::to_string(c->z) +
                        " root " + std::to_string(cmp_.root_args);
    peek_push(queue_, queue_->submits + 1, out, MTLPixelFormatInvalid, 0, 0, 0, 0, 0, std::move(names));
  }

  void metalfx_signal_fence(id<MTLFence> fence, bool count_site) {
    flush_clears();
    if (kind_ == Kind::Compute && compute_ && cmp_synced_queue_ && !unsynced_render_) {
      flush_write_immediate();
      [compute_ updateFence:fence afterEncoderStages:MTLStageDispatch | MTLStageBlit];
      end_encoder();
    } else {
      end_encoder();
      id<MTL4ComputeCommandEncoder> before = [cb_ computeCommandEncoder];
      if (count_site) g_enc_site[9]++;
      must_barrier_ = true;
      apply_pending_barrier(before);
      [before updateFence:fence afterEncoderStages:MTLStageDispatch | MTLStageBlit];
      [before endEncoding];
      must_barrier_ = true;
    }
  }

  void metalfx_run_m3_bridge(void (^encode_m3)(id<MTLCommandBuffer>)) {
    Device *d = queue_->device;
    flush_clears();
    end_encoder();
    [cb_ endCommandBuffer];
    d->commit_residency();
    if (!queue_->open_batch) flush_queue_deferred_locked(queue_, true);
    for (const auto &w : queue_->pending_waits) [queue_->mtl waitForEvent:w.ev value:w.val];
    queue_->pending_waits.clear();
    uint64_t v1 = 0, v2 = 0;
    {
      std::lock_guard<std::mutex> g(d->mfx_m3_lock);
      if (!d->mfx_m3_queue) {
        d->mfx_m3_queue = [d->mtl newCommandQueue];
        [d->mfx_m3_queue addResidencySet:d->residency];
        d->mfx_m3_event = [d->mtl newSharedEvent];
      }
      v1 = ++d->mfx_m3_seq;
      v2 = ++d->mfx_m3_seq;
    }
    id<MTL4CommandBuffer> cbs[1] = {cb_};
    [queue_->mtl commit:cbs count:1];
    [queue_->mtl signalEvent:d->mfx_m3_event value:v1];
    id<MTLCommandBuffer> cb3 = [d->mfx_m3_queue commandBuffer];
    [cb3 encodeWaitForEvent:d->mfx_m3_event value:v1];
    encode_m3(cb3);
    [cb3 encodeSignalEvent:d->mfx_m3_event value:v2];
    [cb3 commit];
    [queue_->mtl waitForEvent:d->mfx_m3_event value:v2];
    id<MTL4CommandAllocator> next_alloc = queue_->acquire_allocator();
    queue_->release_allocator(next_alloc, queue_->submits + 1);
    cb_ = [d->mtl newCommandBuffer];
    [cb_ beginCommandBufferWithAllocator:next_alloc];
    pending_after_ = pending_before_ = MTLStageAll;
    pending_vis_ = MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void metalfx_upscale(const d3dmtl_cmd_metalfx_upscale *c) {
    MetalfxReplayResult r = metalfx_encode_upscale(
        queue_->device, queue_, &cb_, c,
        ^uint64_t(uint64_t bytes, uint64_t align, void **cpu_out) { return up_.alloc(bytes, align, cpu_out); },
        ^(id<MTLFence> fence) { metalfx_signal_fence(fence, true); },
        ^(const char *label) { if (tsprof_) ts_mark(label); },
        ^(void (^encode_m3)(id<MTLCommandBuffer>)) { metalfx_run_m3_bridge(encode_m3); });
    if (!r.encoded) return;
    sum_->encoders += r.extra_encoders;
    pending_after_ = pending_before_ = MTLStageAll;
    pending_vis_ = MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  MTLStages rt_stages() const { return queue_->device->mtl.supportsRaytracing ? MTLStageAccelerationStructure : (MTLStages)0; }

  void rt_header(id<MTL4ComputeCommandEncoder> enc, uint64_t va, uint64_t value, uint32_t words, uint64_t contrib = 0) {
    struct { uint64_t va, id, contrib; uint32_t words, pad; } p = {va, value, contrib, words, 0};
    void *cpu;
    const uint64_t base = up_.alloc(sizeof(p), 16, &cpu);
    memcpy(cpu, &p, sizeof(p));
    [enc setComputePipelineState:queue_->rt_write_header];
    [queue_->aux_args setAddress:base atIndex:0];
    [enc setArgumentTable:queue_->aux_args];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    note_cmp_stage(MTLStageDispatch);
    [enc setArgumentTable:queue_->args];
    cmp_.pso_dirty = true;
  }
  void rt_barrier(id<MTL4ComputeCommandEncoder> enc) {
    const MTLStages all = MTLStageDispatch | MTLStageBlit | rt_stages();
    [enc barrierAfterEncoderStages:all beforeEncoderStages:all visibilityOptions:MTL4VisibilityOptionDevice];
    note_cmp_barrier(all, all);
    pending_after_ |= all;
    pending_before_ |= all;
    pending_vis_ |= MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void run_m3_rt(void (^encode)(id<MTLAccelerationStructureCommandEncoder> ae)) {
    Device *d = queue_->device;
    flush_deferred_rt_end_bar();
    flush_clears();
    end_encoder();
    [cb_ endCommandBuffer];
    d->commit_residency();
    if (!queue_->open_batch) flush_queue_deferred_locked(queue_, true);
    for (const auto &w : queue_->pending_waits) [queue_->mtl waitForEvent:w.ev value:w.val];
    queue_->pending_waits.clear();
    uint64_t v1 = 0, v2 = 0;
    {
      std::lock_guard<std::mutex> g(d->as_lock);
      if (!d->rt_m3_queue) {
        d->rt_m3_queue = [d->mtl newCommandQueue];
        [d->rt_m3_queue addResidencySet:d->residency];
        d->rt_m3_event = [d->mtl newSharedEvent];
      }
      v1 = ++d->rt_m3_seq;
      v2 = ++d->rt_m3_seq;
    }
    id<MTL4CommandBuffer> cbs[1] = {cb_};
    [queue_->mtl commit:cbs count:1];
    [queue_->mtl signalEvent:d->rt_m3_event value:v1];
    id<MTLCommandBuffer> cb3 = [d->rt_m3_queue commandBuffer];
    [cb3 encodeWaitForEvent:d->rt_m3_event value:v1];
    id<MTLAccelerationStructureCommandEncoder> ae = [cb3 accelerationStructureCommandEncoder];
    encode(ae);
    [ae endEncoding];
    [cb3 encodeSignalEvent:d->rt_m3_event value:v2];
    [cb3 commit];
    [queue_->mtl waitForEvent:d->rt_m3_event value:v2];
    id<MTL4CommandAllocator> next_alloc = queue_->acquire_allocator();
    queue_->release_allocator(next_alloc, queue_->submits + 1);
    cb_ = [d->mtl newCommandBuffer];
    [cb_ beginCommandBufferWithAllocator:next_alloc];
    pending_after_ = pending_before_ = MTLStageAll;
    pending_vis_ = MTL4VisibilityOptionDevice;
    must_barrier_ = true;
    sum_->encoders++;
  }

  void build_as(const d3dmtl_cmd_build_as *c) {
    Device *d = queue_->device;
    if (!d->mtl.supportsRaytracing || !c->dst_va) return;
    if (!c->count) {
      flush_clears();
      sum_->dispatches++;
      id<MTLAccelerationStructure> empty_as = as_find(d, c->dst_va);
      if (!empty_as) {
        empty_as = [d->mtl newAccelerationStructureWithSize:256];
        if (empty_as) {
          d->add(empty_as);
          std::lock_guard<std::mutex> g(d->as_lock);
          d->as_by_va[c->dst_va] = empty_as;
        }
      }
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        RtAsMeta empty_meta;
        empty_meta.is_tlas = c->is_tlas != 0;
        empty_meta.desc_count = 0;
        empty_meta.tlas_count = 0;
        d->as_meta_by_va[c->dst_va] = std::move(empty_meta);
      }
      id<MTL4ComputeCommandEncoder> enc = compute();
      rt_header(enc, c->dst_va, 0, 2, 0);
      rt_barrier(enc);
      return;
    }
    const auto *geoms = reinterpret_cast<const d3dmtl_rt_geom_desc *>(c + 1);
    flush_clears();
    id<MTL4ComputeCommandEncoder> enc = compute();
    sum_->dispatches++;
    uint64_t inst_va = 0;
    id<MTLBuffer> contrib_buf = nil;
    id<MTLBuffer> blas_ptrs_buf = nil;
    id<MTLBuffer> raw_inst_buf = nil;
    id<MTLBuffer> geom_snap_buf = nil;
    uint64_t geom_snap_bytes = 0;
    auto ensure_dev_buf = [&](__strong id<MTLBuffer> &existing, uint64_t sz) -> id<MTLBuffer> {
      const uint64_t need = std::max<uint64_t>(256ull, rt_align16(sz));
      if (existing && existing.length >= need) return existing;
      id<MTLBuffer> old = existing;
      id<MTLBuffer> nb = [d->mtl newBufferWithLength:need options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      if (nb) {
        memset(nb.contents, 0, (size_t)need);
        d->add(nb);
      }
      if (old) device_bury(d, old);
      existing = nb;
      return nb;
    };
    {
      std::lock_guard<std::mutex> g(d->as_lock);
      auto mit = d->as_meta_by_va.find(c->dst_va);
      if (mit != d->as_meta_by_va.end()) {
        contrib_buf = mit->second.contrib_buf;
        blas_ptrs_buf = mit->second.blas_ptrs_buf;
        raw_inst_buf = mit->second.raw_inst_buf;
        geom_snap_buf = mit->second.geom_snap_buf;
      }
    }
    if (c->is_tlas) {
      ensure_dev_buf(contrib_buf, (uint64_t)c->count * 4ull);
      ensure_dev_buf(blas_ptrs_buf, (uint64_t)c->count * 8ull);
      ensure_dev_buf(raw_inst_buf, (uint64_t)c->count * 64ull);
      struct { uint64_t src, dst, contrib_dst, blas_dst, raw_dst; uint32_t count, pointers, stride, pad; } p = {};
      void *cpu;
      inst_va = up_.alloc((uint64_t)c->count * kRtInstanceStride, 64, &cpu);
      p.src = c->instance_va;
      p.dst = inst_va;
      p.contrib_dst = contrib_buf ? contrib_buf.gpuAddress : 0ull;
      p.blas_dst = blas_ptrs_buf ? blas_ptrs_buf.gpuAddress : 0ull;
      p.raw_dst = raw_inst_buf ? raw_inst_buf.gpuAddress : 0ull;
      p.count = c->count;
      p.pointers = (c->flags & D3DMTL_AS_POINTERS) ? 1 : 0;
      p.stride = (uint32_t)kRtInstanceStride;
      void *pc;
      const uint64_t pbase = up_.alloc(sizeof(p), 16, &pc);
      memcpy(pc, &p, sizeof(p));
      [enc setComputePipelineState:queue_->rt_convert_instances];
      [queue_->aux_args setAddress:pbase atIndex:0];
      [enc setArgumentTable:queue_->aux_args];
      [enc dispatchThreads:MTLSizeMake(c->count, 1, 1) threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>(c->count, 64), 1, 1)];
      [enc setArgumentTable:queue_->args];
      cmp_.pso_dirty = true;
      note_cmp_stage(MTLStageDispatch);
      if (d->has_mtl4_rt)
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
    } else {
      std::vector<d3dmtl_rt_geom_desc> gvec(geoms, geoms + c->count);
      const RtDecodeLayout lay = rt_compute_decode_layout(false, c->count, gvec);
      geom_snap_bytes = lay.data_bytes;
      if (geom_snap_bytes > 0 && ensure_dev_buf(geom_snap_buf, geom_snap_bytes)) {
        auto copy_va = [&](uint64_t src_va, uint64_t dst_off, uint64_t sz) {
          if (!src_va || !sz) return;
          id<MTLBuffer> sb = nil;
          uint64_t so = 0;
          if (d->find_buffer(src_va, &sb, &so) && so + sz <= sb.length && dst_off + sz <= geom_snap_buf.length) {
            [enc copyFromBuffer:sb sourceOffset:so toBuffer:geom_snap_buf destinationOffset:dst_off size:sz];
            note_cmp_stage(MTLStageBlit);
          }
        };
        for (uint32_t i = 0; i < c->count; i++) {
          const auto &g = gvec[i];
          const auto &sp = lay.spans[i];
          if (g.type == 0) {
            copy_va(g.vertex_va, sp.v_off, sp.v_sz);
            copy_va(g.index_va, sp.i_off, sp.i_sz);
            copy_va(g.transform_va, sp.t_off, sp.t_sz);
          } else {
            copy_va(g.aabb_va, sp.a_off, sp.a_sz);
          }
        }
      }
    }
    id<MTLBuffer> cnt_buf = nil;
    uint64_t cnt_off = 0;
    if (!d->has_mtl4_rt && c->is_tlas) {
      void *cnt_cpu = nullptr;
      up_.alloc_in(4, 4, &cnt_cpu, &cnt_buf, &cnt_off);
      *(uint32_t *)cnt_cpu = c->count;
    }
    std::vector<d3dmtl_rt_geom_desc> build_geoms;
    const d3dmtl_rt_geom_desc *eff_geoms = geoms;
    if (!c->is_tlas && c->count) {
      build_geoms.assign(geoms, geoms + c->count);
      bool unpacked_any = false;
      for (uint32_t i = 0; i < c->count; i++) {
        auto &g = build_geoms[i];
        if (g.type == 0 && g.vertex_count) {
          const uint64_t eb = rt_vertex_format_bytes(g.vertex_format);
          const uint64_t dst_st = (eb + 3ull) & ~3ull;
          if (g.vertex_stride < dst_st || (g.vertex_stride & 3ull) != 0) {
            id<MTLComputePipelineState> upso = ensure_rt_unpack_pso(d->mtl, d->as_lock, d->rt_unpack_pso);
            if (upso && g.vertex_va) {
              void *tmp = nullptr;
              const uint64_t uva = up_.alloc((uint64_t)g.vertex_count * dst_st, 16, &tmp);
              struct { uint64_t src, dst; uint32_t count, src_stride, dst_stride, elem_bytes; } up = {
                  g.vertex_va, uva, g.vertex_count, (uint32_t)g.vertex_stride, (uint32_t)dst_st, (uint32_t)eb};
              void *pc = nullptr;
              uint64_t pva = up_.alloc(sizeof(up), 16, &pc);
              memcpy(pc, &up, sizeof(up));
              [enc setComputePipelineState:upso];
              [queue_->aux_args setAddress:pva atIndex:0];
              [enc setArgumentTable:queue_->aux_args];
              [enc dispatchThreads:MTLSizeMake(g.vertex_count, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>(g.vertex_count, 64), 1, 1)];
              g.vertex_va = uva;
              g.vertex_stride = dst_st;
              unpacked_any = true;
            }
          }
        } else if (g.type == 1 && g.aabb_count) {
          if (g.aabb_stride < 24ull || (g.aabb_stride & 3ull) != 0) {
            id<MTLComputePipelineState> upso = ensure_rt_unpack_pso(d->mtl, d->as_lock, d->rt_unpack_pso);
            if (upso && g.aabb_va) {
              void *tmp = nullptr;
              const uint64_t uva = up_.alloc((uint64_t)g.aabb_count * 24ull, 16, &tmp);
              struct { uint64_t src, dst; uint32_t count, src_stride, dst_stride, elem_bytes; } up = {
                  g.aabb_va, uva, (uint32_t)g.aabb_count, (uint32_t)g.aabb_stride, 24u, 24u};
              void *pc = nullptr;
              uint64_t pva = up_.alloc(sizeof(up), 16, &pc);
              memcpy(pc, &up, sizeof(up));
              [enc setComputePipelineState:upso];
              [queue_->aux_args setAddress:pva atIndex:0];
              [enc setArgumentTable:queue_->aux_args];
              [enc dispatchThreads:MTLSizeMake((uint32_t)g.aabb_count, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>((uint32_t)g.aabb_count, 64), 1, 1)];
              g.aabb_va = uva;
              g.aabb_stride = 24ull;
              unpacked_any = true;
            }
          }
        }
      }
      if (unpacked_any) {
        [enc setArgumentTable:queue_->args];
        cmp_.pso_dirty = true;
        note_cmp_stage(MTLStageDispatch);
        if (d->has_mtl4_rt)
          [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
      }
      eff_geoms = build_geoms.data();
    }
    MTLAccelerationStructureDescriptor *desc = d->has_mtl4_rt
        ? (MTLAccelerationStructureDescriptor *)make_as_descriptor(c->is_tlas, c->build_flags, c->count, eff_geoms, inst_va, false)
        : make_m3_as_descriptor(d, c->is_tlas, c->build_flags, c->count, eff_geoms, inst_va, cnt_buf, cnt_off, false);
    const MTLAccelerationStructureSizes sz = [d->mtl accelerationStructureSizesWithDescriptor:desc];
    if (!sz.accelerationStructureSize) return;
    id<MTLAccelerationStructure> src_as = (c->flags & D3DMTL_AS_UPDATE) ? as_find(d, c->src_va ? c->src_va : c->dst_va) : nil;
    id<MTLAccelerationStructure> dst_as = as_find(d, c->dst_va);
    if (!dst_as || dst_as.size < sz.accelerationStructureSize) {
      id<MTLAccelerationStructure> made = [d->mtl newAccelerationStructureWithSize:sz.accelerationStructureSize];
      if (!made) { BERR("acceleration structure of %lu bytes: out of memory", (unsigned long)sz.accelerationStructureSize); return; }
      d->add(made);
      id<MTLAccelerationStructure> old = nil;
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        auto it = d->as_by_va.find(c->dst_va);
        if (it != d->as_by_va.end()) old = it->second;
        d->as_by_va[c->dst_va] = made;
      }
      if (old) as_bury(d, old);
      if (src_as == old) src_as = nil;
      dst_as = made;
    }
    {
      std::lock_guard<std::mutex> g(d->as_lock);
      auto &meta = d->as_meta_by_va[c->dst_va];
      meta.is_tlas = c->is_tlas != 0;
      meta.desc_count = c->count;
      meta.tlas_count = c->is_tlas ? c->count : 0u;
      meta.tlas_inst_va = c->is_tlas ? c->instance_va : 0ull;
      if (!c->is_tlas) meta.blas_geoms.assign(geoms, geoms + c->count);
      else meta.blas_geoms.clear();
      meta.contrib_buf = c->is_tlas ? contrib_buf : nil;
      meta.blas_ptrs_buf = c->is_tlas ? blas_ptrs_buf : nil;
      meta.raw_inst_buf = c->is_tlas ? raw_inst_buf : nil;
      meta.geom_snap_buf = !c->is_tlas ? geom_snap_buf : nil;
      meta.geom_snap_bytes = !c->is_tlas ? geom_snap_bytes : 0ull;
    }
    const uint64_t contrib_va = (c->is_tlas && contrib_buf) ? contrib_buf.gpuAddress : 0ull;
    const bool refit = src_as != nil && (c->build_flags & 1u);
    const uint64_t need = refit ? sz.refitScratchBufferSize : sz.buildScratchBufferSize;
    if (d->has_mtl4_rt) {
      MTL4BufferRange scratch = MTL4BufferRangeMake(0, 0);
      if (need) {
        uint64_t sva = c->scratch_va;
        if (!sva) { void *tmp; sva = up_.alloc(need, 256, &tmp); }
        scratch = MTL4BufferRangeMake(sva, need);
      }
      MTL4AccelerationStructureDescriptor *m4d = (MTL4AccelerationStructureDescriptor *)desc;
      if (refit) [enc refitAccelerationStructure:src_as descriptor:m4d destination:(src_as == dst_as ? nil : dst_as) scratchBuffer:scratch];
      else [enc buildAccelerationStructure:dst_as descriptor:m4d scratchBuffer:scratch];
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
      rt_barrier(enc);
    } else {
      id<MTLBuffer> sbuf = nil;
      uint64_t soff = 0;
      if (need) {
        if (!c->scratch_va || !d->find_buffer(c->scratch_va, &sbuf, &soff)) {
          void *tmp = nullptr;
          up_.alloc_in(need, 256, &tmp, &sbuf, &soff);
        }
      }
      run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
        if (refit) [ae refitAccelerationStructure:src_as descriptor:desc destination:(src_as == dst_as ? nil : dst_as)
                                    scratchBuffer:sbuf scratchBufferOffset:soff];
        else [ae buildAccelerationStructure:dst_as descriptor:desc scratchBuffer:sbuf scratchBufferOffset:soff];
      });
      id<MTL4ComputeCommandEncoder> enc2 = compute();
      rt_header(enc2, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
      rt_barrier(enc2);
    }
  }

  void copy_as(const d3dmtl_cmd_copy_as *c) {
    Device *d = queue_->device;
    if (!c->src_va || !c->dst_va) return;
    if (c->mode == 2) {
      id<MTLAccelerationStructure> src_as = as_find(d, c->src_va);
      id<MTLBuffer> dst_buf = nil;
      uint64_t dst_off = 0;
      if (!src_as || !d->find_buffer(c->dst_va, &dst_buf, &dst_off)) return;
      RtAsMeta meta;
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        auto mit = d->as_meta_by_va.find(c->src_va);
        if (mit != d->as_meta_by_va.end()) meta = mit->second;
      }
      flush_clears();
      sum_->dispatches++;
      const RtDecodeLayout lay = rt_compute_decode_layout(meta.is_tlas, meta.desc_count, meta.blas_geoms);
      const uint64_t up_sz = meta.is_tlas ? 8ull : lay.header_and_descs_bytes;
      void *hcpu = nullptr;
      id<MTLBuffer> hbuf = nil;
      uint64_t hoff = 0;
      up_.alloc_in(up_sz, 16, &hcpu, &hbuf, &hoff);
      memset(hcpu, 0, (size_t)up_sz);
      uint32_t hdr[2] = {meta.is_tlas ? 0u : 1u, meta.is_tlas ? meta.desc_count : (uint32_t)meta.blas_geoms.size()};
      memcpy(hcpu, hdr, 8);
      if (!meta.is_tlas) {
        auto *out = static_cast<uint8_t *>(hcpu) + 8;
        for (size_t i = 0; i < meta.blas_geoms.size(); i++) {
          const auto &g = meta.blas_geoms[i];
          const auto &sp = lay.spans[i];
          uint8_t *p = out + i * 56;
          memcpy(p + 0, &g.type, 4);
          memcpy(p + 4, &g.flags, 4);
          if (g.type == 0) {
            const uint64_t t_va = sp.t_sz ? (c->dst_va + lay.data_base + sp.t_off) : 0ull;
            const uint64_t i_va = sp.i_sz ? (c->dst_va + lay.data_base + sp.i_off) : 0ull;
            const uint64_t v_va = sp.v_sz ? (c->dst_va + lay.data_base + sp.v_off) : 0ull;
            memcpy(p + 8, &t_va, 8);
            memcpy(p + 16, &g.index_format, 4);
            memcpy(p + 20, &g.vertex_format, 4);
            memcpy(p + 24, &g.index_count, 4);
            memcpy(p + 28, &g.vertex_count, 4);
            memcpy(p + 32, &i_va, 8);
            memcpy(p + 40, &v_va, 8);
            memcpy(p + 48, &sp.v_stride, 8);
          } else {
            const uint64_t a_va = sp.a_sz ? (c->dst_va + lay.data_base + sp.a_off) : 0ull;
            const uint64_t acnt = g.aabb_count;
            memcpy(p + 8, &acnt, 8);
            memcpy(p + 16, &a_va, 8);
            memcpy(p + 24, &sp.a_stride, 8);
          }
        }
      }
      id<MTL4ComputeCommandEncoder> enc = compute();
      const uint64_t avail = dst_off < dst_buf.length ? std::min<uint64_t>(up_sz, dst_buf.length - dst_off) : 0;
      if (avail >= 8) {
        [enc copyFromBuffer:hbuf sourceOffset:hoff toBuffer:dst_buf destinationOffset:dst_off size:avail];
        note_cmp_stage(MTLStageBlit);
      }
      if (meta.is_tlas && meta.desc_count && meta.raw_inst_buf) {
        const uint64_t isz = (uint64_t)meta.desc_count * 64ull;
        if (isz <= meta.raw_inst_buf.length && dst_off + 8ull + isz <= dst_buf.length) {
          [enc copyFromBuffer:meta.raw_inst_buf sourceOffset:0 toBuffer:dst_buf destinationOffset:dst_off + 8ull size:isz];
          note_cmp_stage(MTLStageBlit);
        }
      } else if (!meta.is_tlas && meta.geom_snap_buf && lay.data_bytes > 0) {
        if (lay.data_bytes <= meta.geom_snap_buf.length && dst_off + lay.data_base + lay.data_bytes <= dst_buf.length) {
          [enc copyFromBuffer:meta.geom_snap_buf sourceOffset:0 toBuffer:dst_buf destinationOffset:dst_off + lay.data_base size:lay.data_bytes];
          note_cmp_stage(MTLStageBlit);
        }
      }
      rt_barrier(enc);
      return;
    }
    if (c->mode == 3) {
      id<MTLAccelerationStructure> src_as = as_find(d, c->src_va);
      id<MTLBuffer> dst_buf = nil;
      uint64_t dst_off = 0;
      if (!src_as || !d->find_buffer(c->dst_va, &dst_buf, &dst_off)) return;
      flush_clears();
      sum_->dispatches++;
      id<MTLAccelerationStructure> snap = [d->mtl newAccelerationStructureWithSize:src_as.size];
      if (!snap) return;
      d->add(snap);
      RtAsMeta meta;
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        auto mit = d->as_meta_by_va.find(c->src_va);
        if (mit != d->as_meta_by_va.end()) meta = mit->second;
      }
      if (meta.desc_count > 0) {
        if (d->has_mtl4_rt) {
          id<MTL4ComputeCommandEncoder> enc = compute();
          [enc copyAccelerationStructure:src_as toAccelerationStructure:snap];
          rt_barrier(enc);
        } else {
          run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
            [ae copyAccelerationStructure:src_as toAccelerationStructure:snap];
          });
        }
      }
      const uint32_t blas_cnt = meta.is_tlas ? meta.tlas_count : 0u;
      const uint64_t ser_sz = rt_compute_serialized_size(meta.is_tlas, meta.desc_count, meta.blas_geoms);
      struct SerHdr {
        uint8_t guid[16];
        uint8_t ver[16];
        uint64_t ser_bytes;
        uint64_t deser_bytes;
        uint64_t num_blas;
      };
      static_assert(sizeof(SerHdr) == 56);
      static constexpr uint8_t kGuid[16] = {0x31, 0x44, 0x33, 0x44, 0x4d, 0x32, 0x4c, 0x54,
                                            'D', 'X', 'R', 'S', 'E', 'R', '0', '1'};
      static constexpr uint8_t kVer[16] = {'D', '3', 'D', '1', '2', 'M', 'T', 'L', '_', 'A', 'S', '_', 'V', '0', '0', '1'};
      void *hcpu = nullptr;
      id<MTLBuffer> hbuf = nil;
      uint64_t hoff = 0;
      up_.alloc_in(56, 16, &hcpu, &hbuf, &hoff);
      memset(hcpu, 0, 56);
      auto *hdr = static_cast<SerHdr *>(hcpu);
      memcpy(hdr->guid, kGuid, 16);
      memcpy(hdr->ver, kVer, 16);
      hdr->ser_bytes = ser_sz;
      hdr->deser_bytes = std::max<uint64_t>(src_as.size, 256ull);
      hdr->num_blas = blas_cnt;
      id<MTL4ComputeCommandEncoder> enc = compute();
      const uint64_t avail = dst_off < dst_buf.length ? std::min<uint64_t>(ser_sz, dst_buf.length - dst_off) : 0;
      if (avail >= 56) {
        [enc copyFromBuffer:hbuf sourceOffset:hoff toBuffer:dst_buf destinationOffset:dst_off size:56];
        note_cmp_stage(MTLStageBlit);
      }
      uint64_t written_end = 56ull;
      if (meta.is_tlas) {
        if (blas_cnt && meta.blas_ptrs_buf && (uint64_t)blas_cnt * 8ull <= meta.blas_ptrs_buf.length &&
            dst_off + 56ull + (uint64_t)blas_cnt * 8ull <= dst_buf.length) {
          [enc copyFromBuffer:meta.blas_ptrs_buf sourceOffset:0 toBuffer:dst_buf destinationOffset:dst_off + 56ull
                         size:(uint64_t)blas_cnt * 8ull];
          note_cmp_stage(MTLStageBlit);
        }
        const uint64_t isz = (uint64_t)meta.desc_count * 64ull;
        const uint64_t pay_off = 56ull + (uint64_t)blas_cnt * 8ull;
        written_end = pay_off;
        if (isz && meta.raw_inst_buf && isz <= meta.raw_inst_buf.length && dst_off + pay_off + isz <= dst_buf.length) {
          [enc copyFromBuffer:meta.raw_inst_buf sourceOffset:0 toBuffer:dst_buf destinationOffset:dst_off + pay_off size:isz];
          note_cmp_stage(MTLStageBlit);
          written_end = pay_off + isz;
        }
      } else if (meta.geom_snap_buf && meta.geom_snap_bytes > 0) {
        if (meta.geom_snap_bytes <= meta.geom_snap_buf.length && dst_off + 56ull + meta.geom_snap_bytes <= dst_buf.length) {
          [enc copyFromBuffer:meta.geom_snap_buf sourceOffset:0 toBuffer:dst_buf destinationOffset:dst_off + 56ull
                         size:meta.geom_snap_bytes];
          note_cmp_stage(MTLStageBlit);
          written_end = 56ull + meta.geom_snap_bytes;
        }
      }
      if (avail > written_end) {
        [enc fillBuffer:dst_buf range:NSMakeRange(dst_off + written_end, avail - written_end) value:0];
        note_cmp_stage(MTLStageBlit);
      }
      RtAsMeta ser_meta = meta;
      if (!meta.is_tlas && meta.geom_snap_buf && meta.geom_snap_bytes > 0) {
        id<MTLBuffer> copy_snap = [d->mtl newBufferWithLength:meta.geom_snap_buf.length
                                                      options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        if (copy_snap) {
          d->add(copy_snap);
          [enc copyFromBuffer:meta.geom_snap_buf sourceOffset:0 toBuffer:copy_snap destinationOffset:0 size:meta.geom_snap_bytes];
          note_cmp_stage(MTLStageBlit);
          ser_meta.geom_snap_buf = copy_snap;
        }
      } else if (meta.is_tlas) {
        auto dup_buf = [&](id<MTLBuffer> src_b) -> id<MTLBuffer> {
          if (!src_b) return nil;
          id<MTLBuffer> nb = [d->mtl newBufferWithLength:src_b.length
                                                 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
          if (nb) {
            d->add(nb);
            [enc copyFromBuffer:src_b sourceOffset:0 toBuffer:nb destinationOffset:0 size:src_b.length];
            note_cmp_stage(MTLStageBlit);
          }
          return nb;
        };
        ser_meta.contrib_buf = dup_buf(meta.contrib_buf);
        ser_meta.blas_ptrs_buf = dup_buf(meta.blas_ptrs_buf);
        ser_meta.raw_inst_buf = dup_buf(meta.raw_inst_buf);
      }
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        RtSerRecord rec{snap, ser_meta};
        d->ser_as_by_va[c->dst_va] = rec;
        if (d->ser_as_history.size() >= 64) d->ser_as_history.erase(d->ser_as_history.begin());
        d->ser_as_history.push_back(std::move(rec));
      }
      rt_barrier(enc);
      return;
    }
    if (c->mode == 4) {
      RtSerRecord rec;
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        auto vit = d->ser_as_by_va.find(c->src_va);
        if (vit != d->ser_as_by_va.end()) rec = vit->second;
      }
      id<MTLBuffer> sbuf = nil;
      uint64_t soff = 0;
      const bool have_sbuf = d->find_buffer(c->src_va, &sbuf, &soff) && sbuf.storageMode == MTLStorageModeShared &&
                             soff + 56 <= sbuf.length;
      if (!rec.snap && have_sbuf) {
        const auto *p = static_cast<const uint8_t *>(sbuf.contents) + soff;
        uint64_t ser_bytes = 0, nblas = 0;
        memcpy(&ser_bytes, p + 32, 8);
        memcpy(&nblas, p + 48, 8);
        std::lock_guard<std::mutex> g(d->as_lock);
        for (auto it = d->ser_as_history.rbegin(); it != d->ser_as_history.rend(); ++it) {
          if (it->meta.is_tlas != (nblas > 0)) continue;
          if (nblas > 0) {
            if (it->meta.tlas_count == nblas && it->meta.raw_inst_buf) {
              const uint64_t pay_off = 56ull + 8ull * nblas;
              const uint64_t isz = (uint64_t)nblas * 64ull;
              if (soff + pay_off + isz <= sbuf.length && isz <= it->meta.raw_inst_buf.length &&
                  memcmp(p + pay_off, it->meta.raw_inst_buf.contents, (size_t)isz) == 0) {
                rec = *it;
                break;
              }
            }
          } else if (it->meta.geom_snap_buf && it->meta.geom_snap_bytes > 0) {
            if (soff + 56ull + it->meta.geom_snap_bytes <= sbuf.length &&
                it->meta.geom_snap_bytes <= it->meta.geom_snap_buf.length &&
                memcmp(p + 56ull, it->meta.geom_snap_buf.contents, (size_t)it->meta.geom_snap_bytes) == 0) {
              rec = *it;
              break;
            }
          }
        }
        if (!rec.snap) {
          for (auto it = d->ser_as_history.rbegin(); it != d->ser_as_history.rend(); ++it) {
            if (it->meta.is_tlas == (nblas > 0) && (!nblas || it->meta.tlas_count == nblas)) {
              rec = *it;
              break;
            }
          }
        }
      }
      id<MTLAccelerationStructure> snap = rec.snap;
      if (!snap) return;
      flush_clears();
      sum_->dispatches++;
      if (rec.meta.is_tlas && have_sbuf && rec.meta.tlas_count > 0) {
        const auto *p = static_cast<const uint8_t *>(sbuf.contents) + soff;
        const uint32_t cnt = rec.meta.tlas_count;
        const uint64_t pay_off = 56ull + (uint64_t)cnt * 8ull;
        const uint64_t isz = (uint64_t)cnt * 64ull;
        if (soff + pay_off + isz <= sbuf.length) {
          id<MTLBuffer> patched_raw = [d->mtl newBufferWithLength:std::max<uint64_t>(256ull, rt_align16(isz))
                                                          options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
          id<MTLBuffer> new_contrib = [d->mtl newBufferWithLength:std::max<uint64_t>(256ull, rt_align16((uint64_t)cnt * 4ull))
                                                          options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
          id<MTLBuffer> new_bptrs = [d->mtl newBufferWithLength:std::max<uint64_t>(256ull, rt_align16((uint64_t)cnt * 8ull))
                                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
          if (patched_raw && new_contrib && new_bptrs) {
            d->add(patched_raw);
            d->add(new_contrib);
            d->add(new_bptrs);
            memcpy(patched_raw.contents, p + pay_off, (size_t)isz);
            for (uint32_t i = 0; i < cnt; i++) {
              uint64_t bptr = 0;
              memcpy(&bptr, p + 56ull + (uint64_t)i * 8ull, 8);
              memcpy(static_cast<uint8_t *>(patched_raw.contents) + (uint64_t)i * 64ull + 56ull, &bptr, 8);
            }
            id<MTL4ComputeCommandEncoder> enc = compute();
            struct { uint64_t src, dst, contrib_dst, blas_dst, raw_dst; uint32_t count, pointers, stride, pad; } cv = {};
            void *icpu = nullptr;
            uint64_t inst_va = up_.alloc((uint64_t)cnt * kRtInstanceStride, 64, &icpu);
            cv.src = patched_raw.gpuAddress;
            cv.dst = inst_va;
            cv.contrib_dst = new_contrib.gpuAddress;
            cv.blas_dst = new_bptrs.gpuAddress;
            cv.raw_dst = 0ull;
            cv.count = cnt;
            cv.pointers = 0;
            cv.stride = (uint32_t)kRtInstanceStride;
            void *pc = nullptr;
            uint64_t pbase = up_.alloc(sizeof(cv), 16, &pc);
            memcpy(pc, &cv, sizeof(cv));
            [enc setComputePipelineState:queue_->rt_convert_instances];
            [queue_->aux_args setAddress:pbase atIndex:0];
            [enc setArgumentTable:queue_->aux_args];
            [enc dispatchThreads:MTLSizeMake(cnt, 1, 1) threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>(cnt, 64), 1, 1)];
            [enc setArgumentTable:queue_->args];
            cmp_.pso_dirty = true;
            note_cmp_stage(MTLStageDispatch);
            if (d->has_mtl4_rt)
              [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
            id<MTLBuffer> cnt_buf = nil;
            uint64_t cnt_off = 0;
            if (!d->has_mtl4_rt) {
              void *cnt_cpu = nullptr;
              up_.alloc_in(4, 4, &cnt_cpu, &cnt_buf, &cnt_off);
              *(uint32_t *)cnt_cpu = cnt;
            }
            MTLAccelerationStructureDescriptor *tdesc = d->has_mtl4_rt
                ? (MTLAccelerationStructureDescriptor *)make_as_descriptor(true, 0, cnt, nullptr, inst_va, false)
                : make_m3_as_descriptor(d, true, 0, cnt, nullptr, inst_va, cnt_buf, cnt_off, false);
            const MTLAccelerationStructureSizes tsz = [d->mtl accelerationStructureSizesWithDescriptor:tdesc];
            id<MTLAccelerationStructure> dst_as = as_find(d, c->dst_va);
            const NSUInteger want_sz = std::max<NSUInteger>(snap.size, tsz.accelerationStructureSize);
            if (!dst_as || dst_as.size < want_sz) {
              id<MTLAccelerationStructure> made = [d->mtl newAccelerationStructureWithSize:want_sz];
              if (!made) return;
              d->add(made);
              id<MTLAccelerationStructure> old = nil;
              {
                std::lock_guard<std::mutex> g(d->as_lock);
                auto it = d->as_by_va.find(c->dst_va);
                if (it != d->as_by_va.end()) old = it->second;
                d->as_by_va[c->dst_va] = made;
              }
              if (old) as_bury(d, old);
              dst_as = made;
            }
            RtAsMeta dm = rec.meta;
            dm.contrib_buf = new_contrib;
            dm.blas_ptrs_buf = new_bptrs;
            dm.raw_inst_buf = patched_raw;
            std::vector<uint64_t> blas_vas(cnt, 0);
            bool missing_blas = false;
            for (uint32_t i = 0; i < cnt; i++) {
              memcpy(&blas_vas[i], p + 56ull + (uint64_t)i * 8ull, 8);
              if (blas_vas[i] && !as_find(d, blas_vas[i])) missing_blas = true;
            }
            {
              std::lock_guard<std::mutex> g(d->as_lock);
              d->as_meta_by_va[c->dst_va] = dm;
              if (missing_blas) {
                d->pending_deser_tlas.push_back(
                    {c->dst_va, dst_as, patched_raw, new_contrib, new_bptrs, cnt, std::move(blas_vas)});
              }
            }
            if (d->has_mtl4_rt) {
              void *stmp = nullptr;
              uint64_t sva = tsz.buildScratchBufferSize ? up_.alloc(tsz.buildScratchBufferSize, 256, &stmp) : 0ull;
              [enc buildAccelerationStructure:dst_as descriptor:(MTL4AccelerationStructureDescriptor *)tdesc
                                scratchBuffer:MTL4BufferRangeMake(sva, tsz.buildScratchBufferSize)];
              rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, new_contrib.gpuAddress);
              rt_barrier(enc);
            } else {
              id<MTLBuffer> sbuf2 = nil;
              uint64_t soff2 = 0;
              if (tsz.buildScratchBufferSize) {
                void *stmp = nullptr;
                up_.alloc_in(tsz.buildScratchBufferSize, 256, &stmp, &sbuf2, &soff2);
              }
              run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
                [ae buildAccelerationStructure:dst_as descriptor:tdesc scratchBuffer:sbuf2 scratchBufferOffset:soff2];
              });
              id<MTL4ComputeCommandEncoder> enc2 = compute();
              rt_header(enc2, c->dst_va, dst_as.gpuResourceID._impl, 2, new_contrib.gpuAddress);
              rt_barrier(enc2);
            }
            return;
          }
        }
      }
      id<MTLAccelerationStructure> dst_as = as_find(d, c->dst_va);
      if (!dst_as || dst_as.size < snap.size) {
        id<MTLAccelerationStructure> made = [d->mtl newAccelerationStructureWithSize:snap.size];
        if (!made) return;
        d->add(made);
        id<MTLAccelerationStructure> old = nil;
        {
          std::lock_guard<std::mutex> g(d->as_lock);
          auto it = d->as_by_va.find(c->dst_va);
          if (it != d->as_by_va.end()) old = it->second;
          d->as_by_va[c->dst_va] = made;
        }
        if (old) as_bury(d, old);
        dst_as = made;
      }
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        d->as_meta_by_va[c->dst_va] = rec.meta;
      }
      if (rec.meta.desc_count == 0) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        rt_header(enc, c->dst_va, 0, 2, 0);
        rt_barrier(enc);
        return;
      }
      const uint64_t contrib_va = (rec.meta.is_tlas && rec.meta.contrib_buf) ? rec.meta.contrib_buf.gpuAddress : 0ull;
      if (d->has_mtl4_rt) {
        id<MTL4ComputeCommandEncoder> enc = compute();
        [enc copyAccelerationStructure:snap toAccelerationStructure:dst_as];
        rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
        rt_barrier(enc);
      } else {
        run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
          [ae copyAccelerationStructure:snap toAccelerationStructure:dst_as];
        });
        id<MTL4ComputeCommandEncoder> enc = compute();
        rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
        rt_barrier(enc);
      }
      if (!rec.meta.is_tlas) {
        std::vector<RtPendingDeserTlas> ready;
        {
          std::lock_guard<std::mutex> g(d->as_lock);
          auto it = d->pending_deser_tlas.begin();
          while (it != d->pending_deser_tlas.end()) {
            bool all_ok = true;
            for (uint64_t bv : it->blas_vas) {
              if (bv && d->as_by_va.find(bv) == d->as_by_va.end()) { all_ok = false; break; }
            }
            if (all_ok) {
              ready.push_back(std::move(*it));
              it = d->pending_deser_tlas.erase(it);
            } else {
              ++it;
            }
          }
        }
        for (const auto &pt : ready) {
          id<MTL4ComputeCommandEncoder> enc3 = compute();
          struct { uint64_t src, dst, contrib_dst, blas_dst, raw_dst; uint32_t count, pointers, stride, pad; } cv = {};
          void *icpu = nullptr;
          uint64_t inst_va = up_.alloc((uint64_t)pt.count * kRtInstanceStride, 64, &icpu);
          cv.src = pt.patched_raw.gpuAddress;
          cv.dst = inst_va;
          cv.contrib_dst = pt.contrib_buf.gpuAddress;
          cv.blas_dst = pt.blas_ptrs_buf.gpuAddress;
          cv.raw_dst = 0ull;
          cv.count = pt.count;
          cv.pointers = 0;
          cv.stride = (uint32_t)kRtInstanceStride;
          void *pc = nullptr;
          uint64_t pbase = up_.alloc(sizeof(cv), 16, &pc);
          memcpy(pc, &cv, sizeof(cv));
          [enc3 setComputePipelineState:queue_->rt_convert_instances];
          [queue_->aux_args setAddress:pbase atIndex:0];
          [enc3 setArgumentTable:queue_->aux_args];
          [enc3 dispatchThreads:MTLSizeMake(pt.count, 1, 1) threadsPerThreadgroup:MTLSizeMake(std::min<uint32_t>(pt.count, 64), 1, 1)];
          [enc3 setArgumentTable:queue_->args];
          cmp_.pso_dirty = true;
          note_cmp_stage(MTLStageDispatch);
          if (d->has_mtl4_rt)
            [enc3 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
          id<MTLBuffer> cnt_buf = nil;
          uint64_t cnt_off = 0;
          if (!d->has_mtl4_rt) {
            void *cnt_cpu = nullptr;
            up_.alloc_in(4, 4, &cnt_cpu, &cnt_buf, &cnt_off);
            *(uint32_t *)cnt_cpu = pt.count;
          }
          MTLAccelerationStructureDescriptor *tdesc = d->has_mtl4_rt
              ? (MTLAccelerationStructureDescriptor *)make_as_descriptor(true, 0, pt.count, nullptr, inst_va, false)
              : make_m3_as_descriptor(d, true, 0, pt.count, nullptr, inst_va, cnt_buf, cnt_off, false);
          const MTLAccelerationStructureSizes tsz = [d->mtl accelerationStructureSizesWithDescriptor:tdesc];
          if (d->has_mtl4_rt) {
            void *stmp = nullptr;
            uint64_t sva = tsz.buildScratchBufferSize ? up_.alloc(tsz.buildScratchBufferSize, 256, &stmp) : 0ull;
            [enc3 buildAccelerationStructure:pt.dst_as descriptor:(MTL4AccelerationStructureDescriptor *)tdesc
                               scratchBuffer:MTL4BufferRangeMake(sva, tsz.buildScratchBufferSize)];
            rt_header(enc3, pt.dst_va, pt.dst_as.gpuResourceID._impl, 2, pt.contrib_buf.gpuAddress);
            rt_barrier(enc3);
          } else {
            id<MTLBuffer> sbuf2 = nil;
            uint64_t soff2 = 0;
            if (tsz.buildScratchBufferSize) {
              void *stmp = nullptr;
              up_.alloc_in(tsz.buildScratchBufferSize, 256, &stmp, &sbuf2, &soff2);
            }
            run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
              [ae buildAccelerationStructure:pt.dst_as descriptor:tdesc scratchBuffer:sbuf2 scratchBufferOffset:soff2];
            });
            id<MTL4ComputeCommandEncoder> enc4 = compute();
            rt_header(enc4, pt.dst_va, pt.dst_as.gpuResourceID._impl, 2, pt.contrib_buf.gpuAddress);
            rt_barrier(enc4);
          }
        }
      }
      return;
    }
    id<MTLAccelerationStructure> src_as = as_find(d, c->src_va);
    if (!src_as || !c->dst_va) return;
    flush_clears();
    sum_->dispatches++;
    id<MTLAccelerationStructure> dst_as = as_find(d, c->dst_va);
    if (src_as == dst_as) return;
    if (!dst_as || dst_as.size < src_as.size) {
      id<MTLAccelerationStructure> made = [d->mtl newAccelerationStructureWithSize:src_as.size];
      if (!made) return;
      d->add(made);
      id<MTLAccelerationStructure> old = nil;
      {
        std::lock_guard<std::mutex> g(d->as_lock);
        auto it = d->as_by_va.find(c->dst_va);
        if (it != d->as_by_va.end()) old = it->second;
        d->as_by_va[c->dst_va] = made;
      }
      if (old) as_bury(d, old);
      dst_as = made;
    }
    RtAsMeta meta;
    {
      std::lock_guard<std::mutex> g(d->as_lock);
      auto mit = d->as_meta_by_va.find(c->src_va);
      if (mit != d->as_meta_by_va.end()) {
        meta = mit->second;
        d->as_meta_by_va[c->dst_va] = meta;
      }
    }
    const uint64_t contrib_va = (meta.is_tlas && meta.contrib_buf) ? meta.contrib_buf.gpuAddress : 0ull;
    if (d->has_mtl4_rt) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      if (c->mode == 1) [enc copyAndCompactAccelerationStructure:src_as toAccelerationStructure:dst_as];
      else [enc copyAccelerationStructure:src_as toAccelerationStructure:dst_as];
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
      rt_barrier(enc);
    } else {
      run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
        if (c->mode == 1) [ae copyAndCompactAccelerationStructure:src_as toAccelerationStructure:dst_as];
        else [ae copyAccelerationStructure:src_as toAccelerationStructure:dst_as];
      });
      id<MTL4ComputeCommandEncoder> enc = compute();
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2, contrib_va);
      rt_barrier(enc);
    }
  }

  void emit_as_postbuild(const d3dmtl_cmd_emit_as_postbuild *c) {
    Device *d = queue_->device;
    if (!d->mtl.supportsRaytracing || !c->count) return;
    const uint64_t *srcs = reinterpret_cast<const uint64_t *>(c + 1);
    flush_clears();
    sum_->dispatches++;
    if (c->info_type == 1) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        if (!as) continue;
        RtAsMeta meta;
        {
          std::lock_guard<std::mutex> g(d->as_lock);
          auto mit = d->as_meta_by_va.find(srcs[i]);
          if (mit != d->as_meta_by_va.end()) meta = mit->second;
        }
        const RtDecodeLayout lay = rt_compute_decode_layout(meta.is_tlas, meta.desc_count, meta.blas_geoms);
        rt_header(enc, c->dst_va + (uint64_t)i * 8ull, lay.total_bytes, 1);
      }
      rt_barrier(enc);
      return;
    }
    if (c->info_type == 2) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        if (!as) continue;
        RtAsMeta meta;
        {
          std::lock_guard<std::mutex> g(d->as_lock);
          auto mit = d->as_meta_by_va.find(srcs[i]);
          if (mit != d->as_meta_by_va.end()) meta = mit->second;
        }
        const uint32_t blas_cnt = meta.is_tlas ? meta.tlas_count : 0u;
        const uint64_t ser_sz = rt_compute_serialized_size(meta.is_tlas, meta.desc_count, meta.blas_geoms);
        const uint64_t dst = c->dst_va + (uint64_t)i * 16ull;
        rt_header(enc, dst, ser_sz, 1);
        rt_header(enc, dst + 8ull, blas_cnt, 1);
      }
      rt_barrier(enc);
      return;
    }
    if (d->has_mtl4_rt) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        if (!as) continue;
        if (c->info_type == 0)
          [enc writeCompactedAccelerationStructureSize:as toBuffer:MTL4BufferRangeMake(c->dst_va + (uint64_t)i * 8, 8)];
        else if (c->info_type == 3)
          rt_header(enc, c->dst_va + (uint64_t)i * 8, as.size, 1);
      }
      rt_barrier(enc);
    } else if (c->info_type == 0) {
      struct Item { id<MTLAccelerationStructure> as; id<MTLBuffer> buf; uint64_t off; };
      std::vector<Item> items;
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        id<MTLBuffer> buf = nil;
        uint64_t off = 0;
        if (as && d->find_buffer(c->dst_va + (uint64_t)i * 8, &buf, &off)) items.push_back({as, buf, off});
      }
      if (!items.empty()) {
        run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
          for (const auto &it : items)
            [ae writeCompactedAccelerationStructureSize:it.as toBuffer:it.buf offset:it.off sizeDataType:MTLDataTypeULong];
        });
      }
    } else if (c->info_type == 3) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        if (as) rt_header(enc, c->dst_va + (uint64_t)i * 8, as.size, 1);
      }
      rt_barrier(enc);
    }
  }

  void metalfx_denoise(const d3dmtl_cmd_metalfx_denoise *c) {
    if (!metalfx_encode_denoise(queue_->device, queue_, cb_, c,
                                ^(id<MTLFence> fence) { metalfx_signal_fence(fence, false); }))
      return;
    sum_->encoders++;
    pending_after_ = pending_before_ = MTLStageAll;
    pending_vis_ = MTL4VisibilityOptionDevice;
    must_barrier_ = true;
  }

  void apply_pending_barrier(id<MTL4CommandEncoder> enc) {
    const bool render = [enc conformsToProtocol:@protocol(MTL4RenderCommandEncoder)];
    const bool prev_render = last_render_;
    const bool had_app_barrier = app_barrier_;
    {
      int why = !encoders_ ? 0 : app_barrier_ ? 1 : 2 + (last_render_ ? 0 : 2) + (render ? 0 : 1);
      g_enc_start[why]++;
      app_barrier_ = false;
      last_render_ = render;
    }
    const MTLStages asked_before = pending_before_;
    const bool frag_only = !(asked_before & ~(MTLStages)(MTLStageFragment | MTLStageTile));
    const bool was_vs_owed = std::exchange(late_vs_owed_, false);
    const bool late = std::exchange(late_ready_, false) && late_vertex_ && render && (frag_only || late_force_);
    late_pass_ = late;
    pass_from_late_ = late;
    late_vs_synced_ = !late;
    late_vs_barrier_ = late && ((!frag_only && late_force_ != 2) || was_vs_owed);
    if (!render && (was_vs_owed || pending_vs_trans_ || ((asked_before & (MTLStageVertex | MTLStageObject | MTLStageMesh)) != 0)))
      late_vs_owed_ = true;

    const MTLStages kRender = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile;
    const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
    const MTLStages kAll = kRender | kComp;
    const bool sparse = queue_->sparse_dirty.exchange(false, std::memory_order_acquire);
    const bool prev_fenced_skip = (encoders_ == 0) && stage_barriers_ && !sync_all() && !must_barrier_ && !sparse && !late &&
                                  !(pending_vis_ & MTL4VisibilityOptionResourceAlias) &&
                                  (render ? list_synced_render_ : list_synced_compute_);
    const bool need_full = !stage_barriers_ || encoders_ == 0 || must_barrier_ || sparse ||
                           (render ? !list_synced_render_ : !list_synced_compute_);
    encoders_++;
    sum_->encoders++;

    if (prev_fenced_skip) {
      unsynced_render_ = render;
      unsynced_compute_ = !render;
      cmp_synced_queue_ = true;
      list_synced_render_ = true;
      list_synced_compute_ = true;
      pending_after_ = 0;
      pending_before_ = 0;
      pending_vs_trans_ = false;
      pending_vis_ = MTL4VisibilityOptionNone;
      return;
    }

    if (!need_full && !late) {
      if (!had_app_barrier && !pending_after_ && render != prev_render) {

        const MTLStages dom = render ? kRender : kComp;
        sum_->barriers++;
        g_stage_bar_overlap++;
        [enc barrierAfterQueueStages:dom beforeStages:dom visibilityOptions:MTL4VisibilityOptionDevice];
        if (render) {
          unsynced_render_ = true;
        } else {
          unsynced_compute_ = true;
          cmp_synced_queue_ = false;
        }
        return;
      }
      const bool allow_frag_overlap = frag_only || (frag_only_fix_ && !pending_vs_trans_);
      if (render && !prev_render && !unsynced_render_ && !was_vs_owed && pending_after_ && asked_before && allow_frag_overlap) {

        const MTL4VisibilityOptions vis = pending_vis_ | MTL4VisibilityOptionDevice;
        sum_->barriers++;
        g_stage_bar_frag++;
        g_q_bar_frag++;
        if (!frag_only) g_frag_uav_overlap++;
        [enc barrierAfterQueueStages:kAll beforeStages:MTLStageFragment | MTLStageTile visibilityOptions:vis];
        pending_after_ = 0;
        pending_before_ = 0;
        pending_vs_trans_ = false;
        pending_vis_ = MTL4VisibilityOptionNone;
        late_pass_ = true;
        pass_from_late_ = false;
        late_vs_synced_ = false;
        late_vs_barrier_ = !frag_only;
        unsynced_render_ = true;
        return;
      }
      if (fine_barriers_ && had_app_barrier && pending_after_ && asked_before) {

        const MTL4VisibilityOptions vis = pending_vis_ | MTL4VisibilityOptionDevice;
        if (!render) {
          MTLStages q_after = kAll;
          if (prev_render) {
            if (!unsynced_compute_ || !(pending_after_ & kComp)) {
              const MTLStages vs_geom = MTLStageVertex | MTLStageObject | MTLStageMesh;
              q_after = (pending_after_ & vs_geom) ? kRender : (MTLStageFragment | MTLStageTile);
            }
          } else {
            if (!unsynced_render_ || !(pending_after_ & kRender)) q_after = kComp;
          }
          sum_->barriers++;
          if (q_after == kAll) g_q_bar_all++;
          else g_q_bar_scoped++;
          [enc barrierAfterQueueStages:q_after beforeStages:kComp visibilityOptions:vis];
          if (q_after & kRender) unsynced_render_ = false;
          unsynced_compute_ = true;
          cmp_synced_queue_ = true;
          list_synced_compute_ = true;
        } else {
          MTLStages q_after = kAll;
          if (!prev_render) {
            if (!unsynced_render_ || !(pending_after_ & kRender)) q_after = kComp;
          } else {
            if (!unsynced_compute_ || !(pending_after_ & kComp)) q_after = kRender;
          }
          sum_->barriers++;
          if (q_after == kAll) g_q_bar_all++;
          else g_q_bar_scoped++;
          [enc barrierAfterQueueStages:q_after beforeStages:kRender visibilityOptions:vis];
          if (q_after & kComp) unsynced_compute_ = false;
          unsynced_render_ = true;
          list_synced_render_ = true;
        }
        pending_after_ = 0;
        pending_before_ = 0;
        pending_vs_trans_ = false;
        pending_vis_ = MTL4VisibilityOptionNone;
        return;
      }
    }

    {
      pending_after_ |= kAll;
      pending_before_ |= kAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      if (sparse) {
        pending_after_ |= MTLStageResourceState;
        pending_vis_ |= MTL4VisibilityOptionResourceAlias;
      }
    }
    if (late) {
      g_late_passes++;
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true)) BLOG("render passes now start their vertex stage before the pass before ends (D3D12MTL_LATE_VERTEX)");
      if (late_vertex_ != 2)
        [enc waitForFence:queue_->late_fence beforeEncoderStages:MTLStageVertex | MTLStageObject | MTLStageMesh];
      pending_before_ = MTLStageFragment | MTLStageTile;
      unsynced_render_ = true;
      list_synced_render_ = true;
    } else {
      unsynced_render_ = render;
      unsynced_compute_ = !render;
      cmp_synced_queue_ = true;
      list_synced_render_ = true;
      list_synced_compute_ = true;
    }
    must_barrier_ = false;
    if (pending_after_) {
      sum_->barriers++;
      g_q_bar_all++;
      [enc barrierAfterQueueStages:pending_after_ beforeStages:pending_before_ visibilityOptions:pending_vis_];
      pending_after_ = 0;
      pending_before_ = 0;
      pending_vs_trans_ = false;
      pending_vis_ = MTL4VisibilityOptionNone;
    }
  }

  uint16_t cur_op_ = 0;
  void end_encoder() {
    if (kind_ == Kind::Compute && !rq_pending_.empty()) {
      bool needs_ts_flush = false;
      if (!ts_resolve_pending_.empty())
        for (const auto &r : rq_pending_)
          if (r.binary & D3DMTL_RESOLVE_TIMESTAMP) { needs_ts_flush = true; break; }
      if (!needs_ts_flush) flush_resolves( true);
    }
    if (clear_uav_pending_) {
      const MTLStages st = clear_uav_stage_ ? clear_uav_stage_ : (MTLStageDispatch | MTLStageBlit);
      pending_after_ |= st;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      clear_uav_pending_ = false;
      clear_uav_last_dst_ = 0;
      clear_uav_stage_ = 0;
    }
    if (kind_ == Kind::Render) g_pass_end_by[cur_op_ < 63 ? cur_op_ : 63]++;
    if (kind_ != Kind::None && sync_all()) {
      pending_after_ = pending_before_ = MTLStageAll;
      pending_vis_ = MTL4VisibilityOptionDevice;
      must_barrier_ = true;
    }
    if (kind_ == Kind::Compute) {
      [compute_ endEncoding];
      cmp_dirty_disp_ = cmp_dirty_blit_ = cmp_dirty_rt_ = 0;
      cmp_blit_written_.clear();
      cmp_had_blit_clear_ = false;
      cmp_uav_needs_blit_sync_ = 0;
    }
    if (kind_ != Kind::None) late_ready_ = false;

    if (kind_ == Kind::Render) late_vs_owed_ = late_pass_ && late_vs_barrier_;
    if (kind_ == Kind::Render && late_vertex_ && pass_drew_ && !pass_uav_ &&
        (!late_pass_ || (pass_from_late_ && late_chain_)) && queue_->late_fence) {
      [render_ updateFence:queue_->late_fence afterEncoderStages:MTLStageVertex | MTLStageObject | MTLStageMesh];
      late_ready_ = true;
    }
    if (kind_ == Kind::Render) {
      d3d12mtl::backend::min_lod_shadow_mark_dirty(queue_->device, nil);
      [render_ endEncoding];
      vis_state_.on_end_render_pass();
      if (noattach_fbf_tex_) {

        pending_after_ |= MTLStageFragment;
        pending_before_ |= MTLStageAll;
        pending_vis_ |= MTL4VisibilityOptionDevice;
        must_barrier_ = true;
        noattach_fbf_tex_ = nil;
      }
      noattach_w_ = noattach_h_ = 0;
      noattach_has_depth_ = false;
      db_mask_bound_ = false;
      last_db_stencil_ = false;
      pass_remapped_ = false;
      pass_dropped_rt_ = false;
      pass_has_dontcare_store_ = false;
      pass_map_conflict_mask_ = 0;
    }
    if (!ts_resolve_pending_.empty()) flush_ts_resolves();
    if (tsprof_ && kind_ != Kind::None) {
      const Pipeline *ps = kind_ == Kind::Compute ? cmp_.pso : gfx_.pso;
      std::string ops;
      for (int b = 0; b < 64; b++)
        if (ts_ops_ & (1ull << b) && b != D3DMTL_CMD_BARRIER && b != D3DMTL_CMD_SET_COMPUTE_PSO && b != D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS &&
            b != D3DMTL_CMD_SET_DESCRIPTOR_HEAPS && b != D3DMTL_CMD_SET_ROOT_ARGS && b != D3DMTL_CMD_SET_PSO)
          ops += (ops.empty() ? " ops " : ",") + std::to_string(b);
      ts_mark(std::string(kind_ == Kind::Compute ? "C #" : "R #") + std::to_string(ps ? ps->id : 0) + " " + (ps ? ps->name.substr(0, 40) : "") + ts_what_ +
              (kind_ == Kind::Compute ? ops : ""));
    }
    ts_what_.clear();
    ts_ops_ = 0;
    continuing_pass_ = false;
    if (kind_ == Kind::Render && profile_on()) {
      for (void *t : cur_att_) stored_[t] = work_stamp_;
      g_att_stored += (uint32_t)cur_att_.size();
      cur_att_.clear();
    }
    if (kind_ == Kind::Render && peek_tex_) {
      id<MTLTexture> pt = peek_tex_;
      peek_tex_ = nil;
      const uint64_t done_at = finishing_open_batch_ ? queue_->submits : queue_->submits + 1;
      if (peek_active.load(std::memory_order_relaxed)) peek_copy(pt, done_at);
      if (nan_scan_active.load(std::memory_order_relaxed)) {
        bool scanned = nan_scan_encode(queue_, cb_, pt, peek_level_, peek_slice_, peek_names_, done_at);
        for (const auto &er : nan_extra_rts_) {
          std::string lbl = "[RT" + std::to_string(er.rt_idx) + "] " + peek_names_;
          scanned |= nan_scan_encode(queue_, cb_, er.tex, er.level, er.slice, lbl, done_at);
        }
        if (scanned) {
          g_enc_site[11]++;
          late_ready_ = false;
          pending_after_ |= MTLStageDispatch;
          pending_before_ |= MTLStageAll;
          pending_vis_ = MTL4VisibilityOptionDevice;
          must_barrier_ = true;
        }
      }
      nan_extra_rts_.clear();
    }
    compute_ = nil;
    render_ = nil;
    vis_buf_ = nil;
    kind_ = Kind::None;
    if (!ts_bcast_pending_.empty()) flush_ts_bcasts();
  }

  void peek_copy(id<MTLTexture> t, uint64_t done_at) {
    if (!t || !peek_wanted(peek_names_, (uint32_t)t.width >> peek_level_)) return;
    uint32_t bpp = peek_bpp(t.pixelFormat);
    if (!bpp || t.sampleCount > 1) return;
    bool vol = t.textureType == MTLTextureType3D;
    uint32_t fw = std::max<uint32_t>(1, (uint32_t)t.width >> peek_level_), fh = std::max<uint32_t>(1, (uint32_t)t.height >> peek_level_);
    static const uint32_t peek_max = getenv("D3D12MTL_PEEK_MAX") ? (uint32_t)std::clamp(atoi(getenv("D3D12MTL_PEEK_MAX")), 16, 8192) : 1024;
    uint32_t w = std::min<uint32_t>(fw, peek_max), h = std::min<uint32_t>(fh, peek_max), bpr = (w * bpp + 255) & ~255u;
    if (!peek_reserve_bytes((uint64_t)bpr * h)) return;
    id<MTLBuffer> b = [queue_->device->mtl newBufferWithLength:(NSUInteger)bpr * h options:MTLResourceStorageModeShared];
    queue_->device->add(b);
    queue_->device->commit_residency();
    id<MTL4ComputeCommandEncoder> enc = [cb_ computeCommandEncoder];
    g_enc_site[11]++;
    late_ready_ = false;
    [enc barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [enc copyFromTexture:t sourceSlice:vol ? 0 : peek_slice_ sourceLevel:peek_level_ sourceOrigin:MTLOriginMake((fw - w) / 2, (fh - h) / 2, vol ? std::max<NSUInteger>(1, t.depth >> peek_level_) / 2 : 0)
              sourceSize:MTLSizeMake(w, h, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:bpr
 destinationBytesPerImage:(NSUInteger)bpr * h];
    [enc endEncoding];
    pending_after_ |= MTLStageBlit;
    pending_before_ |= MTLStageAll;
    pending_vis_ = MTL4VisibilityOptionDevice;
    must_barrier_ = true;
    peek_push(queue_, done_at, b, t.pixelFormat, w, h, bpr, fw, fh, peek_names_);
  }

  void peek_uav(const d3dmtl_cmd_peek *c) {
    if (!peek_active || !c->texture || kind_ == Kind::None) return;
    bool render = kind_ == Kind::Render;
    const Pipeline *pp = peek_after_draw_ ? gfx_.pso : cmp_.pso;
    std::string who = pp ? "#" + std::to_string(pp->id) + " " + pp->name : std::string();
    id<MTLTexture> t = borrow<id<MTLTexture>>(c->texture);
    if (!peek_wanted(who, std::max<uint32_t>(1, (uint32_t)t.width >> c->level))) return;
    if (render) {
      end_encoder();
      pending_after_ |= MTLStageAll;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      compute();
      gfx_.rts_dirty = true;
    }

    const bool is_depth = t.pixelFormat == MTLPixelFormatDepth32Float || t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    uint32_t bpp = is_depth ? 4 : peek_bpp(t.pixelFormat);
    if (!bpp || t.sampleCount > 1) return;
    bool vol = t.textureType == MTLTextureType3D;
    uint32_t fw = std::max<uint32_t>(1, (uint32_t)t.width >> c->level), fh = std::max<uint32_t>(1, (uint32_t)t.height >> c->level);
    if (fw > 8192) return;
    static const uint32_t peek_max = getenv("D3D12MTL_PEEK_MAX") ? (uint32_t)std::clamp(atoi(getenv("D3D12MTL_PEEK_MAX")), 16, 8192) : 0;
    uint32_t w = std::min<uint32_t>(fw, peek_max ? peek_max : 1440), h = std::min<uint32_t>(fh, peek_max ? peek_max : 1024), bpr = (w * bpp + 255) & ~255u;
    if (!peek_reserve_bytes((uint64_t)bpr * h)) return;
    id<MTLBuffer> b = [queue_->device->mtl newBufferWithLength:(NSUInteger)bpr * h options:MTLResourceStorageModeShared];
    queue_->device->add(b);
    queue_->device->commit_residency();
    [compute_ barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];

    const NSUInteger depth = std::max<NSUInteger>(1, t.depth >> c->level);
    const NSUInteger z = vol ? std::min<NSUInteger>(depth - 1, (NSUInteger)(depth * std::clamp(live_value("D3D12MTL_PEEK_Z", 0.5), 0.0, 1.0))) : 0;
    [compute_ copyFromTexture:t sourceSlice:c->slice sourceLevel:c->level sourceOrigin:MTLOriginMake((fw - w) / 2, (fh - h) / 2, z)
                   sourceSize:MTLSizeMake(w, h, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:bpr
     destinationBytesPerImage:(NSUInteger)bpr * h
                      options:t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    [compute_ barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    std::string names = std::string(peek_after_draw_ ? "DRAW" : "CS") + " [tex " + std::to_string((uint64_t)c->texture % 100000) + " L" +
                        std::to_string(c->level) + (vol ? " z" + std::to_string(z) + "/" + std::to_string(depth) : std::string()) + "] " + who;
    peek_push(queue_, queue_->submits + 1, b, is_depth ? MTLPixelFormatR32Float : t.pixelFormat, w, h, bpr, fw, fh, std::move(names));
  }

  bool finishing_open_batch_ = false;
  bool peek_after_draw_ = false;
  id<MTLTexture> peek_tex_ = nil;
  uint32_t peek_level_ = 0, peek_slice_ = 0;
  std::string peek_names_;
  struct NanExtraRt { id<MTLTexture> tex; uint32_t level, slice, rt_idx; };
  std::vector<NanExtraRt> nan_extra_rts_;

  Queue *queue_;
  id<MTL4CommandBuffer> cb_;
  Uploader &up_;
  Kind kind_ = Kind::None;
  id<MTL4ComputeCommandEncoder> compute_ = nil;
  id<MTL4RenderCommandEncoder> render_ = nil;
  GfxState gfx_;
  ComputeState cmp_;
  RtStateObject *rt_pso_ = nullptr;
  d3dmtl_cmd_set_descriptor_heaps heaps_ = {};
  uint32_t encoders_ = 0;
  bool app_barrier_ = false, last_render_ = false;
  bool last_list_render_ = false;
  bool continuing_pass_ = false;
  d3dmtl_cmd_set_render_targets last_list_rts_ = {};
  uint64_t work_stamp_ = 0;
  std::vector<void *> cur_att_;
  std::unordered_map<void *, uint64_t> stored_;
  MTLStages pending_after_ = 0, pending_before_ = 0;
  MTL4VisibilityOptions pending_vis_ = MTL4VisibilityOptionNone;

  void sync_blit_hazard(id<MTL4ComputeCommandEncoder> enc, d3dmtl_handle r1, d3dmtl_handle r2, d3dmtl_handle w) {
    if ((r1 && cmp_blit_written_.count(r1)) || (r2 && cmp_blit_written_.count(r2)) ||
        (w && cmp_blit_written_.count(w))) {
      [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
      note_cmp_barrier(MTLStageBlit, MTLStageBlit);
      cmp_blit_written_.clear();
    }
    if (w) cmp_blit_written_.insert(w);
  }

  MTLStages cmp_dirty_disp_ = 0, cmp_dirty_blit_ = 0, cmp_dirty_rt_ = 0;
  std::unordered_set<d3dmtl_handle> cmp_blit_written_;
  MTLStages cmp_uav_needs_blit_sync_ = 0;
  bool cmp_had_blit_clear_ = false;

  bool must_barrier_ = true;
  bool unsynced_render_ = false, unsynced_compute_ = false;
  bool cmp_synced_queue_ = true;
  bool prev_list_fenced_ = false;
  bool list_synced_render_ = false, list_synced_compute_ = false;
  bool pass_from_late_ = false;
  bool pending_vs_trans_ = true;
  std::unordered_set<d3dmtl_handle> discarded_;
  std::vector<std::tuple<d3dmtl_handle, uint32_t, uint32_t>> discarded_sub_;
  bool is_discarded(d3dmtl_handle tex, uint32_t lvl, uint32_t sl) const {
    if (discarded_.count(tex)) return true;
    for (const auto &t : discarded_sub_)
      if (std::get<0>(t) == tex && std::get<1>(t) == lvl && std::get<2>(t) == sl) return true;
    return false;
  }
  void erase_discarded(d3dmtl_handle tex, uint32_t lvl, uint32_t sl) {
    discarded_.erase(tex);
    discarded_sub_.erase(std::remove_if(discarded_sub_.begin(), discarded_sub_.end(), [&](const auto &t) {
      return std::get<0>(t) == tex && std::get<1>(t) == lvl && std::get<2>(t) == sl;
    }), discarded_sub_.end());
  }
  void erase_discarded_all(d3dmtl_handle tex) {
    discarded_.erase(tex);
    discarded_sub_.erase(std::remove_if(discarded_sub_.begin(), discarded_sub_.end(), [&](const auto &t) {
      return std::get<0>(t) == tex;
    }), discarded_sub_.end());
  }
  void clear_all_discarded() {
    discarded_.clear();
    discarded_sub_.clear();
  }
  const bool rt_remap_ = rt_remap_pso_on() && live_value("D3D12MTL_RT_REMAP", 1) != 0;
  d3dmtl_cmd_set_render_targets pass_rts_ = {};
  bool pass_remapped_ = false;
  uint8_t pass_bound_rt_mask_ = 0;
  uint8_t pass_dummy_rt_mask_ = 0;
  bool pass_dummy_depth_ = false;
  uint32_t pass_dummy_rt_fmt_[D3DMTL_MAX_RTS] = {};
  bool pass_dropped_rt_ = false;
  bool pass_has_dontcare_store_ = false;
  uint8_t pass_map_conflict_mask_ = 0;
  const d3dmtl_stream *next_streams_ = nullptr;
  uint32_t next_stream_count_ = 0;
};

struct sigaction g_old_sig[32];
void fault_log_handler(int sig, siginfo_t *si, void *uc) {
  static std::atomic<int> logged{0};
  const uint64_t pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
  const uint64_t lr = (uint64_t)((ucontext_t *)uc)->uc_mcontext->__ss.__lr;
  Dl_info me = {};
  dladdr((void *)&fault_log_handler, &me);

  uint64_t ras[32];
  int nra = 0;
  ras[nra++] = pc;
  ras[nra++] = lr;
  const uint64_t *fp = (const uint64_t *)((ucontext_t *)uc)->uc_mcontext->__ss.__fp;
  const uint64_t st_hi = (uint64_t)pthread_get_stackaddr_np(pthread_self());
  const uint64_t st_lo = st_hi - pthread_get_stacksize_np(pthread_self());
  for (int i = 0; i < 28 && ((uint64_t)fp & 7) == 0 && (uint64_t)fp >= st_lo && (uint64_t)fp + 16 <= st_hi; i++) {
    ras[nra++] = fp[1];
    fp = (const uint64_t *)fp[0];
  }
  bool ours = false;
  for (int i = 0; i < nra; i++) {
    Dl_info r = {};
    ours |= dladdr((void *)ras[i], &r) && r.dli_fbase == me.dli_fbase;
  }
      if (ours && logged++ < 4) {
    char line[384];
    for (int i = 0; i < nra; i++) {
      Dl_info r = {};
      dladdr((void *)ras[i], &r);
      const char *mod = r.dli_fname ? strrchr(r.dli_fname, '/') : nullptr;
      int n = 0;
      if (i) {
        n = snprintf(line, sizeof(line), "d3d12mtl[backend]:   %s %s+%#llx (%s)\n",
                     i == 1 ? "lr" : "from", mod ? mod + 1 : "?", (unsigned long long)(ras[i] - (uint64_t)r.dli_fbase),
                     r.dli_sname ? r.dli_sname : "?");
      } else {
        n = snprintf(line, sizeof(line), "d3d12mtl[backend]: FAULT signal %d at %s+%#llx (%s), address %p\n", sig,
                     mod ? mod + 1 : "?", (unsigned long long)(ras[i] - (uint64_t)r.dli_fbase),
                     r.dli_sname ? r.dli_sname : "?", si->si_addr);
      }
      write(2, line, n);
    }
  }
  struct sigaction &old = g_old_sig[sig & 31];
  if (old.sa_flags & SA_SIGINFO) old.sa_sigaction(sig, si, uc);
  else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) old.sa_handler(sig);
}
void install_fault_log() {
  static bool done = false;
  if (done || !getenv("D3D12MTL_FAULT_LOG")) return;
  done = true;
  struct sigaction sa = {};
  sa.sa_sigaction = fault_log_handler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  for (int sig : {SIGSEGV, SIGBUS, SIGTRAP, SIGILL}) sigaction(sig, &sa, &g_old_sig[sig]);
  BLOG("fault log installed");
}

static char kTesseraSharedCompilerKey = 0;

static std::string pso_cache_prog_key() {
  const char *appid = getenv("SteamAppId");
  if (!appid || !*appid) appid = getenv("SteamGameId");
  if (appid && *appid) return std::string("steam_") + appid;
  const char *prog = getprogname();
  return (prog && *prog) ? std::string(prog) : std::string("d3d12mtl");
}

extern "C" NSString *MTLGetShaderCachePath(void) __attribute__((weak_import));

static std::string pso_archive_base_dir() {
  if (const char *e = getenv("D3D12MTL_CACHE_DIR"); e && *e) {
    std::string dir = std::string(e) + "/archives";
    [[NSFileManager defaultManager] createDirectoryAtPath:@(dir.c_str())
                              withIntermediateDirectories:YES attributes:nil error:nil];
    return dir;
  }
  if (MTLGetShaderCachePath != nullptr) {
    NSString *mp = MTLGetShaderCachePath();
    if (mp && mp.length > 0) {
      std::string dir = std::string(mp.UTF8String) + "/d3d12mtl_archives";
      [[NSFileManager defaultManager] createDirectoryAtPath:@(dir.c_str())
                                withIntermediateDirectories:YES attributes:nil error:nil];
      return dir;
    }
  }
  std::string base;
  if (const char *h = getenv("HOME")) base = std::string(h) + "/Library/Caches/d3d12mtl";
  else return {};
  std::string dir = base + "/archives";
  [[NSFileManager defaultManager] createDirectoryAtPath:@(dir.c_str())
                            withIntermediateDirectories:YES attributes:nil error:nil];
  return dir;
}

static std::string build_pso_archive_path(uint32_t apple_family) {
  if (getenv("D3D12MTL_NO_SHADER_CACHE")) return {};
  if (const char *e = getenv("D3D12MTL_NO_PSO_ARCHIVE"); e && e[0] != '0') return {};
  std::string dir = pso_archive_base_dir();
  if (dir.empty()) return {};
  std::string prog_key = pso_cache_prog_key();
  char os_ver[64] = "macos";
  size_t os_len = sizeof(os_ver) - 1;
  if (sysctlbyname("kern.osversion", os_ver, &os_len, nullptr, 0) != 0) snprintf(os_ver, sizeof(os_ver), "macos");
  os_ver[sizeof(os_ver) - 1] = 0;
  std::string id_str = prog_key + "|apple" + std::to_string(apple_family) + "|" + os_ver;
  unsigned char md[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(id_str.data(), (CC_LONG)id_str.size(), md);
  char hex[17];
  for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", md[i]);
  return dir + "/pso_" + hex + "_a" + std::to_string(apple_family) + "_" + os_ver + ".mtlar";
}

static std::string build_pso_manifest_path() {
  if (getenv("D3D12MTL_NO_SHADER_CACHE")) return {};
  if (const char *e = getenv("D3D12MTL_NO_PSO_MANIFEST"); e && e[0] != '0') return {};
  std::string dir = pso_archive_base_dir();
  if (dir.empty()) return {};
  std::string prog_key = pso_cache_prog_key();
  unsigned char md[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(prog_key.data(), (CC_LONG)prog_key.size(), md);
  char hex[17];
  for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", md[i]);
  return dir + "/manifest_" + hex + ".p2m";
}

uint32_t device_create(d3dmtl_device_create *a) {
  if (a->abi_version != D3DMTL_ABI_VERSION) return D3DMTL_E_INVALIDARG;
  install_fault_log();
  tessera_cleanup_metal_archive_usage_db();
  if (a->exe_base) g_exe_base = a->exe_base;
  id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
  if (!mtl) return D3DMTL_E_FAIL;
  if (![mtl supportsFamily:MTLGPUFamilyMetal4]) {
    BERR("device %s does not support MTLGPUFamilyMetal4", mtl.name.UTF8String);
    return D3DMTL_E_FAIL;
  }
  uint32_t gpu_fam = 0;
  for (int n = 12; n >= 1; n--)
    if ([mtl supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + n - 1)]) { gpu_fam = (uint32_t)n; break; }

  if (!(getenv("D3D12MTL_MAX_COMPILE") && *getenv("D3D12MTL_MAX_COMPILE") == '0')) mtl.shouldMaximizeConcurrentCompilation = YES;
  BLOG("Metal compiler threads: %lu", (unsigned long)mtl.maximumConcurrentCompilationTaskCount);
  NSError *err = nil;
  MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
  rsd.label = @"d3d12mtl device residency";
  rsd.initialCapacity = 1024;
  id<MTLResidencySet> rs = [mtl newResidencySetWithDescriptor:rsd error:&err];
  if (!rs) {
    BERR("newResidencySet: %s", err.localizedDescription.UTF8String);
    return D3DMTL_E_FAIL;
  }

  static std::mutex &comp_lock = *new std::mutex;
  TesseraSharedCompilerBox *box = nil;
  {
    std::lock_guard<std::mutex> cg(comp_lock);
    box = objc_getAssociatedObject(mtl, &kTesseraSharedCompilerKey);
    if (!box) {
      box = [TesseraSharedCompilerBox new];
      box->compiler = [mtl newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
      if (box->compiler) {
        auto st = std::make_shared<PsoArchiveState>();
        st->path = build_pso_archive_path(gpu_fam);
        st->manifest_path = build_pso_manifest_path();
        uint64_t max_psos = 16384;
        if (const char *e = getenv("D3D12MTL_PSO_ARCHIVE_MAX")) max_psos = strtoull(e, nullptr, 10);
        st->max_psos = max_psos;
        if (const char *e = getenv("D3D12MTL_PSO_MANIFEST_MAX")) st->max_manifest = strtoull(e, nullptr, 10);
        pso_manifest_load_existing(st);
        if (!st->path.empty()) {
          if (st->path.size() > 6 && st->path.compare(st->path.size() - 6, 6, ".mtlar") == 0)
            st->delta_path = st->path.substr(0, st->path.size() - 6) + "_delta.mtlar";
          else
            st->delta_path = st->path + "_delta.mtlar";
          struct stat base_sb = {};
          if (stat(st->path.c_str(), &base_sb) == 0 && base_sb.st_size > 0) {
            st->base_file_size = (uint64_t)base_sb.st_size;
            NSURL *url = [NSURL fileURLWithPath:@(st->path.c_str())];
            NSError *ignore = nil;
            st->archive = [mtl newArchiveWithURL:url error:&ignore];
            if (st->archive) BLOG("MTL4Archive loaded: %s", st->path.c_str());
          }
          struct stat delta_sb = {};
          if (stat(st->delta_path.c_str(), &delta_sb) == 0 && delta_sb.st_size > 0) {
            NSURL *durl = [NSURL fileURLWithPath:@(st->delta_path.c_str())];
            NSError *dignore = nil;
            st->delta_archive = [mtl newArchiveWithURL:durl error:&dignore];
            if (st->delta_archive) BLOG("MTL4Archive delta loaded: %s", st->delta_path.c_str());
          }
          if (st->max_psos > 0) {
            MTL4PipelineDataSetSerializerDescriptor *sd = [MTL4PipelineDataSetSerializerDescriptor new];
            sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
            st->serializer = [mtl newPipelineDataSetSerializerWithDescriptor:sd];
            if (st->serializer) {
              MTL4CompilerDescriptor *acd = [MTL4CompilerDescriptor new];
              acd.pipelineDataSetSerializer = st->serializer;
              NSError *arch_err = nil;
              st->archive_compiler = [mtl newCompilerWithDescriptor:acd error:&arch_err];
              if (st->archive_compiler) {
                st->capture_enabled.store(true, std::memory_order_release);
                st->serializer_alive.store(true, std::memory_order_release);
                st->last_flush.store(CACurrentMediaTime(), std::memory_order_relaxed);
              } else {
                st->serializer = nil;
              }
            }
          }
          if (!st->archive && !st->manifest_path.empty() && st->capture_enabled.load(std::memory_order_acquire))
            pso_manifest_start_prewarm(mtl, box->compiler, st);
        }
        box->archive_state = std::move(st);
        objc_setAssociatedObject(mtl, &kTesseraSharedCompilerKey, box, OBJC_ASSOCIATION_RETAIN);
      }
    }
  }
  if (!box || !box->compiler) {
    BERR("newCompiler: %s", err ? err.localizedDescription.UTF8String : "unknown");
    return D3DMTL_E_FAIL;
  }
  auto *d = new Device{};
  d->mtl = mtl;
  d->residency = rs;
  d->compiler = box->compiler;
  d->pso_archive_state = box->archive_state;
  d->uses_tbo_offset.store(typed_offset_fix() && live_value("D3D12MTL_CONFORMANCE_SIDECAR", 1.0) <= 0.0, std::memory_order_release);
  {
    uint32_t ctb = a->coherent_threads_budget;
    if (!ctb) {
      if (const char *e = getenv("MULLION_D3D12_THREADS_AT_ONCE")) ctb = (uint32_t)strtoul(e, nullptr, 10);
    }
    if (!ctb) {
      uint32_t gpu_cores = 0;
      io_iterator_t it = 0;
      if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) == KERN_SUCCESS) {
        io_service_t svc;
        while ((svc = IOIteratorNext(it)) != 0) {
          CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("gpu-core-count"), kCFAllocatorDefault, 0);
          if (prop) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
              int32_t v = 0;
              if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v) && v > 0) gpu_cores = (uint32_t)v;
            }
            CFRelease(prop);
          }
          IOObjectRelease(svc);
          if (gpu_cores) break;
        }
        IOObjectRelease(it);
      }
      ctb = gpu_cores ? std::clamp<uint32_t>(gpu_cores * 1024u, 8192u, 65536u) : 16384u;
    }
    d->coherent_threads_budget = ctb;
  }
  d->start_residency_heartbeat();
  memory_keeper_init_device(d);
  a->device = (d3dmtl_handle)(uintptr_t)d;
  snprintf(a->name, sizeof(a->name), "%s", mtl.name.UTF8String);
  a->recommended_working_set = mtl.recommendedMaxWorkingSetSize;
  a->max_buffer_length = mtl.maxBufferLength;
  a->supports_metal4 = 1;
  a->argument_buffers_tier = (uint32_t)mtl.argumentBuffersSupport;
  a->gpu_family_apple = 0;
  for (int n = 12; n >= 1; n--)
    if ([mtl supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + n - 1)]) { a->gpu_family_apple = n; break; }
  d->apple_family = a->gpu_family_apple;
  if (@available(macOS 26.4, *)) a->supports_placement_sparse = mtl.supportsPlacementSparse;
  d->has_mtl4_rt = mtl.supportsRaytracing && [mtl supportsFamily:MTLGPUFamilyApple9];
  a->supports_raytracing = mtl.supportsRaytracing;
  if (@available(macOS 26.0, *)) a->supports_denoiser = [MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:mtl];
  BLOG("device %s, apple%u, Metal 4, sparse %u, raytracing %u (mtl4_rt %d), denoiser %u", a->name, a->gpu_family_apple,
       a->supports_placement_sparse, a->supports_raytracing, (int)d->has_mtl4_rt, a->supports_denoiser);
  nan_scan_init_device(d);
  probe_f16_overflow_once(d);
  return D3DMTL_OK;
}

NSString *const kProbeSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct E { ulong va; texture2d<float> t; ulong meta; };\n"
"struct P { ulong root, out; };\n"
"kernel void probe(constant P &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i) return;\n"
"  device const ulong *root = (device const ulong *)p.root;\n"
"  device float *o = (device float *)p.out;\n"
"  device ulong *ou = (device ulong *)p.out;\n"
"  device const E *srv = (device const E *)root[0];\n"
"  device const E *uav = (device const E *)root[1];\n"
"  ou[0] = root[0]; ou[1] = root[1]; ou[2] = ((device const ulong *)srv)[1]; ou[3] = ((device const ulong *)uav)[1];\n"
"  texture2d<float> t = srv[0].t;\n"
"  uint w = t.get_width(), h = t.get_height();\n"
"  o[8] = w; o[9] = h;\n"
"  float4 c = t.read(uint2(w / 2, h / 2)); o[10] = c.x; o[11] = c.y; o[12] = c.z;\n"
"  c = t.read(uint2(w / 4, h / 4)); o[13] = c.x; o[14] = c.y; o[15] = c.z;\n"
"  texture2d<float> u = uav[0].t;\n"
"  o[16] = u.get_width(); o[17] = u.get_height();\n"
"  c = u.read(uint2(u.get_width() / 2, u.get_height() / 2)); o[18] = c.x; o[19] = c.y; o[20] = c.z;\n"
"}\n";

id<MTLComputePipelineState> probe_pipeline(Device *d) {
  static id<MTLComputePipelineState> pso;
  static std::once_flag once;
  std::call_once(once, [&] {
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kProbeSource;
    ld.name = @"probe";
    id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) { BERR("probe kernel: %s", err.localizedDescription.UTF8String); return; }
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = @"probe";
    MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
    cpd.computeFunctionDescriptor = fd;
    pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
    if (!pso) BERR("probe pipeline: %s", err.localizedDescription.UTF8String);
  });
  return pso;
}

NSString *const kClearSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 pos [[position]]; };\n"
"vertex V clear_vs(uint i [[vertex_id]]) { V v; v.pos = float4(float2((i << 1) & 2, i & 2) * 2.0 - 1.0, 0, 1); return v; }\n"
"fragment float4 clear_f(constant float4 &c [[buffer(0)]]) { return c; }\n"
"fragment uint4 clear_u(constant float4 &c [[buffer(0)]]) { return uint4(c); }\n"
"fragment int4 clear_i(constant float4 &c [[buffer(0)]]) { return int4(c); }\n";

static bool is_uint_format(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatR8Uint: case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatR32Uint:
  case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG32Uint:
  case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA32Uint: return true;
  default: return false;
  }
}
static bool is_sint_format(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatR8Sint: case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatR32Sint:
  case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatRGBA32Sint: return true;
  default: return false;
  }
}

NSString *const kClearUavCsSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct ClearUavParams { uint4 uval; float4 fval; uint w, h, d, first_slice; };\n"
"kernel void clear_uav_2d_f(texture2d<float, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h) t.write(p.fval, g);\n"
"}\n"
"kernel void clear_uav_2d_u(texture2d<uint, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h) t.write(p.uval, g);\n"
"}\n"
"kernel void clear_uav_2d_i(texture2d<int, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h) t.write(as_type<int4>(p.uval), g);\n"
"}\n"
"kernel void clear_uav_2da_f(texture2d_array<float, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.fval, g.xy, g.z + p.first_slice);\n"
"}\n"
"kernel void clear_uav_2da_u(texture2d_array<uint, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.uval, g.xy, g.z + p.first_slice);\n"
"}\n"
"kernel void clear_uav_2da_i(texture2d_array<int, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(as_type<int4>(p.uval), g.xy, g.z + p.first_slice);\n"
"}\n"
"kernel void clear_uav_3d_f(texture3d<float, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.fval, uint3(g.xy, g.z + p.first_slice));\n"
"}\n"
"kernel void clear_uav_3d_u(texture3d<uint, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.uval, uint3(g.xy, g.z + p.first_slice));\n"
"}\n"
"kernel void clear_uav_3d_i(texture3d<int, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(as_type<int4>(p.uval), uint3(g.xy, g.z + p.first_slice));\n"
"}\n";

id<MTLComputePipelineState> clear_uav_cs_pipeline(Device *d, int type_idx, int elem_idx) {
  const int idx = type_idx * 3 + elem_idx;
  if (idx < 0 || idx >= 9) return nil;
  std::lock_guard<std::mutex> g(d->clear_uav_pso_lock);
  if (d->clear_uav_psos[idx]) return d->clear_uav_psos[idx];
  static id<MTLLibrary> lib;
  NSError *err = nil;
  if (!lib) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kClearUavCsSource;
    ld.name = @"clear_uav_cs";
    lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) { BERR("clear_uav_cs kernel: %s", err.localizedDescription.UTF8String); return nil; }
  }
  static NSString *const kNames[9] = {
    @"clear_uav_2d_f",  @"clear_uav_2d_u",  @"clear_uav_2d_i",
    @"clear_uav_2da_f", @"clear_uav_2da_u", @"clear_uav_2da_i",
    @"clear_uav_3d_f",  @"clear_uav_3d_u",  @"clear_uav_3d_i",
  };
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = kNames[idx];
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
  id<MTLComputePipelineState> pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  if (!pso) BERR("clear_uav_cs pipeline (%s): %s", kNames[idx].UTF8String, err.localizedDescription.UTF8String);
  d->clear_uav_psos[idx] = pso;
  return pso;
}

id<MTLRenderPipelineState> clear_pipeline(Device *d, MTLPixelFormat format, NSUInteger samples) {
  const uint64_t key = (uint64_t)format << 8 | samples;
  std::lock_guard<std::mutex> g(d->clear_pso_lock);
  auto it = d->clear_psos.find(key);
  if (it != d->clear_psos.end()) return it->second;
  static id<MTLLibrary> lib;
  NSError *err = nil;
  if (!lib) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kClearSource;
    lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) { BERR("clear kernel: %s", err.localizedDescription.UTF8String); return nil; }
  }
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new], *ff = [MTL4LibraryFunctionDescriptor new];
  vf.library = ff.library = lib;
  vf.name = @"clear_vs";
  ff.name = is_uint_format(format) ? @"clear_u" : is_sint_format(format) ? @"clear_i" : @"clear_f";
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  rpd.colorAttachments[0].pixelFormat = format;
  rpd.rasterSampleCount = samples;
  id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  if (!pso) BERR("clear pipeline (format %lu): %s", (unsigned long)format, err.localizedDescription.UTF8String);
  d->clear_psos[key] = pso;
  return pso;
}

id<MTLRenderPipelineState> dsv_clear_pipeline(Device *d, NSUInteger samples) {
  const uint32_t key = (uint32_t)samples;
  std::lock_guard<std::mutex> g(d->dsv_clear_lock);
  auto it = d->dsv_clear_psos.find(key);
  if (it != d->dsv_clear_psos.end()) return it->second;
  static id<MTLLibrary> lib;
  NSError *err = nil;
  if (!lib) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                 "struct V { float4 pos [[position]]; };\n"
                 "vertex V dsv_clear_vs(uint i [[vertex_id]], constant float &z [[buffer(0)]]) {\n"
                 "  V v; v.pos = float4(float2((i << 1) & 2, i & 2) * 2.0 - 1.0, z, 1.0); return v;\n"
                 "}\n";
    lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) { BERR("dsv clear kernel: %s", err.localizedDescription.UTF8String); return nil; }
  }
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = lib;
  vf.name = @"dsv_clear_vs";
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = nil;
  rpd.rasterSampleCount = samples;
  id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  if (!pso) BERR("dsv clear pipeline (samples %lu): %s", (unsigned long)samples, err.localizedDescription.UTF8String);
  d->dsv_clear_psos[key] = pso;
  return pso;
}

id<MTLDepthStencilState> dsv_clear_state(Device *d, uint32_t flags) {
  const uint32_t idx = flags & 3u;
  std::lock_guard<std::mutex> g(d->dsv_clear_lock);
  if (d->dsv_clear_dss[idx]) return d->dsv_clear_dss[idx];
  MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
  dsd.depthCompareFunction = MTLCompareFunctionAlways;
  dsd.depthWriteEnabled = (idx & D3DMTL_CLEAR_DEPTH) != 0;
  if (idx & D3DMTL_CLEAR_STENCIL) {
    MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
    sd.stencilCompareFunction = MTLCompareFunctionAlways;
    sd.stencilFailureOperation = MTLStencilOperationReplace;
    sd.depthFailureOperation = MTLStencilOperationReplace;
    sd.depthStencilPassOperation = MTLStencilOperationReplace;
    sd.readMask = 0xff;
    sd.writeMask = 0xff;
    dsd.frontFaceStencil = sd;
    dsd.backFaceStencil = sd;
  }
  d->dsv_clear_dss[idx] = [d->mtl newDepthStencilStateWithDescriptor:dsd];
  return d->dsv_clear_dss[idx];
}

id<MTLRasterizationRateMap> vrs_rate_map(Device *d, uint32_t w, uint32_t h, uint8_t rx, uint8_t ry) {
  if (![d->mtl supportsRasterizationRateMapWithLayerCount:1]) return nil;
  const uint64_t key = ((uint64_t)w << 32) | ((uint64_t)h << 8) | ((uint64_t)rx << 4) | ry;
  std::lock_guard<std::mutex> g(d->vrs_lock);
  auto it = d->vrs_maps.find(key);
  if (it != d->vrs_maps.end()) return it->second;
  if (d->vrs_maps.size() >= 64) d->vrs_maps.clear();
  MTLRasterizationRateLayerDescriptor *layer =
      [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(1, 1, 0)];
  layer.horizontalSampleStorage[0] = 1.0f / (float)rx;
  layer.verticalSampleStorage[0] = 1.0f / (float)ry;
  MTLRasterizationRateMapDescriptor *desc =
      [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(w, h, 0) layer:layer];
  id<MTLRasterizationRateMap> rrm = [d->mtl newRasterizationRateMapWithDescriptor:desc];
  if (rrm) d->vrs_maps[key] = rrm;
  return rrm;
}

id<MTLRenderPipelineState> clear_pipeline_in_pass(Device *d, const MTLPixelFormat *fmts, uint32_t index, NSUInteger samples) {
  std::string key = std::to_string((uintptr_t)d) + ":" + std::to_string(index) + ":" + std::to_string(samples);
  for (int k = 0; k < D3DMTL_MAX_RTS + 2; k++) key += ":" + std::to_string((unsigned long)fmts[k]);
  static std::mutex m;
  static std::map<std::string, id<MTLRenderPipelineState>> &cache = *new std::map<std::string, id<MTLRenderPipelineState>>;
  static id<MTLLibrary> lib;
  std::lock_guard<std::mutex> g(m);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  NSError *err = nil;
  if (!lib) {
    std::string src = "#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 pos [[position]]; };\n"
                      "vertex V clear_vs(uint i [[vertex_id]]) { V v; v.pos = float4(float2((i << 1) & 2, i & 2) * 2.0 - 1.0, 0, 1); return v; }\n";
    const char *types[3][2] = {{"f", "float4"}, {"u", "uint4"}, {"i", "int4"}};
    for (int k = 0; k < D3DMTL_MAX_RTS; k++)
      for (auto &t : types)
        src += std::string("struct O") + t[0] + std::to_string(k) + " { " + t[1] + " c [[color(" + std::to_string(k) + ")]]; };\n" +
               "fragment O" + t[0] + std::to_string(k) + " clear_" + t[0] + std::to_string(k) + "(constant float4 &c [[buffer(0)]]) { O" +
               t[0] + std::to_string(k) + " o; o.c = " + t[1] + "(c); return o; }\n";
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = [NSString stringWithUTF8String:src.c_str()];
    lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) { BERR("in-pass clear library: %s", err.localizedDescription.UTF8String); return nil; }
  }
  const MTLPixelFormat f = fmts[index];
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new], *ff = [MTL4LibraryFunctionDescriptor new];
  vf.library = ff.library = lib;
  vf.name = @"clear_vs";
  ff.name = [NSString stringWithFormat:@"clear_%s%u", is_uint_format(f) ? "u" : is_sint_format(f) ? "i" : "f", index];
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  for (uint32_t k = 0; k < D3DMTL_MAX_RTS; k++) {
    rpd.colorAttachments[k].pixelFormat = fmts[k];
    if (fmts[k] != MTLPixelFormatInvalid) rpd.colorAttachments[k].writeMask = k == index ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
  }
  rpd.rasterSampleCount = samples;
  if (rt_remap_pso_on()) rpd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
  id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  if (!pso) BERR("in-pass clear pipeline (attachment %u, format %lu): %s", index, (unsigned long)f, err.localizedDescription.UTF8String);
  cache[key] = pso;
  return pso;
}

NSString *const kEiPrepareSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Params { ulong src, count, act_out, root_src, root_out; uint stride, max, act_off, act_words, root_size, npatch;\n"
"  uint patch[48]; uint kind; uint inst_mult; ulong stats; uint slot; uint pred_op; ulong pred_va; };\n"
"static void prepare(device const Params &p, uint i) {\n"
"  if (i >= p.max) return;\n"
"  uint n = p.count ? min(*(device const uint *)p.count, p.max) : p.max;\n"
"  if (p.pred_va != 0ul) {\n"
"    ulong pv = *(device const ulong *)p.pred_va;\n"
"    bool skip = (p.pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);\n"
"    if (skip) n = 0u;\n"
"  }\n"
"  device const uchar *cmd = (device const uchar *)p.src + (ulong)i * p.stride;\n"
"  device uint *act = (device uint *)(p.act_out + (ulong)i * 32);\n"
"  for (uint k = 0; k < p.act_words; k++)\n"
"    act[k] = i < n ? ((device const uint *)(cmd + p.act_off))[k] : 0u;\n"
"  if (i < n && p.kind != 2u && p.inst_mult > 1u) {\n"
"    act[1] *= p.inst_mult;\n"
"  }\n"
"  // Arguments past D3D12's limits (garbage from a skipped producer pass) would keep the GPU\n"
"  // busy until the system kills the work: such commands are dropped.\n"
"  bool bad = p.kind == 2u ? (act[0] > 65535u || act[1] > 65535u || act[2] > 65535u ||\n"
"                             (ulong)act[0] * act[1] * act[2] > (1ul << 22))\n"
"                          : (act[0] > (1u << 26) || act[1] > (1u << 24) || (ulong)act[0] * act[1] > (1ul << 28));\n"
"  if (p.stats && i < n) {\n"
"    ulong w = p.kind == 2u ? (ulong)act[0] * act[1] * act[2] : (ulong)act[0] * act[1];\n"
"    device atomic_uint *st = (device atomic_uint *)(p.stats + (ulong)p.slot * 16);\n"
"    atomic_fetch_max_explicit(&st[0], (uint)min(w, (ulong)0xffffffffu), memory_order_relaxed);\n"
"    atomic_fetch_max_explicit(&st[1], n, memory_order_relaxed);\n"
"    if (bad) atomic_fetch_add_explicit(&st[2], 1u, memory_order_relaxed);\n"
"  }\n"
"  if (bad) for (uint k = 0; k < p.act_words; k++) act[k] = 0u;\n"
"  if (p.root_size && i < n && !bad) {\n"
"    device uint *r32 = (device uint *)(p.root_out + (ulong)i * p.root_size);\n"
"    device const uint *t32 = (device const uint *)p.root_src;\n"
"    for (uint k = 0; k < (p.root_size >> 2); k++) r32[k] = t32[k];\n"
"    device uchar *r = (device uchar *)r32;\n"
"    for (uint q = 0; q < p.npatch; q++)\n"
"      for (uint k = 0; k < p.patch[q * 3 + 2]; k++) r[p.patch[q * 3 + 1] + k] = cmd[p.patch[q * 3] + k];\n"
"  }\n"
"}\n"
"kernel void ei_prepare(device const Params &p [[buffer(0)]], uint i [[thread_position_in_grid]]) { prepare(p, i); }\n"
"// All pre-passes of a render pass in one dispatch: row y = ExecuteIndirect y, column x = its command x.\n"
"kernel void ei_prepare_batch(device const Params *ps [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { prepare(ps[g.y], g.x); }\n"
"struct FlatEi { uint item, idx; };\n"
"kernel void ei_prepare_batch_flat(device const Params *ps [[buffer(0)]], device const FlatEi *fl [[buffer(1)]], uint g [[thread_position_in_grid]]) { FlatEi e = fl[g]; prepare(ps[e.item], e.idx); }\n"
"// ExecuteIndirect through emulated geometry/tessellation: per packed command, its IRRuntimeDrawInfo (keeping GS\n"
"// [instance(N)] from reflection) and its object threadgroup count (MTLDispatchThreadgroupsIndirectArguments).\n"
"struct MeshParams { ulong act, out; uint max, stride, overlap, gs; uint info[6]; };\n"
"kernel void ei_mesh(device const MeshParams &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.max) return;\n"
"  device const uint *a = (device const uint *)(p.act + (ulong)i * 32);\n"
"  device uint *o = (device uint *)(p.out + (ulong)i * 48);\n"
"  for (uint k = 0; k < 6; k++) o[k] = p.info[k];\n"
"  o[8] = a[0] > p.overlap ? (a[0] - p.overlap + p.stride - 1) / p.stride : 0u;\n"
"  o[9] = a[1];\n"
"  o[10] = 1u;\n"
"}\n"
"// WriteBufferImmediate: one thread writes them all, in order (the same address may come twice).\n"
"struct WriteImm { ulong va; uint value, pad; };\n"
"kernel void write_immediate(device const WriteImm *w [[buffer(0)]], constant uint &n [[buffer(1)]]) {\n"
"  for (uint i = 0; i < n; i++) *(device uint *)w[i].va = w[i].value;\n"
"}\n"
"// Ray tracing. D3D12 keeps an acceleration structure at a buffer address; shaders get the 64-bit Metal id from the\n"
"// IRRaytracingAccelerationStructureGPUHeader written there (id, then the instance contributions address).\n"
"struct RtHeader { ulong va, id, contrib; uint words, pad; };\n"
"kernel void rt_write_header(device const RtHeader &p [[buffer(0)]]) {\n"
"  device ulong *h = (device ulong *)p.va; h[0] = p.id; if (p.words > 1u) h[1] = p.contrib;\n"
"}\n"
"struct RtInst { ulong src, dst, contrib_dst, blas_dst, raw_dst; uint count, pointers, stride, pad; };\n"
"kernel void rt_convert_instances(device const RtInst &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.count) return;\n"
"  device const uchar *s = p.pointers ? (device const uchar *)(((device const ulong *)p.src)[i])\n"
"                                     : (device const uchar *)p.src + (ulong)i * 64;\n"
"  if (p.raw_dst) {\n"
"    device uint *rd = (device uint *)(p.raw_dst + (ulong)i * 64);\n"
"    device const uint *rs = (device const uint *)s;\n"
"    for (uint k = 0; k < 16; k++) rd[k] = rs[k];\n"
"  }\n"
"  device const float *m = (device const float *)s;\n"
"  device const uint *w = (device const uint *)(s + 48);\n"
"  device uchar *d = (device uchar *)p.dst + (ulong)i * p.stride;\n"
"  device float *t = (device float *)d;\n"
"  for (uint c = 0; c < 4; c++) { t[c * 3] = m[c]; t[c * 3 + 1] = m[4 + c]; t[c * 3 + 2] = m[8 + c]; }\n"
"  device uint *o = (device uint *)(d + 48);\n"
"  o[0] = w[1] >> 24;\n"
"  o[1] = w[0] >> 24;\n"
"  o[2] = 0u;\n"
"  o[3] = w[0] & 0xffffffu;\n"
"  if (p.contrib_dst) ((device uint *)p.contrib_dst)[i] = w[1] & 0xffffffu;\n"
"  ulong blas = *(device const ulong *)(s + 56);\n"
"  if (p.blas_dst) ((device ulong *)p.blas_dst)[i] = blas;\n"
"  *(device ulong *)(d + 64) = blas ? *(device const ulong *)blas : 0ul;\n"
"}\n"
"// ResolveQueryData (occlusion & MUL-12 GPU timestamps): converts hardware ticks -> ns (0 stays 0).\n"
"struct ResolveQ { ulong src, dst; uint n, binary, freq_lo, freq_hi; };\n"
"kernel void resolve_queries(device const ResolveQ &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.n) return;\n"
"  device ulong *s = (device ulong *)p.src + i;\n"
"  if (p.binary & 4u) {\n"
"    ulong ticks = *s;\n"
"    ulong freq = (ulong(p.freq_hi) << 32) | ulong(p.freq_lo);\n"
"    ulong ns = 0ul;\n"
"    if (ticks != 0ul && freq != 0ul) {\n"
"      ulong sec = ticks / freq;\n"
"      ulong rem = ticks % freq;\n"
"      ns = sec * 1000000000ul + (rem * 1000000000ul) / freq;\n"
"    }\n"
"    *((device ulong *)p.dst + i) = ns;\n"
"    return;\n"
"  }\n"
"  ulong v = p.binary & 2 ? 1ul << 24 : *s;\n"
"  *((device ulong *)p.dst + i) = p.binary & 1 ? (v ? 1ul : 0ul) : v;\n"
"}\n"
"kernel void resolve_queries_batch(device const ResolveQ *items [[buffer(0)]],\n"
"                                  uint tid [[thread_position_in_threadgroup]],\n"
"                                  uint tg [[threadgroup_position_in_grid]]) {\n"
"  ResolveQ p = items[tg];\n"
"  device ulong *s = (device ulong *)p.src;\n"
"  device ulong *d = (device ulong *)p.dst;\n"
"  if (p.binary & 4u) {\n"
"    ulong freq = (ulong(p.freq_hi) << 32) | ulong(p.freq_lo);\n"
"    for (uint i = tid; i < p.n; i += 64u) {\n"
"      ulong ticks = s[i];\n"
"      ulong ns = 0ul;\n"
"      if (ticks != 0ul && freq != 0ul) {\n"
"        ulong sec = ticks / freq;\n"
"        ulong rem = ticks % freq;\n"
"        ns = sec * 1000000000ul + (rem * 1000000000ul) / freq;\n"
"      }\n"
"      d[i] = ns;\n"
"    }\n"
"    return;\n"
"  }\n"
"  for (uint i = tid; i < p.n; i += 64u) {\n"
"    ulong v = (p.binary & 2u) ? (1ul << 24) : s[i];\n"
"    d[i] = (p.binary & 1u) ? (v ? 1ul : 0ul) : v;\n"
"  }\n"
"}\n"
"struct PredParams { ulong pred_va, dst_va; uint op, words; uint vals[6]; };\n"
"kernel void eval_predication(device const PredParams &p [[buffer(0)]]) {\n"
"  ulong v = *(device const ulong *)p.pred_va;\n"
"  bool skip = (p.op == 0u) ? (v == 0ul) : (v != 0ul);\n"
"  device uint *o = (device uint *)p.dst_va;\n"
"  for (uint k = 0; k < p.words; k++) o[k] = skip ? 0u : p.vals[k];\n"
"}\n"
"struct IaIndexRewriteParams { ulong src_va, dst_va; uint ib_size, isize, start_index, in_count, out_count, mode, indexed, _pad; };\n"
"kernel void ia_rewrite_indices(device const IaIndexRewriteParams &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.out_count) return;\n"
"  uint si = i;\n"
"  if (p.mode == 5u) si = (i / 2u) * 4u + 1u + (i & 1u);\n"
"  else if (p.mode == 6u) si = i + 1u;\n"
"  else if (p.mode == 7u) si = (i / 3u) * 6u + (i % 3u) * 2u;\n"
"  else if (p.mode == 8u) si = i * 2u;\n"
"  device uint *dst = (device uint *)p.dst_va;\n"
"  if (!p.indexed) { dst[i] = p.start_index + si; return; }\n"
"  uint idx_pos = p.start_index + si;\n"
"  uint byte_off = idx_pos * p.isize;\n"
"  if (!p.src_va || (ulong)byte_off + (ulong)p.isize > (ulong)p.ib_size) { dst[i] = 0u; return; }\n"
"  if (p.isize == 4u) dst[i] = *(device const uint *)(p.src_va + (ulong)byte_off);\n"
"  else dst[i] = (uint)(*(device const ushort *)(p.src_va + (ulong)byte_off));\n"
"}\n";

id<MTLLibrary> ei_prepare_library(Device *d) {
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kEiPrepareSource;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (!lib) BERR("ExecuteIndirect kernel: %s", err.localizedDescription.UTF8String);
  return lib;
}

id<MTLComputePipelineState> ei_prepare_pipeline(Device *d, id<MTLLibrary> lib, NSString *name) {
  if (!lib) return nil;
  NSError *err = nil;
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = name;
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  id<MTLComputePipelineState> pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  if (!pso) BERR("ExecuteIndirect pipeline (%s): %s", name.UTF8String, err.localizedDescription.UTF8String);
  return pso;
}

std::mutex &g_sig_lock = *new std::mutex;
std::unordered_map<const void *, uint64_t> &g_queued_signals = *new std::unordered_map<const void *, uint64_t>;
std::mutex &g_live_queues_lock = *new std::mutex;
std::vector<Queue *> &g_live_queues = *new std::vector<Queue *>;
std::atomic<uint64_t> g_deferred_items{0};
std::atomic<uint32_t> g_batched_sig_count{0};
std::atomic<uint32_t> g_open_batch_count{0};
std::atomic<double> g_batched_oldest_t{0.0};

struct OpenBatch {
  id<MTL4CommandAllocator> alloc = nil;
  uint64_t alloc_peak = 0;
  id<MTL4CommandBuffer> cb = nil;
  Uploader up;
  SubmitSummary sum;
  Replayer replayer;
  uint64_t last_submit_id = 0;
  uint32_t submit_count = 0;
  double open_t0 = CACurrentMediaTime();
  OpenBatch(Queue *q, id<MTL4CommandAllocator> a, uint64_t pk, id<MTL4CommandBuffer> c)
      : alloc(a), alloc_peak(pk), cb(c), up(q), replayer(q, c, up, &sum) {}
};

void register_live_queue(Queue *q, bool add) {
  std::lock_guard<std::mutex> g(g_live_queues_lock);
  if (add) {
    g_live_queues.push_back(q);
    gpu_guard_register_queue(q);
  } else {
    g_live_queues.erase(std::remove(g_live_queues.begin(), g_live_queues.end(), q), g_live_queues.end());
    gpu_guard_unregister_queue(q);
  }
}

std::mutex &g_event_redir_lock = *new std::mutex;
std::unordered_map<d3dmtl_handle, id<MTLSharedEvent>> &g_event_redir = *new std::unordered_map<d3dmtl_handle, id<MTLSharedEvent>>;
static id<MTLDevice> g_event_mtl_device = nil;

id<MTLSharedEvent> resolve_event(d3dmtl_handle h) {
  if (!h) return nil;
  {
    std::lock_guard<std::mutex> g(g_event_redir_lock);
    auto it = g_event_redir.find(h);
    if (it != g_event_redir.end()) return it->second;
  }
  return borrow<id<MTLSharedEvent>>(h);
}

void note_mtl_signal(id<MTLSharedEvent> ev, uint64_t val, bool reset = false) {
  if (!ev) return;
  std::lock_guard<std::mutex> g(g_sig_lock);
  uint64_t &cur = g_queued_signals[(__bridge const void *)ev];
  if (reset || val > cur) cur = val;
}

bool is_event_queued_or_signaled(id<MTLSharedEvent> ev, uint64_t val) {
  if (!ev || ev.signaledValue >= val) return true;
  std::lock_guard<std::mutex> g(g_sig_lock);
  auto it = g_queued_signals.find((__bridge const void *)ev);
  return it != g_queued_signals.end() && it->second >= val;
}

bool flush_batched_cbs_locked(Queue *q);
void wake_deferred_queues();

struct NaniteSignalPriv {
  id<MTLSharedEvent> ev = nil;
  uint64_t n = 0;
  std::atomic<int> inflight{0};
};
std::map<Queue *, NaniteSignalPriv> &g_nanite_privs = *new std::map<Queue *, NaniteSignalPriv>;
std::mutex &g_nanite_privs_lock = *new std::mutex;

NaniteSignalPriv *nanite_priv(Queue *q, bool create = true) {
  std::lock_guard<std::mutex> g(g_nanite_privs_lock);
  auto it = g_nanite_privs.find(q);
  if (it != g_nanite_privs.end()) return &it->second;
  if (!create) return nullptr;
  return &g_nanite_privs[q];
}

bool emit_nanite_signals_locked(Queue *q, std::vector<Queue::BatchedSig> &sigs) {
  if (!nanite_mgr() || sigs.empty()) return false;
  NaniteSignalPriv *pv = nanite_priv(q, true);
  if (pv->inflight.load(std::memory_order_acquire) == 0 && !nanite_pending(q)) return false;
  static MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
      initWithDispatchQueue:dispatch_queue_create("d3d12mtl.nanite",
                                                  dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0))];
  if (!pv->ev) pv->ev = [q->device->mtl newSharedEvent];
  pv->inflight.fetch_add(1, std::memory_order_acq_rel);
  const uint64_t n = ++pv->n;
  auto batch = std::make_shared<std::vector<Queue::BatchedSig>>(std::move(sigs));
  [q->mtl signalEvent:pv->ev value:n];
  [pv->ev notifyListener:listener atValue:n block:^(id<MTLSharedEvent>, uint64_t) {
    nanite_scan_done();
    for (const auto &s : *batch) {
      if (s.ev.signaledValue < s.val) s.ev.signaledValue = s.val;
      note_mtl_signal(s.ev, s.val);
    }
    pv->inflight.fetch_sub(1, std::memory_order_acq_rel);
    wake_deferred_queues();
  }];
  return true;
}

void nanite_drain_queue(Queue *q) {
  NaniteSignalPriv *pv = nanite_priv(q, false);
  if (pv) {
    if (pv->ev && pv->n > 0) [pv->ev waitUntilSignaledValue:pv->n timeoutMS:10000];
    for (int i = 0; i < 2000 && pv->inflight.load(std::memory_order_acquire) > 0; i++) usleep(500);
  }
  if (nanite_check()) nanite_scan_done();
  if (pv && pv->inflight.load(std::memory_order_acquire) == 0) {
    std::lock_guard<std::mutex> g(g_nanite_privs_lock);
    g_nanite_privs.erase(q);
  }
}
void flush_all_batched_cbs() {
  if (g_batched_sig_count.load(std::memory_order_acquire) == 0 &&
      g_open_batch_count.load(std::memory_order_acquire) == 0)
    return;
  std::vector<Queue *> qs;
  {
    std::lock_guard<std::mutex> g(g_live_queues_lock);
    qs = g_live_queues;
  }
  bool woke = false;
  for (Queue *q : qs) {
    if (!q->has_batched.load(std::memory_order_acquire)) continue;
    std::lock_guard<QueueMutex> ql(q->lock);
    if (flush_batched_cbs_locked(q)) woke = true;
  }
  if (woke) wake_deferred_queues();
}
inline bool skip_met_waits_on() { return live_value("D3D12MTL_SKIP_MET_WAITS", 1) != 0; }
inline bool skip_self_wait_on() { return live_value("D3D12MTL_SKIP_SELF_WAIT", 1) != 0; }
inline int cb_batch_limit() {
  const int v = (int)live_value("D3D12MTL_CB_BATCH", -1);
  if (v >= 0) return v;

  if (pacing_heavy_gpu()) return 1;
  return 16;
}
inline bool open_cb_merge_on() { return live_value("D3D12MTL_OPEN_CB_MERGE", 1) != 0; }

inline bool ll_early_kick_on() {
  const double v = live_value("D3D12MTL_LL_EARLY_KICK", 1.0);
  if (v <= 0.0 || pacing_active_low_latency() < 2) return false;
  if (v < 2.0 && pacing_heavy_gpu()) return false;
  return true;
}

bool flush_queue_deferred_locked(Queue *q, bool force_all = false) {
  if (force_all) flush_batched_cbs_locked(q);
  bool woke_signal = false;
  while (!q->deferred.empty()) {
    auto &op = q->deferred.front();
    if (!force_all) {
      bool ready = true;
      for (const auto &w : op.waits)
        if (!shared_event_is_shared_obj(w.ev) && !is_event_queued_or_signaled(w.ev, w.val)) { ready = false; break; }
      if (!ready) break;
    }
    flush_batched_cbs_locked(q);
    for (const auto &w : op.waits) {
      if (skip_met_waits_on() && w.ev.signaledValue >= w.val) { g_waits_skipped++; continue; }
      [q->mtl waitForEvent:w.ev value:w.val];
    }
    if (op.cb) {
      q->device->commit_residency();
      id<MTL4CommandBuffer> cbs[] = {op.cb};
      [q->mtl commit:cbs count:1 options:op.opts];
      [q->mtl signalEvent:q->timeline value:op.timeline_val];
      note_mtl_signal(q->timeline, op.timeline_val);
    } else if (op.sig_ev) {
      [q->mtl signalEvent:op.sig_ev value:op.sig_val];
      note_mtl_signal(op.sig_ev, op.sig_val);
      woke_signal = true;
    }
    q->deferred.pop_front();
    g_deferred_items.fetch_sub(1, std::memory_order_release);
  }
  if (force_all && !q->pending_waits.empty()) {
    for (const auto &w : q->pending_waits) {
      if (skip_met_waits_on() && w.ev.signaledValue >= w.val) { g_waits_skipped++; continue; }
      [q->mtl waitForEvent:w.ev value:w.val];
    }
    q->pending_waits.clear();
  }
  return woke_signal;
}

void wake_deferred_queues() {
  if (g_deferred_items.load(std::memory_order_acquire) == 0) return;
  std::vector<Queue *> qs;
  {
    std::lock_guard<std::mutex> g(g_live_queues_lock);
    qs = g_live_queues;
  }
  bool again = true;
  while (again && g_deferred_items.load(std::memory_order_acquire) > 0) {
    again = false;
    for (Queue *q : qs) {
      std::lock_guard<QueueMutex> ql(q->lock);
      if (flush_queue_deferred_locked(q, false)) again = true;
    }
  }
}

uint32_t queue_create(d3dmtl_queue_create *a) {
  Device *d = dev(a->device);
  id<MTL4CommandQueue> q = [d->mtl newMTL4CommandQueue];
  if (!q) return D3DMTL_E_FAIL;
  [q addResidencySet:d->residency];
  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxBufferBindCount = kIRVertexBufferBindPoint + kMetalVertexBufferSlots + 1;
  atd.supportAttributeStrides = YES;
  NSError *err = nil;
  id<MTL4ArgumentTable> args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
  if (!args) {
    BERR("newArgumentTable: %s", err.localizedDescription.UTF8String);
    return D3DMTL_E_FAIL;
  }
  auto *Q = new Queue{};
  Q->device = d;
  Q->mtl = q;
  Q->args = args;
  Q->late_fence = [d->mtl newFence];
  id<MTLLibrary> ei_lib = ei_prepare_library(d);
  if (!ei_lib) return D3DMTL_E_FAIL;
  if (!(Q->ei_prepare = ei_prepare_pipeline(d, ei_lib, @"ei_prepare"))) return D3DMTL_E_FAIL;
  if (!(Q->ei_prepare_batch = ei_prepare_pipeline(d, ei_lib, @"ei_prepare_batch"))) return D3DMTL_E_FAIL;
  if (!(Q->ei_prepare_batch_flat = ei_prepare_pipeline(d, ei_lib, @"ei_prepare_batch_flat"))) return D3DMTL_E_FAIL;
  if (!(Q->ei_mesh = ei_prepare_pipeline(d, ei_lib, @"ei_mesh"))) return D3DMTL_E_FAIL;
  if (!(Q->write_immediate = ei_prepare_pipeline(d, ei_lib, @"write_immediate"))) return D3DMTL_E_FAIL;
  if (!(Q->resolve_queries = ei_prepare_pipeline(d, ei_lib, @"resolve_queries"))) return D3DMTL_E_FAIL;
  if (!(Q->resolve_queries_batch = ei_prepare_pipeline(d, ei_lib, @"resolve_queries_batch"))) return D3DMTL_E_FAIL;
  if (!(Q->eval_predication = ei_prepare_pipeline(d, ei_lib, @"eval_predication"))) return D3DMTL_E_FAIL;
  if (!(Q->ia_rewrite_indices = ei_prepare_pipeline(d, ei_lib, @"ia_rewrite_indices"))) return D3DMTL_E_FAIL;
  if (!(Q->rt_write_header = ei_prepare_pipeline(d, ei_lib, @"rt_write_header"))) return D3DMTL_E_FAIL;
  if (!(Q->rt_convert_instances = ei_prepare_pipeline(d, ei_lib, @"rt_convert_instances"))) return D3DMTL_E_FAIL;
  MTL4ArgumentTableDescriptor *aux = [MTL4ArgumentTableDescriptor new];
  aux.maxBufferBindCount = 8;
  aux.maxTextureBindCount = 1;
  Q->aux_args = [d->mtl newArgumentTableWithDescriptor:aux error:&err];
  MTL4ArgumentTableDescriptor *dba = [MTL4ArgumentTableDescriptor new];
  dba.maxBufferBindCount = 1;
  Q->db_emu_args = [d->mtl newArgumentTableWithDescriptor:dba error:&err];
  if (getenv("D3D12MTL_EI_STATS")) {
    Q->ei_stats = [d->mtl newBufferWithLength:Queue::kEiSlots * 16 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    memset(Q->ei_stats.contents, 0, Queue::kEiSlots * 16);
    d->add(Q->ei_stats);
  }

  Q->zero_vb = [d->mtl newBufferWithLength:64 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  memset(Q->zero_vb.contents, 0, 64);
  *reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(Q->zero_vb.contents) + 16) = 0;
  *reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(Q->zero_vb.contents) + 32) = 1;
  *reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(Q->zero_vb.contents) + 48) = 2;
  d->add(Q->zero_vb);
  [Q->args setAddress:Q->zero_vb.gpuAddress attributeStride:16 atIndex:kIRVertexBufferBindPoint + kMetalVertexBufferSlots];
  Q->timeline = [d->mtl newSharedEvent];
  Q->timeline.signaledValue = 0;
  {
    std::lock_guard<std::mutex> g(d->grave_lock);
    d->queues.push_back(Q);
  }
  register_live_queue(Q, true);
  a->queue = (d3dmtl_handle)(uintptr_t)Q;
  return D3DMTL_OK;
}

uint32_t queue_destroy(d3dmtl_handle_arg *a) {
  Queue *q = que(a->handle);
  if (!q) return D3DMTL_OK;
  uint64_t drain_val = q->submits;
  {
    std::lock_guard<QueueMutex> ql(q->lock);
    flush_queue_waits_now(q);
    if (q->deferred.empty() && q->pending_waits.empty() && !q->self_signaled.empty()) {
      drain_val = ++q->submits;
      [q->mtl signalEvent:q->timeline value:drain_val];
      note_mtl_signal(q->timeline, drain_val);
    }
  }
  register_live_queue(q, false);

  [q->timeline waitUntilSignaledValue:drain_val timeoutMS:10000];
  nanite_drain_queue(q);
  q->device->counter_pool.release(q->ts_slice);
  q->device->counter_pool.release(q->query_ts_slice);
  for (auto &c : q->chunks) q->device->remove(c.buf);
  {
    std::lock_guard<std::mutex> g(q->device->grave_lock);
    auto &v = q->device->queues;
    v.erase(std::remove(v.begin(), v.end(), q), v.end());
  }
  reap_graves(q->device);
  delete q;
  return D3DMTL_OK;
}

bool trace_sync_impl() {
  static const bool on = getenv("D3D12MTL_TRACE_SYNC") != nullptr;
  return on;
}

bool sync_all() {
  static const bool on = getenv("D3D12MTL_SYNC_ALL") != nullptr;
  return on;
}

bool profile_on() {
  static const bool on = getenv("D3D12MTL_PROFILE") != nullptr;
  return on;
}

void profile_record(double gpu_s, const SubmitSummary &s) {
  static std::mutex &m = *new std::mutex;
  static double total = 0, worst = 0, t0 = 0;
  static uint64_t n = 0, enc = 0, renc = 0, bar = 0, draws = 0, disp = 0, ei = 0, eic = 0, dclr = 0;
  static std::string worst_what;
  std::lock_guard<std::mutex> g(m);
  if (gpu_s < 0 || gpu_s > 100) gpu_s = 0;
  total += gpu_s; n++; enc += s.encoders; renc += s.render_encoders; bar += s.barriers; draws += s.draws;
  disp += s.dispatches; ei += s.indirect; eic += s.ei_commands; dclr += s.deferred_clears;

  static const double slow_ms = getenv("D3D12MTL_PROFILE_MS") ? atof(getenv("D3D12MTL_PROFILE_MS")) : 0;
  if (slow_ms > 0 && gpu_s * 1000 >= slow_ms) {
    std::string w = s.str();
    if (w.size() > 400) w.resize(400);
    BLOG("profile: submit %.1f ms: %u enc (%u render), %u barriers, %s", gpu_s * 1000, s.encoders, s.render_encoders,
         s.barriers, w.c_str());
  }
  if (gpu_s > worst) {
    worst = gpu_s;
    worst_what = std::to_string(s.encoders) + " enc (" + std::to_string(s.render_encoders) + " render), " +
                 std::to_string(s.barriers) + " barriers, " + s.str();
    if (worst_what.size() > 700) worst_what.resize(700);
  }
  double now = CACurrentMediaTime();
  if (!t0) t0 = now;
  if (now - t0 < 2.0) return;
  {
    std::string why;
    static const char *names[] = {"?", "barrier", "clear_rtv", "copy_buf", "copy_t2b", "copy_b2t", "copy_t2t", "set_pso", "set_rts",
                                  "viewports", "scissors", "root_args", "draw", "heaps", "set_cpso", "croot_args", "dispatch", "ib",
                                  "vbs", "draw_idx", "blend", "stencil", "clear_dsv", "exec_indirect", "fill", "clear_uav", "peek"};
    for (int i = 0; i < 64; i++) {
      uint32_t n = g_pass_end_by[i].exchange(0);
      if (n) why += std::string(" ") + (i < 27 ? names[i] : "op" + std::to_string(i)) + "=" + std::to_string(n);
    }
    {
      std::string cw;
      for (int i = 0; i < 64; i++)
        if (uint32_t n = g_clear_why[i].exchange(0))
          cw += " " + (i == 63 ? std::string("rects/layers") : i == 62 ? std::string("other-pass") : i == 61 ? std::string("list-end")
                       : i < 27 ? std::string(names[i]) : "op" + std::to_string(i)) + "=" + std::to_string(n);
      if (!cw.empty()) BLOG("profile: clears flushed or immediate, by cause:%s; sharing a pass with another %u; rect clears drawn in the pass "
                            "that binds them %u", cw.c_str(), g_clears_batched.exchange(0), g_rect_clears_in_pass.exchange(0));
    }
    BLOG("profile: render passes ended by%s; barriers in passes: went on %u, ended (a target) %u, ended (UAV draws) %u",
         why.c_str(), g_pass_barrier_kept.exchange(0), g_pass_barrier_target.exchange(0), g_pass_barrier_uav.exchange(0));
    uint32_t e[6];
    for (int i = 0; i < 6; i++) e[i] = g_enc_start[i].exchange(0);
    BLOG("profile: encoders began: first of list %u, after an app barrier %u; with none: render->render %u, render->compute %u, "
         "compute->render %u, compute->compute %u; lists continuing a compute encoder %u; late-vertex passes %u (%u waited mid-pass)", e[0], e[1], e[2],
         e[3], e[4], e[5], g_lists_continued.exchange(0), g_late_passes.exchange(0), g_late_vs_barriers.exchange(0));
    BLOG("profile: lists ending in a render pass %u; next list's first pass on the same attachments, no clear, no barrier: %u; "
         "lists continuing a render pass %u (bar_merged %u)", g_render_list_ends.exchange(0), g_render_merge_candidates.exchange(0),
         g_render_lists_continued.exchange(0), g_render_bar_merged.exchange(0));
    std::string blocked;
    for (int i = 0; i < 64; i++)
      if (uint32_t n = g_render_block_op[i].exchange(0)) blocked += " op" + std::to_string(i) + "=" + std::to_string(n);
    BLOG("profile: render passes kept open at a list end %u, ended (UAV or no targets) %u; next list blocked by%s",
         g_render_kept.exchange(0), g_render_not_kept_uav.exchange(0), blocked.c_str());
    BLOG("profile: attachments stored %u; cleared later in the same list with no work in between %u, with work in between %u",
         g_att_stored.exchange(0), g_att_store_then_clear.exchange(0), g_att_store_then_clear_later.exchange(0));
    {
      uint64_t cs = g_cmp_bar_skipped.exchange(0), cc = g_cmp_bar_scoped.exchange(0);
      uint64_t so = g_stage_bar_overlap.exchange(0), sf = g_stage_bar_frag.exchange(0), fu = g_frag_uav_overlap.exchange(0);
      uint64_t cu = g_clear_uav_cs.exchange(0), ff = g_fill_u64_fast.exchange(0);
      uint64_t ef = g_ei_fused.exchange(0), cbh = g_copy_buf_hoisted.exchange(0), ld = g_tbdr_load_dc.exchange(0), sd = g_tbdr_store_dc.exchange(0);
      uint64_t ws = g_waits_skipped.exchange(0), wss = g_waits_self_skipped.exchange(0), cb = g_cb_batches.exchange(0), ccbs = g_cb_batched_cbs.exchange(0);
      uint64_t rr = g_rt_remapped.exchange(0);
      if (cs || cc || so || sf || cu || ff || ef || cbh || ld || sd || ws || cb || rr)
        BLOG("profile: phase3/4 opts: cmp_bar skipped=%llu scoped=%llu; stage_bar overlap=%llu frag_only=%llu (uav=%llu); "
             "clear_uav_cs=%llu fill_u64_fast=%llu; ei_fused=%llu copy_buf_hoisted=%llu; tbdr_dc load=%llu store=%llu; waits_skipped=%llu (self=%llu); cb_batch=%llu (%llu cbs); rt_remapped=%llu",
             (unsigned long long)cs, (unsigned long long)cc, (unsigned long long)so, (unsigned long long)sf, (unsigned long long)fu,
             (unsigned long long)cu, (unsigned long long)ff, (unsigned long long)ef, (unsigned long long)cbh, (unsigned long long)ld, (unsigned long long)sd,
             (unsigned long long)ws, (unsigned long long)wss, (unsigned long long)cb, (unsigned long long)ccbs, (unsigned long long)rr);
      uint64_t rd = g_ei_rej_disp.exchange(0), rc = g_ei_rej_cnt.exchange(0), rp = g_ei_rej_patch.exchange(0);
      uint64_t rm = g_ei_rej_mesh.exchange(0), rpr = g_ei_rej_pred.exchange(0), ra = g_ei_rej_align.exchange(0);
      if (rd || rc || rp || rm || rpr || ra)
        BLOG("profile: ei_direct rejects: dispatch=%llu count_va=%llu patches=%llu mesh=%llu pred=%llu align=%llu",
             (unsigned long long)rd, (unsigned long long)rc, (unsigned long long)rp,
             (unsigned long long)rm, (unsigned long long)rpr, (unsigned long long)ra);
    }
  }
  BLOG("profile %.1fs: %llu submits, GPU %.1f ms busy (%.0f%%), %llu encoders (%llu render), %llu barriers, %llu draws, "
       "%llu dispatches, %llu ExecuteIndirect (%llu commands), %llu clears as load actions; slowest submit %.1f ms: %s",
       now - t0, (unsigned long long)n, total * 1000, 100 * total / (now - t0), (unsigned long long)enc,
       (unsigned long long)renc, (unsigned long long)bar, (unsigned long long)draws, (unsigned long long)disp,
       (unsigned long long)ei, (unsigned long long)eic, (unsigned long long)dclr, worst * 1000, worst_what.c_str());
  total = worst = 0; n = enc = renc = bar = draws = disp = ei = eic = dclr = 0; t0 = now;
}

std::mutex &summaries_lock = *new std::mutex;
std::map<std::pair<Queue *, uint64_t>, std::string> summaries;

void dump_ei(Queue *q, uint64_t first, uint64_t last);
void dump_notes(Queue *q, uint64_t submit);
std::atomic<uint64_t> g_hud_draws{0}, g_hud_dispatches{0}, g_hud_encoders{0}, g_hud_render_encoders{0},
    g_hud_barriers{0}, g_hud_gpu_us{0}, g_hud_submits{0}, g_hud_submit_us{0}, g_hud_vram_bytes{0};
std::atomic<uint64_t> g_gap_us{0}, g_gap_cpu_us{0}, g_gap_n{0}, g_chunks{0};

namespace wake_prof {
struct Sig { uint64_t event, value; Queue *q; uint64_t submit; };
struct Wake { uint64_t event, value; double at; };
std::mutex &lock = *new std::mutex;
std::vector<Sig> &sigs = *new std::vector<Sig>;
std::vector<Wake> &wakes = *new std::vector<Wake>;
std::map<std::pair<Queue *, uint64_t>, double> &ends = *new std::map<std::pair<Queue *, uint64_t>, double>;
void note_signal(uint64_t event, uint64_t value, Queue *q) {
  std::lock_guard<std::mutex> g(lock);
  if (sigs.size() < 200000) sigs.push_back({event, value, q, q->submits});
}
void note_end(Queue *q, uint64_t submit, double end) {
  std::lock_guard<std::mutex> g(lock);
  if (ends.size() < 400000) ends[{q, submit}] = end;
}
void note_wake(uint64_t event, uint64_t value, double at) {
  std::lock_guard<std::mutex> g(lock);
  if (wakes.size() < 100000) wakes.push_back({event, value, at});
}

void take(double *avg_us, double *worst_us, uint64_t *n) {
  std::lock_guard<std::mutex> g(lock);
  double sum = 0, worst = 0;
  uint64_t cnt = 0;
  std::map<uint64_t, std::vector<const Sig *>> by_event;
  for (const Sig &x : sigs) by_event[x.event].push_back(&x);
  for (const Wake &w : wakes) {
    auto it = by_event.find(w.event);
    if (it == by_event.end()) continue;
    const Sig *best = nullptr;
    for (const Sig *x : it->second)
      if (x->value >= w.value && (!best || x->value < best->value)) best = x;
    if (!best) continue;
    auto e = ends.find({best->q, best->submit});
    if (e == ends.end()) continue;
    const double lat = w.at - e->second;
    if (lat < 0 || lat > 0.1) continue;
    sum += lat;
    worst = std::max(worst, lat);
    cnt++;
  }
  *avg_us = cnt ? sum / cnt * 1e6 : 0;
  *worst_us = worst * 1e6;
  *n = cnt;
  sigs.clear();
  wakes.clear();
  ends.clear();
}
}

namespace trace {
std::mutex &lock = *new std::mutex;
std::vector<std::string> &lines = *new std::vector<std::string>;
std::atomic<double> until{0};
std::atomic<bool> on{false};
double checked = 0;
void poll() {
  const double now = CACurrentMediaTime();
  if (now - checked < 0.5) return;
  checked = now;
  static const char *path = getenv("D3D12MTL_TRACE_FILE");
  if (!path) return;
  const double secs = live_value("D3D12MTL_TRACE", 0);
  static double armed_secs = 0;
  if (secs > 0 && armed_secs == 0 && !on) {
    armed_secs = secs;
    until = now + secs;
    on = true;
    BLOG("trace: recording %.1f s", secs);
  }
  if (secs == 0) armed_secs = 0;
  if (on && now > until) {
    on = false;
    std::lock_guard<std::mutex> g(lock);
    FILE *f = fopen(path, "w");
    if (f) {
      for (auto &l : lines) fprintf(f, "%s\n", l.c_str());
      fclose(f);
    }
    BLOG("trace: %zu events written to %s", lines.size(), path);
    lines.clear();
  }
}
void add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void add(const char *fmt, ...) {
  if (!on) return;
  char b[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> g(lock);
  if (lines.size() < 2000000) lines.push_back(b);
}
uint64_t tid() { uint64_t t; pthread_threadid_np(nullptr, &t); return t; }
}

std::mutex &g_pp_lock = *new std::mutex;
std::map<std::string, std::pair<double, uint64_t>> &g_pp = *new std::map<std::string, std::pair<double, uint64_t>>;
std::map<std::string, std::pair<double, uint64_t>> &g_pp_trans = *new std::map<std::string, std::pair<double, uint64_t>>;
double g_pp_total = 0;
void pass_profile_add(id<MTLDevice> mtl, id<MTL4CounterHeap> heap, uint32_t base,
                      const std::vector<uint32_t> &idx, const std::vector<std::string> &labels) {
  if (!heap || idx.size() < 2 || idx.size() != labels.size()) return;
  static const double freq = (double)[mtl queryTimestampFrequency];
  std::vector<uint64_t> t(idx.size(), 0);

  for (size_t k = 0; k < idx.size();) {
    size_t run = 1;
    while (k + run < idx.size() && idx[k + run] == idx[k] + run) run++;
    NSData *d = [heap resolveCounterRange:NSMakeRange(base + idx[k], run)];
    if (d && d.length >= run * 8) {
      const uint64_t *vals = static_cast<const uint64_t *>(d.bytes);
      for (size_t r = 0; r < run; r++) t[k + r] = vals[r];
    }
    k += run;
  }
  std::lock_guard<std::mutex> g(g_pp_lock);
  for (size_t k = 1; k < idx.size(); k++) {
    if (!t[k] || !t[k - 1] || t[k] < t[k - 1]) continue;
    const double s = (t[k] - t[k - 1]) / freq;
    if (s > 0.5) continue;
    auto &e = g_pp[labels[k]];
    e.first += s;
    e.second++;
    auto &tr = g_pp_trans[labels[k - 1] + " -> " + labels[k]];
    tr.first += s;
    tr.second++;
    g_pp_total += s;
  }
}

thread_local double t_encode_start = 0;
std::atomic<uint64_t> g_gap_encode_us{0};

std::atomic<uint64_t> g_gap_wait_us{0}, g_gap_present_us{0}, g_gap_other_us{0};
std::atomic<uint64_t> g_waits_met{0}, g_waits_pending{0};

struct FlightEntry {
  uint64_t submit = 0;
  void *queue = nullptr;
  double ts = 0;
  uint32_t draws = 0, dispatches = 0, barriers = 0, encoders = 0;
  std::string summary;
};
std::mutex &g_flight_lock = *new std::mutex;
FlightEntry g_flight[64];
uint64_t g_flight_n = 0;
void flight_record(Queue *q, uint64_t submit, const SubmitSummary *sum) {
  std::lock_guard<std::mutex> g(g_flight_lock);
  FlightEntry &e = g_flight[g_flight_n++ % 64];
  e.submit = submit; e.queue = q; e.ts = CACurrentMediaTime();
  e.draws = sum ? sum->draws : 0; e.dispatches = sum ? sum->dispatches : 0;
  e.barriers = sum ? sum->barriers : 0; e.encoders = sum ? sum->encoders : 0;
  e.summary = sum ? sum->str().substr(0, 400) : "(present)";
}
void flight_dump(Queue *q, uint64_t submit, NSError *err, double gpu_start, double gpu_end) {
  static std::atomic<int> dumped{0};
  if (dumped++ >= 3) return;
  const char *home = getenv("HOME");
  if (!home) return;
  std::string dir = std::string(home) + "/Library/Logs/d3d12mtl";
  mkdir(dir.c_str(), 0755);
  std::string path = dir + "/" + getprogname() + ".flight";
  FILE *f = fopen(path.c_str(), "a");
  if (!f) return;
  fprintf(f, "device: %s\nfailing submit %llu on queue %p: %s (%s %ld), GPU %.6f..%.6f\nlast submits (oldest first):\n",
          q->device->mtl.name.UTF8String, (unsigned long long)submit, (void *)q, err.localizedDescription.UTF8String,
          err.domain.UTF8String, (long)err.code, gpu_start, gpu_end);
  std::lock_guard<std::mutex> g(g_flight_lock);
  const uint64_t n = std::min<uint64_t>(g_flight_n, 64);
  for (uint64_t i = 0; i < n; i++) {
    const FlightEntry &e = g_flight[(g_flight_n - n + i) % 64];
    fprintf(f, "  #%llu queue %p t=%.6f draws %u dispatches %u barriers %u encoders %u: %s\n", (unsigned long long)e.submit, e.queue,
            e.ts, e.draws, e.dispatches, e.barriers, e.encoders, e.summary.c_str());
  }
  fprintf(f, "\n");
  fclose(f);
  BERR("GPU flight recorder written to %s", path.c_str());
}

MTL4CommitOptions *commit_options_impl(Queue *q, const SubmitSummary *sum = nullptr, bool present = false) {
  const double encode_start = t_encode_start;
  const bool after_wait = q->waited_since_commit.exchange(false);
  t_encode_start = CACurrentMediaTime();
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  uint64_t submit = q->submits + 1;
  if (sum) {
    std::lock_guard<std::mutex> g(summaries_lock);
    summaries[{q, submit}] = sum->str();
    if (submit > 300) summaries.erase(summaries.begin(), summaries.lower_bound({q, submit - 300}));
  }
  flight_record(q, submit, sum);
  SubmitSummary copy = sum ? *sum : SubmitSummary{};
  if (sum) {
    g_hud_draws += sum->draws;
    g_hud_dispatches += sum->dispatches;
    g_hud_encoders += sum->encoders;
    g_hud_render_encoders += sum->render_encoders;
    g_hud_barriers += sum->barriers;
  }
  if (q && q->device && q->device->mtl) {
    g_hud_vram_bytes.store(q->device->mtl.currentAllocatedSize, std::memory_order_relaxed);
    gpu_guard_check_wired_before_commit(q->device);
  }
  const double committed = CACurrentMediaTime();
  const uint64_t commit_id = ++q->commits_issued;
  gpu_guard_note_commit(q, commit_id, submit);
  trace::add("C %.6f %p %llu %.6f %llu", committed, (void *)q, (unsigned long long)commit_id, encode_start, (unsigned long long)trace::tid());
  std::vector<uint32_t> ts_idx;
  ts_idx.swap(t_ts_pending);
  id<MTLDevice> ts_mtl = q->device->mtl;
  id<MTL4CounterHeap> ts_heap = q->ts_slice.heap;
  const uint32_t ts_base = q->ts_slice.base;
  std::vector<std::string> ts_lbls;
  if (ts_idx.size() >= 2 && ts_heap) {
    ts_lbls.reserve(ts_idx.size());
    for (uint32_t idx : ts_idx)
      ts_lbls.push_back(idx < q->ts_labels.size() ? q->ts_labels[idx] : std::string());
  }
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
    q->commits_done++;
    trace::add("G %.6f %p %llu %.6f", fb.GPUStartTime, (void *)q, (unsigned long long)commit_id, fb.GPUEndTime);
    if (ts_idx.size() >= 2 && ts_heap) pass_profile_add(ts_mtl, ts_heap, ts_base, ts_idx, ts_lbls);
    if (fb.GPUEndTime > fb.GPUStartTime && fb.GPUEndTime - fb.GPUStartTime < 10.0) {
      g_hud_gpu_us += (uint64_t)((fb.GPUEndTime - fb.GPUStartTime) * 1e6);
      static const uint64_t ts_freq = [ts_mtl queryTimestampFrequency];
      q->last_gpu_end_ticks.store((uint64_t)(fb.GPUEndTime * (double)ts_freq), std::memory_order_relaxed);
      q->last_gpu_dur_ticks.store((uint64_t)((fb.GPUEndTime - fb.GPUStartTime) * (double)ts_freq), std::memory_order_relaxed);
    }

    {
      static std::mutex &m = *new std::mutex;
      static double last_end = 0;
      std::lock_guard<std::mutex> g(m);
      if (last_end > 0 && fb.GPUStartTime > last_end && fb.GPUStartTime - last_end < 1.0) {
        const double gap = fb.GPUStartTime - last_end;
        g_gap_us += (uint64_t)(gap * 1e6);
        g_gap_n++;
        const double not_cpu = committed > last_end ? std::max(0.0, gap - (committed - last_end)) : gap;
        (after_wait ? g_gap_wait_us : present ? g_gap_present_us : g_gap_other_us) += (uint64_t)(not_cpu * 1e6);
        if (committed > last_end) {
          g_gap_cpu_us += (uint64_t)(std::min(gap, committed - last_end) * 1e6);

          if (encode_start > 0) g_gap_encode_us += (uint64_t)(std::min(gap, std::max(0.0, committed - std::max(last_end, encode_start))) * 1e6);
        }
      }
      last_end = std::max(last_end, fb.GPUEndTime);
    }
    if (profile_on()) {
      profile_record(fb.GPUEndTime - fb.GPUStartTime, copy);
      wake_prof::note_end(q, submit, fb.GPUEndTime);
    }
    static std::atomic<int> errors{0}, slow{0};
    if (!fb.error && fb.GPUStartTime > 0.0 && fb.GPUEndTime - fb.GPUStartTime > 1.0 && slow++ < 20) {
      std::string what;
      {
        std::lock_guard<std::mutex> g(summaries_lock);
        auto it = summaries.find({q, submit});
        if (it != summaries.end()) what = it->second.substr(0, 300);
      }
      BERR("slow submit %llu on queue %p: GPU time %.3f s; %s", (unsigned long long)submit, (void *)q,
           fb.GPUEndTime - fb.GPUStartTime, what.c_str());
      dump_ei(q, submit, submit);
    }
    if (fb.error) flight_dump(q, submit, fb.error, fb.GPUStartTime, fb.GPUEndTime);
    if (fb.error && errors++ < 20) {
      std::string what;
      {
        std::lock_guard<std::mutex> g(summaries_lock);
        auto it = summaries.find({q, submit});
        if (it != summaries.end()) what = it->second;
      }
      BERR("GPU error on queue %p submit %llu: %s (code %ld), GPU time %.3f s; %s", (void *)q, (unsigned long long)submit,
           fb.error.localizedDescription.UTF8String, (long)fb.error.code, fb.GPUEndTime - fb.GPUStartTime, what.c_str());
      dump_ei(q, submit, submit);
      dump_notes(q, submit);
    }
    gpu_guard_note_complete(q, commit_id, fb.error);
  }];
  return o;
}

std::atomic<uint64_t> g_zero_flushes{0}, g_zero_wait_us{0}, g_submit_us{0}, g_submits{0};

static void prune_already_cleared_zero_pending(Device *d, const d3dmtl_stream *streams, uint32_t count) {
  static const bool enabled = !getenv("D3D12MTL_LAZY_ZERO") || atoi(getenv("D3D12MTL_LAZY_ZERO")) != 0;
  if (!enabled || !streams || !count) return;
  std::lock_guard<std::mutex> g(d->zero_lock);
  if (d->zero_pending.empty()) return;
  std::unordered_set<const void *> cleared;
  bool stop = false;
  for (uint32_t si = 0; si < count && !stop; si++) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>((uintptr_t)streams[si].data);
    const uint8_t *end = p + streams[si].size;
    while (p + sizeof(d3dmtl_cmd_header) <= end) {
      auto *h = reinterpret_cast<const d3dmtl_cmd_header *>(p);
      if (h->size < sizeof(d3dmtl_cmd_header) || p + h->size > end) break;
      switch (h->op) {
      case D3DMTL_CMD_CLEAR_RTV: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_clear_rtv *>(h);
        if (c->num_rects == 0 && c->level == 0 && c->slice == 0 && c->texture)
          cleared.insert((__bridge const void *)borrow<id<MTLTexture>>(c->texture));
        break;
      }
      case D3DMTL_CMD_CLEAR_DSV: {
        auto *c = reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(h);
        if (c->num_rects == 0 && c->dsv.level == 0 && c->dsv.slice == 0 && c->dsv.texture) {
          id<MTLTexture> t = borrow<id<MTLTexture>>(c->dsv.texture);
          const bool need_d = has_depth(t.pixelFormat), need_s = has_stencil(t.pixelFormat);
          const bool clr_d = (c->flags & D3DMTL_CLEAR_DEPTH) != 0;
          const bool clr_s = (c->flags & D3DMTL_CLEAR_STENCIL) != 0;
          if ((!need_d || clr_d) && (!need_s || clr_s)) cleared.insert((__bridge const void *)t);
        }
        break;
      }
      case D3DMTL_CMD_DRAW:
      case D3DMTL_CMD_DRAW_INDEXED:
      case D3DMTL_CMD_DISPATCH:
      case D3DMTL_CMD_DISPATCH_RAYS:
      case D3DMTL_CMD_DISPATCH_MESH:
      case D3DMTL_CMD_EXECUTE_INDIRECT:
      case D3DMTL_CMD_COPY_BUFFER:
      case D3DMTL_CMD_COPY_TEX_TO_BUF:
      case D3DMTL_CMD_COPY_BUF_TO_TEX:
      case D3DMTL_CMD_COPY_TEX_TO_TEX:
      case D3DMTL_CMD_RESOLVE:
      case D3DMTL_CMD_RESOLVE_FEEDBACK:
      case D3DMTL_CMD_CLEAR_UAV:
        stop = true;
        break;
      default:
        break;
      }
      if (stop) break;
      p += h->size;
    }
  }
  if (cleared.empty()) return;
  d->zero_pending.erase(
      std::remove_if(d->zero_pending.begin(), d->zero_pending.end(),
                     [&](id<MTLTexture> t) {
                       return t && t.mipmapLevelCount == 1 && t.arrayLength == 1 && t.depth == 1 &&
                              cleared.count((__bridge const void *)t) != 0;
                     }),
      d->zero_pending.end());
  if (d->zero_pending.empty() && d->a64_init_pending.empty())
    d->zero_has_pending.store(false, std::memory_order_release);
}

void zero_new_textures(Device *d, Queue *q) {
  std::lock_guard<std::mutex> sg(d->zero_submit_lock);
  std::vector<id<MTLTexture>> list;
  std::vector<Device::A64HeaderInit> a64_list;
  {
    std::lock_guard<std::mutex> g(d->zero_lock);
    list.swap(d->zero_pending);
    a64_list.swap(d->a64_init_pending);
    d->zero_has_pending.store(false, std::memory_order_release);
  }
  if (list.empty() && a64_list.empty()) {
    const uint64_t cur_serial = d->zero_serial.load(std::memory_order_acquire);
    if (q && d->zero_event && q->zero_waited < cur_serial) {
      if (q->deferred.empty()) [q->mtl waitForEvent:d->zero_event value:cur_serial];
      else q->pending_waits.push_back({d->zero_event, cur_serial});
      q->zero_waited = cur_serial;
    } else if (!q && d->zero_event && cur_serial && d->zero_event.signaledValue < cur_serial) {
      if (![d->zero_event waitUntilSignaledValue:cur_serial timeoutMS:10000]) BERR("zeroing new textures timed out");
    }
    return;
  }
  double t0 = CACurrentMediaTime();
  struct Timer { double t0; ~Timer() { g_zero_wait_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6); g_zero_flushes++; } } timer{t0};
  if (!d->zero_queue) {
    d->zero_queue = [d->mtl newMTL4CommandQueue];
    [d->zero_queue addResidencySet:d->residency];
    d->zero_event = [d->mtl newSharedEvent];
  }
  const uint64_t completed = d->zero_event.signaledValue;
  size_t slot_idx = Device::kZeroSlots;
  size_t oldest_idx = 0;
  for (size_t i = 0; i < Device::kZeroSlots; i++) {
    if (d->zero_slots[i].done_at <= completed) {
      slot_idx = i;
      break;
    }
    if (d->zero_slots[i].done_at < d->zero_slots[oldest_idx].done_at) oldest_idx = i;
  }
  if (slot_idx == Device::kZeroSlots) {
    slot_idx = oldest_idx;
    if (![d->zero_event waitUntilSignaledValue:d->zero_slots[slot_idx].done_at timeoutMS:10000])
      BERR("zeroing new textures timed out");
  }
  auto &slot = d->zero_slots[slot_idx];
  if (!slot.alloc) {
    slot.alloc = [d->mtl newCommandAllocator];
  } else {
    id<MTL4CommandAllocator> prev_alloc = slot.alloc;
    slot.alloc = recycle_allocator(d->mtl, prev_alloc);
    if (slot.alloc != prev_alloc && prev_alloc) async_release_objc(std::vector<id>{prev_alloc});
  }
  id<MTL4CommandBuffer> cb = [d->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:slot.alloc];
  if (!a64_list.empty()) {
    const size_t need = a64_list.size() * 16;
    if (!slot.hdr_scratch || slot.hdr_scratch.length < need) {
      if (slot.hdr_scratch) {
        d->remove(slot.hdr_scratch);
        async_release_objc(std::vector<id>{slot.hdr_scratch});
      }
      slot.hdr_scratch = [d->mtl newBufferWithLength:std::max<size_t>(need, 4096)
                                            options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      d->add(slot.hdr_scratch);
    }
    uint32_t *hdr = static_cast<uint32_t *>(slot.hdr_scratch.contents);
    id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
    for (size_t i = 0; i < a64_list.size(); i++) {
      hdr[i * 4 + 0] = a64_list[i].pitch;
      hdr[i * 4 + 1] = a64_list[i].slice_pitch;
      hdr[i * 4 + 2] = 0;
      hdr[i * 4 + 3] = 0;

      [enc copyFromBuffer:slot.hdr_scratch sourceOffset:i * 16 toBuffer:a64_list[i].buf destinationOffset:0 size:16];
      if (a64_list[i].size > 16) [enc fillBuffer:a64_list[i].buf range:NSMakeRange(16, a64_list[i].size - 16) value:0];
    }
    [enc endEncoding];
  }
  for (id<MTLTexture> t : list) {
    for (NSUInteger level = 0; level < t.mipmapLevelCount; level++) {
      MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
      NSUInteger layers = t.textureType == MTLTextureType3D ? std::max<NSUInteger>(1, t.depth >> level) : t.arrayLength;
      if (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray) layers *= 6;
      if (has_depth(t.pixelFormat) || has_stencil(t.pixelFormat)) {
        if (has_depth(t.pixelFormat)) {
          pass.depthAttachment.texture = t;
          pass.depthAttachment.level = level;
          pass.depthAttachment.loadAction = MTLLoadActionClear;
          pass.depthAttachment.storeAction = MTLStoreActionStore;
          pass.depthAttachment.clearDepth = 0.0;
        }
        if (has_stencil(t.pixelFormat)) {
          pass.stencilAttachment.texture = t;
          pass.stencilAttachment.level = level;
          pass.stencilAttachment.loadAction = MTLLoadActionClear;
          pass.stencilAttachment.storeAction = MTLStoreActionStore;
          pass.stencilAttachment.clearStencil = 0;
        }
      } else {
        pass.colorAttachments[0].texture = t;
        pass.colorAttachments[0].level = level;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
      }
      if (layers > 1) pass.renderTargetArrayLength = layers;
      id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
      g_enc_site[11]++;
      [enc endEncoding];
    }
  }
  [cb endCommandBuffer];
  d->commit_residency();
  const uint64_t next_serial = d->zero_serial.fetch_add(1, std::memory_order_acq_rel) + 1;
  id<MTL4CommandBuffer> cbs[] = {cb};
  [d->zero_queue commit:cbs count:1];
  [d->zero_queue signalEvent:d->zero_event value:next_serial];
  note_mtl_signal(d->zero_event, next_serial);
  slot.done_at = next_serial;
  if (q) {
    if (q->deferred.empty()) [q->mtl waitForEvent:d->zero_event value:next_serial];
    else q->pending_waits.push_back({d->zero_event, next_serial});
    q->zero_waited = next_serial;
  } else {
    if (![d->zero_event waitUntilSignaledValue:next_serial timeoutMS:10000]) BERR("zeroing new textures timed out");
  }
}

namespace {
const char *const g_live_path = [] {
  const char *p = getenv("D3D12MTL_LIVE_FILE");
  return (p && p[0]) ? p : nullptr;
}();
std::mutex &g_live_lock = *new std::mutex;
std::map<std::string, std::string> &g_live = *new std::map<std::string, std::string>;
std::atomic<uint64_t> g_live_gen{1};
std::atomic<uint64_t> g_live_next_check_ns{0};
struct timespec g_live_mtime = {};
bool g_live_loaded_once = false;

void live_refresh_locked() {
  if (!g_live_path) return;
  struct stat st;
  if (stat(g_live_path, &st) != 0) return;
  if (g_live_loaded_once &&
      st.st_mtimespec.tv_sec == g_live_mtime.tv_sec &&
      st.st_mtimespec.tv_nsec == g_live_mtime.tv_nsec)
    return;
  g_live_mtime = st.st_mtimespec;
  g_live_loaded_once = true;
  FILE *f = fopen(g_live_path, "r");
  if (!f) return;
  g_live.clear();
  char line[256];
  std::string all;
  while (fgets(line, sizeof(line), f)) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
    size_t eq = l.find('=');
    if (eq == std::string::npos || l[0] == '#') continue;
    g_live[l.substr(0, eq)] = l.substr(eq + 1);
    all += l + " ";
  }
  fclose(f);
  g_live_gen.fetch_add(1, std::memory_order_release);
  BLOG("live settings: %s", all.c_str());
}

void live_maybe_refresh() {
  if (!g_live_path) return;
  const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint64_t next = g_live_next_check_ns.load(std::memory_order_relaxed);
  if (now_ns < next) return;
  if (!g_live_next_check_ns.compare_exchange_strong(next, now_ns + 500000000ULL, std::memory_order_acq_rel))
    return;
  std::lock_guard<std::mutex> g(g_live_lock);
  live_refresh_locked();
}

struct LiveSlot {
  const char *key;
  double def;
  double val;
};
struct LiveTls {
  uint64_t gen = 0;
  uint32_t ticks = 63;
  LiveSlot slots[128] = {};
};

double live_value_impl(const char *name, double def) {
  thread_local LiveTls tls;
  if (g_live_path && (++tls.ticks & 63u) == 0u) live_maybe_refresh();
  const uint64_t gen = g_live_gen.load(std::memory_order_acquire);
  if (tls.gen != gen) {
    memset(tls.slots, 0, sizeof(tls.slots));
    tls.gen = gen;
  }
  const uintptr_t h = (uintptr_t)name;
  const size_t base = ((h >> 3) ^ (h >> 10)) & 127u;
  size_t empty_idx = 128u;
  for (size_t i = 0; i < 16; ++i) {
    const size_t idx = (base + i) & 127u;
    const LiveSlot &s = tls.slots[idx];
    if (!s.key) {
      empty_idx = idx;
      break;
    }
    if (s.key == name && s.def == def) return s.val;
  }
  double val = def;
  bool found = false;
  if (g_live_path) {
    std::lock_guard<std::mutex> g(g_live_lock);
    if (!g_live_loaded_once) live_refresh_locked();
    auto it = g_live.find(name);
    if (it != g_live.end()) {
      val = atof(it->second.c_str());
      found = true;
    }
  }
  if (!found) {
    const char *e = getenv(name);
    if (e) val = atof(e);
  }
  const uint64_t gen2 = g_live_gen.load(std::memory_order_acquire);
  if (tls.gen != gen2) {
    memset(tls.slots, 0, sizeof(tls.slots));
    tls.gen = gen2;
    empty_idx = base;
  }
  if (empty_idx < 128u) tls.slots[empty_idx] = {name, def, val};
  return val;
}

std::string live_tag_impl() {
  if (!g_live_path) return "";
  live_maybe_refresh();
  std::lock_guard<std::mutex> g(g_live_lock);
  if (!g_live_loaded_once) live_refresh_locked();
  auto it = g_live.find("tag");
  return it == g_live.end() ? "" : " [" + it->second + "]";
}
}

static bool qos_steering_off() {
  static const bool off = getenv("D3D12MTL_QOS") && atoi(getenv("D3D12MTL_QOS")) == 0;
  return off;
}

static void ensure_foreground_task_policy() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (qos_steering_off()) return;
    task_category_policy_data_t cat = {TASK_FOREGROUND_APPLICATION};
    kern_return_t kr1 = task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY, (task_policy_t)&cat, TASK_CATEGORY_POLICY_COUNT);
    task_qos_policy qpol = {LATENCY_QOS_TIER_0, THROUGHPUT_QOS_TIER_0};
    kern_return_t kr2 = task_policy_set(mach_task_self(), TASK_BASE_QOS_POLICY, (task_policy_t)&qpol, TASK_QOS_POLICY_COUNT);
    BLOG("task QoS policy: foreground=%d latency/throughput_tier0=%d", (int)kr1, (int)kr2);
  });
}

static void promote_critical_game_thread(const char *role) {
  static thread_local bool done = false;
  if (done) return;
  done = true;
  ensure_foreground_task_policy();
  qos_class_t before = qos_class_self();
  const bool off = qos_steering_off();
  int rc = off ? -1 : pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  pthread_override_t ov = off ? nullptr : pthread_override_qos_class_start_np(pthread_self(), QOS_CLASS_USER_INTERACTIVE, 0);
  if (!off) {
    thread_background_policy_data_t bg = {0};
    thread_port_t self_port = mach_thread_self();
    thread_policy_set(self_port, THREAD_BACKGROUND_POLICY, (thread_policy_t)&bg, THREAD_BACKGROUND_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(), self_port);
  }
  int policy = 0, rc2 = -1;
  sched_param sp = {};
  pthread_getschedparam(pthread_self(), &policy, &sp);
  int prio_before = sp.sched_priority;
  if (!off) {
    sp.sched_priority = sched_get_priority_max(policy);
    rc2 = pthread_setschedparam(pthread_self(), policy, &sp);
  }
  static std::atomic<int> promo_logs{0};
  if (promo_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
    BLOG("%s thread %p: QoS was %#x, %s (set_rc %d, override %s); sched policy %d priority %d -> %d (rc %d)",
         role ? role : "game", (void *)pthread_self(), (unsigned)before,
         off ? "left alone" : "user-interactive P-core", rc, ov ? "on" : "off",
         policy, prio_before, sp.sched_priority, rc2);
  }
}

static bool is_system_helper_thread(const char *name) {
  if (!name || !*name) return false;

  static const char *const kPrefixes[] = {
      "com.apple.", "CVDisplayLink", "caulk", "AURemoteIO", "HALC", "MTL", "gputools", "org.khronos.",
      "d3d12mtl.", "tessera.", "winecoreaudio", "winebus",
  };
  for (const char *p : kPrefixes)
    if (strncmp(name, p, strlen(p)) == 0) return true;
  if (strstr(name, "-compile") != nullptr) return true;
  return false;
}

static std::mutex &pcore_ov_lock() { static auto *m = new std::mutex; return *m; }
static std::unordered_map<uint64_t, pthread_override_t> &pcore_overrides() {
  static auto *m = new std::unordered_map<uint64_t, pthread_override_t>;
  return *m;
}

static void sweep_game_threads_to_pcores() {
  if (qos_steering_off() || live_value("D3D12MTL_PCORE_QOS", 1.0) <= 0.0) return;
  static std::atomic<double> last_sweep{0.0};
  const double now = CACurrentMediaTime();
  double prev = last_sweep.load(std::memory_order_relaxed);
  if (now - prev < 2.0 || !last_sweep.compare_exchange_strong(prev, now, std::memory_order_relaxed))
    return;

  ensure_foreground_task_policy();

  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || !threads) return;

  unsigned newly_promoted = 0;
  size_t total_promoted = 0;
  {
    std::lock_guard<std::mutex> g(pcore_ov_lock());
    auto &overrides = pcore_overrides();

    std::unordered_set<uint64_t> live_tids;
    live_tids.reserve(count);
    for (mach_msg_type_number_t i = 0; i < count; i++) {
      pthread_t pt = pthread_from_mach_thread_np(threads[i]);
      if (pt) {
        uint64_t tid = 0;
        if (pthread_threadid_np(pt, &tid) == 0 && tid != 0) live_tids.insert(tid);
      }
    }
    for (auto it = overrides.begin(); it != overrides.end();) {
      if (!live_tids.count(it->first)) {
        if (it->second) pthread_override_qos_class_end_np(it->second);
        it = overrides.erase(it);
      } else {
        ++it;
      }
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) {
      pthread_t pt = pthread_from_mach_thread_np(threads[i]);
      if (pt && pt != pthread_self()) {
        uint64_t tid = 0;
        if (pthread_threadid_np(pt, &tid) == 0 && tid != 0 && !overrides.count(tid) && overrides.size() < 256) {
          char tname[64] = {};
          pthread_getname_np(pt, tname, sizeof(tname));
          if (!is_system_helper_thread(tname)) {
            qos_class_t qcls = QOS_CLASS_UNSPECIFIED;
            int rel = 0;
            pthread_get_qos_class_np(pt, &qcls, &rel);
            int pol = 0;
            sched_param sp = {};
            pthread_getschedparam(pt, &pol, &sp);

            if (qcls == QOS_CLASS_BACKGROUND || qcls == QOS_CLASS_UTILITY || qcls == QOS_CLASS_DEFAULT ||
                qcls == QOS_CLASS_UNSPECIFIED || sp.sched_priority < 37) {
              thread_background_policy_data_t bg = {0};
              thread_policy_set(threads[i], THREAD_BACKGROUND_POLICY, (thread_policy_t)&bg, THREAD_BACKGROUND_POLICY_COUNT);
              if (pthread_override_t ov = pthread_override_qos_class_start_np(pt, QOS_CLASS_USER_INITIATED, 0)) {
                overrides.emplace(tid, ov);
                newly_promoted++;
              }
              if (sp.sched_priority > 0 && sp.sched_priority < 37) {
                sp.sched_priority = std::min(sched_get_priority_max(pol), 37);
                pthread_setschedparam(pt, pol, &sp);
              }
            }
          }
        }
      }
      mach_port_deallocate(mach_task_self(), threads[i]);
    }
    total_promoted = overrides.size();
  }
  vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_act_t));
  if (newly_promoted > 0)
    BLOG("P-core QoS sweep: promoted %u game worker thread%s off E-cores -> user-initiated (tracked %zu/%u live)",
         newly_promoted, newly_promoted == 1 ? "" : "s", total_promoted, (unsigned)count);
}

static bool needs_zero_textures(Device *d, Queue *q) {
  if (d->zero_has_pending.load(std::memory_order_acquire)) return true;
  return d->zero_event && q->zero_waited < d->zero_serial.load(std::memory_order_acquire);
}

uint32_t queue_submit(d3dmtl_queue_submit *a) {
  promote_critical_game_thread("submit");
  Queue *q = que(a->queue);
  std::lock_guard<QueueMutex> g(q->lock);
  struct Timer {
    double t0 = CACurrentMediaTime();
    ~Timer() {
      const uint64_t us = (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
      g_submit_us += us;
      g_submits++;
      g_hud_submit_us.fetch_add(us, std::memory_order_relaxed);
      g_hud_submits.fetch_add(1, std::memory_order_relaxed);
    }
  } timer;
  q->device->last_submit_time.store(timer.t0, std::memory_order_relaxed);
  t_encode_start = timer.t0;
  trace::poll();
  trace::add("S %.6f %p %u %llu", timer.t0, (void *)q, a->count, (unsigned long long)trace::tid());
  q->throttle();
  const auto *in_streams = reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams);
  pso_promote_stream_batch(in_streams, a->count);
  dead_draw_elide_streams(in_streams, a->count);
  uint64_t stream_bytes = 1;
  for (uint32_t i = 0; i < a->count; i++) stream_bytes += reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams)[i].size;
  const double chunk_us = live_value_impl("D3D12MTL_CHUNK_US", -1.0);
  const int batch_max = cb_batch_limit();
  flush_queue_deferred_locked(q, false);
  bool can_open_batch = open_cb_merge_on() && batch_max > 1 && !sync_all() && chunk_us < 0 &&
                        !pass_profile_on(nullptr) && q->deferred.empty() && stream_bytes <= (512u * 1024u);
  if (can_open_batch && !q->pending_waits.empty()) {
    bool any_unmet = false;
    for (const auto &w : q->pending_waits) {
      if (!skip_met_waits_on() || w.ev.signaledValue < w.val) { any_unmet = true; break; }
    }
    if (any_unmet) {
      can_open_batch = false;
    } else {
      g_waits_skipped += q->pending_waits.size();
      q->pending_waits.clear();
    }
  }
  if (can_open_batch) {
    if (!q->batched_cbs.empty()) flush_batched_cbs_locked(q);
    if (needs_zero_textures(q->device, q)) {
      flush_batched_cbs_locked(q);
      d3d12mtl::tessera_flight_log(d3d12mtl::FLIGHT_SUBMIT, a->count, (uint64_t)(uintptr_t)q, q->submits);
      prune_already_cleared_zero_pending(q->device, reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams), a->count);
      zero_new_textures(q->device, q);
    }
    auto *ob = static_cast<OpenBatch *>(q->open_batch);
    if (!ob) {
      id<MTL4CommandAllocator> alloc = q->acquire_batch_allocator();
      id<MTL4CommandBuffer> cb = [q->device->mtl newCommandBuffer];
      [cb beginCommandBufferWithAllocator:alloc];
      ob = new OpenBatch(q, alloc, 0, cb);
      q->open_batch = ob;
      g_open_batch_count.fetch_add(1, std::memory_order_release);
      g_batched_oldest_t.store(CACurrentMediaTime(), std::memory_order_relaxed);
      q->has_batched.store(true, std::memory_order_release);
    }
    auto *streams = reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams);
    double tr = CACurrentMediaTime();
    for (uint32_t i = 0; i < a->count; i++)
      ob->replayer.stream(reinterpret_cast<const uint8_t *>((uintptr_t)streams[i].data), streams[i].size, true,
                          streams + i + 1, a->count - i - 1);
    g_replay_us += (uint64_t)((CACurrentMediaTime() - tr) * 1e6);
    const bool cb_replaced = (ob->replayer.command_buffer() != ob->cb);
    if (cb_replaced) ob->cb = ob->replayer.command_buffer();
    q->submits++;
    ob->last_submit_id = q->submits;
    ob->submit_count++;
    const bool early_kick = ll_early_kick_on();
    const uint32_t eff_submits = early_kick ? std::min<uint32_t>((uint32_t)batch_max, 4u) : (uint32_t)batch_max;
    const uint32_t eff_encoders = early_kick ? 20u : 64u;
    const uint32_t eff_draws = early_kick ? 500u : 1400u;
    const double eff_age_s = early_kick ? 0.0010 : (pacing_heavy_gpu() ? 0.0015 : 0.0040);
    const uint32_t hard_submits = early_kick ? std::min<uint32_t>((uint32_t)std::max(batch_max, 48), 16u) : (uint32_t)std::max(batch_max, 48);
    const uint32_t hard_encoders = early_kick ? 48u : 160u;
    const uint32_t hard_draws = early_kick ? 1200u : 3500u;
    if (cb_replaced ||
        (!ob->replayer.has_deferred_rt_end_bar() &&
         (ob->submit_count >= eff_submits || ob->sum.encoders >= eff_encoders || ob->sum.draws >= eff_draws ||
          (ob->sum.encoders > 0 && (CACurrentMediaTime() - ob->open_t0) >= eff_age_s))) ||
        ob->submit_count >= hard_submits ||
        ob->sum.encoders >= hard_encoders || ob->sum.draws >= hard_draws) {
      double tc = CACurrentMediaTime();
      flush_batched_cbs_locked(q);
      g_commit_us += (uint64_t)((CACurrentMediaTime() - tc) * 1e6);
    }
    if (q->pressure_trim.exchange(false, std::memory_order_acq_rel) ||
        (++q->trim_tick & 15u) == 0u || q->allocators.size() > 96 || q->chunks.size() > 64) {
      q->trim_chunks();
      reap_graves(q->device);
    }
    if (nanite_check()) nanite_scan_done();
    if (trace_sync_impl()) BLOG("queue %p submit %llu (%u lists, open-batch)", (void *)q, (unsigned long long)q->submits, a->count);
    return D3DMTL_OK;
  }
  if (q->open_batch) flush_batched_cbs_locked(q);
  uint64_t alloc_peak = 0;
  id<MTL4CommandAllocator> cur_alloc = q->acquire_allocator(stream_bytes, &alloc_peak);
  id<MTL4CommandBuffer> cb = [q->device->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:cur_alloc];
  d3d12mtl::tessera_flight_log(d3d12mtl::FLIGHT_SUBMIT, a->count, (uint64_t)(uintptr_t)q, q->submits);
  prune_already_cleared_zero_pending(q->device, reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams), a->count);
  zero_new_textures(q->device, q);
  SubmitSummary sum;
  {
    Uploader up(q);
    auto *streams = reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams);
    double tr = CACurrentMediaTime();
    Replayer r(q, cb, up, &sum);

    if (chunk_us >= 0 || sync_all()) flush_queue_deferred_locked(q, true);
    bool can_chunk = q->deferred.empty();
    if (can_chunk) {
      for (const auto &w : q->pending_waits)
        if (!shared_event_is_shared_obj(w.ev) && !is_event_queued_or_signaled(w.ev, w.val)) { can_chunk = false; break; }
    }
    if (chunk_us >= 0 || can_chunk) {
      r.chunk_us = chunk_us;
      r.chunk_t0 = CACurrentMediaTime();
      r.flush = [q, &cur_alloc, &alloc_peak](id<MTL4CommandBuffer> done) -> id<MTL4CommandBuffer> {
        if (!q->pending_waits.empty()) {
          flush_batched_cbs_locked(q);
          for (const auto &w : q->pending_waits) [q->mtl waitForEvent:w.ev value:w.val];
          q->pending_waits.clear();
        }
        [done endCommandBuffer];
        q->device->commit_residency();
        id<MTL4CommandBuffer> cbs[] = {done};
        [q->mtl commit:cbs count:1 options:commit_options_impl(q)];
        q->submits++;
        [q->mtl signalEvent:q->timeline value:q->submits];
        q->release_allocator(cur_alloc, q->submits, alloc_peak);
        alloc_peak = 0;
        g_chunks++;
        cur_alloc = q->acquire_allocator();
        id<MTL4CommandBuffer> next = [q->device->mtl newCommandBuffer];
        [next beginCommandBufferWithAllocator:cur_alloc];
        return next;
      };
    }
    for (uint32_t i = 0; i < a->count; i++)
      r.stream(reinterpret_cast<const uint8_t *>((uintptr_t)streams[i].data), streams[i].size, i + 1 < a->count,
               streams + i + 1, a->count - i - 1);
    cb = r.command_buffer();
    q->wi_carry = r.take_markers();
    g_replay_us += (uint64_t)((CACurrentMediaTime() - tr) * 1e6);
  }
  double tc = CACurrentMediaTime();
  [cb endCommandBuffer];
  q->device->commit_residency();
  q->submits++;
  q->release_allocator(cur_alloc, q->submits, alloc_peak);
  flush_queue_deferred_locked(q, false);
  bool waits_ready = q->deferred.empty();
  if (waits_ready) {
    for (const auto &w : q->pending_waits)
      if (!shared_event_is_shared_obj(w.ev) && !is_event_queued_or_signaled(w.ev, w.val)) { waits_ready = false; break; }
  }
  const bool has_pass_prof = !t_ts_pending.empty();
  if (waits_ready || sync_all()) {
    bool emitted_wait = false;
    for (const auto &w : q->pending_waits) {
      if (!sync_all() && skip_met_waits_on() && w.ev.signaledValue >= w.val) { g_waits_skipped++; continue; }
      if (!emitted_wait) { flush_batched_cbs_locked(q); emitted_wait = true; }
      [q->mtl waitForEvent:w.ev value:w.val];
    }
    q->pending_waits.clear();
    if (batch_max > 1 && !sync_all() && !has_pass_prof) {
      if (q->batched_cbs.empty()) g_batched_oldest_t.store(CACurrentMediaTime(), std::memory_order_relaxed);
      q->batched_cbs.push_back({cb, q->submits});
      q->has_batched.store(true, std::memory_order_release);
      q->batched_draws += sum.draws;
      q->batched_dispatches += sum.dispatches;
      q->batched_encoders += sum.encoders;
      const bool early_kick = ll_early_kick_on();
      const int cb_lim = early_kick ? std::min(batch_max, 4) : batch_max;
      const uint32_t cb_enc_lim = early_kick ? 16u : 48u;
      const uint32_t cb_draw_lim = early_kick ? 400u : 1000u;
      if ((int)q->batched_cbs.size() >= cb_lim || q->batched_encoders >= cb_enc_lim || q->batched_draws >= cb_draw_lim)
        flush_batched_cbs_locked(q);
    } else {
      flush_batched_cbs_locked(q);
      if (gpu_guard_tripped()) {
        q->timeline.signaledValue = q->submits;
        note_mtl_signal(q->timeline, q->submits);
      } else {
        MTL4CommitOptions *opts = commit_options_impl(q, &sum);
        id<MTL4CommandBuffer> cbs[] = {cb};
        [q->mtl commit:cbs count:1 options:opts];
        [q->mtl signalEvent:q->timeline value:q->submits];
        note_mtl_signal(q->timeline, q->submits);
      }
    }
  } else {
    flush_batched_cbs_locked(q);
    MTL4CommitOptions *opts = commit_options_impl(q, &sum);
    static std::atomic<int> def_logged{0};
    if (def_logged++ < 20)
      BLOG("queue %p deferring submit %llu until un-queued fence wait is signalled", (void *)q, (unsigned long long)q->submits);
    q->deferred.push_back({cb, opts, q->submits, std::move(q->pending_waits), nil, 0});
    q->pending_waits.clear();
    g_deferred_items.fetch_add(1, std::memory_order_release);
  }
  g_commit_us += (uint64_t)((CACurrentMediaTime() - tc) * 1e6);
  if (q->pressure_trim.exchange(false, std::memory_order_acq_rel) ||
      (++q->trim_tick & 15u) == 0u || q->allocators.size() > 96 || q->chunks.size() > 64) {
    q->trim_chunks();
    reap_graves(q->device);
  }
  if (nanite_check()) nanite_scan_done();
  if (sync_all()) [q->timeline waitUntilSignaledValue:q->submits timeoutMS:20000];
  if (trace_sync_impl()) BLOG("queue %p submit %llu (%u lists)", (void *)q, (unsigned long long)q->submits, a->count);
  return D3DMTL_OK;
}

struct QueueSyncNote { Queue *q; uint64_t event, value, submits_then; bool wait; };
std::mutex &g_sync_lock = *new std::mutex;
std::vector<QueueSyncNote> g_sync_notes;
std::vector<Queue *> g_queues;
void note_sync(Queue *q, uint64_t event, uint64_t value, bool wait) {
  std::lock_guard<std::mutex> g(g_sync_lock);
  if (std::find(g_queues.begin(), g_queues.end(), q) == g_queues.end()) g_queues.push_back(q);
  g_sync_notes.push_back({q, event, value, q->submits, wait});
  if (g_sync_notes.size() > 64) g_sync_notes.erase(g_sync_notes.begin());
}
extern std::mutex &summaries_lock;
extern std::map<std::pair<Queue *, uint64_t>, std::string> summaries;

void dump_ei(Queue *q, uint64_t first, uint64_t last) {
  if (!q->ei_stats) return;
  const uint32_t *st = (const uint32_t *)q->ei_stats.contents;
  std::vector<std::pair<uint32_t, uint32_t>> big;
  for (uint32_t i = 0; i < Queue::kEiSlots; i++)
    if (q->ei_info[i].submit >= first && q->ei_info[i].submit <= last) big.push_back({st[i * 4], i});
  std::sort(big.rbegin(), big.rend());
  for (size_t j = 0; j < big.size() && j < 8; j++) {
    uint32_t i = big[j].second;
    const auto &e = q->ei_info[i];
    BERR("    indirect in submit %llu: pso #%u kind %u, max work %u (%s), active %u of %u, dropped %u",
         (unsigned long long)e.submit, e.pso, e.kind, st[i * 4], e.kind == 2 ? "thread groups" : "vertices x instances",
         st[i * 4 + 1], e.max_count, st[i * 4 + 2]);
  }
}

void dump_notes(Queue *q, uint64_t submit) {
  std::lock_guard<std::mutex> g(g_sync_lock);
  for (auto &n : g_sync_notes)
    if (n.q == q && n.submits_then + 3 >= submit && n.submits_then < submit)
      BERR("    before it: queue %s event %llx %s %llu (after submit %llu)", n.wait ? "waits for" : "signals",
           (unsigned long long)n.event, n.wait ? ">=" : "=", (unsigned long long)n.value, (unsigned long long)n.submits_then);
}

void dump_sync(uint64_t event) {
  std::lock_guard<std::mutex> g(g_sync_lock);
  for (Queue *q : g_queues) {
    uint64_t done = q->timeline.signaledValue;
    BERR("  queue %p: %llu submits, GPU done with %llu", (void *)q, (unsigned long long)q->submits, (unsigned long long)done);
    std::lock_guard<std::mutex> g2(summaries_lock);
    for (uint64_t k = done + 1; k <= done + 2 && k <= q->submits; k++) {
      auto it = summaries.find({q, k});
      if (it != summaries.end()) BERR("    stuck submit %llu: %s", (unsigned long long)k, it->second.substr(0, 900).c_str());
    }
    dump_ei(q, done + 1, done + 2);
  }
  for (auto &n : g_sync_notes)
    if (n.event == event || n.wait)
      BERR("  queue %p %s event %llx %s %llu (after its submit %llu)%s", (void *)n.q, n.wait ? "waits for" : "signals",
           (unsigned long long)n.event, n.wait ? ">=" : "=", (unsigned long long)n.value, (unsigned long long)n.submits_then,
           n.event == event ? "  <- this event" : "");
}

uint32_t queue_signal(d3dmtl_queue_event *a) {
  Queue *q = que(a->queue);
  bool signaled_now = false;
  {
    std::lock_guard<QueueMutex> g(q->lock);
    note_sync(q, a->event, a->value, false);
    if (profile_on()) wake_prof::note_signal(a->event, a->value, q);
    trace::add("Q %.6f %p %llx %llu %llu", CACurrentMediaTime(), (void *)q, (unsigned long long)a->event, (unsigned long long)a->value,
               (unsigned long long)q->commits_issued.load());
    id<MTLSharedEvent> ev = resolve_event(a->event);
    const void *ek = (__bridge const void *)ev;
    auto &sv = q->self_signaled[ek];
    if (a->value > sv) sv = a->value;
    if (cb_batch_limit() > 1 && (!q->batched_cbs.empty() || q->open_batch != nullptr) && q->deferred.empty() && q->pending_waits.empty() &&
        g_deferred_items.load(std::memory_order_acquire) == 0 && !sync_all() && !shared_event_is_shared(a->event)) {
      if (!q->batched_signals.empty() && q->batched_signals.back().ev == ev) {
        if (a->value > q->batched_signals.back().val) q->batched_signals.back().val = a->value;
      } else {
        q->batched_signals.push_back({ev, a->value});
        g_batched_sig_count.fetch_add(1, std::memory_order_release);
      }
      note_mtl_signal(ev, a->value);
      if (trace_sync_impl()) BLOG("queue %p batched signal event %llx = %llu", (void *)q, (unsigned long long)a->event, (unsigned long long)a->value);
      return D3DMTL_OK;
    }
    if (nanite_mgr()) {
      NaniteSignalPriv *pv = nanite_priv(q, true);
      if (pv->inflight.load(std::memory_order_acquire) != 0 || nanite_pending(q)) {
        flush_queue_deferred_locked(q, true);
        std::vector<Queue::BatchedSig> single = {{ev, a->value}};
        if (emit_nanite_signals_locked(q, single)) {
          if (trace_sync_impl()) BLOG("queue %p signal event %llx = %llu", (void *)q, (unsigned long long)a->event, (unsigned long long)a->value);
          return D3DMTL_OK;
        }
      }
    }
    flush_batched_cbs_locked(q);
    flush_queue_deferred_locked(q, false);
    bool waits_ready = q->deferred.empty();
    if (waits_ready) {
      for (const auto &w : q->pending_waits)
        if (!shared_event_is_shared_obj(w.ev) && !is_event_queued_or_signaled(w.ev, w.val)) { waits_ready = false; break; }
    }
    if (waits_ready) {
      for (const auto &w : q->pending_waits) {
        if (skip_met_waits_on() && w.ev.signaledValue >= w.val) { g_waits_skipped++; continue; }
        [q->mtl waitForEvent:w.ev value:w.val];
      }
      q->pending_waits.clear();
      [q->mtl signalEvent:ev value:a->value];
      note_mtl_signal(ev, a->value);
      signaled_now = true;
    } else {
      q->deferred.push_back({nil, nil, 0, std::move(q->pending_waits), ev, a->value});
      q->pending_waits.clear();
      g_deferred_items.fetch_add(1, std::memory_order_release);
    }
    if (trace_sync_impl()) BLOG("queue %p signal event %llx = %llu", (void *)q, (unsigned long long)a->event, (unsigned long long)a->value);
  }
  if (signaled_now) wake_deferred_queues();
  return D3DMTL_OK;
}

bool flush_batched_cbs_locked(Queue *q) {
  if (!q->open_batch && q->batched_cbs.empty() && q->batched_signals.empty()) return false;
  if (q->open_batch) {
    auto *ob = static_cast<OpenBatch *>(q->open_batch);
    q->open_batch = nullptr;
    g_open_batch_count.fetch_sub(1, std::memory_order_release);
    ob->replayer.finish(true);
    q->wi_carry = ob->replayer.take_markers();
    id<MTL4CommandBuffer> cb = ob->replayer.command_buffer();
    [cb endCommandBuffer];
    q->device->commit_residency();
    if (gpu_guard_tripped()) {
      q->timeline.signaledValue = ob->last_submit_id;
      note_mtl_signal(q->timeline, ob->last_submit_id);
    } else {
      MTL4CommitOptions *opts = commit_options_impl(q, &ob->sum);
      id<MTL4CommandBuffer> cbs[] = {cb};
      [q->mtl commit:cbs count:1 options:opts];
      [q->mtl signalEvent:q->timeline value:ob->last_submit_id];
      note_mtl_signal(q->timeline, ob->last_submit_id);
    }
    q->release_allocator(ob->alloc, ob->last_submit_id, ob->alloc_peak);
    ob->up.set_done_at(ob->last_submit_id);
    g_cb_batches++;
    g_cb_batched_cbs += ob->submit_count;
    delete ob;
  }
  if (!q->batched_cbs.empty()) {
    std::vector<id<MTL4CommandBuffer>> cbs;
    cbs.reserve(q->batched_cbs.size());
    for (const auto &b : q->batched_cbs) cbs.push_back(b.cb);
    const uint64_t last_id = q->batched_cbs.back().submit_id;
    SubmitSummary agg;
    agg.draws = (uint32_t)q->batched_draws;
    agg.dispatches = (uint32_t)q->batched_dispatches;
    agg.encoders = (uint32_t)q->batched_encoders;
    q->device->commit_residency();
    if (gpu_guard_tripped()) {
      q->timeline.signaledValue = last_id;
      note_mtl_signal(q->timeline, last_id);
    } else {
      MTL4CommitOptions *opts = commit_options_impl(q, &agg);
      [q->mtl commit:cbs.data() count:cbs.size() options:opts];
      [q->mtl signalEvent:q->timeline value:last_id];
      note_mtl_signal(q->timeline, last_id);
    }
    g_cb_batches++;
    g_cb_batched_cbs += cbs.size();
    q->batched_cbs.clear();
    q->batched_draws = q->batched_dispatches = q->batched_encoders = 0;
  }
  bool had_sigs = false;
  if (!q->batched_signals.empty()) {
    std::vector<Queue::BatchedSig> sigs = std::move(q->batched_signals);
    const uint32_t nsig = (uint32_t)sigs.size();
    q->batched_signals.clear();
    g_batched_sig_count.fetch_sub(nsig, std::memory_order_release);
    if (!emit_nanite_signals_locked(q, sigs)) {
      for (const auto &s : sigs) {
        [q->mtl signalEvent:s.ev value:s.val];
        note_mtl_signal(s.ev, s.val);
      }
      had_sigs = true;
    }
  }
  q->has_batched.store(false, std::memory_order_release);
  return had_sigs;
}

uint32_t queue_wait(d3dmtl_queue_event *a) {
  Queue *q = que(a->queue);
  id<MTLSharedEvent> ev = resolve_event(a->event);

  {
    std::lock_guard<QueueMutex> g(q->lock);
    if (q->deferred.empty()) {
      if (ev.signaledValue >= a->value && skip_met_waits_on()) {
        note_sync(q, a->event, a->value, true);
        g_waits_met++;
        g_waits_skipped++;
        if (trace_sync_impl()) BLOG("queue %p wait event %llx >= %llu (already met %llu, skipped)", (void *)q,
                                    (unsigned long long)a->event, (unsigned long long)a->value, (unsigned long long)ev.signaledValue);
        return D3DMTL_OK;
      }
      if (skip_self_wait_on()) {
        auto it = q->self_signaled.find((__bridge const void *)ev);
        if (it != q->self_signaled.end() && it->second >= a->value) {
          note_sync(q, a->event, a->value, true);
          g_waits_met++;
          g_waits_skipped++;
          g_waits_self_skipped++;
          if (trace_sync_impl()) BLOG("queue %p wait event %llx >= %llu (self-signaled %llu, skipped)", (void *)q,
                                      (unsigned long long)a->event, (unsigned long long)a->value, (unsigned long long)it->second);
          return D3DMTL_OK;
        }
      }
    }
  }
  if (g_batched_sig_count.load(std::memory_order_acquire) > 0 || g_open_batch_count.load(std::memory_order_acquire) > 0)
    flush_all_batched_cbs();
  std::lock_guard<QueueMutex> g(q->lock);
  note_sync(q, a->event, a->value, true);
  if (ev.signaledValue < a->value) {
    static std::atomic<int> n{0};
    if (n++ < 50)
      BLOG("queue %p waits (GPU) for event %llx >= %llu, now %llu, before its submit %llu", (void *)q,
           (unsigned long long)a->event, (unsigned long long)a->value, (unsigned long long)ev.signaledValue,
           (unsigned long long)q->submits + 1);
  }
  const bool met = ev.signaledValue >= a->value;
  (met ? g_waits_met : g_waits_pending)++;
  if (met && q->deferred.empty() && skip_met_waits_on()) {
    g_waits_skipped++;
    if (trace_sync_impl()) BLOG("queue %p wait event %llx >= %llu (already met %llu, skipped)", (void *)q,
                                (unsigned long long)a->event, (unsigned long long)a->value, (unsigned long long)ev.signaledValue);
    return D3DMTL_OK;
  }
  flush_batched_cbs_locked(q);
  q->pending_waits.push_back({ev, a->value});
  q->waited_since_commit = true;
  if (trace_sync_impl()) BLOG("queue %p wait event %llx >= %llu (now %llu)", (void *)q, (unsigned long long)a->event, (unsigned long long)a->value,
                         (unsigned long long)ev.signaledValue);
  return D3DMTL_OK;
}

uint32_t event_destroy(d3dmtl_handle h) {
  if (h) {
    id<MTLSharedEvent> cur_ev = resolve_event(h);
    shared_event_on_destroy(h, cur_ev);
    {
      std::lock_guard<std::mutex> g(g_event_redir_lock);
      g_event_redir.erase(h);
    }
    std::lock_guard<std::mutex> lg(g_live_queues_lock);
    for (Queue *q : g_live_queues) {
      std::lock_guard<QueueMutex> ql(q->lock);
      q->self_signaled.erase((const void *)(uintptr_t)h);
      if (cur_ev) q->self_signaled.erase((__bridge const void *)cur_ev);
    }
  }
  release(h);
  return D3DMTL_OK;
}

uint32_t event_create(d3dmtl_event_create *a) {
  id<MTLDevice> mdev = dev(a->device)->mtl;
  if (!g_event_mtl_device) g_event_mtl_device = mdev;
  id<MTLSharedEvent> e = [mdev newSharedEvent];
  if (!e) return D3DMTL_E_FAIL;
  e.signaledValue = a->initial_value;
  note_mtl_signal(e, a->initial_value, true);
  a->event = retain(e);
  return D3DMTL_OK;
}

uint32_t event_value(d3dmtl_event_op *a) {
  const double poll_flush_s = pacing_heavy_gpu() ? 0.0 : (ll_early_kick_on() ? 0.0005 : 0.002);
  if ((g_batched_sig_count.load(std::memory_order_acquire) > 0 || g_open_batch_count.load(std::memory_order_acquire) > 0) &&
      CACurrentMediaTime() - g_batched_oldest_t.load(std::memory_order_relaxed) >= poll_flush_s)
    flush_all_batched_cbs();
  a->value = resolve_event(a->event).signaledValue;
  return D3DMTL_OK;
}

uint32_t event_signal_cpu(d3dmtl_event_op *a) {
  if (g_batched_sig_count.load(std::memory_order_acquire) > 0 || g_open_batch_count.load(std::memory_order_acquire) > 0)
    flush_all_batched_cbs();
  id<MTLSharedEvent> e = resolve_event(a->event);
  if (!shared_event_is_shared(a->event) &&
      (a->value < e.signaledValue || (a->value != UINT64_MAX && is_event_queued_or_signaled(e, a->value + 1)))) {
    id<MTLDevice> mdev = e.device ? e.device : g_event_mtl_device;
    id<MTLSharedEvent> fresh = mdev ? [mdev newSharedEvent] : nil;
    if (fresh) {
      fresh.signaledValue = a->value;
      {
        std::lock_guard<std::mutex> g(g_event_redir_lock);
        g_event_redir[a->event] = fresh;
      }
      e = fresh;
    } else {
      e.signaledValue = a->value;
    }
  } else {
    e.signaledValue = a->value;
  }
  note_mtl_signal(e, a->value, true);
  {
    std::lock_guard<std::mutex> lg(g_live_queues_lock);
    for (Queue *q : g_live_queues) {
      std::lock_guard<QueueMutex> ql(q->lock);
      auto it = q->self_signaled.find((__bridge const void *)e);
      if (it != q->self_signaled.end() && it->second > a->value) it->second = a->value;
    }
  }
  if (trace_sync_impl()) BLOG("CPU signal event %llx = %llu", (unsigned long long)a->event, (unsigned long long)a->value);
  wake_deferred_queues();
  return D3DMTL_OK;
}

uint32_t event_wait_cpu(d3dmtl_event_op *a) {
  id<MTLSharedEvent> e = resolve_event(a->event);
  const uint64_t target = a->value;
  if (e.signaledValue < target &&
      (g_batched_sig_count.load(std::memory_order_acquire) > 0 || g_open_batch_count.load(std::memory_order_acquire) > 0))
    flush_all_batched_cbs();
  uint64_t timeout = a->timeout_ms;
  const bool blocked = (profile_on() || trace::on) && e.signaledValue < target;
  const double w0 = blocked ? CACurrentMediaTime() : 0.0;

  if (e.signaledValue < target && timeout > 0) {
    const double spin_us = std::clamp(live_value_impl("D3D12MTL_FENCE_SPIN_US", 350.0), 0.0, 2000.0);
    if (spin_us > 0.0) {
      static const mach_timebase_info_data_t tb = []() {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
      }();
      const uint64_t spin_ticks = tb.numer ? (uint64_t)((spin_us * 1000.0) * (double)tb.denom / (double)tb.numer) : 0ull;
      const uint64_t deadline = mach_approximate_time() + spin_ticks;
      uint32_t iters = 0;
      while (e.signaledValue < target) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
        if ((++iters & 31u) == 0u && mach_approximate_time() >= deadline) break;
      }
      if (e.signaledValue >= target) {
        if (blocked) {
          const double w1 = CACurrentMediaTime();
          wake_prof::note_wake(a->event, target, w1);
          trace::add("W %.6f %llx %llu %.6f %llu", w0, (unsigned long long)a->event, (unsigned long long)target, w1, (unsigned long long)trace::tid());
        }
        a->value = e.signaledValue;
        return D3DMTL_OK;
      }
    }
  }
  if (timeout == UINT64_MAX) {
    int seconds = 0;
    while (![e waitUntilSignaledValue:target timeoutMS:1000])
      if (++seconds == 10 || (trace_sync_impl() && seconds == 3))
      {
        BERR("CPU wait for event %llx >= %llu has taken %d s (value is %llu)", (unsigned long long)a->event,
             (unsigned long long)target, seconds, (unsigned long long)e.signaledValue);
        if (seconds == 10) dump_sync(a->event);
      }
    a->value = e.signaledValue;
    return D3DMTL_OK;
  }
  const bool ok = [e waitUntilSignaledValue:target timeoutMS:timeout];
  if (ok && blocked) {
    const double w1 = CACurrentMediaTime();
    wake_prof::note_wake(a->event, target, w1);
    trace::add("W %.6f %llx %llu %.6f %llu", w0, (unsigned long long)a->event, (unsigned long long)target, w1, (unsigned long long)trace::tid());
  }
  a->value = e.signaledValue;
  return ok ? D3DMTL_OK : D3DMTL_E_TIMEOUT;
}

}

namespace d3d12mtl::backend {
std::atomic<uint64_t> g_allocators_dropped{0};
uint64_t allocator_cap() { return (uint64_t)(live_value_impl("D3D12MTL_ALLOC_CAP_MB", 96) * 1048576.0); }
uint64_t allocator_pool_cap() {
  static const double def_mb = []() -> double {
    uint64_t mem_bytes = 0;
    size_t mem_sz = sizeof(mem_bytes);
    if (sysctlbyname("hw.memsize", &mem_bytes, &mem_sz, nullptr, 0) == 0 &&
        mem_bytes > 0 && mem_bytes <= (16ull << 30))
      return 128.0;
    return 256.0;
  }();
  return (uint64_t)(live_value_impl("D3D12MTL_ALLOC_POOL_MB", def_mb) * 1048576.0);
}
bool allocator_fit() { return live_value_impl("D3D12MTL_ALLOC_FIT", 1) != 0; }
std::atomic<uint64_t> g_mem_lib_bytes{0}, g_mem_lib_evicted{0};
uint64_t lib_cache_cap() { return (uint64_t)(live_value_impl("D3D12MTL_LIB_CACHE_MB", 32) * 1048576.0); }
std::atomic<uint64_t> g_residency_us{0}, g_residency_commits{0}, g_throttle_us{0}, g_replay_us{0}, g_commit_us{0};

uint64_t gpu_chunks() { return g_chunks.exchange(0); }
void fence_wake_stats(double *avg_us, double *worst_us, uint64_t *n) { wake_prof::take(avg_us, worst_us, n); }
double live_value(const char *name, double def) { return live_value_impl(name, def); }
void trace_present(Queue *q, double t_wait0, double t_wait1) {
  trace::add("P %.6f %p %llu %.6f", t_wait0, (void *)q, (unsigned long long)q->commits_issued.load(), t_wait1);
}
std::string live_tag() { return live_tag_impl(); }
std::string pass_profile_report(double frames) {
  if (const uint64_t qn = g_queries.exchange(0))
    BLOG("occlusion queries: %.1f a frame, %.1f passes split for them, %.1f resolves", qn / std::max(1.0, frames),
         g_query_splits.exchange(0) / std::max(1.0, frames), g_query_resolves.exchange(0) / std::max(1.0, frames));
  if (const uint64_t fnn = g_fill_n.exchange(0))
    BLOG("query resolves (FILL_U64): %.1f a frame (%.1f written by the CPU), %.0f KB a frame", fnn / std::max(1.0, frames),
         g_fill_cpu.exchange(0) / std::max(1.0, frames), g_fill_bytes.exchange(0) / 1024.0 / std::max(1.0, frames));
  {
    std::lock_guard<std::mutex> g(g_dl_lock);
    if (!g_dl.empty()) {
      std::vector<std::pair<uint64_t, std::string>> v;
      for (auto &e : g_dl) v.push_back({e.second, e.first});
      std::sort(v.rbegin(), v.rend());
      std::string out;
      for (size_t i = 0; i < v.size() && i < 8; i++)
        out += "\n  " + std::to_string((unsigned long long)(v[i].first / std::max(1.0, frames))) + " a frame: " + v[i].second;
      BLOG("depth-only passes loading depth:%s", out.c_str());
      g_dl.clear();
    }
    if (!g_rc.empty()) {
      std::vector<std::pair<uint64_t, std::string>> v;
      for (auto &e : g_rc) v.push_back({e.second, e.first});
      std::sort(v.rbegin(), v.rend());
      std::string out;
      for (size_t i = 0; i < v.size() && i < 10; i++)
        out += "\n  " + std::to_string(v[i].first / std::max(1.0, frames)) + " a frame: " + v[i].second;
      BLOG("clears with rects or layers (next pass binds the target: %.1f a frame):%s", g_rc_next_binds.exchange(0) / std::max(1.0, frames), out.c_str());
      g_rc.clear();
    }
  }
  {
    std::string es;
    for (int i = 0; i < 12; i++)
      if (const uint64_t v = g_enc_site[i].exchange(0)) {
        char b[64];
        snprintf(b, sizeof(b), " %s %.1f;", kEncSiteName[i], v / std::max(1.0, frames));
        es += b;
      }
    if (!es.empty()) BLOG("encoders a frame by site:%s", es.c_str());
  }
  {
    const double invf = 1.0 / std::max(1.0, frames);
    const uint64_t qall = g_q_bar_all.exchange(0);
    const uint64_t qfrag = g_q_bar_frag.exchange(0);
    const uint64_t qsc = g_q_bar_scoped.exchange(0);
    const uint64_t tbdr_ld = g_tbdr_load_dc.exchange(0);
    const uint64_t tbdr_st = g_tbdr_store_dc.exchange(0);
    const uint64_t csc = g_cmp_bar_scoped.load(std::memory_order_relaxed);
    const uint64_t csk = g_cmp_bar_skipped.load(std::memory_order_relaxed);
    const uint64_t clb = g_clears_batched.load(std::memory_order_relaxed);
    uint64_t vp_pooled = 0, vp_obj = 0;
    view_pool_stats(&vp_pooled, &vp_obj);
    uint32_t ch_heaps = 0, ch_units = 0;
    {
      std::lock_guard<std::mutex> g(g_sync_lock);
      if (!g_queues.empty() && g_queues[0] && g_queues[0]->device)
        g_queues[0]->device->counter_pool.stats(&ch_heaps, &ch_units);
    }
    if (qall || qfrag || qsc || tbdr_ld || tbdr_st || vp_pooled || vp_obj || ch_heaps) {
      BLOG("encstats: qbar_all=%.1f/f qbar_scoped=%.1f/f qbar_frag=%.1f/f tbdr_dc=%llu/%llu cmp_scoped=%llu cmp_skipped=%llu clears_folded=%llu views=%llu(pool)/%llu(obj) counter_heaps=%u/%u(%u slices)",
           qall * invf, qsc * invf, qfrag * invf, (unsigned long long)tbdr_ld, (unsigned long long)tbdr_st,
           (unsigned long long)csc, (unsigned long long)csk, (unsigned long long)clb,
           (unsigned long long)vp_pooled, (unsigned long long)vp_obj, ch_heaps, CounterHeapPool::kMaxHeaps, ch_units);
    }
  }
  if (const uint64_t u = g_ei_unhoisted.exchange(0)) BLOG("indirect draws with a pre-pass encoder of their own: %.1f a frame", u / std::max(1.0, frames));

  if (getenv("D3D12MTL_EI_STATS")) {
    std::vector<Queue *> qs;
    { std::lock_guard<std::mutex> g(g_sync_lock); qs = g_queues; }
    for (Queue *q : qs) {
      uint64_t done = q->timeline.signaledValue;
      BLOG("indirect stats, queue %p (submits %llu..%llu):", (void *)q, (unsigned long long)(done > 30 ? done - 30 : 0), (unsigned long long)done);
      dump_ei(q, done > 30 ? done - 30 : 0, done);
    }
  }
  std::lock_guard<std::mutex> g(g_pp_lock);
  if (g_pp.empty()) return "";
  std::vector<std::pair<double, std::string>> v;
  for (auto &e : g_pp) v.push_back({e.second.first, e.first + " x" + std::to_string((unsigned long long)(e.second.second / std::max(1.0, frames)))});
  std::sort(v.rbegin(), v.rend());
  char b[256];
  snprintf(b, sizeof(b), "pass profile: %.2f ms of encoders a frame; top:", g_pp_total * 1000 / std::max(1.0, frames));
  std::string r = b;
  for (size_t i = 0; i < v.size() && i < 25; i++) {
    snprintf(b, sizeof(b), "\n  %6.2f ms  %s", v[i].first * 1000 / std::max(1.0, frames), v[i].second.c_str());
    r += b;
  }
  if (!g_pp_trans.empty()) {
    std::vector<std::pair<double, std::string>> tv;
    for (auto &e : g_pp_trans) tv.push_back({e.second.first, e.first + " x" + std::to_string((unsigned long long)(e.second.second / std::max(1.0, frames)))});
    std::sort(tv.rbegin(), tv.rend());
    r += "\n  top transitions:";
    for (size_t i = 0; i < tv.size() && i < 8; i++) {
      snprintf(b, sizeof(b), "\n    %6.2f ms  %s", tv[i].first * 1000 / std::max(1.0, frames), tv[i].second.c_str());
      r += b;
    }
    g_pp_trans.clear();
  }
  g_pp.clear();
  g_pp_total = 0;
  return r;
}
uint64_t gpu_gap_encode_us() { return g_gap_encode_us.exchange(0); }
void gpu_wait_counts(uint64_t *met, uint64_t *pending) { *met = g_waits_met.exchange(0); *pending = g_waits_pending.exchange(0); }
void gpu_gap_kinds(uint64_t *wait_us, uint64_t *present_us, uint64_t *other_us) {
  *wait_us = g_gap_wait_us.exchange(0);
  *present_us = g_gap_present_us.exchange(0);
  *other_us = g_gap_other_us.exchange(0);
}
void gpu_gap_stats(uint64_t *gap_us, uint64_t *cpu_us, uint64_t *n) {
  *gap_us = g_gap_us.exchange(0);
  *cpu_us = g_gap_cpu_us.exchange(0);
  *n = g_gap_n.exchange(0);
}

void hud_gpu_stats(uint64_t *draws, uint64_t *dispatches, uint64_t *encoders, uint64_t *gpu_us) {
  *draws = g_hud_draws.exchange(0);
  *dispatches = g_hud_dispatches.exchange(0);
  *encoders = g_hud_encoders.exchange(0);
  *gpu_us = g_hud_gpu_us.exchange(0);
}

void hud_opt_stats(HudOptStats *out) {
  if (!out) return;
  out->draws = g_hud_draws.exchange(0, std::memory_order_relaxed);
  out->dispatches = g_hud_dispatches.exchange(0, std::memory_order_relaxed);
  out->encoders = g_hud_encoders.exchange(0, std::memory_order_relaxed);
  out->render_encoders = g_hud_render_encoders.exchange(0, std::memory_order_relaxed);
  out->barriers = g_hud_barriers.exchange(0, std::memory_order_relaxed);
  out->gpu_us = g_hud_gpu_us.exchange(0, std::memory_order_relaxed);
  out->submits = g_hud_submits.exchange(0, std::memory_order_relaxed);
  out->submit_us = g_hud_submit_us.exchange(0, std::memory_order_relaxed);
  out->vram_bytes = g_hud_vram_bytes.load(std::memory_order_relaxed);
  out->lib_bytes = g_mem_lib_bytes.load(std::memory_order_relaxed);
}

void cpu_stats(uint64_t *zf, uint64_t *zw, uint64_t *su, uint64_t *sn) {
  *zf = g_zero_flushes.exchange(0); *zw = g_zero_wait_us.exchange(0); *su = g_submit_us.exchange(0); *sn = g_submits.exchange(0);
}

void flush_queue_waits_now(Queue *q) { flush_queue_deferred_locked(q, true); }
void flush_batched_cbs(Queue *q) {
  if (!q || !q->has_batched.load(std::memory_order_acquire)) return;
  bool woke = false;
  {
    std::lock_guard<QueueMutex> g(q->lock);
    woke = flush_batched_cbs_locked(q);
  }
  if (woke) wake_deferred_queues();
}
MTL4CommitOptions *commit_options(Queue *q) {
  flush_queue_deferred_locked(q, true);
  return commit_options_impl(q, nullptr, true);
}
bool trace_sync() { return trace_sync_impl(); }
void dump_sync_state(uint64_t event) { dump_sync(event); }
void flush_zero_pending(Device *d) { zero_new_textures(d, nullptr); }

}

extern "C" void d3d12mtl_set_host_hooks(const d3d12mtl_host_hooks *hooks) {
  g_host_hooks = hooks && hooks->version == 1 ? hooks : nullptr;
}

extern "C" uint32_t d3d12mtl_backend_call(uint32_t code, void *params) {
  @autoreleasepool {
    switch (code) {
    case D3DMTL_CALL_DEVICE_CREATE: return device_create((d3dmtl_device_create *)params);
    case D3DMTL_CALL_DEVICE_DESTROY: {
      Device *d = dev(((d3dmtl_handle_arg *)params)->handle);
      depth_bounds_device_cleanup(d);
      sidecar_device_cleanup(d);
      atomic64_device_cleanup(d);
      feedback_device_cleanup(d);
      vrs_device_cleanup(d);
      tess_ref_device_cleanup(d);
      memory_keeper_destroy_device(d);
      rt_pool_shutdown_device(d);
      delete d;
      return D3DMTL_OK;
    }
    case D3DMTL_CALL_QUEUE_CREATE: return queue_create((d3dmtl_queue_create *)params);
    case D3DMTL_CALL_QUEUE_DESTROY: return queue_destroy((d3dmtl_handle_arg *)params);
    case D3DMTL_CALL_QUEUE_SUBMIT: return queue_submit((d3dmtl_queue_submit *)params);
    case D3DMTL_CALL_QUEUE_SIGNAL: promote_critical_game_thread("render-signal"); return queue_signal((d3dmtl_queue_event *)params);
    case D3DMTL_CALL_QUEUE_WAIT: return queue_wait((d3dmtl_queue_event *)params);
    case D3DMTL_CALL_BUFFER_CREATE: return buffer_create((d3dmtl_buffer_create *)params);
    case D3DMTL_CALL_HEAP_CREATE: return heap_create((d3dmtl_heap_create *)params);
    case D3DMTL_CALL_TEXTURE_SIZE: {
      auto *t = (d3dmtl_texture_create *)params;
      t->heap_size = UINT64_MAX;
      return texture_create(t);
    }
    case D3DMTL_CALL_TEXTURE_CREATE: return texture_create((d3dmtl_texture_create *)params);
    case D3DMTL_CALL_TEXTURE_WRITE_SUBRESOURCE: return texture_write_subresource((d3dmtl_texture_subresource_io *)params);
    case D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE: return texture_read_subresource((d3dmtl_texture_subresource_io *)params);
    case D3DMTL_CALL_SIDECAR_REGISTER: return sidecar_register_call((const d3dmtl_sidecar_register *)params);
    case D3DMTL_CALL_RESOURCE_DESTROY: return resource_destroy((d3dmtl_resource_destroy *)params);
    case D3DMTL_CALL_EVENT_CREATE: return event_create((d3dmtl_event_create *)params);
    case D3DMTL_CALL_EVENT_DESTROY: return event_destroy(((d3dmtl_handle_arg *)params)->handle);
    case D3DMTL_CALL_EVENT_VALUE: return event_value((d3dmtl_event_op *)params);
    case D3DMTL_CALL_EVENT_SIGNAL_CPU: return event_signal_cpu((d3dmtl_event_op *)params);
    case D3DMTL_CALL_EVENT_WAIT_CPU: promote_critical_game_thread("fence-wait"); return event_wait_cpu((d3dmtl_event_op *)params);
    case D3DMTL_CALL_EVENT_EXPORT_SHARED: {
      auto *ex = (d3dmtl_shared_event_export *)params;
      return shared_event_export(dev(ex->device), ex, resolve_event(ex->event));
    }
    case D3DMTL_CALL_EVENT_OPEN_SHARED: {
      auto *op = (d3dmtl_shared_event_open *)params;
      id<MTLSharedEvent> ev = nil;
      uint32_t st = shared_event_open(dev(op->device), op, &ev);
      if (st != D3DMTL_OK || !ev) return st ? st : D3DMTL_E_FAIL;
      if (!g_event_mtl_device) g_event_mtl_device = dev(op->device)->mtl;
      op->event = retain(ev);
      shared_event_mark(op->event, ev);
      return D3DMTL_OK;
    }
    case D3DMTL_CALL_TEXTURE_EXPORT_SHARED: {
      auto *ex = (d3dmtl_shared_texture_export *)params;
      return shared_texture_export(dev(ex->device), ex, borrow<id<MTLTexture>>(ex->texture));
    }
    case D3DMTL_CALL_TEXTURE_OPEN_SHARED: {
      auto *op = (d3dmtl_shared_texture_open *)params;
      id<MTLTexture> tex = nil;
      uint32_t st = shared_texture_open(dev(op->device), op, &tex);
      if (st != D3DMTL_OK || !tex) return st ? st : D3DMTL_E_FAIL;
      op->texture = retain(tex);
      return D3DMTL_OK;
    }
    case D3DMTL_CALL_ON12_EXPORT_RESOURCE: {
      auto *ex = (d3dmtl_on12_export_resource *)params;
      id obj = ex->is_buffer ? (id)borrow<id<MTLBuffer>>(ex->resource) : (id)borrow<id<MTLTexture>>(ex->resource);
      return on12_export_resource(dev(ex->device), ex, obj);
    }
    case D3DMTL_CALL_ON12_EXPORT_FENCE: {
      auto *ex = (d3dmtl_on12_export_fence *)params;
      return on12_export_fence(dev(ex->device), ex, resolve_event(ex->event));
    }
    case D3DMTL_CALL_WAIT_VBLANK: {
      const uint32_t timeout_ms = params ? *(const uint32_t *)params : 50u;
      return vblank_wait_next(timeout_ms);
    }
    case D3DMTL_CALL_ROOTSIG_CREATE: return rootsig_create((d3dmtl_rootsig_create *)params);
    case D3DMTL_CALL_ROOTSIG_DESTROY: return rootsig_destroy((d3dmtl_handle_arg *)params);
    case D3DMTL_CALL_PSO_CREATE_GRAPHICS: return pso_create_graphics((d3dmtl_graphics_pso_create *)params);
    case D3DMTL_CALL_PSO_DESTROY: return pso_destroy((d3dmtl_handle_arg *)params);
    case D3DMTL_CALL_ADAPTER_INFO: return adapter_info((d3dmtl_device_create *)params);
    case D3DMTL_CALL_SWAPCHAIN_CREATE: return swapchain_create((d3dmtl_swapchain_create *)params);
    case D3DMTL_CALL_SWAPCHAIN_DESTROY: return swapchain_destroy((d3dmtl_handle_arg *)params);
    case D3DMTL_CALL_SWAPCHAIN_RESIZE: return swapchain_resize((d3dmtl_swapchain_resize *)params);
    case D3DMTL_CALL_SWAPCHAIN_PRESENT:
      promote_critical_game_thread("present");
      sweep_game_threads_to_pcores();
      return swapchain_present((d3dmtl_swapchain_present *)params);
    case D3DMTL_CALL_SAMPLER_CREATE: return sampler_create((d3dmtl_sampler_create *)params);
    case D3DMTL_CALL_TEXTURE_VIEW_CREATE: return texture_view_create((d3dmtl_texture_view_create *)params);
    case D3DMTL_CALL_BUFFER_VIEW_CREATE: return buffer_view_create((d3dmtl_buffer_view_create *)params);
    case D3DMTL_CALL_OBJECT_RELEASE: {
      d3dmtl_handle oh = ((d3dmtl_handle_arg *)params)->handle;
      if (oh & 1ull) view_pool_release(oh);
      else release(oh);
      return D3DMTL_OK;
    }
    case D3DMTL_CALL_PSO_CREATE_COMPUTE: return pso_create_compute((d3dmtl_compute_pso_create *)params);
    case D3DMTL_CALL_UPDATE_TILE_MAPPINGS: return update_tile_mappings((d3dmtl_tile_mapping_update *)params);
    case D3DMTL_CALL_COPY_TILE_MAPPINGS: return copy_tile_mappings((d3dmtl_tile_mapping_copy *)params);
    case D3DMTL_CALL_RT_PREBUILD_INFO: return rt_prebuild_info((d3dmtl_rt_prebuild_info *)params);
    case D3DMTL_CALL_RT_PSO_CREATE: return rt_pso_create((d3dmtl_rt_pso_create *)params);
    case D3DMTL_CALL_RT_PSO_DESTROY: return rt_pso_destroy((const d3dmtl_rt_pso_destroy *)params);
    case D3DMTL_CALL_LOG:
      fprintf(stderr, "%.*s\n", (int)sizeof(((d3dmtl_log *)params)->text), ((d3dmtl_log *)params)->text);
      return D3DMTL_OK;
    default: BERR("unknown call %u", code); return D3DMTL_E_INVALIDARG;
    }
  }
}

dispatch_queue_t d3d12mtl::backend::reclaim_dispatch_queue() {
  static dispatch_queue_t q = []() {
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    return dispatch_queue_create("d3d12mtl.reclaim", attr);
  }();
  return q;
}

void d3d12mtl::backend::async_release_objc(std::vector<id> &&objs) {
  if (objs.empty()) return;
  auto bag = std::make_shared<std::vector<id>>(std::move(objs));
  dispatch_async(reclaim_dispatch_queue(), ^{
    @autoreleasepool {
      bag->clear();
    }
  });
}

void d3d12mtl::backend::async_release_handles(std::vector<d3dmtl_handle> &&handles) {
  if (handles.empty()) return;
  auto bag = std::make_shared<std::vector<d3dmtl_handle>>(std::move(handles));
  dispatch_async(reclaim_dispatch_queue(), ^{
    @autoreleasepool {
      for (d3dmtl_handle h : *bag) release(h);
      bag->clear();
    }
  });
}

std::shared_mutex &d3d12mtl::backend::pso_compiler_rwlock() {
  static std::shared_mutex &m = *new std::shared_mutex;
  return m;
}

static void flush_pso_archive_state_impl(const std::shared_ptr<PsoArchiveState> &st, bool force) {
  if (!st) return;
  if (!st->manifest_path.empty()) {
    bool do_manifest = force;
    if (!do_manifest) {
      std::lock_guard<std::mutex> mg(st->manifest_lock);
      do_manifest = st->manifest_pending.size() >= 64;
    }
    if (do_manifest) {
      std::lock_guard<std::mutex> g(st->flush_lock);
      pso_manifest_flush_locked(st);
    }
  }
  if (st->path.empty() || !st->serializer_alive.load(std::memory_order_acquire)) return;
  const bool capture_on = st->capture_enabled.load(std::memory_order_acquire);
  const uint64_t dirty = st->dirty.load(std::memory_order_acquire);
  const double now = CACurrentMediaTime();

  std::unique_lock<std::shared_mutex> wl(pso_compiler_rwlock(), std::defer_lock);
  if (capture_on) {
    if (dirty == 0) return;
    if (!force) {
      if (dirty < 128 || pso_in_flight() != 0) return;
      const double last_c = st->last_compile_t.load(std::memory_order_relaxed);
      if (last_c > 0.0 && (now - last_c) < 5.0) return;
      double prev = st->last_flush.load(std::memory_order_relaxed);
      if (now - prev < 45.0) return;
      if (!wl.try_lock()) return;
      if (!st->last_flush.compare_exchange_strong(prev, now, std::memory_order_relaxed))
        return;
    } else {
      wl.lock();
    }
  } else {
    if (!force) {
      if (!wl.try_lock()) return;
    } else {
      wl.lock();
    }
  }
  @autoreleasepool {
    std::lock_guard<std::mutex> g(st->flush_lock);
    pso_manifest_flush_locked(st);
    if (!st->serializer_alive.load(std::memory_order_acquire)) return;
    id<MTL4PipelineDataSetSerializer> ser = st->serializer;
    const bool poisoned = st->serializer_poisoned.load(std::memory_order_acquire);
    const uint64_t cur_dirty = st->dirty.load(std::memory_order_acquire);
    if (!poisoned && ser && cur_dirty > 0) {
      std::string tmp = st->path + ".tmp." + std::to_string((long)getpid());
      NSURL *tmpUrl = [NSURL fileURLWithPath:@(tmp.c_str())];
      @try {
        NSError *err = nil;
        if ([ser serializeAsArchiveAndFlushToURL:tmpUrl error:&err]) {
          struct stat tsb = {};
          const uint64_t new_sz = (stat(tmp.c_str(), &tsb) == 0 && tsb.st_size > 0) ? (uint64_t)tsb.st_size : 0;
          const bool replace_base = (st->base_file_size == 0 || new_sz >= st->base_file_size || st->delta_path.empty());
          const std::string &dst = replace_base ? st->path : st->delta_path;
          if (rename(tmp.c_str(), dst.c_str()) == 0) {
            st->dirty.store(0, std::memory_order_release);
            if (replace_base) {
              st->base_file_size = new_sz;
              if (!st->delta_path.empty()) unlink(st->delta_path.c_str());
            }
            BLOG("MTL4Archive flushed (%llu new PSOs, %s): %s", (unsigned long long)cur_dirty,
                 replace_base ? "base" : "delta", dst.c_str());
          } else {
            unlink(tmp.c_str());
          }
        } else {
          if (err) BERR("MTL4Archive flush failed: %s", err.localizedDescription.UTF8String);
          unlink(tmp.c_str());
        }
      } @catch (NSException *ex) {
        BERR("MTL4Archive flush exception: %s", ex.reason ? ex.reason.UTF8String : "?");
        unlink(tmp.c_str());
      }
    }
    if (!st->capture_enabled.load(std::memory_order_acquire)) {
      st->archive_compiler = nil;
      st->serializer = nil;
      st->serializer_alive.store(false, std::memory_order_release);
    }
  }
}

void d3d12mtl::backend::flush_pso_archive_state(const std::shared_ptr<PsoArchiveState> &st, bool force) {
  if (!st) return;
  if (force) {
    flush_pso_archive_state_impl(st, true);
    return;
  }
  bool need = false;
  if (!st->manifest_path.empty()) {
    std::lock_guard<std::mutex> mg(st->manifest_lock);
    if (st->manifest_pending.size() >= 64) need = true;
  }
  if (!need && !st->path.empty() && st->serializer_alive.load(std::memory_order_acquire)) {
    const bool capture_on = st->capture_enabled.load(std::memory_order_acquire);
    if (!capture_on) {
      need = true;
    } else if (st->dirty.load(std::memory_order_acquire) >= 128 && pso_in_flight() == 0) {
      const double now = CACurrentMediaTime();
      const double last_c = st->last_compile_t.load(std::memory_order_relaxed);
      const double prev = st->last_flush.load(std::memory_order_relaxed);
      if ((last_c == 0.0 || (now - last_c) >= 5.0) && (now - prev) >= 45.0) need = true;
    }
  }
  if (!need) return;
  if (st->async_flush_queued.exchange(true, std::memory_order_acq_rel)) return;
  dispatch_async(reclaim_dispatch_queue(), ^{
    flush_pso_archive_state_impl(st, false);
    st->async_flush_queued.store(false, std::memory_order_release);
  });
}

void d3d12mtl::backend::Device::flush_pso_archive(bool force) {
  flush_pso_archive_state(pso_archive_state, force);
}

void d3d12mtl::backend::Device::unpin_residency() {
  if (!residency_pinned.exchange(false, std::memory_order_acq_rel)) return;
  if (!residency) return;
  @autoreleasepool {
    std::lock_guard<std::mutex> cg(residency_commit_lock);
    [residency endResidency];
  }
}

void d3d12mtl::backend::Device::start_residency_heartbeat() {
  last_submit_time.store(CACurrentMediaTime(), std::memory_order_release);
  dispatch_source_t src = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
      DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
      dispatch_get_global_queue(pso_qos_ecore_housekeeping_enabled() ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY, 0));
  if (src) {
    mem_pressure_src = src;
    Device *self = this;
    dispatch_source_set_event_handler(src, ^{
      unsigned long f = dispatch_source_get_data(src);
      uint32_t lvl = (f & DISPATCH_MEMORYPRESSURE_CRITICAL) ? 2u : (f & DISPATCH_MEMORYPRESSURE_WARN) ? 1u : 0u;
      self->mem_pressure.store(lvl, std::memory_order_release);
      if (lvl >= 1u) {
        self->unpin_residency();
        reap_graves(self);
        self->trim_zero_buf(true);
        {
          std::lock_guard<std::mutex> lg(g_live_queues_lock);
          for (Queue *q : g_live_queues) {
            if (q->device != self) continue;
            if (q->lock.try_lock()) {
              q->trim_chunks();
              q->lock.unlock();
            } else {
              q->pressure_trim.store(true, std::memory_order_release);
            }
          }
        }
        evict_mem_lib_cache_pressure(lvl >= 2u ? (12ull << 20) : (24ull << 20));
        reclaim_pso_memory(lvl >= 2u);
      }
    });
    dispatch_resume(src);
  }
  uint64_t phys_mem = 0;
  size_t phys_sz = sizeof(phys_mem);
  if (sysctlbyname("hw.memsize", &phys_mem, &phys_sz, nullptr, 0) != 0 || !phys_mem) phys_mem = 16ull << 30;
  const char *hb_env = getenv("D3D12MTL_RESIDENCY_HEARTBEAT");
  const bool pin_allowed = hb_env ? (hb_env[0] != '0') : (phys_mem > (24ull << 30));
  if (!pin_allowed) return;
  heartbeat_stop.store(false, std::memory_order_release);
  heartbeat_thread = std::thread([this, phys_mem] {
    pso_qos_pin_ecore("tessera.residency_hb");
    std::unique_lock<std::mutex> lk(heartbeat_lock);
    while (!heartbeat_stop.load(std::memory_order_acquire)) {
      if (heartbeat_cv.wait_for(lk, std::chrono::seconds(1),
                                [this] { return heartbeat_stop.load(std::memory_order_acquire); }))
        break;
      lk.unlock();
      const double now = CACurrentMediaTime();
      const double idle = now - last_submit_time.load(std::memory_order_acquire);
      const bool safe = idle >= 1.0 && idle <= 60.0 &&
                        mem_pressure.load(std::memory_order_acquire) == 0u &&
                        residency != nil && mtl != nil &&
                        (uint64_t)mtl.currentAllocatedSize < phys_mem / 3ull;
      if (safe) {
        if (!residency_pinned.exchange(true, std::memory_order_acq_rel)) {
          @autoreleasepool {
            std::lock_guard<std::mutex> cg(residency_commit_lock);
            [residency requestResidency];
          }
        }
      } else {
        unpin_residency();
      }
      lk.lock();
    }
  });
}

void d3d12mtl::backend::Device::stop_residency_heartbeat() {
  if (mem_pressure_src) {
    dispatch_source_cancel(mem_pressure_src);
    mem_pressure_src = nil;
  }
  {
    std::lock_guard<std::mutex> lk(heartbeat_lock);
    heartbeat_stop.store(true, std::memory_order_release);
  }
  heartbeat_cv.notify_all();
  if (heartbeat_thread.joinable()) heartbeat_thread.join();
  unpin_residency();
}

void d3d12mtl::backend::demote_pcore_overrides() {
  std::lock_guard<std::mutex> g(pcore_ov_lock());
  auto &overrides = pcore_overrides();
  if (overrides.empty()) return;
  for (auto &kv : overrides)
    if (kv.second) pthread_override_qos_class_end_np(kv.second);
  overrides.clear();
}

void d3d12mtl::backend::QueueMutex::lock() {
  void *pc = __builtin_return_address(0);
  if (!m.try_lock() && !m.try_lock_for(std::chrono::seconds(3))) {
    Dl_info me = {}, at = {};
    dladdr(pc, &me);
    dladdr(owner_pc.load(), &at);
    BERR("queue lock %p held for %.1f s by thread %llu from d3d12.so+%#llx (%s); waiter from d3d12.so+%#llx", (void *)this,
         CACurrentMediaTime() - since.load(), (unsigned long long)owner.load(),
         (unsigned long long)((uint64_t)owner_pc.load() - (uint64_t)me.dli_fbase), at.dli_sname ? at.dli_sname : "?",
         (unsigned long long)((uint64_t)pc - (uint64_t)me.dli_fbase));
    m.lock();
  }
  uint64_t t;
  pthread_threadid_np(nullptr, &t);
  owner = t;
  owner_pc = pc;
  since = CACurrentMediaTime();
}
bool d3d12mtl::backend::QueueMutex::try_lock() {
  if (!m.try_lock()) return false;
  uint64_t t;
  pthread_threadid_np(nullptr, &t);
  owner = t;
  owner_pc = __builtin_return_address(0);
  since = CACurrentMediaTime();
  return true;
}

