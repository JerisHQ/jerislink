// JerisLink Windows host: the one-frame hand-off of the GDI pipeline, and
// the percentile the stats line and --video-bench print.
//
// The GDI capture thread puts each grab here and the encode thread takes the
// newest one. One slot: a grab the encode thread has not taken yet is
// replaced by the next (counted in dropped()), so the encoder never works
// through a queue of old frames. Portable: host_test.cpp checks it on any
// platform.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace jlh {

template <class T>
class LatestSlot {
public:
    // Never waits. `item` goes into the slot and comes back holding what the
    // slot held before: an untaken item (dropped, returns true) or the
    // buffer the consumer last swapped in. Items are swapped, never copied,
    // so three buffers (the producer's, the slot's, the consumer's) go round
    // with no allocation once they have grown.
    bool put(T& item) {
        bool replaced = false;
        {
            std::lock_guard<std::mutex> g(m_);
            using std::swap;
            swap(slot_, item);
            replaced = full_;
            full_ = true;
            ++puts_;
            if (replaced) ++dropped_;
        }
        cv_.notify_one();
        return replaced;
    }

    // Waits until an item is in the slot, `deadline` passes or close(). True
    // with the item swapped into `item` (the slot keeps the old one for the
    // producer). An item put before close() is still handed out.
    template <class C, class D>
    bool take(T& item, std::chrono::time_point<C, D> deadline) {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait_until(l, deadline, [&] { return full_ || closed_; });
        if (!full_) return false;
        using std::swap;
        swap(slot_, item);
        full_ = false;
        ++takes_;
        return true;
    }

    // Wakes a waiting take() for good: it returns false from now on once the
    // slot is empty.
    void close() {
        {
            std::lock_guard<std::mutex> g(m_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    uint64_t puts() const { std::lock_guard<std::mutex> g(m_); return puts_; }
    uint64_t takes() const { std::lock_guard<std::mutex> g(m_); return takes_; }
    uint64_t dropped() const { std::lock_guard<std::mutex> g(m_); return dropped_; }

private:
    mutable std::mutex m_;
    std::condition_variable cv_;
    T slot_{};
    bool full_ = false;
    bool closed_ = false;
    uint64_t puts_ = 0, takes_ = 0, dropped_ = 0;
};

// Nearest-rank percentile, q in [0, 1]: the smallest value with at least
// q of the values at or below it (q = 0.5 of {1, 2, 3, 4} is 2). Reorders
// v. 0 when v is empty.
inline double percentile(std::vector<double>& v, double q) {
    if (v.empty()) return 0.0;
    if (q < 0) q = 0;
    if (q > 1) q = 1;
    size_t rank = size_t(q * double(v.size()) + 0.999999999);  // ceil, without <cmath>
    if (rank < 1) rank = 1;
    if (rank > v.size()) rank = v.size();
    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(rank - 1), v.end());
    return v[rank - 1];
}

}  // namespace jlh
