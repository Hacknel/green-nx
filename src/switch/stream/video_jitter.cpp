#include "video_jitter.hpp"

#include <algorithm>
#include <cstring>

namespace gnx::stream {

namespace {

constexpr size_t kMaxAccessUnitBytes = 2 * 1024 * 1024;
// Allow enough time for a NACK round trip on a distant xCloud route. At 90 ms,
// a single video packet arriving just after the deadline discarded the whole
// predictive chain and froze output until a new IDR. The added delay applies
// only while a frame is already incomplete; healthy frames still emit at once.
constexpr uint64_t kHoldMs = 200;
constexpr size_t kMaxFrames = 32;  // safety cap on buffered frames
// Padding seqs remembered for telling a padding gap from a lost packet, and the
// widest gap they are asked to explain (the NACK logic never looks further).
constexpr size_t kMaxPaddingSeqs = 256;
constexpr uint16_t kMaxPaddingGap = 255;
// A known hole may be asked for again, but not on every worker spin and not
// forever. Three NACKs fit inside the 200 ms hold without flooding the sender.
constexpr uint64_t kNackRetryMs = 40;
constexpr uint8_t kMaxNacksPerSeq = 3;
constexpr size_t kMaxMissing = 256;
const uint8_t kStartCode[4] = {0x00, 0x00, 0x00, 0x01};

bool ts_newer(uint32_t a, uint32_t b) {
    uint32_t d = a - b;
    return d != 0 && d < (1u << 31);
}

bool seq_before(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b) < 0;
}

bool parse_rtp(const uint8_t* rtp, size_t len, uint16_t* seq, uint32_t* ts,
               bool* marker, const uint8_t** payload, size_t* payload_len) {
    if (len < 12) return false;
    uint8_t cc = rtp[0] & 0x0f;
    bool ext = (rtp[0] & 0x10) != 0;
    bool padding = (rtp[0] & 0x20) != 0;
    *marker = (rtp[1] & 0x80) != 0;
    *seq = static_cast<uint16_t>((rtp[2] << 8) | rtp[3]);
    *ts = (static_cast<uint32_t>(rtp[4]) << 24) | (rtp[5] << 16) |
          (rtp[6] << 8) | rtp[7];
    size_t header = 12 + 4u * cc;
    if (len < header) return false;
    if (ext) {
        if (len < header + 4) return false;
        size_t words = (rtp[header + 2] << 8) | rtp[header + 3];
        header += 4 + 4 * words;
        if (len < header) return false;
    }
    size_t plen = len - header;
    // libwebrtc sends RTP padding packets (bandwidth probing) on the video
    // stream: the P bit is set and the last byte is the padding length. Strip
    // it -- otherwise the padding bytes are misparsed as a NALU and a pure
    // padding packet (which still consumes a sequence number) looks like a lost
    // video packet, breaking frame reassembly.
    if (padding && plen > 0) {
        uint8_t pad = rtp[len - 1];
        plen = (pad <= plen) ? plen - pad : 0;
    }
    *payload = rtp + header;
    *payload_len = plen;
    return true;
}

uint8_t nal_type(const uint8_t* p, size_t len) { return len ? (p[0] & 0x1f) : 0; }

// Constrained Baseline (profile-level-id 42e01f) does not use data partitions.
// Types 2, 3 and 4, type 0, and aggregation types are rejected here so a
// reconstructed header of those values never reaches FFmpeg. The hardware log
// showed "Invalid NAL unit 0" and "data partitioning" after loss; those
// messages are what FFmpeg prints when it parses a damaged NAL header, not
// evidence that the encoder selected partition mode.
bool valid_vcl_or_parameter_nal(uint8_t header) {
    if (header & 0x80) return false;  // forbidden_zero_bit
    uint8_t t = header & 0x1f;
    if (t == 0 || t == 2 || t == 3 || t == 4) return false;
    return t >= 1 && t <= 23;
}

bool is_partition_head(const uint8_t* p, size_t len) {
    uint8_t t = nal_type(p, len);
    if (t == 28) {
        if (len < 2 || (p[0] & 0x80)) return false;
        const bool start = (p[1] & 0x80) != 0;
        const bool end = (p[1] & 0x40) != 0;
        if (!start || end) return false;  // RFC 6184: S and E are exclusive
        return valid_vcl_or_parameter_nal(
            static_cast<uint8_t>((p[0] & 0xe0) | (p[1] & 0x1f)));
    }
    if (t == 24) return len > 1 && (p[0] & 0x80) == 0;
    return valid_vcl_or_parameter_nal(len ? p[0] : 0);
}

void append(std::vector<uint8_t>& au, const uint8_t* d, size_t n) {
    au.insert(au.end(), d, d + n);
}

// Rebuild one Annex-B access unit. Returns false if the packet sequence is
// structurally illegal: a truncated STAP-A, a FU-A without its start or end,
// a continuation with no open fragment, or a NAL type this profile cannot use.
bool depacketize_frame(const std::vector<const void*>& ordered_payloads,
                       const std::vector<size_t>& ordered_lens,
                       std::vector<uint8_t>& au) {
    au.clear();
    bool fu_open = false;
    for (size_t n = 0; n < ordered_payloads.size(); ++n) {
        const uint8_t* p = static_cast<const uint8_t*>(ordered_payloads[n]);
        size_t len = ordered_lens[n];
        if (!len) return false;
        uint8_t t = nal_type(p, len);
        if (t >= 1 && t <= 23) {
            if (fu_open || !valid_vcl_or_parameter_nal(p[0])) return false;
            append(au, kStartCode, 4);
            append(au, p, len);
        } else if (t == 24) {  // STAP-A
            if (fu_open || (p[0] & 0x80)) return false;
            size_t i = 1;
            bool any = false;
            while (i < len) {
                if (i + 2 > len) return false;
                size_t nal_len = (static_cast<size_t>(p[i]) << 8) | p[i + 1];
                i += 2;
                if (!nal_len || i + nal_len > len) return false;
                if (!valid_vcl_or_parameter_nal(p[i])) return false;
                append(au, kStartCode, 4);
                append(au, p + i, nal_len);
                i += nal_len;
                any = true;
            }
            if (!any) return false;
        } else if (t == 28) {  // FU-A
            if (len < 2 || (p[0] & 0x80) || (p[1] & 0x20)) return false;
            const bool start = (p[1] & 0x80) != 0;
            const bool end = (p[1] & 0x40) != 0;
            if (start && end) return false;
            if (start) {
                if (fu_open) return false;
                uint8_t header =
                    static_cast<uint8_t>((p[0] & 0xe0) | (p[1] & 0x1f));
                if (!valid_vcl_or_parameter_nal(header)) return false;
                append(au, kStartCode, 4);
                au.push_back(header);
                fu_open = true;
            } else if (!fu_open) {
                return false;
            }
            append(au, p + 2, len - 2);
            if (end) fu_open = false;
        } else {
            return false;
        }
        if (au.size() > kMaxAccessUnitBytes) return false;
    }
    return !fu_open && !au.empty();
}

bool annexb_valid(const std::vector<uint8_t>& au) {
    bool saw_nal = false;
    for (size_t i = 0; i + 4 < au.size(); ++i) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) {
            if (!valid_vcl_or_parameter_nal(au[i + 4])) return false;
            saw_nal = true;
            i += 3;
        }
    }
    return saw_nal;
}

bool has_keyframe(const std::vector<uint8_t>& au) {
    // IDR slices ONLY (NAL type 5). xCloud repeats SPS/PPS in-band without an
    // IDR, and accepting a bare SPS here resumed decode on P-frames whose
    // references were never decoded -- the decoder concealed them from
    // uninitialized surfaces, producing the self-sustaining green/pixelated
    // garbage. Only a real IDR rebuilds the reference chain (green-vita gates
    // on has_idr for exactly this reason).
    for (size_t i = 0; i + 4 < au.size(); ++i)
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) {
            if ((au[i + 4] & 0x1f) == 5) return true;
        }
    return false;
}

}  // namespace

void VideoJitterBuffer::reset() {
    frames_.clear();
    last_ts_.reset();
    waiting_keyframe_ = true;
    have_next_ = false;
    padding_seqs_.clear();
    missing_.clear();
    stats_ = {};
    have_seq_ = false;
    max_seq_ = 0;
    cycles_ = base_seq_ = received_ = received_prior_ = expected_prior_ = 0;
}

void VideoJitterBuffer::require_keyframe(bool* want_keyframe) {
    waiting_keyframe_ = true;
    if (want_keyframe) *want_keyframe = true;
}

bool VideoJitterBuffer::report_stats(uint8_t* fraction_lost,
                                     uint32_t* cumulative_lost,
                                     uint32_t* highest_seq_ext) {
    if (!have_seq_) return false;
    uint32_t extended_max = cycles_ + max_seq_;
    uint32_t expected = extended_max - base_seq_ + 1;
    uint32_t lost = expected > received_ ? expected - received_ : 0;
    uint32_t exp_iv = expected - expected_prior_;
    uint32_t rcv_iv = received_ - received_prior_;
    expected_prior_ = expected;
    received_prior_ = received_;
    uint32_t lost_iv = exp_iv > rcv_iv ? exp_iv - rcv_iv : 0;
    *fraction_lost = (exp_iv == 0 || lost_iv == 0)
                         ? 0
                         : static_cast<uint8_t>((lost_iv << 8) / exp_iv);
    *cumulative_lost = lost & 0x00ffffff;
    *highest_seq_ext = extended_max;
    return true;
}

VideoJitterBuffer::Frame* VideoJitterBuffer::find_or_create(uint32_t ts,
                                                            uint64_t now_ms) {
    for (auto& f : frames_)
        if (f.timestamp == ts) return &f;
    // Reject frames older than what we've already emitted.
    if (last_ts_ && !ts_newer(ts, *last_ts_)) return nullptr;
    if (frames_.size() >= kMaxFrames) {
        stats_.overflow++;
        return nullptr;
    }
    Frame f;
    f.timestamp = ts;
    f.first_seen_ms = now_ms;
    // Insert in ascending timestamp order.
    auto it = frames_.begin();
    while (it != frames_.end() && ts_newer(ts, it->timestamp)) ++it;
    return &*frames_.insert(it, std::move(f));
}

// True when every sequence number from `from` up to (not including) `to` is a
// padding-only packet this buffer has seen. Padding is sent between frames and
// consumes sequence numbers, so such a gap is not a loss.
bool VideoJitterBuffer::only_padding_between(uint16_t from, uint16_t to) const {
    if (static_cast<uint16_t>(to - from) > kMaxPaddingGap) return false;
    for (uint16_t s = from; s != to; ++s)
        if (std::find(padding_seqs_.begin(), padding_seqs_.end(), s) ==
            padding_seqs_.end())
            return false;
    return true;
}

void VideoJitterBuffer::remember_padding(uint16_t seq) {
    padding_seqs_.push_back(seq);
    if (padding_seqs_.size() > kMaxPaddingSeqs) padding_seqs_.pop_front();
}

bool VideoJitterBuffer::seq_received(uint16_t seq) const {
    if (std::find(padding_seqs_.begin(), padding_seqs_.end(), seq) !=
        padding_seqs_.end())
        return true;
    for (const Frame& frame : frames_)
        for (const Packet& pk : frame.packets)
            if (pk.seq == seq) return true;
    return false;
}

void VideoJitterBuffer::forget_missing(uint16_t seq) {
    for (auto it = missing_.begin(); it != missing_.end(); ++it) {
        if (it->seq == seq) {
            missing_.erase(it);
            return;
        }
    }
}

void VideoJitterBuffer::note_missing(uint16_t seq, uint64_t now_ms,
                                     const NackFn& nack, bool retry) {
    (void)now_ms;
    (void)nack;
    (void)retry;
    if (seq_received(seq)) return;
    for (const MissingSeq& hole : missing_)
        if (hole.seq == seq) return;
    if (missing_.size() >= kMaxMissing) missing_.pop_front();
    missing_.push_back({seq, 0, 0});
}

void VideoJitterBuffer::emit_nacks(uint64_t now_ms, const NackFn& nack,
                                   bool retry) {
    // Group consecutive missing seqs into RFC 4585 NACK packets: pid plus a
    // 16-bit mask of the following holes. Already-received seqs are skipped.
    std::vector<uint16_t> holes;
    holes.reserve(missing_.size());
    for (const MissingSeq& hole : missing_) {
        if (seq_received(hole.seq)) continue;
        if (hole.nacks >= kMaxNacksPerSeq) continue;
        if (hole.nacks > 0 && now_ms - hole.last_nack_ms < kNackRetryMs)
            continue;
        if (!retry && hole.nacks > 0) continue;
        holes.push_back(hole.seq);
    }
    std::sort(holes.begin(), holes.end(), seq_before);
    for (size_t i = 0; i < holes.size();) {
        uint16_t pid = holes[i];
        uint16_t blp = 0;
        size_t j = i + 1;
        while (j < holes.size()) {
            uint16_t delta = static_cast<uint16_t>(holes[j] - pid);
            if (delta == 0 || delta > 16) break;
            blp |= static_cast<uint16_t>(1u << (delta - 1));
            ++j;
        }
        nack(pid, blp);
        stats_.nacks++;
        bool retried = false;
        for (size_t k = i; k < j; ++k) {
            for (MissingSeq& hole : missing_) {
                if (hole.seq != holes[k]) continue;
                if (hole.nacks > 0) retried = true;
                hole.last_nack_ms = now_ms;
                if (hole.nacks < 255) hole.nacks++;
            }
        }
        if (retried) stats_.nack_retries++;
        i = j;
    }
}

void VideoJitterBuffer::nack_known_gaps(uint64_t now_ms, const NackFn& nack,
                                        bool retry) {
    // Only NACK sequence numbers whose loss is proven by a later packet or by
    // a hole inside a frame we have already started. A silent tail with no
    // newer sequence is not invented.
    if (have_next_) {
        uint16_t end = have_seq_ ? static_cast<uint16_t>(max_seq_ + 1) : next_seq_;
        for (uint16_t seq = next_seq_; seq != end; ++seq) {
            if (static_cast<uint16_t>(seq - next_seq_) > kMaxPaddingGap) break;
            if (!seq_received(seq)) note_missing(seq, now_ms, nack, false);
        }
    }
    for (const Frame& frame : frames_) {
        if (frame.packets.size() < 2) continue;
        uint16_t lo = frame.packets.front().seq;
        uint16_t hi = lo;
        for (const Packet& pk : frame.packets) {
            if (seq_before(pk.seq, lo)) lo = pk.seq;
            if (seq_before(hi, pk.seq)) hi = pk.seq;
        }
        if (static_cast<uint16_t>(hi - lo) > kMaxPaddingGap) continue;
        for (uint16_t seq = lo; seq != static_cast<uint16_t>(hi + 1); ++seq) {
            bool have = false;
            for (const Packet& pk : frame.packets)
                if (pk.seq == seq) { have = true; break; }
            if (!have) note_missing(seq, now_ms, nack, false);
        }
    }
    emit_nacks(now_ms, nack, retry);
}

// Assemble a complete access unit from a frame if all its packets are present.
// NotReady: still waiting for a packet or the marker.
// Invalid: packets are contiguous through the marker, but the reconstructed
// unit is not a legal H.264 access unit. The caller drops it and waits for IDR.
// An expired hold never relaxes this: an incomplete AU is not returned.
VideoJitterBuffer::Assemble VideoJitterBuffer::try_assemble(
    Frame& f, std::vector<uint8_t>& au, uint16_t* marker_seq) {
    if (f.packets.empty()) return Assemble::NotReady;

    std::vector<const Packet*> ordered;
    ordered.reserve(f.packets.size());
    for (const auto& pk : f.packets) ordered.push_back(&pk);
    std::sort(ordered.begin(), ordered.end(),
              [](const Packet* a, const Packet* b) {
                  return seq_before(a->seq, b->seq);
              });

    // The marker belongs on the last packet of the access unit. A marker on an
    // earlier packet used to emit that prefix immediately and then discard the
    // rest of the same timestamp as stale.
    bool have_marker = false;
    for (const Packet* pk : ordered)
        if (pk->marker) have_marker = true;
    if (!have_marker) return Assemble::NotReady;
    if (!ordered.back()->marker) return Assemble::Invalid;
    for (size_t i = 0; i + 1 < ordered.size(); ++i)
        if (ordered[i]->marker) return Assemble::Invalid;
    *marker_seq = ordered.back()->seq;

    const Packet* first = ordered.front();
    if (!is_partition_head(first->payload.data(), first->payload.size()))
        return Assemble::NotReady;
    for (size_t i = 1; i < ordered.size(); ++i)
        if (ordered[i]->seq != static_cast<uint16_t>(ordered[i - 1]->seq + 1))
            return Assemble::NotReady;  // gap inside the frame -> wait

    // The gap in front of the frame: a packet lost right before its first
    // fragment would otherwise be emitted as a frame missing its first NAL
    // unit. Hold for the retransmit. If the hold expires, drain() drops the
    // frame instead of feeding a possibly incomplete access unit.
    if (have_next_ && first->seq != next_seq_ &&
        !only_padding_between(next_seq_, first->seq))
        return Assemble::NotReady;

    std::vector<const void*> payloads;
    std::vector<size_t> lens;
    payloads.reserve(ordered.size());
    lens.reserve(ordered.size());
    for (const Packet* pk : ordered) {
        payloads.push_back(pk->payload.data());
        lens.push_back(pk->payload.size());
    }
    if (!depacketize_frame(payloads, lens, au) || !annexb_valid(au))
        return Assemble::Invalid;
    return Assemble::Ready;
}

void VideoJitterBuffer::drop_front(bool* want_keyframe) {
    if (frames_.empty()) return;
    last_ts_ = frames_.front().timestamp;
    frames_.pop_front();
    have_next_ = false;  // the lost frame's end is unknown
    waiting_keyframe_ = true;
    if (want_keyframe) *want_keyframe = true;
    stats_.dropped++;
}

void VideoJitterBuffer::receive(const uint8_t* rtp, size_t len, uint64_t now_ms,
                                const Emit& emit, const NackFn& nack,
                                bool* want_keyframe) {
    uint16_t seq;
    uint32_t ts;
    bool marker;
    const uint8_t* payload;
    size_t payload_len;
    if (!parse_rtp(rtp, len, &seq, &ts, &marker, &payload, &payload_len)) return;
    stats_.packets++;

    // --- global sequence tracking: NACK gaps + receiver-report stats ---
    if (!have_seq_) {
        have_seq_ = true;
        base_seq_ = max_seq_ = seq;
        cycles_ = received_ = 0;
    }
    uint16_t udelta = static_cast<uint16_t>(seq - max_seq_);
    const bool newer = udelta != 0 && udelta < 0x8000;
    if (newer) {
        if (seq < max_seq_) cycles_ += 0x10000;
        uint16_t gap = static_cast<uint16_t>(udelta - 1);
        if (gap > 0 && gap <= 255) {
            uint16_t pid = static_cast<uint16_t>(max_seq_ + 1);
            while (pid != seq) {
                note_missing(pid, now_ms, nack, false);
                pid = static_cast<uint16_t>(pid + 1);
            }
        }
        max_seq_ = seq;
    }

    if (payload_len == 0) {  // padding/empty packet: nothing to assemble
        if (!seq_received(seq)) received_++;
        remember_padding(seq);
        forget_missing(seq);
        nack_known_gaps(now_ms, nack, true);
        drain(now_ms, emit, want_keyframe);
        return;
    }

    const uint32_t overflow_before = stats_.overflow;
    Frame* f = find_or_create(ts, now_ms);
    if (!f) {
        if (stats_.overflow != overflow_before) *want_keyframe = true;
        nack_known_gaps(now_ms, nack, true);
        return;  // stale or overflow
    }
    for (const auto& pk : f->packets)
        if (pk.seq == seq) {
            nack_known_gaps(now_ms, nack, true);
            drain(now_ms, emit, want_keyframe);
            return;  // duplicate/retransmit already have it
        }
    received_++;
    forget_missing(seq);
    Packet pk;
    pk.seq = seq;
    pk.marker = marker;
    pk.payload.assign(payload, payload + payload_len);
    f->packets.push_back(std::move(pk));

    nack_known_gaps(now_ms, nack, true);
    drain(now_ms, emit, want_keyframe);
}

void VideoJitterBuffer::expire(uint64_t now_ms, const Emit& emit,
                               const NackFn& nack, bool* want_keyframe) {
    nack_known_gaps(now_ms, nack, true);
    drain(now_ms, emit, want_keyframe);
}

void VideoJitterBuffer::drain(uint64_t now_ms, const Emit& emit,
                              bool* want_keyframe) {
    // Emit complete frames in timestamp order; time out the rest.
    std::vector<uint8_t> au;
    for (;;) {
        if (frames_.empty()) break;
        Frame& front = frames_.front();
        uint16_t marker_seq = 0;
        const bool expired = now_ms - front.first_seen_ms > kHoldMs;
        const Assemble assembled = try_assemble(front, au, &marker_seq);
        if (assembled == Assemble::Ready) {
            last_ts_ = front.timestamp;
            next_seq_ = static_cast<uint16_t>(marker_seq + 1);
            have_next_ = true;
            frames_.pop_front();
            if (waiting_keyframe_) {
                if (!has_keyframe(au)) {  // still no clean IDR -> keep dropping
                    *want_keyframe = true;
                    stats_.resyncs++;
                    continue;
                }
                waiting_keyframe_ = false;
            }
            stats_.frames++;
            stats_.last_frame_bytes = static_cast<uint32_t>(au.size());
            emit(au.data(), au.size());
            continue;
        }
        if (assembled == Assemble::Invalid) {
            stats_.invalid++;
            drop_front(want_keyframe);
            continue;
        }
        // Not assemblable yet. If it has waited long enough, give up on it (a
        // packet was lost and no retransmit came) and resync from the next
        // clean keyframe -- never feed the decoder a broken reference frame.
        if (expired) {
            drop_front(want_keyframe);
            continue;
        }
        break;  // wait for more packets / retransmit
    }
}

}  // namespace gnx::stream
