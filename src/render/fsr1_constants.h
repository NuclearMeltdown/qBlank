#pragma once

#include <cstdint>

namespace cap {

void PopulateFsrEasuConstants(float sourceWidth, float sourceHeight, float outputWidth,
                              float outputHeight, uint32_t constants[4][4]);
void PopulateFsrRcasConstants(float sharpness, uint32_t constants[4]);

}  // namespace cap
