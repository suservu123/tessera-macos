#include "msaa_sample_pos.hpp"

namespace d3d12mtl::backend {

void msaa_apply_sample_positions(id<MTLDevice> dev, MTL4RenderPassDescriptor *pass,
                                 NSUInteger sample_count, MsaaPosMode mode) {
  if (!dev || !pass || sample_count <= 1) return;
  if (![dev areProgrammableSamplePositionsSupported]) return;
  if (mode == MsaaPosMode::Centered) {
    MTLSamplePosition pos[8];
    const NSUInteger n = sample_count <= 8 ? sample_count : 8;
    for (NSUInteger i = 0; i < n; i++) pos[i] = MTLSamplePositionMake(0.5f, 0.5f);
    [pass setSamplePositions:pos count:n];
    return;
  }
  if (sample_count == 2) {
    const MTLSamplePosition pos[2] = {
        MTLSamplePositionMake(0.75f, 0.75f),
        MTLSamplePositionMake(0.25f, 0.25f),
    };
    [pass setSamplePositions:pos count:2];
    return;
  }
  if (sample_count == 4) {
    if (mode == MsaaPosMode::Standard8Lo) {
      const MTLSamplePosition pos[4] = {
          MTLSamplePositionMake(9.0f / 16.0f, 5.0f / 16.0f),
          MTLSamplePositionMake(7.0f / 16.0f, 11.0f / 16.0f),
          MTLSamplePositionMake(13.0f / 16.0f, 9.0f / 16.0f),
          MTLSamplePositionMake(5.0f / 16.0f, 3.0f / 16.0f),
      };
      [pass setSamplePositions:pos count:4];
      return;
    }
    if (mode == MsaaPosMode::Standard8Hi) {
      const MTLSamplePosition pos[4] = {
          MTLSamplePositionMake(3.0f / 16.0f, 13.0f / 16.0f),
          MTLSamplePositionMake(1.0f / 16.0f, 7.0f / 16.0f),
          MTLSamplePositionMake(11.0f / 16.0f, 15.0f / 16.0f),
          MTLSamplePositionMake(15.0f / 16.0f, 1.0f / 16.0f),
      };
      [pass setSamplePositions:pos count:4];
      return;
    }
    const MTLSamplePosition pos[4] = {
        MTLSamplePositionMake(6.0f / 16.0f, 2.0f / 16.0f),
        MTLSamplePositionMake(14.0f / 16.0f, 6.0f / 16.0f),
        MTLSamplePositionMake(2.0f / 16.0f, 10.0f / 16.0f),
        MTLSamplePositionMake(10.0f / 16.0f, 14.0f / 16.0f),
    };
    [pass setSamplePositions:pos count:4];
  }
}

}
