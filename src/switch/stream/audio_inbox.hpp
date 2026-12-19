#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace gnx::stream {

// Bounded hand-off from the network thread to the Opus decode thread.
// xCloud sends one 20 ms packet at a time, so 50 packets is one second of
// audio. A healthy decoder drains this immediately; the cap only matters if
// decode stalls. When full, the oldest packet is dropped so playback resumes
// on current audio instead of a growing backlog.
class AudioInbox {
public:
    static constexpr size_t kMaxPackets = 50;

    struct Packet {
        uint16_t seq = 0;
        std::vector<uint8_t> data;
    };

    // Returns true if an older packet was discarded to make room.
    bool push(uint16_t seq, const uint8_t* data, size_t size) {
        bool dropped = false;
        if (queue_.size() >= kMaxPackets) {
            queue_.pop_front();
            overflow_++;
            discarded_++;
            dropped = true;
        }
        queue_.push_back({seq, std::vector<uint8_t>(data, data + size)});
        return dropped;
    }

    void clear() { queue_.clear(); }
    bool empty() const { return queue_.empty(); }
    size_t size() const { return queue_.size(); }
    std::deque<Packet>& queue() { return queue_; }

    uint32_t overflow() const { return overflow_; }
    uint32_t discarded() const { return discarded_; }

    void swap_out(std::deque<Packet>& out) { out.swap(queue_); }

private:
    std::deque<Packet> queue_;
    uint32_t overflow_ = 0;
    uint32_t discarded_ = 0;
};

}  // namespace gnx::stream
