#include "render/fsr1_constants.h"

#include <stdint.h>
#include <cmath>

#define A_CPU 1
#include "../../third_party/amd_fsr1/ffx_a.h"
#include "../../third_party/amd_fsr1/ffx_fsr1.h"
#undef A_CPU

namespace cap {

void PopulateFsrEasuConstants(float sourceWidth, float sourceHeight, float outputWidth,
                              float outputHeight, uint32_t constants[4][4]) {
  FsrEasuCon(constants[0], constants[1], constants[2], constants[3], sourceWidth, sourceHeight,
             sourceWidth, sourceHeight, outputWidth, outputHeight);
}

void PopulateFsrRcasConstants(float sharpness, uint32_t constants[4]) {
  // AMD expresses RCAS sharpness in stops, where the shader multiplier is
  // exp2(-stops). Map qBlank's 0..1 slider directly to that multiplier.
  const float stops = -std::log2(sharpness);
  FsrRcasCon(constants, stops);
}

}  // namespace cap
