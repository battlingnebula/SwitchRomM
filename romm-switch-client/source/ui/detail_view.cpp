#include "romm/api.hpp"
#include "romm/filesystem.hpp"
#include "romm/json.hpp"
#include "romm/logger.hpp"
#include "romm/network.hpp"
#include "romm/text.hpp"
#include "romm/ui/font.hpp"
#include "romm/ui/views.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace romm::ui {

namespace {

// RomM-inspired dark palette
constexpr SDL_Color kBackdrop{16, 18, 26, 255};
constexpr SDL_Color kCardBg{24, 28, 38, 255};
constexpr SDL_Color kCardBorder{48, 56, 76, 255};
constexpr SDL_Color kPillBg{32, 38, 52, 255};
constexpr SDL_Color kPillBorder{66, 78, 106, 255};
constexpr SDL_Color kMutedText{164, 174, 196, 255};
constexpr SDL_Color kSubtleText{122, 132, 154, 255};

constexpr SDL_Color kPlayBg{34, 148, 88, 255};
constexpr SDL_Color kPlayBorder{104, 232, 160, 255};
constexpr SDL_Color kInstallBg{42, 98, 186, 255};
constexpr SDL_Color kInstallBorder{122, 178, 255, 255};

constexpr SDL_Color kPinIdleBg{40, 44, 58, 255};
constexpr SDL_Color kPinIdleBorder{104, 96, 72, 255};
constexpr SDL_Color kPinActiveBg{168, 124, 24, 255};
constexpr SDL_Color kPinActiveBorder{250, 208, 88, 255};

constexpr SDL_Color kDeleteBg{108, 34, 44, 255};
constexpr SDL_Color kDeleteBorder{224, 96, 108, 255};
constexpr SDL_Color kConfirmBg{196, 56, 36, 255};
constexpr SDL_Color kConfirmBorder{255, 200, 110, 255};
constexpr SDL_Color kCoverPlaceholder{36, 44, 62, 255};

// Layout geometry (1280x720)
constexpr SDL_Rect kCoverRect{64, 92, 286, 330};
constexpr int kRightX = 384;
constexpr int kRightW = 832;

constexpr SDL_Rect kPrimaryBtnRect{kRightX, 214, 192, 46};
constexpr SDL_Rect kPinBtnRect{kRightX + 206, 214, 180, 46};
constexpr SDL_Rect kDeleteBtnRect{kRightX + 400, 214, 220, 46};

constexpr SDL_Rect kOverviewCardRect{kRightX, 284, kRightW, 208};
constexpr SDL_Rect kFileStripRect{64, 520, kScreenWidth - 128, 72};

constexpr Uint32 kConfirmTimeoutMs = 4000;
constexpr Uint32 kToastDurationMs = 2600;

std::string gConfirmGameId;
Uint32 gConfirmUntilMs = 0;
std::string gDeleteNotice;
Uint32 gDeleteNoticeUntilMs = 0;

// --- Single persistent metadata worker (mirrors CoverCache pattern) ---

std::string detailMetaCachePath(const Config& config, const std::string& gameId) {
    if (config.downloadDir.empty() || gameId.empty()) {
        return {};
    }
    return config.downloadDir + "/detail_cache/" + safePathComponent(gameId) + ".json";
}

std::string escapeJsonStr(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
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

void writeJsonArray(std::ostringstream& oss, const std::vector<std::string>& arr) {
    oss << "[";
    for (size_t i = 0; i < arr.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "\"" << escapeJsonStr(arr[i]) << "\"";
    }
    oss << "]";
}

void saveDetailMetaToDisk(const Config& config, const Game& g) {
    const std::string path = detailMetaCachePath(config, g.id);
    if (path.empty()) {
        return;
    }
    ensureDirectory(config.downloadDir + "/detail_cache");

    std::ostringstream oss;
    oss << "{";
    oss << "\"platformName\":\"" << escapeJsonStr(g.platformName) << "\",";
    oss << "\"releaseDate\":\"" << escapeJsonStr(g.releaseDate) << "\",";
    oss << "\"region\":\"" << escapeJsonStr(g.region) << "\",";
    oss << "\"summary\":\"" << escapeJsonStr(g.summary) << "\",";
    oss << "\"players\":\"" << escapeJsonStr(g.players) << "\",";
    oss << "\"genres\":"; writeJsonArray(oss, g.genres); oss << ",";
    oss << "\"developers\":"; writeJsonArray(oss, g.developers); oss << ",";
    oss << "\"publishers\":"; writeJsonArray(oss, g.publishers); oss << ",";
    oss << "\"franchises\":"; writeJsonArray(oss, g.franchises);
    oss << "}";

    const std::string data = oss.str();
    const std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        return;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (out.good()) {
        std::remove(path.c_str());
        std::rename(tmp.c_str(), path.c_str());
    } else {
        std::remove(tmp.c_str());
    }
}

void readMetaArray(json::Value arr, std::vector<std::string>& out) {
    if (!arr.isArray()) {
        return;
    }
    out.clear();
    for (json::Value item : arr.items()) {
        if (auto s = item.string(); s && !s->empty()) {
            out.push_back(*s);
        }
    }
}

bool loadDetailMetaFromDisk(const Config& config, const std::string& gameId, Game& out) {
    const std::string path = detailMetaCachePath(config, gameId);
    if (path.empty()) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    json::Document doc;
    if (!doc.parse(oss.str()) || !doc.root().isObject()) {
        return false;
    }
    const json::Value obj = doc.root();
    out.id = gameId;
    if (auto s = obj["platformName"].string()) out.platformName = *s;
    if (auto s = obj["releaseDate"].string()) out.releaseDate = *s;
    if (auto s = obj["region"].string()) out.region = *s;
    if (auto s = obj["summary"].string()) out.summary = *s;
    if (auto s = obj["players"].string()) out.players = *s;
    readMetaArray(obj["genres"], out.genres);
    readMetaArray(obj["developers"], out.developers);
    readMetaArray(obj["publishers"], out.publishers);
    readMetaArray(obj["franchises"], out.franchises);
    return true;
}

void mergeMetaFields(Game& merged, const Game& m) {
    if (merged.platformName.empty()) merged.platformName = m.platformName;
    if (merged.releaseDate.empty()) merged.releaseDate = m.releaseDate;
    if (merged.region.empty()) merged.region = m.region;
    if (merged.summary.empty()) merged.summary = m.summary;
    if (merged.players.empty()) merged.players = m.players;
    if (merged.genres.empty()) merged.genres = m.genres;
    if (merged.developers.empty()) merged.developers = m.developers;
    if (merged.publishers.empty()) merged.publishers = m.publishers;
    if (merged.franchises.empty()) merged.franchises = m.franchises;
}

enum class MetaState {
    Idle,
    Loading,
    Ready,
    Offline,
    Failed,
};

struct MetaJob {
    Game game;
    Config config;
};

class DetailMetaWorker {
public:
    ~DetailMetaWorker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    MetaState resolve(const Game& base, const Config& config, Game& outMerged) {
        outMerged = base;
        if (base.id.empty()) {
            return MetaState::Idle;
        }
        if (!base.summary.empty()) {
            return MetaState::Ready;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = cache_.find(base.id); it != cache_.end()) {
            mergeMetaFields(outMerged, it->second);
            return MetaState::Ready;
        }
        if (failed_.count(base.id) > 0) {
            return MetaState::Failed;
        }
        if (inFlightId_ == base.id || (hasPending_ && pending_.game.id == base.id)) {
            return MetaState::Loading;
        }

        ensureStartedLocked();
        pending_ = MetaJob{base, config};
        hasPending_ = true;
        cv_.notify_one();
        return MetaState::Loading;
    }

private:
    void ensureStartedLocked() {
        if (started_) {
            return;
        }
        started_ = true;
        worker_ = std::thread([this]() { loop(); });
    }

    void loop() {
        while (true) {
            MetaJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stopping_ || hasPending_; });
                if (stopping_) {
                    return;
                }
                job = std::move(pending_);
                hasPending_ = false;
                inFlightId_ = job.game.id;
            }

            // 1. Check disk cache first (works online and offline)
            Game result;
            bool ok = loadDetailMetaFromDisk(job.config, job.game.id, result);
            if (!ok && !job.config.serverUrl.empty() && internetConnected()) {
                // 2. Fetch /api/roms/{id} once and persist to detail_cache/
                result = job.game;
                std::string err;
                ok = enrichGameWithFiles(job.config, result, err);
                if (ok) {
                    saveDetailMetaToDisk(job.config, result);
                } else {
                    logDebug("Detail metadata fetch failed for id=" + job.game.id + ": " + err, "DETAIL");
                }
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (ok) {
                    cache_[job.game.id] = std::move(result);
                    failed_.erase(job.game.id);
                } else {
                    failed_.insert(job.game.id);
                }
                inFlightId_.clear();
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool started_{false};
    bool stopping_{false};
    bool hasPending_{false};
    MetaJob pending_;
    std::string inFlightId_;
    std::unordered_map<std::string, Game> cache_;
    std::unordered_set<std::string> failed_;
};

DetailMetaWorker& metaWorker() {
    static DetailMetaWorker instance;
    return instance;
}

// --- UI helpers ---

void drawOutline(SDL_Renderer* renderer, const SDL_Rect& rect, SDL_Color color, int thickness = 2) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    for (int t = 0; t < thickness; ++t) {
        SDL_Rect r{rect.x - t, rect.y - t, rect.w + t * 2, rect.h + t * 2};
        SDL_RenderDrawRect(renderer, &r);
    }
}

bool containsPoint(const SDL_Rect& r, int x, int y) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

void drawPill(SDL_Renderer* renderer, int& x, int y, const std::string& label, SDL_Color bg, SDL_Color border,
              SDL_Color textColor) {
    const int w = textWidth(label) + 22;
    if (x + w > kRightX + kRightW) {
        return;
    }
    const SDL_Rect pill{x, y, w, 28};
    fillRect(renderer, pill, bg);
    drawOutline(renderer, pill, border, 1);
    drawText(renderer, pill.x + 11, pill.y + 4, label, textColor);
    x += w + 8;
}

std::string joinList(const std::vector<std::string>& items, size_t maxItems = 3) {
    std::string out;
    const size_t n = std::min(items.size(), maxItems);
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += items[i];
    }
    return out;
}

void drawWrappedText(SDL_Renderer* renderer, int x, int y, int maxW, int lineH, int maxLines,
                     const std::string& text, SDL_Color color) {
    if (text.empty() || maxLines <= 0) {
        return;
    }
    std::string line;
    std::string word;
    int drawn = 0;

    auto flushLine = [&](const std::string& l, bool ellipsize) {
        if (drawn >= maxLines) {
            return;
        }
        drawText(renderer, x, y + drawn * lineH, ellipsize ? fitText(l + "...", maxW) : l, color);
        ++drawn;
    };

    for (size_t i = 0; i <= text.size(); ++i) {
        const char ch = (i < text.size()) ? text[i] : ' ';
        if (ch == '\r') {
            continue;
        }
        if (ch == ' ' || ch == '\n' || i == text.size()) {
            if (!word.empty()) {
                const std::string candidate = line.empty() ? word : (line + " " + word);
                if (!line.empty() && textWidth(candidate) > maxW) {
                    if (drawn == maxLines - 1) {
                        flushLine(line, true);
                        return;
                    }
                    flushLine(line, false);
                    line = word;
                } else {
                    line = candidate;
                }
                word.clear();
            }
            if (ch == '\n' && !line.empty()) {
                flushLine(line, drawn == maxLines - 1 && i + 1 < text.size());
                line.clear();
                if (drawn >= maxLines) {
                    return;
                }
            }
        } else {
            word.push_back(ch);
        }
    }
    if (!line.empty() && drawn < maxLines) {
        flushLine(line, false);
    }
}

SDL_Rect fitRectPreserveAspect(const SDL_Rect& bounds, int texW, int texH) {
    if (texW <= 0 || texH <= 0) {
        return bounds;
    }
    const float scaleX = static_cast<float>(bounds.w) / static_cast<float>(texW);
    const float scaleY = static_cast<float>(bounds.h) / static_cast<float>(texH);
    const float scale = std::min(scaleX, scaleY);
    const int dstW = std::max(1, static_cast<int>(texW * scale + 0.5f));
    const int dstH = std::max(1, static_cast<int>(texH * scale + 0.5f));
    return SDL_Rect{
        bounds.x + (bounds.w - dstW) / 2,
        bounds.y + (bounds.h - dstH) / 2,
        dstW,
        dstH,
    };
}

void drawCoverPlaceholder(SDL_Renderer* renderer, const SDL_Rect& cover, const char* message) {
    fillRect(renderer, cover, kCoverPlaceholder);
    const int tx = cover.x + std::max(8, (cover.w - textWidth(message)) / 2);
    drawText(renderer, tx, cover.y + cover.h / 2 - 10, message, kMutedText);
}

void drawCover(const FrameContext& frame, const Game& game, const SDL_Rect& cover) {
    if (game.coverUrl.empty()) {
        drawCoverPlaceholder(frame.renderer, cover, "No cover URL");
        drawOutline(frame.renderer, cover, kCardBorder, 2);
        return;
    }
    if (SDL_Texture* texture = frame.state.covers.textureFor(game.coverUrl)) {
        int texW = 0;
        int texH = 0;
        SDL_QueryTexture(texture, nullptr, nullptr, &texW, &texH);
        const SDL_Rect dst = fitRectPreserveAspect(cover, texW, texH);
        SDL_RenderCopy(frame.renderer, texture, nullptr, &dst);
        drawOutline(frame.renderer, dst, kCardBorder, 2);
        return;
    }
    if (frame.state.covers.failed(game.coverUrl)) {
        drawCoverPlaceholder(frame.renderer, cover, "No cover");
    } else {
        drawCoverPlaceholder(frame.renderer, cover, "Loading cover...");
        frame.state.covers.request(game.coverUrl, game.title, frame.config);
    }
    drawOutline(frame.renderer, cover, kCardBorder, 2);
}

void setDeleteNotice(const std::string& msg) {
    gDeleteNotice = msg;
    gDeleteNoticeUntilMs = SDL_GetTicks() + kToastDurationMs;
}

bool isConfirming(const std::string& gameId) {
    if (gameId.empty() || gConfirmGameId != gameId) {
        return false;
    }
    if (SDL_GetTicks() >= gConfirmUntilMs) {
        gConfirmGameId.clear();
        return false;
    }
    return true;
}

bool isPinned(const Game& game, const Config& config) {
    for (const Game& p : getPinnedGames(config)) {
        if (!game.id.empty() && p.id == game.id) {
            return true;
        }
    }
    return false;
}

void drawButton(SDL_Renderer* renderer, const SDL_Rect& rect, const std::string& label, SDL_Color bg,
                SDL_Color border, SDL_Color textColor) {
    fillRect(renderer, rect, bg);
    drawOutline(renderer, rect, border, 2);
    drawText(renderer, rect.x + (rect.w - textWidth(label)) / 2, rect.y + (rect.h - 20) / 2, label, textColor);
}

} // namespace

void clearDetailDeleteConfirm() {
    gConfirmGameId.clear();
    gConfirmUntilMs = 0;
}

bool hitTestDetailPrimaryButton(int x, int y) {
    return containsPoint(kPrimaryBtnRect, x, y);
}

bool hitTestDetailPinButton(int x, int y) {
    return containsPoint(kPinBtnRect, x, y);
}

bool hitTestDetailDeleteButton(int x, int y) {
    return containsPoint(kDeleteBtnRect, x, y);
}

void triggerDetailDelete(const Game& game, const Config& config) {
    const std::string path = findInstalledRomPath(game, config);
    if (path.empty()) {
        clearDetailDeleteConfirm();
        return;
    }
    if (!isConfirming(game.id)) {
        gConfirmGameId = game.id;
        gConfirmUntilMs = SDL_GetTicks() + kConfirmTimeoutMs;
        setDeleteNotice("Press L or tap Delete again to confirm");
        return;
    }

    clearDetailDeleteConfirm();
    std::error_code ec;
    const std::filesystem::path target(path);
    const bool isDir = std::filesystem::is_directory(target, ec);
    ec.clear();
    if (isDir) {
        std::filesystem::remove_all(target, ec);
    } else {
        std::filesystem::remove(target, ec);
    }

    if (ec) {
        logWarn("Delete ROM failed for " + path + ": " + ec.message());
        setDeleteNotice("Delete failed: " + ec.message());
    } else {
        logLine("Deleted installed ROM: " + path);
        setDeleteNotice("Deleted from SD (saves kept)");
    }
}

void drawDetailView(const FrameContext& frame, ViewChrome& chrome) {
    SDL_Renderer* renderer = frame.renderer;

    const SDL_Rect bg{0, 56, kScreenWidth, kScreenHeight - 56 - kFooterHeight};
    fillRect(renderer, bg, kBackdrop);

    chrome.header = "DETAIL";
    chrome.controls = "X=install  R3=pin  -=queue  Y=view queue  B=back  +=exit";
    if (frame.snap.romsVisible.empty()) {
        drawText(renderer, 80, 120, "No ROM selected.", kWhite);
        return;
    }

    Game game;
    const MetaState metaState = metaWorker().resolve(frame.snap.romsVisible[0], frame.config, game);

    const std::string installedPath = findInstalledRomPath(game, frame.config);
    const bool installed = !installedPath.empty();
    const bool pinned = isPinned(game, frame.config);
    const std::string platformShort = game.platformSlug.empty() ? game.platformId : game.platformSlug;
    const std::string platformFull = game.platformName.empty() ? platformShort : game.platformName;

    chrome.header = (platformShort.empty() ? "DETAIL" : platformShort) + "  ·  SwitchRomM";
    chrome.controls = installed
                          ? "A=play  X=re-download  R3=pin  L=delete  Up/Down=prev/next  B=back"
                          : "X=install  R3=pin  -=queue  Y=view queue  Up/Down=prev/next  B=back";

    // Left hero box art
    drawCover(frame, game, kCoverRect);

    // Right column: Title + rich subtitle
    drawText(renderer, kRightX, 96, fitText(game.title, kRightW), kWhite);

    std::string metaLine = platformFull;
    if (!game.releaseDate.empty()) {
        metaLine += "  ·  " + game.releaseDate;
    }
    if (!game.region.empty()) {
        metaLine += "  ·  " + game.region;
    }
    drawText(renderer, kRightX, 130, fitText(metaLine, kRightW), kMutedText);

    // Pill badges row
    int px = kRightX;
    if (game.sizeBytes > 0) {
        drawPill(renderer, px, 168, humanSize(game.sizeBytes), kPillBg, kPillBorder, kWhite);
    }
    if (!game.players.empty()) {
        drawPill(renderer, px, 168, game.players, kPillBg, kPillBorder, kMutedText);
    }
    drawPill(renderer, px, 168, installed ? "Installed" : "Not installed",
             installed ? SDL_Color{22, 68, 46, 255} : kPillBg,
             installed ? kPlayBorder : kPillBorder,
             installed ? kPlayBorder : kMutedText);
    for (size_t i = 0; i < game.genres.size() && i < 2; ++i) {
        drawPill(renderer, px, 168, game.genres[i], kPillBg, kPillBorder, kMutedText);
    }

    // Action buttons row
    if (installed) {
        drawButton(renderer, kPrimaryBtnRect, "A: PLAY", kPlayBg, kPlayBorder, kWhite);
    } else {
        drawButton(renderer, kPrimaryBtnRect, "X: INSTALL", kInstallBg, kInstallBorder, kWhite);
    }

    drawButton(renderer, kPinBtnRect, pinned ? "R3: PINNED" : "R3: PIN",
               pinned ? kPinActiveBg : kPinIdleBg,
               pinned ? kPinActiveBorder : kPinIdleBorder, kWhite);

    if (installed) {
        const bool confirming = isConfirming(game.id);
        drawButton(renderer, kDeleteBtnRect, confirming ? "Confirm Delete?" : "L: DELETE ROM",
                   confirming ? kConfirmBg : kDeleteBg,
                   confirming ? kConfirmBorder : kDeleteBorder, kWhite);
    }

    // OVERVIEW card
    fillRect(renderer, kOverviewCardRect, kCardBg);
    drawOutline(renderer, kOverviewCardRect, kCardBorder, 1);

    const int ox = kOverviewCardRect.x + 20;
    const int ow = kOverviewCardRect.w - 40;
    int oy = kOverviewCardRect.y + 14;
    drawText(renderer, ox, oy, "OVERVIEW", kSubtleText);
    oy += 30;

    if (!game.summary.empty()) {
        drawWrappedText(renderer, ox, oy, ow, 26, 4, game.summary, kWhite);
    } else if (metaState == MetaState::Loading) {
        drawText(renderer, ox, oy, "Loading overview...", kMutedText);
    } else if (metaState == MetaState::Ready) {
        drawText(renderer, ox, oy, "No overview available for this title.", kMutedText);
    } else {
        drawText(renderer, ox, oy,
                 internetConnected() ? "Could not load overview from RomM."
                                     : "No overview cached yet (offline).",
                 kMutedText);
    }

    // Compact metadata footer inside Overview card
    const int my = kOverviewCardRect.y + kOverviewCardRect.h - 42;
    std::string credits;
    if (!game.developers.empty()) {
        credits += "Dev: " + joinList(game.developers, 2);
    }
    if (!game.publishers.empty()) {
        if (!credits.empty()) {
            credits += "   ·   ";
        }
        credits += "Pub: " + joinList(game.publishers, 2);
    }
    if (!game.franchises.empty()) {
        if (!credits.empty()) {
            credits += "   ·   ";
        }
        credits += "Series: " + game.franchises[0];
    }
    if (!credits.empty()) {
        drawText(renderer, ox, my, fitText(credits, ow), kMutedText);
    }

    // Slim bottom FILE INFO strip
    fillRect(renderer, kFileStripRect, kCardBg);
    drawOutline(renderer, kFileStripRect, kCardBorder, 1);
    const int fx = kFileStripRect.x + 18;
    const int fw = kFileStripRect.w - 36;
    const std::string fileLine =
        "File: " + (game.fsName.empty() ? game.title : game.fsName) + "   ·   ID: " + game.id +
        (frame.snap.queueCount > 0 ? ("   ·   Queue: " + std::to_string(frame.snap.queueCount)) : "");
    drawText(renderer, fx, kFileStripRect.y + 12, fitText(fileLine, fw), kWhite);
    drawText(renderer, fx, kFileStripRect.y + 40,
             fitText(installed ? ("SD: " + installedPath) : "SD: Not downloaded yet", fw), kSubtleText);

    // Toast notification
    if (!gDeleteNotice.empty() && SDL_GetTicks() < gDeleteNoticeUntilMs) {
        const int toastW = textWidth(gDeleteNotice) + 36;
        const SDL_Rect toast{(kScreenWidth - toastW) / 2, kScreenHeight - kFooterHeight - 54, toastW, 36};
        fillRect(renderer, toast, SDL_Color{28, 20, 48, 245});
        drawOutline(renderer, toast, kConfirmBorder, 2);
        drawText(renderer, toast.x + 18, toast.y + 8, gDeleteNotice, kConfirmBorder);
    } else if (!gDeleteNotice.empty()) {
        gDeleteNotice.clear();
    }
}

} // namespace romm::ui
