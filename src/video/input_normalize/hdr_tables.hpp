#pragma once

// Exact float32 bit patterns used by the RAD HDR PQ lookup and calibration.

#include <cstdint>

namespace bink2::input_normalize_detail {

extern const uint32_t kRadHdrPqTableBits[1090];
extern const uint32_t kRadHdrCalibrationBits[3972];

}  // namespace bink2::input_normalize_detail
