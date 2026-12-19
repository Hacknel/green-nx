#pragma once

#include <SDL2/SDL.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cover_id.hpp"
#include "gfx.hpp"

namespace gnx {

// Box-art cache: downloads covers on a worker thread to the SD card, decodes
// them off the render thread, and hands raw bytes to the main thread which
// turns them into textures (SDL textures must be created on the render thread).
//
// Decoded textures stay in an LRU bounded by bytes, not by title count. The
// budget holds the visible grid plus recently viewed cards. Files on the SD
// card are kept.
class Covers {
public:
    // 8 MiB keeps several screens of the h=300 box art this client requests
    // (a 300 px RGBA cover is a few hundred KB) without retaining a whole
    // library of decoded textures.
    static constexpr size_t kTextureBudgetBytes = 8u * 1024u * 1024u;

    Covers(gfx::Gfx& gfx, std::string cache_dir);
    ~Covers();

    // Returns the texture if ready, nullptr otherwise (and queues the fetch).
    SDL_Texture* get(const std::string& title_id, const std::string& url);

    // Main-thread pump: turn finished downloads into textures (a few per frame).
    void pump();

    // Destroy all cached textures (call before the renderer is torn down for a
    // deko3d stream). They reload lazily from the on-disk cache afterwards.
    void drop_textures();

    size_t texture_bytes() const { return texture_bytes_; }

private:
    void worker();
    void evict_if_needed(const std::string& keep_id);

    gfx::Gfx& gfx_;
    std::string cache_dir_;

    struct CachedTexture {
        SDL_Texture* texture = nullptr;
        size_t bytes = 0;
        uint64_t last_used = 0;
    };
    std::unordered_map<std::string, CachedTexture> textures_;
    std::unordered_set<std::string> pending_;
    size_t texture_bytes_ = 0;
    uint64_t use_clock_ = 0;

    struct Job {
        std::string title_id;
        std::string url;
    };
    struct Done {
        std::string title_id;
        std::vector<char> bytes;
    };

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    std::deque<Done> done_;
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

}  // namespace gnx
