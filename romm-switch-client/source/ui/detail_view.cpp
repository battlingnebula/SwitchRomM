#include "romm/filesystem.hpp"
#include "romm/logger.hpp"
#include "romm/text.hpp"
#include "romm/ui/font.hpp"
#include "romm/ui/views.hpp"

#include <filesystem>
#include <string>

namespace romm::ui {

namespace {

constexpr SDL_Color kCoverPlaceholder{90, 125, 180, 255};
constexpr SDL_Color kDeleteBg{132, 38, 48, 255};
constexpr SDL_Color kDeleteBorder{230, 108, 118, 255};
constexpr SDL_Color kConfirmBg{196, 56, 36, 255};
constexpr SDL_Color kConfirmBorder{255, 200, 110, 255};

constexpr SDL_Rect kDeleteBtnRect{970, 294, 224, 42};
constexpr Uint32 kConfirmTimeoutMs = 4000;
constexpr Uint32 kToastDurationMs = 2600;

std::string gConfirmGameId;
Uint32 gConfirmUntilMs = 0;
std::string gDeleteNotice;
Uint32 gDeleteNoticeUntilMs = 0;

void drawOutline(SDL_Renderer* renderer, const SDL_Rect& rect, SDL_Color color, int thickness = 2) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    for (int t = 0; t < thickness; ++t) {
        SDL_Rect r{rect.x - t, rect.y - t, rect.w + t * 2, rect.h + t * 2};
        SDL_RenderDrawRect(renderer, &r);
    }
}

void drawCoverPlaceholder(SDL_Renderer* renderer, const SDL_Rect& cover, const char* message) {
    fillRect(renderer, cover, kCoverPlaceholder);
    drawText(renderer, cover.x + 12, cover.y + cover.h / 2 - 8, message, kWhite);
}

// Box art if it is loaded; otherwise a placeholder, and the cover is requested in the background.
void drawCover(const FrameContext& frame, const Game& game, const SDL_Rect& cover) {
    if (game.coverUrl.empty()) {
        drawCoverPlaceholder(frame.renderer, cover, "No cover URL");
    } else if (SDL_Texture* texture = frame.state.covers.textureFor(game.coverUrl)) {
        SDL_RenderCopy(frame.renderer, texture, nullptr, &cover);
    } else if (frame.state.covers.failed(game.coverUrl)) {
        drawCoverPlaceholder(frame.renderer, cover, "No cover");
    } else {
        drawCoverPlaceholder(frame.renderer, cover, "Loading cover...");
        frame.state.covers.request(game.coverUrl, game.title, frame.config);
    }
    const SDL_Rect outline{cover.x - 2, cover.y - 2, cover.w + 4, cover.h + 4};
    SDL_SetRenderDrawColor(frame.renderer, 255, 255, 255, 255);
    SDL_RenderDrawRect(frame.renderer, &outline);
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

} // namespace

void clearDetailDeleteConfirm() {
    gConfirmGameId.clear();
    gConfirmUntilMs = 0;
}

bool hitTestDetailDeleteButton(int x, int y) {
    return x >= kDeleteBtnRect.x && x <= kDeleteBtnRect.x + kDeleteBtnRect.w &&
           y >= kDeleteBtnRect.y && y <= kDeleteBtnRect.y + kDeleteBtnRect.h;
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
    chrome.header = "DETAIL";
    chrome.controls = "X=install -=queue Y=view queue B=back Plus=exit";
    if (frame.snap.romsVisible.empty()) {
        drawText(renderer, 80, 120, "No ROM selected.", kWhite);
        return;
    }

    const Game& game = frame.snap.romsVisible[0];
    const bool installed = !findInstalledRomPath(game, frame.config).empty();
    chrome.header = "DETAIL [" + fitText(game.title, 760) + "]";
    chrome.controls = installed ? "A=play X=install L=delete -=queue Y=view queue B=back Plus=exit"
                                : "X=install -=queue Y=view queue B=back Plus=exit";

    const SDL_Rect cover{70, 110, 240, 240};
    drawCover(frame, game, cover);

    const SDL_Rect info{330, 110, 880, 240};
    fillRect(renderer, info, SDL_Color{32, 64, 130, 220});
    drawText(renderer, cover.x + 12, cover.y + cover.h + 16,
             fitText(game.title, kScreenWidth - cover.x - 12 - kTextMargin * 2), kWhite);

    const int textX = info.x + 16;
    constexpr int kLineHeight = 34;
    int y = info.y + 16;
    // "Label=value", with the value cut to what is left of the panel's width.
    auto field = [&](const std::string& label, const std::string& value) {
        drawText(renderer, textX, y, label + fitText(value, info.w - 32 - textWidth(label)), kWhite);
        y += kLineHeight;
    };
    field("Platform=", game.platformSlug.empty() ? game.platformId : game.platformSlug);
    field("Size=", humanSize(game.sizeBytes));
    field("ID=", game.id);
    field("FsName=", game.fsName);
    field("Status=", installed ? "Installed" : "Not installed");
    drawText(renderer, textX, y, "Queue size=" + std::to_string(frame.snap.queueCount), kWhite);

    if (installed) {
        const bool confirming = isConfirming(game.id);
        const std::string label = confirming ? "Confirm Delete?" : "L: Delete ROM";
        fillRect(renderer, kDeleteBtnRect, confirming ? kConfirmBg : kDeleteBg);
        drawOutline(renderer, kDeleteBtnRect, confirming ? kConfirmBorder : kDeleteBorder, 2);
        drawText(renderer, kDeleteBtnRect.x + (kDeleteBtnRect.w - textWidth(label)) / 2,
                 kDeleteBtnRect.y + 9, label, kWhite);
    }

    if (!gDeleteNotice.empty() && SDL_GetTicks() < gDeleteNoticeUntilMs) {
        const int toastW = textWidth(gDeleteNotice) + 36;
        const SDL_Rect toast{(kScreenWidth - toastW) / 2, kScreenHeight - kFooterHeight - 56, toastW, 36};
        fillRect(renderer, toast, SDL_Color{28, 20, 48, 245});
        drawOutline(renderer, toast, kConfirmBorder, 2);
        drawText(renderer, toast.x + 18, toast.y + 8, gDeleteNotice, kConfirmBorder);
    } else if (!gDeleteNotice.empty()) {
        gDeleteNotice.clear();
    }
}

} // namespace romm::ui
