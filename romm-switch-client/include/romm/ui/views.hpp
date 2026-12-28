#pragma once

// Shared pieces for the per-view drawers in source/ui/*_view.cpp. Only the renderer uses this
// header; the rest of the app talks to ui/render.hpp.

#include "romm/account_model.hpp"
#include "romm/config.hpp"
#include "romm/download_manager.hpp"
#include "romm/errors.hpp"
#include "romm/status.hpp"
#include "romm/ui/font.hpp"
#include "romm/ui/render.hpp"

#include <SDL2/SDL.h>
#include <optional>
#include <string>
#include <vector>

namespace romm::ui {

constexpr int kHeaderHeight = 52;
constexpr int kFooterHeight = 48;
constexpr int kTextMargin = 32;      // left edge of header and footer text
constexpr int kBarTextY = 14;        // header text baseline offset inside the header bar
constexpr int kFooterTextInset = 36; // footer text sits this far above the bottom edge
constexpr size_t kMaxListRows = 18;  // rows of the queue list that fit between the bars
constexpr size_t kGridCols = 4;
constexpr size_t kGridRows = 3;
constexpr size_t kMaxGridItems = kGridCols * kGridRows;

// Shared ROM grid & letter-bar geometry (used by both drawing and touch hit-testing).
constexpr int kRailX = 16;
constexpr int kRailY = kHeaderHeight + 12;
constexpr int kRailW = 190;
constexpr int kRailH = kScreenHeight - kHeaderHeight - kFooterHeight - 24;
constexpr int kGridX = kRailX + kRailW + 20;
constexpr int kLetterBarX = kGridX;
constexpr int kLetterBarY = kHeaderHeight + 8;
constexpr int kLetterBarH = 28;
constexpr int kLetterCount = 28; // '*' (All), '#', 'A'..'Z'
constexpr int kLetterCellW = 36;
constexpr int kGridY = kLetterBarY + kLetterBarH + 10;
constexpr int kGridGapX = 18;
constexpr int kGridGapY = 10;
constexpr int kTileW = 244;
constexpr int kTileH = 180;

constexpr SDL_Color kWhite{255, 255, 255, 255};
constexpr SDL_Color kHintColor{200, 220, 255, 255};
constexpr SDL_Color kErrorColor{255, 80, 80, 255};
constexpr SDL_Color kFailureColor{255, 160, 160, 255};

// The Status and download fields one frame needs, copied once per frame (the downloads under their
// manager's lock) so drawing works from one consistent copy.
// Long lists are copied only for the rows on screen.
struct ScreenSnapshot {
    Status::View view{Status::View::PLATFORMS};
    std::vector<Platform> platforms;
    std::vector<Game> romsVisible;
    size_t romsStart{0};
    size_t romsCount{0};
    uint64_t romsRevision{0};
    std::vector<QueueItem> queueVisible;
    size_t queueStart{0};
    size_t queueCount{0};
    uint64_t queueTotalBytes{0};
    uint64_t historyCount{0};
    int selectedPlatformIndex{0};
    int selectedRomIndex{0};
    int selectedQueueIndex{0};
    std::string currentPlatformName;
    std::string romSearchQuery;
    RomFilter romFilter{RomFilter::All};
    RomSort romSort{RomSort::TitleAsc};
    char romLetterFilter{0};
    bool appletMode{false};
    DownloadProgress download;
    uint64_t failedHistoryCount{0};
    std::vector<QueueItem> recentFailed;
    bool netBusy{false};
    uint32_t netBusySinceMs{0};
    std::string lastError;
    ErrorInfo lastErrorInfo{};
    bool queueReorderActive{false};
    bool burnInMode{false};
    bool diagnosticsServerReachableKnown{false};
    bool diagnosticsServerReachable{false};
    bool diagnosticsProbeInFlight{false};
    std::string diagnosticsLastProbeDetail;
    bool updateCheckInFlight{false};
    bool updateChecked{false};
    bool updateAvailable{false};
    std::string updateLatestTag;
    std::string updateLatestName;
    std::string updateLatestPublishedAt;
    std::string updateAssetName;
    uint64_t updateAssetSizeBytes{0};
    bool updateDownloadInFlight{false};
    bool updateDownloaded{false};
    std::string updateStagedPath;
    std::string updateStatus;
    std::string updateError;
};

// Text for the header bar, footer hints and the ROM list's "Status:" field, filled in by a view.
struct ViewChrome {
    std::string header;
    std::string controls;
    std::optional<std::string> footerStatus;
};

struct FrameContext {
    SDL_Renderer* renderer;
    const ScreenSnapshot& snap;
    const Config& config;
    const AccountSnapshot& account;
    RenderState& state;
};

void fillRect(SDL_Renderer* renderer, const SDL_Rect& rect, SDL_Color color);

// Draw the translucent panel the info views (diagnostics, updater, error) put their text on.
SDL_Rect drawInfoPanel(SDL_Renderer* renderer, SDL_Color fill);

// Clamp a selection index into [0, count - 1] (0 when the list is empty).
int clampSelection(int index, size_t count);

// One drawer per view. Each draws the view body and fills in its header and footer text.
void drawPlatformsView(const FrameContext& frame, ViewChrome& chrome);

// Home Menu pinned favorites & touch hit-testing helpers
void togglePinGame(const Game& game, const Config& config);
bool isGamePinned(const std::string& gameId, const Config& config);
std::string getPinNotice(); // non-empty while a toast message is active
const std::vector<Game>& getPinnedGames(const Config& config);
void toggleBgmMute();

// Offline-first platform sync verification state
enum class SyncVerifyState { Idle, Checking, InSync, NewGames, Offline };
void requestPlatformSyncCheck();
void requestPlatformSyncApply();
bool consumePlatformSyncCheckRequest();
bool consumePlatformSyncApplyRequest();
void setPlatformSyncState(const std::string& pid, SyncVerifyState state, int newCount = 0);
SyncVerifyState getPlatformSyncState(const std::string& pid, int& outNewCount);
int hitTestPlatformCard(int x, int y, size_t total, int selected);
int hitTestPinnedTile(int x, int y, const Config& config);
int hitTestHomePill(int x, int y);

// Detail view ROM delete helpers (two-step confirm)
void clearDetailDeleteConfirm();
bool hitTestDetailPrimaryButton(int x, int y);
bool hitTestDetailPinButton(int x, int y);
bool hitTestDetailDeleteButton(int x, int y);
void triggerDetailDelete(const Game& game, const Config& config);

// Home Menu 2D focus navigation (Systems row <-> Pinned Favorites strip)
bool isHomeFocusOnFavorites();
void setHomeFocusOnFavorites(bool onFavorites);
int getHomeSelectedPin();
void setHomeSelectedPin(int idx);
void moveHomeHorizontal(int delta, size_t platformCount, const Config& config);
void drawRomListView(const FrameContext& frame, ViewChrome& chrome);
void drawDetailView(const FrameContext& frame, ViewChrome& chrome);
void drawQueueView(const FrameContext& frame, ViewChrome& chrome);
void drawDownloadingView(const FrameContext& frame, ViewChrome& chrome);
void drawDiagnosticsView(const FrameContext& frame, ViewChrome& chrome);
void drawUpdaterView(const FrameContext& frame, ViewChrome& chrome);
void drawErrorView(const FrameContext& frame, ViewChrome& chrome);
void drawAccountView(const FrameContext& frame, ViewChrome& chrome);

// Burn-in mode replaces the whole DOWNLOADING screen with a box bouncing on black.
void drawBurnInScreen(const FrameContext& frame);

} // namespace romm::ui
