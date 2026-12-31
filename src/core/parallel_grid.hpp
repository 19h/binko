#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace bink2 {

// How many threads to use for so many superblocks: as many as wanted (0: as there are
// processors), but none that would have next to nothing to do.
[[nodiscard]] uint32_t threads_for(uint32_t wanted, size_t superblocks) noexcept;

// Calls work(row, column) for each cell of a grid. A row goes from left to right, and a
// cell comes after the one above it, unless its row is marked as the first of a part
// (the first row always is one).
// So the result can't depend on the threads if a cell only uses what is to the left,
// above, and above to the left of it within its part. Exceptions of work are passed on.
void for_each_cell(
    const std::vector<bool>& starts_part,
    uint32_t columns,
    uint32_t threads,
    const std::function<void(uint32_t row, uint32_t column)>& work);

}  // namespace bink2
