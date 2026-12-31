#include "bink2/audio/audio_encoder.hpp"
#include "bink2/core/bit_writer.hpp"

// RAD's encoder multiplies and adds float32 values in separate steps, without
// FMA contraction. Disable contraction for this translation unit so results
// are bit-identical regardless of -march flags.
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/runtime_math.hpp"

namespace bink2 {

namespace {

constexpr double kPi = 3.141592653589793238462643383279502884;

constexpr std::array<uint32_t, 25> kBandTopFreq = {
    {0,    100,  200,  300,  400,  510,  630,  770,  920,  1080, 1270,  1480, 1720,
     2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 7700, 9500, 12000, 15500}};

constexpr std::array<uint8_t, 16> kAudRleLens = {
    {2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64}};

// RAD's fixed 42-entry schedule for the <=256-complex base case.
// Smaller sizes use the start of this table, up to the first
// entry whose quarter-size m is >= the requested q.
struct PlanOp {
    uint16_t base;
    uint16_t m;
};

constexpr std::array<PlanOp, 42> kFftPlan = {
    {{0, 2},   {0, 4},   {16, 2},  {24, 2},   {0, 8},    {32, 2},  {32, 4},  {48, 2},  {48, 4},
     {0, 16},  {64, 2},  {64, 4},  {80, 2},   {88, 2},   {64, 8},  {96, 2},  {96, 4},  {112, 2},
     {120, 2}, {96, 8},  {0, 32},  {128, 2},  {128, 4},  {144, 2}, {152, 2}, {128, 8}, {160, 2},
     {160, 4}, {176, 2}, {176, 4}, {128, 16}, {192, 2},  {192, 4}, {208, 2}, {216, 2}, {192, 8},
     {224, 2}, {224, 4}, {240, 2}, {240, 4},  {192, 16}, {0, 64}}};

// Exact RAD spread kernel values K[22..32] (offsets -3..+7).
constexpr std::array<uint32_t, 11> kSpreadKernelBits = {
    {0x367f0381u,
     0x3a899616u,
     0x3e0a012cu,
     0x3f800000u,
     0x3da147aeu,
     0x3c70bf86u,
     0x3bac03ffu,
     0x3a0a3a81u,
     0x3854a6b6u,
     0x36a10fb0u,
     0x34d6bf95u}};

// RAD looks up steps for scales of up to 255 in a table of 96, so high levels
// use what follows it. These are the words for scales 129 to 255; before them
// come zeros and the spreading kernel. For scales 146 to 161 and 228 to 251,
// RAD's own output can vary between runs, and these are the usual values.
constexpr std::array<uint32_t, 127> kWordsBehindSteps = {{
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x401d2480u, 0x00000001u, 0x401d2280u, 0x00000001u,
    0x401d2080u, 0x00000001u, 0x401d2280u, 0x00000001u, 0x401d9ac0u, 0x00000001u, 0x401d9cc0u,
    0x00000001u, 0x401d98c0u, 0x00000001u, 0x401d9cc0u, 0x00000001u, 0x030201ffu, 0x07060504u,
    0x0b0a0908u, 0x0000000cu, 0x00000000u, 0x00030001u, 0x000f0007u, 0x003f001fu, 0x00ff007fu,
    0x03ff01ffu, 0x000007ffu, 0x00000000u, 0x09040301u, 0x09070709u, 0x09090908u, 0x00000502u,
    0x00000001u, 0x002c0004u, 0x000c006cu, 0x00ac004cu, 0x012c00ecu, 0x01ac016cu, 0x001c0002u,
    0x00000000u, 0x04040301u, 0x06050705u, 0x07080807u, 0x00000603u, 0x00040001u, 0x00080000u,
    0x00320002u, 0x0012000au, 0x007a003au, 0x007200fau, 0x001a0006u, 0x00000000u, 0x00000000u,
    0x00000000u, 0xc4802000u, 0xc4802000u, 0xc4802000u, 0xc4802000u, 0x44802000u, 0x44802000u,
    0x44802000u, 0x44802000u, 0x01020100u, 0x04040403u, 0x04040403u, 0x04040403u, 0x01020100u,
    0x04040403u, 0x04040403u, 0x04040403u, 0x08070605u, 0x04040403u, 0x04040403u, 0x04040403u,
    0x01020109u, 0x0404040au, 0x0404040bu, 0x0404040cu, 0x0807060du, 0x0404040au, 0x0404040bu,
    0x0404040cu, 0x400c10b0u, 0x00000001u, 0x400bcc10u, 0x00000001u, 0x400bd050u, 0x00000001u,
    0x400c1290u, 0x00000001u, 0x400bce80u, 0x00000001u, 0x400bcb10u, 0x00000001u, 0x400c1170u,
    0x00000001u, 0x400bcd60u, 0x00000001u, 0x400bccd0u, 0x00000001u, 0x400c1470u, 0x00000001u,
    0x400c1470u, 0x00000001u, 0x400c1470u, 0x00000001u, 0x01000100u, 0x01000100u, 0x01000100u,
    0x01000100u,
}};

[[nodiscard]] const std::array<float, 11>& spread_kernel() noexcept {
    static const std::array<float, 11> k = [] {
        std::array<float, 11> a{};
        for (size_t i = 0; i < a.size(); ++i) {
            a[i] = std::bit_cast<float>(kSpreadKernelBits[i]);
        }

        return a;
    }();

    return k;
}

[[nodiscard]] const std::array<float, 96>& undecibel_table() noexcept {
    static const std::array<float, 96> table = [] {
        std::array<float, 96> t{};
        for (int i = 0; i < 96; ++i) {
            t[static_cast<size_t>(i)] =
                static_cast<float>(runtime::pow(10.0, static_cast<double>(i) * 0.0664));
        }

        return t;
    }();

    return table;
}

[[nodiscard]] float extended_undecibel(uint32_t q) noexcept {
    const auto& u = undecibel_table();

    if (q < 96u) {
        return u[q];
    }
    if (q >= 129u) {
        return std::bit_cast<float>(kWordsBehindSteps[std::min(q, 255u) - 129u]);
    }
    if (q >= 118u) {
        return std::bit_cast<float>(kSpreadKernelBits[q - 118u]);
    }

    return 0.0f;
}

struct Twiddle {
    float c;
    float s;
};

// cos/sin table for angle pi*j/4096, j=0..2047. All forward twiddles
// are integer strides into this table.
[[nodiscard]] const std::array<Twiddle, 2048>& twiddle_table() noexcept {
    static const std::array<Twiddle, 2048> table = [] {
        std::array<Twiddle, 2048> t{};
        for (uint32_t j = 0; j < 2048; ++j) {
            const double ang = kPi * static_cast<double>(j) / 4096.0;
            t[j].c = static_cast<float>(runtime::cos(ang));
            t[j].s = static_cast<float>(-runtime::sin(ang));
        }

        return t;
    }();

    return table;
}

struct PermTable {
    std::array<uint16_t, 1024> p{};
};

[[nodiscard]] const PermTable& perm_table() noexcept {
    static const PermTable t = [] {
        PermTable pt{};
        pt.p[1] = 0;
        pt.p[2] = 0;
        pt.p[3] = 4;

        for (size_t sz = 4; sz <= 512; sz <<= 1) {
            uint16_t* cur = pt.p.data() + sz;
            const uint16_t* prev2 = pt.p.data() + (sz >> 1);
            const uint16_t* prev4 = pt.p.data() + (sz >> 2);

            for (size_t k = 0; k < (sz >> 1); ++k) {
                cur[2 * k] = prev2[k];
            }

            for (size_t j = 0; j < (sz >> 2); ++j) {
                cur[(4 * j + 1) & (sz - 1)] = static_cast<uint16_t>(2 * sz + prev4[j]);
                cur[(4 * j - 1) & (sz - 1)] = static_cast<uint16_t>(3 * sz + prev4[j]);
            }
        }

        return pt;
    }();

    return t;
}

// ---------------------------------------------------------------------------
// Forward transforms (scalar float32).
// ---------------------------------------------------------------------------

// Radix-4 initial split-radix merge.
void radix4_init(
    float* out,
    const float* A,
    const float* B,
    const float* C,
    const float* D,
    uint32_t start,
    uint32_t end,
    const uint16_t* P) noexcept {
    for (uint32_t j = start; j < end; ++j) {
        const float ar = A[2 * j];
        const float ai = A[2 * j + 1];
        const float br = B[2 * j];
        const float bi = B[2 * j + 1];
        const float cr = C[2 * j];
        const float ci = C[2 * j + 1];
        const float dr = D[2 * j];
        const float di = D[2 * j + 1];

        const float ac_r = cr + ar;
        const float ac_i = ci + ai;
        const float acm_r = ar - cr;
        const float acm_i = ai - ci;
        const float db_r = dr + br;
        const float db_i = di + bi;
        const float bd_r = br - dr;
        const float bd_i = bi - di;

        // t = conj(swap(B-D)) = (bd_i, -bd_r)
        const float t_r = bd_i;
        const float t_i = -bd_r;

        const uint32_t o = static_cast<uint32_t>(P[j]) * 2u;

        out[o + 0] = db_r + ac_r;
        out[o + 1] = db_i + ac_i;
        out[o + 2] = t_r + acm_r;
        out[o + 3] = t_i + acm_i;
        out[o + 4] = ac_r - db_r;
        out[o + 5] = ac_i - db_i;
        out[o + 6] = acm_r - t_r;
        out[o + 7] = acm_i - t_i;
    }
}

// Two-radix-2 initial split-radix merge.
void radix2_init(
    float* out,
    const float* A,
    const float* B,
    const float* C,
    const float* D,
    uint32_t start,
    uint32_t end,
    const uint16_t* P) noexcept {
    for (uint32_t j = start; j < end; ++j) {
        const float ar = A[2 * j];
        const float ai = A[2 * j + 1];
        const float br = B[2 * j];
        const float bi = B[2 * j + 1];
        const float cr = C[2 * j];
        const float ci = C[2 * j + 1];
        const float dr = D[2 * j];
        const float di = D[2 * j + 1];

        const uint32_t o = static_cast<uint32_t>(P[j]) * 2u;

        out[o + 0] = ar + cr;
        out[o + 1] = ai + ci;
        out[o + 2] = ar - cr;
        out[o + 3] = ai - ci;
        out[o + 4] = br + dr;
        out[o + 5] = bi + di;
        out[o + 6] = dr - br;
        out[o + 7] = di - bi;
    }
}

// Top-level initial split-radix stage.
void fft_raw_stage(float* out, const float* in, uint32_t M) noexcept {
    const uint32_t q = M >> 2;
    const uint16_t* P = perm_table().p.data() + q;

    const uint32_t split1 = (q / 3u) + 1u;
    const uint32_t split2 = q - split1 + 1u;

    const float* A0 = in;
    const float* B0 = in + 2u * q;
    const float* C0 = in + 4u * q;
    const float* D0 = in + 6u * q;

    radix4_init(out, A0, D0, C0, B0, 0u, split1, P);
    radix2_init(out, A0, B0, C0, D0, split1, split2, P);
    radix4_init(out, D0, C0, B0, A0, split2, q, P);
}

// One forward split-radix butterfly (base, m).
void fft_pass(float* buf, uint32_t base, uint32_t m) noexcept {
    const auto& tws = twiddle_table();
    const uint32_t step = 2048u / m;

    for (uint32_t j = 0; j < m; ++j) {
        const Twiddle tw = tws[static_cast<size_t>(j) * step];
        const float c = tw.c;
        const float ws = tw.s;

        const float* p0 = buf + 2u * (base + j);
        const float* p1 = buf + 2u * (base + m + j);
        const float* p2 = buf + 2u * (base + 2u * m + j);
        const float* p3 = buf + 2u * (base + 3u * m + j);

        const float x0r = p0[0];
        const float x0i = p0[1];
        const float x1r = p1[0];
        const float x1i = p1[1];
        const float x2r = p2[0];
        const float x2i = p2[1];
        const float x3r = p3[0];
        const float x3i = p3[1];

        const float a_r = (c * x3r) - (ws * x3i);
        const float a_i = (c * x3i) + (ws * x3r);
        const float b_r = (c * x2i) - (ws * x2r);
        const float b_i = (c * x2r) + (ws * x2i);

        const float t_r = b_i + a_r;
        const float t_i = b_r + a_i;
        const float u_r = a_i - b_r;
        const float u_i = a_r - b_i;

        float* q0 = buf + 2u * (base + j);
        float* q1 = buf + 2u * (base + m + j);
        float* q2 = buf + 2u * (base + 2u * m + j);
        float* q3 = buf + 2u * (base + 3u * m + j);

        q0[0] = x0r + t_r;
        q0[1] = x0i + t_i;
        q1[0] = x1r + u_r;
        q1[1] = x1i - u_i;
        q2[0] = x0r - t_r;
        q2[1] = x0i - t_i;
        q3[0] = x1r - u_r;
        q3[1] = x1i + u_i;
    }
}

// Recursive post-order schedule.
void fft_rec(float* buf, uint32_t size) noexcept {
    const uint32_t q = size >> 2;

    if (size > 256u) {
        fft_rec(buf, 2u * q);
        fft_rec(buf + 4u * q, q);
        fft_rec(buf + 6u * q, q);
        fft_pass(buf, 0u, q);
    } else {
        for (const PlanOp& op : kFftPlan) {
            fft_pass(buf, op.base, op.m);

            if (op.m >= q) {
                break;
            }
        }
    }
}

// Real-FFT post-twiddle unpack (in place).
void fft_real_unpack(float* buf, uint32_t q) noexcept {
    const uint32_t M = 2u * q;
    const auto& tws = twiddle_table();
    const uint32_t step = 2048u / q;

    for (uint32_t k = 1; k < q; ++k) {
        const Twiddle tw = tws[static_cast<size_t>(k) * step];
        const float c = tw.c;
        const float s = tw.s;

        const float fr = buf[2u * k];
        const float fi = buf[2u * k + 1u];
        const float br = buf[2u * (M - k)];
        const float bi = buf[2u * (M - k) + 1u];

        const float d_re = (br - fr) * 0.5f;
        const float d_im = (bi + fi) * 0.5f;
        const float t_re = (c * d_re) - (s * d_im);
        const float t_im = (c * d_im) + (s * d_re);
        const float e_re = fr + d_re;
        const float e_im = fi - d_im;

        buf[2u * k] = t_im + e_re;
        buf[2u * k + 1u] = t_re + e_im;
        buf[2u * (M - k)] = e_re - t_im;
        buf[2u * (M - k) + 1u] = t_re - e_im;
    }
}

// DCT-II pre-pack (even samples ascending, odd descending).
void fft_dct_pack(const float* in, float* out, uint32_t N) noexcept {
    for (uint32_t i = 0; i < N; i += 8u) {
        const uint32_t base = i >> 1;

        out[base + 0] = in[i + 0];
        out[base + 1] = in[i + 2];
        out[base + 2] = in[i + 4];
        out[base + 3] = in[i + 6];

        const uint32_t p = N - 4u - base;

        out[p + 0] = in[i + 7];
        out[p + 1] = in[i + 5];
        out[p + 2] = in[i + 3];
        out[p + 3] = in[i + 1];
    }
}

// Final DCT-II post-twiddle.
void fft_dct_final(const float* in, float* out, uint32_t N) noexcept {
    const auto& tws = twiddle_table();
    const uint32_t step = 2048u / N;
    const float c7071 = std::bit_cast<float>(0x3f3504f3u);  // cos(pi/4) float32

    out[0] = in[0];
    out[N >> 1] = in[1] * c7071;

    for (uint32_t j = 1; j < (N >> 1); ++j) {
        const Twiddle tw = tws[static_cast<size_t>(j) * step];
        const float re = in[2u * j];
        const float im = in[2u * j + 1u];

        out[j] = (tw.c * re) + (tw.s * im);
        out[N - j] = (tw.c * im) - (tw.s * re);
    }
}

// Forward real FFT: output in decoder z layout (unscaled).
void rfft_forward(const float* in, float* out, uint32_t N) noexcept {
    const uint32_t M = N >> 1;

    fft_raw_stage(out, in, M);
    fft_rec(out, M);

    const float a0 = out[0];
    const float a1 = out[1];

    out[0] = a1 + a0;
    out[1] = a0 - a1;

    fft_real_unpack(out, N >> 2);
}

// Forward DCT-II (unnormalized; out[0] = sum x, out[k] = unnormalized coeff).
void dct_forward(const float* in, float* out, uint32_t N) noexcept {
    std::vector<float> packed(N, 0.0f);
    std::vector<float> work(N, 0.0f);

    fft_dct_pack(in, packed.data(), N);
    const uint32_t M = N >> 1;

    fft_raw_stage(work.data(), packed.data(), M);
    fft_rec(work.data(), M);

    const float a0 = work[0];
    const float a1 = work[1];

    work[0] = a1 + a0;
    work[1] = a0 - a1;

    fft_real_unpack(work.data(), N >> 2);
    fft_dct_final(work.data(), out, N);
}

// ---------------------------------------------------------------------------
// Encoder analysis / quantization helpers.
// ---------------------------------------------------------------------------

[[nodiscard]] inline float spread_k(int32_t off) noexcept {
    return spread_kernel()[static_cast<size_t>(off + 3)];
}

void spread_42(const float* src, float* dst, uint32_t n) noexcept {
    std::fill(dst, dst + n, 0.0f);

    for (uint32_t i = 0; i < n; ++i) {
        const float si = src[i];
        for (int32_t off = -3; off <= 7; ++off) {
            const int32_t j = static_cast<int32_t>(i) + off;
            if (j >= 0 && static_cast<uint32_t>(j) < n) {
                dst[j] = dst[j] + (si * spread_k(off));
            }
        }
    }
}

void write_float29(BitWriter& bw, float value) noexcept {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const bool neg = (bits & 0x80000000u) != 0u;
    const float mag = std::fabs(value);
    uint32_t exp = 0;
    uint32_t mant = 0;

    if (mag != 0.0f) {
        const double ad = static_cast<double>(mag);
        const double fl = std::floor(ad);
        const int64_t fli = static_cast<int64_t>(fl);

        if (fli != 0) {
            const uint32_t v = static_cast<uint32_t>(fli);
            exp = 32u - static_cast<uint32_t>(std::countl_zero(v));
        }

        const uint32_t shift = (23u - exp) & 31u;
        const int32_t factor_i = static_cast<int32_t>(uint32_t{1} << shift);
        const double scaled = ad * static_cast<double>(factor_i);
        mant = static_cast<uint32_t>(static_cast<int64_t>(scaled));
    }

    uint32_t packed = ((mant << 5) | exp) & 0x1fffffffu;
    if (neg) {
        packed |= 0x10000000u;
    }

    bw.write_bits(packed, 29u);
}

}  // namespace

Expected<BinkAudioEncoder> BinkAudioEncoder::create(BinkAudioEncoderOptions options) {
    if (options.sample_rate == 0 || (options.channels != 1 && options.channels != 2)) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Invalid Bink Audio sample rate or channel count."});
    }

    const uint32_t flags_in = options.flags;
    bool is_dct = (flags_in & audio_flags::kDCT) != 0;
    if ((flags_in & audio_flags::kVersion2) != 0) {
        is_dct = true;
    }
    const bool is_v2 = (flags_in & audio_flags::kVersion2) != 0;

    uint32_t flen = 2048;
    if (options.sample_rate < 22050u) {
        flen = 512;
    } else if (options.sample_rate < 44100u) {
        flen = 1024;
    }

    const uint32_t channels = options.channels;
    const uint32_t eff_freq = is_dct ? options.sample_rate : options.sample_rate * channels;
    const uint32_t eff_len = is_dct ? flen : flen * channels;
    const uint32_t eff_ch = is_dct ? channels : 1u;

    const uint32_t half_freq = (eff_freq + 1u) >> 1;
    uint32_t nb = 0;
    while (nb < 25u && kBandTopFreq[nb] < half_freq) {
        ++nb;
    }

    std::array<uint32_t, 26> bands{};
    for (uint32_t i = 0; i < nb; ++i) {
        // Unlike in the decoder, bands may start at 0. The low ones are empty
        // at very high rates.
        bands[i] = static_cast<uint32_t>(
            (static_cast<uint64_t>(kBandTopFreq[i]) * (eff_len >> 1)) / half_freq);
    }

    bands[nb] = eff_len >> 1;

    const float channel_scale =
        is_dct ? 1.0f : static_cast<float>(1.0 / static_cast<double>(channels));
    std::vector<float> curve(eff_len, 0.0f);

    for (uint32_t i = 0; i < eff_len; ++i) {
        const uint32_t f = static_cast<uint32_t>((static_cast<uint64_t>(i) * half_freq) / eff_len);
        const float tf = static_cast<float>(f);
        float t = tf / 1000.0f;
        t = t * channel_scale;

        const float a = t - 3.299999952316284f;
        const float earg = (a * -0.6000000238418579f) * a;
        const float expf = static_cast<float>(runtime::exp(static_cast<double>(earg)));
        const float term1 = expf * -6.5f;
        const float powf_ =
            static_cast<float>(runtime::pow(static_cast<double>(t), -0.800000011920929));
        const float term2 = powf_ * 3.640000104904175f;

        float t4 = t * 0.0010000000474974513f;
        t4 = t4 * t;
        t4 = t4 * t;
        t4 = t4 * t;
        float val = term1 + term2;
        val = val + t4;
        curve[i] = val;
    }

    std::array<float, 25> cb{};
    for (uint32_t b = 0; b < nb; ++b) {
        float mn = 1000.0f;
        for (uint32_t i = 2u * bands[b]; i < 2u * bands[b + 1u]; ++i) {
            const float v = curve[i];
            mn = (v < mn) ? v : mn;  // SSE minss(v, mn)
        }

        cb[b] = mn;
    }

    BinkAudioEncoder enc;
    enc.sample_rate_ = options.sample_rate;
    enc.channels_ = channels;
    enc.flags_ = flags_in | (is_dct ? audio_flags::kDCT : 0u);
    enc.level_ = options.level;
    enc.frame_len_ = flen;
    enc.eff_len_ = eff_len;
    enc.eff_ch_ = eff_ch;
    enc.num_bands_ = nb;
    enc.is_dct_ = is_dct;
    enc.is_v2_ = is_v2;
    enc.scale_ = static_cast<float>(1.0 / std::sqrt(static_cast<double>(eff_len)));

    enc.bands_ = bands;
    enc.cb_ = cb;
    enc.curve_ = std::move(curve);

    const size_t B = eff_len >> 1;
    enc.state_x_.assign(B, 0.0f);
    enc.state_a1_.assign(B, 0.0f);
    enc.state_a2_.assign(B, 0.0f);
    enc.state_a3_.assign(B, 0.0f);

    return enc;
}

void BinkAudioEncoder::reset() noexcept {
    std::fill(state_x_.begin(), state_x_.end(), 0.0f);
    std::fill(state_a1_.begin(), state_a1_.end(), 0.0f);
    std::fill(state_a2_.begin(), state_a2_.end(), 0.0f);
    std::fill(state_a3_.begin(), state_a3_.end(), 0.0f);
}

Expected<std::vector<uint8_t>> BinkAudioEncoder::encode_frame(
    std::span<const int16_t> pcm_interleaved) const {
    if (frame_len_ == 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidState, "Audio encoder was not initialized."});
    }

    const size_t expected = static_cast<size_t>(frame_len_) * channels_;
    if (pcm_interleaved.size() != expected) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Audio frame has the wrong number of samples."});
    }

    const auto& undec = undecibel_table();
    const uint32_t nb = num_bands_;
    const float level_f = static_cast<float>(level_);
    const float level10 = level_f * 10.0f;
    const uint32_t N = eff_len_;
    const uint32_t B = N >> 1;
    const float vpos = is_dct_ ? 12.0f : 12.0f * static_cast<float>(channels_);

    BitWriter bw;
    if (is_dct_) {
        bw.write_bits(0u, 2u);
    }

    std::vector<float> x(N, 0.0f);
    std::vector<float> xa(N, 0.0f);
    std::vector<float> z(N, 0.0f);
    std::vector<float> raw(N, 0.0f);

    std::vector<float> m2(B, 0.0f);
    std::vector<float> phase(B, 0.0f);

    std::vector<float> eband(nb, 0.0f);
    std::vector<float> tband(nb, 0.0f);
    std::vector<float> mb(nb, 0.0f);
    std::vector<float> tb(nb, 0.0f);
    std::vector<float> cvals(nb, 0.0f);
    std::vector<uint32_t> qidx(nb, 0u);

    std::vector<int16_t> mags(static_cast<size_t>(N), 0);

    for (uint32_t c = 0; c < eff_ch_; ++c) {
        if (is_dct_) {
            for (uint32_t i = 0; i < frame_len_; ++i) {
                x[i] = static_cast<float>(pcm_interleaved[static_cast<size_t>(i) * channels_ + c]);
            }
        } else {
            for (uint32_t i = 0; i < N; ++i) {
                x[i] = static_cast<float>(pcm_interleaved[i]);
            }
        }

        // Analysis FFT with RAD's effective zero-edge window.
        std::copy(x.begin(), x.end(), xa.begin());
        const uint32_t L = N >> 5;
        if (L > 0) {
            std::fill_n(xa.begin(), L, 0.0f);
            std::fill(xa.end() - static_cast<std::ptrdiff_t>(L), xa.end(), 0.0f);
        }

        rfft_forward(xa.data(), z.data(), N);
        for (uint32_t i = 0; i < N; ++i) {
            z[i] = z[i] * scale_;
        }

        m2[0] = 1.0f;
        phase[0] = 0.0f;
        for (uint32_t i = 1; i < B; ++i) {
            const float re = z[2u * i];
            const float im = z[2u * i + 1u];
            const float v = (im * im) + (re * re);
            if (v > 0.0005000000237487257f) {
                m2[i] = v;
                const float nim = -im;
                phase[i] = static_cast<float>(
                    runtime::atan2(static_cast<double>(nim), static_cast<double>(re)));
            } else {  // a silent bin still has some power
                m2[i] = 0.0005000000237487257f;
                phase[i] = 0.0f;
            }
        }

        // Band energy sums E[b] (sequential float32 accumulation).
        for (uint32_t b = 0; b < nb; ++b) {
            const uint32_t lo = bands_[b];
            const uint32_t hi = std::min<uint32_t>(bands_[b + 1u], B);

            float acc = 0.0f;
            for (uint32_t i = lo; i < hi; ++i) {
                acc = acc + m2[i];
            }

            eband[b] = acc;
        }

        // Shared tonal state update and band T[b].
        for (uint32_t b = 0; b < nb; ++b) {
            const uint32_t lo = bands_[b];
            const uint32_t hi = std::min<uint32_t>(bands_[b + 1u], B);
            float sum_mag = 0.0f;
            float sum_val = 0.0f;

            for (uint32_t i = lo; i < hi; ++i) {
                const float mag = static_cast<float>(std::sqrt(static_cast<double>(m2[i])));
                const float old_x = state_x_[i];
                const float old_a1 = state_a1_[i];
                const float old_a2 = state_a2_[i];
                const float old_a3 = state_a3_[i];
                const float ph = phase[i];

                const float p1 = (old_x + old_x) - old_a2;
                const float p2 = (old_a1 + old_a1) - old_a3;

                state_a2_[i] = old_x;
                state_a3_[i] = old_a1;
                state_x_[i] = mag;
                state_a1_[i] = ph;

                const float t1 = p1 - mag;
                const float t2 = p2 - ph;
                const float den_d = std::fabs(static_cast<double>(p1)) + static_cast<double>(mag);
                const float den = static_cast<float>(den_d);
                const float sumsq = (t2 * t2) + (t1 * t1);

                float ratio;
                if (den >= 2.5f) {
                    const double num = std::sqrt(static_cast<double>(sumsq));
                    ratio = static_cast<float>(num / static_cast<double>(den));
                } else {
                    ratio = 0.5f;
                }
                if (ratio < 0.05000000074505806f) {
                    ratio = 0.05000000074505806f;
                }
                if (ratio > 0.5f) {
                    ratio = 0.5f;
                }

                const float logf = static_cast<float>(
                    runtime::log(static_cast<double>(ratio)) * -0.4300000071525574);
                const float val = (logf - 0.28999999165534973f) * mag;
                sum_mag = sum_mag + mag;
                sum_val = sum_val + val;
            }

            const float count_cmp = static_cast<float>(hi - lo) * 2.5f;
            float avg;
            if (count_cmp > sum_mag) {
                avg = 0.0f;
            } else {
                avg = sum_val / sum_mag;
            }

            float acc = 0.0f;
            for (uint32_t i = lo; i < hi; ++i) {
                acc = acc + (avg * m2[i]);
            }

            tband[b] = acc;
        }

        spread_42(eband.data(), mb.data(), nb);
        spread_42(tband.data(), tb.data(), nb);

        // Threshold curve c[b].
        for (uint32_t b = 0; b < nb; ++b) {
            float t;
            if (mb[b] > 0.0005000000237487257f) {
                const float ratio = tb[b] / mb[b];
                if (ratio >= 0.0f) {
                    const float lim = 1.0f;
                    t = (lim < ratio) ? lim : ratio;  // minss(1.0, ratio)
                } else {
                    t = 0.0f;
                }
            } else {
                t = 0.0f;
            }

            float v = (static_cast<float>(b) + 15.0f) * t;
            v = v + (1.0f - t) * 6.0f;
            v = v + vpos;
            if (b < 8u) {
                v = v + vpos;
            }
            v = v - (level_f + level_f);
            if (v < 0.0f) {
                v = 0.0f;
            }

            cvals[b] = v;
        }

        // Raw forward transform and scaling.
        if (is_dct_) {
            dct_forward(x.data(), raw.data(), frame_len_);
            raw[0] = raw[0] * 0.5f;
        } else {
            rfft_forward(x.data(), raw.data(), N);
        }

        for (uint32_t i = 0; i < N; ++i) {
            raw[i] = raw[i] * scale_;
        }

        // Quantizer index search per band.
        for (uint32_t b = 0; b < nb; ++b) {
            const uint32_t lo = bands_[b];
            const uint32_t hi = bands_[b + 1u];
            float sumsq = 0.0f;
            float maxabs = 0.0f;

            for (uint32_t i = lo; i < hi; ++i) {
                const float a0 = raw[2u * i];
                const float a1 = raw[2u * i + 1u];
                const float p = (a1 * a1) + (a0 * a0);
                sumsq = sumsq + p;
                const float aa0 = std::fabs(a0);
                if (aa0 > maxabs) {
                    maxabs = aa0;
                }
                const float aa1 = std::fabs(a1);
                if (aa1 > maxabs) {
                    maxabs = aa1;
                }
            }

            int32_t qc = 94;
            while (qc > 0) {
                if (maxabs >= undec[static_cast<size_t>(qc)]) {
                    break;
                }
                const int32_t edx = qc - 1;
                if (maxabs >= undec[static_cast<size_t>(edx)]) {
                    qc = edx;
                    break;
                }
                qc -= 2;
            }
            if (qc < 0) {
                qc = 0;
            }

            const float exp_arg = cvals[b] * 0.10000000149011612f;
            const float powv = static_cast<float>(runtime::pow(10.0, static_cast<double>(exp_arg)));
            float target = sumsq / powv;
            target = (target * 1.0000000116860974e-07f) + target;

            int32_t loq = 0;
            int32_t hiq = qc + 2;
            int32_t mid = (loq + hiq) >> 1;
            int32_t res = 0;
            float besterr = 0.0f;

            while (true) {
                const float step = undec[static_cast<size_t>(mid)];
                const float inv = static_cast<float>(1.0 / static_cast<double>(step));
                float err = 0.0f;

                for (uint32_t i = lo; i < hi; ++i) {
                    for (int comp = 0; comp < 2; ++comp) {
                        const float ax = std::fabs(raw[2u * i + static_cast<uint32_t>(comp)]);
                        const float v = (ax * inv) + 0.5f;
                        const float vf = static_cast<float>(std::floor(static_cast<double>(v)));
                        float mf = vf;
                        if (mf > 32767.0f) {
                            mf = 32767.0f;
                        }
                        const float d = (mf * step) - ax;
                        err = (d * d) + err;
                    }
                }

                if (target < err) {
                    hiq = mid;
                } else {
                    if (err >= besterr) {
                        besterr = err;
                        res = mid;
                    }
                    loq = mid;
                }

                const int32_t next = (hiq + loq) >> 1;
                if (next == mid) {
                    break;
                }
                mid = next;
            }

            uint32_t q = static_cast<uint32_t>(res);
            // Update of the absolute threshold of hearing.
            if (q < 255u) {
                const float qf = static_cast<float>(q);
                const float lhs = level_f + cb_[b];
                const float rhs = qf * 0.6639999747276306f;
                if (lhs > rhs) {
                    const float est = (lhs + 0.3319000005722046f) / 0.6639999747276306f;
                    q = std::min(static_cast<uint32_t>(static_cast<int64_t>(est)), 255u);
                }
            }

            qidx[b] = q;
        }

        // Write c0/c1 and qidx.
        write_float29(bw, raw[0]);
        write_float29(bw, raw[1]);

        const uint32_t qbits = is_v2_ ? 7u : 8u;
        for (uint32_t b = 0; b < nb; ++b) {
            uint32_t q = qidx[b];
            if (is_v2_ && q > 95u) {
                q = 95u;
            }
            bw.write_bits(q, qbits);
        }

        // Deadzone quantization.
        std::fill(mags.begin(), mags.end(), int16_t{0});

        for (uint32_t b = 0; b < nb; ++b) {
            const uint32_t lo = 2u * bands_[b];
            const uint32_t hi = 2u * bands_[b + 1u];
            const float inv_step = 1.0f / extended_undecibel(qidx[b]);

            for (uint32_t j = std::max<uint32_t>(lo, 2u); j < hi; ++j) {
                const float coeff = raw[j];
                const float c2 = coeff * coeff;
                float ex = curve_[j];
                if (b >= 8u) {
                    ex = level10 + ex;
                }
                ex = ex * 0.10000000149011612f;
                const float thr = static_cast<float>(runtime::pow(10.0, static_cast<double>(ex)));

                if (c2 < thr) {
                    mags[j] = 0;
                    continue;
                }

                const double qd =
                    static_cast<double>(std::fabs(coeff)) * static_cast<double>(inv_step) + 0.5;
                const float qf = static_cast<float>(qd);
                const double flo = std::floor(static_cast<double>(qf));
                float mf = static_cast<float>(flo);
                if (mf > 32767.0f) {
                    mf = 32767.0f;
                }
                if (coeff < 0.0f) {
                    mf = std::bit_cast<float>(std::bit_cast<uint32_t>(mf) ^ 0x80000000u);
                }
                const int32_t m = static_cast<int32_t>(mf);
                mags[j] = static_cast<int16_t>(m);
            }
        }

        // Run partition over coefficients j=2..N-1 (blocks of 8).
        const uint32_t ncoeff = N - 2u;
        const uint32_t nblocks = (ncoeff + 7u) >> 3;
        std::vector<uint8_t> widths(nblocks, 0u);

        for (uint32_t bl = 0; bl < nblocks; ++bl) {
            const uint32_t st = 2u + 8u * bl;
            const uint32_t en = std::min<uint32_t>(N, st + 8u);
            uint32_t w = 0;

            for (uint32_t j = st; j < en; ++j) {
                int32_t m = mags[j];
                if (m < 0) {
                    m = -m;
                }
                const uint32_t bw_ =
                    static_cast<uint32_t>(std::bit_width(static_cast<uint32_t>(m)));
                if (bw_ > w) {
                    w = bw_;
                }
            }

            widths[bl] = static_cast<uint8_t>(w);
        }

        uint32_t ptr = 0;
        while (ptr < nblocks) {
            const uint32_t w = widths[ptr];
            const uint32_t rem = nblocks - ptr;
            uint32_t best_len = 1;
            int32_t best_code = -1;

            if (rem >= 2u) {
                uint32_t prev = 1;
                for (int32_t code = 0; code < 16; ++code) {
                    const uint32_t tab = kAudRleLens[static_cast<size_t>(code)];
                    const uint32_t cand = std::min(tab, rem);
                    if (prev < cand) {
                        bool allsame = true;
                        for (uint32_t k = prev; k < cand; ++k) {
                            if (widths[ptr + k] != w) {
                                allsame = false;
                                break;
                            }
                        }

                        if (!allsame) {
                            break;
                        }
                    }

                    best_len = cand;
                    best_code = code;
                    if (tab >= rem) {
                        break;
                    }
                    prev = cand;
                }
            }

            const uint32_t start = 2u + 8u * ptr;
            const uint32_t wire_len = 8u * best_len;
            const uint32_t count = std::min<uint32_t>(wire_len, N - start);
            const bool is_rle = best_code >= 0;

            bw.write_bit(is_rle);
            if (is_rle) {
                bw.write_bits(static_cast<uint32_t>(best_code), 4u);
            }
            bw.write_bits(w, 4u);
            if (w != 0u) {
                if (!is_v2_) {
                    for (uint32_t t = 0; t < count; ++t) {
                        const int16_t sv = mags[start + t];
                        const uint32_t mag = static_cast<uint32_t>(sv < 0 ? -sv : sv);
                        bw.write_bits(mag, w);
                        if (mag != 0u) {
                            bw.write_bit(sv < 0);
                        }
                    }
                } else {
                    for (uint32_t t = 0; t < count; ++t) {
                        const int16_t sv = mags[start + t];
                        const uint32_t mag = static_cast<uint32_t>(sv < 0 ? -sv : sv);
                        bw.write_bits(mag, w);
                    }
                    for (uint32_t t = 0; t < count; ++t) {
                        const int16_t sv = mags[start + t];
                        if (sv != 0) {
                            bw.write_bit(sv < 0);
                        }
                    }
                }
            }

            ptr += best_len;
        }
    }

    return bw.finish(false);
}

uint64_t BinkAudioEncoder::stream_bytes(
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t video_frame_count) const noexcept {
    if (fps_num == 0) {
        return 0;
    }

    const uint64_t byte_rate = 2u * sample_rate_ * channels_;

    return (byte_rate * fps_den * video_frame_count / fps_num + 3u) & ~uint64_t{3};
}

Expected<std::vector<BinkAudioChunk>> BinkAudioEncoder::encode_stream(
    const BinkAudioReader& read,
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t video_frame_count) const {
    if (frame_len_ == 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidState, "Audio encoder was not initialized."});
    }
    if (fps_num == 0 || fps_den == 0) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Invalid frame rate."});
    }

    const uint32_t byte_rate = 2u * sample_rate_ * channels_;
    const uint32_t preload = (3u * byte_rate) >> 2;
    const uint32_t hop_bytes = output_bytes_per_frame();
    const size_t hop = hop_bytes / 2u;
    std::vector<int16_t> window(static_cast<size_t>(frame_len_) * channels_);
    const size_t overlap = window.size() - hop;

    std::vector<BinkAudioChunk> chunks(video_frame_count);
    uint64_t remaining = stream_bytes(fps_num, fps_den, video_frame_count);
    uint64_t encoded = 0;  // bytes the blocks so far play
    uint64_t taken = 0;
    uint64_t played = 0;  // bytes read, and those covered by a block
    bool first = true;

    for (uint32_t vf = 0; vf < video_frame_count; ++vf) {
        const uint64_t due = static_cast<uint64_t>(byte_rate) * vf * fps_den / fps_num + preload;
        if (due <= encoded || remaining == 0) {
            continue;
        }

        const auto too_long = [] {
            return std::unexpected(
                Error{
                    ErrorCode::InvalidArgument,
                    "The frame rate is too low: the sound of a frame would take up more than 4 "
                    "GB."});
        };

        // Without waiting for it if even blocks of 16 bytes are too much.
        if (std::min(due - encoded, remaining) / hop_bytes * 16u > UINT32_MAX) {
            return too_long();
        }

        BinkAudioChunk& chunk = chunks[vf];
        chunk.data.resize(4u);
        const uint64_t before = encoded;
        bool dry = false;

        while (due > encoded && remaining != 0) {
            const std::span<int16_t> fresh =
                first ? std::span<int16_t>(window) : std::span<int16_t>(window).subspan(overlap);
            size_t got = std::min(read(fresh), fresh.size());

            if (got < fresh.size()) {
                // Silence, but no more than the clip still plays; the window
                // repeats the last sample behind it.
                const size_t silent =
                    static_cast<size_t>(std::min<uint64_t>(remaining / 2u, fresh.size()));
                if (silent > got) {
                    std::fill(
                        fresh.begin() + static_cast<ptrdiff_t>(got),
                        fresh.begin() + static_cast<ptrdiff_t>(silent),
                        int16_t{0});
                    got = silent;
                }
                dry = got < fresh.size();
            }

            const size_t filled = (got + (first ? 0u : overlap)) / eff_ch_ * eff_ch_;
            first = false;

            for (size_t i = filled; i < window.size() && filled != 0; ++i) {
                window[i] = window[i - eff_ch_];
            }

            auto packed = encode_frame(window);
            if (!packed) {
                return std::unexpected(packed.error());
            }
            if (chunk.data.size() + packed->size() > UINT32_MAX - 4u) {
                return too_long();
            }
            chunk.data.insert(chunk.data.end(), packed->begin(), packed->end());
            chunk.read_bytes += static_cast<uint32_t>(got * 2u);
            taken += got * 2u;

            std::copy(window.begin() + static_cast<ptrdiff_t>(hop), window.end(), window.begin());

            const uint64_t covered = std::min<uint64_t>(taken - played, hop_bytes);
            played += covered;
            const uint64_t block = std::min(covered, remaining);
            encoded += block;
            remaining -= block;
            if (dry) {
                remaining = 0;
            }
        }

        chunk.unpacked_bytes =
            static_cast<uint32_t>(encoded - before);  // RAD also drops the high bits
        chunk.is_last = remaining == 0;

        for (size_t i = 0; i < 4; ++i) {
            chunk.data[i] = static_cast<uint8_t>(chunk.unpacked_bytes >> (8 * i));
        }
    }

    return chunks;
}

Expected<std::vector<BinkAudioChunk>> BinkAudioEncoder::encode_stream(
    std::span<const int16_t> pcm_interleaved,
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t video_frame_count) const {
    const auto read = [rest = pcm_interleaved](std::span<int16_t> out) mutable {
        const size_t n = std::min(out.size(), rest.size());

        std::copy_n(rest.begin(), n, out.begin());
        rest = rest.subspan(n);

        return n;
    };

    return encode_stream(read, fps_num, fps_den, video_frame_count);
}

}  // namespace bink2
