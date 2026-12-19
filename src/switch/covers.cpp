#include "covers.hpp"

#include <sys/stat.h>

#include <cctype>
#include <cstdio>
#include <fstream>

#include "../core/http.hpp"

namespace gnx {

namespace {
constexpr size_t kMaxCoverBytes = 2u * 1024u * 1024u;
}

Covers::Covers(gfx::Gfx& gfx, std::string cache_dir)
    : gfx_(gfx), cache_dir_(std::move(cache_dir)) {
    mkdir(cache_dir_.c_str(), 0755);
    thread_ = std::thread(&Covers::worker, this);
}

Covers::~Covers() {
    quit_ = true;
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    for (auto& [key, entry] : textures_)
        if (entry.texture) SDL_DestroyTexture(entry.texture);
}

SDL_Texture* Covers::get(const std::string& title_id, const std::string& url) {
    auto found = textures_.find(title_id);
    if (found != textures_.end()) {
        found->second.last_used = ++use_clock_;
        return found->second.texture;
    }
    if (url.empty() || !cover_title_id_ok(title_id)) return nullptr;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!pending_.count(title_id)) {
        pending_.insert(title_id);
        jobs_.push_back({title_id, url});
        wake_.notify_one();
    }
    return nullptr;
}

void Covers::evict_if_needed(const std::string& keep_id) {
    while (texture_bytes_ > kTextureBudgetBytes && textures_.size() > 1) {
        auto victim = textures_.end();
        for (auto it = textures_.begin(); it != textures_.end(); ++it) {
            if (it->first == keep_id) continue;
            if (victim == textures_.end() ||
                it->second.last_used < victim->second.last_used)
                victim = it;
        }
        if (victim == textures_.end()) break;
        if (victim->second.texture) SDL_DestroyTexture(victim->second.texture);
        texture_bytes_ -= victim->second.bytes;
        textures_.erase(victim);
    }
}

void Covers::pump() {
    for (int budget = 0; budget < 3; ++budget) {
        Done done;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (done_.empty()) return;
            done = std::move(done_.front());
            done_.pop_front();
        }
        // pump() runs on the UI thread after the previous frame was presented,
        // so no cover texture from that frame is still referenced by a draw
        // call. Destroying an LRU texture here does not race the renderer.
        SDL_Texture* texture =
            done.bytes.empty()
                ? nullptr
                : gfx_.texture_from_memory(done.bytes.data(),
                                           done.bytes.size());
        size_t bytes = 0;
        if (texture) {
            int w = 0, h = 0;
            SDL_QueryTexture(texture, nullptr, nullptr, &w, &h);
            if (w > 0 && h > 0)
                bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        }
        auto existing = textures_.find(done.title_id);
        if (existing != textures_.end()) {
            if (existing->second.texture)
                SDL_DestroyTexture(existing->second.texture);
            texture_bytes_ -= existing->second.bytes;
            textures_.erase(existing);
        }
        textures_[done.title_id] = {texture, bytes, ++use_clock_};
        texture_bytes_ += bytes;
        evict_if_needed(done.title_id);
    }
}

void Covers::drop_textures() {
    for (auto& [key, entry] : textures_)
        if (entry.texture) SDL_DestroyTexture(entry.texture);
    textures_.clear();
    texture_bytes_ = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.clear();  // allow re-queue after the renderer is rebuilt
    done_.clear();     // bytes decoded for the old renderer are useless
}

void Covers::worker() {
    Http http;
    http.set_abort_flag(&quit_);  // unblock in-flight download on shutdown
    while (!quit_) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] { return quit_ || !jobs_.empty(); });
            if (quit_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }

        std::vector<char> bytes;
        if (cover_title_id_ok(job.title_id)) {
            std::string path = cache_dir_ + "/" + job.title_id + ".img";
            std::ifstream cached(path, std::ios::binary);
            if (cached) {
                bytes.assign(std::istreambuf_iterator<char>(cached), {});
                if (bytes.size() > kMaxCoverBytes) bytes.clear();
            } else {
                try {
                    HttpResponse response = http.get(job.url);
                    if (response.ok() && !response.body.empty() &&
                        response.body.size() <= kMaxCoverBytes) {
                        bytes.assign(response.body.begin(), response.body.end());
                        std::ofstream out(path,
                                          std::ios::binary | std::ios::trunc);
                        out.write(bytes.data(),
                                  static_cast<std::streamsize>(bytes.size()));
                    }
                } catch (const std::exception&) {
                    // Leave bytes empty; pump() caches the miss.
                }
            }
        }

        std::lock_guard<std::mutex> lock(mutex_);
        done_.push_back({job.title_id, std::move(bytes)});
    }
}

}  // namespace gnx
