#ifndef BINK2_INPUT_NORMALIZE_HPP
#define BINK2_INPUT_NORMALIZE_HPP

#include "bink2/video/frame_buffer.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace bink2 {

// RAD alpha input/output controls (/AlphaPremulIn, /AlphaPremulOut,
// /NoAlphaWeight). These affect the linear-light RGB preprocessing RAD
// applies before its YCrCb conversion; the alpha plane itself is unchanged.
struct RadInputOptions {
    bool premul_in = false;
    bool premul_out = false;
    bool no_alpha_weight = false;

    // Internal: geometry/filter stages have already applied the option-driven
    // linear-light premultiply/unpremultiply transforms. Skip applying them a
    // second time during BGRA -> YCrCb conversion while preserving the chroma
    // alpha-weighting rule.
    bool skip_alpha_transform = false;
};

enum class RadResizeMode {
    kScale,       // /Scale (Catmull-Rom upscale, Mitchell downscale)
    kPointScale,  // /PointScale (nearest-neighbour)
};

struct RadResizeOptions {
    RadResizeMode mode = RadResizeMode::kScale;
    // True when the input carries an alpha channel (/Alpha); selects RAD's
    // 32-bit RGBA pixel-format pipeline.
    bool has_alpha = true;
    RadInputOptions alpha{};

    // Internal pipeline composition: callers that run rad_final_alpha_stage_bgra
    // themselves after all geometry/filters leave skip_final_stage set and may
    // pass the current alpha state via alpha_state_in (-1 computes it from
    // has_alpha/alpha).
    bool skip_final_stage = false;
    int32_t alpha_state_in = -1;
};

enum class RadColorFilterKind {
    kGamma,       // /Gamma: power in sRGB display domain
    kBlackClamp,  // /BlackClamp
    kContrast,    // /Contrast
    kBrightness,  // /Brightness
    kSaturation,  // /Saturation
};

// Return the initial RAD alpha pipeline state:
// 0 = no alpha weighting (no alpha plane or /NoAlphaWeight), 1 = straight,
// 2 = premultiplied (/AlphaPremulIn).
int32_t rad_initial_alpha_state(bool has_alpha, const RadInputOptions& options);

// Apply one RAD per-pixel color filter to a packed BGRA frame in place using
// the exact display-domain lookup tables and byte quantization. `alpha_state`
// is the current alpha pipeline state and is updated the way the reference
// does after a filter (non-zero becomes 1).
// `hdr_pq` selects the PQ curve tables instead of sRGB, as RAD does for all
// pictures of a clip that starts with a float picture.
void rad_apply_color_filter_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq = false);

// RAD's float filter path on
// interleaved linear float RGBA pixels (the internal representation used for
// EXR/float inputs). hdr_pq selects the PQ display-domain table with its 125
// scale and Rec.2020 saturation weights (float/HDR inputs); false selects the
// sRGB table and Rec.709 weights (8-bit inputs). For 8-bit PNG input RAD runs
// this same float filter after sRGB decode and encodes the result again, which
// is what rad_apply_color_filter_bgra models.
void rad_apply_color_filter_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq = false);

// Float filter with independent HDR saturation weights: RAD uses the PQ table
// for all float input, but Rec.2020 luma weights only for /Bink2HDR. So SDR EXR
// saturation uses Rec.709 while its gamma/contrast/brightness table still runs
// in the PQ domain.
void rad_apply_color_filter_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq,
    bool hdr_weights);

// RAD bilateral denoise, operating in linear light
// with an sRGB (or PQ) transfer lookup and alpha premultiply semantics.
void rad_apply_denoise_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float strength,
    uint32_t radius,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq = false);

// RAD /Smooth.
void rad_apply_smooth_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float percent,
    bool has_alpha,
    int32_t& alpha_state);

// RAD /Deinterlace. option low 3 bits select even/odd field
// (1 or 2), bit 3 selects field blending; pmode follows the RAD alpha state
// (0 none, 1 straight, 2 premultiplied input). Nonzero alpha state becomes 1.
void rad_apply_deinterlace_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint32_t option,
    bool has_alpha,
    int32_t& alpha_state);

// Per-operation TemporalDenoise state (RAD keeps the previous pixels per filter,
// so each TemporalDenoise operation needs its own state).
struct RadTemporalDenoiseState {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<float> previous;  // linear premultiplied-domain pixels, 4 per px
};

// RAD /TemporalDenoise. Applies temporal blending
// against the previous frame cached in `state`, then updates the cache.
void rad_apply_temporal_denoise_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float strength,
    bool has_alpha,
    int32_t& alpha_state,
    RadTemporalDenoiseState& state,
    bool hdr_pq = false);

// Float-domain siblings of the 8-bit filter primitives: RAD runs the same
// kernels (Denoise, Smooth, TemporalDenoise, Deinterlace, resampler) directly on
// the interleaved linear float RGBA buffer for EXR/float inputs.  Pixels are
// R,G,B,A order (the EXR reader's internal layout); no sRGB decode/encode is
// performed.  hdr_pq selects the PQ transfer lookup used with a 125 scale
// (1 for every EXR/float input).
void rad_apply_denoise_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float strength,
    uint32_t radius,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq = true);

void rad_apply_smooth_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float percent,
    bool has_alpha,
    int32_t& alpha_state);

void rad_apply_temporal_denoise_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float strength,
    bool has_alpha,
    int32_t& alpha_state,
    RadTemporalDenoiseState& state,
    bool hdr_pq = true);

void rad_apply_deinterlace_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint32_t option,
    bool has_alpha,
    int32_t& alpha_state);

void rad_resize_float(
    const float* src,
    uint32_t src_width,
    uint32_t src_height,
    uint32_t src_stride_floats,
    float* dst,
    uint32_t dst_width,
    uint32_t dst_height,
    uint32_t dst_stride_floats,
    bool point_scale,
    bool has_alpha,
    int32_t& alpha_state);

// Run the final RAD alpha filter stage
// after all geometry/filter operations have updated `alpha_state`.
void rad_final_alpha_stage_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    bool has_alpha,
    int32_t alpha_state,
    const RadInputOptions& options);

// Resize a packed BGRA frame with RAD's geometry resampler, reproducing the
// encoder preprocessing including linear-light scaling, alpha weighting
// (premultiply/unpremultiply at byte quantization boundaries), and the
// /AlphaPremulIn, /AlphaPremulOut and /NoAlphaWeight switches.
//
// Source and destination strides are in bytes. For /Alpha inputs the fourth
// byte is the alpha channel; when has_alpha is false it is ignored.
void rad_resize_bgra(
    const uint8_t* src,
    uint32_t src_width,
    uint32_t src_height,
    uint32_t src_stride,
    uint8_t* dst,
    uint32_t dst_width,
    uint32_t dst_height,
    uint32_t dst_stride,
    const RadResizeOptions& options = {});

// Convert planar 8-bit I420 video to the Y/Cr/Cb planes the RAD Bink
// encoder actually feeds into the codec on the reference Windows pipeline.
// The reference reads Y4M through Media Foundation/GStreamer (videoconvert
// fast path, see convert_i420_to_bgra_rad), then RAD performs its own packed
// BGRA -> YCrCb conversion before encoding.
//
// Input planes:
//   y : width x height, stride y_stride
//   u : ceil(width/2) x ceil(height/2), stride uv_stride (Cb)
//   v : ceil(width/2) x ceil(height/2), stride uv_stride (Cr)
// Output planes:
//   out_y  : width x height, stride out_y_stride
//   out_cr : ceil(width/2) x ceil(height/2), stride out_c_stride
//   out_cb : ceil(width/2) x ceil(height/2), stride out_c_stride
void normalize_i420_to_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});

// Legacy "/Bink1Old" (BIKi) packed BGRA -> limited-range Y/Cr/Cb conversion.
// Same input conversion as normalize_i420_to_rad up to
// the packed BGRA stage; the BGRA -> YCrCb stage uses the old limited-range
// integer matrix and does not alpha-weight chroma.
void normalize_i420_to_rad_old(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});

// I420 plus a separate 8-bit alpha plane (width*height, stride width).
// The alpha bytes are placed in the BGRA stage before RAD conversion, so
// modern-format alpha-weighted chroma and the premultiply switches match the
// reference RGBA input path. For the old BIKi converter alpha only affects
// color when an explicit premultiply switch is used.
void normalize_i420_to_rad_alpha(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});
void normalize_i420_to_rad_alpha_old(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});

// Convert planar 8-bit I420 to the packed BGRA frame RAD receives from the
// reference Windows GStreamer/Media Foundation pipeline (limited-range YCbCr ->
// full-range RGB with GStreamer ORC integer rounding). The height of the picture
// decides about the colours: BT.709 above 576 lines and BT.601 up to that. Alpha
// is 255. Exposed so input geometry/filter preprocessing can operate on the same
// BGRA stage RAD uses for /Crop, /Scale, /FlipH, etc.
void convert_i420_to_bgra_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_bgra,
    uint32_t out_stride);

// The same for YUY2, or for UYVY with chroma_first. GStreamer interpolates their
// chroma along the row, which it does not do for I420.
void convert_packed422_to_bgra_rad(
    const uint8_t* pixels,
    uint32_t stride,
    bool chroma_first,
    uint32_t width,
    uint32_t height,
    uint8_t* out_bgra,
    uint32_t out_stride);

// The same for planes without padding that all have the full size, with alpha.
void convert_yuva444_to_bgra_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint8_t* out_bgra);

// What is left of BGRA pixels on a detour through NV12, which GStreamer takes for
// AVI files with a palette because Media Foundation has no such format. The alpha
// becomes 255.
void pass_bgra_through_nv12_rad(std::vector<uint8_t>& bgra, uint32_t width, uint32_t height);

// Packed BGRA -> RAD Y/Cr/Cb for a single plane frame.
// modern_format=true uses the BIKk full-range converter, which
// alpha-weights 2x2 chroma when the alpha bytes differ; modern_format=false
// uses the BIKi limited-range converter, which ignores alpha.
void normalize_bgra_to_rad(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});
void normalize_bgra_to_rad_old(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options = {});

// ---------------------------------------------------------------------------
// RAD /Bink2HDR input normalization and EXR loading
// ---------------------------------------------------------------------------

// Chromaticities in RAD's order:
//   {red_x, red_y, green_x, green_y, blue_x, blue_y, white_x, white_y}.
inline constexpr float kRadRec709Chromaticities[8] = {
    0.6399999856948853f,
    0.33000001311302185f,
    0.30000001192092896f,
    0.6000000238418579f,
    0.15000000596046448f,
    0.05999999865889549f,
    0.3127000033855438f,
    0.32899999618530273f};
inline constexpr float kRadRec2020Chromaticities[8] = {
    0.7080000042915344f,
    0.2919999957084656f,
    0.17000000178813934f,
    0.796999990940094f,
    0.131f,
    0.046f,
    0.3127000033855438f,
    0.32899999618530273f};

// /Nits handling used by the Bink tool: values below 80 are treated as 80
// and values above 10000 are clamped to 10000 (the absolute value is what
// gets stored in H5; the calibration row uses floor(nits/10)).
uint32_t rad_clamp_hdr_nits(uint32_t nits);

// RAD HDR calibration row for a peak-light value in nits. The coefficients
// come from a table (row floor(nits/10), entries 80..10000)
// and inv_pq is 1.0f / PQ(nits/10000) computed in float32.
struct RadHdrCalibration {
    uint32_t nits = 0;
    float inv_pq = 0.0f;
    float a = 0.0f;
    float b = 0.0f;
    float c = 0.0f;
    float d = 0.0f;
};

RadHdrCalibration rad_hdr_calibration(uint32_t nits);

// Six int16 HDR metadata values H0..H5 written after the KB2n extended
// header (H0 = round(32767 * 0.5 * PQ(nits/10000)); H1..H4 are the scaled
// calibration reciprocals; H5 = nits).
struct RadHdrMetadata {
    int16_t values[6] = {};
};

RadHdrMetadata rad_hdr_metadata(uint32_t nits);

// SMPTE ST 2084 helpers with RAD's float32 powf constants.
float rad_hdr_pq_oetf(float linear_scaled);
float rad_hdr_pq_eotf(float pq);
// RAD's 1090-entry float lookup table with linear float
// interpolation over the low 18 mantissa bits; input is clamped to
// [2^-34, 1.0] and the domain is the PQ-normalized (nits/10000) value.
float rad_hdr_pq_lookup(float linear_scaled);

// The curve of the pictures in HDR Bink files, 0 <= i < 4096.
float rad_hdr_bink_curve(uint32_t i);

// Turns the planes of an HDR Bink file into interleaved linear Rec.709 RGBA with
// 80 nits as 1.0, as RAD reads such files. `calibration` holds the
// first five numbers of BinkDecoder::colorspace(). Without an alpha plane, alpha is 1.
std::vector<float> rad_hdr_bink_to_float(
    const FramePlaneSet& planes,
    uint32_t width,
    uint32_t height,
    std::span<const float, 5> calibration);

// Automatic /Nits measurement performed by RAD's first pass for
// floating-point inputs. `max_linear_component` is the largest R/G/B value
// seen in the scene-linear input frames. Returns 0 when no HDR data was
// seen, 80 for max <= 1.01, otherwise the quantized 1000..10000 value in
// 500-nit steps.
uint32_t rad_hdr_auto_nits(float max_linear_component);
float rad_hdr_max_linear(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats);

// Build the double-precision Bradford chromaticity adaptation matrix RAD
// uses when preparing linear float input for the HDR converter, converted
// to float32 row-major (out = M * in_rgb).
bool rad_chromaticity_matrix(
    const float src_chroma[8],
    const float dst_chroma[8],
    float out_matrix[9]);
// Target is Rec.2020 (Bink's HDR output). Source is Rec.709 when
// force_rec709, else the EXR chromaticities when use_chromaticities, else
// Rec.2020. Returns true if any chromaticity differs by >=0.0002 and fills
// out_matrix; returns false when RAD skips the conversion (identity).
bool rad_exr_color_matrix(
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    float out_matrix[9]);

// Same conversion with an explicit target chromaticity set. The HDR profile
// targets Rec.2020, while the plain SDR float/EXR profile targets Rec.709.
// Returns true when the matrix
// is non-identity and out_matrix was filled.
bool rad_exr_color_matrix_to(
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    const float target_chromaticities[8],
    float out_matrix[9]);

struct RadHdrConvertOptions {
    uint32_t nits = 1000;
    bool has_alpha = false;

    // Default /Alpha weighting; false for /NoAlphaWeight or /AlphaPremulOut.
    bool alpha_weight = true;
    bool premul_in = false;
    bool premul_out = false;
    bool force_rec709 = false;  // /ForceRec709Input (float/EXR input only)
    bool use_chromaticities = false;
    float chromaticities[8] = {};

    // Caller already applied RAD's primaries matrix in place before filters;
    // skip the internal matrix application.
    bool skip_color_matrix = false;

    // rad_normalize_float_to_hdr raises this to the largest linear component
    // it converts (after premultiplication). See rad_hdr_auto_nits().
    float* max_linear = nullptr;
};

// Apply RAD's primaries matrix in place to interleaved linear
// float RGBA (EXR internal layout converted to R,G,B,A order here, matching
// rad_normalize_float_to_hdr). target_rec709 selects the SDR target primaries;
// otherwise Rec.2020 (HDR). Returns true when a non-identity matrix was
// applied. Useful when filters must run between the primaries conversion and
// the Y/Cr/Cb/H conversion (RAD's actual EXR order).
bool rad_apply_exr_color_matrix_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    bool target_rec709);

// Apply RAD's float alpha transform stage in place:
//  - premul_in only: RGB /= alpha (alpha == 0 uses factor 1), clamp <1e-5 to 0
//  - premul_out only: RGB *= alpha, clamp <1e-5 to 0
//  - neither or both: no change.
// Requires options.has_alpha.
void rad_apply_hdr_alpha_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    const RadHdrConvertOptions& options);
// Same transform for packed 8-bit BGRA frames (sRGB decode -> linear premul/unpremul -> sRGB
// encode, alpha byte kept).
void rad_apply_hdr_alpha_bgra8(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    const RadHdrConvertOptions& options);

// Core HDR conversion from interleaved RGBA float32 (linear Rec.2020, already
// chromaticity- and alpha-preprocessed) to RAD's 8-bit planes. Cr/Cb are
// ceil(width/2) x ceil(height/2); out_alpha may be null when !has_alpha.
void rad_convert_float_rgb_to_hdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options = {});

// Full floating-point input pipeline: optional EXR chromaticity /ForceRec709
// pre-conversion, RAD float alpha transform, then core conversion.
void rad_normalize_float_to_hdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options = {});

// 8-bit packed BGRA input (B,G,R,A memory order, e.g. PNG/SDR) to HDR planes.
// This is RAD's 8-bit path: sRGB decode, fixed Rec.709 ->
// Rec.2020 matrix, then the same LMS/PQ/Y/Cr/Cb/H conversion. RAD forces
// SDR input to 80 nits, so callers converting SDR PNG should pass
// options.nits = 80 (or use rad_sdr_hdr_nits()).
static inline constexpr uint32_t rad_sdr_hdr_nits() noexcept {
    return 80u;
}

void rad_convert_bgra8_to_hdr(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options = {});

// Options for RAD's plain (non-HDR) SDR floating-point input path.
//
// Unlike the HDR path, RAD targets Rec.709 for SDR output. Source primaries
// are Rec.709 with /ForceRec709Input, else the EXR chromaticities when
// use_chromaticities is set, else Rec.2020 (so the default no-chromaticity
// EXR conversion applies the Rec.2020 -> Rec.709 Bradford matrix).
struct RadSdrFloatConvertOptions {
    bool force_rec709 = false;
    bool use_chromaticities = false;
    float chromaticities[8] = {};

    // Caller already applied RAD's primaries matrix in place (e.g. before
    // running float-domain filters); skip applying it again.
    bool skip_color_matrix = false;
    bool has_alpha = false;

    // Alpha-weighted 2x2 chroma is used when the alpha bytes differ, unless
    // disabled by /NoAlphaWeight or /AlphaPremulOut.
    bool alpha_weight = true;
    bool premul_in = false;
    bool premul_out = false;

    // /Bink1Old, which RAD does not support for float input: it encodes the bytes
    // of the floats as pixels. Reproduced as is.
    bool old_format = false;
};

// Convert interleaved float32 linear RGBA (EXR input order R,G,B,A) to packed
// BGRA bytes using RAD's float-linear -> 8-bit sRGB encoder
// for the plain (non-HDR) Bink 2 input path. When options describe a
// non-identity chromaticity conversion the RAD Rec.2020->Rec.709 (or EXR
// chromaticities -> Rec.709) matrix is applied first with the exact
// float multiply/add order. Alpha is quantized to a byte using
// RAD's 0..1 clamp + round rule. With default options this matches RAD's
// default SDR EXR conversion for an image without chromaticities.
void rad_convert_float_rgb_to_bgra8(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_bgra,
    uint32_t out_bgra_stride,
    const RadSdrFloatConvertOptions& options = {});

// The reverse for an 8-bit picture in a float clip: packed BGRA bytes to linear
// R,G,B,A floats.
void rad_convert_bgra8_to_float_rgb(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float* out_rgba,
    uint32_t out_stride_floats);

// Rec.709 to Rec.2020 for such a picture in HDR output, in place.
void rad_convert_rec709_to_rec2020(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats);

// Full plain (non-HDR) floating-point input pipeline: chromaticity pre-
// conversion, RAD float alpha transform (when exactly one of
// premul_in/premul_out is set), sRGB byte encode, then RAD's modern SDR
// packed BGRA -> Y/Cr/Cb conversion. Cr/Cb are
// ceil(width/2) x ceil(height/2); out_alpha may be null when !has_alpha.
void rad_normalize_float_to_sdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadSdrFloatConvertOptions& options = {});

// The pixels of an OpenEXR file, or others in linear light.
struct RadExrImage {
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_alpha = false;
    bool has_chromaticities = false;
    float chromaticities[8] = {};

    // The reader has converted the colours, so /ForceRec709Input doesn't count.
    bool is_rec2020 = false;
    // Interleaved R,G,B,A float32, top-to-bottom. Missing alpha is 1.0f.
    std::vector<float> rgba;
    // RAD gave up on the pixels, but not on the file. The colours aren't converted then.
    bool is_loaded = true;
    // Which rows were read. Empty means all of them, or none if the picture isn't loaded.
    // The others keep what their memory held before. They are zeros here.
    std::vector<uint8_t> has_row;
    // Some pixels come from memory that RAD hasn't written, or that lies behind the file.
    // They are zeros here, and anything in RAD.
    bool has_unknown_pixels = false;
};

// Reads an OpenEXR file like RAD: lines without compression, or with RLE, ZIP or PIZ, and
// files with one tile. Everything else gives a picture that isn't loaded.
// Fails if RAD doesn't take the file for OpenEXR. `error` also says why nothing was loaded.
// The channels are found by their names, or with RAD_USE_FIXED_EXR_ORDER in the
// environment by their places.
bool rad_parse_exr(
    const uint8_t* data,
    size_t size,
    RadExrImage& out,
    std::string* error = nullptr);

}  // namespace bink2

#endif
