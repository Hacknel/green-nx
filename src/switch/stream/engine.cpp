#include "engine.hpp"

#include "../../core/debug_report.hpp"
#include "../../core/sdp_redact.hpp"
#include "../../core/stream_profile.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <malloc.h>
#include <sstream>
#include <cstring>

extern "C" {
#include <peer.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
}

#ifdef __SWITCH__
#include <switch.h>
#endif

extern "C" void gnx_peer_log_set(void (*cb)(const char* line));

#ifndef GNX_VERSION
#define GNX_VERSION "dev"
#endif

namespace {
// libpeer's LOG_REDIRECT sink funnels through this single active engine.
gnx::stream::Engine* g_log_engine = nullptr;

// Route ffmpeg's own diagnostics (H.264 reference errors, concealment, ...)
// into stream-log; without this the decoder's complaints are invisible.
void av_log_capture(void* avcl, int level, const char* fmt, va_list vl) {
    (void)avcl;
    if (level > AV_LOG_WARNING) return;
    static std::atomic<int> lines{0};
    if (lines.fetch_add(1) >= 300) return;  // never flood the SD card
    char buf[256];
    vsnprintf(buf, sizeof(buf), fmt, vl);
    size_t n = std::strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    if (n && g_log_engine)
        g_log_engine->log(std::string("ffmpeg| ") + buf);
}

void install_av_log_capture() { av_log_set_callback(&av_log_capture); }

// libsrtp + usrsctp are process-wide: initialized with the first Engine and
// released once, by Engine::global_shutdown, on the way out of the app.
bool g_peer_initialized = false;
}

namespace gnx::stream {

namespace {
// Safety cap only: each queue entry is one H.264 NALU, and pump_video drains
// the whole queue every render frame, so this is normally near-empty. Dropping
// individual NALUs corrupts the stream, so on overflow we clear and recover
// with a keyframe instead.
constexpr size_t kMaxQueuedVideo = 64;

struct TierProfile {
    int width, height, bitrate_kbps, fps;
};

TierProfile tier_profile(QualityTier tier, int budget) {
    StreamProfile asked = stream_profile(tier, budget);
    return {asked.width, asked.height, asked.bitrate_kbps, asked.fps};
}

// Extract "candidate:..." lines from a local SDP for the /ice POST.
std::vector<std::string> local_candidates_from_sdp(const std::string& sdp) {
    std::vector<std::string> out;
    size_t at = 0;
    while ((at = sdp.find("a=candidate:", at)) != std::string::npos) {
        size_t end = sdp.find_first_of("\r\n", at);
        out.push_back(sdp.substr(at + 2, end - at - 2));
        at = end == std::string::npos ? sdp.size() : end;
    }
    return out;
}

std::string ufrag_from_sdp(const std::string& sdp) {
    size_t at = sdp.find("a=ice-ufrag:");
    if (at == std::string::npos) return "";
    at += std::strlen("a=ice-ufrag:");
    size_t end = sdp.find_first_of("\r\n", at);
    return sdp.substr(at, end - at);
}

}  // namespace

Engine::Engine(XboxAuth& auth, SDL_Renderer* renderer)
    : auth_(auth), renderer_(renderer) {
    http_.set_abort_flag(&quit_);  // don't block shutdown on an HTTP call
    // One-time global init of libsrtp + usrsctp. Without this, srtp_create()
    // fails (no inbound SRTP -> no decryptable video) and usrsctp never
    // associates (data channels never open). Idempotent guard: Engine is a
    // singleton, but be safe.
    if (!g_peer_initialized) {
        peer_init();
        g_peer_initialized = true;
    }
}

// usrsctp's two service threads ("SCTP timer", "SCTP iterator") run until
// usrsctp_finish(). Nothing used to call it, so they were still running when
// main() returned -- and the moment hbloader unmapped the NRO underneath
// them, they faulted on their next instruction (Instruction Abort, crash
// report with the NRO already gone from the module list). Call this once,
// after the last Engine is destroyed and before the app exits.
void Engine::global_shutdown() {
    if (!g_peer_initialized) return;
    g_peer_initialized = false;
    peer_deinit();
}

Engine::~Engine() { stop(); }

void Engine::log(const std::string& line) {
    const std::string safe = sanitize_diagnostic(line);
    std::lock_guard<std::mutex> lock(log_mutex_);
    if (!log_file_) return;
    std::fprintf(log_file_, "[%8llu] %s\n",
                 static_cast<unsigned long long>(SDL_GetTicks64()),
                 safe.c_str());
}

void Engine::reset_video_pipeline(const char* reason) {
    const auto gen = jitter_.stats();
    session_video_.packets += gen.packets;
    session_video_.frames += gen.frames;
    session_video_.dropped += gen.dropped;
    session_video_.nacks += gen.nacks;
    session_video_.resyncs += gen.resyncs;
    session_video_.nack_retries += gen.nack_retries;
    session_video_.overflow += gen.overflow;
    session_video_.invalid += gen.invalid;
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_queue_.clear();
        stream_gen_.fetch_add(1, std::memory_order_relaxed);
    }
    jitter_.reset();
    jitter_generation_++;
    decoder_flush_.store(true, std::memory_order_relaxed);
    video_resync_.store(false, std::memory_order_relaxed);
    if (reason) log(reason);
}

void Engine::note_present(uint32_t present_ms) {
    last_present_ms_.store(present_ms, std::memory_order_relaxed);
    presented_frames_.fetch_add(1, std::memory_order_relaxed);
    if (!first_presented_.exchange(true)) {
        debug_report_event(
            "webrtc",
            "first frame presented startup_ms=" +
                std::to_string(SDL_GetTicks64() - stream_epoch_));
    }
}

void Engine::sample_metrics(float mbps, float loss_pct) {
    auto video = jitter_.stats();
    auto audio = audio_.stats();
    size_t queue = 0;
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        queue = video_queue_.size();
    }
    const uint32_t packets_session = session_video_.packets + video.packets;
    const uint32_t frames_session = session_video_.frames + video.frames;
    const uint32_t dropped_session = session_video_.dropped + video.dropped;
    const uint32_t nacks_session = session_video_.nacks + video.nacks;
    const uint32_t idr_session = session_video_.resyncs + video.resyncs;
    const uint32_t invalid_session = session_video_.invalid + video.invalid;
    const uint32_t decoded = decoded_frames_.load();
    const uint32_t presented = presented_frames_.load();
    const uint32_t repeated = pace_repeat_total_.load();
    const Uint64 now_ticks = SDL_GetTicks64();
    uint32_t decode_fps = 0, present_fps = 0;
    uint32_t interval_packets = packets_session - metrics_packets_;
    uint32_t interval_frames = frames_session - metrics_frames_;
    uint32_t interval_decoded = decoded - metrics_decoded_;
    uint32_t interval_presented = presented - metrics_presented_;
    uint32_t interval_repeated = repeated - metrics_repeated_;
    if (metrics_sample_ticks_ && now_ticks > metrics_sample_ticks_) {
        const uint32_t dt = static_cast<uint32_t>(now_ticks - metrics_sample_ticks_);
        decode_fps = interval_decoded * 1000u / dt;
        present_fps = interval_presented * 1000u / dt;
    }
    metrics_sample_ticks_ = now_ticks;
    metrics_decoded_ = decoded;
    metrics_presented_ = presented;
    metrics_repeated_ = repeated;
    metrics_packets_ = packets_session;
    metrics_frames_ = frames_session;
    std::string line =
        "video packets=" + std::to_string(packets_session) +
        " packets_gen=" + std::to_string(video.packets) +
        " frames_rx=" + std::to_string(frames_session) +
        " frames_gen=" + std::to_string(video.frames) +
        " jitter_gen=" + std::to_string(jitter_generation_) +
        " decoded=" + std::to_string(decoded) +
        " presented=" + std::to_string(presented) +
        " unique_presented=" + std::to_string(presented) +
        " repeated=" + std::to_string(repeated) +
        " skipped=" + std::to_string(pace_skip_total_.load()) +
        " dropped=" + std::to_string(dropped_session) +
        " dropped_gen=" + std::to_string(video.dropped) +
        " invalid_au=" + std::to_string(invalid_session) +
        " interval_packets=" + std::to_string(interval_packets) +
        " interval_frames=" + std::to_string(interval_frames) +
        " interval_decoded=" + std::to_string(interval_decoded) +
        " interval_presented=" + std::to_string(interval_presented) +
        " interval_repeated=" + std::to_string(interval_repeated) +
        " requested_fps=" + std::to_string(requested_fps_) +
        " decode_fps=" + std::to_string(decode_fps) +
        " present_fps=" + std::to_string(present_fps) +
        " cadence_fps=" +
        std::to_string(source_refresh_period_.load() == 2 ? 30 : 60) +
        " arrival_max_ms=" + std::to_string(video_arrival_max_ms_.load()) +
        " jitter_ms=" + std::to_string(video_jitter_ms_.load()) +
        " decode_avg_ms=" +
        std::to_string(decoded_frames_.load()
                           ? decode_ms_sum_.load() / decoded_frames_.load()
                           : 0) +
        " decode_max_ms=" + std::to_string(decode_ms_max_.load()) +
        " decode_gap_max_ms=" + std::to_string(decode_gap_max_ms_.load()) +
        " present_max_ms=" + std::to_string(present_ms_max_.load()) +
        " nacks=" + std::to_string(nacks_session) +
        " nacks_gen=" + std::to_string(video.nacks) +
        " pli=" + std::to_string(pli_sent_.load()) +
        " idr_waits=" + std::to_string(idr_session) +
        " idr_waits_gen=" + std::to_string(video.resyncs) +
        " queue=" + std::to_string(queue) +
        " decode_ms=" + std::to_string(last_decode_ms_.load()) +
        " present_ms=" + std::to_string(last_present_ms_.load()) +
        " nvdec_errors=" + std::to_string(decode_errors_.load()) +
        " mbps=" + std::to_string(mbps) +
        " loss_pct=" + std::to_string(loss_pct) +
        " audio rx=" + std::to_string(audio.received) +
        " lost=" + std::to_string(audio.lost) +
        " plc=" + std::to_string(audio.plc) +
        " discarded=" + std::to_string(audio.discarded) +
        " overflow=" + std::to_string(audio.overflow) +
        " underruns=" + std::to_string(audio.underruns) +
        " buffer_ms=" + std::to_string(audio.queue_ms) +
        " inbox=" + std::to_string(audio.inbox) +
        " ema_ms=" + std::to_string(audio.ema_ms) +
        " adj_ppm=" + std::to_string(audio.adj_ppm) +
        " underrun_queue_ms=" + std::to_string(audio.underrun_queue_ms) +
        " audio_decode_gap_ms=" + std::to_string(audio.decode_gap_ms) +
        " audio_arrival_max_ms=" + std::to_string(audio_arrival_max_ms_.load());
#ifdef __SWITCH__
    // UsedMemorySize/TotalMemorySize are the process memory pool, not the
    // heap. In title mode that pool is reserved up front, so the two stay
    // nearly equal even when the heap still has free space.
    u64 used = 0, total = 0, heap_region = 0;
    if (R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize,
                               CUR_PROCESS_HANDLE, 0))) {
        if (used > peak_used_memory_) peak_used_memory_ = used;
        line += " proc_pool_used=" + std::to_string(used);
    }
    if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize,
                               CUR_PROCESS_HANDLE, 0)))
        line += " proc_pool_total=" + std::to_string(total);
    if (peak_used_memory_)
        line += " proc_pool_peak=" + std::to_string(peak_used_memory_);
    if (R_SUCCEEDED(svcGetInfo(&heap_region, InfoType_HeapRegionSize,
                               CUR_PROCESS_HANDLE, 0)))
        line += " heap_region_bytes=" + std::to_string(heap_region);
    struct mallinfo heap = mallinfo();
    if (static_cast<u64>(heap.uordblks) > heap_peak_)
        heap_peak_ = static_cast<u64>(heap.uordblks);
    line += " heap_used=" + std::to_string(heap.uordblks) +
            " heap_free=" + std::to_string(heap.fordblks) +
            " heap_peak=" + std::to_string(heap_peak_);
    line += appletGetOperationMode() == AppletOperationMode_Console
                ? " mode=docked"
                : " mode=handheld";
#endif
    debug_report_sample(line);
}

void Engine::set_launch_title(std::string name, bool owned, bool subscription,
                              bool ad_playable) {
    launch_name_ = std::move(name);
    launch_owned_ = owned;
    launch_subscription_ = subscription;
    launch_ad_playable_ = ad_playable;
}

void Engine::start(const std::string& title_id, QualityTier tier,
                   const std::string& locale, bool ad_supported) {
    home_server_id_.clear();
    ad_supported_ = ad_supported;
    start_common(title_id, tier, locale);
}

void Engine::start_home(const std::string& server_id, QualityTier tier,
                        const std::string& locale) {
    home_server_id_ = server_id;
    ad_supported_ = false;
    start_common("(your console)", tier, locale);
}

void Engine::start_common(const std::string& title_id, QualityTier tier,
                          const std::string& locale) {
    stop();
    title_id_ = title_id;
    tier_ = tier;
    locale_ = locale;
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_file_) std::fclose(log_file_);
#ifdef __SWITCH__
        // Keep the previous session's log: rotate instead of overwrite.
        std::remove("sdmc:/switch/green-nx/stream-log-prev.txt");
        std::rename("sdmc:/switch/green-nx/stream-log.txt",
                    "sdmc:/switch/green-nx/stream-log-prev.txt");
        log_file_ = std::fopen("sdmc:/switch/green-nx/stream-log.txt", "w");
        // Logging is diagnostic and must not stall the sole RTP socket pump.
        // A synchronous fflush for the once-per-second audio line was enough
        // to produce a small regular video hitch on SD cards. Keep the session
        // in memory and let fclose() flush it on clean stream shutdown (fail()
        // flushes once so an error report still reaches the card).
        if (log_file_) std::setvbuf(log_file_, nullptr, _IOFBF, 256 * 1024);
#else
        log_file_ = stderr;
#endif
    }
    g_log_engine = this;
    gnx_peer_log_set([](const char* line) {
        if (g_log_engine) g_log_engine->log(std::string("  peer| ") + line);
        if (line && std::strstr(line, "SO_RCVBUF"))
            debug_report_event("socket", line);
    });
    const char* tier_name = tier == QualityTier::P720      ? "720p/android"
                            : tier == QualityTier::P1080   ? "1080p/windows"
                                                           : "1080pHQ/tizen";
    log("green-nx v" GNX_VERSION " | stream start: " + title_id + " | tier " +
        tier_name +
        (pacing_ == VideoPacing::Smooth ? " | pacing smooth" : ""));
    connect_started_ = SDL_GetTicks64();
    first_video_rtp_ = false;
    first_audio_rtp_ = false;
    first_decoded_ = false;
    first_presented_ = false;
    decoded_frames_ = 0;
    presented_frames_ = 0;
    decode_errors_ = 0;
    pace_repeat_total_ = 0;
    pace_skip_total_ = 0;
    decode_ms_max_ = 0;
    decode_ms_sum_ = 0;
    decode_gap_max_ms_ = 0;
    present_ms_max_ = 0;
    video_arrival_max_ms_ = 0;
    video_jitter_ms_ = 0;
    audio_arrival_max_ms_ = 0;
    last_video_arrival_ = 0;
    last_audio_arrival_ = 0;
    have_video_rtp_ts_ = false;
    video_jitter_q4_ = 0;
    StreamProfile asked = stream_profile(tier, stream_budget_);
    requested_fps_ = asked.fps;
    session_video_ = {};
    jitter_generation_ = 0;
    metrics_sample_ticks_ = 0;
    metrics_decoded_ = metrics_presented_ = metrics_repeated_ = 0;
    metrics_packets_ = metrics_frames_ = 0;
    decoder_flush_ = false;
    video_resync_ = false;
    wait_resources_started_ = 0;
    debug_report_event(
        "session",
        std::string("stream preparation start title=") + title_id +
            " account_index=" + std::to_string(account_index_) +
            " region=" +
            (preferred_region_.empty() ? "Automatic" : "selected") +
            " bypass=" + (region_bypass_ ? "on" : "off") +
            " tier=" + tier_name +
            " fps=" + std::to_string(asked.fps) +
            " bitrate_kbps=" + std::to_string(asked.bitrate_kbps) +
            " budget=" + std::to_string(stream_budget_) + " codec=H.264" +
            " title_name=" + (launch_name_.empty() ? title_id : launch_name_) +
            " owned=" + (launch_owned_ ? "yes" : "no") +
            " subscription=" + (launch_subscription_ ? "yes" : "no") +
            " ad_playable=" + (launch_ad_playable_ ? "yes" : "no") +
            " offer=" +
            (home_server_id_.empty()
                 ? (tier == QualityTier::P720
                        ? "android"
                        : tier == QualityTier::P1080 ? "windows" : "tizen")
                 : "android"));
    quit_ = false;
    got_frame_ = false;
    channels_open_ = false;
    handshake_done_ = false;
    server_ended_ = false;
    reconnect_requested_ = false;
    resuming_ = false;
    last_media_ticks_ = 0;
    worker_tick_ = 0;
    input_sent_ = 0;
    input_drop_lock_ = 0;
    input_send_fail_ = 0;
    input_rx_ = 0;
    input_rx_last_ = 0;
    input_backoff_until_ = 0;
    input_backoff_skips_ = 0;
    input_idle_skips_ = 0;
    last_pad_ = PadSnapshot{};
    last_pad_send_ = 0;
    pad_dirty_ = true;
    manual_recovery_requests_ = 0;
    last_manual_recovery_ = 0;
    peer_state_ = PEER_CONNECTION_NEW;  // previous session left it CLOSED
    pli_sent_ = 0;
    // Cumulative, and the HUD's bitrate window starts from zero in run_peer:
    // carrying the previous stream's total over shows one absurd first sample.
    video_bytes_ = 0;
    install_av_log_capture();
    jitter_.reset();
    next_present_counter_ = 0;  // first frame presents immediately, then paced
    state_ = EngineState::StartingSession;
    if (!video_.init(renderer_)) {
        video_.shutdown();
        fail("Video decoder failed to start");
        return;
    }
#ifdef __SWITCH__
    if (!video_.hardware()) {
        video_.shutdown();
        fail("Hardware video decoding is unavailable. Start green-nx in title "
             "mode: hold R while opening an installed game.");
        return;
    }
#endif
    if (!audio_.init()) {
        video_.shutdown();
        audio_.shutdown();
        fail("Audio output failed to start");
        return;
    }
    audio_.set_gain(audio_gain_);
#ifdef __SWITCH__
    shared_frame_ = av_frame_alloc();
    present_frame_ = av_frame_alloc();
    shared_frame_valid_ = false;
    shared_frame_seq_ = 0;
    last_present_seq_ = 0;
    present_hold_refreshes_ = 0;
    smooth_have_present_ = false;
    smooth_refresh_phase_ = 0;
    source_refresh_period_ = 1;
    source_fast_streak_ = source_slow_streak_ = 0;
    last_decode_ticks_ = 0;
    pace_new_ = pace_repeat_ = 0;
    pace_hold1_ = pace_hold2_ = pace_hold3_ = pace_hold4p_ = 0;
    pace_skip_ = 0;
#endif
    stream_epoch_ = SDL_GetTicks64();
    thread_ = std::thread(&Engine::worker, this);
#ifdef __SWITCH__
    // Decode runs on its own thread so hardware-decode latency never delays
    // input polling or the vsync-paced present on the main thread.
    decode_thread_ = std::thread(&Engine::decode_loop, this);
#endif
}

void Engine::stop() {
    quit_ = true;
    video_cv_.notify_all();  // wake the decode thread so it can see quit_
    if (thread_.joinable()) thread_.join();
    if (decode_thread_.joinable()) decode_thread_.join();
    if (g_log_engine == this) {
        gnx_peer_log_set(nullptr);
        g_log_engine = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_file_ && log_file_ != stderr) std::fclose(log_file_);
        log_file_ = nullptr;
    }
    {
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        if (peer_) {
            peer_connection_close(peer_);
            peer_connection_destroy(peer_);
            peer_ = nullptr;
        }
    }
    video_.shutdown();
    audio_.shutdown();
    {
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_queue_.clear();
    }
#ifdef __SWITCH__
    {
        // Decode thread is joined; safe to release the hand-off frames (unrefs
        // any held NVTEGRA surface back to the decoder's pool).
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (shared_frame_) av_frame_free(&shared_frame_);
        if (present_frame_) av_frame_free(&present_frame_);
        for (SmoothFrame& queued : smooth_frames_)
            if (queued.frame) av_frame_free(&queued.frame);
        smooth_frames_.clear();
        shared_frame_valid_ = false;
    }
#endif
    if (state_ != EngineState::Failed) state_ = EngineState::Stopped;
}

std::string Engine::status() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

std::string Engine::error() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return error_;
}

void Engine::set_status(const std::string& status) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = status;
}

// Orderly end of a session that the server closed on us. Not a failure: the
// UI treats Stopped as "go back to the library", so the user lands in the menu
// the way they would after ending the stream themselves.
void Engine::end_session() {
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_file_) std::fflush(log_file_);
    }
    set_status("Session ended");
    state_ = EngineState::Stopped;
}

void Engine::fail(const std::string& error) {
    std::string safe = sanitize_diagnostic(error);
    log("FAIL: " + safe);
    debug_report_event("session", "failed: " + safe);
    {
        // The log is fully buffered (setvbuf in start_common); a failure is
        // exactly when it must survive on the card, and the stream is dead
        // here so one synchronous flush costs nothing.
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_file_) std::fflush(log_file_);
    }
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        error_ = safe;
    }
    state_ = EngineState::Failed;
}

// ---- libpeer callbacks ----------------------------------------------------

void Engine::on_video(uint8_t* data, size_t size, void* user) {
    // Called on the worker thread inside peer_connection_loop() (peer_mutex_
    // held). `data` is a raw RTP packet; the jitter buffer reorders/assembles
    // complete access units and only emits clean, keyframe-anchored frames.
    auto* self = static_cast<Engine*>(user);
    self->last_media_ticks_.store(SDL_GetTicks64(), std::memory_order_relaxed);
    self->video_bytes_.fetch_add(size, std::memory_order_relaxed);  // HUD bitrate
    if (!self->first_video_rtp_.exchange(true))
        debug_report_event("webrtc", "first video RTP");
    Uint64 arrived = SDL_GetTicks64();
    uint32_t gap_ms = 0;
    if (self->last_video_arrival_ && arrived > self->last_video_arrival_) {
        gap_ms = static_cast<uint32_t>(arrived - self->last_video_arrival_);
        uint32_t prev = self->video_arrival_max_ms_.load(std::memory_order_relaxed);
        if (gap_ms > prev)
            self->video_arrival_max_ms_.store(gap_ms, std::memory_order_relaxed);
    }
    if (size >= 8 && self->have_video_rtp_ts_ && gap_ms > 0) {
        uint32_t ts = (static_cast<uint32_t>(data[4]) << 24) |
                      (static_cast<uint32_t>(data[5]) << 16) |
                      (static_cast<uint32_t>(data[6]) << 8) | data[7];
        int32_t rtp_delta = static_cast<int32_t>(ts - self->last_video_rtp_ts_);
        int32_t transit = static_cast<int32_t>(gap_ms * 90) - rtp_delta;
        if (transit < 0) transit = -transit;
        self->video_jitter_q4_ += (transit - self->video_jitter_q4_) / 16;
        self->video_jitter_ms_.store(
            static_cast<uint32_t>(self->video_jitter_q4_ / 90),
            std::memory_order_relaxed);
        self->last_video_rtp_ts_ = ts;
    } else if (size >= 8) {
        self->last_video_rtp_ts_ =
            (static_cast<uint32_t>(data[4]) << 24) |
            (static_cast<uint32_t>(data[5]) << 16) |
            (static_cast<uint32_t>(data[6]) << 8) | data[7];
        self->have_video_rtp_ts_ = true;
    }
    self->last_video_arrival_ = arrived;
    bool want_keyframe = false;
    self->jitter_.receive(
        data, size, SDL_GetTicks64(),
        [self](const uint8_t* au, size_t au_size) {
            {
                std::lock_guard<std::mutex> lock(self->video_mutex_);
                if (self->video_queue_.size() >= kMaxQueuedVideo) {
                    self->video_queue_.clear();
                    self->video_overflow_ = true;
                }
                if (!self->video_overflow_)
                    self->video_queue_.emplace_back(au, au + au_size);
            }
            self->video_cv_.notify_one();  // wake the decode thread (Switch)
        },
        [self](uint16_t pid, uint16_t blp) {
            // Retransmit request for lost packets (peer_mutex_ already held).
            if (self->peer_) peer_connection_send_nack(self->peer_, pid, blp);
        },
        &want_keyframe);
    if (self->video_overflow_) {
        // The decode queue overflowed and the reference chain is gone.
        // Drop the broken tail and wait for a clean IDR instead of feeding
        // P-frames the decoder can only conceal.
        self->video_overflow_ = false;
        self->reset_video_pipeline(
            "video queue overflow: waiting for a clean IDR");
        want_keyframe = true;
    }
    if (want_keyframe) self->request_keyframe_locked();
}

void Engine::on_audio(uint8_t* data, size_t size, void* user) {
    // Called on the worker thread with peer_mutex_ held. `data` is a whole RTP
    // packet (rtp_decode_generic forwards header+payload, like the H.264 path).
    // Parse the header to find the Opus payload and the sequence number, then
    // hand it straight to the audio thread -- decode happens there, not here, so
    // audio never waits behind video/RTCP work on this thread.
    auto* self = static_cast<Engine*>(user);
    self->last_media_ticks_.store(SDL_GetTicks64(), std::memory_order_relaxed);
    if (!self->first_audio_rtp_.exchange(true))
        debug_report_event("webrtc", "first audio RTP");
    Uint64 audio_arrived = SDL_GetTicks64();
    if (self->last_audio_arrival_ && audio_arrived > self->last_audio_arrival_) {
        uint32_t gap =
            static_cast<uint32_t>(audio_arrived - self->last_audio_arrival_);
        uint32_t prev =
            self->audio_arrival_max_ms_.load(std::memory_order_relaxed);
        if (gap > prev)
            self->audio_arrival_max_ms_.store(gap, std::memory_order_relaxed);
    }
    self->last_audio_arrival_ = audio_arrived;
    if (size < 12) return;
    uint8_t csrc_count = data[0] & 0x0F;
    bool has_extension = (data[0] & 0x10) != 0;
    bool has_padding = (data[0] & 0x20) != 0;
    uint16_t seq = (static_cast<uint16_t>(data[2]) << 8) | data[3];

    size_t offset = 12 + static_cast<size_t>(csrc_count) * 4;
    if (has_extension) {
        if (offset + 4 > size) return;
        uint16_t ext_words =
            (static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3];
        offset += 4 + static_cast<size_t>(ext_words) * 4;
    }
    size_t end = size;
    if (has_padding && end > offset) {
        uint8_t pad = data[end - 1];
        if (pad <= end - offset) end -= pad;
    }
    if (offset > end) return;
    self->audio_.submit(seq, data + offset, end - offset);
}

void Engine::on_channel_message(char* data, size_t size, void* user,
                                uint16_t sid) {
    static_cast<Engine*>(user)->handle_channel_message(sid, data, size);
}

void Engine::on_channel_open(void* user) {
    static_cast<Engine*>(user)->channels_open_ = true;
}

void Engine::on_state_change(PeerConnectionState state, void* user) {
    static_cast<Engine*>(user)->peer_state_ = state;
}

// ---- data channel plumbing ------------------------------------------------

void Engine::open_data_channels() {
    std::lock_guard<std::timed_mutex> lock(peer_mutex_);
    if (!peer_) return;
    // The DTLS client uses even SCTP stream ids (RFC 8832). xCloud maps each
    // channel by its DCEP label, so the exact ids only need to be distinct.
    struct { const xcloud::ChannelConfig& cfg; uint16_t sid; } channels[] = {
        {xcloud::kControlChannel, 0},
        {xcloud::kInputChannel, 2},
        {xcloud::kMessageChannel, 4},
        {xcloud::kChatChannel, 6},
    };
    for (const auto& channel : channels) {
        DecpChannelType type =
            channel.cfg.max_retransmits == 0
                ? (channel.cfg.ordered ? DATA_CHANNEL_PARTIAL_RELIABLE_REXMIT
                                       : DATA_CHANNEL_PARTIAL_RELIABLE_REXMIT_UNORDERED)
                : (channel.cfg.ordered ? DATA_CHANNEL_RELIABLE
                                       : DATA_CHANNEL_RELIABLE_UNORDERED);
        uint32_t reliability = channel.cfg.max_retransmits < 0
                                   ? 0
                                   : static_cast<uint32_t>(channel.cfg.max_retransmits);
        peer_connection_create_datachannel_sid(
            peer_, type, 0, reliability, const_cast<char*>(channel.cfg.label),
            const_cast<char*>(channel.cfg.protocol), channel.sid);
    }
    log("opened data channels (control/input/message/chat)");
}

void Engine::send_on_channel(const char* label, const std::string& payload) {
    std::lock_guard<std::timed_mutex> lock(peer_mutex_);
    send_on_channel_locked(label, payload);
}

// Caller must hold peer_mutex_. Used from callbacks that libpeer already
// invokes with the lock held (see handle_channel_message).
void Engine::send_on_channel_locked(const char* label,
                                    const std::string& payload) {
    if (!peer_) return;
    uint16_t sid = 0;
    // control/message/chat carry JSON -> must be WebRTC string frames, or
    // xCloud ignores them (handshake + clientdevicecapabilities/quality).
    if (peer_connection_lookup_sid(peer_, label, &sid) == 0) {
        peer_connection_datachannel_send_text_sid(
            peer_, const_cast<char*>(payload.data()), payload.size(), sid);
        log("send [" + std::string(label) + " sid=" + std::to_string(sid) +
            "] " + payload.substr(0, 220));
    } else {
        log("send FAILED (no channel '" + std::string(label) + "')");
    }
}

bool Engine::send_binary_on_channel_locked(const char* label,
                                           const std::vector<uint8_t>& payload) {
    if (!peer_) return false;
    uint16_t sid = 0;
    if (peer_connection_lookup_sid(peer_, label, &sid) != 0) return false;
    return peer_connection_datachannel_send_sid(
               peer_,
               const_cast<char*>(reinterpret_cast<const char*>(payload.data())),
               payload.size(), sid) >= 0;
}

void Engine::handle_channel_message(uint16_t sid, const char* data,
                                    size_t size) {
    // IMPORTANT: libpeer invokes this from inside peer_connection_loop(), which
    // the worker already runs while holding peer_mutex_. peer_mutex_ is not
    // recursive, so we must NOT re-lock it here (doing so froze the worker the
    // instant xCloud's first message arrived -> stuck on "Handshaking"). peer_
    // is guaranteed alive for the duration of this callback.
    char* label = peer_ ? peer_connection_lookup_sid_label(peer_, sid) : nullptr;
    if (label && std::strcmp(label, "input") == 0) {
        // Binary telemetry/rumble from the server. Handle it here and return so
        // the raw bytes don't spam the log -- vibration reports can arrive many
        // times a second while a game is rumbling.
        handle_input_report(reinterpret_cast<const uint8_t*>(data), size);
        return;
    }
    // Log every inbound control/message payload so the exact xCloud protocol
    // exchange is visible in stream-log.txt during bring-up.
    {
        std::string preview(data, std::min<size_t>(size, 220));
        log("recv [" + std::string(label ? label : "sid?") + " sid=" +
            std::to_string(sid) + " len=" + std::to_string(size) + "] " +
            preview);
    }
    if (!label) return;

    // End-of-session notice from the server, e.g.
    //   target=/streaming/sessionLifetimeManagement/serverInitiatedDisconnect
    //   content={"reason":"KickForStopCommand"}
    // sent when the stream is stopped on the console or the console shuts
    // down. run_peer picks the flag up and ends the stream.
    if (std::strcmp(label, "message") == 0) {
        std::string payload(data, size);
        if (payload.find("serverInitiatedDisconnect") != std::string::npos) {
            // The reason sits in the escaped inner JSON ("content"), so skip
            // over whatever quoting separates the key from its value.
            std::string reason;
            size_t at = payload.find("reason");
            if (at != std::string::npos) {
                at += 6;
                while (at < payload.size() &&
                       (payload[at] == '\\' || payload[at] == '"' ||
                        payload[at] == ':' || payload[at] == ' '))
                    ++at;
                size_t end = at;
                while (end < payload.size() &&
                       (std::isalnum(static_cast<unsigned char>(payload[end])) ||
                        payload[end] == '_' || payload[end] == '-'))
                    ++end;
                reason = payload.substr(at, end - at);
            }
            log("server ended the session" +
                (reason.empty() ? std::string() : " (" + reason + ")"));
            server_ended_ = true;
            return;
        }
    }

    if (std::strcmp(label, "message") == 0 && !handshake_done_) {
        if (xcloud::is_handshake_ack(std::string(data, size))) {
            // Handshake acked: authorize the control channel, announce the
            // gamepad, then declare client capabilities (our quality lever).
            send_on_channel_locked("control", xcloud::authorization_request());
            send_on_channel_locked("control", xcloud::gamepad_changed(0, true));
            // Pin the stream to the tier's resolution the way the official
            // client does. Ignored by servers that predate the picker, so the
            // worst case is today's behavior.
            send_on_channel_locked(
                "control", xcloud::user_requested_resolution(
                               tier_ == QualityTier::P720     ? "720"
                               : tier_ == QualityTier::P1080  ? "1080"
                                                              : "1080HQ"));
            TierProfile profile = tier_profile(tier_, stream_budget_);
            log("stream budget " + std::to_string(stream_budget_) + " " +
                std::to_string(profile.width) + "x" +
                std::to_string(profile.height) + " " +
                std::to_string(profile.fps) + "fps " +
                std::to_string(profile.bitrate_kbps) + "kbps H.264");
            for (const std::string& message : xcloud::startup_messages(
                     profile.width, profile.height, profile.bitrate_kbps,
                     profile.fps))
                send_on_channel_locked("message", message);
            {
                std::lock_guard<std::mutex> lock(input_mutex_);
                send_binary_on_channel_locked("input", input_.client_metadata());
            }
            // Ask for an IDR immediately (both the RTCP PLI that xCloud
            // actually acts on, and the app-level message) so video can start
            // instead of waiting for the server's periodic keyframe.
            peer_connection_request_keyframe(peer_);
            send_on_channel_locked("control", xcloud::video_keyframe_requested());
            last_keyframe_req_ = SDL_GetTicks64();
            log("handshake complete, capabilities sent");
            debug_report_event("webrtc", "control handshake complete");
            handshake_done_ = true;
            if (state_ == EngineState::Negotiating)
                state_ = EngineState::WaitingForVideo;
        }
    }
}

void Engine::handle_input_report(const uint8_t* data, size_t size) {
    // Any server-originated input-channel traffic counts as proof the
    // session's input side is alive (see input_rx_ in the header).
    input_rx_.fetch_add(1, std::memory_order_relaxed);
    input_rx_last_.store(SDL_GetTicks64(), std::memory_order_relaxed);
    // Server "input"-channel report. We only act on Vibration (type 128). The
    // wire layout matches the xbox.com/play client (ref: greenlight):
    //   [0]  report type (128 = Vibration)
    //   [2]  rumble type (0 = four-motor)     [3]  gamepad index
    //   [4]  left motor %   [5]  right motor %
    //   [6]  left-trigger % [7]  right-trigger %   (all 0..100)
    //   [8:2] duration ms (LE)  [10:2] delay ms (LE)  [12] repeat count
    if (size < 13 || data[0] != 128) return;

    auto pct = [](uint8_t v) { return v >= 100 ? 1.0f : v / 100.0f; };
    // The Switch has no trigger actuators. Fold the trigger motors into the LOW
    // band (a duller thud) instead of the high band: driving the high band hard
    // produces an audible, harsh whine, and shooters hammer the triggers.
    float low_pct = pct(data[4]) + (pct(data[6]) + pct(data[7])) * 0.5f;
    if (low_pct > 1.0f) low_pct = 1.0f;
    float high_pct = pct(data[5]);

    uint16_t duration = static_cast<uint16_t>(data[8] | (data[9] << 8));
    uint16_t delay = static_cast<uint16_t>(data[10] | (data[11] << 8));
    uint8_t repeat = data[12];

    // Each report is self-terminating: SDL plays the effect for duration_ms and
    // stops on its own, exactly like the browser client's fixed-duration effect
    // -- so no "stop" packet is needed (the input channel is unreliable). For
    // repeated pulses we approximate the whole envelope as one window (the
    // off-gaps can't be reproduced through SDL) and cap it, so a corrupt length
    // can never leave a motor stuck on.
    uint32_t duration_ms = duration;
    if (repeat > 0)
        duration_ms += static_cast<uint32_t>(repeat) * (duration + delay);
    if (duration_ms > 4000) duration_ms = 4000;

    RumbleCommand cmd;
    cmd.low = static_cast<uint16_t>(low_pct * 65535.0f);
    cmd.high = static_cast<uint16_t>(high_pct * 65535.0f);
    cmd.duration_ms = duration_ms;
    {
        std::lock_guard<std::mutex> lock(rumble_mutex_);
        rumble_cmd_ = cmd;
        rumble_pending_ = true;
    }
    if (!rumble_logged_) {
        rumble_logged_ = true;
        log("rumble: first server vibration report received");
    }
}

bool Engine::take_rumble(RumbleCommand& out) {
    std::lock_guard<std::mutex> lock(rumble_mutex_);
    if (!rumble_pending_) return false;
    out = rumble_cmd_;
    rumble_pending_ = false;
    return true;
}

// ---- worker ---------------------------------------------------------------

// The session-setup phase is pure HTTP with nothing on screen but a status
// line, so every stage logs -- otherwise a stall here leaves a banner-only
// log with no way to tell WHERE it happened.
const char* session_state_name(SessionState state) {
    switch (state) {
        case SessionState::New: return "new";
        case SessionState::Provisioning: return "provisioning";
        case SessionState::WaitingForResources: return "waiting for resources";
        case SessionState::ReadyToConnect: return "ready to connect";
        case SessionState::Provisioned: return "provisioned";
        case SessionState::Failed: return "failed";
    }
    return "?";
}

void Engine::worker() {
#ifdef __SWITCH__
    // RTP drain must stay ahead of the UI thread. Audio output stays higher
    // still (0x1C) so a busy worker cannot starve the 10 ms playback deadline.
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x24);
#endif
    try {
        bool home = !home_server_id_.empty();
        set_status(home ? "Signing in to your Xbox..."
                        : "Signing in to xCloud...");
        log("fetching streaming credentials");
        debug_report_event("auth",
                           "authentication start account_index=" +
                               std::to_string(account_index_) +
                               " saved_login=" +
                               (auth_.has_saved_login() ? "yes" : "no"));
        StreamingCredentials creds = auth_.fetch_streaming_credentials();
        debug_report_event("auth", "authentication finished");
        // Ad-supported titles live in their own offering and will not start
        // against the regular cloud token, so a missing f2p login has to be
        // its own failure rather than a silent fall back to a session the
        // backend would refuse.
        if (ad_supported_ && !home && !creds.cloud_f2p) {
            log("xgpuwebf2p login unavailable" +
                (creds.cloud_f2p_error.empty()
                     ? std::string()
                     : ": " + creds.cloud_f2p_error));
            fail("Ad-supported streaming is not available for this account");
            return;
        }
        if (home) {
            cloud_ = creds.home;
        } else if (ad_supported_) {
            cloud_ = *creds.cloud_f2p;
            log("using the ad-supported offering");
        } else {
            cloud_ = creds.cloud;
        }
        if (apply_preferred_region(cloud_, preferred_region_)) {
            log("using preferred streaming region " + cloud_.host);
            debug_report_event("session", "preferred region applied");
        } else if (!preferred_region_.empty()) {
            log("preferred streaming region unavailable, using " + cloud_.host);
            debug_report_event("session",
                               "preferred region unavailable, using default");
        } else {
            debug_report_event("session", "region Automatic");
        }
        debug_report_event("session",
                           "session host " + diagnostic_endpoint(cloud_.host));
        // Without a host every request goes out as a bare path, which curl
        // rejects as a malformed URL -- a useless error for the one thing that
        // actually went wrong: the remote-play login did not come back.
        if (cloud_.host.empty()) {
            if (!creds.home_error.empty())
                log("xhome login failed: " + creds.home_error);
            if (!creds.cloud_error.empty())
                log("xgpuweb login failed: " + creds.cloud_error);
            fail(home ? "Your account has no console available for remote "
                        "play right now. Check the console is on and signed "
                        "in, then try again."
                      : "xCloud is not available for this account");
            return;
        }

        set_status("Cleaning up old sessions...");
        GssvSession::cleanup_stale_sessions(http_, cloud_,
                                            home ? "home" : "cloud");
        log("stale-session cleanup done");

        // Home streaming: a session request against a sleeping console acts
        // as the wake-up call but fails with AgentCommandError while the
        // console boots its streaming service (same behaviour Greenlight
        // sees). Retry a few times before surfacing the failure.
        // Cloud gets one retry too: a session can come up with a dead media
        // path (ICE connects, DTLS never answers) -- a fresh session
        // re-rolls that server-side fault.
        // Registration can take well over a minute on a console that just
        // came back up, so home gets more tries than a wake-up alone needs.
        int attempts = home ? 6 : 2;
        bool registering = false;  // last failure was "still registering"
        // Mid-stream reconnects (#61) get their own budget: a stream that was
        // up and healthy almost always comes straight back on a fresh
        // session, but a network that kills SCTP every minute must not loop
        // forever.
        int midstream_reconnects = 0;
        Uint64 reconnect_window_start = 0;
        for (int attempt = 0; attempt < attempts && !quit_; ++attempt) {
            if (attempt > 0) {
                std::string of = " (attempt " + std::to_string(attempt + 1) +
                                 " of " + std::to_string(attempts) + ")";
                set_status(registering
                               ? "Your console is still registering..." + of
                           : home ? "Waking your console..." + of
                                  : "Retrying the connection...");
                // Home consoles need ~5 s to boot streaming. Cloud needs the
                // dead session's teardown to release the account's slot, or
                // the fresh request queues in "waiting for resources".
                for (int i = 0; i < (home ? 50 : 30) && !quit_; ++i)
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(100));
                if (quit_) break;
            }
            set_status("Requesting a session · attempt " +
                       std::to_string(attempt + 1) + " of " +
                       std::to_string(attempts));
            log("requesting session (attempt " + std::to_string(attempt + 1) +
                " of " + std::to_string(attempts) + ")");
            debug_report_event("session",
                               "session request attempt " +
                                   std::to_string(attempt + 1) + " of " +
                                   std::to_string(attempts));
            const Uint64 request_started = SDL_GetTicks64();
            // Home: the console agent only accepts the android fingerprint
            // (green-vita, the working reference, always sends it) -- the
            // windows/tizen quality-tier fingerprints get AgentCommandError.
            GssvSession session(http_, cloud_,
                                home ? QualityTier::P720 : tier_, locale_);
            if (home)
                session.start_home(home_server_id_);
            else
                session.start_cloud(title_id_);
            log("session created, polling state");
            debug_report_event(
                "session",
                "session created duration_ms=" +
                    std::to_string(SDL_GetTicks64() - request_started));

            set_status("Waiting for a server · poll 0");
            bool connected = false;
            bool retry_transport = false;
            SessionState logged_state = SessionState::New;
            std::string session_error;
            // A busy region can hold an allocation in WaitingForResources far
            // longer than the old fixed 300-poll (~3.5 min) cap, which cut
            // off sessions that would still have succeeded (#46). Time out
            // per state instead: generous while the service says it is
            // waiting for capacity, the old cap anywhere else. The user can
            // still cancel out at any time (B sets quit_).
            int polls_in_state = 0;
            for (int poll = 0; !quit_; ++poll) {
                SessionState state = session.refresh_state();
                if (state != logged_state) {
                    logged_state = state;
                    polls_in_state = 0;
                    log(std::string("session state: ") +
                        session_state_name(state) + " (poll " +
                        std::to_string(poll) + ")");
                }
                if (state == SessionState::WaitingForResources) {
                    if (!wait_resources_started_)
                        wait_resources_started_ = SDL_GetTicks64();
                    const unsigned waited_s = static_cast<unsigned>(
                        (SDL_GetTicks64() - wait_resources_started_) / 1000);
                    set_status("Xbox is allocating a cloud server. This may "
                               "take several minutes. · " +
                               std::to_string(waited_s) + "s · poll " +
                               std::to_string(poll + 1));
                }
                else
                    set_status(std::string("Waiting for a server · ") +
                               session_state_name(state) + " · poll " +
                               std::to_string(poll + 1));
                if (state == SessionState::ReadyToConnect && !connected) {
                    set_status("Authenticating...");
                    session.connect(auth_.fetch_passport_token());
                    connected = true;
                } else if (state == SessionState::Provisioned) {
                    bool peer_ok = false;
                    bool resignal_refused = false;
                    if (resuming_) {
                        // A re-signal can be refused outright (the server
                        // already tore the session down); that is fallback
                        // material, not a hard failure to surface.
                        try {
                            peer_ok = run_peer(session);
                        } catch (const std::exception& error) {
                            log(std::string("re-signal failed: ") +
                                error.what());
                            resignal_refused = true;
                        }
                    } else {
                        peer_ok = run_peer(session);
                    }
                    if (peer_ok) {
                        session.stop();
                        return;
                    }
                    if (!resignal_refused &&
                        reconnect_requested_.exchange(false)) {
                        // Mid-stream reconnect (#61): keep the SAME session,
                        // the way the official client recovers. The backend
                        // flips a surviving session back to a connectable
                        // state and accepts a fresh SDP/ICE exchange into the
                        // same sessionPath -- no new allocation, so none of
                        // the "waiting for resources" queue that made the
                        // fresh-session reconnect take 40 s. The fresh
                        // session below stays as the fallback for a session
                        // the server has already given up on.
                        // Budget over a moving window, not over the stream: a
                        // network that dies every few minutes is worth
                        // recovering from all evening (each recovery costs
                        // ~5 s), while three deaths inside two minutes means
                        // the link is not usable and the user should hear it.
                        Uint64 rnow = SDL_GetTicks64();
                        if (!reconnect_window_start ||
                            rnow - reconnect_window_start > 120000) {
                            reconnect_window_start = rnow;
                            midstream_reconnects = 0;
                        }
                        if (++midstream_reconnects > 3) {
                            fail("The connection keeps dropping, please "
                                 "start the stream again");
                            session.stop();
                            return;
                        }
                        log("reconnecting after datachannel death (" +
                            std::to_string(midstream_reconnects) +
                            "/3 in this 2 min window): re-signaling the same "
                            "session");
                        resuming_ = true;
                        rearm_for_resume();
                        set_status("Reconnecting...");
                        connected = false;  // re-auth if it asks again
                        polls_in_state = 0;
                        continue;
                    }
                    // Dead media path (or a refused re-signal): retry with a
                    // fresh session; only the last attempt surfaces a
                    // failure to the user.
                    retry_transport = true;
                    break;
                } else if (state == SessionState::Failed) {
                    if (resuming_) {
                        // The server declared the session dead while we were
                        // re-signaling into it -- what the official client
                        // logs as "not recoverable". Fall back to a fresh
                        // session instead of surfacing an error mid-freeze.
                        log("resumed session unrecoverable: " +
                            session.error_details());
                        retry_transport = true;
                        break;
                    }
                    session_error = session.error_details();
                    break;
                }
                // While resuming, cap every state near the official client's
                // ~20 s reconnect window: the user is staring at a frozen
                // frame, and the fresh-session fallback beats an open-ended
                // wait on a session that is not coming back.
                int cap = resuming_                                     ? 30
                          : state == SessionState::WaitingForResources
                              ? 2570   // ~30 min in the allocation queue
                              : 300;   // ~3.5 min for states that should move
                if (++polls_in_state >= cap) {
                    debug_report_event(
                        "session",
                        std::string("session wait timeout state=") +
                            session_state_name(state) + " polls=" +
                            std::to_string(poll + 1) + " interval_ms=700");
                    if (resuming_) retry_transport = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
            }
            session.stop();
            if (quit_) {
                debug_report_event("session", "cancelled by user");
                return;
            }
            if (retry_transport) {
                reconnect_requested_ = false;  // consumed with this attempt
                if (attempt == attempts - 1) {
                    fail("The server's media connection never came up");
                    return;
                }
                log(resuming_ ? "falling back to a fresh session"
                              : "retrying with a fresh session (dead media "
                                "path)");
                {
                    // Dispose of the dead attempt's peer (normally stop()'s
                    // job) so the next run_peer starts from scratch. On the
                    // resume fallback the stream state is already re-armed;
                    // the attempt bump below buys the cool-down the fresh
                    // request needs to dodge "waiting for resources".
                    std::lock_guard<std::timed_mutex> lock(peer_mutex_);
                    if (peer_) {
                        peer_connection_close(peer_);
                        peer_connection_destroy(peer_);
                        peer_ = nullptr;
                    }
                }
                peer_state_ = PEER_CONNECTION_NEW;
                channels_open_ = false;
                handshake_done_ = false;
                if (!resuming_)
                    state_ = EngineState::StartingSession;  // back to connect UI
                continue;
            }
            // Both of these mean "the console is not ready yet, ask again":
            // AgentCommandError while it boots its streaming service, and
            // WaitingForServerToRegister while that service registers with
            // Microsoft (an awake console that was just rebooted, or one whose
            // remote features were re-enabled, sits there for a while). The
            // second one used to fall through to a hard failure on the very
            // first attempt, so remote play looked broken when it only needed
            // another try.
            registering = session_error.find("WaitingForServerToRegister") !=
                          std::string::npos;
            bool console_not_ready =
                registering ||
                session_error.find("AgentCommandError") != std::string::npos;
            if (session_error.empty()) {
                fail("Timed out waiting for a session");
                return;
            }
            log("session attempt " + std::to_string(attempt + 1) +
                " failed: " + session_error);
            debug_report_event("session",
                               "session attempt failed: " + session_error);
            if (!console_not_ready || attempt == attempts - 1) {
                fail(console_not_ready
                         ? "Your console never finished registering for remote "
                           "play. Turn Remote Features off and on, or restart "
                           "the console, then try again."
                         : "Session failed: " + session_error);
                return;
            }
        }
    } catch (const std::exception& error) {
        debug_report_event("session",
                           std::string("session flow exception: ") +
                               error.what());
        fail(error.what());
    }
}

void Engine::revive_input(const char* reason) {
    Uint64 now = SDL_GetTicks64();
    Uint64 rx_last = input_rx_last_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        if (!peer_ || !handshake_done_) return;
        {
            // client_metadata consumes a sequence number; a refused send has
            // to give it back or the gap kills input the #45 way.
            std::lock_guard<std::mutex> input_lock(input_mutex_);
            if (!send_binary_on_channel_locked("input",
                                               input_.client_metadata()))
                input_.rollback_sequence();
        }
        send_on_channel_locked("control", xcloud::gamepad_changed(0, false));
        send_on_channel_locked("control", xcloud::gamepad_changed(0, true));
    }
    log(std::string("input revive (") + reason +
        "): pad re-announced, server input traffic last seen " +
        (rx_last && now >= rx_last
             ? std::to_string((now - rx_last) / 1000) + "s ago"
             : "never"));
}

void Engine::rearm_for_resume() {
    {
        // Dispose of the dead peer first: with it gone, no media callback can
        // race the re-arm below.
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        if (peer_) {
            peer_connection_close(peer_);
            peer_connection_destroy(peer_);
            peer_ = nullptr;
        }
    }
    // Stale got_frame_/tick state would let the video watchdogs misread the
    // old stream's timestamps and kill the fresh transport while it
    // negotiates.
    got_frame_ = false;
    last_media_ticks_ = 0;
    last_decode_ticks_ = 0;
    {
        const auto gen = jitter_.stats();
        session_video_.packets += gen.packets;
        session_video_.frames += gen.frames;
        session_video_.dropped += gen.dropped;
        session_video_.nacks += gen.nacks;
        session_video_.resyncs += gen.resyncs;
        session_video_.nack_retries += gen.nack_retries;
        session_video_.overflow += gen.overflow;
        session_video_.invalid += gen.invalid;
    }
    jitter_.reset();
    jitter_generation_++;
    decoder_flush_.store(true, std::memory_order_relaxed);
    {
        // Drop the dead session's undecoded tail, and tell the decode thread
        // that any AU it already popped belongs to the dead stream (see
        // stream_gen_): a late decode of one must not set got_frame_ or clear
        // resuming_.
        std::lock_guard<std::mutex> lock(video_mutex_);
        video_queue_.clear();
        stream_gen_.fetch_add(1, std::memory_order_relaxed);
    }
#ifdef __SWITCH__
    {
        // Old-stream frames queued for Smooth pacing would pin decoder-pool
        // surfaces for the whole reconnect and then play first once the new
        // stream decodes. present_frame_ is deliberately kept: it is what
        // pump_video holds on screen, under the reconnect notice, until the
        // replacement delivers.
        std::lock_guard<std::mutex> lock(frame_mutex_);
        for (SmoothFrame& queued : smooth_frames_)
            if (queued.frame) av_frame_free(&queued.frame);
        smooth_frames_.clear();
        shared_frame_valid_ = false;
    }
#endif
    // The new transport's audio starts at a random RTP sequence and a fresh
    // Opus state; without a resync the reorder buffer's RFC1982 gate can
    // drop the entire new stream (see AudioJitterBuffer::reset).
    audio_.resync();
    video_bytes_ = 0;  // HUD bitrate window restarts with the new transport
    input_rx_ = 0;      // the old transport's server input traffic proves
    input_rx_last_ = 0; // nothing about the replacement's
    pad_dirty_ = true;  // the new transport needs the full pad state once
    peer_state_ = PEER_CONNECTION_NEW;
    channels_open_ = false;
    handshake_done_ = false;
}

bool Engine::run_peer(GssvSession& session) {
    if (!resuming_) state_ = EngineState::Negotiating;
    set_status("Negotiating connection...");
    debug_report_event("webrtc", "peer creation start");

    PeerConfiguration config{};
    config.ice_servers[0].urls = "stun:stun.l.google.com:19302";
    config.audio_codec = CODEC_OPUS;
    config.video_codec = CODEC_H264;
    config.datachannel = DATA_CHANNEL_BINARY;
    config.onvideotrack = &Engine::on_video;
    config.onaudiotrack = &Engine::on_audio;
    config.user_data = this;

    {
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        peer_ = peer_connection_create(&config);
        if (!peer_) {
            debug_report_event("webrtc", "peer creation failed");
            fail("Failed to create peer connection");
            return true;
        }
        debug_report_event("webrtc", "peer created");
        peer_connection_oniceconnectionstatechange(peer_,
                                                   &Engine::on_state_change);
        // NOTE: the client must open these channels, but libpeer can only send
        // the DATA_CHANNEL_OPEN once the SCTP association is up. We therefore
        // defer creation until on_channel_open (SCTP connected) fires -- see
        // open_data_channels() in the negotiation loop below.
        peer_connection_ondatachannel(peer_, &Engine::on_channel_message,
                                      &Engine::on_channel_open, nullptr);
    }

    const char* offer = nullptr;
    {
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        offer = peer_connection_create_offer(peer_);
    }
    if (!offer) {
        fail("Failed to create SDP offer");
        return true;
    }
    log("local offer created (" + std::to_string(std::strlen(offer)) +
        " bytes)");
    debug_report_event("webrtc", "ICE gathering start, local offer ready");

    // The base offer now matches the known-good native client's template
    // exactly (recvonly, PT 102, full fmtp, goog-remb/fir, stereo opus).
    // No b=AS/TIAS lines: working clients don't send them; the bitrate cap is
    // declared via clientdevicecapabilities.maxBitrateKbps instead.
    std::string munged = sdp_force_stereo(offer);  // no-op safety net
    bool home = !home_server_id_.empty();
    if (home) {
        // Home offer mirrors green-vita (the working reference) exactly:
        // 720p caps verbatim and H264 level 3.2 (42e020) instead of 3.1 --
        // the console agent is stricter than the xCloud servers.
        size_t at = munged.find("profile-level-id=42e01f");
        if (at != std::string::npos) munged.replace(at + 17, 6, "42e020");
        log("home offer sdp:\n" + munged);
    } else if (tier_ != QualityTier::P720) {
        // 720p tier ships the template verbatim (proven accepted); 1080p
        // tiers scale the declared decode capability to 1080p60.
        munged = sdp_scale_video_caps_1080(munged);
    }
    // Pass the answer to libpeer VERBATIM. Never rewrite it: the server has
    // already chosen the codec, and any reserialization risks corrupting the
    // CRLF line endings, which would make libpeer parse the ICE ufrag/pwd with
    // a stray '\r' and send STUN checks with a wrong integrity key (silently
    // dropped by the server -> connection never completes).
    std::string answer = session.exchange_sdp(munged);
    log("answer received (" + std::to_string(answer.size()) + " bytes)");
    debug_report_event("webrtc", "SDP answer received");
    // Dump both SDPs for offline inspection of ICE/setup/codec lines.
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_file_) {
            const std::string offer_log = redact_sdp_secrets(munged);
            const std::string answer_log = redact_sdp_secrets(answer);
            std::fprintf(log_file_, "----- OFFER -----\n%s\n----- ANSWER -----\n%s\n-----\n",
                         offer_log.c_str(), answer_log.c_str());
        }
    }

    // Our candidates go to the server over /ice (they are already embedded
    // in the offer SDP too, but the official client posts them explicitly).
    try {
        std::vector<std::string> local = local_candidates_from_sdp(munged);
        std::string ufrag = ufrag_from_sdp(munged);
        log("posting " + std::to_string(local.size()) +
            " local candidates (ufrag " + ufrag + ")");
        if (!local.empty()) session.send_ice_candidates(local, ufrag);
    } catch (const std::exception& error) {
        log(std::string("local candidate post failed: ") + error.what());
    }

    // IMPORTANT: xCloud trickles its candidates via /ice, not in the answer
    // SDP — and libpeer builds candidate pairs exactly once, inside
    // set_remote_description. So collect the server's candidates FIRST.
    std::vector<std::string> remote;
    {
        Uint64 gather_deadline = SDL_GetTicks64() + 15000;
        bool done = false;
        int quiet_polls = 0;
        // xCloud first returns a placeholder front candidate (priority 100 on
        // 13.104.x) that never answers STUN; the REAL (Teredo) candidate can
        // trickle in seconds later. Settling for the placeholder alone makes
        // ICE fail, so keep polling until a real candidate shows up.
        auto has_real_candidate = [&remote]() {
            for (const std::string& c : remote) {
                // candidate:<found> <comp> UDP <priority> ...
                size_t sp = 0;
                int field = 0;
                unsigned long prio = 0;
                std::istringstream ss(c);
                std::string tok;
                while (ss >> tok && field < 4) {
                    if (field == 3) prio = std::strtoul(tok.c_str(), nullptr, 10);
                    field++;
                }
                (void)sp;
                if (prio > 1000) return true;
            }
            return false;
        };
        while (!quit_ && !done && SDL_GetTicks64() < gather_deadline) {
            size_t before = remote.size();
            try {
                for (std::string& candidate :
                     session.receive_ice_candidates(&done))
                    remote.push_back(std::move(candidate));
            } catch (const std::exception& error) {
                log(std::string("ice poll failed: ") + error.what());
            }
            quiet_polls = remote.size() == before ? quiet_polls + 1 : 0;
            // No end marker but candidates stopped coming: assume complete --
            // but never settle while all we have is the dead placeholder.
            if (!remote.empty() && has_real_candidate() && quiet_polls >= 4)
                break;
            if (!done)
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    log("collected " + std::to_string(remote.size()) + " remote candidates");
    for (const std::string& candidate : remote) log("  remote cand: " + candidate);
    for (const std::string& candidate : local_candidates_from_sdp(munged))
        log("  local  cand: " + candidate);
    {
        int host = 0, srflx = 0, relay = 0, other = 0;
        auto count = [&](const std::string& candidate) {
            std::string kind = ice_candidate_kind(candidate);
            if (kind == "host") ++host;
            else if (kind == "srflx") ++srflx;
            else if (kind == "relay") ++relay;
            else ++other;
        };
        for (const std::string& candidate : remote) count(candidate);
        int local_host = 0, local_other = 0;
        for (const std::string& candidate : local_candidates_from_sdp(munged)) {
            if (ice_candidate_kind(candidate) == "host") ++local_host;
            else ++local_other;
        }
        debug_report_event(
            "webrtc",
            "ICE gathering finished remote=" + std::to_string(remote.size()) +
                " host=" + std::to_string(host) +
                " srflx=" + std::to_string(srflx) +
                " relay=" + std::to_string(relay) +
                " other=" + std::to_string(other) +
                " local_host=" + std::to_string(local_host) +
                " local_other=" + std::to_string(local_other));
    }
    if (remote.empty()) {
        fail("Server sent no ICE candidates");
        return true;
    }

    {
        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
        for (const std::string& candidate : remote)
            peer_connection_add_ice_candidate(
                peer_, const_cast<char*>(candidate.c_str()));
        // Builds pairs from every remote candidate above, then -> CHECKING.
        peer_connection_set_remote_description(peer_, answer.c_str(),
                                               SDP_TYPE_ANSWER);
    }
    log("remote description set, checking connectivity");
    debug_report_event("webrtc", "ICE checks started");

    // GSSV keepalive is a blocking HTTPS request (timeout as high as 15 s).
    // It must never run on this thread: the loop below is also the sole
    // libpeer socket pump, and pausing it lets the Switch's UDP receive queue
    // overflow -- in practice a video/audio hitch followed by a PLI almost
    // exactly every 15 seconds. Run it on its own thread; after signaling
    // completes nothing else touches `session` until run_peer returns, and
    // the RAII joiner covers every return path (a destroyed joinable thread
    // would std::terminate).
    // A previous attempt's heartbeat is stale by definition; without this
    // the stall watchdog below fired while a retry session was still
    // negotiating, before its pump loop ever ran.
    worker_tick_ = 0;
    std::atomic<bool> keepalive_stop{false};
    std::thread keepalive_thread([this, &session, &keepalive_stop] {
        Uint64 next = SDL_GetTicks64() + 15000;
        Uint64 next_flush = SDL_GetTicks64() + 2000;
        Uint64 prev_round = SDL_GetTicks64();
        bool stall_reported = false;
        while (!quit_ && !keepalive_stop) {
            Uint64 now = SDL_GetTicks64();
            // The buffered log (setvbuf in start_common) reaches the card only
            // on fclose/fail -- an app killed from HOME or a slept console
            // loses the whole session. Flushing here keeps SD latency off the
            // socket-pump thread and caps the loss at ~2 s of tail.
            if (now >= next_flush) {
                next_flush = now + 2000;
                std::lock_guard<std::mutex> lock(log_mutex_);
                if (log_file_) std::fflush(log_file_);
            }
            // Worker-stall watchdog. The pump loop's own watchdogs cannot see
            // the pump wedging inside libpeer (#45): the log just stopped and
            // the app froze with no trace. This thread never touches
            // peer_mutex_, so it survives to record it and end the session.
            // A >2 s gap in our own rounds means the app was suspended (every
            // thread froze together): skip that round instead of misreading
            // the worker's stale heartbeat.
            // `tick` comes from the worker thread's own SDL_GetTicks64() call,
            // which can read a few ms ahead of this thread's `now` (no shared
            // clock guarantee across threads/cores). Without the `now > tick`
            // guard that briefly makes tick > now, and the unsigned subtraction
            // wraps to a huge value -- an instant false "stalled" on every
            // stream instead of a real 10 s timeout.
            Uint64 tick = worker_tick_.load(std::memory_order_relaxed);
            if (now - prev_round <= 2000 && !stall_reported && tick &&
                now > tick && now - tick > 10000) {
                stall_reported = true;
                fail("Stream engine stalled, please start the stream again");
            }
            prev_round = now;
            if (now < next) {
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    std::min<Uint64>(100, next - now)));
                continue;
            }
            Uint64 started = now;
            try {
                session.keepalive();
            } catch (const std::exception& error) {
                if (!quit_ && !keepalive_stop)
                    log(std::string("keepalive failed: ") + error.what());
            }
            Uint64 elapsed = SDL_GetTicks64() - started;
            if (elapsed >= 100)
                log("keepalive took " + std::to_string(elapsed) +
                    "ms (off media thread)");
            next = SDL_GetTicks64() + 15000;
        }
    });
    struct KeepaliveJoiner {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~KeepaliveJoiner() {
            stop = true;
            if (thread.joinable()) thread.join();
        }
    } keepalive_joiner{keepalive_stop, keepalive_thread};

    Uint64 ice_connected_at = 0;  // when peer state first reached connected
    Uint64 last_rr = SDL_GetTicks64();
    Uint64 last_consent = SDL_GetTicks64();
    Uint64 last_audio_stats = SDL_GetTicks64();
    Uint64 last_debug_sample = SDL_GetTicks64();
    uint64_t prev_sample_bytes = 0;
    Uint64 prev_sample_time = SDL_GetTicks64();
    Uint64 prev_audio_time = SDL_GetTicks64();
    uint32_t prev_audio_frames = 0;
    uint32_t prev_audio_out = 0;
    uint64_t prev_hud_bytes = 0;               // HUD bitrate window (video bytes)
    Uint64 prev_hud_time = SDL_GetTicks64();
    Uint64 idr_wait_start = 0;
    Uint64 last_idr_wait_log = 0;
    bool decode_stall_resynced = false;  // one jitter reset per decode stall
    int input_dead_seconds = 0;          // consecutive all-fail input seconds
    // Server-side input wedge ladder (#61, second kind): burst detector and
    // one-shot revive state. See the stats block below. The audio counters
    // are cumulative for the SESSION (the audio player survives a mid-stream
    // resume), while these locals restart with every transport -- prime them
    // with the current totals or the first tick after a resume reads the
    // whole session's history as a fresh loss burst and fires a revive two
    // seconds into every recovered stream (IsNotASword's pre8 death loop).
    const auto audio_at_start = audio_.stats();
    uint32_t prev_audio_lost = audio_at_start.lost;
    uint32_t prev_audio_drop = audio_at_start.dropped_ms;
    uint32_t prev_audio_under = audio_at_start.underruns;
    Uint64 revive_due = 0;          // burst seen: revive scheduled for then
    Uint64 revive_fired_at = 0;     // revive sent, watching for server traffic
    Uint64 last_revive = 0;         // cooldown between revive attempts
    int auto_revives = 0;           // automatic ones, capped per transport
    Uint64 negotiation_started = SDL_GetTicks64();
    Uint64 last_loop_tick = SDL_GetTicks64();  // detects a suspended app
    bool opened_channels = false;
    bool sent_handshake = false;
    PeerConnectionState last_logged_state = PEER_CONNECTION_NEW;

    while (!quit_) {
        // Drain all packets ready on the socket this cycle. Video at 1080p is
        // ~2500 packets/s; processing one-per-iteration-then-sleeping dropped
        // most of them (socket-buffer overflow) and wrecked the video. We drain
        // in bounded batches so the render thread can still grab peer_mutex_ to
        // send input between batches, and only sleep when the socket is idle.
        bool drained_any = false;
        {
            std::lock_guard<std::timed_mutex> lock(peer_mutex_);
            // Batch of 16, not 64: under heavy streams the worker gets
            // preempted mid-batch while holding the lock, and the input
            // thread starves behind it (#60). Smaller batches release the
            // lock 4x as often at negligible drain overhead.
            for (int i = 0; peer_ && i < 16; ++i) {
                if (peer_connection_loop(peer_) > 0)
                    drained_any = true;
                else
                    break;  // socket empty (select timed out) -> stop draining
            }
        }

        Uint64 now = SDL_GetTicks64();
        PeerConnectionState current = peer_state_;
        if (current != last_logged_state) {
            last_logged_state = current;
            log(std::string("peer state: ") +
                peer_connection_state_to_string(current));
            debug_report_event(
                "webrtc",
                std::string("ICE state ") +
                    peer_connection_state_to_string(current));
            if (current == PEER_CONNECTION_CONNECTED ||
                current == PEER_CONNECTION_COMPLETED)
                debug_report_event("webrtc", "DTLS/SCTP negotiation underway");
        }

        // channels_open_ is set from libpeer's SCTP onopen (association up).
        // Only now can DATA_CHANNEL_OPEN be sent; open our channels with
        // distinct even (DTLS-client) stream ids, then start the handshake.
        if (channels_open_ && !opened_channels) {
            opened_channels = true;
            debug_report_event("webrtc", "SCTP association open");
            open_data_channels();
            debug_report_event("webrtc", "data channels opened");
            set_status("Handshaking...");
        }

        if (opened_channels && !sent_handshake) {
            sent_handshake = true;
            send_on_channel("message", xcloud::message_handshake());
        }

        if (peer_state_ == PEER_CONNECTION_FAILED) {
            fail("WebRTC connection failed");
            return true;
        }
        // The server announced the end of the session (stream stopped on the
        // console, console powered off, another client took over). Without
        // this the loop kept running against a dead peer: the last decoded
        // frame stayed on screen forever and the app never left the stream.
        if (server_ended_) {
            log("session ended by the server -- returning to the library");
            end_session();
            return true;
        }
        // Dead media path: ICE is up (the front-door placeholder answers
        // STUN) but DTLS/SCTP never completes -- the handshake starves on
        // CONN_EOF because nothing behind the front door talks back. Healthy
        // sessions open their channels ~1-2 s after connecting, so 12 s means
        // never. Hand the decision to worker(): one fresh session re-rolls
        // it, instead of grinding out the full 45 s timeout below.
        if (!ice_connected_at && (current == PEER_CONNECTION_CONNECTED ||
                                  current == PEER_CONNECTION_COMPLETED))
            ice_connected_at = now;
        if (ice_connected_at && !channels_open_ &&
            now - ice_connected_at > 12000) {
            log("ICE connected but DTLS/SCTP never completed -- dead media path");
            return false;
        }
        // During a mid-stream reconnect state_ stays pinned to Streaming, so
        // the resuming_ leg keeps this timeout armed for that attempt too.
        if ((state_ == EngineState::Negotiating || resuming_) &&
            SDL_GetTicks64() - negotiation_started > 45000) {
            fail("Connection timed out");
            return true;
        }
        // Peer gone after it was up: libpeer's consent check timed out (the
        // console dropped off the network or was switched off without telling
        // us). Only meaningful once ICE connected -- CLOSED is also the enum's
        // zero value, so an unconnected peer must not trip this.
        if (ice_connected_at && (current == PEER_CONNECTION_CLOSED ||
                                 current == PEER_CONNECTION_DISCONNECTED)) {
            fail("Connection to the console was lost");
            return true;
        }
        // The app can be suspended mid-stream (HOME menu, console sleep):
        // every thread freezes while the wall clock keeps running, so the
        // gap is not a stall. Restart the window from the moment we resume.
        if (now - last_loop_tick > 2000) {
            last_media_ticks_.store(now, std::memory_order_relaxed);
            last_decode_ticks_.store(now, std::memory_order_relaxed);
        }
        last_loop_tick = now;
        worker_tick_.store(now, std::memory_order_relaxed);

        // Player-triggered recovery (#61). Some wedges leave no trace in any
        // counter, so the person holding the controller is the detector of
        // last resort: one press revives the pad in-band, a second press
        // within 10 s escalates to the reconnect.
        if (manual_recovery_requests_.exchange(0) && handshake_done_) {
            Uint64 prev = last_manual_recovery_.exchange(now);
            if (prev && now > prev && now - prev < 10000) {
                log("manual recovery pressed again: reconnecting");
                set_status("Reconnecting...");
                reconnect_requested_ = true;
                return false;
            }
            revive_input("manual");
        }
        // Media-stall watchdog. RTP stops the moment a session really ends,
        // but libpeer needs ~20 s of failed consent checks to notice, and a
        // half-open path may never close at all. Ten seconds without a single
        // video or audio packet is dead either way; end the stream instead of
        // holding a frozen frame.
        if (got_frame_) {
            Uint64 last_media = last_media_ticks_.load(std::memory_order_relaxed);
            if (last_media && now - last_media > 10000) {
                fail("Stream stalled: no video or audio for 10s");
                return true;
            }
            // Video-only stall (#45): after heavy loss the jitter buffer can
            // wait forever for a clean IDR while audio and even video RTP keep
            // flowing, so the media watchdog above never fires and the last
            // frame stays on screen until the app is killed. Fifteen seconds
            // without a single DECODED frame (with PLIs going out ~1/s the
            // whole time) means the picture is not coming back on its own.
            Uint64 last_decode =
                last_decode_ticks_.load(std::memory_order_relaxed);
            // last_decode is written on the decode thread's own SDL_GetTicks64()
            // call, not this (worker) thread's -- guard the same underflow risk
            // as the keepalive watchdog above.
            // Escalation before giving up (#45): five seconds of units going
            // in with nothing decoded means the decoder is swallowing garbage
            // (corrupt assembly after a loss burst, or hwaccel poisoned by a
            // garbage SPS). Wipe the assembler and gate on a clean IDR: only
            // a verified keyframe reaches the decoder from here, and its SPS
            // re-runs hwaccel setup with sane dimensions. One shot per stall,
            // re-armed once decoding resumes.
            if (last_decode && now > last_decode) {
                if (now - last_decode > 5000 && !decode_stall_resynced) {
                    decode_stall_resynced = true;
                    {
                        std::lock_guard<std::timed_mutex> lock(peer_mutex_);
                        reset_video_pipeline(
                            "video decode stalled 5s: jitter reset, waiting "
                            "for a clean IDR");
                        request_keyframe_locked();
                    }
                } else if (now - last_decode <= 5000) {
                    decode_stall_resynced = false;
                }
            }
            if (last_decode && now > last_decode &&
                now - last_decode > 15000) {
                fail("Video stalled for 15s, please start the stream again");
                return true;
            }
        }

        // Until the first frame decodes, keep asking for a keyframe. xCloud may
        // start mid-GOP (only P-frames) or drop our first request; a single
        // request isn't enough. request_keyframe_locked() self-throttles to 1/s.
        if (handshake_done_ && !got_frame_) {
            std::lock_guard<std::timed_mutex> lock(peer_mutex_);
            request_keyframe_locked();
        }

        // Make an IDR drought visible: if the jitter buffer keeps waiting for a
        // real keyframe, say so (with how long and how many PLIs went out)
        // instead of silently dropping frames.
        if (handshake_done_ && jitter_.waiting_keyframe()) {
            if (!idr_wait_start) idr_wait_start = now;
            if (now - last_idr_wait_log >= 2000 && now - idr_wait_start >= 2000) {
                last_idr_wait_log = now;
                log("waiting for IDR (" +
                    std::to_string((now - idr_wait_start) / 1000) + "s, " +
                    std::to_string(pli_sent_.load()) + " PLIs sent)");
            }
        } else {
            idr_wait_start = 0;
        }

        // Periodic RTCP Receiver Report + REMB: standard receiver etiquette
        // (loss accounting + bandwidth headroom signal).
        if (now - last_rr > 1000) {
            last_rr = now;
            uint8_t fraction;
            uint32_t cumulative, highest_ext;
            if (jitter_.report_stats(&fraction, &cumulative, &highest_ext)) {
                {
                    std::lock_guard<std::timed_mutex> lock(peer_mutex_);
                    if (peer_) {
                        peer_connection_send_receiver_report(
                            peer_, fraction, cumulative, highest_ext, 0);
                        peer_connection_send_remb(
                            peer_,
                            static_cast<uint32_t>(
                                tier_profile(tier_, stream_budget_).bitrate_kbps) *
                                1000u);
                    }
                }
#ifdef __SWITCH__
                // Feed the debug HUD: real bitrate (RTP video bytes over the
                // window), packet loss (RTCP fraction), audio buffer depth.
                uint64_t vb = video_bytes_.load(std::memory_order_relaxed);
                double dt = (now > prev_hud_time)
                                ? static_cast<double>(now - prev_hud_time)
                                : 0.0;
                float mbps = dt > 0.0 ? static_cast<double>(vb - prev_hud_bytes) *
                                            8.0 / dt / 1000.0
                                      : 0.0f;
                prev_hud_bytes = vb;
                prev_hud_time = now;
                float loss_pct = static_cast<float>(fraction) * 100.0f / 255.0f;
                last_loss_pct_ = loss_pct;
                auto audio_stats = audio_.stats();
                auto video_stats = jitter_.stats();
                StreamProfile asked = stream_profile(tier_, stream_budget_);
                DkVideoRenderer::HudStats hud;
                hud.mbps = mbps;
                hud.loss_pct = loss_pct;
                hud.buffer_ms = audio_stats.queue_ms;
                hud.underruns = audio_stats.underruns;
                hud.target_fps = asked.fps;
                hud.target_kbps = asked.bitrate_kbps;
                hud.budget = stream_budget_;
                hud.frames_dropped =
                    session_video_.dropped + video_stats.dropped;
                hud.nacks = session_video_.nacks + video_stats.nacks;
                hud.pli = pli_sent_.load(std::memory_order_relaxed);
                std::snprintf(hud.region, sizeof(hud.region), "%s",
                              preferred_region_.empty()
                                  ? "Automatic"
                                  : preferred_region_.c_str());
                dk_video_.set_hud_stats(hud);
#endif
            }
        }

        if (now - last_debug_sample >= 5000) {
            uint64_t vb = video_bytes_.load(std::memory_order_relaxed);
            double dt = now > prev_sample_time
                            ? static_cast<double>(now - prev_sample_time)
                            : 0.0;
            float sample_mbps =
                dt > 0.0 ? static_cast<float>(
                               static_cast<double>(vb - prev_sample_bytes) * 8.0 /
                               dt / 1000.0)
                         : 0.0f;
            prev_sample_bytes = vb;
            prev_sample_time = now;
            last_debug_sample = now;
            // Do not call report_stats() here: it advances the RTCP loss
            // window the once-per-second receiver report already owns.
            sample_metrics(sample_mbps, last_loss_pct_);
        }

        // Audio pipeline telemetry: cumulative counters logged once per second
        // so a dropout shows up as its cause (loss vs. queue starvation vs.
        // decode failure) instead of a guess. Only meaningful once streaming.
        if (now - last_audio_stats > 1000) {
            auto a = audio_.stats();
            uint32_t in_hz = (now > prev_audio_time)
                ? (a.frames - prev_audio_frames) * 1000 / (now - prev_audio_time)
                : 0;
            uint32_t out_hz = (now > prev_audio_time)
                ? (a.out_samples - prev_audio_out) * 1000 / (now - prev_audio_time)
                : 0;
            prev_audio_frames = a.frames;
            prev_audio_out = a.out_samples;
            prev_audio_time = now;
            last_audio_stats = now;
            if (got_frame_) {
                log("audio| rx=" + std::to_string(a.received) +
                    " play=" + std::to_string(a.played) +
                    " fail=" + std::to_string(a.failed) +
                    " lost=" + std::to_string(a.lost) +
                    " under=" + std::to_string(a.underruns) +
                    " drop=" + std::to_string(a.dropped_ms) + "ms" +
                    " q=" + std::to_string(a.queue_ms) + "ms" +
                    " in=" + std::to_string(in_hz) + "hz" +
                    " out=" + std::to_string(out_hz) + "hz" +
                    " dev=" + std::to_string(audio_.device_hz()) + "hz" +
                    " ema=" + std::to_string(a.ema_ms) + "ms" +
                    " adj=" + std::to_string(a.adj_ppm) + "ppm");
#ifdef __SWITCH__
                // Present cadence: new/repeated flips, hold-duration buckets
                // (1/2/3/4+ refreshes), skipped frames, smooth-queue depth.
                size_t smooth_q;
                {
                    std::lock_guard<std::mutex> lock(frame_mutex_);
                    smooth_q = smooth_frames_.size();
                }
                log("pace| new=" + std::to_string(pace_new_.exchange(0)) +
                    " rep=" + std::to_string(pace_repeat_.exchange(0)) +
                    " hold=" + std::to_string(pace_hold1_.exchange(0)) + "/" +
                    std::to_string(pace_hold2_.exchange(0)) + "/" +
                    std::to_string(pace_hold3_.exchange(0)) + "/" +
                    std::to_string(pace_hold4p_.exchange(0)) +
                    " skip=" + std::to_string(pace_skip_.exchange(0)) +
                    " cadence=" +
                    (source_refresh_period_.load() == 2 ? "30" : "60") +
                    " requested=" + std::to_string(requested_fps_) +
                    " q=" + std::to_string(smooth_q));
#endif
                // Input-channel health (#45): frames sent vs dropped waiting
                // for peer_mutex_ vs rejected by SCTP, plus the sequence the
                // server should be at. drop/fail spikes around a lag spike are
                // exactly what the dead-controller reports could not show.
                uint32_t input_seq;
                {
                    std::lock_guard<std::mutex> input_lock(input_mutex_);
                    input_seq = input_.sequence();
                }
                uint32_t in_sent = input_sent_.exchange(0);
                uint32_t in_drop = input_drop_lock_.exchange(0);
                uint32_t in_fail = input_send_fail_.exchange(0);
                uint32_t in_rx = input_rx_.exchange(0);
                Uint64 rx_last = input_rx_last_.load(std::memory_order_relaxed);
                log("input| sent=" + std::to_string(in_sent) +
                    " drop=" + std::to_string(in_drop) +
                    " fail=" + std::to_string(in_fail) +
                    " rx=" + std::to_string(in_rx) +
                    " bo=" + std::to_string(input_backoff_skips_.exchange(0)) +
                    " idle=" + std::to_string(input_idle_skips_.exchange(0)) +
                    " rxage=" +
                    (rx_last && now >= rx_last
                         ? std::to_string((now - rx_last) / 1000) + "s"
                         : "-") +
                    " seq=" + std::to_string(input_seq));
                // Dead datachannel (#61): a big lag spike can kill the SCTP
                // association outright ("sctp not connected"); usrsctp never
                // recovers it, so media keeps flowing while input/control are
                // gone for good. Nothing-sent-and-everything-failing three
                // seconds straight is that signature; hand the session back
                // to worker() for a fresh one instead of streaming a picture
                // the user cannot control.
                if (in_sent == 0 && in_fail > 0) {
                    if (++input_dead_seconds >= 3) {
                        log("input channel dead for 3s (sctp): reconnecting");
                        set_status("Reconnecting...");
                        reconnect_requested_ = true;
                        return false;
                    }
                } else {
                    input_dead_seconds = 0;
                }
                // The second way a controller dies (#61): a loss burst can
                // wedge the SESSION's input pipeline -- our sends keep
                // succeeding (so the detector above is blind) while the game
                // stops seeing them. After the burst settles, re-announce the
                // pad through the hotplug path (cheap, in-band). That is as
                // far as automation goes: rx silence afterwards must NOT
                // escalate to a reconnect, because the server sends one
                // input-channel frame right after every handshake and then
                // legitimately goes quiet unless the game rumbles -- pre8
                // read that as "revive failed" after every recovered
                // transport and reconnect-looped IsNotASword's session to
                // death. If the revive was not enough, the player holds
                // ZL+ZR+up twice and gets the reconnect deliberately.
                // Trigger on any shape of media disruption, not just packet
                // loss: the reports where a controller died on a LATENCY
                // spike had lost=0 throughout, and only the audio ring
                // shedding (drop_ms) and underruns showed the hit at all.
                uint32_t lost_delta =
                    a.lost >= prev_audio_lost ? a.lost - prev_audio_lost : 0;
                uint32_t drop_delta = a.dropped_ms >= prev_audio_drop
                                          ? a.dropped_ms - prev_audio_drop
                                          : 0;
                uint32_t under_delta = a.underruns >= prev_audio_under
                                           ? a.underruns - prev_audio_under
                                           : 0;
                prev_audio_lost = a.lost;
                prev_audio_drop = a.dropped_ms;
                prev_audio_under = a.underruns;
                bool burst = lost_delta >= 3 || drop_delta >= 150 ||
                             under_delta >= 3;
                // A revive re-announces the pad, i.e. a virtual hotplug, and
                // some games react to one. A rough session can disrupt media
                // every few seconds, so bound the churn: minutes apart and a
                // handful per transport at most. The player's own ZL+ZR+up is
                // the unbounded path -- they can see whether it helped.
                if (burst && !revive_due && !revive_fired_at &&
                    auto_revives < 3 && now - last_revive > 45000) {
                    revive_due = now + 2000;  // let the burst settle first
                }
                if (revive_due && now >= revive_due && handshake_done_) {
                    revive_due = 0;
                    last_revive = now;
                    ++auto_revives;
                    revive_input("after media disruption");
                    revive_fired_at = now;
                }
                if (revive_fired_at) {
                    // Diagnostics only (see above): did server input-channel
                    // traffic follow the revive? Vibration-light games make
                    // silence here normal, so it proves nothing on its own.
                    Uint64 rx_now =
                        input_rx_last_.load(std::memory_order_relaxed);
                    if (rx_now > revive_fired_at) {
                        log("input revive: server input traffic is back");
                        revive_fired_at = 0;
                    } else if (now - revive_fired_at > 8000) {
                        log("input revive: no server input traffic since; "
                            "not judging (quiet games never send any)");
                        revive_fired_at = 0;
                    }
                }
            }
        }

        // ICE consent freshness (RFC 7675): keep the peer's consent to send us
        // media alive. A full WebRTC stack does this every ~5s; libpeer doesn't.
        if (now - last_consent > 2000) {
            last_consent = now;
            std::lock_guard<std::timed_mutex> lock(peer_mutex_);
            if (peer_) peer_connection_send_consent(peer_);
        }

        // A frame can lose its last packet and then see no newer packet, so
        // receive() never runs the hold timeout. Expire it here as well.
        {
            bool want_keyframe = false;
            std::lock_guard<std::timed_mutex> lock(peer_mutex_);
            jitter_.expire(
                now,
                [this](const uint8_t* au, size_t au_size) {
                    std::lock_guard<std::mutex> video_lock(video_mutex_);
                    if (video_queue_.size() >= kMaxQueuedVideo) {
                        video_queue_.clear();
                        video_overflow_ = true;
                    }
                    if (!video_overflow_)
                        video_queue_.emplace_back(au, au + au_size);
                    video_cv_.notify_one();
                },
                [this](uint16_t pid, uint16_t blp) {
                    if (peer_) peer_connection_send_nack(peer_, pid, blp);
                },
                &want_keyframe);
            if (video_overflow_) {
                video_overflow_ = false;
                reset_video_pipeline(
                    "video queue overflow: waiting for a clean IDR");
                want_keyframe = true;
            }
            if (video_resync_.exchange(false)) {
                jitter_.require_keyframe(&want_keyframe);
                decoder_flush_.store(true, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> video_lock(video_mutex_);
                    video_queue_.clear();
                    stream_gen_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (want_keyframe) request_keyframe_locked();
        }

        // Only yield when idle. While video is flowing we loop right back and
        // keep draining at full speed (the select() inside paces idle cycles).
        if (!drained_any)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;  // stop requested: a normal end, nothing to retry
}

// ---- render-thread interface ----------------------------------------------

#ifdef __SWITCH__
// Dedicated decode thread. Pops assembled access units, hardware-decodes each
// (NVTEGRA), and hands the freshest decoded surface to the render thread through
// shared_frame_. Decoding here rather than inline in pump_video keeps the main
// thread free for input and a steady vsync-paced present. Every AU is decoded in
// order (P-frames reference earlier frames); the render thread just presents
// whichever frame is latest, so intermediate frames are dropped at present time,
// never skipped at decode time.
void Engine::decode_loop() {
    // Hardware decode feeds the present clock. Keep it above the main thread
    // and below audio, so a late frame does not add a refresh of lag.
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x28);
    while (!quit_) {
        std::vector<uint8_t> unit;
        uint32_t gen;
        {
            std::unique_lock<std::mutex> lock(video_mutex_);
            video_cv_.wait_for(lock, std::chrono::milliseconds(20), [this] {
                return quit_.load() || !video_queue_.empty();
            });
            if (quit_) break;
            if (video_queue_.empty()) continue;
            unit = std::move(video_queue_.front());
            video_queue_.pop_front();
            gen = stream_gen_.load(std::memory_order_relaxed);
        }
        if (decoder_flush_.exchange(false)) video_.flush();
        Uint64 decode_started = SDL_GetTicks64();
        bool decoded = video_.decode(unit.data(), unit.size());
        uint32_t decode_ms =
            static_cast<uint32_t>(SDL_GetTicks64() - decode_started);
        last_decode_ms_.store(decode_ms, std::memory_order_relaxed);
        decode_ms_sum_.fetch_add(decode_ms, std::memory_order_relaxed);
        uint32_t decode_prev = decode_ms_max_.load(std::memory_order_relaxed);
        if (decode_ms > decode_prev)
            decode_ms_max_.store(decode_ms, std::memory_order_relaxed);
        if (decoded) {
            decoded_frames_.fetch_add(1, std::memory_order_relaxed);
            if (!first_decoded_.exchange(true))
                debug_report_event("webrtc", "first frame decoded");
            // A mid-stream reconnect re-armed while this AU was in flight:
            // the frame belongs to the dead stream. Publishing it, or letting
            // it set got_frame_, would clear resuming_ early -- unpinning
            // state_ and handing the engine to the main loop's quiesce path
            // in the middle of the reconnect.
            if (gen != stream_gen_.load(std::memory_order_relaxed)) continue;
            // Detect the source cadence from decode spacing: ~16 ms gaps mean
            // a 60 fps stream (present every refresh), ~33 ms mean 30 fps
            // (present every other refresh). Streaks of 8 debounce the flips
            // xCloud makes mid-stream. Only Smooth pacing consumes this.
            Uint64 decoded_at = SDL_GetTicks64();
            if (last_decode_ticks_) {
                Uint64 gap = decoded_at - last_decode_ticks_;
                if (gap < 25) {
                    ++source_fast_streak_;
                    source_slow_streak_ = 0;
                    if (source_fast_streak_ >= 8)
                        source_refresh_period_.store(1,
                                                     std::memory_order_relaxed);
                } else if (gap < 55) {
                    ++source_slow_streak_;
                    source_fast_streak_ = 0;
                    if (source_slow_streak_ >= 8)
                        source_refresh_period_.store(2,
                                                     std::memory_order_relaxed);
                }
            }
            if (last_decode_ticks_) {
                uint32_t gap = static_cast<uint32_t>(decoded_at - last_decode_ticks_);
                uint32_t gap_prev =
                    decode_gap_max_ms_.load(std::memory_order_relaxed);
                if (gap > gap_prev)
                    decode_gap_max_ms_.store(gap, std::memory_order_relaxed);
            }
            last_decode_ticks_ = decoded_at;
            {
                std::lock_guard<std::mutex> lock(frame_mutex_);
                ++shared_frame_seq_;
                if (pacing_ == VideoPacing::Smooth) {
                    // Source order, not newest-wins: the clone refs the same
                    // NVTEGRA surface, so the hard cap below is what keeps the
                    // decoder's surface pool from starving.
                    AVFrame* queued = av_frame_clone(video_.current_frame());
                    if (queued)
                        smooth_frames_.push_back({queued, shared_frame_seq_});
                    while (smooth_frames_.size() > 4) {
                        SmoothFrame stale = smooth_frames_.front();
                        smooth_frames_.pop_front();
                        if (stale.frame) av_frame_free(&stale.frame);
                        pace_skip_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    av_frame_unref(shared_frame_);
                    av_frame_ref(shared_frame_, video_.current_frame());
                    shared_frame_valid_ = true;
                }
            }
            if (!got_frame_) {
                got_frame_ = true;
                state_ = EngineState::Streaming;
                resuming_ = false;  // replacement session delivered
            }
        }
        // Recover from packet loss / corrupt frames with a fresh keyframe
        // (throttled) instead of staying blocky until the next periodic IDR.
        if (video_.take_error()) {
            decode_errors_.fetch_add(1, std::memory_order_relaxed);
            video_resync_.store(true, std::memory_order_relaxed);
            request_keyframe();
        }
        // Garbage in, nothing out (#45): ffmpeg swallows corrupt AUs with
        // warnings only -- send_packet succeeds and no corrupt frame is ever
        // emitted, so take_error() never latches while the picture is dead.
        // If units keep arriving but nothing has decoded for 2 s, ask for a
        // keyframe ourselves (request_keyframe self-throttles to 1/s).
        if (got_frame_) {
            Uint64 last = last_decode_ticks_.load(std::memory_order_relaxed);
            Uint64 now = SDL_GetTicks64();
            if (last && now > last && now - last > 2000) request_keyframe();
        }
    }
}
#endif

SDL_Texture* Engine::pump_video() {
#ifdef __SWITCH__
    // Present-only: decode_thread_ produces frames. Present decoded frames on
    // a STEADY software clock (59.94 Hz), not once per network frame:
    //  * Stutter: presenting on network arrival ties the flip cadence to arrival
    //    jitter, which drifts against the panel's 60 Hz -> periodic judder even
    //    on a fast link. A steady local clock decouples the two.
    //  * Green screen: re-presenting the held frame when nothing new decoded
    //    keeps a static / low-fps scene (e.g. a "syncing save" screen where
    //    xCloud nearly stops sending) from decaying to an empty surface -- which
    //    the YUV->RGB shader turns bright green.
    // The rate matches the panel's NTSC-derived 59.94 Hz in performance-counter
    // ticks (whole-millisecond deadlines quantize to an uneven 16/17 ms grid).
    // Staying at-or-under the panel rate matters: deko3d aborts (acquireImage ->
    // DkResult_Fail) if we queue frames faster than the compositor drains them.
    // We take our OWN ref of the shared frame so the decode thread can keep
    // producing without recycling the surface the GPU is still sampling.
    constexpr double kDisplayHz = 59.94;
    const double interval =
        static_cast<double>(SDL_GetPerformanceFrequency()) / kDisplayHz;
    double now = static_cast<double>(SDL_GetPerformanceCounter());
    // During a mid-stream reconnect the present loop must keep running with
    // got_frame_ down: re-presenting the dead stream's last frame is what
    // carries the "Reconnecting..." notice to the screen -- without it the
    // user stares at a silent freeze and force-quits seconds before the
    // replacement session delivers (that is how pre3 died in testing).
    bool resuming = resuming_.load(std::memory_order_relaxed);
    dk_video_.set_notice(resuming ? status() : std::string());
    if (dk_video_.initialized() && (got_frame_ || resuming) &&
        now >= next_present_counter_) {
        AVFrame* frame = nullptr;
        uint64_t frame_seq = 0;
        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            if (!got_frame_) {
                // Resuming: hold whatever was last on screen.
                if (present_frame_ && present_frame_->data[0]) {
                    frame = present_frame_;
                    frame_seq = last_present_seq_;
                }
            } else if (pacing_ == VideoPacing::Smooth) {
                uint32_t period =
                    source_refresh_period_.load(std::memory_order_relaxed);
                bool due = !smooth_have_present_ ||
                           ++smooth_refresh_phase_ >= period;
                // >= 2 keeps one decoded frame in reserve so a late arrival
                // becomes a queue dip, not a visible repeat.
                if (due && smooth_frames_.size() >= 2) {
                    SmoothFrame next = smooth_frames_.front();
                    smooth_frames_.pop_front();
                    av_frame_unref(present_frame_);
                    av_frame_move_ref(present_frame_, next.frame);
                    av_frame_free(&next.frame);
                    frame_seq = next.seq;
                    smooth_have_present_ = true;
                    smooth_refresh_phase_ = 0;
                } else if (smooth_have_present_) {
                    frame_seq = last_present_seq_;  // hold the current frame
                }
                if (smooth_have_present_) frame = present_frame_;
            } else if (shared_frame_valid_) {
                av_frame_unref(present_frame_);
                if (av_frame_ref(present_frame_, shared_frame_) == 0)
                    frame = present_frame_;
                frame_seq = shared_frame_seq_;
            }
        }
        if (frame) {
            const bool new_present = frame_seq != last_present_seq_;
            // Hold accounting for the pace| line: how many refreshes the
            // previous frame stayed up (2/2/2... = perfect 30 fps cadence).
            if (new_present) {
                pace_new_.fetch_add(1, std::memory_order_relaxed);
                if (last_present_seq_) {
                    if (present_hold_refreshes_ == 1)
                        pace_hold1_.fetch_add(1, std::memory_order_relaxed);
                    else if (present_hold_refreshes_ == 2)
                        pace_hold2_.fetch_add(1, std::memory_order_relaxed);
                    else if (present_hold_refreshes_ == 3)
                        pace_hold3_.fetch_add(1, std::memory_order_relaxed);
                    else
                        pace_hold4p_.fetch_add(1, std::memory_order_relaxed);
                    if (frame_seq > last_present_seq_ + 1) {
                        uint32_t skipped = static_cast<uint32_t>(
                            frame_seq - last_present_seq_ - 1);
                        pace_skip_.fetch_add(skipped, std::memory_order_relaxed);
                        pace_skip_total_.fetch_add(skipped,
                                                   std::memory_order_relaxed);
                    }
                }
                last_present_seq_ = frame_seq;
                present_hold_refreshes_ = 1;
            } else {
                pace_repeat_.fetch_add(1, std::memory_order_relaxed);
                pace_repeat_total_.fetch_add(1, std::memory_order_relaxed);
                ++present_hold_refreshes_;
            }
            Uint64 present_started = SDL_GetTicks64();
            dk_video_.render(frame);
            uint32_t present_ms =
                static_cast<uint32_t>(SDL_GetTicks64() - present_started);
            uint32_t present_prev =
                present_ms_max_.load(std::memory_order_relaxed);
            if (present_ms > present_prev)
                present_ms_max_.store(present_ms, std::memory_order_relaxed);
            if (new_present) note_present(present_ms);
        }
        next_present_counter_ += interval;
        if (next_present_counter_ < now)
            next_present_counter_ = now + interval;
    }
    return nullptr;
#else
    // PC: no decode thread (SDL texture upload must stay on this render thread),
    // so decode inline and hand back the SDL texture.
    for (;;) {
        std::vector<uint8_t> unit;
        uint32_t gen;
        {
            std::lock_guard<std::mutex> lock(video_mutex_);
            if (video_queue_.empty()) break;
            unit = std::move(video_queue_.front());
            video_queue_.pop_front();
            gen = stream_gen_.load(std::memory_order_relaxed);
        }
        if (decoder_flush_.exchange(false)) video_.flush();
        if (video_.decode(unit.data(), unit.size()) && !got_frame_ &&
            gen == stream_gen_.load(std::memory_order_relaxed)) {
            got_frame_ = true;
            state_ = EngineState::Streaming;
            resuming_ = false;  // replacement session delivered
        }
        if (video_.take_error()) {
            video_resync_.store(true, std::memory_order_relaxed);
            request_keyframe();
        }
    }
    return got_frame_ ? video_.texture() : nullptr;
#endif
}

bool Engine::begin_deko_output() {
#ifdef __SWITCH__
    dk_video_.set_logger([this](const char* m) { log(std::string(m)); });
    dk_video_.set_sharpness(sharpness_);
    dk_video_.set_hud_enabled(debug_hud_);
    bool ok = dk_video_.init();
    log(ok ? "deko3d output started" : "deko3d output FAILED to start");
    return ok;
#else
    return false;
#endif
}

void Engine::end_deko_output() {
#ifdef __SWITCH__
    dk_video_.shutdown();
    log("deko3d output stopped");
#endif
}

void Engine::send_gamepad(const xcloud::GamepadFrame& frame) {
    if (!handshake_done_) return;
    // Once the peer is gone every send fails inside libpeer and logs an error;
    // at 125 Hz that filled the SD log with "sctp not connected" until the app
    // was killed. Nothing to send input to anyway.
    PeerConnectionState peer_state = peer_state_;
    if (peer_state != PEER_CONNECTION_CONNECTED &&
        peer_state != PEER_CONNECTION_COMPLETED)
        return;
    // A refused send means usrsctp's send buffer is full: the association has
    // stopped draining. Pushing another frame 8 ms later cannot help, it just
    // keeps the buffer wedged and holds peer_mutex_ away from the media pump,
    // so give the association a moment. Sends resume the instant it drains.
    Uint64 backoff = input_backoff_until_.load(std::memory_order_relaxed);
    Uint64 pad_now = SDL_GetTicks64();
    if (backoff && pad_now < backoff) {
        input_backoff_skips_++;
        return;
    }
    // Idle suppression, the way the official client does it: an unchanged pad
    // is not worth a packet. Every frame on this channel is reliable and
    // ordered, so repeating one 125 times a second is what fills the send
    // buffer during a lag spike and then makes the server work through stale
    // frames before a current one. Comparison is exact and against the
    // wire-quantized state, so no real input is ever delayed by more than one
    // 8 ms tick (a noisy stick at rest still sends; raising the Deadzone
    // setting is what silences that). A genuinely idle pad costs one
    // heartbeat frame every 250 ms.
    PadSnapshot pad;
    pad.buttons =
        (frame.nexus ? 1u << 0 : 0) | (frame.menu ? 1u << 1 : 0) |
        (frame.view ? 1u << 2 : 0) | (frame.a ? 1u << 3 : 0) |
        (frame.b ? 1u << 4 : 0) | (frame.x ? 1u << 5 : 0) |
        (frame.y ? 1u << 6 : 0) | (frame.dpad_up ? 1u << 7 : 0) |
        (frame.dpad_down ? 1u << 8 : 0) | (frame.dpad_left ? 1u << 9 : 0) |
        (frame.dpad_right ? 1u << 10 : 0) |
        (frame.left_shoulder ? 1u << 11 : 0) |
        (frame.right_shoulder ? 1u << 12 : 0) |
        (frame.left_thumb ? 1u << 13 : 0) |
        (frame.right_thumb ? 1u << 14 : 0);
    pad.lx = static_cast<int16_t>(frame.left_x * 32767.0f);
    pad.ly = static_cast<int16_t>(frame.left_y * 32767.0f);
    pad.rx = static_cast<int16_t>(frame.right_x * 32767.0f);
    pad.ry = static_cast<int16_t>(frame.right_y * 32767.0f);
    pad.lt = static_cast<uint16_t>(frame.left_trigger * 65535.0f);
    pad.rt = static_cast<uint16_t>(frame.right_trigger * 65535.0f);
    if (!pad_dirty_ && pad == last_pad_ && last_pad_send_ &&
        pad_now >= last_pad_send_ && pad_now - last_pad_send_ < 250) {
        input_idle_skips_++;
        return;
    }
    // Bounded wait, never a full block: if the worker wedges inside libpeer
    // while holding peer_mutex_, an unbounded lock here froze presentation,
    // input polling and the exit combo with it (#45). Dropping one 125 Hz
    // full-state frame is invisible; freezing the app is not.
    // Budget = one full input cadence step (main loop sends every 8 ms): a
    // frame that waited 8 ms is still on time for its slot, and under heavy
    // streams the 4 ms budget starved half the frames away (#60).
    std::unique_lock<std::timed_mutex> lock(peer_mutex_, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(8))) {
        input_drop_lock_++;
        return;
    }
    // Serialize only once the send is certain to be attempted: every built
    // packet consumes a sequence number, and the server only ever sees
    // contiguous numbers from the reference client (it assigns them at send
    // time). Building before the lock burned hundreds of numbers during a
    // lag spike while the worker sat in a blocking send; the input channel
    // then stayed dead for the rest of the session (#45).
    std::vector<uint8_t> packet;
    {
        std::lock_guard<std::mutex> input_lock(input_mutex_);
        packet = input_.gamepad_packet(
            frame, static_cast<double>(SDL_GetTicks64() - stream_epoch_));
    }
    if (send_binary_on_channel_locked("input", packet)) {
        input_sent_++;
        input_backoff_until_ = 0;
        last_pad_ = pad;
        last_pad_send_ = pad_now;
        pad_dirty_ = false;
    } else {
        input_send_fail_++;
        input_backoff_until_ = SDL_GetTicks64() + 100;
        // Give the unused number back so the next frame stays contiguous.
        std::lock_guard<std::mutex> input_lock(input_mutex_);
        input_.rollback_sequence();
    }
}

void Engine::request_keyframe() {
    // Called off the worker (decode thread / render thread). Opportunistic:
    // it self-throttles to 1/s and the worker sends PLIs on its own, so
    // skipping when the lock is busy loses nothing -- and never blocks a
    // latency-critical thread on the network lock.
    std::unique_lock<std::timed_mutex> lock(peer_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return;
    request_keyframe_locked();
}

// Caller must hold peer_mutex_ (used from on_video, which runs under it).
void Engine::request_keyframe_locked() {
    if (!handshake_done_ || !peer_) return;
    // Throttle: at most one request per second.
    Uint64 now = SDL_GetTicks64();
    if (now - last_keyframe_req_.load() < 1000) return;
    last_keyframe_req_ = now;
    pli_sent_++;
    peer_connection_request_keyframe(peer_);  // RTCP PLI (the one xCloud honors)
    send_on_channel_locked("control", xcloud::video_keyframe_requested());
}

}  // namespace gnx::stream
