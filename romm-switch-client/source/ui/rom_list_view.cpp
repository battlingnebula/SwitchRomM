#include "romm/filesystem.hpp"
#include "romm/logger.hpp"
#include "romm/text.hpp"
#include "romm/ui/font.hpp"
#include "romm/ui/views.hpp"
#include "romm/util.hpp"
#include "stb_image.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace romm::ui {

namespace {

constexpr int kRailRowH = 44;
constexpr int kRailIconSize = 30;
constexpr int kTileCoverH = 148;
constexpr auto kCompletedCacheTtl = std::chrono::seconds(5);

// RomM Purple palette
constexpr SDL_Color kRailBg{26, 18, 46, 235};
constexpr SDL_Color kRailItem{42, 28, 72, 195};
constexpr SDL_Color kRailActive{126, 68, 214, 255};
constexpr SDL_Color kAccentBorder{186, 128, 255, 255};

// Lightweight cache for optional platform icons loaded from <downloadDir>/icons/<slug>.png.
struct IconEntry {
    SDL_Texture* texture{nullptr};
    int w{0};
    int h{0};
    bool tried{false};
};

std::unordered_map<std::string, IconEntry> gPlatformIcons;
IconEntry gPinIcon;
SDL_Renderer* gIconRenderer = nullptr;

const IconEntry& loadPinIcon(SDL_Renderer* renderer, const Config& config) {
    if (renderer != gIconRenderer) {
        if (gPinIcon.texture) {
            SDL_DestroyTexture(gPinIcon.texture);
        }
        gPinIcon = IconEntry{};
    }
    if (gPinIcon.tried) {
        return gPinIcon;
    }
    gPinIcon.tried = true;
    const std::string path = config.downloadDir + "/icons/pin.png";
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return gPinIcon;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0 || size > 4 * 1024 * 1024) {
        return gPinIcon;
    }
    std::vector<unsigned char> fileBytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(fileBytes.data()), size)) {
        return gPinIcon;
    }
    int w = 0, h = 0, ch = 0;
    unsigned char* pixels =
        stbi_load_from_memory(fileBytes.data(), static_cast<int>(fileBytes.size()), &w, &h, &ch, 4);
    if (!pixels) {
        return gPinIcon;
    }
    SDL_Texture* tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (tex && SDL_UpdateTexture(tex, nullptr, pixels, w * 4) == 0) {
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        gPinIcon.texture = tex;
        gPinIcon.w = w;
        gPinIcon.h = h;
    } else if (tex) {
        SDL_DestroyTexture(tex);
    }
    stbi_image_free(pixels);
    return gPinIcon;
}

const char* stateLabel(const std::optional<QueueState>& state) {
    if (!state) {
        return "not installed";
    }
    switch (*state) {
        case QueueState::Pending:
            return "queued";
        case QueueState::Downloading:
            return "downloading";
        case QueueState::Finalizing:
            return "finalizing";
        case QueueState::Completed:
            return "installed";
        case QueueState::Resumable:
            return "resumable";
        case QueueState::Failed:
            return "failed";
        case QueueState::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

SDL_Color badgeColor(QueueState state) {
    switch (state) {
        case QueueState::Pending:
            return {135, 135, 145, 255};
        case QueueState::Downloading:
            return {255, 196, 64, 255};
        case QueueState::Finalizing:
            return {235, 210, 75, 255};
        case QueueState::Completed:
            return {46, 204, 113, 255};
        case QueueState::Resumable:
            return {235, 145, 55, 255};
        case QueueState::Failed:
            return {225, 70, 70, 255};
        case QueueState::Cancelled:
            return {240, 170, 75, 255};
    }
    return {100, 100, 100, 220};
}

SDL_Rect fitAspect(int srcW, int srcH, const SDL_Rect& dst) {
    if (srcW <= 0 || srcH <= 0 || dst.w <= 0 || dst.h <= 0) {
        return dst;
    }
    const float srcAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
    const float dstAspect = static_cast<float>(dst.w) / static_cast<float>(dst.h);
    SDL_Rect out = dst;
    if (srcAspect > dstAspect) {
        out.h = std::max(1, static_cast<int>(dst.w / srcAspect));
        out.y = dst.y + (dst.h - out.h) / 2;
    } else {
        out.w = std::max(1, static_cast<int>(dst.h * srcAspect));
        out.x = dst.x + (dst.w - out.w) / 2;
    }
    return out;
}

std::string shortPlatformName(const Platform& p) {
    const std::string slug = util::toLowerAscii(p.slug);
    if (slug == "snes") return "SNES";
    if (slug == "nes") return "NES";
    if (slug == "gba") return "GBA";
    if (slug == "gbc") return "GBC";
    if (slug == "gb") return "GB";
    if (slug == "genesis" || slug == "megadrive") return "Genesis";
    if (slug == "segacd") return "Sega CD";
    if (slug == "mastersystem") return "SMS";
    if (slug == "gamegear") return "GG";
    if (slug == "n64") return "N64";
    if (slug == "psx" || slug == "ps1") return "PS1";
    return p.name;
}

const IconEntry& loadPlatformIcon(SDL_Renderer* renderer, const Config& config, const Platform& p) {
    if (renderer != gIconRenderer) {
        for (auto& kv : gPlatformIcons) {
            if (kv.second.texture) {
                SDL_DestroyTexture(kv.second.texture);
            }
        }
        gPlatformIcons.clear();
        gIconRenderer = renderer;
    }
    const std::string slug = util::toLowerAscii(p.slug);
    auto& entry = gPlatformIcons[slug];
    if (entry.tried || slug.empty()) {
        return entry;
    }
    entry.tried = true;
    const std::string path = config.downloadDir + "/icons/" + slug + ".png";
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return entry;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0 || size > 4 * 1024 * 1024) {
        return entry;
    }
    std::vector<unsigned char> fileBytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(fileBytes.data()), size)) {
        return entry;
    }
    int w = 0;
    int h = 0;
    int channels = 0;
    unsigned char* pixels =
        stbi_load_from_memory(fileBytes.data(), static_cast<int>(fileBytes.size()), &w, &h, &channels, 4);
    if (!pixels) {
        return entry;
    }
    SDL_Texture* tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (tex && SDL_UpdateTexture(tex, nullptr, pixels, w * 4) == 0) {
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        entry.texture = tex;
        entry.w = w;
        entry.h = h;
    } else if (tex) {
        SDL_DestroyTexture(tex);
    }
    stbi_image_free(pixels);
    return entry;
}

bool isCompletedOnDiskCached(const Game& game, const Config& config, CompletedOnDiskCache& cache) {
    const std::string& key = !game.id.empty() ? game.id : game.fsName;
    if (key.empty()) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    auto it = cache.byKey.find(key);
    if (it != cache.byKey.end() && now - it->second.checkedAt < kCompletedCacheTtl) {
        return it->second.completed;
    }
    const bool completed = isGameCompletedOnDisk(game, config);
    cache.byKey[key] = CompletedOnDiskCache::Entry{completed, now};
    return completed;
}

std::optional<QueueState> displayedState(const Game& game, const FrameContext& frame) {
    if (isCompletedOnDiskCached(game, frame.config, frame.state.completedOnDisk)) {
        return QueueState::Completed;
    }
    const auto& states = frame.state.queueStates.byGameId;
    if (auto it = states.find(game.id); it != states.end()) {
        return it->second;
    }
    return std::nullopt;
}

void drawBorder(SDL_Renderer* renderer, const SDL_Rect& rect, SDL_Color color, int thickness) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    for (int t = 0; t < thickness; ++t) {
        SDL_Rect r{rect.x - t, rect.y - t, rect.w + t * 2, rect.h + t * 2};
        SDL_RenderDrawRect(renderer, &r);
    }
}

void drawPlatformRail(const FrameContext& frame, int selectedPlatform) {
    SDL_Renderer* renderer = frame.renderer;
    const SDL_Rect rail{kRailX, kRailY, kRailW, kRailH};
    fillRect(renderer, rail, kRailBg);
    drawBorder(renderer, rail, SDL_Color{96, 66, 158, 170}, 1);

    drawText(renderer, kRailX + 12, kRailY + 10, "CONSOLES", kHintColor);
    const auto& platforms = frame.snap.platforms;
    const int maxRows = (kRailH - 46 - 48) / kRailRowH;
    int y = kRailY + 42;
    for (int i = 0; i < static_cast<int>(platforms.size()) && i < maxRows; ++i) {
        const Platform& plat = platforms[static_cast<size_t>(i)];
        const bool active = (i == selectedPlatform);
        const SDL_Rect item{kRailX + 8, y, kRailW - 16, kRailRowH - 6};
        if (active) {
            fillRect(renderer, item, kRailActive);
            fillRect(renderer, SDL_Rect{item.x, item.y, 4, item.h}, kWhite);
        } else {
            fillRect(renderer, item, kRailItem);
        }

        const SDL_Rect iconSlot{item.x + 10, item.y + (item.h - kRailIconSize) / 2, kRailIconSize, kRailIconSize};
        const IconEntry& icon = loadPlatformIcon(renderer, frame.config, plat);
        if (icon.texture) {
            const SDL_Rect dst = fitAspect(icon.w, icon.h, iconSlot);
            SDL_RenderCopy(renderer, icon.texture, nullptr, &dst);
        } else {
            fillRect(renderer, iconSlot, active ? SDL_Color{82, 42, 150, 255} : SDL_Color{28, 18, 48, 255});
            const std::string tag = shortPlatformName(plat).substr(0, 2);
            drawText(renderer, iconSlot.x + (iconSlot.w - textWidth(tag)) / 2, iconSlot.y + 4, tag, kHintColor);
        }

        const int textX = iconSlot.x + iconSlot.w + 8;
        const int maxTextW = (item.x + item.w - 8) - textX;
        drawText(renderer, textX, item.y + 8, fitText(shortPlatformName(plat), maxTextW), kWhite);
        y += kRailRowH;
    }

    // Bottom-of-rail offline-first SYNC button
    const SDL_Rect syncBtn{kRailX + 8, kRailY + kRailH - 46, kRailW - 16, 38};
    const bool syncingCovers = isCoverSyncActive();
    int newCount = 0;
    std::string activePid;
    for (const Platform& p : frame.snap.platforms) {
        if (p.name == frame.snap.currentPlatformName) {
            activePid = p.id;
            break;
        }
    }
    const SyncVerifyState st = getPlatformSyncState(activePid, newCount);

    SDL_Color btnBg = kRailItem;
    SDL_Color btnBorder = kAccentBorder;
    SDL_Color textColor = kWhite;
    std::string syncLabel = "SYNC";

    if (syncingCovers) {
        size_t done = 0;
        size_t total = 0;
        getCoverSyncProgress(done, total);
        btnBg = SDL_Color{42, 168, 96, 255};
        btnBorder = SDL_Color{120, 240, 170, 255};
        syncLabel = std::to_string(done) + "/" + std::to_string(total);
    } else if (st == SyncVerifyState::Checking) {
        btnBg = SDL_Color{62, 74, 128, 255};
        btnBorder = SDL_Color{140, 170, 255, 255};
        syncLabel = "Checking...";
    } else if (st == SyncVerifyState::InSync) {
        btnBg = SDL_Color{34, 148, 84, 255};
        btnBorder = SDL_Color{110, 235, 160, 255};
        syncLabel = "In sync";
    } else if (st == SyncVerifyState::NewGames) {
        btnBg = SDL_Color{176, 126, 26, 255};
        btnBorder = SDL_Color{245, 200, 76, 255};
        syncLabel = "+" + std::to_string(std::max(1, newCount)) + " new";
    } else if (st == SyncVerifyState::Offline) {
        btnBg = SDL_Color{120, 44, 52, 255};
        btnBorder = SDL_Color{220, 110, 120, 255};
        syncLabel = "Offline";
    }

    fillRect(renderer, syncBtn, btnBg);
    drawBorder(renderer, syncBtn, btnBorder, 2);
    drawText(renderer, syncBtn.x + (syncBtn.w - textWidth(syncLabel)) / 2, syncBtn.y + 9, syncLabel, textColor);
}

void drawLetterStrip(const FrameContext& frame) {
    SDL_Renderer* renderer = frame.renderer;
    const char active = frame.snap.romLetterFilter;
    // 28 slots: [0]='All' (value 0), [1]='#', [2..27]='A'..'Z'
    for (int i = 0; i < kLetterCount; ++i) {
        const char value = (i == 0) ? 0 : (i == 1) ? '#' : static_cast<char>('A' + (i - 2));
        const SDL_Rect pill{kLetterBarX + i * kLetterCellW, kLetterBarY, kLetterCellW - 4, kLetterBarH};
        const bool isActive = (active == value);
        fillRect(renderer, pill, isActive ? kRailActive : SDL_Color{34, 24, 60, 220});
        drawBorder(renderer, pill, isActive ? kAccentBorder : SDL_Color{82, 58, 134, 155}, 1);
        const std::string label = (i == 0) ? "*" : std::string(1, value);
        drawText(renderer, pill.x + (pill.w - textWidth(label)) / 2, pill.y + 3, label, kWhite);
    }
}

void drawTileCover(const FrameContext& frame, const Game& game, const SDL_Rect& coverRect) {
    SDL_Renderer* renderer = frame.renderer;
    fillRect(renderer, coverRect, SDL_Color{30, 22, 52, 255});
    if (!game.coverUrl.empty()) {
        if (SDL_Texture* tex = frame.state.covers.textureFor(game.coverUrl)) {
            int texW = 0;
            int texH = 0;
            SDL_QueryTexture(tex, nullptr, nullptr, &texW, &texH);
            const SDL_Rect dst = fitAspect(texW, texH, coverRect);
            SDL_RenderCopy(renderer, tex, nullptr, &dst);
            return;
        }
        if (!frame.state.covers.failed(game.coverUrl)) {
            frame.state.covers.request(game.coverUrl, game.title, frame.config);
        }
    }
    const std::string fallback = fitText(game.title, coverRect.w - 20);
    drawText(renderer, coverRect.x + 10, coverRect.y + coverRect.h / 2 - 10, fallback, kHintColor);
}

void drawStatusPill(SDL_Renderer* renderer, const SDL_Rect& coverRect, const std::optional<QueueState>& state) {
    if (!state) {
        return;
    }
    const char* label = (*state == QueueState::Completed) ? "INSTALLED"
                      : (*state == QueueState::Downloading) ? "GETTING"
                      : (*state == QueueState::Pending) ? "QUEUED"
                      : (*state == QueueState::Resumable) ? "RESUME"
                      : (*state == QueueState::Failed) ? "FAILED"
                      : "";
    if (!label[0]) {
        return;
    }
    const int pillW = (*state == QueueState::Completed) ? 104 : 86;
    const SDL_Rect pill{coverRect.x + coverRect.w - pillW - 6, coverRect.y + 6, pillW, 22};
    fillRect(renderer, pill, badgeColor(*state));
    drawText(renderer, pill.x + 8, pill.y + 2, label, SDL_Color{12, 16, 20, 255});
}

std::string romListHeader(const ScreenSnapshot& snap, int selectedPlatform) {
    std::string platformName = snap.currentPlatformName;
    if (platformName.empty() && !snap.platforms.empty()) {
        platformName = snap.platforms[static_cast<size_t>(selectedPlatform)].name;
    }
    const std::string platformLabel = platformName.empty() ? std::string() : fitText(platformName, 220);
    std::string header = platformLabel.empty() ? "LIBRARY" : platformLabel;
    header += "  (" + std::to_string(snap.romsCount) + ")";
    if (snap.romLetterFilter != 0) {
        header += std::string("  [") + snap.romLetterFilter + "]";
    }
    header += "  Filter:" + std::string(romFilterLabel(snap.romFilter));
    header += "  Sort:" + std::string(romSortLabel(snap.romSort));
    if (!snap.romSearchQuery.empty()) {
        header += "  Search:" + fitText(snap.romSearchQuery, 140);
    }
    return header;
}

void logFirstRowsAfterNavigation(const ScreenSnapshot& snap, int selected, RenderState& state) {
    if (state.romListTraceFrames <= 0) {
        return;
    }
    logDebug("Render ROMS grid: count=" + std::to_string(snap.romsCount) +
                 " showing=" + std::to_string(snap.romsVisible.size()) + " start=" + std::to_string(snap.romsStart) +
                 " sel=" + std::to_string(selected),
             "UI");
    if (!snap.romsVisible.empty()) {
        logDebug(" ROM[v0]=" + util::ellipsize(snap.romsVisible[0].title, 60), "UI");
    }
    state.romListTraceFrames--;
}

} // namespace

void drawRomListView(const FrameContext& frame, ViewChrome& chrome) {
    const ScreenSnapshot& snap = frame.snap;
    SDL_Renderer* renderer = frame.renderer;
    CompletedOnDiskCache& completed = frame.state.completedOnDisk;
    if (completed.romsRevision != snap.romsRevision) {
        completed.byKey.clear();
        completed.romsRevision = snap.romsRevision;
    }
    const int selectedPlatform = clampSelection(snap.selectedPlatformIndex, snap.platforms.size());
    const int selected = clampSelection(snap.selectedRomIndex, snap.romsCount);
    const size_t count = snap.romsVisible.size();

    chrome.header = romListHeader(snap, selectedPlatform);
    chrome.controls = "A/Tap=details B=back Y=queue Minus=search L/R=filter/sort";
    logFirstRowsAfterNavigation(snap, selected, frame.state);

    drawPlatformRail(frame, selectedPlatform);
    drawLetterStrip(frame);

    if (snap.romsCount == 0) {
        drawText(renderer, kGridX + 20, kGridY + 40,
                 snap.netBusy ? "Loading ROM library..." : "No ROMs match this filter.", kWhite);
        chrome.footerStatus = "empty";
        return;
    }

    std::optional<QueueState> selectedState;
    if (count > 0) {
        const size_t selectedIdx = static_cast<size_t>(selected);
        const bool onScreen = selectedIdx >= snap.romsStart && selectedIdx < snap.romsStart + count;
        selectedState = displayedState(snap.romsVisible[onScreen ? selectedIdx - snap.romsStart : 0], frame);
    }
    chrome.footerStatus = stateLabel(selectedState);

    for (size_t i = 0; i < count; ++i) {
        const Game& game = snap.romsVisible[i];
        const int col = static_cast<int>(i % kGridCols);
        const int row = static_cast<int>(i / kGridCols);
        const bool isSelected = static_cast<int>(snap.romsStart + i) == selected;

        const int expand = isSelected ? 4 : 0;
        const SDL_Rect tile{
            kGridX + col * (kTileW + kGridGapX) - expand,
            kGridY + row * (kTileH + kGridGapY) - expand,
            kTileW + expand * 2,
            kTileH + expand * 2,
        };
        const SDL_Rect coverRect{tile.x + 6, tile.y + 6, tile.w - 12, kTileCoverH};

        fillRect(renderer, tile, isSelected ? SDL_Color{68, 40, 122, 255} : SDL_Color{28, 20, 50, 230});
        drawTileCover(frame, game, coverRect);
        if (isGamePinned(game.id, frame.config)) {
            const IconEntry& pin = loadPinIcon(renderer, frame.config);
            if (pin.texture) {
                const SDL_Rect pinBox{coverRect.x + coverRect.w - 32, coverRect.y + 6, 26, 26};
                const SDL_Rect dst = fitAspect(pin.w, pin.h, pinBox);
                SDL_RenderCopy(renderer, pin.texture, nullptr, &dst);
            } else {
                const SDL_Rect pinPill{coverRect.x + coverRect.w - 84, coverRect.y + 6, 78, 22};
                fillRect(renderer, pinPill, SDL_Color{245, 200, 76, 255});
                drawText(renderer, pinPill.x + 8, pinPill.y + 2, "PINNED", SDL_Color{18, 14, 10, 255});
            }
        }
        drawStatusPill(renderer, coverRect, displayedState(game, frame));
        drawText(renderer, tile.x + 8, coverRect.y + coverRect.h + 4, fitText(game.title, tile.w - 16), kWhite);

        if (isSelected) {
            drawBorder(renderer, tile, kAccentBorder, 3);
        } else {
            drawBorder(renderer, tile, SDL_Color{78, 54, 128, 155}, 1);
        }
    }

    if (const std::string notice = getPinNotice(); !notice.empty()) {
        const int toastW = textWidth(notice) + 36;
        const SDL_Rect toast{(kScreenWidth - toastW) / 2, kScreenHeight - kFooterHeight - 52, toastW, 36};
        fillRect(renderer, toast, SDL_Color{28, 20, 48, 245});
        drawBorder(renderer, toast, SDL_Color{245, 200, 76, 255}, 2);
        drawText(renderer, toast.x + 18, toast.y + 8, notice, SDL_Color{245, 200, 76, 255});
    }
}

} // namespace romm::ui
