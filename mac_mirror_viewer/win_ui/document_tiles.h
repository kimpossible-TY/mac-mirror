#pragma once
#include "scroll_smoother.h"

namespace mac_mirror {

// Volatile document coordinates, valid only during one uninterrupted series
// of verified rigid translations. No text, OCR, file path or persistent hash.
class DocumentTiles {
public:
    static constexpr size_t kBudget = 8u * 1024u * 1024u;
    static constexpr uint64_t kLifetime = 15000;
    static constexpr unsigned kMaxRows = 48;
    struct Edge {
        std::vector<uint8_t> bgra;
        uint32_t width = 0, rows = 0;
        bool top = false;
    };

    void Reset() noexcept { *this = {}; }
    int64_t position() const noexcept { return position_; }
    size_t bytes() const noexcept { return bytes_; }

    void Observe(uint64_t now, const uint8_t* prev, const uint8_t* curr,
                 uint32_t width, uint32_t height, uint32_t stride, ScrollRegion r, int dy) {
        if (!prev || !curr || r.w < 160 || r.h < 120 || r.w > 8192 || r.h > 16384 ||
            r.w > width || r.h > height || r.x > width-r.w || r.y > height-r.h ||
            uint64_t(width)*4 > stride || !dy || dy <= -int(r.h/2) || dy >= int(r.h/2)) {
            Reset();
            return;
        }
        if (!Same(r) || now < observed_ || now-observed_ > kLifetime) Reset();
        const auto* a = prev + size_t(stride)*r.y + size_t(r.x)*4;
        const auto* b = curr + size_t(stride)*r.y + size_t(r.x)*4;
        const unsigned moved = unsigned(std::abs(dy));
        // Reject even a single different pixel in the overlap. A partially
        // repainted editor is not evidence that the old document is still open.
        for (unsigned y=0; y<r.h-moved; ++y) {
            if (std::memcmp(a+size_t(y+(dy>0?moved:0))*stride,
                            b+size_t(y+(dy<0?moved:0))*stride, r.w*4)) {
                Reset();
                return;
            }
        }
        region_ = r;
        observed_ = now;
        const unsigned rows = std::min(kMaxRows,moved);
        const unsigned from = dy>0 ? moved-rows : r.h-moved;
        const size_t row_bytes = size_t(r.w)*4;
        const size_t size = rows*row_bytes;
        while (count_ && (bytes_+size>kBudget || count_ == strips_.size())) {
            auto& oldest = strips_[(cursor_+strips_.size()-count_)%strips_.size()];
            bytes_ -= oldest.pixels.size();
            oldest = {};
            --count_;
        }
        auto& slot = strips_[cursor_];
        slot.first = position_+from;
        slot.rows = rows;
        slot.at = now;
        slot.pixels.resize(size);
        for (unsigned i=0;i<rows;++i)
            std::memcpy(slot.pixels.data()+i*row_bytes, a+size_t(from+i)*stride,row_bytes);
        cursor_ = (cursor_+1)%strips_.size();
        bytes_ += size;
        ++count_;
        position_ += dy;
    }

    Edge Lookup(uint64_t now, ScrollRegion r, int lead) const {
        if (!lead || !Same(r) || !count_ || lead < -int(kMaxRows) || lead > int(kMaxRows)) return {};
        const unsigned rows = unsigned(std::abs(lead));
        const int64_t first = position_ + (lead<0 ? -int(rows) : int(r.h));
        Edge result{{},r.w,rows,lead<0};
        const size_t row_bytes = size_t(r.w)*4;
        for (unsigned y=0; y<rows; ++y) {
            bool found = false;
            for (size_t i=0;i<count_;++i) {
                const auto& strip = strips_[(cursor_+strips_.size()-1-i)%strips_.size()];
                const auto row = first+y-strip.first;
                if (now < strip.at || now-strip.at > kLifetime || row<0 || row>=strip.rows) continue;
                const auto* start = strip.pixels.data()+size_t(row)*row_bytes;
                if (result.bgra.empty()) result.bgra.resize(rows*row_bytes);
                std::memcpy(result.bgra.data()+y*row_bytes,start,row_bytes);
                found = true;
                break;
            }
            if (!found) return {};
        }
        return result;
    }
private:
    bool Same(ScrollRegion r) const noexcept {
        return r.x==region_.x && r.y==region_.y && r.w==region_.w && r.h==region_.h;
    }
    struct Strip {
        int64_t first = 0;
        unsigned rows = 0;
        uint64_t at = 0;
        std::vector<uint8_t> pixels;
    };
    ScrollRegion region_{};
    uint64_t observed_ = 0;
    int64_t position_ = 0;
    size_t bytes_ = 0, count_ = 0, cursor_ = 0;
    std::array<Strip,16> strips_{};
};

} // namespace mac_mirror
