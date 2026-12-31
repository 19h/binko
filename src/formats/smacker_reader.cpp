// Reads Smacker files in the way RAD's player does.
#include "bink2/formats/smacker_reader.hpp"

#include "bink2/audio/audio.hpp"
#include "bink2/core/bitstream.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace bink2 {
namespace {

using Bytes = std::span<const uint8_t>;

uint32_t le32(const uint8_t* p) noexcept {
    uint32_t v;

    std::memcpy(&v, p, sizeof(v));

    return v;
}

constexpr size_t kHeaderBytes = 104;

// Files with more than this (and a fifth) are read frame by frame, smaller ones at once.
constexpr uint64_t kBufferBytes = 0x2000;

// A tree in the order of the file: the branch for 0 comes right after its node, and the
// node holds the position of the branch for 1.
class Huffman {
public:
    static constexpr uint32_t kLeaf = 1u << 31;

    // Reads the part of the tree that starts here; read_value reads the value of a leaf.
    template<class ReadValue>
    [[nodiscard]] bool read(BitReader& bits, size_t max_nodes, const ReadValue& read_value) {
        std::vector<size_t> above;  // the nodes that lead to the current one

        while (nodes_.size() < max_nodes) {
            nodes_.push_back(0);
            if (bits.read_bit() != 0) {
                if (above.size() == 64) {
                    return false;
                }
                above.push_back(nodes_.size() - 1);
                continue;
            }
            nodes_.back() = read_value() | kLeaf;
            while (!above.empty() && nodes_[above.back()] != 0) {
                above.pop_back();  // has both branches
            }
            if (above.empty()) {
                bits.skip_bits(1);
                return true;
            }
            nodes_[above.back()] = static_cast<uint32_t>(nodes_.size());
        }

        return false;
    }

    // A tree that isn't there has the value 0 only.
    [[nodiscard]] uint32_t decode(BitReader& bits) const noexcept {
        if (nodes_.empty()) {
            return 0;
        }

        size_t at = 0;
        while ((nodes_[at] & kLeaf) == 0) {
            at = bits.read_bit() != 0 ? nodes_[at] : at + 1;
        }

        return nodes_[at] & ~kLeaf;
    }

private:
    std::vector<uint32_t> nodes_;
};

[[nodiscard]] bool read_byte_tree(BitReader& bits, Huffman& tree) {
    return tree.read(bits, 512, [&bits] {
        return bits.read_bits(8);
    });
}

// The codes of the pictures have 16 bits. Three leaves stand for the last three codes.
class CodeTree {
public:
    static constexpr uint32_t kRecent = 0x10000;

    [[nodiscard]] bool read(BitReader& bits, uint32_t bytes) {
        if (bits.read_bit() == 0) {
            return true;
        }

        Huffman low;
        Huffman high;
        if (bits.read_bit() != 0 && !read_byte_tree(bits, low)) {
            return false;
        }
        if (bits.read_bit() != 0 && !read_byte_tree(bits, high)) {
            return false;
        }

        std::array<uint32_t, 3> recent{};
        for (uint32_t& code : recent) {
            code = bits.read_bits(16);
        }

        return tree_.read(bits, bytes / 4u, [&] {
            const uint32_t first = low.decode(bits);
            const uint32_t code = first | high.decode(bits) << 8;
            const auto found = std::find(recent.begin(), recent.end(), code);
            return found == recent.end()
                ? code
                : kRecent * static_cast<uint32_t>(found - recent.begin() + 1);
        });
    }

    [[nodiscard]] uint32_t decode(BitReader& bits) const noexcept {
        return tree_.decode(bits);
    }

private:
    Huffman tree_;
};

// Reads the codes of one picture.
class CodeReader {
public:
    CodeReader(const CodeTree& tree, BitReader& bits)
        : tree_(&tree)
        , bits_(&bits) {
    }

    [[nodiscard]] uint32_t next() noexcept {
        uint32_t code = tree_->decode(*bits_);
        if (code >= CodeTree::kRecent) {
            code = recent_[code / CodeTree::kRecent - 1];
        }
        if (code != recent_[0]) {
            recent_[2] = recent_[1];
            recent_[1] = recent_[0];
            recent_[0] = code;
        }

        return code;
    }

private:
    const CodeTree* tree_;
    BitReader* bits_;
    std::array<uint32_t, 3> recent_{};
};

constexpr uint32_t run_length(uint32_t code) noexcept {
    return code < 59 ? code + 1 : 128u << (code - 59);
}

// What a track says about its sound. The high bits of the rate hold the rest.
struct TrackFormat {
    uint32_t rate;
    uint32_t channels;
    uint32_t bits;
    bool is_packed;      // or plain samples
    bool is_bink_audio;  // of the packed ones
    bool has_dct;        // of Bink Audio

    explicit TrackFormat(uint32_t field) noexcept
        : rate(field & 0xFFFFFF)
        , channels((field >> 28 & 1u) + 1u)
        , bits((field >> 29 & 1u) != 0 ? 16u : 8u)
        , is_packed((field >> 31) != 0)
        , is_bink_audio((field & 0x0C000000) != 0)
        , has_dct((field & 0x04000000) != 0) {
    }
};

// Every sample is the difference to the one before it.
[[nodiscard]] std::vector<uint8_t> unpack_deltas(Bytes packed, size_t bytes) {
    BitReader bits(packed);
    if (bits.read_bit() == 0) {
        return {};
    }

    const size_t channels = bits.read_bit() + 1u;
    const size_t sample = bits.read_bit() + 1u;
    std::array<Huffman, 4> trees;  // low and high bytes, channel by channel
    for (size_t i = 0; i < channels * sample; ++i) {
        bits.skip_bits(1);
        if (!read_byte_tree(bits, trees[i])) {
            return {};
        }
    }

    bytes -= bytes % (channels * sample);
    std::array<uint32_t, 2> value{};
    for (size_t c = channels; c-- > 0;) {
        for (size_t i = 0; i < sample; ++i) {
            value[c] = value[c] << 8 | bits.read_bits(8);
        }
    }

    std::vector<uint8_t> out;
    out.reserve(bytes);
    while (out.size() < bytes) {
        for (size_t c = 0; c < channels; ++c) {
            for (size_t i = 0; i < sample; ++i) {
                out.push_back(static_cast<uint8_t>(value[c] >> (8 * i)));
            }
        }
        for (size_t c = 0; c < channels; ++c) {
            for (size_t i = 0; i < sample; ++i) {
                value[c] += trees[c * sample + i].decode(bits) << (8 * i);
            }
        }
    }

    return out;
}

}  // namespace

struct SmackerFile::Movie {
    std::vector<uint8_t> file;
    uint32_t width{0};
    uint32_t height{0};
    uint32_t frames{0};
    int32_t rate{0};        // in ms per frame, or in units of -10 us
    bool has_ring{false};   // a frame after the last one, which leads to the second
    bool has_modes{false};  // of version 4: full blocks can have a lower resolution
    std::array<uint32_t, kTracks> track_bytes{};  // at most, per frame
    std::array<uint32_t, kTracks> track_fields{};
    std::vector<uint64_t> starts;  // of the frames, and the end of the last one
    std::vector<uint8_t> kinds;  // of the frames: bit 0 for a palette, the next ones for the tracks
    size_t largest_frame{0};
    bool is_read_at_once{false};  // or frame by frame
    CodeTree mono_maps;
    CodeTree mono_colours;
    CodeTree full;
    CodeTree types;

    [[nodiscard]] Bytes frame(uint32_t i) const {
        return Bytes(file).subspan(
            static_cast<size_t>(starts[i]),
            static_cast<size_t>(starts[i + 1] - starts[i]));
    }

    [[nodiscard]] bool has_frame(uint32_t i) const noexcept {
        return starts[i + 1] <= file.size();
    }
};

Expected<SmackerFile> SmackerFile::parse(std::vector<uint8_t> file, size_t offset) {
    const auto bad = [](const char* reason) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, reason});
    };
    if (offset > file.size() || file.size() - offset < kHeaderBytes) {
        return bad("The file is too short.");
    }

    auto movie = std::make_shared<Movie>();
    movie->file = std::move(file);
    const uint8_t* const head = movie->file.data() + offset;
    const auto field = [head](size_t at) {
        return le32(head + at);
    };
    const Bytes tag(head, 4);
    movie->has_modes = tag[3] == '4';
    if (tag[0] != 'S' || tag[1] != 'M' || tag[2] != 'K' || (tag[3] != '2' && tag[3] != '4')) {
        return bad("This is not a Smacker file.");
    }
    movie->width = field(4);
    movie->height = field(8);
    movie->frames = field(12);
    movie->rate = static_cast<int32_t>(field(16));
    movie->has_ring = (field(20) & 1u) != 0;

    constexpr uint32_t kMaxSide = 0x8000;
    constexpr uint32_t kMaxTreeBytes = 0x1000000;
    const bool has_large_trees =
        std::ranges::any_of(std::array<size_t, 5>{52, 56, 60, 64, 68}, [&](size_t at) {
            return field(at) > kMaxTreeBytes;
        });
    if (movie->frames - 1u >= 0xFFFFFFu || movie->width - 1u >= kMaxSide
        || movie->height - 1u >= kMaxSide || has_large_trees) {
        return bad("The file has a corrupt header.");
    }
    for (size_t i = 0; i < kTracks; ++i) {
        movie->track_bytes[i] = field(24 + 4 * i);
        movie->track_fields[i] = field(72 + 4 * i);
    }

    const uint64_t count = uint64_t{movie->frames} + (movie->has_ring ? 1u : 0u);
    const uint64_t tables = offset + kHeaderBytes;
    const uint64_t trees = tables + 5 * count;
    const uint32_t tree_bytes = field(52);
    uint64_t at = trees + tree_bytes;
    if (at > movie->file.size()) {
        return bad("The file is too short.");
    }
    movie->starts.reserve(count + 1);
    movie->starts.push_back(at);
    for (uint64_t i = 0; i < count; ++i) {
        const uint32_t size = le32(movie->file.data() + tables + 4 * i) & ~3u;
        movie->largest_frame = std::max<size_t>(movie->largest_frame, size);
        at += size;
        movie->starts.push_back(at);
    }
    movie->kinds.assign(movie->file.data() + tables + 4 * count, movie->file.data() + trees);

    BitReader bits(Bytes(movie->file).subspan(static_cast<size_t>(trees), tree_bytes));
    if (!movie->mono_maps.read(bits, field(56)) || !movie->mono_colours.read(bits, field(60))
        || !movie->full.read(bits, field(64)) || !movie->types.read(bits, field(68))) {
        return bad("The file has corrupt trees.");
    }

    const uint64_t bytes = at - movie->starts.front();
    if (bytes > 0xFFEFFFFFu) {
        return bad("The file has a corrupt frame table.");
    }
    movie->is_read_at_once = bytes - bytes / 5 <= kBufferBytes;
    if (movie->is_read_at_once && at > movie->file.size()) {
        return bad("The file is too short.");
    }

    return SmackerFile(std::move(movie));
}

SmackerFile::SmackerFile(std::shared_ptr<const Movie> movie)
    : movie_(std::move(movie))
    , player_(movie_) {
}

uint32_t SmackerFile::width() const noexcept {
    return movie_->width;
}

uint32_t SmackerFile::height() const noexcept {
    return movie_->height;
}

uint32_t SmackerFile::fps_num() const noexcept {
    return movie_->rate < 0 ? 100000u : 1000u;
}

uint32_t SmackerFile::fps_den() const noexcept {
    const auto rate = static_cast<uint32_t>(movie_->rate);

    return movie_->rate < 0 ? 0u - rate : rate;
}

uint32_t SmackerFile::frame_count() const noexcept {
    return movie_->frames;
}

SmackerFile::Player::Player(std::shared_ptr<const Movie> movie)
    : movie_(std::move(movie)) {
    constexpr size_t kMore = 72;  // bytes that RAD allocates
    if (movie_->is_read_at_once) {
        const auto frames =
            Bytes(movie_->file).subspan(static_cast<size_t>(movie_->starts.front()));
        memory_.assign(
            frames.begin(),
            frames.begin()
                + static_cast<ptrdiff_t>(movie_->starts.back() - movie_->starts.front()));
        memory_.resize(memory_.size() + kMore);
    } else {
        // Frames that the file doesn't hold are never loaded, and what a damaged sound
        // packet reads behind its frame is less than this.
        constexpr size_t kBehind = 0x10000;
        memory_.resize(std::min(movie_->largest_frame, movie_->file.size() + kBehind) + kMore);
    }

    load();
}

void SmackerFile::Player::next() {
    ++frame_;
    if (has_failed_) {
        return;
    }

    // After the last frame RAD reads on: the ring frame, or the first one again.
    if (frame_ < movie_->starts.size() - 1) {
        load();
    } else {
        rewind();
    }
}

void SmackerFile::Player::rewind() {
    if (has_failed_ || frame_ == 0) {
        return;
    }

    frame_ = 0;
    palette_ = {};

    load();
}

void SmackerFile::Player::load() {
    tracks_ = {};
    picture_ = {};
    has_failed_ = !movie_->has_frame(frame_);
    if (has_failed_) {
        return;
    }

    const Bytes frame = movie_->frame(frame_);
    size_t at = 0;
    if (movie_->is_read_at_once) {
        at = static_cast<size_t>(movie_->starts[frame_] - movie_->starts.front());
    } else {
        std::ranges::copy(frame, memory_.begin());
    }

    Bytes rest = Bytes(memory_).subspan(at, frame.size());
    const uint32_t kinds = movie_->kinds[frame_];
    Bytes palette;
    if ((kinds & 1u) != 0 && !rest.empty()) {
        const size_t bytes = size_t{4} * rest[0];
        if (bytes > rest.size()) {
            has_failed_ = true;
        } else {
            palette = rest.first(bytes);
            rest = rest.subspan(bytes);
        }
    }
    for (size_t i = 0; i < kTracks; ++i) {
        if ((kinds >> (i + 1) & 1u) == 0) {
            continue;
        }
        const size_t bytes = rest.size() < 4 ? 0u : le32(rest.data());
        if (bytes < 4 || bytes > rest.size()) {
            has_failed_ = true;
            rest = {};
            continue;
        }
        tracks_[i] = rest.first(bytes);
        rest = rest.subspan(bytes);
    }

    picture_ = rest;
    if (!palette.empty()) {
        read_palette(palette.subspan(1));
    }
}

void SmackerFile::Player::read_palette(Bytes commands) {
    constexpr size_t kColours = 256;
    const auto old = palette_;

    for (size_t to = 0; to < kColours && !commands.empty();) {
        const uint32_t command = commands[0];
        size_t length = 1;
        size_t count = 1;
        if ((command & 0x80) != 0) {  // colours that stay
            count = (command & 0x7F) + 1;
        } else if ((command & 0x40) != 0) {  // old colours from another place
            length = std::min<size_t>(commands.size(), 2);
            const size_t from = length == 2 ? commands[1] : 0u;
            count = std::min<size_t>({(command & 0x3F) + 1u, kColours - to, kColours - from});
            std::copy_n(
                old.begin() + static_cast<ptrdiff_t>(3 * from),
                3 * count,
                palette_.begin() + static_cast<ptrdiff_t>(3 * to));
        } else {
            length = 3;
            if (commands.size() < length) {
                return;
            }
            for (size_t i = 0; i < 3; ++i) {
                const uint32_t v = commands[i] & 0x3F;
                palette_[3 * to + i] = static_cast<uint8_t>(v << 2 | v >> 4);
            }
        }
        to += count;
        commands = commands.subspan(length);
    }
}

const std::vector<uint8_t>& SmackerFile::read_frame(uint32_t index) {
    if (index + 1 < read_) {
        rewind();
    }

    while (read_ <= index) {
        if (!player_.has_failed()) {
            decode_picture();
        }
        if (read_ == index) {
            show_picture();
        }
        player_.next();
        ++read_;
    }

    return shown_;
}

void SmackerFile::rewind() {
    player_.rewind();
    read_ = 0;
}

void SmackerFile::decode_picture() {
    pixels_.resize(size_t{movie_->width} * movie_->height);
    const size_t pitch = movie_->width;
    const size_t columns = movie_->width / 4;
    const size_t blocks = columns * (movie_->height / 4);
    BitReader bits(player_.picture());
    CodeReader types(movie_->types, bits);
    CodeReader maps(movie_->mono_maps, bits);
    CodeReader colours(movie_->mono_colours, bits);
    CodeReader full(movie_->full, bits);
    const auto put_pair = [](uint8_t* to, uint32_t code) {
        to[0] = static_cast<uint8_t>(code);
        to[1] = static_cast<uint8_t>(code >> 8);
    };

    for (size_t block = 0; block < blocks;) {
        const uint32_t type = types.next();
        const size_t end = std::min(blocks, block + run_length(type >> 2 & 63u));
        const auto each_block = [&](const auto& draw) {
            for (; block < end; ++block) {
                draw(pixels_.data() + block / columns * 4 * pitch + block % columns * 4);
            }
        };
        switch (type & 3u) {
            case 0:  // two colours
                each_block([&](uint8_t* to) {
                    const uint32_t pair = colours.next();
                    uint32_t map = maps.next();
                    for (size_t y = 0; y < 4; ++y, to += pitch) {
                        for (size_t x = 0; x < 4; ++x, map >>= 1) {
                            to[x] = static_cast<uint8_t>((map & 1u) != 0 ? pair >> 8 : pair);
                        }
                    }
                });
                break;
            case 1: {  // all pixels, all of half the size, or rows of half the height
                const bool is_small = movie_->has_modes && bits.read_bit() != 0;
                const bool is_flat = movie_->has_modes && !is_small && bits.read_bit() != 0;
                each_block([&](uint8_t* to) {
                    for (size_t y = 0; y < 4; ++y, to += pitch) {
                        if ((is_small || is_flat) && y % 2 != 0) {
                            std::copy_n(to - pitch, 4, to);
                            continue;
                        }
                        const uint32_t code = full.next();
                        if (is_small) {
                            to[0] = to[1] = static_cast<uint8_t>(code);
                            to[2] = to[3] = static_cast<uint8_t>(code >> 8);
                            continue;
                        }
                        put_pair(to + 2, code);
                        put_pair(to, full.next());
                    }
                });
                break;
            }
            case 2:  // no change
                block = end;
                break;
            default:  // one colour
                each_block([&](uint8_t* to) {
                    for (size_t y = 0; y < 4; ++y, to += pitch) {
                        std::fill_n(to, 4, static_cast<uint8_t>(type >> 8));
                    }
                });
        }
    }
}

void SmackerFile::show_picture() {
    pixels_.resize(size_t{movie_->width} * movie_->height);
    shown_.resize(4 * pixels_.size());
    const auto& palette = player_.palette();

    for (size_t i = 0; i < pixels_.size(); ++i) {
        const uint8_t* const colour = palette.data() + size_t{3} * pixels_[i];
        shown_[4 * i] = colour[2];
        shown_[4 * i + 1] = colour[1];
        shown_[4 * i + 2] = colour[0];
        shown_[4 * i + 3] = 255;
    }
}

std::optional<uint32_t> SmackerFile::find_track(uint32_t number) const {
    const auto& fields = movie_->track_fields;
    uint32_t track = std::min(number, kTracks) - 1;
    if (number == 0) {
        track = 0;
        while (track < kTracks && fields[track] == 0) {
            ++track;
        }
    }
    if (track == kTracks || fields[track] == 0) {
        return std::nullopt;
    }

    return track;
}

std::optional<SoundClip> SmackerFile::sound(uint32_t track) const {
    const TrackFormat format(movie_->track_fields[track]);
    if (format.rate == 0 || format.rate > 1000000) {
        return std::nullopt;
    }
    const uint32_t bits_per_second = format.rate * format.channels * format.bits;

    SoundClip clip;
    clip.rate = format.rate;
    clip.channels = format.channels;
    clip.bits = format.bits;
    // RAD counts a byte per frame and sample of the rate for plain samples.
    const uint32_t frame_units = movie_->rate < 0 ? 0u - static_cast<uint32_t>(movie_->rate)
                                                  : 100u * static_cast<uint32_t>(movie_->rate);
    clip.total_bytes = format.is_packed
        ? static_cast<uint32_t>(
              uint64_t{frame_units} * movie_->frames * (bits_per_second / 8u) / 100000u)
            & ~3u
        : format.rate * movie_->frames;

    const uint32_t most = std::max(movie_->track_bytes[track], bits_per_second);
    AudioDecoder decoder;
    if (format.is_bink_audio
        && !decoder.open(format.rate, format.channels, format.has_dct ? audio_flags::kDCT : 0u)) {
        return std::nullopt;
    }

    Player player(movie_);
    const auto unpack_track = [&]() -> std::vector<uint8_t> {
        const Bytes chunk = player.track(track);
        if (!format.is_packed) {
            if (chunk.size() < 4 || chunk.size() - 4 > most) {
                return {};
            }
            return {chunk.begin() + 4, chunk.end()};
        }
        if (chunk.size() < 8) {
            return {};
        }
        const uint32_t bytes = le32(chunk.data() + 4);
        if (bytes == 0 || bytes > most) {
            return {};
        }
        if (!format.is_bink_audio) {
            return unpack_deltas(chunk.subspan(8), bytes);
        }
        AudioRing ring;
        ring.init(bytes & ~15u);
        std::vector<uint8_t> out(
            decoder
                .decode_chunk(chunk.subspan(4), ring, true, nullptr, player.bytes_behind(chunk)));
        out.resize(ring.read(out));

        return out;
    };

    std::vector<uint32_t>& pieces = clip.pieces.emplace();
    if (player.has_failed()) {
        clip.failing_piece = 0;
    }
    for (uint64_t left = clip.total_bytes; left != 0;) {
        const std::vector<uint8_t> piece =
            player.has_failed() ? std::vector<uint8_t>{} : unpack_track();
        if (player.frame() + 1 >= movie_->frames) {
            left = piece.size();
        } else {
            player.next();
            if (player.has_failed() && !clip.failing_piece) {
                clip.failing_piece = pieces.size();
            }
        }
        const auto got = static_cast<uint32_t>(std::min<uint64_t>(piece.size(), left));
        left -= got;
        if (got == 0) {
            continue;
        }
        clip.data.insert(clip.data.end(), piece.begin(), piece.begin() + got);
        pieces.push_back(got);
    }

    // Going back to the frame where the player is changes nothing, not even in its decoder.
    if (movie_->frames == 1 && format.is_packed && format.is_bink_audio) {
        clip.restart = unpack_track();
    }

    return clip;
}

}  // namespace bink2
