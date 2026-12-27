#pragma once

#include "romm/config.hpp"
#include "romm/cover_loader.hpp"

#include <SDL2/SDL.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace romm::ui {

// Bounded LRU cover texture cache for both the NSO-style grid and DETAIL view.
// Covers are fetched and decoded off the UI thread by CoverLoader and queued sequentially.
class CoverCache {
public:
    static constexpr size_t kMaxCachedTextures = 32;
    static constexpr size_t kMaxPendingRequests = 24;
    static constexpr size_t kMaxFailedUrls = 128;

    CoverCache() = default;
    CoverCache(const CoverCache&) = delete;
    CoverCache& operator=(const CoverCache&) = delete;

    void start();
    void stop();

    // Turn a finished download into a texture and dispatch the next queued request.
    void uploadFinishedCover(SDL_Renderer* renderer);

    // The texture for `url` (marking it recently used), or nullptr if not loaded yet.
    SDL_Texture* textureFor(const std::string& url) const;

    // The last fetch of `url` failed (missing, too large or undecodable).
    bool failed(const std::string& url) const;

    // Queue `url` to be fetched if not already cached, pending, in-flight, or recently failed.
    void request(const std::string& url, const std::string& title, const Config& config);

    // Free all textures. Must run before the SDL renderer is destroyed.
    void releaseTexture();

private:
    struct Entry {
        SDL_Texture* texture{nullptr};
        uint64_t lastUsed{0};
    };

    void evictIfNeeded();
    void dispatchNext();

    CoverLoader loader_;
    mutable std::unordered_map<std::string, Entry> entries_;
    mutable uint64_t useCounter_{0};
    std::deque<CoverJob> pending_;
    std::unordered_set<std::string> pendingUrls_;
    std::string inFlightUrl_;
    std::unordered_set<std::string> failedUrls_;
};

} // namespace romm::ui
