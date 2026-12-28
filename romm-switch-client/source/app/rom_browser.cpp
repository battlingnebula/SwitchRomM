#include "romm/app/rom_browser.hpp"

#include "romm/api.hpp"
#include "romm/app/app.hpp"
#include "romm/filesystem.hpp"
#include "romm/ui/views.hpp"
#include "romm/json.hpp"
#include "romm/logger.hpp"
#include "romm/network.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace romm {

namespace {

constexpr int kTraceFramesAfterNavigation = 8;

struct SyncStateEntry {
    ui::SyncVerifyState state{ui::SyncVerifyState::Idle};
    int newCount{0};
};

std::unordered_map<std::string, SyncStateEntry> gPlatformSyncStates;
bool gSyncCheckRequested = false;
bool gSyncApplyRequested = false;
bool gSyncCheckInFlight = false;
bool gSyncApplyInFlight = false;
size_t gSyncBaselineCount = 0;
std::string gSyncTargetPid;

std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string libraryCacheDir(const Config& cfg) {
    return cfg.downloadDir + "/library_cache";
}

bool writeFileAtomic(const std::string& path, const std::string& content) {
    const std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out.good()) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool readFileAll(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    out = oss.str();
    return !out.empty();
}

void savePlatformsCache(const Config& cfg, const std::vector<Platform>& platforms) {
    if (cfg.downloadDir.empty() || platforms.empty()) {
        return;
    }
    ensureDirectory(libraryCacheDir(cfg));
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < platforms.size(); ++i) {
        const Platform& p = platforms[i];
        if (i) {
            oss << ",";
        }
        oss << "{\"id\":\"" << jsonEscape(p.id) << "\",\"name\":\"" << jsonEscape(p.name)
            << "\",\"slug\":\"" << jsonEscape(p.slug) << "\",\"romCount\":" << p.romCount << "}";
    }
    oss << "]";
    writeFileAtomic(libraryCacheDir(cfg) + "/platforms.json", oss.str());
}

bool loadPlatformsCache(const Config& cfg, std::vector<Platform>& outPlatforms) {
    std::string raw;
    if (cfg.downloadDir.empty() || !readFileAll(libraryCacheDir(cfg) + "/platforms.json", raw)) {
        return false;
    }
    json::Document doc;
    if (!doc.parse(raw) || !doc.root().isArray()) {
        return false;
    }
    outPlatforms.clear();
    for (json::Value o : doc.root().items()) {
        if (!o.isObject()) {
            continue;
        }
        Platform p;
        p.id = o["id"].text();
        p.name = o["name"].stringOr();
        p.slug = o["slug"].stringOr();
        if (auto rc = o["romCount"].integer()) {
            p.romCount = static_cast<int>(*rc);
        }
        if (!p.id.empty()) {
            outPlatforms.push_back(std::move(p));
        }
    }
    return !outPlatforms.empty();
}

std::string platformRomsCachePath(const Config& cfg, const std::string& pid) {
    return libraryCacheDir(cfg) + "/platform_" + safePathComponent(pid) + ".json";
}

std::atomic<bool> gCoverPrefetchRunning{false};

std::string prefetchCoverDiskPath(const Config& cfg, const std::string& url) {
    uint64_t hash = 1469598103934665603ULL; // FNV-1a 64-bit (matches cover_cache.cpp)
    for (unsigned char c : url) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char hex[17]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return cfg.downloadDir + "/covers/" + hex + ".img";
}

void startCoverPrefetchForPlatform(const Config& cfg, const std::vector<Game>& games, const std::string& platName) {
    // Disabled: spawning a detached std::thread with concurrent libcurl/SD I/O crashes on Switch.
    (void)cfg;
    (void)games;
    (void)platName;
    return;
    if (cfg.downloadDir.empty() || games.empty() || !internetConnected()) {
        return;
    }
    bool expected = false;
    if (!gCoverPrefetchRunning.compare_exchange_strong(expected, true)) {
        return; // another platform prefetch is already running
    }
    std::vector<std::string> urls;
    urls.reserve(games.size());
    for (const auto& g : games) {
        if (!g.coverUrl.empty()) {
            urls.push_back(g.coverUrl);
        }
    }
    Config cfgCopy = cfg;
    std::string label = platName;
    std::thread([cfgCopy = std::move(cfgCopy), urls = std::move(urls), label = std::move(label)]() {
        ensureDirectory(cfgCopy.downloadDir + "/covers");
        size_t fetched = 0;
        size_t skipped = 0;
        for (const auto& url : urls) {
            if (!internetConnected()) {
                break;
            }
            const std::string dst = prefetchCoverDiskPath(cfgCopy, url);
            if (fileExists(dst)) {
                ++skipped;
                continue;
            }
            std::string body;
            std::string err;
            if (fetchBinary(cfgCopy, url, body, err) && !body.empty()) {
                if (writeFileAtomic(dst, body)) {
                    ++fetched;
                }
            }
        }
        logLine("Cover backup cache done for " + label + ": fetched=" + std::to_string(fetched) +
                " cached=" + std::to_string(skipped));
        gCoverPrefetchRunning.store(false);
    }).detach();
}

void savePlatformRomsCache(const Config& cfg, const std::string& pid, const std::string& slug,
                           const std::string& name, const std::string& digest, const std::vector<Game>& games) {
    if (cfg.downloadDir.empty() || pid.empty() || games.empty()) {
        return;
    }
    ensureDirectory(libraryCacheDir(cfg));
    std::ostringstream oss;
    oss << "{\"slug\":\"" << jsonEscape(slug) << "\",\"name\":\"" << jsonEscape(name)
        << "\",\"digest\":\"" << jsonEscape(digest) << "\",\"games\":[";
    for (size_t i = 0; i < games.size(); ++i) {
        const Game& g = games[i];
        if (i) {
            oss << ",";
        }
        oss << "{\"id\":\"" << jsonEscape(g.id) << "\",\"title\":\"" << jsonEscape(g.title)
            << "\",\"platformId\":\"" << jsonEscape(g.platformId)
            << "\",\"platformSlug\":\"" << jsonEscape(g.platformSlug)
            << "\",\"fsName\":\"" << jsonEscape(g.fsName)
            << "\",\"coverUrl\":\"" << jsonEscape(g.coverUrl)
            << "\",\"region\":\"" << jsonEscape(g.region)
            << "\",\"sizeBytes\":" << g.sizeBytes << ",\"genres\":[";
        for (size_t gi = 0; gi < g.genres.size(); ++gi) {
            if (gi) {
                oss << ",";
            }
            oss << "\"" << jsonEscape(g.genres[gi]) << "\"";
        }
        oss << "]}";
    }
    oss << "]}";
    writeFileAtomic(platformRomsCachePath(cfg, pid), oss.str());
}

bool loadPlatformRomsCache(const Config& cfg, const std::string& pid, CachedPlatformRoms& out) {
    std::string raw;
    if (cfg.downloadDir.empty() || pid.empty() || !readFileAll(platformRomsCachePath(cfg, pid), raw)) {
        return false;
    }
    json::Document doc;
    if (!doc.parse(raw) || !doc.root().isObject()) {
        return false;
    }
    const json::Value root = doc.root();
    const json::Value list = root["games"];
    if (!list.isArray()) {
        return false;
    }
    out = CachedPlatformRoms{};
    out.slug = root["slug"].stringOr();
    out.name = root["name"].stringOr();
    out.identifierDigest = root["digest"].stringOr();
    for (json::Value o : list.items()) {
        if (!o.isObject()) {
            continue;
        }
        Game g;
        g.id = o["id"].text();
        g.title = o["title"].stringOr();
        g.platformId = o["platformId"].text();
        g.platformSlug = o["platformSlug"].stringOr();
        g.fsName = o["fsName"].stringOr();
        g.coverUrl = o["coverUrl"].stringOr();
        g.region = o["region"].stringOr();
        g.sizeBytes = o["sizeBytes"].unsignedOr0();
        if (o["genres"].isArray()) {
            for (json::Value gv : o["genres"].items()) {
                if (auto gs = gv.string(); gs && !gs->empty()) {
                    g.genres.push_back(*gs);
                }
            }
        }
        if (!g.id.empty()) {
            out.games.push_back(std::move(g));
        }
    }
    return !out.games.empty();
}

void submitRomFetch(App& app, RomFetchRequest req, const char* busyWhat, bool startNewGeneration) {
    req.config = app.session.snapshot();
    {
        if (startNewGeneration) {
            app.status.romFetchGeneration++;
        }
        req.generation = app.status.romFetchGeneration;
        setNetBusy(app.status, busyWhat, SDL_GetTicks());
    }
    if (req.mode == RomFetchRequest::Mode::Probe) {
        logLine("Queued ROM identifiers probe id=" + req.pid);
    } else {
        logLine("Queued ROM page fetch id=" + req.pid + " offset=" + std::to_string(req.offset) +
                " limit=" + std::to_string(req.limit));
    }
    app.browser.romFetchJobs.submit(req);
}

RomFetchRequest pageRequest(const std::string& pid, const std::string& slug, const std::string& name, size_t offset,
                            size_t limit) {
    RomFetchRequest req;
    req.mode = RomFetchRequest::Mode::Page;
    req.pid = pid;
    req.slug = slug;
    req.name = name;
    req.offset = offset;
    req.limit = limit;
    return req;
}

RomFetchRequest probeRequest(const std::string& pid, const std::string& slug, const std::string& name,
                             const std::string& cachedDigest) {
    RomFetchRequest req;
    req.mode = RomFetchRequest::Mode::Probe;
    req.pid = pid;
    req.slug = slug;
    req.name = name;
    req.cachedIdentifierDigest = cachedDigest;
    return req;
}

// Keep the cache to its size limit by dropping the least recently fetched list.
void pruneOtherPlatforms(RomBrowser& browser) {
    auto& cache = browser.otherPlatforms;
    while (cache.size() > kPlatformRomsCacheMaxEntries) {
        auto oldest = std::min_element(cache.begin(), cache.end(), [](const auto& a, const auto& b) {
            return a.second.fetchedAtMs < b.second.fetchedAtMs;
        });
        cache.erase(oldest);
    }
}

// Before replacing the current platform's ROMs with `nextPid`'s, keep them for a quick return.
void stashCurrentPlatform(App& app, const std::string& nextPid) {
    Status& status = app.status;
    if (status.currentPlatformId.empty() || status.currentPlatformId == nextPid || status.romsAll.empty()) {
        return;
    }
    CachedPlatformRoms keep;
    keep.games = std::move(status.romsAll);
    keep.slug = status.currentPlatformSlug;
    keep.name = status.currentPlatformName;
    keep.identifierDigest = app.browser.currentIdentifierDigest;
    keep.fetchedAtMs = app.browser.currentFetchedAtMs;
    app.browser.otherPlatforms[status.currentPlatformId] = std::move(keep);
    pruneOtherPlatforms(app.browser);
}

// Make a cached list the current platform and show it. The cache entry is removed.
// The caller sets currentIdentifierDigest.
void showCachedPlatform(App& app, std::unordered_map<std::string, CachedPlatformRoms>::iterator cached,
                        const std::string& pid, const std::string& slug, const std::string& name, uint32_t nowMs) {
    // Take the entry out before stashing the current platform: the stash inserts into the cache
    // and prunes it, which can erase this very entry.
    CachedPlatformRoms entry = std::move(cached->second);
    app.browser.otherPlatforms.erase(cached);

    Status& status = app.status;
    stashCurrentPlatform(app, pid);
    status.romsAll = std::move(entry.games);
    status.romsAllRevision++;
    rebuildVisibleRoms(app, true);
    status.currentPlatformId = pid;
    status.currentPlatformSlug = entry.slug.empty() ? slug : entry.slug;
    status.currentPlatformName = entry.name.empty() ? name : entry.name;
    status.currentView = Status::View::ROMS;
    app.browser.currentFetchedAtMs = nowMs;
}

// Decide how to open `pid` when no fetch is running. Returns nullopt when a cached list was
// shown straight away, otherwise the request to send.
std::optional<RomFetchRequest> openFromCacheOrPlanFetch(App& app, const std::string& pid, const std::string& slug,
                                                        const std::string& name, uint32_t nowMs) {
    Status& status = app.status;
    RomBrowser& browser = app.browser;
    // Offline-first: always open cached ROMs immediately if present on SD.
    if (status.currentPlatformId == pid && !status.romsAll.empty()) {
        status.currentView = Status::View::ROMS;
        return std::nullopt;
    }
    {
        CachedPlatformRoms disk;
        if (loadPlatformRomsCache(app.config, pid, disk)) {
            logLine("Offline-first: loaded " + std::to_string(disk.games.size()) +
                    " cached ROMs immediately for platform id=" + pid);
            stashCurrentPlatform(app, pid);
            status.romsAll = std::move(disk.games);
            status.romsAllRevision++;
            rebuildVisibleRoms(app, true);
            status.currentPlatformId = pid;
            status.currentPlatformSlug = disk.slug.empty() ? slug : disk.slug;
            status.currentPlatformName = disk.name.empty() ? name : disk.name;
            status.currentView = Status::View::ROMS;
            browser.currentIdentifierDigest = disk.identifierDigest;
            browser.currentFetchedAtMs = nowMs;
            return std::nullopt;
        }
    }
    auto cached = browser.otherPlatforms.find(pid);
    if (cached != browser.otherPlatforms.end()) {
        const bool fresh = nowMs - cached->second.fetchedAtMs <= kPlatformRomsCacheTtlMs;
        if (fresh && !cached->second.games.empty()) {
            const std::string digest = cached->second.identifierDigest;
            showCachedPlatform(app, cached, pid, slug, name, nowMs);
            browser.currentIdentifierDigest = digest;
            return std::nullopt;
        }
        if (!cached->second.identifierDigest.empty()) {
            return probeRequest(pid, slug, name, cached->second.identifierDigest);
        }
        browser.otherPlatforms.erase(cached);
    }
    return pageRequest(pid, slug, name, 0, kRomsFirstPageLimit);
}

// What the UI thread logs once a ROM fetch result has been applied.
struct AppliedRomFetch {
    bool shown{false};
    bool failed{false};
    size_t count{0};
    std::string firstTitle;
    std::string error;
    std::optional<RomFetchRequest> nextRequest;
};

// The cached list was confirmed current: show it. Returns false if nothing usable is cached.
bool showProbedList(App& app, const RomFetchResult& done) {
    Status& status = app.status;
    RomBrowser& browser = app.browser;
    const uint32_t nowMs = SDL_GetTicks();
    if (status.currentPlatformId == done.req.pid && !status.romsAll.empty()) {
        status.currentView = Status::View::ROMS;
        browser.currentFetchedAtMs = nowMs;
        if (!done.identifierDigest.empty()) {
            browser.currentIdentifierDigest = done.identifierDigest;
        }
        return true;
    }
    auto cached = browser.otherPlatforms.find(done.req.pid);
    if (cached == browser.otherPlatforms.end() || cached->second.games.empty()) {
        return false;
    }
    const std::string digest = !done.identifierDigest.empty() ? done.identifierDigest : cached->second.identifierDigest;
    showCachedPlatform(app, cached, done.req.pid, done.req.slug, done.req.name, nowMs);
    browser.currentIdentifierDigest = digest;
    return true;
}

void applyProbeResult(App& app, const RomFetchResult& done, AppliedRomFetch& applied) {
    Status& status = app.status;
    if (gSyncCheckInFlight && done.req.pid == gSyncTargetPid) {
        if (done.probeFailed) {
            gSyncCheckInFlight = false;
            clearNetBusy(status);
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::Offline, 0);
            logWarn("Sync check failed (offline/unreachable): " + done.error);
            return;
        }
        if (done.probeUnchanged) {
            gSyncCheckInFlight = false;
            clearNetBusy(status);
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::InSync, 0);
            logLine("Sync verified: platform id=" + done.req.pid + " is In sync.");
            return;
        }
        // Digest changed — fetch page 0 to inspect total count vs cached count.
        applied.nextRequest = pageRequest(done.req.pid, done.req.slug, done.req.name, 0, kRomsFirstPageLimit);
        status.netBusyWhat = "Checking new games...";
        return;
    }
    if (done.probeFailed) {
        logWarn("ROM identifiers probe failed; falling back to full fetch: " + done.error);
    }
    if (done.probeUnchanged && showProbedList(app, done)) {
        clearNetBusy(status);
        applied.shown = true;
        applied.count = status.romsAll.size();
        if (!status.romsAll.empty()) {
            applied.firstTitle = status.romsAll[0].title;
        }
        return;
    }
    applied.nextRequest = pageRequest(done.req.pid, done.req.slug, done.req.name, 0, kRomsFirstPageLimit);
    status.netBusyWhat = "Fetching ROMs...";
}

void applyFetchError(App& app, const RomFetchResult& done, AppliedRomFetch& applied) {
    Status& status = app.status;
    clearNetBusy(status);
    if ((gSyncCheckInFlight || gSyncApplyInFlight) && done.req.pid == gSyncTargetPid) {
        gSyncCheckInFlight = false;
        gSyncApplyInFlight = false;
        ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::Offline, 0);
        logWarn("Sync fetch failed for platform id=" + done.req.pid + ": " + done.error);
        return;
    }
    if (done.offset != 0) {
        // The list is already on screen; a later page failing only leaves it short.
        logWarn("Background ROM page fetch failed offset=" + std::to_string(done.offset) + ": " + done.error);
        return;
    }
    CachedPlatformRoms disk;
    if (loadPlatformRomsCache(app.config, done.req.pid, disk)) {
        logWarn("Offline fallback: loaded " + std::to_string(disk.games.size()) +
                " cached ROMs for platform id=" + done.req.pid);
        stashCurrentPlatform(app, done.req.pid);
        status.romsAll = std::move(disk.games);
        status.romsAllRevision++;
        rebuildVisibleRoms(app, true);
        status.currentPlatformId = done.req.pid;
        status.currentPlatformSlug = disk.slug.empty() ? done.req.slug : disk.slug;
        status.currentPlatformName = disk.name.empty() ? done.req.name : disk.name;
        status.currentView = Status::View::ROMS;
        app.browser.currentIdentifierDigest = disk.identifierDigest;
        app.browser.currentFetchedAtMs = SDL_GetTicks();
        applied.shown = true;
        applied.count = status.romsAll.size();
        return;
    }
    applied.failed = true;
    applied.error = done.error;
    status.currentView = Status::View::ERROR;
    status.lastError = done.error;
    status.lastErrorInfo =
        done.errorInfo.code == ErrorCode::None ? classifyError(done.error, ErrorCategory::Network) : done.errorInfo;
    explainIfOffline(status.lastErrorInfo);
}

void applyFirstPage(App& app, RomFetchResult& done, AppliedRomFetch& applied) {
    Status& status = app.status;
    RomBrowser& browser = app.browser;
    if (gSyncCheckInFlight && done.req.pid == gSyncTargetPid) {
        gSyncCheckInFlight = false;
        clearNetBusy(status);
        const size_t serverTotal = done.totalKnown ? done.total : done.games.size();
        if (serverTotal > gSyncBaselineCount) {
            const int diff = static_cast<int>(serverTotal - gSyncBaselineCount);
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::NewGames, diff);
            logLine("Sync check: " + std::to_string(diff) + " new game(s) available for id=" + done.req.pid);
        } else {
            // Count matches (or fewer on server) — mark in sync and keep digest up to date.
            if (!done.identifierDigest.empty()) {
                browser.currentIdentifierDigest = done.identifierDigest;
                savePlatformRomsCache(app.config, status.currentPlatformId, status.currentPlatformSlug,
                                      status.currentPlatformName, browser.currentIdentifierDigest, status.romsAll);
            }
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::InSync, 0);
            logLine("Sync verified: platform id=" + done.req.pid + " is In sync.");
        }
        return;
    }
    applied.count = done.games.size();
    if (!done.games.empty()) {
        applied.firstTitle = done.games[0].title;
    }
    const uint32_t nowMs = SDL_GetTicks();
    stashCurrentPlatform(app, done.req.pid);
    status.romsAll = std::move(done.games);
    status.romsAllRevision++;
    rebuildVisibleRoms(app, true);
    status.currentPlatformId = done.req.pid;
    status.currentPlatformSlug = done.req.slug;
    status.currentPlatformName = done.req.name;
    browser.currentFetchedAtMs = nowMs;
    if (!done.identifierDigest.empty()) {
        browser.currentIdentifierDigest = done.identifierDigest;
    }
    status.currentView = Status::View::ROMS;
    browser.remoteSearch.clear();
    browser.nextPageOffset = done.nextOffset;
    browser.nextPageLimit = kRomsNextPageLimit;
    if (done.hasMore) {
        setNetBusy(status, "Loading remaining ROMs...", SDL_GetTicks());
        applied.nextRequest =
            pageRequest(done.req.pid, done.req.slug, done.req.name, browser.nextPageOffset, browser.nextPageLimit);
    } else {
        clearNetBusy(status);
        savePlatformRomsCache(app.config, status.currentPlatformId, status.currentPlatformSlug,
                              status.currentPlatformName, browser.currentIdentifierDigest, status.romsAll);
        for (Platform& p : status.platforms) {
            if (p.id == status.currentPlatformId) {
                p.romCount = status.romsAll.size();
                savePlatformsCache(app.config, status.platforms);
                break;
            }
        }
        if (gSyncApplyInFlight && done.req.pid == gSyncTargetPid) {
            gSyncApplyInFlight = false;
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::InSync, 0);
        }
        startCoverPrefetchForPlatform(app.config, status.romsAll, status.currentPlatformName);
    }
    applied.shown = true;
}

// Later pages are appended, skipping ROMs already in the list.
void applyNextPage(App& app, RomFetchResult& done, AppliedRomFetch& applied) {
    Status& status = app.status;
    RomBrowser& browser = app.browser;
    const size_t before = status.romsAll.size();
    std::unordered_set<std::string> seenIds;
    seenIds.reserve(status.romsAll.size() + done.games.size());
    for (const auto& g : status.romsAll) {
        seenIds.insert(g.id);
    }
    for (auto& g : done.games) {
        if (seenIds.insert(g.id).second) {
            status.romsAll.push_back(std::move(g));
        }
    }
    status.romsAllRevision++;
    applied.count = status.romsAll.size() - before;
    if (done.hasMore) {
        browser.nextPageOffset = done.nextOffset;
        applied.nextRequest =
            pageRequest(done.req.pid, done.req.slug, done.req.name, browser.nextPageOffset, browser.nextPageLimit);
        setNetBusy(status, "Loading remaining ROMs...", SDL_GetTicks());
    } else {
        clearNetBusy(status);
        savePlatformRomsCache(app.config, status.currentPlatformId, status.currentPlatformSlug,
                              status.currentPlatformName, browser.currentIdentifierDigest, status.romsAll);
        for (Platform& p : status.platforms) {
            if (p.id == status.currentPlatformId) {
                p.romCount = status.romsAll.size();
                savePlatformsCache(app.config, status.platforms);
                break;
            }
        }
        if (gSyncApplyInFlight && done.req.pid == gSyncTargetPid) {
            gSyncApplyInFlight = false;
            ui::setPlatformSyncState(done.req.pid, ui::SyncVerifyState::InSync, 0);
        }
        startCoverPrefetchForPlatform(app.config, status.romsAll, status.currentPlatformName);
    }
    applied.shown = true;
}

} // namespace

namespace ui {

void requestPlatformSyncCheck() {
    gSyncCheckRequested = true;
}

void requestPlatformSyncApply() {
    gSyncApplyRequested = true;
}

bool consumePlatformSyncCheckRequest() {
    if (!gSyncCheckRequested) {
        return false;
    }
    gSyncCheckRequested = false;
    return true;
}

bool consumePlatformSyncApplyRequest() {
    if (!gSyncApplyRequested) {
        return false;
    }
    gSyncApplyRequested = false;
    return true;
}

void setPlatformSyncState(const std::string& pid, SyncVerifyState state, int newCount) {
    if (pid.empty()) {
        return;
    }
    gPlatformSyncStates[pid] = SyncStateEntry{state, newCount};
}

SyncVerifyState getPlatformSyncState(const std::string& pid, int& outNewCount) {
    outNewCount = 0;
    auto it = gPlatformSyncStates.find(pid);
    if (it == gPlatformSyncStates.end()) {
        return SyncVerifyState::Idle;
    }
    outNewCount = it->second.newCount;
    return it->second.state;
}

} // namespace ui

void startRomBrowserWorkers(RomBrowser& browser) {
    browser.platformJobs.start([](const PlatformListRequest& req) {
        PlatformListResult result;
        result.generation = req.generation;
        result.ok = fetchPlatformList(req.config, result.platforms, result.error, &result.info);
        return result;
    });
    browser.romFetchJobs.start(runRomFetch);
    browser.remoteSearchJobs.start(runRemoteSearch, kRemoteSearchCoalesceMs);
}

void stopRomBrowserWorkers(RomBrowser& browser) {
    browser.platformJobs.stop();
    browser.romFetchJobs.stop();
    browser.remoteSearchJobs.stop();
}

void requestPlatformList(App& app) {
    ++app.browser.platformGeneration;
    // Offline-first: boot straight into cached platforms without waiting on the network.
    {
        std::vector<Platform> cachedPlatforms;
        if (loadPlatformsCache(app.config, cachedPlatforms)) {
            logLine("Offline-first boot: loaded " + std::to_string(cachedPlatforms.size()) +
                    " cached platforms immediately.");
            clearNetBusy(app.status);
            app.status.platforms = std::move(cachedPlatforms);
            app.status.selectedPlatformIndex = 0;
            app.status.currentView = Status::View::PLATFORMS;
            app.viewChangedThisFrame = true;
            return;
        }
    }
    {
        setNetBusy(app.status, "Connecting to RomM...", SDL_GetTicks());
    }
    app.browser.platformJobs.submit({app.session.snapshot(), app.browser.platformGeneration});
}

void pollPlatformList(App& app) {
    auto result = app.browser.platformJobs.pollResult();
    if (!result || result->generation != app.browser.platformGeneration) {
        return;
    }
    Status& status = app.status;
    clearNetBusy(status);
    if (result->ok) {
        logLine("Platforms loaded: " + std::to_string(result->platforms.size()));
        savePlatformsCache(app.config, result->platforms);
        status.platforms = std::move(result->platforms);
        status.selectedPlatformIndex = 0;
        status.currentView = Status::View::PLATFORMS;
        return;
    }
    std::vector<Platform> cachedPlatforms;
    if (loadPlatformsCache(app.config, cachedPlatforms)) {
        logWarn("Offline fallback: loaded " + std::to_string(cachedPlatforms.size()) + " cached platforms.");
        status.platforms = std::move(cachedPlatforms);
        status.selectedPlatformIndex = 0;
        status.currentView = Status::View::PLATFORMS;
        return;
    }
    logError("Platform load failed: " + result->error);
    status.lastError = result->error;
    status.lastErrorInfo = result->info;
    status.currentView = Status::View::ACCOUNT;
    const bool rejected = result->info.category == ErrorCategory::Auth;
    std::string message = "Cannot connect to RomM. Check the server URL and connection.";
    if (rejected) {
        message = "RomM rejected the saved login. Press A to pair again.";
    } else if (!internetConnected()) {
        message = kNotConnectedMessage;
    }
    app.account.showError(message, rejected);
}

void openSelectedPlatform(App& app) {
    Status& status = app.status;
    RomBrowser& browser = app.browser;
    std::string pid;
    std::string slug;
    std::string name;
    {
        const int sel = status.selectedPlatformIndex;
        if (sel >= 0 && sel < static_cast<int>(status.platforms.size())) {
            const Platform& platform = status.platforms[static_cast<size_t>(sel)];
            pid = platform.id;
            slug = platform.slug;
            name = platform.name;
        }
    }
    if (pid.empty()) {
        logLine("Select on PLATFORMS but index out of range.");
        return;
    }

    std::optional<RomFetchRequest> fetch;
    const uint32_t nowMs = SDL_GetTicks();
    if (!browser.romFetchJobs.busy()) {
        browser.remoteSearch.clear();
        fetch = openFromCacheOrPlanFetch(app, pid, slug, name, nowMs);
    } else {
        // Another platform is still loading; replace that request with this one.
        fetch = pageRequest(pid, slug, name, 0, kRomsFirstPageLimit);
    }
    app.viewChangedThisFrame = true;
    if (!fetch) {
        app.render.traceNextFrames(kTraceFramesAfterNavigation);
        logLine("ROM fetch cache hit for platform id=" + pid);
        return;
    }

    const bool isProbe = fetch->mode == RomFetchRequest::Mode::Probe;
    const char* busyWhat =
        isProbe ? "Checking changes..." : (browser.romFetchJobs.busy() ? "Switching platform..." : "Fetching ROMs...");
    if (!isProbe) {
        browser.nextPageOffset = 0;
    }
    submitRomFetch(app, *fetch, busyWhat, true);
}

void pollRomFetch(App& app) {
    if (ui::consumePlatformSyncCheckRequest() && !app.status.currentPlatformId.empty()) {
        const std::string& pid = app.status.currentPlatformId;
        if (!internetConnected()) {
            ui::setPlatformSyncState(pid, ui::SyncVerifyState::Offline, 0);
            logLine("Sync check skipped: no internet connection.");
        } else {
            gSyncTargetPid = pid;
            gSyncBaselineCount = app.status.romsAll.size();
            gSyncCheckInFlight = true;
            gSyncApplyInFlight = false;
            ui::setPlatformSyncState(pid, ui::SyncVerifyState::Checking, 0);
            RomFetchRequest req = app.browser.currentIdentifierDigest.empty()
                                      ? pageRequest(pid, app.status.currentPlatformSlug, app.status.currentPlatformName,
                                                    0, kRomsFirstPageLimit)
                                      : probeRequest(pid, app.status.currentPlatformSlug, app.status.currentPlatformName,
                                                     app.browser.currentIdentifierDigest);
            submitRomFetch(app, req, "Checking for updates...", true);
        }
    }
    if (ui::consumePlatformSyncApplyRequest() && !app.status.currentPlatformId.empty()) {
        const std::string& pid = app.status.currentPlatformId;
        gSyncTargetPid = pid;
        gSyncCheckInFlight = false;
        gSyncApplyInFlight = true;
        ui::setPlatformSyncState(pid, ui::SyncVerifyState::Checking, 0);
        submitRomFetch(app,
                       pageRequest(pid, app.status.currentPlatformSlug, app.status.currentPlatformName, 0,
                                   kRomsFirstPageLimit),
                       "Updating library...", true);
    }

    auto done = app.browser.romFetchJobs.pollResult();
    if (!done) {
        return;
    }
    Status& status = app.status;
    AppliedRomFetch applied;
    {
        if (done->req.generation != status.romFetchGeneration) {
            // Superseded or cancelled. Only clear the spinner if nothing else is loading.
            if (!app.browser.romFetchJobs.busy() && !app.browser.remoteSearch.inFlight) {
                clearNetBusy(status);
            }
        } else if (done->probeOnly) {
            applyProbeResult(app, *done, applied);
        } else if (!done->ok) {
            applyFetchError(app, *done, applied);
        } else if (done->offset == 0) {
            applyFirstPage(app, *done, applied);
        } else {
            applyNextPage(app, *done, applied);
        }
    }
    if (applied.nextRequest) {
        const RomFetchRequest& next = *applied.nextRequest;
        submitRomFetch(app, next, next.offset == 0 ? "Fetching ROMs..." : "Loading remaining ROMs...", false);
    }
    if (applied.failed) {
        logError("Failed to fetch ROMs: " + applied.error);
    } else if (applied.shown) {
        app.render.traceNextFrames(kTraceFramesAfterNavigation);
        logLine("Fetched ROMs count=" + std::to_string(applied.count) +
                (applied.firstTitle.empty() ? "" : " first=" + applied.firstTitle));
    }
}

void cancelRomFetch(App& app) {
    app.status.romFetchGeneration++;
    clearNetBusy(app.status);
    app.browser.remoteSearch.inFlight = false;
    app.browser.romFetchJobs.clearPending();
    app.browser.remoteSearchJobs.clearPending();
    logLine("Cancelled ROM fetch.");
}

void abandonLibraryRequests(App& app) {
    ++app.browser.platformGeneration;
    ++app.status.romFetchGeneration;
    ++app.browser.remoteSearch.generation;
    app.browser.romFetchJobs.clearPending();
    app.browser.remoteSearchJobs.clearPending();
    app.browser.remoteSearch.inFlight = false;
}

void forgetLoadedRoms(App& app) {
    app.browser.otherPlatforms.clear();
    app.status.roms.clear();
    app.status.romsAll.clear();
    app.status.romsRevision++;
    app.status.romsAllRevision++;
}

} // namespace romm
