// Host tests for the green-nx core. No Switch, no network.
// Build and run: make -f Makefile.pc test && ./build/pc/host-tests

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../src/core/auth.hpp"
#include "../src/core/catalog.hpp"
#include "../src/core/debug_report.hpp"
#include "../src/core/http.hpp"
#include <curl/curl.h>
#include "../src/core/sdp_redact.hpp"
#include "../src/core/session.hpp"
#include "../src/core/stream_profile.hpp"
#include "../src/core/xcloud_protocol.hpp"
#include "../src/switch/cover_id.hpp"
#include "../src/switch/stream/audio_inbox.hpp"
#include "../src/switch/stream/audio_jitter.hpp"
#include "../src/switch/stream/video_jitter.hpp"

#include <opus/opus.h>

namespace {

int g_fails = 0;

void expect(bool ok, const char* expr, const char* file, int line) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
    ++g_fails;
}

#define EXPECT(expr) expect(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

gnx::Game named(const char* title_id, const char* name) {
    gnx::Game game;
    game.title_id = title_id;
    game.name = name;
    return game;
}

uint32_t packet_sequence(const std::vector<uint8_t>& packet) {
    return static_cast<uint32_t>(packet[2]) |
           (static_cast<uint32_t>(packet[3]) << 8) |
           (static_cast<uint32_t>(packet[4]) << 16) |
           (static_cast<uint32_t>(packet[5]) << 24);
}

void test_search() {
    EXPECT(gnx::search_key("Forza Horizon 5!") == "forzahorizon5");
    EXPECT(gnx::search_key("ASSASSIN'S CREED") == "assassinscreed");
    EXPECT(gnx::search_key("") == "");

    gnx::Game forza = named("FORZAHORIZON5", "Forza Horizon 5");
    EXPECT(gnx::matches_query(forza, ""));
    EXPECT(gnx::matches_query(forza, gnx::search_key("forza horizon")));
    EXPECT(gnx::matches_query(forza, gnx::search_key("FORZA")));
    EXPECT(!gnx::matches_query(forza, gnx::search_key("halo")));

    // Name still unresolved: the title id is enough to match.
    gnx::Game pending = named("FORZAHORIZON5", "");
    EXPECT(gnx::matches_query(pending, gnx::search_key("forza horizon")));
}

void test_merge_ads() {
    gnx::Game owned = named("HALOINFINITE", "Halo Infinite");
    owned.owned = true;
    owned.in_subscription = true;

    gnx::Game fortnite = named("FORTNITE", "Fortnite");
    fortnite.ad_granted = true;
    fortnite.max_session_secs = 3600;

    gnx::Game skipped = named("NOTGRANTED", "Not Granted");

    std::vector<gnx::Game> catalog = {owned};
    gnx::Game owned_ad = owned;
    owned_ad.ad_granted = true;
    gnx::merge_ad_supported(catalog, {owned_ad, fortnite, skipped});

    EXPECT(catalog.size() == 2);
    const gnx::Game* halo = nullptr;
    const gnx::Game* free_game = nullptr;
    for (const gnx::Game& game : catalog) {
        if (game.title_id == "HALOINFINITE") halo = &game;
        if (game.title_id == "FORTNITE") free_game = &game;
    }
    EXPECT(halo != nullptr);
    EXPECT(free_game != nullptr);
    if (halo) {
        EXPECT(halo->owned);
        EXPECT(halo->in_subscription);
        EXPECT(halo->ad_playable);
        EXPECT(!halo->needs_ad_offering());
    }
    if (free_game) {
        EXPECT(free_game->playable());
        EXPECT(free_game->needs_ad_offering());
        EXPECT(!free_game->owned);
        EXPECT(!free_game->in_subscription);
        EXPECT(free_game->max_session_secs == 3600);
    }
}

void test_sdp() {
    const std::string stereo =
        "a=fmtp:111 minptime=10;useinbandfec=1\r\n";
    const std::string once = gnx::sdp_force_stereo(stereo);
    EXPECT(once.find("useinbandfec=1;stereo=1") != std::string::npos);
    EXPECT(gnx::sdp_force_stereo(once) == once);

    const std::string no_fec = "a=fmtp:111 minptime=10\r\n";
    EXPECT(gnx::sdp_force_stereo(no_fec) == no_fec);

    const std::string caps = "a=fmtp:96 max-fs=3600;max-mbps=108000\r\n";
    const std::string scaled = gnx::sdp_scale_video_caps_1080(caps);
    EXPECT(scaled.find("max-fs=8160") != std::string::npos);
    EXPECT(scaled.find("max-mbps=489600") != std::string::npos);
    EXPECT(scaled.find("max-fs=3600") == std::string::npos);

    const std::string other = "a=fmtp:96 max-fs=100;max-mbps=100\r\n";
    EXPECT(gnx::sdp_scale_video_caps_1080(other) == other);
}

void test_input() {
    gnx::xcloud::InputSerializer input;
    EXPECT(input.sequence() == 0);

    std::vector<uint8_t> first = input.client_metadata();
    EXPECT(input.sequence() == 1);
    EXPECT(packet_sequence(first) == 1);

    gnx::xcloud::GamepadFrame pad;
    std::vector<uint8_t> second = input.gamepad_packet(pad, 16.0);
    EXPECT(input.sequence() == 2);
    EXPECT(packet_sequence(second) == 2);

    input.rollback_sequence();
    EXPECT(input.sequence() == 1);
    std::vector<uint8_t> again = input.gamepad_packet(pad, 16.0);
    EXPECT(packet_sequence(again) == 2);
}

void test_audio_jitter() {
    gnx::stream::AudioJitterBuffer buffer;
    const uint8_t packet[] = {1, 2, 3};
    std::vector<uint8_t> out;
    uint32_t skipped = 99;

    buffer.push(10, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(skipped == 0);
    EXPECT(out.size() == sizeof(packet));

    // One missing packet stays held while only a few later packets arrive.
    buffer.push(12, packet, sizeof(packet));
    buffer.push(13, packet, sizeof(packet));
    EXPECT(!buffer.pop(out, &skipped));

    // The late packet still plays, in order, once it arrives.
    buffer.push(11, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(skipped == 0);
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(buffer.pop(out, &skipped));

    // A gap that outlasts the reorder window is skipped and reported, so the
    // decoder can conceal it instead of stalling.
    buffer.push(20, packet, sizeof(packet));
    for (uint16_t seq = 21; seq <= 28; ++seq)
        buffer.push(seq, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(skipped == 6);  // 14..19 were never received
    EXPECT(buffer.lost() >= 6);
}

void test_preferred_region() {
    gnx::EndpointCredentials credentials;
    credentials.host = "https://default.example";
    credentials.regions.push_back(
        {"default", "https://default.example", true});
    credentials.regions.push_back(
        {"other", "https://other.example", false});

    EXPECT(!gnx::apply_preferred_region(credentials, ""));
    EXPECT(credentials.host == "https://default.example");
    EXPECT(gnx::apply_preferred_region(credentials, "https://other.example"));
    EXPECT(credentials.host == "https://other.example");
    EXPECT(!gnx::apply_preferred_region(credentials, "https://missing.example"));
    EXPECT(credentials.host == "https://other.example");
}

std::vector<uint8_t> rtp_packet(uint16_t seq, uint32_t ts, bool marker,
                               const std::vector<uint8_t>& payload,
                               bool padding = false) {
    std::vector<uint8_t> pkt(12 + payload.size() + (padding ? 1 : 0), 0);
    pkt[0] = 0x80;
    if (padding) pkt[0] |= 0x20;
    pkt[1] = static_cast<uint8_t>((marker ? 0x80 : 0) | 102);
    pkt[2] = static_cast<uint8_t>(seq >> 8);
    pkt[3] = static_cast<uint8_t>(seq);
    pkt[4] = static_cast<uint8_t>(ts >> 24);
    pkt[5] = static_cast<uint8_t>(ts >> 16);
    pkt[6] = static_cast<uint8_t>(ts >> 8);
    pkt[7] = static_cast<uint8_t>(ts);
    std::copy(payload.begin(), payload.end(), pkt.begin() + 12);
    if (padding) pkt.back() = 1;
    return pkt;
}

const std::vector<uint8_t> kIdr = {0x65, 0x01, 0x02};
const std::vector<uint8_t> kP = {0x41, 0x03, 0x04};

struct JitterSink {
    std::vector<std::vector<uint8_t>> frames;
    std::vector<std::pair<uint16_t, uint16_t>> nacks;
    bool keyframe = false;
    gnx::stream::VideoJitterBuffer::Emit emit() {
        return [this](const uint8_t* data, size_t size) {
            frames.emplace_back(data, data + size);
        };
    }
    gnx::stream::VideoJitterBuffer::NackFn nack() {
        return [this](uint16_t pid, uint16_t blp) { nacks.push_back({pid, blp}); };
    }
};

void feed(gnx::stream::VideoJitterBuffer& jitter, JitterSink& sink,
          const std::vector<uint8_t>& pkt, uint64_t now) {
    jitter.receive(pkt.data(), pkt.size(), now, sink.emit(), sink.nack(),
                   &sink.keyframe);
}

void test_video_complete_frame() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(10, 1000, true, kIdr), 0);
    EXPECT(sink.frames.size() == 1);
    EXPECT(!jitter.waiting_keyframe());
    EXPECT(sink.nacks.empty());
}

void test_video_retransmit() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    EXPECT(sink.frames.size() == 1);
    // Two-packet P frame: seq 2 then missing 3, marker on 4.
    feed(jitter, sink, rtp_packet(2, 2, false, kP), 10);
    feed(jitter, sink, rtp_packet(4, 2, true, kP), 20);
    EXPECT(sink.frames.size() == 1);
    EXPECT(!sink.nacks.empty());
    feed(jitter, sink, rtp_packet(3, 2, false, kP), 30);
    EXPECT(sink.frames.size() == 2);
}

void test_video_nack_retry() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(3, 2, true, kP), 10);
    const size_t first = sink.nacks.size();
    EXPECT(first >= 1);
    jitter.expire(20, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.nacks.size() == first);  // retry interval not elapsed
    jitter.expire(60, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.nacks.size() > first);
    const size_t after_retry = sink.nacks.size();
    jitter.expire(200, sink.emit(), sink.nack(), &sink.keyframe);
    jitter.expire(400, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.nacks.size() <= after_retry + 2);
}

void test_video_unrecoverable() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, kP), 10);
    jitter.expire(220, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(jitter.waiting_keyframe());
    EXPECT(sink.keyframe);
    feed(jitter, sink, rtp_packet(3, 3, true, kP), 230);
    EXPECT(sink.frames.size() == 1);  // P frame after loss is not decoded
}

void test_video_front_gap() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    // Next frame starts at seq 3; seq 2 never arrives. Internally the frame
    // looks complete, but the missing head must not be emitted after hold.
    feed(jitter, sink, rtp_packet(3, 2, true, kP), 10);
    jitter.expire(220, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(jitter.waiting_keyframe());
}

void test_video_hold_expiry() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, kP), 5);
    jitter.expire(100, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(!jitter.waiting_keyframe());
    jitter.expire(210, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(jitter.waiting_keyframe());
    EXPECT(sink.frames.size() == 1);
}

void test_video_padding() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 1, false, {}, true), 5);
    feed(jitter, sink, rtp_packet(3, 2, true, kP), 10);
    EXPECT(sink.frames.size() == 2);
    EXPECT(!jitter.waiting_keyframe());
}

void test_video_idr_recovery() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, kP), 5);
    jitter.expire(220, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(jitter.waiting_keyframe());
    feed(jitter, sink, rtp_packet(4, 3, true, kIdr), 230);
    EXPECT(!jitter.waiting_keyframe());
    EXPECT(sink.frames.size() == 2);
}

void test_video_overflow() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    for (uint16_t i = 0; i < 40; ++i)
        feed(jitter, sink, rtp_packet(static_cast<uint16_t>(10 + i), 100 + i,
                                     false, kP),
             10);
    EXPECT(jitter.stats().overflow > 0);
    EXPECT(sink.keyframe);
}

void test_video_seq_wrap() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(65534, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(0, 2, true, kP), 10);
    EXPECT(!sink.nacks.empty());
    feed(jitter, sink, rtp_packet(65535, 2, false, kP), 20);
    // Frame at ts 2 started at 65535 after wrap; seq 0 is the marker. After
    // the missing 65535 arrives the frame can complete if it is contiguous.
    EXPECT(sink.frames.size() == 2);
}

std::vector<uint8_t> fua(uint8_t nal, bool start, bool end,
                         const std::vector<uint8_t>& body) {
    std::vector<uint8_t> payload;
    payload.push_back(static_cast<uint8_t>(0x60 | 28));
    payload.push_back(static_cast<uint8_t>((start ? 0x80 : 0) | (end ? 0x40 : 0) |
                                           (nal & 0x1f)));
    payload.insert(payload.end(), body.begin(), body.end());
    return payload;
}

void test_fua_complete() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, false, fua(5, true, false, {0x11, 0x22})),
         0);
    feed(jitter, sink, rtp_packet(2, 1, true, fua(5, false, true, {0x33})), 1);
    EXPECT(sink.frames.size() == 1);
    if (sink.frames.size() == 1) {
        const auto& au = sink.frames[0];
        EXPECT(au.size() == 8);
        EXPECT(au[4] == 0x65 && au[5] == 0x11 && au[6] == 0x22 && au[7] == 0x33);
    }
}

void test_fua_missing_start() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, fua(1, false, false, {0xaa})), 10);
    feed(jitter, sink, rtp_packet(3, 2, true, fua(1, false, true, {0xbb})), 11);
    jitter.expire(300, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(jitter.waiting_keyframe());
}

void test_fua_missing_end() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, false, fua(5, true, false, {0x11})), 0);
    feed(jitter, sink, rtp_packet(2, 1, true, fua(5, false, false, {0x22})), 1);
    EXPECT(sink.frames.empty());
    EXPECT(jitter.stats().invalid >= 1);
    EXPECT(jitter.waiting_keyframe());
}

void test_stap_a() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    // STAP-A: SPS, PPS, IDR.
    const std::vector<uint8_t> stap = {0x78, 0x00, 0x02, 0x67, 0x42,
                                       0x00, 0x02, 0x68, 0xce, 0x00, 0x02,
                                       0x65, 0x01};
    feed(jitter, sink, rtp_packet(1, 1, true, stap), 0);
    EXPECT(sink.frames.size() == 1);
    if (sink.frames.size() == 1) EXPECT(sink.frames[0].size() == 18);

    gnx::stream::VideoJitterBuffer bad;
    JitterSink bad_sink;
    // Second NAL length runs past the packet.
    const std::vector<uint8_t> truncated = {0x78, 0x00, 0x02, 0x65, 0x01,
                                            0x00, 0x08, 0x41};
    feed(bad, bad_sink, rtp_packet(1, 1, true, truncated), 0);
    EXPECT(bad_sink.frames.empty());
    EXPECT(bad.stats().invalid >= 1);
}

void test_rtp_reorder() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(2, 1, true, fua(5, false, true, {0x33})), 0);
    EXPECT(sink.frames.empty());
    feed(jitter, sink, rtp_packet(1, 1, false, fua(5, true, false, {0x11})), 1);
    EXPECT(sink.frames.size() == 1);
}

void test_missing_middle_packet() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, fua(1, true, false, {0x01})), 10);
    feed(jitter, sink, rtp_packet(4, 2, true, fua(1, false, true, {0x03})), 11);
    EXPECT(sink.frames.size() == 1);
    EXPECT(!sink.nacks.empty());
    feed(jitter, sink, rtp_packet(3, 2, false, fua(1, false, false, {0x02})), 20);
    EXPECT(sink.frames.size() == 2);
}

void test_missing_last_fragment() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, fua(1, true, false, {0x01})), 10);
    feed(jitter, sink, rtp_packet(3, 2, false, fua(1, false, false, {0x02})), 11);
    jitter.expire(300, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(jitter.waiting_keyframe());
    EXPECT(jitter.stats().dropped >= 1);
}

void test_consecutive_frame_loss() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, false, kP), 10);
    feed(jitter, sink, rtp_packet(4, 3, false, kP), 11);
    jitter.expire(400, sink.emit(), sink.nack(), &sink.keyframe);
    EXPECT(sink.frames.size() == 1);
    EXPECT(jitter.waiting_keyframe());
    feed(jitter, sink, rtp_packet(6, 4, true, kP), 410);
    EXPECT(sink.frames.size() == 1);  // later P frames stay blocked
}

void test_pli_idr_recovery() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    jitter.require_keyframe(&sink.keyframe);
    EXPECT(sink.keyframe);
    EXPECT(jitter.waiting_keyframe());
    feed(jitter, sink, rtp_packet(2, 2, true, kP), 10);
    EXPECT(sink.frames.size() == 1);
    feed(jitter, sink, rtp_packet(3, 3, true, kIdr), 20);
    EXPECT(sink.frames.size() == 2);
    EXPECT(!jitter.waiting_keyframe());
}

void test_decoder_reinit_gate() {
    // A decoder flush is modeled here as a fresh keyframe gate: after reset,
    // P frames from the previous generation must not be emitted, and the next
    // IDR starts a new generation.
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 0);
    feed(jitter, sink, rtp_packet(2, 2, true, kP), 10);
    EXPECT(sink.frames.size() == 2);
    jitter.reset();
    EXPECT(jitter.waiting_keyframe());
    EXPECT(jitter.stats().packets == 0);
    feed(jitter, sink, rtp_packet(3, 3, true, kP), 20);
    EXPECT(sink.frames.size() == 2);
    feed(jitter, sink, rtp_packet(4, 4, true, kIdr), 30);
    EXPECT(sink.frames.size() == 3);
}

void test_marker_not_last() {
    gnx::stream::VideoJitterBuffer jitter;
    JitterSink sink;
    // Hold the marker packet until the later packet of the same timestamp is
    // present, so assembly sees a marker that is not on the last sequence.
    feed(jitter, sink, rtp_packet(2, 1, false, kP), 0);
    feed(jitter, sink, rtp_packet(1, 1, true, kIdr), 1);
    EXPECT(sink.frames.empty());
    EXPECT(jitter.stats().invalid >= 1);
}

void test_stream_log_redaction() {
    const std::string line = gnx::sanitize_diagnostic(
        "send [control sid=0] {\"accessKey\":\"4BDB3609-C1F1-4195-9B37-FEFF45DA8B8E\","
        "\"message\":\"authorizationRequest\"} "
        "clientAppInstallId=c97d7ee0-73b2-4239-bf1d-9d805a338429");
    EXPECT(line.find("4BDB3609-C1F1-4195-9B37-FEFF45DA8B8E") == std::string::npos);
    EXPECT(line.find("c97d7ee0-73b2-4239-bf1d-9d805a338429") == std::string::npos);
}

void test_audio_reorder_and_gaps() {
    gnx::stream::AudioJitterBuffer buffer;
    const uint8_t packet[] = {9, 9};
    std::vector<uint8_t> out;
    uint32_t skipped = 0;
    buffer.push(1, packet, sizeof(packet));
    buffer.push(3, packet, sizeof(packet));
    buffer.push(2, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped) && skipped == 0);
    EXPECT(buffer.pop(out, &skipped) && skipped == 0);
    EXPECT(buffer.pop(out, &skipped) && skipped == 0);

    buffer.push(4, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped) && skipped == 0);
    buffer.push(6, packet, sizeof(packet));
    for (uint16_t seq = 7; seq <= 12; ++seq)
        buffer.push(seq, packet, sizeof(packet));
    EXPECT(!buffer.pop(out, &skipped));  // seq 5 missing, only 7 later packets
    buffer.push(13, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(skipped == 1);  // seq 5 given up once 8 later packets are held
}

void test_audio_gap_over_eight() {
    gnx::stream::AudioJitterBuffer buffer;
    const uint8_t packet[] = {1};
    std::vector<uint8_t> out;
    uint32_t skipped = 0;
    buffer.push(1, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    for (uint16_t seq = 12; seq <= 19; ++seq)
        buffer.push(seq, packet, sizeof(packet));
    EXPECT(buffer.pop(out, &skipped));
    EXPECT(skipped == 10);  // 2..11 missing
}

void test_audio_plc() {
    int err = 0;
    OpusDecoder* dec = opus_decoder_create(48000, 2, &err);
    EXPECT(dec != nullptr && err == OPUS_OK);
    if (!dec) return;
    int16_t pcm[960 * 2];
    int concealed = opus_decode(dec, nullptr, 0, pcm, 960, 0);
    EXPECT(concealed == 960);
    opus_decoder_destroy(dec);
}

void test_audio_inbox() {
    gnx::stream::AudioInbox inbox;
    const uint8_t packet[] = {1, 2, 3};
    for (int i = 0; i < 50; ++i)
        EXPECT(!inbox.push(static_cast<uint16_t>(i), packet, sizeof(packet)));
    EXPECT(inbox.size() == 50);
    EXPECT(inbox.push(50, packet, sizeof(packet)));
    EXPECT(inbox.overflow() == 1);
    EXPECT(inbox.discarded() == 1);
    EXPECT(inbox.size() == 50);
    std::deque<gnx::stream::AudioInbox::Packet> batch;
    inbox.swap_out(batch);
    EXPECT(batch.size() == 50);
    EXPECT(batch.front().seq == 1);  // oldest seq 0 was dropped
    EXPECT(inbox.push(51, packet, sizeof(packet)) == false);
    EXPECT(inbox.size() == 1);
}

void test_oauth_interval() {
    EXPECT(gnx::device_code_poll_interval("authorization_pending", 5) == 5);
    EXPECT(gnx::device_code_poll_interval("slow_down", 5) == 10);
    EXPECT(gnx::device_code_poll_interval("slow_down", 10) == 15);
    EXPECT(gnx::device_code_poll_interval("slow_down", 0) == 6);
}

void test_profiles() {
    auto full = gnx::stream_profile(gnx::QualityTier::P1080HQ, 0);
    EXPECT(full.bitrate_kbps == 30000 && full.fps == 60 && full.width == 1920);
    auto balanced = gnx::stream_profile(gnx::QualityTier::P1080HQ, 1);
    EXPECT(balanced.bitrate_kbps == 22500 && balanced.fps == 60);
    auto battery = gnx::stream_profile(gnx::QualityTier::P1080HQ, 2);
    EXPECT(battery.bitrate_kbps == 15000 && battery.fps == 30);
    auto p720 = gnx::stream_profile(gnx::QualityTier::P720, 2);
    EXPECT(p720.bitrate_kbps == 5000 && p720.fps == 30 && p720.width == 1280);
}

void test_debug_sanitize() {
    const std::string raw =
        "Authorization: Bearer abc.def.ghi refresh_token=SECRET "
        "gsToken=GSTOKEN device_code=DEV user_code=ABCD-EFGH "
        "a=ice-pwd:hunter2 Cookie: session=xyz "
        "accessKey=KEY123 clientAppInstallId=INSTALL99 "
        "peer 203.0.113.9 and 2001:db8:85a3::8a2e:370:7334 "
        "mac aa:bb:cc:dd:ee:ff";
    const std::string clean = gnx::sanitize_diagnostic(raw);
    EXPECT(clean.find("abc.def.ghi") == std::string::npos);
    EXPECT(clean.find("SECRET") == std::string::npos);
    EXPECT(clean.find("GSTOKEN") == std::string::npos);
    EXPECT(clean.find("DEV") == std::string::npos);
    EXPECT(clean.find("ABCD-EFGH") == std::string::npos);
    EXPECT(clean.find("hunter2") == std::string::npos);
    EXPECT(clean.find("session=xyz") == std::string::npos);
    EXPECT(clean.find("203.0.113.9") == std::string::npos);
    EXPECT(clean.find("2001:db8") == std::string::npos);
    EXPECT(clean.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    EXPECT(clean.find("KEY123") == std::string::npos);
    EXPECT(clean.find("INSTALL99") == std::string::npos);
    const std::string uuid = gnx::sanitize_diagnostic(
        "DELETE https://mxc.example/v5/sessions/cloud/"
        "92B2439D-EF2E-4287-A2C8-29CED26430F3");
    EXPECT(uuid.find("92B2439D-EF2E-4287-A2C8-29CED26430F3") == std::string::npos);
    EXPECT(uuid.find("{uuid}") != std::string::npos);
    gnx::HttpTiming timing;
    EXPECT(std::string(gnx::http_failure_stage(CURLE_COULDNT_RESOLVE_HOST,
                                               timing)) == "dns");
    EXPECT(std::string(gnx::http_failure_stage(CURLE_PEER_FAILED_VERIFICATION,
                                               timing)) == "tls");
    EXPECT(std::string(gnx::http_failure_stage(CURLE_OPERATION_TIMEDOUT,
                                               timing)) == "transfer");

    EXPECT(gnx::diagnostic_endpoint(
               "https://uks.gssv-play-prod.xboxlive.com/v5/sessions/cloud/"
               "SECRETSESSION/state?sig=1") ==
           "uks.gssv-play-prod.xboxlive.com /v5/sessions/cloud/{session}/state");
    EXPECT(gnx::diagnostic_endpoint(
               "https://uks.gssv-play-prod.xboxlive.com/v5/sessions/cloud/play")
               .find("/play") != std::string::npos);

    const std::string summary = gnx::summarize_service_body(
        R"({"state":"WaitingForResources","sessionPath":"private",)"
        R"("errorDetails":{"code":"AgentCommandError","message":"busy"},)"
        R"("gsToken":"nope"})");
    EXPECT(summary.find("WaitingForResources") != std::string::npos);
    EXPECT(summary.find("AgentCommandError") != std::string::npos);
    EXPECT(summary.find("private") == std::string::npos);
    EXPECT(summary.find("nope") == std::string::npos);
    EXPECT(summary.find("sessionPath=present") != std::string::npos);

    EXPECT(gnx::ice_candidate_kind(
               "candidate:1 1 UDP 1 203.0.113.9 9002 typ host") == "host");
}

void test_debug_report_file() {
    const char* path = "/tmp/green-nx-debug-report-test.txt";
    const char* prev = "/tmp/green-nx-debug-report-prev-test.txt";
    std::remove(path);
    std::remove(prev);
    gnx::debug_report_begin(path, prev);
    EXPECT(gnx::debug_report_active());
    gnx::debug_report_event("session", "request start Bearer leaked-token");
    gnx::HttpResponse response;
    response.status = 503;
    response.body = R"({"errorDetails":{"code":"Busy"},"gsToken":"secret"})";
    gnx::debug_report_http("POST",
                           "https://example.gssv-play-prod.xboxlive.com/"
                           "v5/sessions/cloud/play",
                           &response, 42, nullptr);
    std::string big(300, 'x');
    for (int i = 0; i < 1200; ++i) gnx::debug_report_sample(big);
    gnx::debug_report_event("session", "still recorded after cap");
    gnx::debug_report_close();

    std::ifstream in(path);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    EXPECT(body.find("request start") != std::string::npos);
    EXPECT(body.find("leaked-token") == std::string::npos);
    EXPECT(body.find("http=503") != std::string::npos);
    EXPECT(body.find("Busy") != std::string::npos);
    EXPECT(body.find("secret") == std::string::npos);
    EXPECT(body.size() <= gnx::kDebugReportLimit);
    EXPECT(body.find("truncated") != std::string::npos);

    gnx::debug_report_begin(path, prev);
    gnx::debug_report_event("app", "second run");
    gnx::debug_report_close();
    std::ifstream previous(prev);
    std::string old((std::istreambuf_iterator<char>(previous)),
                    std::istreambuf_iterator<char>());
    EXPECT(old.find("request start") != std::string::npos);

    gnx::debug_report_begin("/no/such/green-nx/debug-report.txt", "");
    EXPECT(gnx::debug_report_write_failed());
    gnx::debug_report_event("app", "must not throw");
    gnx::debug_report_close();
}

void test_sdp_redact() {
    const std::string sdp =
        "a=ice-ufrag:abcd\r\na=ice-pwd:supersecret\r\na=ice-pwd:other\n";
    const std::string red = gnx::redact_sdp_secrets(sdp);
    EXPECT(red.find("supersecret") == std::string::npos);
    EXPECT(red.find("other") == std::string::npos);
    EXPECT(red.find("a=ice-ufrag:abcd") != std::string::npos);
    EXPECT(red.find("[redacted]") != std::string::npos);
}

void test_cover_ids() {
    EXPECT(gnx::cover_title_id_ok("FORZAHORIZON5"));
    EXPECT(!gnx::cover_title_id_ok("../etc"));
    EXPECT(!gnx::cover_title_id_ok("a/b"));
    EXPECT(!gnx::cover_title_id_ok(""));
}

void test_teredo() {
    std::string ipv4;
    int port = 0;
    // 192.0.2.45, UDP port 40000, both fields bit-inverted in the address.
    EXPECT(gnx::decode_teredo("2001:0000:4136:e378:8000:63bf:3fff:fdd2", &ipv4,
                              &port));
    EXPECT(ipv4 == "192.0.2.45");
    EXPECT(port == 40000);

    ipv4 = "unchanged";
    port = -1;
    // Compressed or shortened forms do not have eight colon-separated groups.
    EXPECT(!gnx::decode_teredo("2001:0:4136:e378:8000:63bf:fdd2", &ipv4,
                               &port));
    EXPECT(!gnx::decode_teredo("2001::1", &ipv4, &port));
    EXPECT(!gnx::decode_teredo("2002:0000:4136:e378:8000:63bf:3fff:fdd2", &ipv4,
                               &port));
    EXPECT(!gnx::decode_teredo("2001:0000:4136:e378:8000:63bf:3fff:fdd", &ipv4,
                               &port));
    EXPECT(!gnx::decode_teredo("192.0.2.45", &ipv4, &port));
    EXPECT(ipv4 == "unchanged");
    EXPECT(port == -1);
}

}  // namespace

int main() {
    test_search();
    test_merge_ads();
    test_sdp();
    test_input();
    test_audio_jitter();
    test_preferred_region();
    test_teredo();
    test_video_complete_frame();
    test_video_retransmit();
    test_video_nack_retry();
    test_video_unrecoverable();
    test_video_front_gap();
    test_video_hold_expiry();
    test_video_padding();
    test_video_idr_recovery();
    test_video_overflow();
    test_video_seq_wrap();
    test_fua_complete();
    test_fua_missing_start();
    test_fua_missing_end();
    test_stap_a();
    test_rtp_reorder();
    test_missing_middle_packet();
    test_missing_last_fragment();
    test_consecutive_frame_loss();
    test_pli_idr_recovery();
    test_decoder_reinit_gate();
    test_marker_not_last();
    test_stream_log_redaction();
    test_audio_reorder_and_gaps();
    test_audio_gap_over_eight();
    test_audio_plc();
    test_audio_inbox();
    test_oauth_interval();
    test_profiles();
    test_sdp_redact();
    test_debug_sanitize();
    test_debug_report_file();
    test_cover_ids();
    if (g_fails) {
        std::fprintf(stderr, "%d check(s) failed\n", g_fails);
        return 1;
    }
    std::printf("host tests passed\n");
    return 0;
}
