#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <memory>
#include <string>
#include <vector>

namespace anr {

enum class PhaseMode {
    All = 0,
    TwoX = 1,
    ThreeX = 2,
    FourX = 3,
};

enum class Encoding {
    PQ10 = 0,
    SRGB8 = 1,
    SCRGB16 = 2,
};

struct StageProfile {
    std::string label;
    std::string kernel;
    double gpuMs = 0.0;
};

struct FrameExtras {
    id<MTLFence> fence = nil;
    void (^import)(id encoder) = nil;
    void (^exportPhase)(id encoder, unsigned phaseIndex) = nil;
    void (^retire)(id encoder) = nil;
};

class Runtime {
public:
    Runtime(id<MTLDevice> device, const std::string &directory);
    ~Runtime();
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    bool initialize(std::string &error, bool twoXOnly = false);

    bool initialize(std::string &error, unsigned width, unsigned height,
                    Encoding encoding, PhaseMode phaseMode = PhaseMode::All);

    unsigned width() const;
    unsigned height() const;
    bool is_v2() const;
    bool mpp_active() const;
    Encoding encoding() const;
    std::string release_name() const;
    std::string backend_name() const;

    bool encode_pair(id<MTL4CommandBuffer> command, id<MTLTexture> color,
                     id<MTLTexture> depth, id<MTLTexture> motion,
                     const void *frame, size_t frameBytes, std::string &error);
    bool encode_interpolation(id<MTL4CommandBuffer> command, double phase,
                              id<MTLTexture> output, std::string &error);
    bool encode_pair_classic(id<MTLCommandBuffer> command, id<MTLTexture> color,
                             id<MTLTexture> depth, id<MTLTexture> motion,
                             const void *frame, size_t frameBytes, std::string &error);
    bool encode_interpolation_classic(id<MTLCommandBuffer> command, double phase,
                                      id<MTLTexture> output, std::string &error);

    bool encode_frame(id<MTL4CommandBuffer> command, id<MTLTexture> color,
                      id<MTLTexture> depth, id<MTLTexture> motion,
                      const void *frame, size_t frameBytes,
                      const double *phases, id<MTLTexture> const *outputs,
                      unsigned phaseCount, std::string &error, const FrameExtras &extras = {});
    bool encode_frame_classic(id<MTLCommandBuffer> command, id<MTLTexture> color,
                              id<MTLTexture> depth, id<MTLTexture> motion,
                              const void *frame, size_t frameBytes,
                              const double *phases, id<MTLTexture> const *outputs,
                              unsigned phaseCount, std::string &error, const FrameExtras &extras = {});

    bool profile_pair(id<MTL4CommandBuffer> command, id<MTL4CounterHeap> heap,
                      unsigned baseIndex, id<MTLTexture> color, id<MTLTexture> depth,
                      id<MTLTexture> motion, const void *frame, size_t frameBytes,
                      std::vector<StageProfile> &stages, std::string &error);
    bool profile_interpolation(id<MTL4CommandBuffer> command, id<MTL4CounterHeap> heap,
                               unsigned baseIndex, double phase, id<MTLTexture> output,
                               std::vector<StageProfile> &stages, std::string &error);

    void set_coalesced(bool enabled);

    void set_frame_slot(unsigned slot);

    bool reset_history(id command, bool metal4, std::string &error);
    void swap_history();
    id<MTLBuffer> diagnostic_buffer(unsigned index) const;

private:
    struct Impl;
    bool pair(id command, bool metal4, id<MTLTexture> color, id<MTLTexture> depth,
              id<MTLTexture> motion, const void *frame, size_t bytes, std::string &error);
    bool interpolate(id command, bool metal4, double phase, id<MTLTexture> output, std::string &error);
    bool frame_combined(id command, bool metal4, id<MTLTexture> color, id<MTLTexture> depth,
                        id<MTLTexture> motion, const void *frame, size_t bytes,
                        const double *phases, id<MTLTexture> const *outputs,
                        unsigned phaseCount, std::string &error, const FrameExtras &extras);
    std::unique_ptr<Impl> impl;
};

}
