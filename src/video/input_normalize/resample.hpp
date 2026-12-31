#pragma once

// Resampling kernels, axes and the shared row/column resampler used by RAD's
// geometry and smooth stages.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2::input_normalize_detail {

// RAD resamples with stb_image_resize2. An axis lists the first input pixel and the
// weights for every output row or column.
class ResampleAxis {
public:
    void reserve(size_t outputs) {
        first_.reserve(outputs);
        begin_.reserve(outputs + 1);
    }

    void add(int32_t first, std::span<const float> weights) {
        first_.push_back(static_cast<size_t>(first));
        weights_.insert(weights_.end(), weights.begin(), weights.end());
        begin_.push_back(weights_.size());
        most_ = std::max(most_, weights.size());
    }

    [[nodiscard]] size_t size() const noexcept {
        return first_.size();
    }

    [[nodiscard]] size_t first(size_t output) const noexcept {
        return first_[output];
    }

    [[nodiscard]] std::span<const float> weights(size_t output) const noexcept {
        return {weights_.data() + begin_[output], begin_[output + 1] - begin_[output]};
    }

    // The highest number of weights that an output has.
    [[nodiscard]] size_t most() const noexcept {
        return most_;
    }

    // The pixels that stb_image_resize2 really reads from a row. Up to 17
    // weights, its functions take as many pixels for every output, and with more, they go on
    // in steps of four. The weights for the additional ones are zero, but zero times
    // infinity isn't.
    [[nodiscard]] ResampleAxis widened(size_t inputs) const {
        const size_t rest = most_ % 4u;
        const auto read = [&](size_t used) {
            if (most_ <= 17) {
                return most_;
            }
            return std::max<size_t>(used > rest ? (used - rest + 3u) / 4u * 4u : 0u, 8u) + rest;
        };
        ResampleAxis wide;
        wide.reserve(size());
        std::vector<float> all;

        for (size_t i = 0; i < size(); ++i) {
            const std::span<const float> own = weights(i);
            size_t count = read(own.size());
            size_t before = 0;

            if (first_[i] + count > inputs) {  // not beyond the end of the row
                before = first_[i] + count - inputs;
                count = read(before + own.size());
            }
            all.assign(count, 0.0f);
            std::ranges::copy(own, all.begin() + static_cast<ptrdiff_t>(before));
            wide.add(static_cast<int32_t>(first_[i] - before), all);
        }

        return wide;
    }

private:
    std::vector<size_t> first_, begin_{0};
    std::vector<float> weights_;
    size_t most_{1};
};

void resample_columns(const float* row, const ResampleAxis& axis, float* to);

// Resamples a picture row by row, and keeps only as many rows of the input as one of the
// output needs. load(y, row) fills in a row of the input, and store(y, row) takes one of
// the output. An input row is loaded before the output row of the same number is stored,
// so that they can share their memory if the size stays.
template<typename Load, typename Store>
void resample(
    uint32_t width,
    const ResampleAxis& used_columns,
    const ResampleAxis& rows,
    bool height_first,
    const Load& load,
    const Store& store) {
    const ResampleAxis columns = used_columns.widened(width);
    const size_t in_values = size_t{4} * width;
    const size_t out_values = 4u * columns.size();
    const size_t kept_values = height_first ? in_values : out_values;
    std::vector<float> kept(kept_values * rows.most());
    std::vector<float> sums(kept_values);
    std::vector<float> other(height_first ? out_values : in_values);
    std::vector<size_t> kept_row(rows.most(), SIZE_MAX);

    const auto input = [&](size_t y) -> const float* {
        const size_t slot = y % rows.most();
        float* const values = kept.data() + slot * kept_values;

        if (kept_row[slot] == y) {
            return values;
        }
        kept_row[slot] = y;
        if (height_first) {
            load(y, values);
        } else {
            load(y, other.data());
            resample_columns(other.data(), columns, values);
        }

        return values;
    };

    for (size_t y = 0; y < rows.size(); ++y) {
        // Adds up the weighted rows from the first to the last.
        const std::span<const float> weights = rows.weights(y);
        float* const sum = sums.data();

        for (size_t k = 0; k < weights.size(); ++k) {
            const float* const from = input(rows.first(y) + k);
            const float weight = weights[k];

            if (k == 0) {
                for (size_t i = 0; i < kept_values; ++i) {
                    sum[i] = from[i] * weight;
                }
            } else {
                for (size_t i = 0; i < kept_values; ++i) {
                    sum[i] = sum[i] + from[i] * weight;
                }
            }
        }
        if (height_first) {
            resample_columns(sum, columns, other.data());
        }

        store(y, height_first ? other.data() : sum);
    }
}

// The rows of a float picture for resample(), with the colors multiplied by alpha or not.
inline auto float_rows(const float* rgba, uint32_t width, uint32_t stride, bool multiply_by_alpha) {
    return [=](size_t y, float* row) {
        std::copy_n(rgba + y * stride, size_t{4} * width, row);

        if (multiply_by_alpha) {
            for (size_t i = 0; i < size_t{4} * width; i += 4) {
                for (size_t c = 0; c < 3; ++c) {
                    row[i + c] *= row[i + 3];
                }
            }
        }
    };
}

bool resamples_height_first(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh);

ResampleAxis point_axis(uint32_t from, uint32_t to);

ResampleAxis scale_axis(uint32_t from, uint32_t to);

}  // namespace bink2::input_normalize_detail
