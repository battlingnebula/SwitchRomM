#include "romm/filesystem.hpp"
#include "romm/json.hpp"
#include "romm/logger.hpp"
#include "romm/ui/font.hpp"
#include "romm/ui/views.hpp"
#include "romm/util.hpp"
#include "stb_image.h"

#include <SDL2/SDL_mixer.h>

#include <algorithm>
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace romm::ui {

namespace {

// RomM Purple palette
constexpr SDL_Color kCardBg{30, 20, 54, 235};
constexpr SDL_Color kCardSelectedBg{66, 38, 122, 255};
constexpr SDL_Color kCardBorder{84, 58, 138, 165};
constexpr SDL_Color kAccentBorder{194, 136, 255, 255};
constexpr SDL_Color kPillBg{42, 28, 72, 220};
constexpr SDL_Color kInstalledGreen{46, 204, 113, 255};
constexpr SDL_Color kPinGold{245, 200, 76, 255};

constexpr size_t kMaxPinned = 5;

// Shared layout constants for drawing & touch hit-testing
constexpr int kCardW = 248;
constexpr int kCardH = 216;
constexpr int kCardGap = 24;
constexpr int kMaxCards = 4;
constexpr int kCardRowY = kHeaderHeight + 92;

constexpr int kMiniW = 216;
constexpr int kMiniH = 148;
constexpr int kMiniGap = 18;
constexpr int kStripStartX = 64;
constexpr int kStripY = kCardRowY + kCardH + 34;

constexpr int kPillY = kScreenHeight - kFooterHeight - 54;
constexpr int kPillW = 148;
constexpr int kPillGap = 14;
constexpr int kPillCount = 5; // Queue, Account, Diag, Updater, BGM

struct IconEntry {
    SDL_Texture* texture{nullptr};
    int w{0};
    int h{0};
    bool tried{false};
};

std::unordered_map<std::string, IconEntry> gHomeIcons;
SDL_Renderer* gHomeIconRenderer = nullptr;

std::vector<Game> gPinnedGames;
std::string gPinnedDir;
bool gPinnedLoaded = false;
bool gBgmMuted = false;
bool gHomeFocusFavorites = false;
int gHomeSelectedPin = 0;
std::string gPinNotice;
Uint32 gPinNoticeUntilMs = 0;

void setPinNotice(const std::string& msg, Uint32 durationMs = 2600) {
    gPinNotice = msg;
    gPinNoticeUntilMs = SDL_GetTicks() + durationMs;
}

std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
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

std::string pinnedPath(const Config& config) {
    return config.downloadDir + "/pinned.json";
}

void savePinned(const Config& config) {
    if (config.downloadDir.empty()) {
        return;
    }
    ensureDirectory(config.downloadDir);
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < gPinnedGames.size(); ++i) {
        const Game& g = gPinnedGames[i];
        if (i) {
            oss << ",";
        }
        oss << "{\"id\":\"" << jsonEscape(g.id) << "\",\"title\":\"" << jsonEscape(g.title)
            << "\",\"platformId\":\"" << jsonEscape(g.platformId)
            << "\",\"platformSlug\":\"" << jsonEscape(g.platformSlug)
            << "\",\"fsName\":\"" << jsonEscape(g.fsName)
            << "\",\"coverUrl\":\"" << jsonEscape(g.coverUrl)
            << "\",\"sizeBytes\":" << g.sizeBytes << "}";
    }
    oss << "]";
    const std::string path = pinnedPath(config);
    const std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        return;
    }
    const std::string data = oss.str();
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (out.good()) {
        std::remove(path.c_str());
        std::rename(tmp.c_str(), path.c_str());
    } else {
        std::remove(tmp.c_str());
    }
}

void ensurePinnedLoaded(const Config& config) {
    if (gPinnedLoaded && gPinnedDir == config.downloadDir) {
        return;
    }
    gPinnedLoaded = true;
    gPinnedDir = config.downloadDir;
    gPinnedGames.clear();
    if (config.downloadDir.empty()) {
        return;
    }
    std::ifstream in(pinnedPath(config), std::ios::binary);
    if (!in) {
        return;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    const std::string raw = oss.str();
    if (raw.empty()) {
        return;
    }
    json::Document doc;
    if (!doc.parse(raw) || !doc.root().isArray()) {
        return;
    }
    for (json::Value o : doc.root().items()) {
        if (!o.isObject() || gPinnedGames.size() >= kMaxPinned) {
            continue;
        }
        Game g;
        g.id = o["id"].text();
        g.title = o["title"].stringOr();
        g.platformId = o["platformId"].text();
        g.platformSlug = o["platformSlug"].stringOr();
        g.fsName = o["fsName"].stringOr();
        g.coverUrl = o["coverUrl"].stringOr();
        g.sizeBytes = o["sizeBytes"].unsignedOr0();
        if (!g.id.empty()) {
            gPinnedGames.push_back(std::move(g));
        }
    }
}

void drawBorder(SDL_Renderer* renderer, const SDL_Rect& rect, SDL_Color color, int thickness) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    for (int t = 0; t < thickness; ++t) {
        SDL_Rect r{rect.x - t, rect.y - t, rect.w + t * 2, rect.h + t * 2};
        SDL_RenderDrawRect(renderer, &r);
    }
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

std::string shortSystemName(const Platform& p) {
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

const IconEntry& loadHomeIcon(SDL_Renderer* renderer, const Config& config, const Platform& p) {
    if (renderer != gHomeIconRenderer) {
        for (auto& kv : gHomeIcons) {
            if (kv.second.texture) {
                SDL_DestroyTexture(kv.second.texture);
            }
        }
        gHomeIcons.clear();
        gHomeIconRenderer = renderer;
    }
    const std::string slug = util::toLowerAscii(p.slug);
    auto& entry = gHomeIcons[slug];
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
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) {
        return entry;
    }
    int w = 0;
    int h = 0;
    int ch = 0;
    unsigned char* pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &ch, 4);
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

struct RomCountCacheEntry {
    uintmax_t fileSize{0};
    size_t count{0};
};
std::unordered_map<std::string, RomCountCacheEntry> gRomCountCache;

size_t effectivePlatformRomCount(const Config& config, const Platform& plat) {
    if (plat.id.empty() || config.downloadDir.empty()) {
        return plat.romCount;
    }
    const std::string path =
        config.downloadDir + "/library_cache/platform_" + safePathComponent(plat.id) + ".json";
    std::error_code ec;
    const uintmax_t fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize == 0) {
        return plat.romCount;
    }
    auto& entry = gRomCountCache[plat.id];
    if (entry.fileSize == fsize && entry.count > 0) {
        return entry.count;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return plat.romCount;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    json::Document doc;
    if (!doc.parse(oss.str()) || !doc.root().isObject()) {
        return plat.romCount;
    }
    const json::Value list = doc.root()["games"];
    if (!list.isArray()) {
        return plat.romCount;
    }
    size_t count = 0;
    for (json::Value item : list.items()) {
        (void)item;
        ++count;
    }
    entry.fileSize = fsize;
    entry.count = count;
    return count;
}

void drawQuickPill(SDL_Renderer* renderer, int x, int y, int w, const std::string& label, bool highlight = false) {
    const SDL_Rect r{x, y, w, 34};
    fillRect(renderer, r, highlight ? kCardSelectedBg : kPillBg);
    drawBorder(renderer, r, highlight ? kAccentBorder : kCardBorder, 1);
    drawText(renderer, r.x + (r.w - textWidth(label)) / 2, r.y + 7, label, highlight ? kWhite : kHintColor);
}

int cardRowStartX(size_t total, size_t& outVisibleCount, size_t& outStartIdx, int selected) {
    outVisibleCount = std::min(total, static_cast<size_t>(kMaxCards));
    outStartIdx = 0;
    if (total > outVisibleCount && static_cast<size_t>(selected) >= outVisibleCount) {
        outStartIdx = static_cast<size_t>(selected) - outVisibleCount + 1;
    }
    const int rowTotalW = static_cast<int>(outVisibleCount) * kCardW +
                          (outVisibleCount > 0 ? static_cast<int>(outVisibleCount - 1) * kCardGap : 0);
    return (kScreenWidth - rowTotalW) / 2;
}

} // namespace

void togglePinGame(const Game& game, const Config& config) {
    if (game.id.empty()) {
        return;
    }
    ensurePinnedLoaded(config);
    auto it = std::find_if(gPinnedGames.begin(), gPinnedGames.end(),
                           [&](const Game& g) { return g.id == game.id; });
    if (it != gPinnedGames.end()) {
        gPinnedGames.erase(it);
        if (gPinnedGames.empty()) {
            gHomeFocusFavorites = false;
            gHomeSelectedPin = 0;
        } else if (gHomeSelectedPin >= static_cast<int>(gPinnedGames.size())) {
            gHomeSelectedPin = static_cast<int>(gPinnedGames.size()) - 1;
        }
        savePinned(config);
        setPinNotice("Unpinned (" + std::to_string(gPinnedGames.size()) + "/5 used)");
        logLine("Unpinned favorite: " + game.title);
        return;
    }
    if (gPinnedGames.size() >= kMaxPinned) {
        setPinNotice("5/5 pins used — free a pin first");
        logLine("Pin rejected (5/5 full): " + game.title);
        return;
    }
    gPinnedGames.insert(gPinnedGames.begin(), game);
    savePinned(config);
    setPinNotice("Pinned (" + std::to_string(gPinnedGames.size()) + "/5 used)");
    logLine("Pinned favorite: " + game.title);
}

bool isGamePinned(const std::string& gameId, const Config& config) {
    if (gameId.empty()) {
        return false;
    }
    ensurePinnedLoaded(config);
    return std::any_of(gPinnedGames.begin(), gPinnedGames.end(),
                       [&](const Game& g) { return g.id == gameId; });
}

std::string getPinNotice() {
    if (gPinNotice.empty() || SDL_GetTicks() >= gPinNoticeUntilMs) {
        gPinNotice.clear();
        return {};
    }
    return gPinNotice;
}

const std::vector<Game>& getPinnedGames(const Config& config) {
    ensurePinnedLoaded(config);
    return gPinnedGames;
}

void toggleBgmMute() {
    gBgmMuted = !gBgmMuted;
    Mix_VolumeMusic(gBgmMuted ? 0 : 88);
    logLine(std::string("BGM ") + (gBgmMuted ? "muted" : "unmuted"));
}

int hitTestPlatformCard(int x, int y, size_t total, int selected) {
    size_t visibleCount = 0;
    size_t startIdx = 0;
    const int startX = cardRowStartX(total, visibleCount, startIdx, selected);
    for (size_t i = 0; i < visibleCount; ++i) {
        const int cx = startX + static_cast<int>(i) * (kCardW + kCardGap);
        if (x >= cx && x <= cx + kCardW && y >= kCardRowY && y <= kCardRowY + kCardH) {
            return static_cast<int>(startIdx + i);
        }
    }
    return -1;
}

int hitTestPinnedTile(int x, int y, const Config& config) {
    ensurePinnedLoaded(config);
    int mx = kStripStartX;
    for (size_t i = 0; i < gPinnedGames.size(); ++i) {
        if (x >= mx && x <= mx + kMiniW && y >= kStripY + 28 && y <= kStripY + 28 + kMiniH) {
            return static_cast<int>(i);
        }
        mx += kMiniW + kMiniGap;
    }
    return -1;
}

bool isHomeFocusOnFavorites() {
    return gHomeFocusFavorites;
}

void setHomeFocusOnFavorites(bool onFavorites) {
    gHomeFocusFavorites = onFavorites;
}

int getHomeSelectedPin() {
    return gHomeSelectedPin;
}

void setHomeSelectedPin(int idx) {
    gHomeSelectedPin = idx;
}

void moveHomeHorizontal(int delta, size_t platformCount, const Config& config) {
    (void)platformCount;
    ensurePinnedLoaded(config);
    if (gHomeFocusFavorites && !gPinnedGames.empty()) {
        const int n = static_cast<int>(gPinnedGames.size());
        gHomeSelectedPin = (gHomeSelectedPin + delta) % n;
        if (gHomeSelectedPin < 0) {
            gHomeSelectedPin += n;
        }
    }
}

int hitTestHomePill(int x, int y) {
    const int pillsTotalW = kPillCount * kPillW + (kPillCount - 1) * kPillGap;
    int px = (kScreenWidth - pillsTotalW) / 2;
    for (int i = 0; i < kPillCount; ++i) {
        if (x >= px && x <= px + kPillW && y >= kPillY && y <= kPillY + 34) {
            return i;
        }
        px += kPillW + kPillGap;
    }
    return -1;
}

void drawPlatformsView(const FrameContext& frame, ViewChrome& chrome) {
    const ScreenSnapshot& snap = frame.snap;
    SDL_Renderer* renderer = frame.renderer;
    const int selected = clampSelection(snap.selectedPlatformIndex, snap.platforms.size());

    chrome.header = "SwitchRomM  (" + std::to_string(snap.platforms.size()) + " systems)";
    chrome.controls = "Left/Right=move  Down=favorites  A/Tap=open/play  R3=unpin  +=exit";

    if (snap.appletMode) {
        constexpr SDL_Color kNoticeColor{255, 215, 110, 255};
        const std::string warn = "Applet mode (limited RAM) — hold R + game for full mode";
        drawText(renderer, (kScreenWidth - textWidth(warn)) / 2, kHeaderHeight + 10, warn, kNoticeColor);
    }

    // 1. Floating title for selected console
    if (!snap.platforms.empty()) {
        const Platform& activePlat = snap.platforms[static_cast<size_t>(selected)];
        const std::string title = fitText(activePlat.name, 760);
        drawText(renderer, (kScreenWidth - textWidth(title)) / 2, kHeaderHeight + 44, title, kWhite);
    } else {
        const std::string msg = snap.netBusy ? "Connecting to RomM..." : "No platforms found.";
        drawText(renderer, (kScreenWidth - textWidth(msg)) / 2, kCardRowY + 80, msg, kHintColor);
    }

    // 2. Horizontal row of big platform cards (tappable)
    size_t visibleCount = 0;
    size_t startIdx = 0;
    const int startX = cardRowStartX(snap.platforms.size(), visibleCount, startIdx, selected);

    for (size_t i = 0; i < visibleCount; ++i) {
        const size_t platIdx = startIdx + i;
        const Platform& plat = snap.platforms[platIdx];
        const bool isSelected = (!gHomeFocusFavorites && static_cast<int>(platIdx) == selected);
        const int pop = isSelected ? 8 : 0;

        const SDL_Rect card{
            startX + static_cast<int>(i) * (kCardW + kCardGap) - pop,
            kCardRowY - pop,
            kCardW + pop * 2,
            kCardH + pop * 2,
        };
        fillRect(renderer, card, isSelected ? kCardSelectedBg : kCardBg);

        const SDL_Rect iconArea{card.x + 36, card.y + 22, card.w - 72, card.h - 86};
        const IconEntry& icon = loadHomeIcon(renderer, frame.config, plat);
        if (icon.texture) {
            const SDL_Rect dst = fitAspect(icon.w, icon.h, iconArea);
            SDL_RenderCopy(renderer, icon.texture, nullptr, &dst);
        } else {
            const std::string fallback = shortSystemName(plat);
            fillRect(renderer, iconArea, SDL_Color{22, 14, 42, 220});
            drawText(renderer, iconArea.x + (iconArea.w - textWidth(fallback)) / 2,
                     iconArea.y + iconArea.h / 2 - 12, fallback, kHintColor);
        }

        const std::string label = shortSystemName(plat);
        drawText(renderer, card.x + (card.w - textWidth(label)) / 2, card.y + card.h - 54, label, kWhite);
        const size_t shownCount = effectivePlatformRomCount(frame.config, plat);
        if (shownCount > 0) {
            const std::string countStr = std::to_string(shownCount) + " games";
            drawText(renderer, card.x + (card.w - textWidth(countStr)) / 2, card.y + card.h - 28, countStr,
                     kHintColor);
        }

        if (isSelected) {
            drawBorder(renderer, card, kAccentBorder, 4);
        } else {
            drawBorder(renderer, card, kCardBorder, 1);
        }
    }

    // 3. Pinned Favorites strip (up to 5)
    ensurePinnedLoaded(frame.config);
    drawText(renderer, kStripStartX, kStripY, "PINNED FAVORITES (TAP TO PLAY)", kPinGold);

    if (gPinnedGames.empty()) {
        const SDL_Rect emptyBox{kStripStartX, kStripY + 30, kScreenWidth - 128, 132};
        fillRect(renderer, emptyBox, SDL_Color{22, 16, 40, 200});
        drawBorder(renderer, emptyBox, kCardBorder, 1);
        const std::string hint = "Select any game in a console grid and press R3 to pin it here (up to 5).";
        drawText(renderer, emptyBox.x + (emptyBox.w - textWidth(hint)) / 2, emptyBox.y + 54, hint, kHintColor);
    } else {
        int mx = kStripStartX;
        for (size_t i = 0; i < gPinnedGames.size(); ++i) {
            const Game& g = gPinnedGames[i];
            const SDL_Rect tile{mx, kStripY + 28, kMiniW, kMiniH};
            const SDL_Rect cover{tile.x + 6, tile.y + 6, tile.w - 12, kMiniH - 36};
            fillRect(renderer, tile, kCardBg);
            fillRect(renderer, cover, SDL_Color{20, 14, 38, 255});

            if (!g.coverUrl.empty()) {
                if (SDL_Texture* tex = frame.state.covers.textureFor(g.coverUrl)) {
                    int tw = 0;
                    int th = 0;
                    SDL_QueryTexture(tex, nullptr, nullptr, &tw, &th);
                    const SDL_Rect dst = fitAspect(tw, th, cover);
                    SDL_RenderCopy(renderer, tex, nullptr, &dst);
                } else if (!frame.state.covers.failed(g.coverUrl)) {
                    frame.state.covers.request(g.coverUrl, g.title, frame.config);
                }
            }

            const bool installed = isGameCompletedOnDisk(g, frame.config);
            fillRect(renderer, SDL_Rect{cover.x + cover.w - 16, cover.y + 6, 10, 10},
                     installed ? kInstalledGreen : kPinGold);
            drawText(renderer, tile.x + 8, cover.y + cover.h + 4, fitText(g.title, tile.w - 16), kWhite);
            const bool pinSelected = (gHomeFocusFavorites && static_cast<int>(i) == gHomeSelectedPin);
            drawBorder(renderer, tile, pinSelected ? kPinGold : kCardBorder, pinSelected ? 3 : 1);
            mx += kMiniW + kMiniGap;
        }
    }

    // 4. Quick-action pill bar (tappable)
    const int pillsTotalW = kPillCount * kPillW + (kPillCount - 1) * kPillGap;
    int px = (kScreenWidth - pillsTotalW) / 2;
    drawQuickPill(renderer, px, kPillY, kPillW, "Y: Queue");
    px += kPillW + kPillGap;
    drawQuickPill(renderer, px, kPillY, kPillW, "-: Account");
    px += kPillW + kPillGap;
    drawQuickPill(renderer, px, kPillY, kPillW, "R: Diag");
    px += kPillW + kPillGap;
    drawQuickPill(renderer, px, kPillY, kPillW, "L: Update");
    px += kPillW + kPillGap;
    drawQuickPill(renderer, px, kPillY, kPillW, gBgmMuted ? "BGM: Off" : "BGM: On", !gBgmMuted);

    if (const std::string notice = getPinNotice(); !notice.empty()) {
        const int toastW = textWidth(notice) + 36;
        const SDL_Rect toast{(kScreenWidth - toastW) / 2, kScreenHeight - kFooterHeight - 98, toastW, 34};
        fillRect(renderer, toast, SDL_Color{28, 20, 48, 245});
        drawBorder(renderer, toast, kPinGold, 2);
        drawText(renderer, toast.x + 18, toast.y + 7, notice, kPinGold);
    }
}

} // namespace romm::ui
