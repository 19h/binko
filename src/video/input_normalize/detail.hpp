#pragma once

// Color primitives shared by the input normalization translation units: the
// scalar sRGB/PQ transfer and table helpers and the small float32 helpers.

#include "core/runtime_math.hpp"

#include <bit>
#include <cstdint>

namespace bink2::input_normalize_detail {

inline constexpr uint32_t kRadSrgbDecodeBits[] = {
    0x00000000u, 0x399f6230u, 0x3a1f1f15u, 0x3a6ed02du, 0x3a9f1f15u, 0x3ac6f7a1u, 0x3aeeae9fu,
    0x3b0b4396u, 0x3b1f1f15u, 0x3b330b5bu, 0x3b46e6dau, 0x3b5b5958u, 0x3b70f9d3u, 0x3b83e426u,
    0x3b8fe261u, 0x3b9c8861u, 0x3ba9cdc4u, 0x3bb7aa26u, 0x3bc636b1u, 0x3bd5629eu, 0x3be53650u,
    0x3bf5ba2cu, 0x3c0372e7u, 0x3c0c60ccu, 0x3c15a6c6u, 0x3c1f44d4u, 0x3c293f29u, 0x3c339192u,
    0x3c3e4042u, 0x3c494b38u, 0x3c54b6a6u, 0x3c607e5au, 0x3c6ca687u, 0x3c792f2bu, 0x3c830a0bu,
    0x3c89aed5u, 0x3c9085f5u, 0x3c978d50u, 0x3c9ec700u, 0x3ca6351eu, 0x3cadd378u, 0x3cb5a640u,
    0x3cbdab5cu, 0x3cc5e6ffu, 0x3cce54f8u, 0x3cd6f75eu, 0x3cdfd04au, 0x3ce8dda5u, 0x3cf22186u,
    0x3cfb99d4u, 0x3d02a561u, 0x3d07991cu, 0x3d0ca81au, 0x3d11d25bu, 0x3d1718ecu, 0x3d1c7bccu,
    0x3d21fafdu, 0x3d27967du, 0x3d2d4e4du, 0x3d332379u, 0x3d3914f5u, 0x3d3f23cdu, 0x3d455001u,
    0x3d4b9991u, 0x3d51ff71u, 0x3d5884c7u, 0x3d5f266cu, 0x3d65e679u, 0x3d6cc4f0u, 0x3d73c1ceu,
    0x3d7add16u, 0x3d810b63u, 0x3d84b76fu, 0x3d887336u, 0x3d8c3e32u, 0x3d9018e7u, 0x3d940358u,
    0x3d97fd82u, 0x3d9c06e2u, 0x3da02081u, 0x3da44a62u, 0x3da883fdu, 0x3daccd53u, 0x3db126e9u,
    0x3db59147u, 0x3dba0b5fu, 0x3dbe95b8u, 0x3dc33051u, 0x3dc7dbb1u, 0x3dcc97d9u, 0x3dd16441u,
    0x3dd640eau, 0x3ddb2ee0u, 0x3de02d9du, 0x3de53c9bu, 0x3dea5ce6u, 0x3def8e7eu, 0x3df4d057u,
    0x3dfa2403u, 0x3dff8876u, 0x3e027f1bu, 0x3e05425fu, 0x3e080e8du, 0x3e0ae361u, 0x3e0dc11eu,
    0x3e10a73fu, 0x3e13964au, 0x3e168e3fu, 0x3e198f1du, 0x3e1c98a2u, 0x3e1fab11u, 0x3e22c6acu,
    0x3e25eaeeu, 0x3e29185du, 0x3e2c4eb5u, 0x3e2f8e3bu, 0x3e32d6aau, 0x3e362846u, 0x3e39830eu,
    0x3e3ce704u, 0x3e405426u, 0x3e43ca75u, 0x3e4749f1u, 0x3e4ad29au, 0x3e4e64b2u, 0x3e52003bu,
    0x3e55a4f0u, 0x3e595315u, 0x3e5d0aaau, 0x3e60cb6cu, 0x3e6495e1u, 0x3e6869c6u, 0x3e6c471bu,
    0x3e702e23u, 0x3e741e9bu, 0x3e781883u, 0x3e7c1c1du, 0x3e8014b6u, 0x3e822036u, 0x3e843090u,
    0x3e8645c3u, 0x3e885fd0u, 0x3e8a7eb7u, 0x3e8ca277u, 0x3e8ecb32u, 0x3e90f8e8u, 0x3e932b77u,
    0x3e956302u, 0x3e979f66u, 0x3e99e0e7u, 0x3e9c2742u, 0x3e9e72b9u, 0x3ea0c32bu, 0x3ea31898u,
    0x3ea57300u, 0x3ea7d285u, 0x3eaa3726u, 0x3eaca0c3u, 0x3eaf0f5au, 0x3eb18330u, 0x3eb3fc22u,
    0x3eb67a10u, 0x3eb8fd3bu, 0x3ebb8583u, 0x3ebe12e8u, 0x3ec0a56au, 0x3ec33d29u, 0x3ec5da27u,
    0x3ec87c42u, 0x3ecb2379u, 0x3ecdd00fu, 0x3ed081c3u, 0x3ed338d6u, 0x3ed5f506u, 0x3ed8b695u,
    0x3edb7d63u, 0x3ede496fu, 0x3ee11ab9u, 0x3ee3f163u, 0x3ee6cd6cu, 0x3ee9aeb4u, 0x3eec955bu,
    0x3eef8162u, 0x3ef272c9u, 0x3ef5696eu, 0x3ef86595u, 0x3efb671bu, 0x3efe6e01u, 0x3f00bd34u,
    0x3f024606u, 0x3f03d1abu, 0x3f055ffeu, 0x3f06f102u, 0x3f0884c7u, 0x3f0a1b5cu, 0x3f0bb4a2u,
    0x3f0d5098u, 0x3f0eef5fu, 0x3f1090f7u, 0x3f12353fu, 0x3f13dc59u, 0x3f158623u, 0x3f1732cfu,
    0x3f18e23bu, 0x3f1a9468u, 0x3f1c4977u, 0x3f1e0147u, 0x3f1fbbd8u, 0x3f21794au, 0x3f23398fu,
    0x3f24fca4u, 0x3f26c28bu, 0x3f288b44u, 0x3f2a56cdu, 0x3f2c2539u, 0x3f2df688u, 0x3f2fca97u,
    0x3f31a198u, 0x3f337b6cu, 0x3f355821u, 0x3f3737b9u, 0x3f391a22u, 0x3f3aff7eu, 0x3f3ce7bcu,
    0x3f3ed2ccu, 0x3f40c0cfu, 0x3f42b1c4u, 0x3f44a58bu, 0x3f469c45u, 0x3f4895f2u, 0x3f4a9281u,
    0x3f4c9204u, 0x3f4e9468u, 0x3f5099d0u, 0x3f52a21au, 0x3f54ad58u, 0x3f56bb88u, 0x3f58ccabu,
    0x3f5ae0d2u, 0x3f5cf7dbu, 0x3f5f11e8u, 0x3f612ee8u, 0x3f634eecu, 0x3f6571e3u, 0x3f6797ddu,
    0x3f69c0dbu, 0x3f6becccu, 0x3f6e1bc1u, 0x3f704dbau, 0x3f7282b6u, 0x3f74bab6u, 0x3f76f5a9u,
    0x3f7933b1u, 0x3f7b74cdu, 0x3f7db8dcu, 0x3f800000u,
};

inline constexpr uint32_t kRadSrgbEncodeEntries[] = {
    0x0073000du, 0x007a000du, 0x0080000du, 0x0087000du, 0x008d000du, 0x0094000du, 0x009a000du,
    0x00a1000du, 0x00a7001au, 0x00b4001au, 0x00c1001au, 0x00ce001au, 0x00da001au, 0x00e7001au,
    0x00f4001au, 0x0101001au, 0x010e0033u, 0x01280033u, 0x01410033u, 0x015b0033u, 0x01750033u,
    0x018f0033u, 0x01a80033u, 0x01c20033u, 0x01dc0067u, 0x020f0067u, 0x02430067u, 0x02760067u,
    0x02aa0067u, 0x02dd0067u, 0x03110067u, 0x03440067u, 0x037800ceu, 0x03df00ceu, 0x044600ceu,
    0x04ad00ceu, 0x051400ceu, 0x057b00c5u, 0x05dd00bcu, 0x063b00b5u, 0x06970158u, 0x07420142u,
    0x07e30130u, 0x087b0120u, 0x090b0112u, 0x09940106u, 0x0a1700fcu, 0x0a9500f2u, 0x0b0f01cbu,
    0x0bf401aeu, 0x0ccb0195u, 0x0d950180u, 0x0e56016eu, 0x0f0d015eu, 0x0fbc0150u, 0x10630143u,
    0x11070264u, 0x1238023eu, 0x1357021du, 0x14660201u, 0x156601e9u, 0x165a01d3u, 0x174401c0u,
    0x182401afu, 0x18fe0331u, 0x1a9602feu, 0x1c1502d2u, 0x1d7e02adu, 0x1ed4028du, 0x201a0270u,
    0x21520256u, 0x227d0240u, 0x239f0443u, 0x25c003feu, 0x27bf03c4u, 0x29a10392u, 0x2b6a0367u,
    0x2d1d0341u, 0x2ebe031fu, 0x304d0300u, 0x31d105b0u, 0x34a80555u, 0x37520507u, 0x39d504c5u,
    0x3c37048bu, 0x3e7c0458u, 0x40a8042au, 0x42bd0401u, 0x44c20798u, 0x488e071eu, 0x4c1c06b6u,
    0x4f76065du, 0x52a50610u, 0x55ac05ccu, 0x5892058fu, 0x5b590559u, 0x5e0c0a23u, 0x631c0980u,
    0x67db08f6u, 0x6c55087fu, 0x70940818u, 0x74a007bdu, 0x787d076cu, 0x7c330723u,
};

inline constexpr float kRadMinLinear = 9.999999747378752e-06f;  // 0x3727c5ac

inline float rad_float_from_bits(uint32_t bits) noexcept {
    return std::bit_cast<float>(bits);
}

inline float rad_inv255(uint8_t v) noexcept {
    // RAD uses float(v)/255 via multiply by 0.003921568859368563f (0x3b808081).
    return static_cast<float>(v) * std::bit_cast<float>(0x3b808081u);
}

// RAD float-linear -> 8-bit sRGB conversion: fixed-point slopes for 104 mantissa
// buckets, between the bounds 0.0001220703125 and 0.9999999403953552.
inline uint8_t rad_srgb_encode_float(float v) noexcept {
    if (!(v > rad_float_from_bits(0x39000000u))) {
        return 0u;
    }
    if (v > rad_float_from_bits(0x3f7fffffu)) {
        return 255u;
    }
    const uint32_t bits = std::bit_cast<uint32_t>(v);
    const uint32_t idx = (bits - 0x39000000u) >> 20;
    const uint32_t entry = kRadSrgbEncodeEntries[idx];
    const uint32_t mant = (bits >> 12) & 0xffu;
    const uint32_t out = (((entry >> 7) & 0x1FFFE00u) + (entry & 0xffffu) * mant) >> 16;

    return static_cast<uint8_t>(out);
}

inline uint8_t rad_alpha_round(float a) noexcept {
    volatile float scaled = a * 255.0f;
    const float x = scaled + 0.5f;

    if (!(x > 0.0f)) {
        return 0u;
    }
    if (x >= 255.0f) {
        return 255u;
    }

    return static_cast<uint8_t>(static_cast<int32_t>(x));
}

inline float rad_srgb_oetf(float x) noexcept {
    if (x > 0.0031308f) {
        volatile float p = runtime::powf(x, 0.41666666f);
        volatile float m = p * 1.055f;

        return static_cast<float>(m - 0.055f);
    }

    return x * 12.92f;
}

inline float rad_srgb_eotf(float x) noexcept {
    if (x > 0.04045f) {
        volatile float t = (x + 0.055f) * 0.94786733f;

        return runtime::powf(static_cast<float>(t), 2.4f);
    }

    return x * 0.07739938f;
}

inline float rad_pq_oetf(float x) noexcept {
    // linear -> PQ
    volatile float p = runtime::powf(x, 0.15930176f);
    volatile float num = (p * 18.851562f) + 0.8359375f;
    volatile float den = (p * 18.6875f) + 1.0f;

    return runtime::powf(static_cast<float>(num / den), 78.84375f);
}

inline float rad_pq_eotf(float x) noexcept {
    // PQ -> linear
    volatile float p = runtime::powf(x, 0.012683313f);
    float d = p - 0.8359375f;

    if (!(d > 0.0f)) {
        d = 0.0f;
    }
    volatile float den = 18.851562f - (p * 18.6875f);

    return runtime::powf(static_cast<float>(d / den), 6.277395f);
}

inline float rad_srgb_decode_bits(uint8_t b) noexcept {
    return rad_float_from_bits(kRadSrgbDecodeBits[b]);
}

// RAD applies the primaries matrix to pixels in [B,G,R,A] order,
// with the exact multiply/add grouping below. Our callers use
// [R,G,B,A], so R' is evaluated as (G*m1 + R*m0) + B*m2 and likewise for G'
// and B'.
inline float sdr_matrix_component(float r, float g, float b, const float* m, int row) noexcept {
    volatile float t1 = g * m[row * 3 + 1];
    volatile float t2 = r * m[row * 3 + 0];
    volatile float s = t1 + t2;
    volatile float t3 = b * m[row * 3 + 2];

    return static_cast<float>(s + t3);
}

inline constexpr float kRec709ToRec2020[9] = {
    0.627404f,
    0.329283f,
    0.043313f,
    0.069097f,
    0.91954f,
    0.011362f,
    0.016391f,
    0.088013f,
    0.895595f};

void sdr_apply_matrix_rgba(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    const float m[9]) noexcept;

}  // namespace bink2::input_normalize_detail

namespace bink2 {

void normalize_bgra_to_rad_core(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    bool old_format,
    bool alpha_weight_allowed,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride);

}  // namespace bink2
