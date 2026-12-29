#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace webrtc_demo {

struct RectI {
    int32_t left{0};
    int32_t top{0};
    int32_t right{0};
    int32_t bottom{0};

    constexpr bool IsEmpty() const { return right <= left || bottom <= top; }
    constexpr int32_t Width() const { return IsEmpty() ? 0 : (right - left); }
    constexpr int32_t Height() const { return IsEmpty() ? 0 : (bottom - top); }
    constexpr int64_t Area() const {
        return static_cast<int64_t>(Width()) * static_cast<int64_t>(Height());
    }
    constexpr bool operator==(const RectI& o) const {
        return left == o.left && top == o.top && right == o.right && bottom == o.bottom;
    }
};

struct MoveRectI {
    int32_t src_x{0};
    int32_t src_y{0};
    RectI dst{};
};

inline RectI ClampRect(const RectI& r, int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return {};
    RectI out;
    out.left = std::clamp(r.left, int32_t{0}, width);
    out.top = std::clamp(r.top, int32_t{0}, height);
    out.right = std::clamp(r.right, int32_t{0}, width);
    out.bottom = std::clamp(r.bottom, int32_t{0}, height);
    if (out.IsEmpty()) return {};
    return out;
}

// Clamps to [0, width] x [0, height] and expands outward to even 2x2 bounds
// for 4:2:0 (NV12/I420) chroma alignment.
inline RectI ClampAndAlignRectEven2x2(const RectI& r, int32_t width, int32_t height) {
    RectI c = ClampRect(r, width, height);
    if (c.IsEmpty()) return {};
    c.left &= ~int32_t{1};
    c.top &= ~int32_t{1};
    c.right = std::min(width, (c.right + 1) & ~int32_t{1});
    c.bottom = std::min(height, (c.bottom + 1) & ~int32_t{1});
    if (c.IsEmpty()) return {};
    return c;
}

inline bool RectsOverlap(const RectI& a, const RectI& b) {
    if (a.IsEmpty() || b.IsEmpty()) return false;
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

inline RectI UnionRects(const RectI& a, const RectI& b) {
    if (a.IsEmpty()) return b;
    if (b.IsEmpty()) return a;
    return {
        std::min(a.left, b.left),
        std::min(a.top, b.top),
        std::max(a.right, b.right),
        std::max(a.bottom, b.bottom),
    };
}

// Returns false if the move rect is empty after clamping both source and destination.
inline bool ClampMoveRect(const MoveRectI& in, int32_t width, int32_t height, MoveRectI& out) {
    if (width <= 0 || height <= 0) return false;
    const RectI raw_dst = in.dst;
    if (raw_dst.IsEmpty()) return false;

    const int32_t dx = raw_dst.left - in.src_x;
    const int32_t dy = raw_dst.top - in.src_y;

    RectI dst = ClampRect(raw_dst, width, height);
    if (dst.IsEmpty()) return false;

    RectI src{dst.left - dx, dst.top - dy, dst.right - dx, dst.bottom - dy};
    src = ClampRect(src, width, height);
    if (src.IsEmpty()) return false;

    // Re-project clamped source back onto destination so both share identical dimensions.
    out.src_x = src.left;
    out.src_y = src.top;
    out.dst = {src.left + dx, src.top + dy, src.right + dx, src.bottom + dy};
    return !out.dst.IsEmpty() &&
           out.dst.left >= 0 && out.dst.top >= 0 &&
           out.dst.right <= width && out.dst.bottom <= height;
}

inline RectI MoveSourceRect(const MoveRectI& m) {
    return {m.src_x, m.src_y, m.src_x + m.dst.Width(), m.src_y + m.dst.Height()};
}

// Exact union area of axis-aligned rectangles (avoids double-counting overlaps
// when deciding the >55% full-frame fallback threshold).
inline int64_t ComputeUnionArea(const std::vector<RectI>& rects) {
    if (rects.empty()) return 0;

    std::vector<int32_t> xs;
    xs.reserve(rects.size() * 2);
    for (const auto& r : rects) {
        if (!r.IsEmpty()) {
            xs.push_back(r.left);
            xs.push_back(r.right);
        }
    }
    if (xs.size() < 2) return 0;
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());

    int64_t total_area = 0;
    std::vector<std::pair<int32_t, int32_t>> ys;
    ys.reserve(rects.size());
    for (size_t i = 0; i + 1 < xs.size(); ++i) {
        const int32_t x0 = xs[i];
        const int32_t x1 = xs[i + 1];
        if (x1 <= x0) continue;

        ys.clear();
        for (const auto& r : rects) {
            if (!r.IsEmpty() && r.left <= x0 && r.right >= x1) {
                ys.emplace_back(r.top, r.bottom);
            }
        }
        if (ys.empty()) continue;

        std::sort(ys.begin(), ys.end());
        int64_t y_covered = 0;
        int32_t cur_top = ys[0].first;
        int32_t cur_bot = ys[0].second;
        for (size_t j = 1; j < ys.size(); ++j) {
            if (ys[j].first <= cur_bot) {
                cur_bot = std::max(cur_bot, ys[j].second);
            } else {
                y_covered += static_cast<int64_t>(cur_bot - cur_top);
                cur_top = ys[j].first;
                cur_bot = ys[j].second;
            }
        }
        y_covered += static_cast<int64_t>(cur_bot - cur_top);
        total_area += y_covered * static_cast<int64_t>(x1 - x0);
    }
    return total_area;
}

inline double ComputeAreaFraction(int64_t area, int32_t width, int32_t height) {
    if (width <= 0 || height <= 0 || area <= 0) return 0.0;
    const double total = static_cast<double>(width) * static_cast<double>(height);
    return std::clamp(static_cast<double>(area) / total, 0.0, 1.0);
}

inline bool ShouldFallbackToFullFrame(int64_t union_area,
                                      int32_t width,
                                      int32_t height,
                                      double threshold = 0.55) {
    if (width <= 0 || height <= 0) return true;
    const double total = static_cast<double>(width) * static_cast<double>(height);
    return static_cast<double>(union_area) > (threshold * total);
}

// Per-ring-slot dirty rect tracker. Clamps and even-aligns rectangles, merges
// overlapping regions, and promotes to full_frame when rect count or area ratio
// exceeds budget.
class DirtyRectAccumulator {
public:
    static constexpr size_t kDefaultMaxRects = 64;
    static constexpr double kDefaultFullFrameThreshold = 0.55;

    DirtyRectAccumulator(size_t max_rects = kDefaultMaxRects,
                         double full_frame_threshold = kDefaultFullFrameThreshold)
        : max_rects_(max_rects), full_frame_threshold_(full_frame_threshold) {}

    void MarkFull() {
        full_frame_ = true;
        rects_.clear();
    }

    void Clear() {
        full_frame_ = false;
        rects_.clear();
    }

    void AddRect(const RectI& raw, int32_t width, int32_t height) {
        if (full_frame_) return;
        const RectI aligned = ClampAndAlignRectEven2x2(raw, width, height);
        if (aligned.IsEmpty()) return;

        // Merge with existing overlapping rects only when it does not significantly
        // inflate the bounding area (avoids turning an L-shape into a full-screen rect).
        constexpr int64_t kMaxMergeWastePixels = 4096;
        RectI merged = aligned;
        bool did_merge = true;
        while (did_merge) {
            did_merge = false;
            for (size_t i = 0; i < rects_.size();) {
                if (RectsOverlap(merged, rects_[i])) {
                    const RectI candidate = UnionRects(merged, rects_[i]);
                    if (candidate.Area() <= merged.Area() + rects_[i].Area() + kMaxMergeWastePixels) {
                        merged = candidate;
                        rects_[i] = rects_.back();
                        rects_.pop_back();
                        did_merge = true;
                        continue;
                    }
                }
                ++i;
            }
        }
        rects_.push_back(merged);

        if (rects_.size() > max_rects_) {
            MarkFull();
            return;
        }
        const int64_t area = ComputeUnionArea(rects_);
        if (ShouldFallbackToFullFrame(area, width, height, full_frame_threshold_)) {
            MarkFull();
        }
    }

    void AddRects(const std::vector<RectI>& raw_rects, int32_t width, int32_t height) {
        for (const auto& r : raw_rects) {
            if (full_frame_) break;
            AddRect(r, width, height);
        }
    }

    bool NeedsFull() const { return full_frame_; }
    const std::vector<RectI>& Rects() const { return rects_; }

private:
    size_t max_rects_;
    double full_frame_threshold_;
    bool full_frame_{true};
    std::vector<RectI> rects_;
};

} // namespace webrtc_demo
