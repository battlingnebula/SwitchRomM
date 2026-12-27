#include "romm/ui/cover_cache.hpp"

#include "romm/api.hpp"
#include "romm/filesystem.hpp"
#include "romm/logger.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace romm::ui {

namespace {

constexpr int kBytesPerPixel = 4; // CoverLoader decodes to RGBA

bool gSyncToggleRequested = false;
bool gSyncActive = false;
size_t gSyncDone = 0;
size_t gSyncTotal = 0;
std::vector<Game> gSyncGames;
Config gSyncConfig;

std::string coverDiskPath(const Config& cfg, const std::string& url) {
    uint64_t hash = 1469598103934665603ULL; // FNV-1a 64-bit
    for (unsigned char c : url) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char hex[17]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return cfg.downloadDir + "/covers/" + hex + ".img";
}

bool readCoverFromDisk(const std::string& path, std::vector<unsigned char>& outData) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return false;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0 || size > 8 * 1024 * 1024) {
        return false;
    }
    outData.resize(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(outData.data()), size));
}

void writeCoverToDisk(const Config& cfg, const std::string& path, const std::vector<unsigned char>& data) {
    if (data.empty() || cfg.downloadDir.empty()) {
        return;
    }
    ensureDirectory(cfg.downloadDir + "/covers");
    const std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        return;
    }
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    if (out.good()) {
        std::remove(path.c_str());
        std::rename(tmp.c_str(), path.c_str());
    } else {
        std::remove(tmp.c_str());
    }
}

bool fetchCoverData(const std::string& url, const Config& cfg, std::vector<unsigned char>& outData, std::string& err) {
    const std::string cachePath = coverDiskPath(cfg, url);
    if (readCoverFromDisk(cachePath, outData)) {
        return true;
    }
    std::string body;
    if (!fetchBinary(cfg, url, body, err)) {
        return false;
    }
    outData.assign(body.begin(), body.end());
    writeCoverToDisk(cfg, cachePath, outData);
    return true;
}

} // namespace

void toggleCoverSync(const std::vector<Game>& games, const Config& config) {
    if (gSyncActive) {
        gSyncToggleRequested = true;
        gSyncGames.clear();
        return;
    }
    if (games.empty()) {
        return;
    }
    gSyncGames = games;
    gSyncConfig = config;
    gSyncToggleRequested = true;
}

bool isCoverSyncActive() {
    return gSyncActive;
}

void getCoverSyncProgress(size_t& done, size_t& total) {
    done = gSyncDone;
    total = gSyncTotal;
}

void CoverCache::start() {
    loader_.start(fetchCoverData);
}

void CoverCache::stop() {
    pending_.clear();
    pendingUrls_.clear();
    syncQueue_.clear();
    inFlightUrl_.clear();
    inFlightIsSync_ = false;
    gSyncActive = false;
    gSyncToggleRequested = false;
    loader_.stop();
}

void CoverCache::evictIfNeeded() {
    while (entries_.size() > kMaxCachedTextures) {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.lastUsed < oldest->second.lastUsed) {
                oldest = it;
            }
        }
        if (oldest->second.texture) {
            SDL_DestroyTexture(oldest->second.texture);
        }
        entries_.erase(oldest);
    }
}

void CoverCache::applyPendingSyncToggle() {
    if (!gSyncToggleRequested) {
        return;
    }
    gSyncToggleRequested = false;
    if (gSyncActive) {
        syncQueue_.clear();
        gSyncActive = false;
        logLine("Cover sync stopped by user at " + std::to_string(gSyncDone) + "/" + std::to_string(gSyncTotal));
        return;
    }
    syncQueue_.clear();
    gSyncDone = 0;
    gSyncTotal = 0;
    for (const auto& g : gSyncGames) {
        if (g.coverUrl.empty()) {
            continue;
        }
        ++gSyncTotal;
        const std::string path = coverDiskPath(gSyncConfig, g.coverUrl);
        if (fileExists(path)) {
            ++gSyncDone;
            continue;
        }
        syncQueue_.push_back(CoverJob{g.coverUrl, g.title, gSyncConfig});
    }
    gSyncGames.clear();
    gSyncActive = !syncQueue_.empty();
    logLine("Cover sync queued: " + std::to_string(syncQueue_.size()) + " missing of " + std::to_string(gSyncTotal));
}

void CoverCache::dispatchNext() {
    if (!inFlightUrl_.empty()) {
        return;
    }
    if (!pending_.empty()) {
        CoverJob job = std::move(pending_.front());
        pending_.pop_front();
        pendingUrls_.erase(job.url);
        inFlightUrl_ = job.url;
        inFlightIsSync_ = false;
        loader_.request(std::move(job), "");
        return;
    }
    while (!syncQueue_.empty()) {
        CoverJob job = std::move(syncQueue_.front());
        syncQueue_.pop_front();
        if (fileExists(coverDiskPath(gSyncConfig, job.url))) {
            ++gSyncDone;
            continue;
        }
        inFlightUrl_ = job.url;
        inFlightIsSync_ = true;
        loader_.request(std::move(job), "");
        return;
    }
    if (gSyncActive) {
        gSyncActive = false;
        logLine("Cover sync complete: " + std::to_string(gSyncDone) + "/" + std::to_string(gSyncTotal));
    }
}

void CoverCache::uploadFinishedCover(SDL_Renderer* renderer) {
    applyPendingSyncToggle();
    if (auto result = loader_.poll()) {
        const bool wasSync = inFlightIsSync_;
        if (result->url == inFlightUrl_) {
            inFlightUrl_.clear();
            inFlightIsSync_ = false;
        }
        if (wasSync) {
            ++gSyncDone;
            dispatchNext();
            return; // already saved to disk cache; skip uploading off-screen textures to RAM
        }
        if (!renderer) {
            return;
        }
        if (!result->ok || result->pixels.empty()) {
            logWarn("Cover fetch failed for " + result->title + ": " + result->error);
            if (failedUrls_.size() >= kMaxFailedUrls) {
                failedUrls_.clear();
            }
            failedUrls_.insert(result->url);
        } else {
            SDL_Texture* texture =
                SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, result->w, result->h);
            if (texture && SDL_UpdateTexture(texture, nullptr, result->pixels.data(), result->w * kBytesPerPixel) == 0) {
                SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
                if (auto existing = entries_.find(result->url); existing != entries_.end()) {
                    if (existing->second.texture) {
                        SDL_DestroyTexture(existing->second.texture);
                    }
                    entries_.erase(existing);
                }
                entries_[result->url] = Entry{texture, ++useCounter_};
                evictIfNeeded();
                logDebug("Loaded cover for " + result->title + " (" + std::to_string(result->w) + "x" +
                             std::to_string(result->h) + ")",
                         "COVER");
            } else {
                if (texture) {
                    SDL_DestroyTexture(texture);
                }
                logWarn("Cover texture upload failed for " + result->title);
                failedUrls_.insert(result->url);
            }
        }
    }
    dispatchNext();
}

SDL_Texture* CoverCache::textureFor(const std::string& url) const {
    if (url.empty()) {
        return nullptr;
    }
    auto it = entries_.find(url);
    if (it == entries_.end() || !it->second.texture) {
        return nullptr;
    }
    it->second.lastUsed = ++useCounter_;
    return it->second.texture;
}

bool CoverCache::failed(const std::string& url) const {
    return !url.empty() && failedUrls_.count(url) > 0;
}

void CoverCache::request(const std::string& url, const std::string& title, const Config& config) {
    if (url.empty() || failed(url)) {
        return;
    }
    if (entries_.count(url) > 0 || url == inFlightUrl_ || pendingUrls_.count(url) > 0) {
        return;
    }
    if (pending_.size() >= kMaxPendingRequests) {
        return;
    }
    pending_.push_back(CoverJob{url, title, config});
    pendingUrls_.insert(url);
    dispatchNext();
}

void CoverCache::releaseTexture() {
    for (auto& kv : entries_) {
        if (kv.second.texture) {
            SDL_DestroyTexture(kv.second.texture);
        }
    }
    entries_.clear();
}

} // namespace romm::ui
