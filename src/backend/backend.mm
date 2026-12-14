// d3d12mtl Metal 4 backend (the unix side under Wine).
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Owns every Metal object. Entered only through d3d12mtl_backend_call() (include/d3d12mtl_abi.h).
// Built with ARC.
#include "backend.hpp"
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
  id<MTL4Compiler> compiler; // plain MTL4Compiler (no serializer; immune to gpuarchiver LMDB limits)
  std::shared_ptr<d3d12mtl::backend::PsoArchiveState> archive_state;
}
@end
@implementation TesseraSharedCompilerBox
@end

// ---- the PE side's Metal numbers must equal the SDK's ----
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

// Metal enums the PE side writes into commands (documented in d3d12mtl_abi.h).
static_assert(MTLCullModeNone == 0 && MTLCullModeFront == 1 && MTLCullModeBack == 2);
static_assert(MTLWindingClockwise == 0 && MTLWindingCounterClockwise == 1);
static_assert(MTLTriangleFillModeFill == 0 && MTLTriangleFillModeLines == 1);
static_assert(MTLDepthClipModeClip == 0 && MTLDepthClipModeClamp == 1);
static_assert(MTLPrimitiveTypePoint == 0 && MTLPrimitiveTypeLine == 1 && MTLPrimitiveTypeLineStrip == 2 &&
              MTLPrimitiveTypeTriangle == 3 && MTLPrimitiveTypeTriangleStrip == 4);
static_assert(MTLPrimitiveTopologyClassUnspecified == 0 && MTLPrimitiveTopologyClassPoint == 1 &&
              MTLPrimitiveTopologyClassLine == 2 && MTLPrimitiveTopologyClassTriangle == 3);

// The command stream layout is shared with 32-bit PE code: pin the sizes.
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

// D3D converts clear colours to 16-bit float rounding toward zero: -FLT_MAX becomes -65504, not -inf.
MTLClearColor clear_color(MTLPixelFormat f, const float c[4]) {
  const bool half = f == MTLPixelFormatR16Float || f == MTLPixelFormatRG16Float || f == MTLPixelFormatRGBA16Float;
  auto v = [&](int i) { return half && std::isfinite(c[i]) ? std::clamp(c[i], -65504.f, 65504.f) : c[i]; };
  return MTLClearColorMake(v(0), v(1), v(2), v(3));
}

// Metal Shader Converter's fixed bind points (metal_irconverter_runtime.h, 4.0.3).
constexpr NSUInteger kIRDescriptorHeapBindPoint = 0;
constexpr NSUInteger kIRSamplerHeapBindPoint = 1;
constexpr NSUInteger kIRArgumentBufferBindPoint = 2;
constexpr NSUInteger kIRArgumentBufferDrawArgumentsBindPoint = 4;
constexpr NSUInteger kIRArgumentBufferUniformsBindPoint = 5;
constexpr NSUInteger kIRVertexBufferBindPoint = 6;

// Bump allocator over the queue's upload chunks for one submit.
class Uploader {
public:
  explicit Uploader(Queue *q) : q_(q) {}
  void set_done_at(uint64_t v) { done_at_ = v; }
  ~Uploader() {
    const uint64_t done = done_at_ ? done_at_ : q_->submits + 1;
    const double now = CACurrentMediaTime();
    for (id<MTLBuffer> b : used_) q_->chunks.push_back({b, done, now}); // the submit in progress
  }
  // Like alloc, also giving the chunk and the offset in it (for copies out of upload memory).
  uint64_t alloc_in(uint64_t size, uint64_t align, void **cpu, id<MTLBuffer> *buf, uint64_t *off) {
    uint64_t gpu = alloc(size, align, cpu);
    *buf = cur_;
    *off = gpu - cur_gpu_;
    return gpu;
  }
  // Returns the GPU address; *cpu receives the CPU pointer.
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
    *cpu = cur_cpu_ + offset_;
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

// ---- command stream replay ----

// What a submit did, for the GPU error log: counts and the pipelines used (D3D12MTL_TRACE_SYNC).
// Why each encoder of a command list began (D3D12MTL_PROFILE): 0 first of its list, 1 after an
// application barrier, then with no application barrier in between: 2 render->render, 3 render->compute,
// 4 compute->render, 5 compute->compute. Only 2-5 could drop the full queue barrier (narrow barriers).
std::atomic<uint32_t> g_enc_start[6];
std::atomic<uint32_t> g_late_passes; // D3D12MTL_LATE_VERTEX: render passes whose vertex stage started early
std::atomic<uint32_t> g_late_vs_barriers; // D3D12MTL_LATE_FORCE: late passes that waited mid-pass for a vertex shader reading resources
std::atomic<uint32_t> g_lists_continued;
// Render-pass merge headroom (D3D12MTL_PROFILE): a list ended in a render pass and the next list's
// first pass has the same attachments with no clear and no application barrier before it.
std::atomic<uint32_t> g_render_list_ends, g_render_merge_candidates, g_render_lists_continued, g_render_bar_merged;
std::atomic<uint32_t> g_render_kept, g_render_not_kept_uav, g_render_block_op[64]; // why render passes did not continue // command lists that went on in the previous list's compute encoder
// D3D12MTL_LIST_MERGE=0: every command list ends its encoders (as before 2026-11-29).
bool list_merge() {
  static const bool on = !getenv("D3D12MTL_LIST_MERGE") || atoi(getenv("D3D12MTL_LIST_MERGE")) != 0;
  return on;
}
// D3D12MTL_LIST_MERGE=2: compute encoders only (render passes end with their list, as before).
bool render_list_merge() {
  static const bool on = list_merge() && !(getenv("D3D12MTL_LIST_MERGE") && atoi(getenv("D3D12MTL_LIST_MERGE")) == 2);
  return on;
}
// Store-action headroom (D3D12MTL_PROFILE): attachments stored at the end of a pass, and how many of
// those the same command list clears at the start of a later pass with no draw, dispatch or copy in
// between (a store nothing could read: it could have been DontCare).
std::atomic<uint32_t> g_att_stored, g_att_store_then_clear, g_att_store_then_clear_later;
bool profile_on();

struct SubmitSummary {
  uint32_t draws = 0, dispatches = 0, indirect = 0;
  uint32_t encoders = 0, render_encoders = 0, barriers = 0, ei_commands = 0;
  uint32_t deferred_clears = 0; // clears that became a render pass's load action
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


// D3D12MTL_PEEK_DIR lives in src/backend/peek.mm; Nanite request filter lives in src/backend/nanite.mm.

bool sync_all();
std::atomic<uint32_t> g_pass_end_by[64];
// Clear encoders of their own (D3D12MTL_PROFILE), by why: [op] flushed by that op, [61] the end of a list,
// [62] the pass binding them took the others, [63] clears with rects or several layers.
std::atomic<uint32_t> g_clear_why[64], g_clears_batched, g_rect_clears_in_pass;
// Barriers in render passes (D3D12MTL_PROFILE): the pass went on / ended for a barrier naming one of
// its targets / ended for one naming none, because its draws write UAVs.
std::atomic<uint32_t> g_pass_barrier_kept, g_pass_barrier_target, g_pass_barrier_uav;
// D3D12MTL_PASS_BARRIER_KEEP (live, default 1): a render pass goes on through a barrier that names
// none of its targets when its draws write no UAV. 0 = the pass ends at every barrier (as before).
static bool pass_barrier_keep() { return live_value("D3D12MTL_PASS_BARRIER_KEEP", 1) != 0; }
// D3D12MTL_SKIP=<name>|<name>... (debugging): draws and dispatches of pipelines whose names contain
// one of them are skipped, to find which one keeps the GPU busy until a timeout.
// D3D12MTL_SKIP_FILE=<file>: the same list read live from a file (re-read every 0.5 s; missing = none).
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
    // "=NAME": the whole entry name; otherwise any name containing the token.
    // "#ID": one pipeline by its id (as the log's "PSO #ID" lines name it).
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
// Encoders by where they were made (D3D12MTL_PROFILE report): write-immediate, clear-by-pass, resolve,
// clear RTV, clear DSV, render pass, hoisted indirect pre-pass, own indirect pre-pass, compute(),
// MetalFX, interpolation, peek.
std::atomic<uint64_t> g_enc_site[12];
const char *const kEncSiteName[12] = {"write-immediate", "clear by pass", "resolve", "clear RTV", "clear DSV", "render pass",
                                      "hoisted EI pre-pass", "own EI pre-pass", "compute", "MetalFX", "interpolate", "peek"};
std::atomic<uint64_t> g_fill_n{0}, g_fill_bytes{0}, g_fill_cpu{0};
std::atomic<uint64_t> g_queries{0}, g_query_splits{0}, g_query_resolves{0}; // occlusion queries
std::mutex g_dl_lock;
std::map<std::string, uint64_t> g_dl, g_rc; // g_rc: clears with rects or layers, by kind (profile)
std::atomic<uint32_t> g_rc_next_binds; // depth-only passes loading depth: by size (profile) // full-screen passes (fs_noload) // FILL_U64 (query resolves): count, bytes // indirect draws whose pre-pass got an encoder of its own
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
  return live_value("D3D12MTL_PASS_PROFILE", 0) != 0;
}

bool flush_queue_deferred_locked(Queue *q, bool force_all);

class Replayer {
public:
  Replayer(Queue *q, id<MTL4CommandBuffer> cb, Uploader &up, SubmitSummary *sum = nullptr)
      : sum_(sum ? sum : &own_sum_), queue_(q), cb_(cb), up_(up) {
    if (tsprof_) ts_mark("start");
    wi_pending_.swap(q->wi_carry); // markers of earlier submits come first
  }
  // Pass profile: a timestamp after each encoder (cb level), labelled with what ran in it; the
  // indices go to the next commit on this thread (pass_profile_take).
  const bool tsprof_ = pass_profile_on(nullptr);
  std::string ts_what_;
  uint64_t ts_ops_ = 0; // command ops replayed while this encoder was open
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
  // Chunked commits (D3D12MTL_CHUNK_US, see queue_submit): between encoders, once this much CPU time
  // went into the command buffer, `flush` commits it and returns a new one, so the GPU starts on
  // that work while the rest of the submit is still being encoded.
  std::function<id<MTL4CommandBuffer>(id<MTL4CommandBuffer>)> flush;
  id<MTL4CommandBuffer> command_buffer() const { return cb_; }
  bool has_deferred_rt_end_bar() const { return deferred_rt_end_bar_; }
  double chunk_us = -1, chunk_t0 = 0;
  uint32_t chunk_encoders = 0;
  SubmitSummary own_sum_;
  SubmitSummary *sum_;
  uint32_t noattach_w_ = 0, noattach_h_ = 0; // current pass has no attachments: its size
  bool noattach_has_depth_ = false; // attachment-less pass carries a synthetic memoryless Depth32Float for Nanite HSR
  id<MTLTexture> noattach_fbf_tex_ = nil; // attachment-less Nanite pass bound as colorAttachments[0] for tile-local FBF

  // keep_compute: another command list of the same submit follows; a compute encoder still open at
  // the end stays open for it (see below).
  // Whether a command list can go on in the render pass the previous list left open: before its first
  // draw it only sets state, binds exactly the same targets, and has no barrier, clear, copy, dispatch
  // or ExecuteIndirect (whose pre-pass would end the pass anyway).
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
    return ps && (ps->gs || ps->tess || ps->async || ps->gs_inst_mult > 1);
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
      case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
      case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_SHADING_RATE:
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
      case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_QUERY:
        break;
      case D3DMTL_CMD_RESOLVE_QUERIES: {
        if (!query_defer_ || ts_resolve_pending_.size() >= 512) {
          g_render_block_op[D3DMTL_CMD_RESOLVE_QUERIES]++;
          return false;
        }
        break;
      }
      case D3DMTL_CMD_WRITE_IMMEDIATE: // markers stay pending (written at the next compute encoder or the submit's end)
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
        if (ei->kind == D3DMTL_EI_DISPATCH ||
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
    if (!rq_pending_.empty()) flush_resolves();
    flush_clears(61);
    bool markers_only = wi_pending_.size() < 4096 && live_value("D3D12MTL_MARKER_CARRY", 1) != 0;
    for (size_t i = 0; i < wi_pending_.size() && markers_only; i++) markers_only = wi_pending_[i].mode != 0;
    if (!wi_pending_.empty() && !markers_only) {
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
    // A render pass left open by the previous list of this submit goes on when this list just draws
    // into the same targets: no tile store and reload of every attachment, no new encoder. Draws of
    // one pass are ordered in submission (raster) order, and nothing ran between the two lists; the
    // previous pass wrote no UAV (else it was ended). Lies of P: ~7 such list boundaries a frame.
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
    // A compute encoder left open by the previous list of this submit goes on: an in-encoder barrier
    // orders this list after all of it, and everything before that encoder was ordered by the queue
    // barrier it began with. Starting a new encoder instead costs ~20-25 us of GPU time on M1
    // (tests/bench/encoder_bench.mm); Expedition 33 starts about 50 lists a frame.
    if (kind_ == Kind::Compute) {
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
    encoders_ = 0;
    // D3D12 makes resource states decay/promote at ExecuteCommandLists boundaries; every
    // command list starts with a full barrier against earlier work on the queue. Coarse but
    // correct; refined in M5. Graphics state does not carry over between command lists.
    pending_after_ = MTLStageAll;
    pending_before_ = MTLStageAll;
    pending_vs_trans_ = true;
    pending_vis_ = MTL4VisibilityOptionDevice;
    if (!cont_render) {
      list_synced_render_ = prev_list_fenced_;
      list_synced_compute_ = prev_list_fenced_;
      unsynced_render_ = false;
      unsynced_compute_ = false;
      must_barrier_ = true;
    }
    gfx_ = {};
    cmp_ = {};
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
      continuing_pass_ = true; // SET_RENDER_TARGETS with the same targets keeps the pass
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
      if (chunk_us >= 0 && kind_ == Kind::None && sum_->encoders != chunk_encoders) {
        const double now = CACurrentMediaTime();
        if ((now - chunk_t0) * 1e6 >= chunk_us) {
          cb_ = flush(cb_);
          if (tsprof_) ts_mark("start");
          chunk_t0 = now;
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
    // Markers still pending: written now unless a render pass goes on into the next list. Crash-report markers
    // only (MARKER_IN/OUT; Cyberpunk 2077: ~21 lists a frame end with some) wait for the next compute encoder,
    // in this submit or a later one on the queue (wi_carry), instead of an encoder that waits for all earlier
    // work to write them (1.4 ms of GPU a frame). D3D12MTL_MARKER_CARRY=0 (live): written at every list end.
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
    uint64_t root_args = 0;     // GPU address of the current top-level argument buffer copy
    uint32_t root_size = 16;
    uint32_t root_raw_size = 0;
    const uint8_t *root_args_cpu = nullptr; // CPU pointer into up_ (for resolving A64 FBF UAV descriptor & dedup)
    bool pso_dirty = false, rts_dirty = true, vps_dirty = true, scs_dirty = true;
    d3dmtl_cmd_set_index_buffer ib = {};
    d3dmtl_vertex_buffer vbs[D3DMTL_MAX_VERTEX_BUFFERS] = {};
    d3dmtl_so_target so_targets[D3DMTL_MAX_SO_SLOTS] = {};
    uint32_t so_written_bytes[D3DMTL_MAX_SO_SLOTS] = {};
    float blend[4] = {0, 0, 0, 0};
    uint32_t stencil_ref = 0;
    bool dyn_dirty = true;      // blend factor + stencil reference
    uint8_t vrs_x = 1, vrs_y = 1;
  };
  uint64_t pred_va_ = 0;
  uint32_t pred_op_ = 0;
  bool pred_enabled_ = false;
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
  const bool pass_merge_barrier_ = live_value("D3D12MTL_PASS_MERGE_BARRIER", 1) != 0;
  bool deferred_rt_end_bar_ = false;
  d3dmtl_cmd_barrier deferred_rt_end_cmd_ = {};
  uint32_t skip_leading_begin_bars_ = 0;
  bool stream_keep_open_ = false;
  void invalidate_args_cache() {
    bound_res_heap_ = bound_smp_heap_ = bound_root_args_ = 0;
    memset(bound_vbs_, 0, sizeof(bound_vbs_));
    vb_dirty_mask_ = ~0u;
    bound_high_vb_ = false;
  }
  void note_barrier_diag(const d3dmtl_cmd_barrier *c) {
    uint8_t next_kind = 3; // 0=same_rt, 1=diff_rt, 2=compute/copy, 3=list_end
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
        next_kind = (ei->kind == D3DMTL_EI_DISPATCH) ? 2 : ((!saw_rts || same_rt) ? 0 : 1);
        break;
      } else if (h->op == D3DMTL_CMD_CLEAR_RTV || h->op == D3DMTL_CMD_CLEAR_DSV) {
        next_kind = 1;
        break;
      } else if (h->op == D3DMTL_CMD_DISPATCH || h->op == D3DMTL_CMD_COPY_BUFFER || h->op == D3DMTL_CMD_COPY_TEX_TO_BUF ||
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
    case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
    case D3DMTL_CMD_DISCARD: case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION:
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
    case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS:
    case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_PSO:
    case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
    case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF:
    case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION:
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
    switch (h->op) { // work that could read an attachment stored earlier
    case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH: case D3DMTL_CMD_EXECUTE_INDIRECT: case D3DMTL_CMD_DISPATCH_MESH:
    case D3DMTL_CMD_COPY_BUFFER: case D3DMTL_CMD_COPY_TEX_TO_BUF: case D3DMTL_CMD_COPY_BUF_TO_TEX:
    case D3DMTL_CMD_COPY_TEX_TO_TEX: case D3DMTL_CMD_RESOLVE: work_stamp_++; break;
    case D3DMTL_CMD_CLEAR_RTV: case D3DMTL_CMD_CLEAR_DSV:
      if (profile_on() && !stored_.empty()) { // a whole clear of a stored attachment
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
      auto *c = reinterpret_cast<const d3dmtl_cmd_barrier *>(h);
      if (smart_clear_flush_ && !pclears_.empty() &&
          (pclears_from_prev_list_ || (c->flags & D3DMTL_BARRIER_CLEARED_TEX))) {
        flush_clears(D3DMTL_CMD_BARRIER);
      }
      if (skip_leading_begin_bars_ > 0 && (c->flags & D3DMTL_BARRIER_BEGIN_RT_ONLY)) {
        skip_leading_begin_bars_--;
        break;
      }
      if (!rq_pending_.empty() && (c->flags & D3DMTL_BARRIER_BUFFER)) flush_resolves(/*defer_bar=*/kind_ == Kind::Compute);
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
      // A barrier inside the current encoder orders its earlier and later commands; work of
      // earlier encoders is already ordered by the queue barrier every encoder starts with.
      // Ending the encoder instead (as before) cost a render pass's tile load/store and a full
      // GPU drain per D3D12 barrier.
      if (kind_ == Kind::Compute) {
        const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
        const MTL4VisibilityOptions vis = (MTL4VisibilityOptions)c->visibility | MTL4VisibilityOptionDevice;
        const MTLStages q_bb = cmp_barrier_scope_ ? ((MTLStages)c->before_stages & kComp) : kComp;
        // If this compute encoder skipped a full queue barrier (STAGE_BARRIERS) and now hits a
        // mid-compute barrier waiting on non-compute work (e.g., Render -> Compute), sync mid-encoder.
        if (!cmp_synced_queue_ && ((MTLStages)c->after_stages & ~kComp) && q_bb) {
          const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile | kComp;
          [compute_ barrierAfterQueueStages:kAll beforeStages:q_bb visibilityOptions:vis];
          sum_->barriers++;
          if ((q_bb & (MTLStageDispatch | MTLStageBlit)) == (MTLStageDispatch | MTLStageBlit)) {
            cmp_synced_queue_ = true;
            unsynced_render_ = false;
          }
        }
        if (!cmp_barrier_scope_) {
          [compute_ barrierAfterEncoderStages:kComp beforeEncoderStages:kComp visibilityOptions:vis];
          note_cmp_barrier(kComp, kComp);
          sum_->barriers++;
          pending_after_ |= (MTLStages)c->after_stages | kComp;
          pending_before_ |= (MTLStages)c->before_stages;
          pending_vis_ |= vis;
        } else {
          // Propagate to later encoders; include Blit if a Blit-backed ClearUAV ran and after names Dispatch.
          MTLStages prop_after = (MTLStages)c->after_stages;
          if (cmp_had_blit_clear_ && (prop_after & MTLStageDispatch)) prop_after |= MTLStageBlit;
          pending_after_ |= prop_after;
          pending_before_ |= (MTLStages)c->before_stages;
          pending_vis_ |= vis;

          MTLStages ba = (MTLStages)c->after_stages & kComp;
          MTLStages bb = (MTLStages)c->before_stages & kComp;
          if (cmp_had_blit_clear_ && (ba & MTLStageDispatch)) ba |= MTLStageBlit;
          if (clear_uav_pending_ && (bb & MTLStageDispatch)) {
            // Fold pending ClearUAV barrier into this barrier (eliminates double GPU drain).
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
            // WAW guard: a UAV barrier has Dispatch (not Blit) in `bb`; record drained stages so a subsequent
            // Blit-backed ClearUAV waits for them before overwriting.
            if ((bb & MTLStageDispatch) && !(bb & MTLStageBlit)) cmp_uav_needs_blit_sync_ |= actual_after;
          } else {
            g_cmp_bar_skipped++;
          }
        }
      } else if (kind_ == Kind::Render && !pass_uav_ && !pass_dropped_rt_ &&
                 (!unsynced_compute_ || (keep_late_pass_ && late_pass_)) &&
                 !(c->flags & D3DMTL_BARRIER_PASS) && pass_barrier_keep()) {
        // A barrier that names none of the pass's targets, in a pass whose draws write no UAV:
        // the pass's draws wrote nothing it orders, and what earlier encoders wrote was complete
        // before the pass began (or for late_pass_, Fragment/Tile already synced kAll at pass start
        // and Vertex/Object/Mesh syncs mid-pass below or in prepare_draw). Keep the pass open.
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
        // Render passes: Metal cannot wait for fragment work inside a pass (tile-based GPUs), so
        // the pass ends and the next encoder starts with the barrier.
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
      if (hoisted_copy_pos_ < hoisted_copies_.size() && hoisted_copies_[hoisted_copy_pos_] == h) {
        hoisted_copy_pos_++;
        break;
      }
      if (tsprof_ && ts_what_.find("copy buffer") == std::string::npos) ts_what_ += " copy buffer";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_buffer *>(h);
      if (nanite_check()) nanite_note_copy(queue_, borrow<id<MTLBuffer>>(c->dst), c->dst_offset, c->size);
      [compute() copyFromBuffer:borrow<id<MTLBuffer>>(c->src) sourceOffset:c->src_offset
                       toBuffer:borrow<id<MTLBuffer>>(c->dst) destinationOffset:c->dst_offset size:c->size];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_COPY_TEX_TO_BUF: {
      if (tsprof_ && ts_what_.find("copy tex->buf") == std::string::npos) ts_what_ += " copy tex->buf";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_buf *>(h);
      id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
      const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
      MTLBlitOption opts = MTLBlitOptionNone;
      if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
        opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
      [compute() copyFromTexture:tex sourceSlice:slice sourceLevel:c->level
              sourceOrigin:MTLOriginMake(c->x, c->y, c->z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                  toBuffer:borrow<id<MTLBuffer>>(c->buffer) destinationOffset:c->buffer_offset
        destinationBytesPerRow:c->bytes_per_row destinationBytesPerImage:c->bytes_per_image options:opts];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_COPY_BUF_TO_TEX: {
      if (tsprof_ && ts_what_.find("copy buf->tex") == std::string::npos) ts_what_ += " copy buf->tex";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_buf *>(h);
      discarded_.erase(c->texture);
      id<MTLTexture> tex = borrow<id<MTLTexture>>(c->texture);
      const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
      MTLBlitOption opts = MTLBlitOptionNone;
      if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
        opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
      [compute() copyFromBuffer:borrow<id<MTLBuffer>>(c->buffer) sourceOffset:c->buffer_offset
              sourceBytesPerRow:c->bytes_per_row sourceBytesPerImage:c->bytes_per_image
                     sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                      toTexture:tex destinationSlice:slice
               destinationLevel:c->level destinationOrigin:MTLOriginMake(c->x, c->y, c->z) options:opts];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_COPY_TEX_TO_TEX: {
      if (tsprof_ && ts_what_.find("copy tex->tex") == std::string::npos) ts_what_ += " copy tex->tex";
      auto *c = reinterpret_cast<const d3dmtl_cmd_copy_tex_tex *>(h);
      discarded_.erase(c->dst);
      if (copy_bc_reinterpret(c)) { note_cmp_stage(MTLStageBlit); break; }
      [compute() copyFromTexture:borrow<id<MTLTexture>>(c->src) sourceSlice:(c->src_slice & 0xffffu) sourceLevel:c->src_level
                    sourceOrigin:MTLOriginMake(c->src_x, c->src_y, c->src_z)
                      sourceSize:MTLSizeMake(c->width, c->height, c->depth)
                       toTexture:borrow<id<MTLTexture>>(c->dst) destinationSlice:(c->dst_slice & 0xffffu)
                destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z)];
      note_cmp_stage(MTLStageBlit);
      break;
    }
    case D3DMTL_CMD_RESOLVE: resolve(reinterpret_cast<const d3dmtl_cmd_resolve *>(h)); break;
    case D3DMTL_CMD_SET_PSO: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_pso *>(h);
      GraphicsPipeline *next_pso = reinterpret_cast<GraphicsPipeline *>((uintptr_t)c->pso);
      // A pipeline still compiling in the background (D3D12MTL_ASYNC_PSO): wait for it, or in mode 2
      // keep the proxy (a placeholder: draws skipped) when it writes no UAV.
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
        // Exact match to the open physical pass: restore identity mapping if remapped.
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
        // Barrier-free subset/permutation of the open pass's physical color attachments (same DSV):
        // stay in the same Metal 4 render pass via setColorAttachmentMap: (zero TBDR store/reload).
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
      if (!vis_on_ && !same_targets(*c, gfx_.rts)) vis_want_ = nil;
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
    case D3DMTL_CMD_DRAW: draw(reinterpret_cast<const d3dmtl_cmd_draw *>(h), nullptr); break;
    case D3DMTL_CMD_DISPATCH_MESH: dispatch_mesh(reinterpret_cast<const d3dmtl_cmd_dispatch *>(h)); break;
    case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS:
      heaps_ = *reinterpret_cast<const d3dmtl_cmd_set_descriptor_heaps *>(h);
      break;
    case D3DMTL_CMD_SET_COMPUTE_PSO: {
      Pipeline *next_pso = reinterpret_cast<Pipeline *>((uintptr_t)reinterpret_cast<const d3dmtl_cmd_set_compute_pso *>(h)->pso);
      if (next_pso && next_pso->async) next_pso = resolve_pso(next_pso, false); // dispatches are never skipped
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
    case D3DMTL_CMD_DISPATCH: discarded_.clear(); dispatch_compute(reinterpret_cast<const d3dmtl_cmd_dispatch *>(h)); break;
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
      const uint32_t ref = reinterpret_cast<const d3dmtl_cmd_set_stencil_ref *>(h)->ref;
      if (!gfx_.dyn_dirty && gfx_.stencil_ref == ref) break;
      gfx_.stencil_ref = ref;
      gfx_.dyn_dirty = true;
      break;
    }
    case D3DMTL_CMD_SET_SHADING_RATE: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_shading_rate *>(h);
      const uint8_t rx = std::max<uint8_t>(1, c->rate_x), ry = std::max<uint8_t>(1, c->rate_y);
      if (rx != gfx_.vrs_x || ry != gfx_.vrs_y) {
        gfx_.vrs_x = rx;
        gfx_.vrs_y = ry;
        if (live_value("D3D12MTL_VRS_VRR", 0) != 0 && kind_ == Kind::Render) gfx_.rts_dirty = true;
      }
      break;
    }
    case D3DMTL_CMD_SET_PREDICATION: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_set_predication *>(h);
      pred_va_ = c->va;
      pred_op_ = c->op;
      pred_enabled_ = c->enabled != 0 && c->va != 0;
      break;
    }
    case D3DMTL_CMD_CLEAR_DSV: clear_dsv(reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(h)); break;
    case D3DMTL_CMD_DRAW_INDEXED: draw(nullptr, reinterpret_cast<const d3dmtl_cmd_draw_indexed *>(h)); break;
    case D3DMTL_CMD_EXECUTE_INDIRECT: execute_indirect(reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h)); break;
    case D3DMTL_CMD_FILL_U64: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h);
      if (!c->count || c->stride < 8) break;
      g_fill_n++;
      g_fill_bytes += (uint64_t)c->count * c->stride;
      // A readback (CPU-visible) destination is written here instead (D3DMTL_FILL_CPU, live,
      // default 1): the values do not come from the GPU (constant occlusion results, CPU-clock
      // timestamps), and a GPU copy between render passes cost an encoder and a full queue
      // barrier each (~53 resolves, 12 encoders, ~1.2 ms of GPU a frame in Expedition 33).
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
      // Markers (Cyberpunk 2077: ~460 a frame, for its crash reports). They no longer get an encoder
      // each (and no longer split render passes): written inside the open compute encoder, else kept
      // for the next compute encoder or the end of the submit.
      auto *c = reinterpret_cast<const d3dmtl_cmd_write_immediate *>(h);
      if (!c->count) break;
      const auto *w = reinterpret_cast<const d3dmtl_write_immediate *>(c + 1);
      wi_pending_.insert(wi_pending_.end(), w, w + c->count);
      if (kind_ == Kind::Compute) flush_write_immediate();
      break;
    }
    case D3DMTL_CMD_QUERY: query(reinterpret_cast<const d3dmtl_cmd_query *>(h)); break;
    case D3DMTL_CMD_RESOLVE_QUERIES: resolve_queries(reinterpret_cast<const d3dmtl_cmd_resolve_queries *>(h)); break;
    case D3DMTL_CMD_CLEAR_UAV: discarded_.clear(); clear_uav(reinterpret_cast<const d3dmtl_cmd_clear_uav *>(h)); break;
    case D3DMTL_CMD_PEEK: peek_uav(reinterpret_cast<const d3dmtl_cmd_peek *>(h)); break;
    case D3DMTL_CMD_METALFX_UPSCALE: discarded_.clear(); metalfx_upscale(reinterpret_cast<const d3dmtl_cmd_metalfx_upscale *>(h)); break;
    case D3DMTL_CMD_BUILD_AS: build_as(reinterpret_cast<const d3dmtl_cmd_build_as *>(h)); break;
    case D3DMTL_CMD_COPY_AS: copy_as(reinterpret_cast<const d3dmtl_cmd_copy_as *>(h)); break;
    case D3DMTL_CMD_EMIT_AS_POSTBUILD: emit_as_postbuild(reinterpret_cast<const d3dmtl_cmd_emit_as_postbuild *>(h)); break;
    case D3DMTL_CMD_METALFX_DENOISE: discarded_.clear(); metalfx_denoise(reinterpret_cast<const d3dmtl_cmd_metalfx_denoise *>(h)); break;
    case D3DMTL_CMD_DISCARD: {
      auto *c = reinterpret_cast<const d3dmtl_cmd_discard *>(h);
      if (c->texture) {
        if (kind_ == Kind::Render) {
          bool bound = pass_rts_.dsv.texture == c->texture;
          for (uint32_t i = 0; i < pass_rts_.num_rts && i < D3DMTL_MAX_RTS && !bound; i++)
            if (pass_rts_.rt[i].texture == c->texture) bound = true;
          if (bound) end_encoder();
        }
        discarded_.insert(c->texture);
        if (!pclears_.empty()) {
          pclears_.erase(std::remove_if(pclears_.begin(), pclears_.end(), [&](const PendingClear &pc) {
            return (pc.depth ? pc.dsv.dsv.texture : pc.rtv.texture) == c->texture;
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

  // Upload memory holding `bytes` bytes of the repeated pattern.
  // The pattern is written once and then doubled (log2(bytes) copies): a per-element loop cost
  // ~30 ms of CPU per frame for the 1920x1200 RGBA32 clears of FSR 3 frame generation.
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

  // A zero UAV clear of a texture that can be a render target (d3d12mtl gives every writable
  // colour texture that usage): a render pass that clears it, no upload at all.
  bool clear_texture_by_pass(const d3dmtl_cmd_clear_uav *c, id<MTLTexture> tex) {
    if (!(tex.usage & MTLTextureUsageRenderTarget)) return false;
    for (uint32_t i = 0; i < std::min<uint32_t>(c->pattern_size, 16); i++)
      if (c->pattern[i]) return false;
    switch (tex.pixelFormat) {
    case MTLPixelFormatDepth16Unorm: case MTLPixelFormatDepth32Float: case MTLPixelFormatStencil8:
    case MTLPixelFormatDepth24Unorm_Stencil8: case MTLPixelFormatDepth32Float_Stencil8:
    case MTLPixelFormatX32_Stencil8: case MTLPixelFormatX24_Stencil8:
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

  // ResolveSubresource(Region): a render pass that loads the multisampled source and stores it with
  // MultisampleResolve. The resolve target must be a render target of the source's format, covering
  // the whole pass; otherwise the pass resolves into a scratch texture and a blit copies the region.
  void resolve(const d3dmtl_cmd_resolve *c) {
    id<MTLTexture> src = borrow<id<MTLTexture>>(c->src), dst = borrow<id<MTLTexture>>(c->dst);
    if (!src || !dst || !c->width || !c->height) return;
    if (src.sampleCount <= 1) { // not multisampled: a copy
      [compute() copyFromTexture:src sourceSlice:c->src_slice sourceLevel:c->src_level sourceOrigin:MTLOriginMake(c->src_x, c->src_y, 0)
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
    if (!direct) { // the next encoder's queue barrier orders the copy after the pass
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

  // Occlusion queries: Metal visibility results. A render pass gets the query heap's buffer as its
  // visibilityResultBuffer (Accumulate: a pass split mid-query keeps counting); a query begun in an
  // open pass with another (or no) buffer ends the pass, and the next draw opens one with it.
  // ResolveQueryData copies the counts and zeroes them (resolve_queries kernel).
  id<MTLBuffer> vis_buf_ = nil;  // buffer of the open render pass
  id<MTLBuffer> vis_want_ = nil; // buffer for the next render pass
  bool vis_on_ = false;          // a query is open at vis_off_
  uint64_t vis_off_ = 0;
  // MUL-12: GPU timestamps recorded inside an active encoder, resolved right when the encoder closes.
  struct PendingTsResolve { uint32_t slot; uint64_t dst_va; };
  std::vector<PendingTsResolve> ts_resolve_pending_;

  void flush_ts_resolves() {
    if (ts_resolve_pending_.empty() || !queue_->query_ts_slice) return;
    for (const auto &r : ts_resolve_pending_) {
      [cb_ resolveCounterHeap:queue_->query_ts_slice.heap
                    withRange:NSMakeRange(r.slot, 1)
                   intoBuffer:MTL4BufferRangeMake(r.dst_va, 8)
                    waitFence:nil
                  updateFence:nil];
    }
    ts_resolve_pending_.clear();
  }

  void query(const d3dmtl_cmd_query *c) {
    id<MTLBuffer> b = borrow<id<MTLBuffer>>(c->buffer);
    if (!b) return;
    // MUL-12: Real D3D12 GPU timestamp query via pooled MTL4CounterHeap slice.
    if (c->pad == D3DMTL_QUERY_KIND_TIMESTAMP) {
      if (c->offset + 8 > b.length || queue_->query_ts_failed) return;
      for (auto &r : rq_pending_)
        if (r.src == c->buffer && c->offset >= r.src_offset && c->offset < r.src_offset + (uint64_t)r.count * 8) {
          flush_resolves();
          break;
        }
      if (!queue_->query_ts_slice) {
        const uint32_t cap = counter_slice_size("D3D12MTL_QUERY_TS_SLICE", 1024u);
        NSError *err = nil;
        queue_->query_ts_slice = queue_->device->counter_pool.acquire(queue_->device->mtl, cap, &err);
        if (!queue_->query_ts_slice) {
          BERR("GPU timestamp counter heap slice failed: %s", err ? err.localizedDescription.UTF8String : "pool full");
          queue_->query_ts_failed = true;
          return;
        }
      }
      const uint32_t local_slot = queue_->query_ts_next++ & (queue_->query_ts_slice.count - 1u);
      const uint32_t slot = queue_->query_ts_slice.base + local_slot;
      const uint64_t dst_va = b.gpuAddress + c->offset;
      if (kind_ == Kind::Render && render_) {
        [render_ writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLStageFragment
                                      intoHeap:queue_->query_ts_slice.heap atIndex:slot];
        ts_resolve_pending_.push_back({slot, dst_va});
      } else if (kind_ == Kind::Compute && compute_) {
        [compute_ writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                       intoHeap:queue_->query_ts_slice.heap atIndex:slot];
        ts_resolve_pending_.push_back({slot, dst_va});
      } else {
        [cb_ writeTimestampIntoHeap:queue_->query_ts_slice.heap atIndex:slot];
        [cb_ resolveCounterHeap:queue_->query_ts_slice.heap
                      withRange:NSMakeRange(slot, 1)
                     intoBuffer:MTL4BufferRangeMake(dst_va, 8)
                      waitFence:nil
                    updateFence:nil];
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
      vis_want_ = b;
      vis_on_ = true;
      vis_off_ = c->offset;
      if (kind_ == Kind::Render && !gfx_.rts_dirty) {
        if (vis_buf_ == b) [render_ setVisibilityResultMode:MTLVisibilityResultModeCounting offset:c->offset];
        else { gfx_.rts_dirty = true; g_query_splits++; }
      }
    } else {
      if (kind_ == Kind::Render && vis_on_ && vis_buf_ == b && vis_off_ == c->offset)
        [render_ setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
      vis_on_ = false;
    }
  }

  // Resolves wait (D3D12MTL_QUERY_DEFER, live, default 1) across render passes, idle gaps, and
  // consecutive ResolveQueryData calls until the next compute encoder, a barrier, an overlapping
  // BeginQuery, predication, or command list/batch end. Pending items are batched into a single
  // resolve_queries_batch dispatch with one post-batch barrier instead of N dispatches + N barriers.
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
    resolve_batch(v.data(), v.size(), defer_bar);
  }
  void resolve_queries(const d3dmtl_cmd_resolve_queries *c) {
    if (!c->count) return;
    if (query_defer_) {
      if ((c->binary & D3DMTL_RESOLVE_TIMESTAMP) && ts_resolve_pending_.size() >= 512 && kind_ != Kind::None)
        end_encoder();
      rq_pending_.push_back(*c);
      return;
    }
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
    // MUL-12: flush any pending encoder-level timestamp counter resolves before reading src on the GPU.
    if (any_ts && !ts_resolve_pending_.empty()) end_encoder();
    if (kind_ != Kind::Compute) must_barrier_ = true; // ResolveQueryData reads prior pass's visibility results with no D3D12 barrier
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
      // Group consecutive non-overlapping resolves into one parallel GPU dispatch.
      while (end < prep.size() && (end - pos) < 256) {
        const auto &cur = prep[end];
        const uint64_t c_len = (uint64_t)cur.item.n * 8;
        bool clash = false;
        for (size_t j = pos; j < end; j++) {
          const auto &prev = prep[j];
          const uint64_t p_len = (uint64_t)prev.item.n * 8;
          // Dst overlaps any prior src/dst, or prior occlusion zeroing of src overlaps cur src/dst.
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
    if (any_occ) must_barrier_ = true; // Next render pass may reuse visibilityResultBuffer with no D3D12 barrier
    cmp_.pso_dirty = true;
  }

  void clear_uav(const d3dmtl_cmd_clear_uav *c) {
    if (clear_uav_pending_ && c->dst == clear_uav_last_dst_) flush_clear_uav_barrier();
    MTLStages st = 0;
    if (!clear_uav_impl(c, &st)) return; // cleared by a render pass: the next encoder's queue barrier orders it
    // Coalesce consecutive clears on distinct resources; barrier before the next dispatch/copy/EI.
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
  }
  bool clear_uav_pending_ = false;
  d3dmtl_handle clear_uav_last_dst_ = 0;
  MTLStages clear_uav_stage_ = 0;

  // Unpack raw D3D12 ClearUnorderedAccessView pattern bytes into uint4/int4/float4 for CS clear.
  // Returns elem_idx: 0=float, 1=uint, 2=sint, -1=unsupported (fallback to blit).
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
    case MTLPixelFormatR16Float:    fval[0] = rd_f16(0); return 0;
    case MTLPixelFormatRG16Float:   fval[0] = rd_f16(0); fval[1] = rd_f16(1); return 0;
    case MTLPixelFormatRGBA16Float: for (int i = 0; i < 4; i++) fval[i] = rd_f16(i); return 0;
    case MTLPixelFormatR32Float:    fval[0] = rd_f32(0); return 0;
    case MTLPixelFormatRG32Float:   fval[0] = rd_f32(0); fval[1] = rd_f32(1); return 0;
    case MTLPixelFormatRGBA32Float: for (int i = 0; i < 4; i++) fval[i] = rd_f32(i); return 0;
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

  // Returns whether the clear went into the compute encoder (and sets *stage_out).
  bool clear_uav_impl(const d3dmtl_cmd_clear_uav *c, MTLStages *stage_out) {
    uint32_t ps = std::max<uint32_t>(1, std::min<uint32_t>(c->pattern_size, 16));
    if (!c->is_texture) {
      if (!c->size) return false;
      id<MTLBuffer> dst = borrow<id<MTLBuffer>>(c->dst);
      id<MTL4ComputeCommandEncoder> enc = compute();
      sync_before_blit_clear(enc);
      bool same = true;
      for (uint32_t i = 1; i < ps; i++) same &= c->pattern[i] == c->pattern[0];
      if (same) {
        [enc fillBuffer:dst range:NSMakeRange(c->offset, c->size) value:c->pattern[0]];
      } else {
        uint64_t block = std::min<uint64_t>(c->size, (1u << 20) / ps * ps);
        id<MTLBuffer> src = nil;
        uint64_t off = 0;
        pattern_block(c, block, &src, &off);
        for (uint64_t done = 0; done < c->size; done += block)
          [enc copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:c->offset + done
                         size:std::min<uint64_t>(block, c->size - done)];
      }
      note_cmp_stage(MTLStageBlit);
      cmp_had_blit_clear_ = true;
      *stage_out = MTLStageBlit;
      return true;
    }
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dst);
    discarded_.erase(c->dst);
    static const bool pass_clear = getenv("D3D12MTL_PASS_CLEAR") != nullptr; // wrong frames with FSR 3 frame generation
    if (pass_clear && clear_texture_by_pass(c, tex)) return false;
    uint64_t row = (uint64_t)c->width * ps, plane = row * c->height;
    bool zero = true;
    for (uint32_t i = 0; i < ps; i++) zero &= c->pattern[i] == 0;
    // Buffer-backed linear textures (emulated 64-bit Nanite visibility buffers): fill the pixel
    // region directly without reading the zero buffer, preserving the 256-byte pitch header at 0.
    if (zero && tex.buffer != nil && c->level == 0 && c->first_slice == 0 && c->num_slices <= 1 && c->depth <= 1) {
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
    // Zero-read compute clear (D3D12MTL_CLEAR_UAV_CS, live): avoids reading zero_buf/pattern_block,
    // eliminates CPU pattern_block doubling memcpy, and stays in MTLStageDispatch.
    if (clear_uav_cs_ > 0 && c->level == 0 && tex.buffer == nil && (tex.usage & MTLTextureUsageShaderWrite)) {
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
            cp.d = (type_idx == 1) ? ns : nd;
            cp.first_slice = c->first_slice;
            void *pcpu = nullptr;
            uint64_t pva = up_.alloc(sizeof(cp), 16, &pcpu);
            memcpy(pcpu, &cp, sizeof(cp));
            id<MTL4ComputeCommandEncoder> enc = compute();
            [enc setComputePipelineState:pso];
            [queue_->aux_args setTexture:tex.gpuResourceID atIndex:0];
            [queue_->aux_args setAddress:pva atIndex:0];
            [enc setArgumentTable:queue_->aux_args];
            if (type_idx == 2) {
              [enc dispatchThreadgroups:MTLSizeMake((c->width + 7) / 8, (c->height + 7) / 8, (nd + 3) / 4)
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
    // One depth plane at a time keeps the upload small for 3D textures. Zero clears (most of
    // them) copy from the device's zero buffer instead: no upload and no CPU fill.
    id<MTLBuffer> src = nil;
    uint64_t off = 0;
    if (zero)
      src = queue_->device->zeros(plane);
    else
      pattern_block(c, plane, &src, &off);
    id<MTL4ComputeCommandEncoder> enc = compute();
    sync_before_blit_clear(enc);
    for (uint32_t s = 0; s < std::max<uint32_t>(1, c->num_slices); s++)
      for (uint32_t z = 0; z < c->depth; z++)
        [enc copyFromBuffer:src sourceOffset:off sourceBytesPerRow:row sourceBytesPerImage:plane
                 sourceSize:MTLSizeMake(c->width, c->height, 1) toTexture:tex
           destinationSlice:c->first_slice + s destinationLevel:c->level destinationOrigin:MTLOriginMake(0, 0, z)];
    note_cmp_stage(MTLStageBlit);
    cmp_had_blit_clear_ = true;
    *stage_out = MTLStageBlit;
    return true;
  }

  // Deferred clears. On a tile-based GPU a clear as its own render pass writes the whole target
  // to memory, and the pass that draws next reads it all back. A whole-view, single-slice clear
  // is kept pending instead: the next render pass that binds that exact attachment clears it as
  // its load action (in tile memory). Anything else that could touch the target first (copies,
  // dispatches, a pass that does not bind it, the end of the command list) encodes the pending
  // clears as before. D3D12MTL_NO_DEFER_CLEAR=1 turns it off.
  struct PendingClear {
    bool depth;
    d3dmtl_cmd_clear_rtv rtv;
    d3dmtl_cmd_clear_dsv dsv;
    std::vector<int32_t> rects; // rtv.num_rects of {left, top, right, bottom}
  };
  std::vector<PendingClear> pclears_;
  std::vector<d3dmtl_handle> rc_tex_; // profile: targets of rect clears since the last pass began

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
    for (const auto &pc : pclears_) {
      if ((pc.depth ? pc.dsv.dsv.texture : pc.rtv.texture) == tex) return true;
    }
    return false;
  }

  // Commands that cannot read or write a render target before the next pass begins.
  bool keeps_pending_clears(const d3dmtl_cmd_header *h) const {
    switch (h->op) {
    case D3DMTL_CMD_BARRIER: case D3DMTL_CMD_CLEAR_RTV: case D3DMTL_CMD_CLEAR_DSV: case D3DMTL_CMD_SET_PSO:
    case D3DMTL_CMD_SET_RENDER_TARGETS: case D3DMTL_CMD_SET_VIEWPORTS: case D3DMTL_CMD_SET_SCISSORS:
    case D3DMTL_CMD_SET_ROOT_ARGS: case D3DMTL_CMD_SET_DESCRIPTOR_HEAPS: case D3DMTL_CMD_SET_COMPUTE_PSO:
    case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS:
    case D3DMTL_CMD_SET_SO_TARGETS:
    case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_DISCARD:
    case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_SET_PREDICATION: case D3DMTL_CMD_WRITE_IMMEDIATE:
    case D3DMTL_CMD_DRAW: case D3DMTL_CMD_DRAW_INDEXED: case D3DMTL_CMD_DISPATCH_MESH: // begin_render_pass takes or flushes them
      return true;
    case D3DMTL_CMD_COPY_BUFFER:
      return !copy_buf_aliases_clear(reinterpret_cast<const d3dmtl_cmd_copy_buffer *>(h));
    case D3DMTL_CMD_RESOLVE_QUERIES:
      return query_defer_;
    case D3DMTL_CMD_DISPATCH:
      return smart_clear_flush_ && !pclears_from_prev_list_;
    case D3DMTL_CMD_EXECUTE_INDIRECT:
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

  void flush_clears(int why = -1) {
    std::vector<PendingClear> list;
    list.swap(pclears_);
    pclears_from_prev_list_ = false;
    if (profile_on() && !list.empty()) g_clear_why[why >= 0 ? why : std::min<uint32_t>(cur_op_, 60)] += (uint32_t)list.size();
    // Pending colour clears are whole-view clears of distinct attachments: those of one size and sample
    // count (and distinct textures) clear together as the load actions of one pass, not a pass each.
    std::vector<bool> done(list.size());
    for (size_t i = 0; i < list.size(); i++) {
      if (done[i]) continue;
      done[i] = true;
      if (list[i].depth || !clear_batch() || list[i].rtv.num_rects || list[i].rtv.layers > 1) {
        if (list[i].depth) clear_dsv_slice(&list[i].dsv);
        else if (list[i].rtv.layers > 1 && !list[i].rtv.num_rects && list[i].rtv.slice == 0) clear_rtv_layered(&list[i].rtv);
        else clear_rtv_slice(&list[i].rtv, list[i].rtv.slice, list[i].rects.empty() ? nullptr : list[i].rects.data());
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
      if (n == 1) { clear_rtv_slice(group[0], group[0]->slice); continue; }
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
      must_barrier_ = true;
      apply_pending_barrier(enc);
      [enc endEncoding];
      must_barrier_ = true;
    }
  }
  // D3D12MTL_CLEAR_BATCH (live, default 1): 0 = as before 2026-12-05: a pass per flushed clear, whole-rect clears not
  // deferred, a marker in a list's first commands ends the previous list's render pass.
  static bool clear_batch() { return live_value("D3D12MTL_CLEAR_BATCH", 1) != 0; }
  // D3D12MTL_LAYERED_CLEAR (live, default 1): clear multi-slice whole RTVs (e.g. 3D/2DArray volumes) in one
  // layered render pass (renderTargetArrayLength) or deferred load action instead of one pass per slice.
  static bool layered_clear_on() { return live_value("D3D12MTL_LAYERED_CLEAR", 1) != 0; }
  static uint32_t tex_max_layers(id<MTLTexture> t, uint32_t level) {
    if (t.textureType == MTLTextureType3D) return (uint32_t)std::max<NSUInteger>(1, t.depth >> level);
    const uint32_t mult = (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray) ? 6u : 1u;
    return (uint32_t)(t.arrayLength * mult);
  }

  void defer(const PendingClear &pc) {
    // A later clear of the same attachment replaces an earlier pending one.
    for (auto it = pclears_.begin(); it != pclears_.end(); ++it) {
      bool same = it->depth == pc.depth &&
                  (pc.depth ? it->dsv.dsv.texture == pc.dsv.dsv.texture && it->dsv.dsv.level == pc.dsv.dsv.level &&
                                  it->dsv.dsv.slice == pc.dsv.dsv.slice
                            : it->rtv.texture == pc.rtv.texture && it->rtv.level == pc.rtv.level && it->rtv.slice == pc.rtv.slice &&
                                  std::max<uint32_t>(1, it->rtv.layers) == std::max<uint32_t>(1, pc.rtv.layers));
      if (same && !pc.depth && pc.rtv.num_rects) continue; // a rect clear goes after the earlier ones
      if (same) {
        if (pc.depth) { // depth-only then stencil-only clears combine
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
        // A whole clear replaces every earlier pending clear of the attachment (rect ones included).
        pclears_.erase(it);
        defer(pc);
        return;
      }
    }
    pclears_.push_back(pc);
  }

  // Rects that cover the whole level (Cyberpunk 2077 passes the full rect with most of its clears).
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
    const bool whole = !c->num_rects || (clear_batch() && rects_whole(c, tex));
    const bool layered_ok = layered_clear_on() && whole && c->slice == 0 && c->layers > 1 && c->layers <= tex_max_layers(tex, c->level);
    // Rect clears (Cyberpunk 2077: ~38 a frame, small UI targets, each followed by a pass drawing into them) are
    // drawn at the start of that pass instead of a pass of their own (D3D12MTL_RECT_CLEAR_DEFER, live, default 1).
    if (defer_clears() && (c->layers <= 1 || layered_ok) && (whole || (clear_batch() && live_value("D3D12MTL_RECT_CLEAR_DEFER", 1) != 0))) {
      if (kind_ == Kind::Render) end_encoder(); // the next draw starts a new pass that clears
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
    flush_clears(); // earlier pending clears (of this target too) come first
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

  // Rect clear draws: a full-screen triangle per rect, clipped by a scissor. The caller restores state.
  void draw_clear_rects(id<MTL4RenderCommandEncoder> enc, id<MTLRenderPipelineState> pso, id<MTLTexture> tex, uint32_t level,
                        const float color[4], const int32_t *rects, uint32_t num_rects) {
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
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
  }

  void clear_rtv_layered(const d3dmtl_cmd_clear_rtv *c) {
    discarded_.erase(c->texture);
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
    must_barrier_ = true;
    apply_pending_barrier(enc);
    [enc endEncoding];
    must_barrier_ = true;
  }

  void clear_rtv_slice(const d3dmtl_cmd_clear_rtv *c, uint32_t slice, const int32_t *rects = nullptr) {
    discarded_.erase(c->texture);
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
    // Rects (Cyberpunk 2077 clears parts of its targets): a draw per rect clipped by a scissor.
    // Rects that cover the whole level are a plain clear.
    const int64_t lw = std::max<int64_t>(1, (int64_t)tex.width >> c->level), lh = std::max<int64_t>(1, (int64_t)tex.height >> c->level);
    bool whole = !c->num_rects || !rects;
    for (uint32_t i = 0; i < c->num_rects && !whole; i++)
      whole = rects[i * 4] <= 0 && rects[i * 4 + 1] <= 0 && rects[i * 4 + 2] >= lw && rects[i * 4 + 3] >= lh;
    id<MTLRenderPipelineState> pso = whole ? nil : clear_pipeline(queue_->device, tex.pixelFormat, tex.sampleCount);
    if (!whole && pso) pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    else if (!whole) BERR("ClearRenderTargetView with rects: no clear pipeline for format %lu; clearing the whole view",
                          (unsigned long)tex.pixelFormat);
    id<MTL4RenderCommandEncoder> enc = [cb_ renderCommandEncoderWithDescriptor:pass];
    g_enc_site[3]++;
    must_barrier_ = true;
    apply_pending_barrier(enc);
    if (!whole && pso) draw_clear_rects(enc, pso, tex, c->level, c->color, rects, c->num_rects);
    [enc endEncoding];
    must_barrier_ = true;
  }

  void clear_dsv(const d3dmtl_cmd_clear_dsv *c) {
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dsv.texture);
    const int32_t *rects = c->num_rects ? reinterpret_cast<const int32_t *>(c + 1) : nullptr;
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

  void clear_dsv_slice(const d3dmtl_cmd_clear_dsv *c, const int32_t *rects = nullptr) {
    discarded_.erase(c->dsv.texture);
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    id<MTLTexture> tex = borrow<id<MTLTexture>>(c->dsv.texture);
    const bool partial = c->num_rects > 0 && rects != nullptr;
    pass.depthAttachment.texture = tex;
    pass.depthAttachment.level = c->dsv.level;
    pass.depthAttachment.slice = c->dsv.slice;
    pass.depthAttachment.loadAction = (!partial && (c->flags & D3DMTL_CLEAR_DEPTH)) ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = c->depth;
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
    must_barrier_ = true;
    apply_pending_barrier(enc);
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
        float z = c->depth;
        memcpy(cpu, &z, 4);
        [queue_->aux_args setAddress:va atIndex:0];
        [enc setArgumentTable:queue_->aux_args atStages:MTLRenderStageVertex];
        for (uint32_t i = 0; i < c->num_rects; i++) {
          int64_t x0 = std::clamp<int64_t>(rects[i * 4], 0, lw), y0 = std::clamp<int64_t>(rects[i * 4 + 1], 0, lh);
          int64_t x1 = std::clamp<int64_t>(rects[i * 4 + 2], 0, lw), y1 = std::clamp<int64_t>(rects[i * 4 + 3], 0, lh);
          if (x1 <= x0 || y1 <= y0) continue;
          [enc setScissorRect:(MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}];
          [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
      }
    }
    [enc endEncoding];
    must_barrier_ = true;
  }

  // Size of the first bound render target, for default viewports and scissor clamping.
  // Extent of an attachment-less pass: the union of the viewports.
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
    if (noattach_w_ && !gfx_.rts.num_rts && !gfx_.rts.dsv.texture) {
      *w = noattach_w_;
      *h = noattach_h_;
      return true;
    }
    if (!gfx_.rts.num_rts && gfx_.rts.dsv.texture) {
      id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.dsv.texture);
      *w = std::max<uint32_t>(1, (uint32_t)t.width >> gfx_.rts.dsv.level);
      *h = std::max<uint32_t>(1, (uint32_t)t.height >> gfx_.rts.dsv.level);
      return true;
    }
    for (uint32_t i = 0; i < gfx_.rts.num_rts; i++) {
      if (gfx_.rts.rt[i].texture) {
        id<MTLTexture> t = borrow<id<MTLTexture>>(gfx_.rts.rt[i].texture);
        *w = std::max<uint32_t>(1, (uint32_t)t.width >> gfx_.rts.rt[i].level);
        *h = std::max<uint32_t>(1, (uint32_t)t.height >> gfx_.rts.rt[i].level);
        return true;
      }
    }
    return false;
  }

  bool pass_uav_ = false; // a draw of the open render pass used a shader that declares a UAV
  bool pass_drew_ = false; // the open render pass has a draw (its vertex stage does work)
  // D3D12MTL_LATE_VERTEX (live, default 1 since 2026-11-30, 0 turns it off; idea from Mullion's "late" passes, github.com/dttdrv/mullion): a render
  // pass whose barrier only orders fragment work (the D3D12 barriers since the pass before name only
  // pixel-shader, render-target or depth consumers) lets its vertex stage start while the pass before
  // still shades fragments. Its fragments wait for all earlier work as usual (queue barrier, fragment
  // stage only); its vertex stages wait for queue_->late_fence, which the pass before updates once its
  // own vertex stage is done. That pass waited for all work before it, so this pass's vertices still
  // see everything before it. Only right after a render pass that drew, wrote no UAV and was not late
  // itself, inside one command list (a list start orders everything), with no encoder in between.
  // 2 = no fence wait (measurement only). On M1 the GPU starts render passes in order, so a pass's
  // vertices cannot start before the pass before them began (which waited for everything): the
  // fence is what Metal's rules need, and tests/m4_latevertex passes even without it.
  const int late_vertex_ = (int)live_value("D3D12MTL_LATE_VERTEX", 1);
  bool late_ready_ = false;  // the encoder just ended was such a render pass and updated the fence
  const int late_force_ = (int)live_value("D3D12MTL_LATE_FORCE", 1); // 2 = no mid-pass barrier (tests only: must fail)
  bool late_vs_barrier_ = false;
  bool late_vs_synced_ = true;
  bool late_vs_owed_ = false; // the late pass just ended still owed its mid-pass barrier
  const bool late_chain_ = live_value("D3D12MTL_LATE_CHAIN", 1) != 0; // a late pass whose barrier ordered vertex work: owed before a draw reading resources
  bool late_pass_ = false;   // the open render pass started late

  static bool same_targets(const d3dmtl_cmd_set_render_targets &a, const d3dmtl_cmd_set_render_targets &b) {
    if (a.num_rts != b.num_rts || a.dsv_has_stencil != b.dsv_has_stencil) return false;
    if (memcmp(&a.dsv, &b.dsv, sizeof(a.dsv))) return false;
    for (uint32_t i = 0; i < a.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (memcmp(&a.rt[i], &b.rt[i], sizeof(a.rt[i]))) return false;
    return true;
  }

  // Returns true if `want` can run inside an already-open render pass whose physical attachments
  // are `phys` by setting a logical->physical color attachment map (exact DSV & layer count match;
  // every non-null `want.rt[i]` matches a unique `phys.rt[p]`). Unused logical slots are assigned
  // empty (`nil`) physical slots first so a PSO declaring extra RTVFormats cannot corrupt dropped
  // physical targets; if all 8 physical slots are non-null, `out_conflict_mask` flags those slots.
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

  // Conservative look-ahead for Track D (D3D12MTL_TBDR_DONTCARE): returns true only if `tex` is
  // guaranteed to be discarded or whole-view cleared after this render pass ends and before any GPU
  // command that could read it, scanning the remainder of this list and any following lists in the
  // same submit.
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
        case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
          stays = true; break;
        case D3DMTL_CMD_EXECUTE_INDIRECT:
          stays = reinterpret_cast<const d3dmtl_cmd_execute_indirect *>(h)->kind != D3DMTL_EI_DISPATCH; break;
        case D3DMTL_CMD_FILL_U64:
          stays = is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h)); break;
        default: break;
        }
        if (stays) { p += h->size; continue; }
        in_cur_pass = false;
      }
      switch (h->op) {
      case D3DMTL_CMD_DISCARD:
        if (reinterpret_cast<const d3dmtl_cmd_discard *>(h)->texture == tex) return 1;
        break;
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
      case D3DMTL_CMD_SET_INDEX_BUFFER: case D3DMTL_CMD_SET_VERTEX_BUFFERS: case D3DMTL_CMD_SET_SO_TARGETS:
      case D3DMTL_CMD_SET_BLEND_FACTOR:
      case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_QUERY: case D3DMTL_CMD_WRITE_IMMEDIATE:
        break;
      case D3DMTL_CMD_FILL_U64:
        if (!is_cpu_fill(reinterpret_cast<const d3dmtl_cmd_fill_u64 *>(h))) return -1;
        break;
      default:
        return -1; // any draw, dispatch, copy, resolve, clear_uav, metalfx, etc. could read tex
      }
      p += h->size;
    }
    return 0; // inconclusive: keep scanning subsequent command lists in the same submit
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
    // Pending clears of this pass's attachments become its load actions; the others are
    // encoded now, before anything in the pass can sample them.
    uint32_t pass_layers = 1;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (gfx_.rts.rt[i].texture) pass_layers = std::max<uint32_t>(pass_layers, gfx_.rts.rt[i].layers);
    if (gfx_.rts.dsv.texture) pass_layers = std::max<uint32_t>(pass_layers, gfx_.rts.dsv.layers);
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
        if (pc.rtv.num_rects) continue; // drawn once the pass has begun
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
    hoist_copy_buffers();
    hoist_ei_prepass();
    end_encoder();
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    bool any = false;
    bool has_dc_store = false;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++) {
      const d3dmtl_rt_binding &b = gfx_.rts.rt[i];
      if (!b.texture) continue;
      id<MTLTexture> t = borrow<id<MTLTexture>>(b.texture);
      pass.colorAttachments[i].texture = t;
      pass.colorAttachments[i].level = b.level;
      if (t.textureType == MTLTextureType3D) pass.colorAttachments[i].depthPlane = b.slice;
      else pass.colorAttachments[i].slice = b.slice;
      pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
      pass.colorAttachments[i].storeAction = MTLStoreActionStore;
      if (rt_clear[i]) {
        const float *col = rt_clear[i]->rtv.color;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].clearColor = clear_color(t.pixelFormat, col);
      } else if (tbdr_dontcare_ && discarded_.count(b.texture)) {
        pass.colorAttachments[i].loadAction = MTLLoadActionDontCare;
        g_tbdr_load_dc++;
      }
      if (tbdr_dontcare_ && b.layers <= 1 && will_be_overwritten_before_read(b.texture, false, b.level, b.slice)) {
        pass.colorAttachments[i].storeAction = MTLStoreActionDontCare;
        has_dc_store = true;
        g_tbdr_store_dc++;
      }
      discarded_.erase(b.texture);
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
        pass.depthAttachment.clearDepth = ds_clear->dsv.depth;
      } else if (tbdr_dontcare_ && discarded_.count(gfx_.rts.dsv.texture)) {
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
        } else if (tbdr_dontcare_ && discarded_.count(gfx_.rts.dsv.texture)) {
          pass.stencilAttachment.loadAction = MTLLoadActionDontCare;
        }
      }
      discarded_.erase(gfx_.rts.dsv.texture);
      any = true;
    }
    // Profile: depth-only passes that load their depth (D3D12MTL_PROFILE): attachment and viewport sizes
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
    // Layered views (SV_RenderTargetArrayIndex from the vertex shader): all their slices.
    uint32_t layers = 1;
    for (uint32_t i = 0; i < gfx_.rts.num_rts && i < D3DMTL_MAX_RTS; i++)
      if (gfx_.rts.rt[i].texture) layers = std::max<uint32_t>(layers, gfx_.rts.rt[i].layers);
    if (gfx_.rts.dsv.texture) layers = std::max<uint32_t>(layers, gfx_.rts.dsv.layers);
    if (layers > 1) pass.renderTargetArrayLength = layers;
    if (!any) {
      // UAV-only rasterization (no render targets, no depth): an attachment-less pass sized by
      // the viewports, at the pipeline's sample count. For FBF-rewritten Nanite PSOs (Pipeline::a64_fbf),
      // attach the buffer-backed RG32Uint texture as colorAttachments[0] (tile-local SRAM RMW).
      // For opaque Nanite PSOs whose 64-bit depth word equals SV_Position.z (Pipeline::a64_hsr),
      // attach a 0-byte memoryless Depth32Float cleared to 0 (Reversed-Z) for Apple TBDR HSR.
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
        noattach_fbf_tex_ = nil;
        if ((!w || !h) && gfx_.pso && gfx_.pso->stream_out) { w = 1; h = 1; }
      }
      if (!w || !h) {
        static std::atomic<int> logged{0};
        if (logged++ < 10)
          BERR("draw without render targets, depth or viewport (PSO #%u %s)",
               gfx_.pso ? gfx_.pso->id : 0u, gfx_.pso ? gfx_.pso->name.c_str() : "none");
        return false;
      }
      const uint32_t samples = fbf_tex ? (uint32_t)fbf_tex.sampleCount
                                       : (gfx_.pso ? std::max<uint32_t>(1, gfx_.pso->samples) : 1);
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
      noattach_w_ = noattach_h_ = 0;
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
    vis_buf_ = vis_want_;
    if (vis_buf_) {
      pass.visibilityResultBuffer = vis_buf_;
      pass.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    }
    if (rt_remap_pso_on()) pass.supportColorAttachmentMapping = YES;
    render_ = [cb_ renderCommandEncoderWithDescriptor:pass];
    pass_rts_ = gfx_.rts;
    pass_remapped_ = false;
    pass_dropped_rt_ = false;
    pass_has_dontcare_store_ = has_dc_store;
    pass_map_conflict_mask_ = 0;
    if (vis_buf_ && vis_on_) [render_ setVisibilityResultMode:MTLVisibilityResultModeCounting offset:vis_off_];
    g_enc_site[5]++;
    sum_->render_encoders++;
    kind_ = Kind::Render;
    if (noattach_fbf_tex_) {
      // Order any prior compute/UAV writes to the backing buffer before FBF tile load (even without a D3D12 UAV barrier).
      pending_after_ |= MTLStageAll;
      pending_before_ |= MTLStageFragment | MTLStageTile;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
    }
    apply_pending_barrier(render_);
    bool vis_off = false; // clear draws must not count in an occlusion query
    for (auto &pc : taken) {
      if (pc.depth || !pc.rtv.num_rects) continue;
      if (vis_buf_ && vis_on_ && !vis_off) { [render_ setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:vis_off_]; vis_off = true; }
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
    if (vis_off) [render_ setVisibilityResultMode:MTLVisibilityResultModeCounting offset:vis_off_];
    [render_ setArgumentTable:queue_->args
                     atStages:MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject | MTLRenderStageMesh];
    gfx_.rts_dirty = false;
    gfx_.pso_dirty = gfx_.vps_dirty = gfx_.scs_dirty = gfx_.dyn_dirty = true; // state does not survive encoders
    return true;
  }

  // Render pass, pipeline and fixed-function state, heaps, vertex buffers, root arguments: all
  // a draw needs except its parameters.
  bool prepare_draw(bool force_vs_barrier = false) {
    if (!gfx_.pso) { BERR("draw without a pipeline state"); return false; }
    if (gfx_.pso->async) { // a skipped proxy (mode 2): the real pipeline may be ready by now
      if (Pipeline *r = gfx_.pso->async->ready()) { gfx_.pso = r; gfx_.pso_dirty = true; }
    }
    if (gfx_.pso->placeholder || skipped(gfx_.pso)) return false;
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
    if (kind_ == Kind::Render && !gfx_.rts_dirty &&
        ((pass_remapped_ && !gfx_.pso->rt_remap_inherited) ||
         (pass_dropped_rt_ && (gfx_.pso->rt_mask & pass_map_conflict_mask_) != 0))) {
      gfx_.rts_dirty = true;
    }
    if (gfx_.pso->writes_uav) discarded_.clear();
    if ((kind_ != Kind::Render || gfx_.rts_dirty) && !begin_render_pass()) return false;
    uint32_t w = 1, h = 1;
    if (gfx_.vps_dirty || gfx_.scs_dirty) rt_size(&w, &h);

    if (gfx_.pso_dirty) {
      [render_ setRenderPipelineState:gfx_.pso->pso];
      [render_ setCullMode:(MTLCullMode)gfx_.pso_cmd.cull_mode];
      [render_ setFrontFacingWinding:(MTLWinding)gfx_.pso_cmd.winding];
      [render_ setTriangleFillMode:(MTLTriangleFillMode)gfx_.pso_cmd.fill_mode];
      [render_ setDepthClipMode:(MTLDepthClipMode)gfx_.pso_cmd.depth_clip_mode];
      id<MTLDepthStencilState> ds = (noattach_w_ && !noattach_has_depth_ && gfx_.pso->a64_hsr) ? nil : gfx_.pso->depth_stencil;
      [render_ setDepthStencilState:ds];
      [render_ setDepthBias:gfx_.pso_cmd.depth_bias slopeScale:gfx_.pso_cmd.depth_bias_slope clamp:gfx_.pso_cmd.depth_bias_clamp];
      gfx_.pso_dirty = false;
    }
    if (gfx_.dyn_dirty) {
      [render_ setBlendColorRed:gfx_.blend[0] green:gfx_.blend[1] blue:gfx_.blend[2] alpha:gfx_.blend[3]];
      [render_ setStencilReferenceValue:gfx_.stencil_ref];
      gfx_.dyn_dirty = false;
    }
    if (gfx_.vps_dirty) {
      MTLViewport vp[D3DMTL_MAX_VIEWPORTS];
      uint32_t n = std::min<uint32_t>(gfx_.vps.count, D3DMTL_MAX_VIEWPORTS);
      for (uint32_t i = 0; i < n; i++) {
        const float *v = gfx_.vps.vp[i];
        vp[i] = (MTLViewport){v[0], v[1], v[2], v[3], v[4], v[5]};
      }
      if (!n) { vp[0] = (MTLViewport){0, 0, (double)w, (double)h, 0, 1}; n = 1; }
      [render_ setViewports:vp count:n];
      gfx_.vps_dirty = false;
    }
    if (gfx_.scs_dirty) {
      // D3D12 rects may exceed the target; Metal requires them inside it.
      MTLScissorRect sr[D3DMTL_MAX_VIEWPORTS];
      uint32_t n = std::min<uint32_t>(gfx_.scs.count, D3DMTL_MAX_VIEWPORTS);
      for (uint32_t i = 0; i < n; i++) {
        const int32_t *r = gfx_.scs.rect[i];
        int32_t l = std::clamp<int32_t>(r[0], 0, w), t = std::clamp<int32_t>(r[1], 0, h);
        int32_t rr = std::clamp<int32_t>(r[2], l, w), b = std::clamp<int32_t>(r[3], t, h);
        sr[i] = (MTLScissorRect){(NSUInteger)l, (NSUInteger)t, (NSUInteger)(rr - l), (NSUInteger)(b - t)};
      }
      if (!n) { sr[0] = (MTLScissorRect){0, 0, w, h}; n = 1; }
      [render_ setScissorRects:sr count:n];
      gfx_.scs_dirty = false;
    }

    // Root arguments and MSC's draw parameters. Metal 4 has no setVertexBytes: both live in
    // upload memory and are bound by address; the encoder snapshots the table at the draw.
    if (!gfx_.root_args) {
      void *cpu = nullptr;
      gfx_.root_args = up_.alloc(16, 16, &cpu);
      memset(cpu, 0, 16);
    }
    bind_heaps();
    if (gfx_.root_args != bound_root_args_) {
      [queue_->args setAddress:gfx_.root_args atIndex:kIRArgumentBufferBindPoint];
      bound_root_args_ = gfx_.root_args;
    }
    if (!gfx_.pso->has_high_vb) {
      if (bound_high_vb_) {
        bound_high_vb_ = false;
        memset(bound_vbs_, 0, sizeof(bound_vbs_));
        vb_dirty_mask_ = ~0u;
      }
      uint32_t m = vb_dirty_mask_ & ((1u << kMetalVertexBufferSlots) - 1u);
      vb_dirty_mask_ = 0;
      while (m) {
        const uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= m - 1u;
        if (gfx_.vbs[i].va && (gfx_.vbs[i].va != bound_vbs_[i].va || gfx_.vbs[i].stride != bound_vbs_[i].stride)) {
          [queue_->args setAddress:gfx_.vbs[i].va attributeStride:gfx_.vbs[i].stride atIndex:kIRVertexBufferBindPoint + i];
          bound_vbs_[i] = gfx_.vbs[i];
        }
      }
    } else {
      bound_high_vb_ = true;
      vb_dirty_mask_ = 0;
      for (uint32_t phys = 0; phys < kMetalVertexBufferSlots; phys++) {
        const uint32_t d3d_slot = gfx_.pso->vb_phys_to_d3d[phys];
        const auto &vb = gfx_.vbs[d3d_slot];
        if (vb.va && (vb.va != bound_vbs_[phys].va || vb.stride != bound_vbs_[phys].stride)) {
          [queue_->args setAddress:vb.va attributeStride:vb.stride atIndex:kIRVertexBufferBindPoint + phys];
          bound_vbs_[phys] = vb;
        }
      }
    }
    // queue_->zero_vb is permanently bound at kIRVertexBufferBindPoint + kMetalVertexBufferSlots in queue_create.
    if (late_pass_ && !late_vs_synced_ &&
        (force_vs_barrier || (late_vs_barrier_ && (gfx_.pso->vs_reads || gfx_.pso->gs || gfx_.pso->tess || gfx_.pso->mesh)))) {
      late_vs_barrier_ = false;
      late_vs_synced_ = true;
      if (keep_late_pass_) unsynced_compute_ = false;
      g_late_vs_barriers++;
      [render_ barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageVertex | MTLStageObject | MTLStageMesh
                     visibilityOptions:MTL4VisibilityOptionDevice];
    }
    pass_drew_ = true;
    return true;
  }

  // Static uint16 draw-uniforms stored in queue_->zero_vb at offsets 16 (0), 32 (1), 48 (2).
  uint64_t draw_uniforms_va(uint16_t index_mode) const {
    return queue_->zero_vb.gpuAddress + 16ull * (1u + (index_mode <= 2u ? index_mode : 0u));
  }

  struct PredParams {
    uint64_t pred_va, dst_va;
    uint32_t op, words;
    uint32_t vals[6];
  };
  // GPU-ordered SetPredication evaluator: writes original indirect args or 0s into `dst_va` on the GPU (zero CPU stall).
  uint64_t emit_pred_args(uint32_t words, const uint32_t *vals, bool in_compute) {
    void *dcpu = nullptr;
    uint64_t dst_va = up_.alloc(32, 16, &dcpu);
    memset(dcpu, 0, 32);
    PredParams *pp = nullptr;
    uint64_t p_va = up_.alloc(sizeof(PredParams), 16, (void **)&pp);
    memset(pp, 0, sizeof(*pp));
    pp->pred_va = pred_va_;
    pp->dst_va = dst_va;
    pp->op = pred_op_;
    pp->words = std::min<uint32_t>(words, 6u);
    for (uint32_t k = 0; k < pp->words; k++) pp->vals[k] = vals[k];
    if (!in_compute) end_encoder();
    const bool was_compute = kind_ == Kind::Compute;
    id<MTL4ComputeCommandEncoder> enc = compute();
    const MTLStages st = MTLStageDispatch | MTLStageBlit;
    if (was_compute) {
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
    return dst_va;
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
    memcpy(static_cast<uint8_t *>(so_cpu) + p->so_cb_offset, so_cb, sizeof(so_cb));
    [queue_->args setAddress:so_va atIndex:kIRArgumentBufferBindPoint];
    bound_root_args_ = 0;
  }

  void finish_so_draw(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci, MTLStages producer_stage) {
    const Pipeline *p = gfx_.pso;
    const uint32_t count = c ? c->vertex_count : ci->index_count;
    const uint32_t instances = c ? c->instance_count : ci->instance_count;
    uint64_t prims = count;
    if (p->gs) {
      const uint32_t prim = c ? c->primitive : ci->primitive;
      if (prim == 1) prims = count / 2;       // LineList
      else if (prim == 2) prims = count > 1 ? count - 1 : 0; // LineStrip
      else if (prim == 3) prims = count / 3;  // TriangleList
      else if (prim == 4) prims = count > 2 ? count - 2 : 0; // TriangleStrip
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
        wi_pending_.push_back({gfx_.so_targets[s].filled_size_va + 4u, (uint32_t)(next_b >> 32), 0u});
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

  void draw(const d3dmtl_cmd_draw *c, const d3dmtl_cmd_draw_indexed *ci) {
    uint64_t pred_indirect = 0;
    if (pred_enabled_ && gfx_.pso && gfx_.pso->async) {
      if (Pipeline *r = gfx_.pso->async->ready()) gfx_.pso = r;
    }
    const uint32_t pred_imult =
        (gfx_.pso && !gfx_.pso->gs && !gfx_.pso->tess) ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult) : 1u;
    if (pred_enabled_ && !(gfx_.pso && (gfx_.pso->gs || gfx_.pso->tess))) {
      if (c) {
        const uint32_t vals[4] = {c->vertex_count, c->instance_count * pred_imult, c->start_vertex, c->start_instance};
        pred_indirect = emit_pred_args(4, vals, false);
      } else {
        const uint32_t vals[5] = {ci->index_count, ci->instance_count * pred_imult, ci->start_index, (uint32_t)ci->base_vertex,
                                  ci->start_instance};
        pred_indirect = emit_pred_args(5, vals, false);
      }
    }
    if (!prepare_draw(/*force_vs_barrier=*/pred_indirect != 0)) return;
    sum_->draws++;
    sum_->use(gfx_.pso);
    peek_after_draw_ = true;
    if (gfx_.pso->writes_uav) pass_uav_ = true;
    if (peek_tex_ && gfx_.pso && peek_names_.size() < 300 && peek_names_.find(gfx_.pso->name) == std::string::npos)
      peek_names_ += "#" + std::to_string(gfx_.pso->id) + " " + gfx_.pso->name + " ";
    if (pred_indirect) {
      if (gfx_.pso->mesh) { BERR("a draw with a mesh shader pipeline (skipped)"); return; }
      const uint16_t index_mode = ci ? (uint16_t)(gfx_.ib.index_type + 1) : 0;
      [queue_->args setAddress:pred_indirect atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
      [queue_->args setAddress:draw_uniforms_va(index_mode) atIndex:kIRArgumentBufferUniformsBindPoint];
      if (c) {
        [render_ drawPrimitives:(MTLPrimitiveType)c->primitive indirectBuffer:pred_indirect];
        return;
      }
      if (!gfx_.ib.va) { BERR("DrawIndexedInstanced without an index buffer"); return; }
      [render_ drawIndexedPrimitives:(MTLPrimitiveType)ci->primitive indexType:(MTLIndexType)gfx_.ib.index_type
                         indexBuffer:gfx_.ib.va indexBufferLength:gfx_.ib.size indirectBuffer:pred_indirect];
      return;
    }
    // MSC draw parameters: IRRuntimeDrawArgument (16 bytes) or IRRuntimeDrawIndexedArgument
    // (20 bytes) at index 4, and a uint16 at index 5: 0 = non-indexed, else MTLIndexType + 1.
    void *cpu = nullptr;
    uint64_t params = up_.alloc(32, 16, &cpu);
    uint32_t *dp = static_cast<uint32_t *>(cpu);
    uint16_t index_mode = 0;
    const uint32_t imult =
        (gfx_.pso && !gfx_.pso->gs && !gfx_.pso->tess) ? std::max<uint32_t>(1u, gfx_.pso->gs_inst_mult) : 1u;
    if (c) {
      dp[0] = c->vertex_count;
      dp[1] = c->instance_count * imult;
      dp[2] = c->start_vertex;
      dp[3] = c->start_instance;
    } else {
      dp[0] = ci->index_count;
      dp[1] = ci->instance_count * imult;
      dp[2] = ci->start_index;
      dp[3] = (uint32_t)ci->base_vertex;
      dp[4] = ci->start_instance;
      index_mode = (uint16_t)(gfx_.ib.index_type + 1);
    }
    if (gfx_.pso->gs || gfx_.pso->tess) { draw_mesh(c, ci, params); return; }
    if (gfx_.pso->mesh) { BERR("a draw with a mesh shader pipeline (skipped)"); return; }
    const bool is_so = gfx_.pso->stream_out;
    if (is_so) bind_so_args(c, ci);
    auto finish_so = [&]() { if (is_so) finish_so_draw(c, ci, MTLStageVertex); };
    [queue_->args setAddress:params atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
    [queue_->args setAddress:draw_uniforms_va(index_mode) atIndex:kIRArgumentBufferUniformsBindPoint];
    if (c) {
      [render_ drawPrimitives:(MTLPrimitiveType)c->primitive vertexStart:c->start_vertex vertexCount:c->vertex_count
                instanceCount:c->instance_count * imult baseInstance:c->start_instance];
      finish_so();
      return;
    }
    if (!gfx_.ib.va) { BERR("DrawIndexedInstanced without an index buffer"); return; }
    uint32_t isize = gfx_.ib.index_type == MTLIndexTypeUInt32 ? 4 : 2;
    uint64_t first = (uint64_t)ci->start_index * isize;
    if (first >= gfx_.ib.size) return;
    const uint64_t ib_va = gfx_.ib.va + first;
    // MUL-09 (FB23291220): Metal 4 drawIndexedPrimitives requires 4-byte aligned indexBuffer VA even
    // for R16_UINT. When StartIndexLocation is odd ((ib_va & 3) == 2), back up by 2 bytes to the
    // 4-byte aligned address and pass indexStart=1 via indirect arguments (0 copies, 0 encoder split).
    if ((ib_va & 3ull) != 0ull && gfx_.ib.index_type == MTLIndexTypeUInt16 && ib_va >= gfx_.ib.va + 2ull) {
      const uint64_t aligned_va = ib_va - 2ull;
      void *icpu = nullptr;
      const uint64_t ind_va = up_.alloc(sizeof(MTLDrawIndexedPrimitivesIndirectArguments), 16, &icpu);
      auto *ia = static_cast<MTLDrawIndexedPrimitivesIndirectArguments *>(icpu);
      ia->indexCount = ci->index_count;
      ia->instanceCount = ci->instance_count * imult;
      ia->indexStart = 1u;
      ia->baseVertex = ci->base_vertex;
      ia->baseInstance = ci->start_instance;
      [render_ drawIndexedPrimitives:(MTLPrimitiveType)ci->primitive
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:aligned_va
                   indexBufferLength:gfx_.ib.size - (aligned_va - gfx_.ib.va)
                      indirectBuffer:ind_va];
      finish_so();
      return;
    }
    [render_ drawIndexedPrimitives:(MTLPrimitiveType)ci->primitive indexCount:ci->index_count
                         indexType:(MTLIndexType)gfx_.ib.index_type indexBuffer:ib_va
                 indexBufferLength:gfx_.ib.size - first instanceCount:ci->instance_count * imult
                        baseVertex:ci->base_vertex baseInstance:ci->start_instance];
    finish_so();
  }

  // DispatchMesh: the object grid (amplification shader) or the mesh grid.
  void dispatch_mesh(const d3dmtl_cmd_dispatch *c) {
    if (!c->x || !c->y || !c->z) return;
    uint64_t pred_indirect = 0;
    if (pred_enabled_) {
      const uint32_t vals[3] = {c->x, c->y, c->z};
      pred_indirect = emit_pred_args(3, vals, false);
    }
    if (!prepare_draw(/*force_vs_barrier=*/pred_indirect != 0)) return;
    if (!gfx_.pso->mesh) { BERR("DispatchMesh without a mesh shader pipeline (skipped)"); return; }
    sum_->draws++;
    sum_->use(gfx_.pso);
    pass_uav_ = true;
    if (pred_indirect) {
      [render_ drawMeshThreadgroupsWithIndirectBuffer:pred_indirect threadsPerObjectThreadgroup:mesh_object_threads()
                            threadsPerMeshThreadgroup:gfx_.pso->mesh_threads];
      return;
    }
    [render_ drawMeshThreadgroups:MTLSizeMake(c->x, c->y, c->z) threadsPerObjectThreadgroup:mesh_object_threads()
        threadsPerMeshThreadgroup:gfx_.pso->mesh_threads];
  }
  MTLSize mesh_object_threads() const {
    const MTLSize o = gfx_.pso->object_threads;
    return o.width ? o : MTLSizeMake(1, 1, 1);
  }

  // A draw through an emulated geometry shader (MSC): IRRuntimeDrawPrimitivesGeometryEmulation /
  // IRRuntimeDrawIndexedPrimitivesGeometryEmulation from metal_irconverter_runtime.h, for Metal 4.
  // The object stage (vertex shader) runs one thread per input vertex and hands primitives to mesh
  // threadgroups (geometry shader); vertex buffers are read through an IRRuntimeVertexBuffers
  // table. `params` already holds the IRRuntimeDrawParams.
  struct IRDrawInfo {
    uint16_t indexType;
    uint8_t primitiveTopology, threadsPerPatch;
    uint16_t maxInputPrimitivesPerMeshThreadgroup, objectThreadgroupVertexStride, meshThreadgroupPrimitiveStride;
    uint16_t gsInstanceCount, patchesPerObjectThreadgroup, inputControlPointsPerPatch;
    uint64_t indexBuffer;
  };
  static_assert(sizeof(IRDrawInfo) == 24);
  struct IRVertexBuffer { uint64_t addr; uint32_t length, stride; };

  // The draw info, the draw arguments and the vertex buffer table of an emulated geometry/tessellation draw.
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

  // The draw info and threadgroup sizes of a draw through emulated geometry or tessellation (MSC):
  // IRRuntimeDraw(Indexed)PrimitivesGeometryEmulation / IRRuntime4Draw(Indexed)PatchesTessellationEmulation.
  // Tessellation: the object stage runs the vertex and hull shaders for a group of patches, the mesh stage the
  // tessellator and the domain shader; all patch-list topologies are IRRuntimePrimitiveTypeTriangle and the control
  // points per patch come from the hull shader. The object threadgroup count is
  // (count - overlap + stride - 1) / stride by instances, stride = info.objectThreadgroupVertexStride.
  bool mesh_setup(uint32_t prim, bool indexed, uint32_t instances, IRDrawInfo *info, MTLSize *obj, MTLSize *mesh,
                  uint32_t *overlap) {
    const Pipeline *p = gfx_.pso;
    *info = {};
    info->indexType = indexed ? (uint16_t)(gfx_.ib.index_type + 1) : 0;
    if (indexed) {
      if (!gfx_.ib.va) { BERR("indexed draw without an index buffer"); return false; }
      info->indexBuffer = gfx_.ib.va;
    }
    *mesh = MTLSizeMake(p->gs_max_prims, 1, 1);
    if (p->tess) {
      const uint32_t tg_overlap = p->tess_prim == 1 ? 0 : p->tess_prim == 2 ? 1 : 2; // IRTessellatorThreadgroupVertexOverlap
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
    // MTLPrimitiveType values equal IRRuntimePrimitiveType for point/line/strip/triangle/strip.
    uint32_t verts = prim == 0 ? 1 : prim <= 2 ? 2 : 3;
    *overlap = prim == 2 ? 1 : prim == 4 ? 2 : 0;
    const uint32_t payload = 16384 - 32;
    uint32_t max_verts = ((payload / std::max<uint32_t>(1, p->gs_vertex_size)) / verts) * verts;
    uint32_t prims = std::min(max_verts / verts, 1024u * p->gs_max_prims);
    prims = std::min(prims, 256u / verts);
    // A whole number of mesh threadgroups per object threadgroup: otherwise primitives at the edges of the partial
    // one are lost (MSC's IRRuntimeCalculateDrawInfoForGSEmulation does not round; Elden Ring's embers, 146
    // points of 112 bytes by 7 per mesh threadgroup, lost two per object threadgroup and faulted the GPU).
    if (prims > p->gs_max_prims) prims -= prims % p->gs_max_prims;
    info->primitiveTopology = (uint8_t)prim;
    info->threadsPerPatch = (uint8_t)verts;
    info->maxInputPrimitivesPerMeshThreadgroup = (uint16_t)p->gs_max_prims;
    info->objectThreadgroupVertexStride = (uint16_t)(prims * verts);
    info->meshThreadgroupPrimitiveStride = (uint16_t)p->gs_max_prims;
    (void)instances;
    info->gsInstanceCount = (uint16_t)std::max<uint32_t>(1u, p->gs_instance_count); // HLSL [instance(N)], not draw instanceCount (which is objectThreadgroupCount.height)
    info->patchesPerObjectThreadgroup = (uint16_t)prims;
    info->inputControlPointsPerPatch = (uint8_t)verts;
    *obj = MTLSizeMake(prims * verts + *overlap, 1, 1);
    return true;
  }

  // The hull and domain shaders' root arguments, the tessellator tables (over vertex buffer slot 1, which the next
  // draw binds again), and heaps the shaders declare even when none is set.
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
    IRDrawInfo info;
    MTLSize obj, mesh;
    uint32_t overlap;
    if (!mesh_setup(c ? c->primitive : ci->primitive, !c, instances, &info, &obj, &mesh, &overlap)) return;
    bind_mesh_draw(info, params);
    if (gfx_.pso->tess) bind_tess_extras();
    const bool is_so = gfx_.pso->stream_out;
    if (is_so) bind_so_args(c, ci);
    struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
    const uint32_t stride = info.objectThreadgroupVertexStride;
    const uint32_t tgs = (count - std::min(count, overlap) + stride - 1) / stride;
    if (!tgs) return;
    [render_ drawMeshThreadgroups:MTLSizeMake(tgs, instances, 1) threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
    if (is_so) finish_so_draw(c, ci, MTLStageMesh);
  }

  // ExecuteIndirect pre-pass for command `c` (see execute_indirect), encoded into `enc`. Returns the
  // packed action arguments and, with root patches, the per-command top-level argument buffers.
  struct EiParams { // ei_prepare's Params
    uint64_t src, count, act_out, root_src, root_out;
    uint32_t stride, max, act_off, act_words, root_size, npatch;
    uint32_t patch[D3DMTL_MAX_EI_PATCHES * 3];
    uint32_t kind; // 0 draw, 1 draw indexed, 2 dispatch
    uint32_t inst_mult; // >1 for collapsed multi-face GS (multiplies instance_count only)
    uint64_t stats; // Queue::ei_stats, or 0
    uint32_t slot;
    uint32_t pred_op;
    uint64_t pred_va; // 0 = no predication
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

  // Before a render pass starts: the pre-passes of every indirect draw it will contain (up to the
  // first command that ends the pass) run together in one compute encoder ahead of it. Running
  // them at each draw split the pass every time: ~660 passes and as many full barriers per frame
  // for UE's instance-culled shadow draws (a 520 ms submit).
  struct HoistedEi { const void *cmd; uint64_t act, root_base; };
  std::vector<HoistedEi> hoisted_;
  size_t hoisted_pos_ = 0;
  const uint8_t *next_ = nullptr, *end_ = nullptr; // the command after the one being replayed

  // The same for runs of indirect dispatches (D3D12MTL_EI_COMPUTE_BATCH, live, default 1): at the
  // first one, the pre-passes of it and of every indirect dispatch after it up to the next barrier
  // (or anything but dispatches and their state) run as one batched dispatch. Without it each had a
  // pre-pass between two full in-encoder barriers: ~600 in a row in an Expedition 33 submit (7.7 ms).
  // Valid because D3D12 needs a barrier between writing indirect arguments and using them.
  std::vector<HoistedEi> hoisted_c_;
  size_t hoisted_c_pos_ = 0;
  const d3dmtl_cmd_execute_indirect *hoist_first_ = nullptr; // an indirect draw that begins its pass
  const bool ei_hoist_first_ = live_value("D3D12MTL_EI_HOIST_FIRST", 1) != 0;
  const bool fill_cpu_ = live_value("D3D12MTL_FILL_CPU", 1) != 0;
  const bool cross_list_clear_ = live_value("D3D12MTL_CROSS_LIST_CLEAR", 1) != 0;
  const bool ei_cbatch_ = live_value("D3D12MTL_EI_COMPUTE_BATCH", 1) != 0;
  // Direct zero-prepass ExecuteIndirect for indirect draws (D3D12MTL_EI_DIRECT, live, default 1):
  // when no count buffer, no root patches, 4-byte aligned args/stride, and not GS/tess emulation,
  // pass args_va + action_offset directly to Metal's indirect draw calls, skipping ei_prepare_batch
  // and its hoisted compute encoders (preserving late_vertex chaining across render passes).
  // Indirect dispatches (D3DMTL_EI_DISPATCH) stay on the in-encoder hoist_ei_dispatches/ei_prepare
  // path, which snapshots args_va, orders with in-encoder barriers, and clamps invalid grids
  // (direct indirect dispatches caused 64x64 tile checkerboard tearing during fast spins in CP2077).
  const bool ei_direct_ = live_value("D3D12MTL_EI_DIRECT", 1) != 0;
  const bool ei_direct_disp_ = live_value("D3D12MTL_EI_DIRECT_DISPATCH", 1) != 0;
  const bool cmp_barrier_scope_ = live_value("D3D12MTL_CMP_BARRIER_SCOPE", 1) != 0;
  // Cross-encoder stage-scoped queue barriers (D3D12MTL_STAGE_BARRIERS, live, default 1):
  // overlaps barrier-free Render<->Compute and Fragment-only Compute->Render transitions.
  const bool stage_barriers_ = live_value("D3D12MTL_STAGE_BARRIERS", 1) != 0;
  const bool fine_barriers_ = live_value("D3D12MTL_FINE_BARRIERS", 1) != 0;
  const int clear_uav_cs_ = (int)live_value("D3D12MTL_CLEAR_UAV_CS", 2);
  // Phase 4 + Phase 2 live switches: FRAG_ONLY_FIX, FUSE_EI_PREPASS & TBDR_DONTCARE all default on (1).
  // TBDR_DONTCARE uses bindless-safe cross-list DiscardResource / whole-view Clear look-ahead while
  // preserving cross-list render-pass merging for non-discarded passes (per-pass !pass_has_dontcare_store_).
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
    if (emulated_mesh) { if (count_stats && profile_on()) g_ei_rej_mesh++; return false; } // execute_indirect_mesh requires 32-byte packed stride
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
      case D3DMTL_CMD_SET_BLEND_FACTOR: case D3DMTL_CMD_SET_STENCIL_REF: case D3DMTL_CMD_SET_SHADING_RATE: case D3DMTL_CMD_DISCARD:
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

  // Hoist hazard-free CopyBufferRegion commands out of an upcoming render pass into a single
  // pre-pass compute encoder so they do not split the TBDR render pass mid-frame.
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

    // The draw that triggered begin_render_pass() runs before anything at next_.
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
      case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS:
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
      case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_QUERY:
      case D3DMTL_CMD_DISCARD:
        break; // do not end a render pass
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
    // Cross-list lookahead: if this list ends in the open render pass (without UAV writes) and
    // subsequent lists of the same submit continue the exact same render pass (no barrier/clear),
    // hoist their indirect draws into the same pre-pass so list_continues_pass() keeps the pass open.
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
          case D3DMTL_CMD_SET_COMPUTE_PSO: case D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS: case D3DMTL_CMD_QUERY:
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
    // One dispatch for all of them: a dispatch per ExecuteIndirect (UE issues one per mesh draw,
    // ~16,000 a frame in Expedition 33's busy views) cost ~4 us each on the M1 Pro.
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

  // Indirect draws through emulated geometry/tessellation: a compute pass (it ends the render pass) turns each
  // packed command into its draw info and object threadgroup count, then one indirect mesh draw per command.
  void execute_indirect_mesh(const d3dmtl_cmd_execute_indirect *c, uint64_t act_base, uint64_t act_stride, uint64_t root_base) {
    struct Inval { Replayer *r; ~Inval() { r->invalidate_args_cache(); } } inv{this};
    const bool indexed = c->kind == D3DMTL_EI_DRAW_INDEXED;
    IRDrawInfo info;
    MTLSize obj, mesh;
    uint32_t overlap;
    if (act_stride != 32 || !mesh_setup(c->primitive, indexed, 1, &info, &obj, &mesh, &overlap)) return;
    struct MeshParams { uint64_t act, out; uint32_t max, stride, overlap, gs; IRDrawInfo info; } *mp;
    static_assert(sizeof(MeshParams) == 56); // as ei_mesh's MeshParams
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
    [enc endEncoding]; // apply_pending_barrier of the render pass orders it after this one
    must_barrier_ = true;
    if (!prepare_draw()) return;
    if (gfx_.pso->writes_uav) pass_uav_ = true;
    bind_mesh_draw(info, 0); // the vertex buffer table; draw info and arguments are set per command
    if (gfx_.pso->tess) bind_tess_extras();
    for (uint32_t i = 0; i < c->max_count; i++) {
      if (root_base) {
        [queue_->args setAddress:root_base + (uint64_t)i * gfx_.root_size atIndex:kIRArgumentBufferBindPoint];
        if (gfx_.pso->tess) [queue_->args setAddress:root_base + (uint64_t)i * gfx_.root_size atIndex:kIRArgumentBufferBindPoint + 1];
      }
      [queue_->args setAddress:act_base + i * act_stride atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
      [queue_->args setAddress:out + i * 48 atIndex:kIRArgumentBufferUniformsBindPoint];
      [render_ drawMeshThreadgroupsWithIndirectBuffer:out + i * 48 + 32 threadsPerObjectThreadgroup:obj threadsPerMeshThreadgroup:mesh];
    }
  }

  void execute_indirect(const d3dmtl_cmd_execute_indirect *c) {
    if (!c->max_count || !c->args_va) return;
    sum_->indirect++;
    sum_->ei_commands += c->max_count;
    sum_->use(c->kind == D3DMTL_EI_DISPATCH ? cmp_.pso : gfx_.pso);
    bool dispatch = c->kind == D3DMTL_EI_DISPATCH;
    if (dispatch) discarded_.clear();
    const bool emulated = !dispatch && is_emulated_pso(gfx_.pso);
    const bool direct = can_ei_direct(c, emulated);
    if (!dispatch && peek_tex_ && gfx_.pso && peek_names_.size() < 300)
      peek_names_ += "EI#" + std::to_string(gfx_.pso->id) + " " + gfx_.pso->name + " ";
    uint64_t root_src = dispatch ? cmp_.root_args : gfx_.root_args;
    uint32_t root_size = dispatch ? cmp_.root_size : gfx_.root_size;
    uint64_t act_base = c->args_va + c->action_offset, act_stride = c->stride;
    uint64_t root_base = 0;

    if (!direct) {
      const HoistedEi *pre = nullptr;
      // An indirect draw that begins a render pass: begin it now, with this draw's pre-pass hoisted
      // with the others (D3D12MTL_EI_HOIST_FIRST, live, default 1). Before, its pre-pass got a compute
      // encoder of its own (~100 a frame in Expedition 33).
      if (!dispatch && ei_hoist_first_ && (kind_ != Kind::Render || gfx_.rts_dirty) && gfx_.pso && !gfx_.pso->async &&
          !gfx_.pso->placeholder && !skipped(gfx_.pso)) {
        hoist_first_ = c;
        begin_render_pass();
        hoist_first_ = nullptr;
      }
      // Hoisted pre-passes are met in order: a cursor, not a search (a search per ExecuteIndirect was
      // quadratic: ~3 us of CPU per command with 20,000 in a pass).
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
        // GPU pre-pass: per command i, copy (or zero, past the count, or when out of D3D12's limits)
        // the action arguments into a packed array, and build its top-level argument buffer from
        // the current one + patches.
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
          // Indirect dispatches: the pre-pass runs in the same compute encoder, ordered by
          // in-encoder barriers (an encoder of its own per ExecuteIndirect was the costliest
          // thing in a UE frame).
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
          // apply_pending_barrier of the next encoder orders it after this one.
        }
        act_stride = 32;
      }
    }

    if (dispatch) {
      if (cmp_.pso && (cmp_.pso->placeholder || skipped(cmp_.pso))) return;
      if (!cmp_.pso || !cmp_.pso->compute) { BERR("ExecuteIndirect dispatch without a compute pipeline"); return; }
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
      if (!root_src) {
        void *cpu = nullptr;
        root_src = cmp_.root_args = up_.alloc(16, 16, &cpu);
        memset(cpu, 0, 16);
      }
      bind_heaps();
      const bool dprof = tsprof_ && dispatch_prof_;
      if (dprof) ts_mark_enc(enc, "(before indirect)");
      for (uint32_t i = 0; i < c->max_count; i++) {
        const uint64_t rva = root_base ? root_base + (uint64_t)i * root_size : root_src;
        if (rva != bound_root_args_) {
          [queue_->args setAddress:rva atIndex:kIRArgumentBufferBindPoint];
          bound_root_args_ = rva;
        }
        [enc dispatchThreadgroupsWithIndirectBuffer:act_base + i * act_stride threadsPerThreadgroup:cmp_.pso->threads];
      }
      note_cmp_stage(MTLStageDispatch);
      if (dprof) ts_mark_enc(enc, "DI #" + std::to_string(cmp_.pso->id) + " " + cmp_.pso->name.substr(0, 40));
      return;
    }

    if (gfx_.pso && (gfx_.pso->gs || gfx_.pso->tess)) { execute_indirect_mesh(c, act_base, act_stride, root_base); return; }
    if (!prepare_draw(/*force_vs_barrier=*/direct)) return;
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
    const uint8_t *shared_args = nullptr;
    uint64_t shared_avail = 0;
    if (c->num_vb_args > 0 || c->has_ib_arg) {
      id<MTLBuffer> abuf = nil;
      uint64_t aoff = 0;
      if (queue_->device->find_buffer(c->args_va, &abuf, &aoff) && abuf && abuf.storageMode == MTLStorageModeShared) {
        shared_args = static_cast<const uint8_t *>(abuf.contents) + aoff;
        shared_avail = abuf.length - aoff;
      }
    }
    if (c->kind == D3DMTL_EI_DRAW_INDEXED && !gfx_.ib.va && !(c->has_ib_arg && shared_args)) {
      BERR("ExecuteIndirect: indexed draws without an index buffer");
      return;
    }
    const bool has_root = (root_base != 0);
    const bool has_vb = (shared_args && c->num_vb_args > 0);
    const bool has_ib = (shared_args && c->has_ib_arg);
    const MTLPrimitiveType prim = (MTLPrimitiveType)c->primitive;
    id<MTL4ArgumentTable> args_tbl = queue_->args;
    if (!has_root && !has_vb && !has_ib) {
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
        const uint64_t ib_va = gfx_.ib.va;
        const uint32_t ib_size = gfx_.ib.size;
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
      uint64_t ib_va = gfx_.ib.va;
      uint32_t ib_size = gfx_.ib.size;
      uint32_t ib_type = gfx_.ib.index_type;
      if (has_ib && cmd_off + c->ib_offset + 16 <= shared_avail) {
        struct { uint64_t va; uint32_t size; uint32_t fmt; } ibv;
        memcpy(&ibv, shared_args + cmd_off + c->ib_offset, 16);
        ib_va = ibv.va;
        ib_size = ibv.size;
        ib_type = (ibv.fmt == 42u) ? (uint32_t)MTLIndexTypeUInt32 : (uint32_t)MTLIndexTypeUInt16;
        [args_tbl setAddress:draw_uniforms_va((uint16_t)(ib_type + 1)) atIndex:kIRArgumentBufferUniformsBindPoint];
      }
      [args_tbl setAddress:act atIndex:kIRArgumentBufferDrawArgumentsBindPoint]; // MSC reads the same struct
      if (c->kind == D3DMTL_EI_DRAW)
        [render_ drawPrimitives:prim indirectBuffer:act];
      else if (ib_va)
        [render_ drawIndexedPrimitives:prim indexType:(MTLIndexType)ib_type
                           indexBuffer:ib_va indexBufferLength:ib_size indirectBuffer:act];
    }
    if (has_root) bound_root_args_ = 0;
    if (has_vb) {
      memset(bound_vbs_, 0, sizeof(bound_vbs_));
      vb_dirty_mask_ = ~0u;
    }
  }

  // Bytes per 4x4 block of a BC format, 0 for any other format.
  static uint32_t bc_block_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB: case MTLPixelFormatBC4_RUnorm: case MTLPixelFormatBC4_RSnorm: return 8;
    case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB: case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC3_RGBA_sRGB:
    case MTLPixelFormatBC5_RGUnorm: case MTLPixelFormatBC5_RGSnorm: case MTLPixelFormatBC6H_RGBFloat: case MTLPixelFormatBC6H_RGBUfloat:
    case MTLPixelFormatBC7_RGBAUnorm: case MTLPixelFormatBC7_RGBAUnorm_sRGB: return 16;
    default: return 0;
    }
  }
  // D3D12 copies between a BC texture and an uncompressed one whose texel is one block (R32G32_UINT <-> BC1,
  // R32G32B32A32_UINT <-> BC3...: Unreal's runtime virtual textures, compressed on the GPU). A Metal blit needs
  // equal pixel formats (it copied garbage: Expedition 33's Nanite landscape was black), so the copy goes
  // through upload memory: texture -> buffer -> texture, one block per texel. Returns false for other copies.
  bool copy_bc_reinterpret(const d3dmtl_cmd_copy_tex_tex *c) {
    id<MTLTexture> src = borrow<id<MTLTexture>>(c->src), dst = borrow<id<MTLTexture>>(c->dst);
    const uint32_t sb = bc_block_bytes(src.pixelFormat), db = bc_block_bytes(dst.pixelFormat);
    if ((sb != 0) == (db != 0)) return false; // both or neither compressed: a plain blit
    const uint32_t B = sb ? sb : db;
    // the copy in blocks: a compressed source region is in texels (rounded up to blocks), an uncompressed one in blocks
    const uint32_t bw = sb ? (c->width + 3) / 4 : c->width, bh = sb ? (c->height + 3) / 4 : c->height;
    if (!bw || !bh) return true;
    const uint64_t bpr = (uint64_t)bw * B, size = bpr * bh * std::max<uint32_t>(1, c->depth);
    void *cpu; id<MTLBuffer> buf; uint64_t off;
    up_.alloc_in(size, 256, &cpu, &buf, &off);
    auto *enc = compute();
    [enc copyFromTexture:src sourceSlice:c->src_slice sourceLevel:c->src_level sourceOrigin:MTLOriginMake(c->src_x, c->src_y, c->src_z)
              sourceSize:MTLSizeMake(c->width, c->height, c->depth) toBuffer:buf destinationOffset:off
     destinationBytesPerRow:bpr destinationBytesPerImage:bpr * bh];
    [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    // the destination region: texels of a compressed destination (clamped to its mip), blocks otherwise
    uint32_t w = bw, hh = bh;
    if (db) {
      const uint32_t mw = std::max<uint32_t>(1, (uint32_t)dst.width >> c->dst_level), mh = std::max<uint32_t>(1, (uint32_t)dst.height >> c->dst_level);
      w = std::min<uint32_t>(bw * 4, mw - std::min<uint32_t>(mw, c->dst_x));
      hh = std::min<uint32_t>(bh * 4, mh - std::min<uint32_t>(mh, c->dst_y));
    }
    [enc copyFromBuffer:buf sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpr * bh
             sourceSize:MTLSizeMake(w, hh, std::max<uint32_t>(1, c->depth)) toTexture:dst destinationSlice:c->dst_slice
       destinationLevel:c->dst_level destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z)];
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
      cmp_had_blit_clear_ = false;
      cmp_uav_needs_blit_sync_ = 0;
      apply_pending_barrier(compute_);
      [compute_ setArgumentTable:queue_->args];
      cmp_.pso_dirty = true; // pipeline state does not survive encoders
      if (!wi_pending_.empty()) flush_write_immediate();
      if (!rq_pending_.empty()) flush_resolves();
    }
    return compute_;
  }

  // Pending WriteBufferImmediate values, written by one thread of write_immediate in the open
  // compute encoder (ordered after its queue barrier; markers need no more).
  std::vector<d3dmtl_write_immediate> wi_pending_;
public:
  std::vector<d3dmtl_write_immediate> take_markers() { std::vector<d3dmtl_write_immediate> v; v.swap(wi_pending_); return v; }
private:
  void flush_write_immediate() {
    if (wi_pending_.empty() || kind_ != Kind::Compute) return;
    const uint32_t n = (uint32_t)wi_pending_.size();
    void *cpu;
    const uint64_t base = up_.alloc(sizeof(d3dmtl_write_immediate) * n + 16, 16, &cpu);
    memcpy(cpu, wi_pending_.data(), sizeof(d3dmtl_write_immediate) * n);
    memcpy(static_cast<uint8_t *>(cpu) + sizeof(d3dmtl_write_immediate) * n, &n, 4);
    wi_pending_.clear();
    g_enc_site[0]++; // (counts flushes now, not encoders)
    [compute_ setComputePipelineState:queue_->write_immediate];
    [queue_->aux_args setAddress:base atIndex:0];
    [queue_->aux_args setAddress:base + sizeof(d3dmtl_write_immediate) * n atIndex:1];
    [compute_ setArgumentTable:queue_->aux_args];
    [compute_ dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    note_cmp_stage(MTLStageDispatch);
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
    sum_->dispatches++;
    sum_->use(cmp_.pso);
    if (!cmp_.pso || !cmp_.pso->compute) { BERR("dispatch without a compute pipeline state"); return; }
    id<MTL4ComputeCommandEncoder> enc = compute();
    if (cmp_.pso_dirty) {
      [enc setComputePipelineState:cmp_.pso->compute];
      cmp_.pso_dirty = false;
    }
    if (!cmp_.root_args) {
      void *cpu = nullptr;
      cmp_.root_args = up_.alloc(16, 16, &cpu);
      memset(cpu, 0, 16);
    }
    bind_heaps();
    if (cmp_.root_args != bound_root_args_) {
      [queue_->args setAddress:cmp_.root_args atIndex:kIRArgumentBufferBindPoint];
      bound_root_args_ = cmp_.root_args;
    }
    // D3D12MTL_DISPATCH_PROFILE (live, with D3D12MTL_PASS_PROFILE): a timestamp before and after each
    // dispatch, so the pass profile lists dispatches by pipeline.
    const bool dprof = tsprof_ && dispatch_prof_;
    if (dprof) ts_mark_enc(enc, "(before a dispatch)");
    if (pred_enabled_) {
      const uint32_t vals[3] = {c->x, c->y, c->z};
      uint64_t pred_indirect = emit_pred_args(3, vals, true);
      [enc setComputePipelineState:cmp_.pso->compute];
      cmp_.pso_dirty = false;
      bind_heaps();
      if (cmp_.root_args != bound_root_args_) {
        [queue_->args setAddress:cmp_.root_args atIndex:kIRArgumentBufferBindPoint];
        bound_root_args_ = cmp_.root_args;
      }
      [enc dispatchThreadgroupsWithIndirectBuffer:pred_indirect threadsPerThreadgroup:cmp_.pso->threads];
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

  // MetalFX temporal upscale (metalfx.mm).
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

  // ---- ray tracing ----
  MTLStages rt_stages() const { return queue_->device->mtl.supportsRaytracing ? MTLStageAccelerationStructure : (MTLStages)0; }

  // The IRRaytracingAccelerationStructureGPUHeader at an acceleration structure's address (id, instance contributions);
  // words = 1 writes the id only (a size output is a single 64-bit value).
  void rt_header(id<MTL4ComputeCommandEncoder> enc, uint64_t va, uint64_t value, uint32_t words) {
    struct { uint64_t va, id; uint32_t words, pad; } p = {va, value, words, 0};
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
    if (!d->mtl.supportsRaytracing || !c->dst_va || !c->count) return;
    const auto *geoms = reinterpret_cast<const d3dmtl_rt_geom_desc *>(c + 1);
    flush_clears();
    id<MTL4ComputeCommandEncoder> enc = compute();
    sum_->dispatches++;
    uint64_t inst_va = 0;
    if (c->is_tlas) { // D3D12 instance descriptors -> Metal's indirect ones (the BLAS id is read from its header)
      struct { uint64_t src, dst; uint32_t count, pointers, stride, pad; } p = {};
      void *cpu;
      inst_va = up_.alloc((uint64_t)c->count * kRtInstanceStride, 64, &cpu);
      p.src = c->instance_va; p.dst = inst_va; p.count = c->count; p.pointers = (c->flags & D3DMTL_AS_POINTERS) ? 1 : 0;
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
      if (d->has_mtl4_rt)
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
    }
    id<MTLBuffer> cnt_buf = nil;
    uint64_t cnt_off = 0;
    if (!d->has_mtl4_rt && c->is_tlas) {
      void *cnt_cpu = nullptr;
      up_.alloc_in(4, 4, &cnt_cpu, &cnt_buf, &cnt_off);
      *(uint32_t *)cnt_cpu = c->count;
    }
    MTLAccelerationStructureDescriptor *desc = d->has_mtl4_rt
        ? (MTLAccelerationStructureDescriptor *)make_as_descriptor(c->is_tlas, c->build_flags, c->count, geoms, inst_va, false)
        : make_m3_as_descriptor(d, c->is_tlas, c->build_flags, c->count, geoms, inst_va, cnt_buf, cnt_off, false);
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
      if (src_as == old) src_as = nil; // refit source was replaced: rebuild
      dst_as = made;
    }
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
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2);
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
      rt_header(enc2, c->dst_va, dst_as.gpuResourceID._impl, 2);
      rt_barrier(enc2);
    }
  }

  void copy_as(const d3dmtl_cmd_copy_as *c) {
    Device *d = queue_->device;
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
    if (d->has_mtl4_rt) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      if (c->mode == 1) [enc copyAndCompactAccelerationStructure:src_as toAccelerationStructure:dst_as];
      else [enc copyAccelerationStructure:src_as toAccelerationStructure:dst_as];
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2);
      rt_barrier(enc);
    } else {
      run_m3_rt(^(id<MTLAccelerationStructureCommandEncoder> ae) {
        if (c->mode == 1) [ae copyAndCompactAccelerationStructure:src_as toAccelerationStructure:dst_as];
        else [ae copyAccelerationStructure:src_as toAccelerationStructure:dst_as];
      });
      id<MTL4ComputeCommandEncoder> enc = compute();
      rt_header(enc, c->dst_va, dst_as.gpuResourceID._impl, 2);
      rt_barrier(enc);
    }
  }

  void emit_as_postbuild(const d3dmtl_cmd_emit_as_postbuild *c) {
    Device *d = queue_->device;
    if (!d->mtl.supportsRaytracing || !c->count) return;
    const uint64_t *srcs = reinterpret_cast<const uint64_t *>(c + 1);
    flush_clears();
    sum_->dispatches++;
    if (d->has_mtl4_rt) {
      id<MTL4ComputeCommandEncoder> enc = compute();
      for (uint32_t i = 0; i < c->count; i++) {
        id<MTLAccelerationStructure> as = as_find(d, srcs[i]);
        if (!as) continue;
        if (c->info_type == 0) // COMPACTED_SIZE
          [enc writeCompactedAccelerationStructureSize:as toBuffer:MTL4BufferRangeMake(c->dst_va + (uint64_t)i * 8, 8)];
        else if (c->info_type == 3) // CURRENT_SIZE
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

  // DLSS ray reconstruction: MetalFX's temporal denoised scaler (metalfx.mm).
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
    const bool late = std::exchange(late_ready_, false) && late_vertex_ && render && (frag_only || late_force_);
    late_pass_ = late;
    pass_from_late_ = late;
    late_vs_synced_ = !late;
    late_vs_barrier_ = late && ((!frag_only && late_force_ != 2) || late_vs_owed_);
    late_vs_owed_ = false;

    const MTLStages kRender = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile;
    const MTLStages kComp = MTLStageDispatch | MTLStageBlit | rt_stages();
    const MTLStages kAll = kRender | kComp;
    const bool sparse = queue_->sparse_dirty.exchange(false, std::memory_order_acquire);
    const bool need_full = !stage_barriers_ || encoders_ == 0 || must_barrier_ || sparse ||
                           (render ? !list_synced_render_ : !list_synced_compute_);
    encoders_++;
    sum_->encoders++;

    if (!need_full && !late) {
      if (!had_app_barrier && !pending_after_ && render != prev_render) {
        // Barrier-free Render <-> Compute transition inside a command list: keep intra-domain ordering
        // (kRender->kRender or kComp->kComp) while letting Render and Compute overlap concurrently.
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
      if (render && !prev_render && !unsynced_render_ && !late_vs_owed_ && pending_after_ && asked_before && allow_frag_overlap) {
        // Compute -> Render with a Fragment-only D3D12 barrier (or only intra-compute UAV barriers,
        // with no non-UAV transition to Vertex/Object/Mesh): overlap Render's Vertex/Object/Mesh stages
        // with preceding Compute; block Fragment/Tile, and sync mid-pass if any VS/MS reads SRV/UAV.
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
        // Fine-grained stage-scoped queue barriers (D3D12MTL_FINE_BARRIERS=1): narrow after/before
        // queue stages to the actual producer/consumer domains instead of stalling kAll -> kAll.
        const MTL4VisibilityOptions vis = pending_vis_ | MTL4VisibilityOptionDevice;
        if (!render) {
          MTLStages q_after = kAll;
          if (prev_render) {
            if (!unsynced_compute_ && !(pending_after_ & kComp)) {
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
      if (sparse) pending_after_ |= MTLStageResourceState;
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
      if (!needs_ts_flush) flush_resolves(/*defer_bar=*/true);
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
      cmp_had_blit_clear_ = false;
      cmp_uav_needs_blit_sync_ = 0;
    }
    if (kind_ != Kind::None) late_ready_ = false;
    // A late pass may make the next one late too (D3D12MTL_LATE_CHAIN, live, default 1): its vertex stage waited for
    // the pass before's, and so on back to a pass that waited for all work. A mid-pass barrier the pass still owed
    // (no draw read resources in its vertex stage) is owed by the next pass.
    if (kind_ == Kind::Render) late_vs_owed_ = late_pass_ && late_vs_barrier_; // end_encoder also runs with no encoder open
    if (kind_ == Kind::Render && late_vertex_ && pass_drew_ && !pass_uav_ &&
        (!late_pass_ || (pass_from_late_ && late_chain_)) && queue_->late_fence) {
      [render_ updateFence:queue_->late_fence afterEncoderStages:MTLStageVertex | MTLStageObject | MTLStageMesh];
      late_ready_ = true;
    }
    if (kind_ == Kind::Render) {
      [render_ endEncoding];
      if (noattach_fbf_tex_) {
        // Ensure FBF tile stores to the backing buffer are visible to any subsequent compute/UAV pass.
        pending_after_ |= MTLStageFragment;
        pending_before_ |= MTLStageAll;
        pending_vis_ |= MTL4VisibilityOptionDevice;
        must_barrier_ = true;
        noattach_fbf_tex_ = nil;
      }
      noattach_w_ = noattach_h_ = 0;
      noattach_has_depth_ = false;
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
  }

  // D3D12MTL_PEEK_DIR: copies a centred crop of the pass's render target 0 for peek_present.
  void peek_copy(id<MTLTexture> t, uint64_t done_at) {
    if (!t || !peek_wanted(peek_names_, (uint32_t)t.width >> peek_level_)) return;
    uint32_t bpp = peek_bpp(t.pixelFormat);
    if (!bpp || t.sampleCount > 1) return;
    bool vol = t.textureType == MTLTextureType3D;
    uint32_t fw = std::max<uint32_t>(1, (uint32_t)t.width >> peek_level_), fh = std::max<uint32_t>(1, (uint32_t)t.height >> peek_level_);
    static const uint32_t peek_max = getenv("D3D12MTL_PEEK_MAX") ? (uint32_t)std::clamp(atoi(getenv("D3D12MTL_PEEK_MAX")), 16, 8192) : 1024; // crop size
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
    pending_after_ |= MTLStageBlit; // the next pass may overwrite the target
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
    if (render) { // a copy cannot run inside a render pass: end it (the next draw starts another)
      end_encoder();
      pending_after_ |= MTLStageAll;
      pending_before_ |= MTLStageAll;
      pending_vis_ |= MTL4VisibilityOptionDevice;
      must_barrier_ = true;
      compute();
      gfx_.rts_dirty = true;
    }
    // depth: the depth plane only, read as R32Float
    const bool is_depth = t.pixelFormat == MTLPixelFormatDepth32Float || t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    uint32_t bpp = is_depth ? 4 : peek_bpp(t.pixelFormat);
    if (!bpp || t.sampleCount > 1) return;
    bool vol = t.textureType == MTLTextureType3D; // its middle depth plane
    uint32_t fw = std::max<uint32_t>(1, (uint32_t)t.width >> c->level), fh = std::max<uint32_t>(1, (uint32_t)t.height >> c->level);
    if (fw > 8192) return;
    static const uint32_t peek_max = getenv("D3D12MTL_PEEK_MAX") ? (uint32_t)std::clamp(atoi(getenv("D3D12MTL_PEEK_MAX")), 16, 8192) : 0; // crop size (0: 1440x1024)
    uint32_t w = std::min<uint32_t>(fw, peek_max ? peek_max : 1440), h = std::min<uint32_t>(fh, peek_max ? peek_max : 1024), bpr = (w * bpp + 255) & ~255u;
    if (!peek_reserve_bytes((uint64_t)bpr * h)) return;
    id<MTLBuffer> b = [queue_->device->mtl newBufferWithLength:(NSUInteger)bpr * h options:MTLResourceStorageModeShared];
    queue_->device->add(b);
    queue_->device->commit_residency();
    [compute_ barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    // D3D12MTL_PEEK_Z (live, default 0.5): which depth plane of a 3D texture, as a fraction of its depth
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
  bool peek_after_draw_ = false; // the last draw/dispatch was a draw (peek records follow it)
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
  d3dmtl_cmd_set_descriptor_heaps heaps_ = {};
  uint32_t encoders_ = 0; // encoders begun in this command list
  bool app_barrier_ = false, last_render_ = false; // for g_enc_start
  bool last_list_render_ = false;                   // render-merge headroom
  bool continuing_pass_ = false;                    // this pass came from the previous command list
  d3dmtl_cmd_set_render_targets last_list_rts_ = {};
  uint64_t work_stamp_ = 0;                         // store-action headroom
  std::vector<void *> cur_att_;
  std::unordered_map<void *, uint64_t> stored_;
  MTLStages pending_after_ = 0, pending_before_ = 0;
  MTL4VisibilityOptions pending_vis_ = MTL4VisibilityOptionNone;
  // Track 1A (CMP_BARRIER_SCOPE): per-consumer dirty stages inside the open compute encoder.
  MTLStages cmp_dirty_disp_ = 0, cmp_dirty_blit_ = 0, cmp_dirty_rt_ = 0;
  MTLStages cmp_uav_needs_blit_sync_ = 0;
  bool cmp_had_blit_clear_ = false;
  // Track 1B (STAGE_BARRIERS): cross-encoder overlap and list-boundary producer barrier state.
  bool must_barrier_ = true;
  bool unsynced_render_ = false, unsynced_compute_ = false;
  bool cmp_synced_queue_ = true;
  bool prev_list_fenced_ = false;
  bool list_synced_render_ = false, list_synced_compute_ = false;
  bool pass_from_late_ = false;
  bool pending_vs_trans_ = true;
  std::unordered_set<d3dmtl_handle> discarded_;
  const bool rt_remap_ = rt_remap_pso_on() && live_value("D3D12MTL_RT_REMAP", 1) != 0;
  d3dmtl_cmd_set_render_targets pass_rts_ = {};
  bool pass_remapped_ = false;
  bool pass_dropped_rt_ = false;
  bool pass_has_dontcare_store_ = false;
  uint8_t pass_map_conflict_mask_ = 0;
  const d3dmtl_stream *next_streams_ = nullptr;
  uint32_t next_stream_count_ = 0;
};

// ---- calls ----

// D3D12MTL_FAULT_LOG=1 (debugging): logs a SIGSEGV/SIGBUS/SIGTRAP/SIGILL raised inside d3d12.so (offset and return
// addresses) before Wine's handler runs. Wine turns a fault inside a unix call into an error returned
// to the PE side, so a fault while holding a queue lock left the lock held and the game stalled
// with no trace (Cyberpunk 2077 with D3D12MTL_PEEK_DIR).
struct sigaction g_old_sig[32];
void fault_log_handler(int sig, siginfo_t *si, void *uc) {
  static std::atomic<int> logged{0};
  const uint64_t pc = (uint64_t)((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
  const uint64_t lr = (uint64_t)((ucontext_t *)uc)->uc_mcontext->__ss.__lr;
  Dl_info me = {};
  dladdr((void *)&fault_log_handler, &me);
  // Ours when the fault or any caller on the frame chain is in d3d12.so.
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

static std::string pso_archive_base_dir() {
  std::string base;
  if (const char *e = getenv("D3D12MTL_CACHE_DIR")) base = e;
  else if (const char *h = getenv("HOME")) base = std::string(h) + "/Library/Caches/d3d12mtl";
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

// OS/GPU-independent portable manifest path so macOS updates can prewarm a fresh MTL4Archive in parallel.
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
  // As MoltenVK's MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION: let Metal compile pipelines
  // on as many threads as it can (games create tens of thousands at first launch).
  // D3D12MTL_MAX_COMPILE=0: the system default.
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
  // MUL-04 + P1.1: share one plain MTL4Compiler per MTLDevice (always serializer-free so internal
  // shaders and large UE5 PSO bursts can never hit Apple's 10 MB gpuarchiver LMDB cap), plus an
  // optional bounded archive_compiler with MTL4PipelineDataSetSerializer for persistent .mtlar.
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
        uint64_t max_psos = 4096;
        if (const char *e = getenv("D3D12MTL_PSO_ARCHIVE_MAX")) max_psos = strtoull(e, nullptr, 10);
        st->max_psos = max_psos;
        if (const char *e = getenv("D3D12MTL_PSO_MANIFEST_MAX")) st->max_manifest = strtoull(e, nullptr, 10);
        pso_manifest_load_existing(st);
        if (!st->path.empty()) {
          NSURL *url = [NSURL fileURLWithPath:@(st->path.c_str())];
          if ([[NSFileManager defaultManager] fileExistsAtPath:url.path]) {
            NSError *ignore = nil;
            st->archive = [mtl newArchiveWithURL:url error:&ignore];
            if (st->archive) BLOG("MTL4Archive loaded: %s", st->path.c_str());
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
  d->start_residency_heartbeat();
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

// D3D12MTL_PROBE_PSO=<id> (debugging, with D3D12MTL_PEEK_DIR): after dispatches of that pipeline in a
// peeked frame, a kernel reads descriptor 0 of the tables in root parameters 0 and 1 the way the
// shader does and reports what the GPU sees there.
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

// ExecuteIndirect pre-pass (see execute_indirect). Pointers are GPU addresses.
// Rect clears (clear_rtv_slice): a full-screen triangle, the scissor picks the rect.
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
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.fval, g);\n"
"}\n"
"kernel void clear_uav_3d_u(texture3d<uint, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(p.uval, g);\n"
"}\n"
"kernel void clear_uav_3d_i(texture3d<int, access::write> t [[texture(0)]], constant ClearUavParams &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x < p.w && g.y < p.h && g.z < p.d) t.write(as_type<int4>(p.uval), g);\n"
"}\n";

id<MTLComputePipelineState> clear_uav_cs_pipeline(Device *d, int type_idx, int elem_idx) {
  const int idx = type_idx * 3 + elem_idx;
  if (idx < 0 || idx >= 9) return nil;
  std::lock_guard<std::mutex> g(d->clear_uav_pso_lock);
  if (d->clear_uav_psos[idx]) return d->clear_uav_psos[idx];
  static id<MTLLibrary> lib; // under clear_uav_pso_lock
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
  static id<MTLLibrary> lib; // under clear_pso_lock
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

// A rect clear drawn in a game's render pass: the pipeline matches every attachment of the pass and writes
// only attachment `index` (colour output [[color(index)]]).
id<MTLRenderPipelineState> clear_pipeline_in_pass(Device *d, const MTLPixelFormat *fmts, uint32_t index, NSUInteger samples) {
  std::string key = std::to_string((uintptr_t)d) + ":" + std::to_string(index) + ":" + std::to_string(samples);
  for (int k = 0; k < D3DMTL_MAX_RTS + 2; k++) key += ":" + std::to_string((unsigned long)fmts[k]);
  static std::mutex m;
  static std::map<std::string, id<MTLRenderPipelineState>> &cache = *new std::map<std::string, id<MTLRenderPipelineState>>;
  static id<MTLLibrary> lib; // under m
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
"struct RtHeader { ulong va, id; uint words, pad; };\n"
"kernel void rt_write_header(device const RtHeader &p [[buffer(0)]]) {\n"
"  device ulong *h = (device ulong *)p.va; h[0] = p.id; if (p.words > 1u) h[1] = 0;\n"
"}\n"
"// D3D12_RAYTRACING_INSTANCE_DESC (64 B, row-major 3x4) -> MTLIndirectAccelerationStructureInstanceDescriptor\n"
"// (packed 4x3 column-major, options, mask, table offset, user id, the BLAS's id read from its header).\n"
"struct RtInst { ulong src, dst; uint count, pointers, stride, pad; };\n"
"kernel void rt_convert_instances(device const RtInst &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  if (i >= p.count) return;\n"
"  device const uchar *s = p.pointers ? (device const uchar *)(((device const ulong *)p.src)[i])\n"
"                                     : (device const uchar *)p.src + (ulong)i * 64;\n"
"  device const float *m = (device const float *)s;\n"
"  device const uint *w = (device const uint *)(s + 48);\n"
"  device uchar *d = (device uchar *)p.dst + (ulong)i * p.stride;\n"
"  device float *t = (device float *)d;\n"
"  for (uint c = 0; c < 4; c++) { t[c * 3] = m[c]; t[c * 3 + 1] = m[4 + c]; t[c * 3 + 2] = m[8 + c]; }\n"
"  device uint *o = (device uint *)(d + 48);\n"
"  o[0] = w[1] >> 24;               // options = D3D12 instance flags (the bit values agree)\n"
"  o[1] = w[0] >> 24;               // mask\n"
"  o[2] = w[1] & 0xffffffu;         // intersection function table offset = hit group contribution\n"
"  o[3] = w[0] & 0xffffffu;         // user id = InstanceID\n"
"  ulong blas = *(device const ulong *)(s + 56);\n"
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
"  *s = 0;\n"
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
"    s[i] = 0ul;\n"
"  }\n"
"}\n"
"struct PredParams { ulong pred_va, dst_va; uint op, words; uint vals[6]; };\n"
"kernel void eval_predication(device const PredParams &p [[buffer(0)]]) {\n"
"  ulong v = *(device const ulong *)p.pred_va;\n"
"  bool skip = (p.op == 0u) ? (v == 0ul) : (v != 0ul);\n"
"  device uint *o = (device uint *)p.dst_va;\n"
"  for (uint k = 0; k < p.words; k++) o[k] = skip ? 0u : p.vals[k];\n"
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

// Deferred GPU event-wait guard: in D3D12, a thread may call QueueA->Wait(fence, v) + ExecuteCommandLists
// seconds before another thread finishes compiling startup PSOs and signals `fence >= v` (Cyberpunk 2077
// hit Metal's ~5 s MTL4CommandQueueErrorTimeout on ~20 % of starts). We hold such submits off MTL4CommandQueue
// until `fence >= v` has either been signaled on CPU or queued via signalEvent on a Metal queue.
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
  if (add) g_live_queues.push_back(q);
  else g_live_queues.erase(std::remove(g_live_queues.begin(), g_live_queues.end(), q), g_live_queues.end());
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

// Defer game fence signals through the serial Nanite scan listener whenever a Nanite readback
// copy is pending or an earlier deferred signal on this queue is still in flight (preserving FIFO
// ordering so no later fence wakes the CPU before nanite_scan_done() defuses bad page requests).
// Leaves `sigs` untouched when returning false.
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
  // Under heavy GPU load (<50 FPS), commit immediately so GPU never sits idle behind held
  // OpenBatch submits/signals while RHIInterruptThread waits on fences.
  if (pacing_heavy_gpu()) return 1;
  return 16;
}
inline bool open_cb_merge_on() { return live_value("D3D12MTL_OPEN_CB_MERGE", 1) != 0; }
// Early-kick open_batch / batched_cbs under Reflex On + Boost (ll_mode >= 2): start GPU work
// mid-frame (~1 ms / 4 submits / 20 encoders) to cut 2-4 ms latency and reduce GPU idle bubbles.
// Disabled automatically when heavily GPU-bound (<50 FPS) unless forced via D3D12MTL_LL_EARLY_KICK=2.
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
        if (!is_event_queued_or_signaled(w.ev, w.val)) { ready = false; break; }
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
  atd.maxBufferBindCount = kIRVertexBufferBindPoint + kMetalVertexBufferSlots + 1; // + the zero buffer (31 total)
  atd.supportAttributeStrides = YES; // D3D12 vertex strides are per binding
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
  if (!(Q->rt_write_header = ei_prepare_pipeline(d, ei_lib, @"rt_write_header"))) return D3DMTL_E_FAIL;
  if (!(Q->rt_convert_instances = ei_prepare_pipeline(d, ei_lib, @"rt_convert_instances"))) return D3DMTL_E_FAIL;
  MTL4ArgumentTableDescriptor *aux = [MTL4ArgumentTableDescriptor new];
  aux.maxBufferBindCount = 2;
  aux.maxTextureBindCount = 1;
  Q->aux_args = [d->mtl newArgumentTableWithDescriptor:aux error:&err];
  if (getenv("D3D12MTL_EI_STATS")) {
    Q->ei_stats = [d->mtl newBufferWithLength:Queue::kEiSlots * 16 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    memset(Q->ei_stats.contents, 0, Queue::kEiSlots * 16);
    d->add(Q->ei_stats);
  }
  // 0..15: zero vertex buffer; 16/32/48: static uint16 draw uniforms (0 = non-indexed, 1 = uint16, 2 = uint32).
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
  {
    std::lock_guard<QueueMutex> ql(q->lock);
    flush_queue_waits_now(q);
  }
  register_live_queue(q, false);
  // Wait for the queue to drain so allocators and upload memory are not freed under the GPU.
  [q->timeline waitUntilSignaledValue:q->submits timeoutMS:10000];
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

// GPU errors (faults, timeouts) only reach us through commit feedback: log the first ones, since
// an aborted command buffer leaves the fences after it unsignaled and the game waiting forever.
// D3D12MTL_SYNC_ALL=1 (debugging): a full barrier after every dispatch and encoder, and every
// submit waits for the GPU. Rules synchronisation in or out as the cause of a rendering bug.
bool sync_all() {
  static const bool on = getenv("D3D12MTL_SYNC_ALL") != nullptr;
  return on;
}

bool profile_on() {
  static const bool on = getenv("D3D12MTL_PROFILE") != nullptr;
  return on;
}

// D3D12MTL_PROFILE=1: every 2 s of submits, log GPU time and what the submits contained, plus the
// slowest submit of the period.
void profile_record(double gpu_s, const SubmitSummary &s) {
  static std::mutex &m = *new std::mutex;
  static double total = 0, worst = 0, t0 = 0;
  static uint64_t n = 0, enc = 0, renc = 0, bar = 0, draws = 0, disp = 0, ei = 0, eic = 0, dclr = 0;
  static std::string worst_what;
  std::lock_guard<std::mutex> g(m);
  if (gpu_s < 0 || gpu_s > 100) gpu_s = 0;
  total += gpu_s; n++; enc += s.encoders; renc += s.render_encoders; bar += s.barriers; draws += s.draws;
  disp += s.dispatches; ei += s.indirect; eic += s.ei_commands; dclr += s.deferred_clears;
  // D3D12MTL_PROFILE_MS=<ms>: also log every submit slower than that (what the GPU time goes to).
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

// D3D12MTL_PROFILE: how long the CPU takes to see a game fence the GPU has reached. For every queue
// signal we note the last command buffer committed before it; its GPU end time (feedback) is when
// the fence was reached. CPU waits that blocked note when they woke. Matched every 5 s.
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
// Average and worst latency in microseconds of the wakes so far; clears what it used.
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
    if (lat < 0 || lat > 0.1) continue; // another signal reached it first; ignore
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
} // namespace wake_prof



// Timeline trace (live D3D12MTL_TRACE=<seconds>, needs D3D12MTL_TRACE_FILE): records CPU submits and
// commits, GPU command buffer times, CPU fence waits and queue signals, then writes them as text
// lines "<kind> <t> ..." (seconds, CACurrentMediaTime clock) for offline analysis.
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
} // namespace trace

// Pass profile aggregation: GPU time between consecutive timestamps of a command buffer, by the
// label of the encoder that ended at the later one, plus transition attribution (prev -> cur).
std::mutex &g_pp_lock = *new std::mutex;
std::map<std::string, std::pair<double, uint64_t>> &g_pp = *new std::map<std::string, std::pair<double, uint64_t>>;
std::map<std::string, std::pair<double, uint64_t>> &g_pp_trans = *new std::map<std::string, std::pair<double, uint64_t>>;
double g_pp_total = 0;
void pass_profile_add(id<MTLDevice> mtl, id<MTL4CounterHeap> heap, uint32_t base,
                      const std::vector<uint32_t> &idx, const std::vector<std::string> &labels) {
  if (!heap || idx.size() < 2 || idx.size() != labels.size()) return;
  static const double freq = (double)[mtl queryTimestampFrequency];
  std::vector<uint64_t> t(idx.size(), 0);
  // Batch contiguous counter index runs into a single resolveCounterRange: call.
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

// When the CPU began encoding the command buffer committed next on this thread (queue_submit sets
// it; each chunk commit moves it on). Splits the GPU idle gaps into our encoding and the rest.
thread_local double t_encode_start = 0;
std::atomic<uint64_t> g_gap_encode_us{0};

// GPU idle that is not the CPU's (the work was committed before the GPU went idle), by what the
// command buffer after the gap began with: an event wait, a present, or neither.
std::atomic<uint64_t> g_gap_wait_us{0}, g_gap_present_us{0}, g_gap_other_us{0};
std::atomic<uint64_t> g_waits_met{0}, g_waits_pending{0}; // GPU event waits: value already reached when queued, or not

// GPU flight recorder: the last 64 submits' summaries; on a Metal commit error they are written to
// ~/Library/Logs/d3d12mtl/<process>.flight so a crash report has context.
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
  if (sum) { // HUD: work per frame
    g_hud_draws += sum->draws;
    g_hud_dispatches += sum->dispatches;
    g_hud_encoders += sum->encoders;
    g_hud_render_encoders += sum->render_encoders;
    g_hud_barriers += sum->barriers;
  }
  if (q && q->device && q->device->mtl)
    g_hud_vram_bytes.store(q->device->mtl.currentAllocatedSize, std::memory_order_relaxed);
  const double committed = CACurrentMediaTime(); // the same clock as the feedback's GPU times
  const uint64_t commit_id = ++q->commits_issued;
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
    if (fb.GPUEndTime > fb.GPUStartTime && fb.GPUEndTime - fb.GPUStartTime < 10.0)
      g_hud_gpu_us += (uint64_t)((fb.GPUEndTime - fb.GPUStartTime) * 1e6);
    // GPU idle gaps (all queues together): from the latest end seen to this start. A gap is the
    // CPU's when this work was committed after the GPU had gone idle (part of it: commit - last end).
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
          // the part while we were encoding this command buffer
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
    if (!fb.error && fb.GPUEndTime - fb.GPUStartTime > 1.0 && slow++ < 20) {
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
    if (!fb.error || errors++ >= 20) return;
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
  }];
  return o;
}

// Clears textures created since the last submit to zero (see Device::zero_pending): one render
// pass per mip level, all slices at once.
// New render-target textures are cleared on a queue of their own, and the CPU waits for it, before
// the submit that found them commits. Clearing inside that submit raced with the other queues:
// when an async-compute submit picked the list up, its clears could land after the graphics queue
// had already drawn into the texture. UE draws its colour-grading LUT once, so the LUT stayed
// black and so did every frame.
std::atomic<uint64_t> g_zero_flushes{0}, g_zero_wait_us{0}, g_submit_us{0}, g_submits{0};

// MUL-07: Lazy Zero-on-Read pre-pass — if a newly created single-mip/single-slice private RT/DSV
// in zero_pending receives a whole-resource CLEAR_RTV/CLEAR_DSV before any draw/dispatch/copy in
// this submit, skip the redundant eager zero_queue render pass (100% sound, 0 bandwidth wasted).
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
      case D3DMTL_CMD_DISPATCH_MESH:
      case D3DMTL_CMD_EXECUTE_INDIRECT:
      case D3DMTL_CMD_COPY_BUFFER:
      case D3DMTL_CMD_COPY_TEX_TO_BUF:
      case D3DMTL_CMD_COPY_BUF_TO_TEX:
      case D3DMTL_CMD_COPY_TEX_TO_TEX:
      case D3DMTL_CMD_RESOLVE:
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
}

void zero_new_textures(Device *d, Queue *q) {
  std::lock_guard<std::mutex> g(d->zero_lock);
  if (d->zero_pending.empty() && d->a64_init_pending.empty()) {
    // Crucial multi-queue ordering: if another queue (e.g. async compute / copy) drained zero_pending
    // earlier, THIS queue must still wait for d->zero_serial before executing! Otherwise zero_queue's
    // clear races with this queue's one-time initialization draws (wiping UE4's SubsurfaceProfile skin
    // LUT / colour-grading LUT to black).
    if (q && d->zero_event && q->zero_waited < d->zero_serial) {
      if (q->deferred.empty()) [q->mtl waitForEvent:d->zero_event value:d->zero_serial];
      else q->pending_waits.push_back({d->zero_event, d->zero_serial});
      q->zero_waited = d->zero_serial;
    }
    return;
  }
  double t0 = CACurrentMediaTime();
  struct Timer { double t0; ~Timer() { g_zero_wait_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6); g_zero_flushes++; } } timer{t0};
  std::vector<id<MTLTexture>> list;
  list.swap(d->zero_pending);
  std::vector<Device::A64HeaderInit> a64_list;
  a64_list.swap(d->a64_init_pending);
  if (!d->zero_queue) {
    d->zero_queue = [d->mtl newMTL4CommandQueue];
    [d->zero_queue addResidencySet:d->residency];
    d->zero_alloc = [d->mtl newCommandAllocator];
    d->zero_event = [d->mtl newSharedEvent];
  } else if (d->zero_serial) {
    // Ensure the previous zero batch finished before resetting zero_alloc (usually already done).
    if (![d->zero_event waitUntilSignaledValue:d->zero_serial timeoutMS:10000]) BERR("zeroing new textures timed out");
  }
  d->zero_alloc = recycle_allocator(d->mtl, d->zero_alloc);
  id<MTL4CommandBuffer> cb = [d->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:d->zero_alloc];
  if (!a64_list.empty()) {
    const size_t need = a64_list.size() * 16;
    if (!d->a64_hdr_scratch || d->a64_hdr_scratch.length < need) {
      d->a64_hdr_scratch = [d->mtl newBufferWithLength:std::max<size_t>(need, 4096)
                                              options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      d->add(d->a64_hdr_scratch);
    }
    uint32_t *hdr = static_cast<uint32_t *>(d->a64_hdr_scratch.contents);
    id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
    for (size_t i = 0; i < a64_list.size(); i++) {
      hdr[i * 4 + 0] = a64_list[i].pitch;
      hdr[i * 4 + 1] = 0;
      hdr[i * 4 + 2] = 0;
      hdr[i * 4 + 3] = 0;
      // Disjoint byte ranges [0..16) and [16..size): zero WAW hazard inside MTL4ComputeCommandEncoder.
      [enc copyFromBuffer:d->a64_hdr_scratch sourceOffset:i * 16 toBuffer:a64_list[i].buf destinationOffset:0 size:16];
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
  id<MTL4CommandBuffer> cbs[] = {cb};
  [d->zero_queue commit:cbs count:1];
  [d->zero_queue signalEvent:d->zero_event value:++d->zero_serial];
  note_mtl_signal(d->zero_event, d->zero_serial);
  if (q) {
    if (q->deferred.empty()) [q->mtl waitForEvent:d->zero_event value:d->zero_serial];
    else q->pending_waits.push_back({d->zero_event, d->zero_serial});
    q->zero_waited = d->zero_serial;
  } else {
    if (![d->zero_event waitUntilSignaledValue:d->zero_serial timeoutMS:10000]) BERR("zeroing new textures timed out");
  }
}


// D3D12MTL_LIVE_FILE=<path>: settings that can change while the game runs, for A/B tests in one
// session (no relaunch, the same scene and heat). The file holds NAME=value lines; it is read again
// when it changes (checked at most twice a second). live_value() prefers the file, then the
// environment, then the default. "tag=<name>" names the current setting in the fps log.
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
} // namespace

// Apple Silicon P-core QoS steering (D3D12MTL_QOS=0 or live D3D12MTL_PCORE_QOS=0 disables):
//  1) Marks mach_task_self() as TASK_FOREGROUND_APPLICATION with Tier-0 latency/throughput QoS.
//  2) Promotes critical frame-pacing threads (Game/Present, Render/Fence, RHI Submit) to
//     QOS_CLASS_USER_INTERACTIVE + max sched_priority (47), using pthread_override_qos_class_start_np
//     so promotion works even after Wine calls pthread_setschedparam (which makes set_qos return EPERM)
//     and prevents later SetThreadPriority(BELOW_NORMAL) demotions.
//  3) Sweeps task_threads() every 2 s to promote UE5 TaskGraph / Wine / FEX worker threads sitting at
//     BACKGROUND / UTILITY / DEFAULT QoS (which XNU's AMP scheduler sends straight to the 2 slow
//     Icestorm E-cores even while P-cores are idle) up to QOS_CLASS_USER_INITIATED (prio >= 37) on
//     Firestorm P-cores, while keeping Tier-1 USER_INTERACTIVE (prio 47) strictly higher.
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
  BLOG("%s thread %p: QoS was %#x, %s (set_rc %d, override %s); sched policy %d priority %d -> %d (rc %d)",
       role ? role : "game", (void *)pthread_self(), (unsigned)before,
       off ? "left alone" : "user-interactive P-core", rc, ov ? "on" : "off",
       policy, prio_before, sp.sched_priority, rc2);
}

static bool is_system_helper_thread(const char *name) {
  if (!name || !*name) return false;
  // ECORE-01 / A3: exclude OS helpers, background shader/PSO compilers, and CoreAudio/HID RT threads
  // so the 2 s P-core sweep never steals P-cores for shader compilation or disrupts audio workgroups.
  static const char *const kPrefixes[] = {
      "com.apple.", "CVDisplayLink", "caulk", "AURemoteIO", "HALC", "MTL", "gputools", "org.khronos.",
      "d3d12mtl.pso", "d3d12mtl.present_watchdog", "d3d12mtl.stall_watchdog", "tessera.",
      "winecoreaudio", "winebus",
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
    // GAP-D-06: collect live TIDs and prune dead threads so overrides never leak or wedge at 256.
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
            // BACKGROUND (0x09), UTILITY (0x11), and low-priority DEFAULT (0x15) threads get steered to
            // Apple Silicon's 2 E-cores even when P-cores are free. Lift them to USER_INITIATED (prio >= 37).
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
  std::lock_guard<std::mutex> g(d->zero_lock);
  return !d->zero_pending.empty() || !d->a64_init_pending.empty() ||
         (d->zero_event && q->zero_waited < d->zero_serial);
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
  uint64_t stream_bytes = 1;
  for (uint32_t i = 0; i < a->count; i++) stream_bytes += reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams)[i].size;
  const double chunk_us = live_value_impl("D3D12MTL_CHUNK_US", -1.0);
  const int batch_max = cb_batch_limit();
  flush_queue_deferred_locked(q, false);
  bool can_open_batch = open_cb_merge_on() && batch_max > 1 && !sync_all() && chunk_us < 0 &&
                        !pass_profile_on(nullptr) && q->deferred.empty();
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
    const double eff_age_s = early_kick ? 0.0010 : 0.0040;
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
    if ((++q->trim_tick & 15u) == 0u || q->allocators.size() > 96 || q->chunks.size() > 64) {
      q->trim_chunks();
      reap_graves(q->device);
    }
    if (nanite_check()) nanite_scan_done();
    if (trace_sync_impl()) BLOG("queue %p submit %llu (%u lists, open-batch)", (void *)q, (unsigned long long)q->submits, a->count);
    return D3DMTL_OK;
  }
  if (q->open_batch) flush_batched_cbs_locked(q);
  uint64_t alloc_peak = 0;
  id<MTL4CommandAllocator> alloc = q->acquire_allocator(stream_bytes, &alloc_peak);
  id<MTL4CommandBuffer> cb = [q->device->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  d3d12mtl::tessera_flight_log(d3d12mtl::FLIGHT_SUBMIT, a->count, (uint64_t)(uintptr_t)q, q->submits);
  prune_already_cleared_zero_pending(q->device, reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams), a->count);
  zero_new_textures(q->device, q); // ordered on the GPU before this submit commits
  SubmitSummary sum;
  {
    Uploader up(q);
    auto *streams = reinterpret_cast<const d3dmtl_stream *>((uintptr_t)a->streams);
    double tr = CACurrentMediaTime();
    Replayer r(q, cb, up, &sum); // one for the whole submit: a compute encoder may span lists
    // Chunked commits: the GPU waited for whole submits to be encoded (Expedition 33: ~26 submits a
    // frame, ~0.4 ms idle after each while the next was being encoded). After every chunk_us of
    // encoding, at an encoder boundary, the command buffer so far is committed; queue barriers order
    // the chunks like encoders of one buffer. Their allocators are kept until this submit's timeline
    // value. Off by default since 2026-12-03 (D3D12MTL_CHUNK_US=N, live, turns it on): a commit costs CPU, and at
    // every encoder boundary (0) Cyberpunk's replay took 33 ms a frame instead of 6.6 (24 vs 30.7 fps); E33 now
    // gains nothing from it (0: 30.2, 1000: 30.3, off: 30.6 fps). It once gave E33 13.30 vs 13.00 fps.
    if (chunk_us >= 0 || sync_all()) flush_queue_deferred_locked(q, true);
    if (chunk_us >= 0) {
      r.chunk_us = chunk_us;
      r.chunk_t0 = CACurrentMediaTime();
      r.flush = [q](id<MTL4CommandBuffer> done) -> id<MTL4CommandBuffer> {
        [done endCommandBuffer];
        q->device->commit_residency();
        id<MTL4CommandBuffer> cbs[] = {done};
        [q->mtl commit:cbs count:1 options:commit_options_impl(q)];
        g_chunks++;
        id<MTL4CommandAllocator> next_alloc = q->acquire_allocator();
        q->release_allocator(next_alloc, q->submits + 1); // free once this whole submit is done
        id<MTL4CommandBuffer> next = [q->device->mtl newCommandBuffer];
        [next beginCommandBufferWithAllocator:next_alloc];
        return next;
      };
    }
    for (uint32_t i = 0; i < a->count; i++)
      r.stream(reinterpret_cast<const uint8_t *>((uintptr_t)streams[i].data), streams[i].size, i + 1 < a->count,
               streams + i + 1, a->count - i - 1);
    cb = r.command_buffer(); // the last chunk
    q->wi_carry = r.take_markers(); // crash-report markers left for the next submit's first compute encoder
    g_replay_us += (uint64_t)((CACurrentMediaTime() - tr) * 1e6);
  } // Uploader returns its chunks tagged with this submit's timeline value
  double tc = CACurrentMediaTime();
  [cb endCommandBuffer];
  q->device->commit_residency(); // after replay: upload chunks may have been created
  q->submits++;
  q->release_allocator(alloc, q->submits, alloc_peak);
  flush_queue_deferred_locked(q, false);
  bool waits_ready = q->deferred.empty();
  if (waits_ready) {
    for (const auto &w : q->pending_waits)
      if (!is_event_queued_or_signaled(w.ev, w.val)) { waits_ready = false; break; }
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
      MTL4CommitOptions *opts = commit_options_impl(q, &sum);
      id<MTL4CommandBuffer> cbs[] = {cb};
      [q->mtl commit:cbs count:1 options:opts];
      [q->mtl signalEvent:q->timeline value:q->submits];
      note_mtl_signal(q->timeline, q->submits);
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
  if ((++q->trim_tick & 15u) == 0u || q->allocators.size() > 96 || q->chunks.size() > 64) {
    q->trim_chunks();
    reap_graves(q->device);
  }
  if (nanite_check()) nanite_scan_done();
  if (sync_all()) [q->timeline waitUntilSignaledValue:q->submits timeoutMS:20000];
  if (trace_sync_impl()) BLOG("queue %p submit %llu (%u lists)", (void *)q, (unsigned long long)q->submits, a->count);
  return D3DMTL_OK;
}

// What each queue last signalled and waited for, to explain a CPU wait that never ends.
struct QueueSyncNote { Queue *q; uint64_t event, value, submits_then; bool wait; };
std::mutex &g_sync_lock = *new std::mutex;
std::vector<QueueSyncNote> g_sync_notes; // the last 64
std::vector<Queue *> g_queues;
void note_sync(Queue *q, uint64_t event, uint64_t value, bool wait) {
  std::lock_guard<std::mutex> g(g_sync_lock);
  if (std::find(g_queues.begin(), g_queues.end(), q) == g_queues.end()) g_queues.push_back(q);
  g_sync_notes.push_back({q, event, value, q->submits, wait});
  if (g_sync_notes.size() > 64) g_sync_notes.erase(g_sync_notes.begin());
}
extern std::mutex &summaries_lock;
extern std::map<std::pair<Queue *, uint64_t>, std::string> summaries;
// The biggest ExecuteIndirect workloads of submits [first, last] (as the GPU pre-pass saw them).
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

// The queue's recorded signals and waits just before one of its submits.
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
    id<MTLSharedEvent> ev = borrow<id<MTLSharedEvent>>(a->event);
    const void *ek = (__bridge const void *)ev;
    auto &sv = q->self_signaled[ek];
    if (a->value > sv) sv = a->value;
    if (cb_batch_limit() > 1 && (!q->batched_cbs.empty() || q->open_batch != nullptr) && q->deferred.empty() && q->pending_waits.empty() &&
        g_deferred_items.load(std::memory_order_acquire) == 0 && !sync_all()) {
      if (!q->batched_signals.empty() && q->batched_signals.back().ev == ev) {
        if (a->value > q->batched_signals.back().val) q->batched_signals.back().val = a->value;
      } else {
        q->batched_signals.push_back({ev, a->value});
        g_batched_sig_count.fetch_add(1, std::memory_order_release);
      }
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
        if (!is_event_queued_or_signaled(w.ev, w.val)) { waits_ready = false; break; }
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
    MTL4CommitOptions *opts = commit_options_impl(q, &ob->sum);
    id<MTL4CommandBuffer> cbs[] = {cb};
    [q->mtl commit:cbs count:1 options:opts];
    [q->mtl signalEvent:q->timeline value:ob->last_submit_id];
    note_mtl_signal(q->timeline, ob->last_submit_id);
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
    MTL4CommitOptions *opts = commit_options_impl(q, &agg);
    [q->mtl commit:cbs.data() count:cbs.size() options:opts];
    [q->mtl signalEvent:q->timeline value:last_id];
    note_mtl_signal(q->timeline, last_id);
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
  id<MTLSharedEvent> ev = borrow<id<MTLSharedEvent>>(a->event);
  // Fast path before flush_all_batched_cbs(): do not break open_batch on already-met or same-queue FIFO waits.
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
    std::lock_guard<std::mutex> lg(g_live_queues_lock);
    for (Queue *q : g_live_queues) {
      std::lock_guard<QueueMutex> ql(q->lock);
      q->self_signaled.erase((const void *)(uintptr_t)h);
    }
  }
  release(h);
  return D3DMTL_OK;
}

uint32_t event_create(d3dmtl_event_create *a) {
  id<MTLSharedEvent> e = [dev(a->device)->mtl newSharedEvent];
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
  a->value = borrow<id<MTLSharedEvent>>(a->event).signaledValue;
  return D3DMTL_OK;
}

uint32_t event_signal_cpu(d3dmtl_event_op *a) {
  id<MTLSharedEvent> e = borrow<id<MTLSharedEvent>>(a->event);
  e.signaledValue = a->value;
  note_mtl_signal(e, a->value);
  if (trace_sync_impl()) BLOG("CPU signal event %llx = %llu", (unsigned long long)a->event, (unsigned long long)a->value);
  wake_deferred_queues();
  return D3DMTL_OK;
}

uint32_t event_wait_cpu(d3dmtl_event_op *a) {
  id<MTLSharedEvent> e = borrow<id<MTLSharedEvent>>(a->event);
  const uint64_t target = a->value;
  if (e.signaledValue < target &&
      (g_batched_sig_count.load(std::memory_order_acquire) > 0 || g_open_batch_count.load(std::memory_order_acquire) > 0))
    flush_all_batched_cbs();
  uint64_t timeout = a->timeout_ms;
  const bool blocked = (profile_on() || trace::on) && e.signaledValue < target;
  const double w0 = blocked ? CACurrentMediaTime() : 0.0;
  // Bounded micro-spin on MTLSharedEvent's shared-memory signaledValue before kernel sleep:
  // avoids ~2 ms macOS AGX kernel wake-up lag when the GPU is finishing a short submit.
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

} // namespace

namespace d3d12mtl::backend {
std::atomic<uint64_t> g_allocators_dropped{0};
uint64_t allocator_cap() { return (uint64_t)(live_value_impl("D3D12MTL_ALLOC_CAP_MB", 96) * 1048576.0); }
uint64_t allocator_pool_cap() {
  static const double def_mb = []() -> double {
    uint64_t mem_bytes = 0;
    size_t mem_sz = sizeof(mem_bytes);
    if (sysctlbyname("hw.memsize", &mem_bytes, &mem_sz, nullptr, 0) == 0 &&
        mem_bytes > 0 && mem_bytes <= (16ull << 30))
      return 128.0; // UMA-01: tighter idle allocator pool cap on <=16 GB Macs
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
  // D3D12MTL_EI_STATS=1: the indirect workloads of the last few submits of every queue.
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
void flush_zero_pending(Device *d) { zero_new_textures(d, nullptr); }

} // namespace d3d12mtl::backend

extern "C" void d3d12mtl_set_host_hooks(const d3d12mtl_host_hooks *hooks) {
  g_host_hooks = hooks && hooks->version == 1 ? hooks : nullptr;
}

extern "C" uint32_t d3d12mtl_backend_call(uint32_t code, void *params) {
  @autoreleasepool {
    switch (code) {
    case D3DMTL_CALL_DEVICE_CREATE: return device_create((d3dmtl_device_create *)params);
    case D3DMTL_CALL_DEVICE_DESTROY: delete dev(((d3dmtl_handle_arg *)params)->handle); return D3DMTL_OK;
    case D3DMTL_CALL_QUEUE_CREATE: return queue_create((d3dmtl_queue_create *)params);
    case D3DMTL_CALL_QUEUE_DESTROY: return queue_destroy((d3dmtl_handle_arg *)params);
    case D3DMTL_CALL_QUEUE_SUBMIT: return queue_submit((d3dmtl_queue_submit *)params);
    case D3DMTL_CALL_QUEUE_SIGNAL: promote_critical_game_thread("render-signal"); return queue_signal((d3dmtl_queue_event *)params);
    case D3DMTL_CALL_QUEUE_WAIT: return queue_wait((d3dmtl_queue_event *)params);
    case D3DMTL_CALL_BUFFER_CREATE: return buffer_create((d3dmtl_buffer_create *)params);
    case D3DMTL_CALL_HEAP_CREATE: return heap_create((d3dmtl_heap_create *)params);
    case D3DMTL_CALL_TEXTURE_SIZE: {
      auto *t = (d3dmtl_texture_create *)params;
      t->heap_size = UINT64_MAX; // asks texture_create for the size only
      return texture_create(t);
    }
    case D3DMTL_CALL_TEXTURE_CREATE: return texture_create((d3dmtl_texture_create *)params);
    case D3DMTL_CALL_TEXTURE_WRITE_SUBRESOURCE: return texture_write_subresource((d3dmtl_texture_subresource_io *)params);
    case D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE: return texture_read_subresource((d3dmtl_texture_subresource_io *)params);
    case D3DMTL_CALL_RESOURCE_DESTROY: return resource_destroy((d3dmtl_resource_destroy *)params);
    case D3DMTL_CALL_EVENT_CREATE: return event_create((d3dmtl_event_create *)params);
    case D3DMTL_CALL_EVENT_DESTROY: return event_destroy(((d3dmtl_handle_arg *)params)->handle);
    case D3DMTL_CALL_EVENT_VALUE: return event_value((d3dmtl_event_op *)params);
    case D3DMTL_CALL_EVENT_SIGNAL_CPU: return event_signal_cpu((d3dmtl_event_op *)params);
    case D3DMTL_CALL_EVENT_WAIT_CPU: promote_critical_game_thread("fence-wait"); return event_wait_cpu((d3dmtl_event_op *)params);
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
    case D3DMTL_CALL_LOG:
      fprintf(stderr, "%.*s\n", (int)sizeof(((d3dmtl_log *)params)->text), ((d3dmtl_log *)params)->text);
      return D3DMTL_OK;
    default: BERR("unknown call %u", code); return D3DMTL_E_INVALIDARG;
    }
  }
}

std::shared_mutex &d3d12mtl::backend::pso_compiler_rwlock() {
  static std::shared_mutex &m = *new std::shared_mutex;
  return m;
}

void d3d12mtl::backend::flush_pso_archive_state(const std::shared_ptr<PsoArchiveState> &st, bool force) {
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
  // MTL4PipelineDataSetSerializer::serializeAsArchiveAndFlushToURL is not safe to invoke
  // concurrently with active archive_compiler compilations. Only archive_compiler acquires
  // pso_compiler_rwlock() in shared mode; plain d->compiler never touches it.
  // - While capture_on: non-forced flushes run at quiescent points (0 PSOs in flight, >=128 dirty, >=30s).
  // - Once capture_on == false (cap reached or LMDB error): flush & release serializer as soon as
  //   wl.try_lock() succeeds (all remaining PSOs compile on plain d->compiler without blocking).
  std::unique_lock<std::shared_mutex> wl(pso_compiler_rwlock(), std::defer_lock);
  if (capture_on) {
    if (dirty == 0) return;
    if (!force) {
      if (dirty < 128 || pso_in_flight() != 0) return;
      double prev = st->last_flush.load(std::memory_order_relaxed);
      if (now - prev < 30.0) return;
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
          if (rename(tmp.c_str(), st->path.c_str()) == 0) {
            st->dirty.store(0, std::memory_order_release);
            BLOG("MTL4Archive flushed (%llu new PSOs): %s", (unsigned long long)cur_dirty, st->path.c_str());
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
      // Release serializer & archive_compiler immediately under exclusive lock so Apple's
      // gpuarchiver temp directory and memory are freed while st->archive stays read-only.
      st->archive_compiler = nil;
      st->serializer = nil;
      st->serializer_alive.store(false, std::memory_order_release);
    }
  }
}

void d3d12mtl::backend::Device::flush_pso_archive(bool force) {
  flush_pso_archive_state(pso_archive_state, force);
}

// MUL-06: 1 Hz Residency Heartbeat thread keeps MTLResidencySet wired during 1..180 s pause menus
// so XNU does not evict GPU working sets (eliminates 67.7 ms post-pause frame hitch on M1 Pro).
void d3d12mtl::backend::Device::start_residency_heartbeat() {
  if (const char *e = getenv("D3D12MTL_RESIDENCY_HEARTBEAT"); e && e[0] == '0') return;
  last_submit_time.store(CACurrentMediaTime(), std::memory_order_release);
  dispatch_source_t src = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
      DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
      dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
  if (src) {
    mem_pressure_src = src;
    Device *self = this;
    dispatch_source_set_event_handler(src, ^{
      unsigned long f = dispatch_source_get_data(src);
      uint32_t lvl = (f & DISPATCH_MEMORYPRESSURE_CRITICAL) ? 2u : (f & DISPATCH_MEMORYPRESSURE_WARN) ? 1u : 0u;
      self->mem_pressure.store(lvl, std::memory_order_release);
      if (lvl >= 1u) {
        self->trim_zero_buf(true);
        {
          std::lock_guard<std::mutex> lg(g_live_queues_lock);
          for (Queue *q : g_live_queues) {
            if (q->device != self) continue;
            std::lock_guard<QueueMutex> ql(q->lock);
            q->trim_chunks();
          }
        }
        evict_mem_lib_cache_pressure();
        reclaim_pso_memory(false);
      }
    });
    dispatch_resume(src);
  }
  heartbeat_stop.store(false, std::memory_order_release);
  heartbeat_thread = std::thread([this] {
    pthread_setname_np("tessera.residency_hb");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    std::unique_lock<std::mutex> lk(heartbeat_lock);
    while (!heartbeat_stop.load(std::memory_order_acquire)) {
      if (heartbeat_cv.wait_for(lk, std::chrono::seconds(1),
                                [this] { return heartbeat_stop.load(std::memory_order_acquire); }))
        break;
      lk.unlock();
      const double now = CACurrentMediaTime();
      const double idle = now - last_submit_time.load(std::memory_order_acquire);
      if (idle >= 1.0 && idle <= 180.0 && mem_pressure.load(std::memory_order_acquire) < 2u && residency) {
        @autoreleasepool {
          std::lock_guard<std::mutex> cg(residency_commit_lock);
          [residency requestResidency];
        }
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
}

void d3d12mtl::backend::demote_pcore_overrides() {
  std::lock_guard<std::mutex> g(pcore_ov_lock());
  auto &overrides = pcore_overrides();
  if (overrides.empty()) return;
  for (auto &kv : overrides)
    if (kv.second) pthread_override_qos_class_end_np(kv.second);
  overrides.clear();
}

// QueueMutex: after 3 s of waiting, logs who holds the lock (once per holder).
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

