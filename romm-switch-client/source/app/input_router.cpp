#include "romm/app/input_router.hpp"

#include "romm/app/account_flow.hpp"
#include "romm/app/app.hpp"
#include "romm/logger.hpp"
#include "romm/ui/cover_cache.hpp"
#include "romm/filesystem.hpp"
#include "romm/ui/views.hpp"
#include "romm/util.hpp"

#include <algorithm>

namespace romm {

namespace {

constexpr int kTraceFramesAfterNavigation = 8;
constexpr int kTraceFramesAfterOpeningUpdater = 6;

// Hold-to-scroll timing: a pause before repeating, then faster steps the longer it is held.
constexpr Uint32 kFirstRepeatAfterPressMs = 240;
constexpr Uint32 kFirstRepeatAfterHoldMs = 300;
constexpr Uint32 kSlowRepeatMs = 140;
constexpr Uint32 kMediumRepeatMs = 90;
constexpr Uint32 kFastRepeatMs = 60;
constexpr int kRepeatsBeforeMedium = 5;
constexpr int kRepeatsBeforeFast = 12;

int clampStep(int index, int delta, size_t count) {
    return std::max(0, std::min(static_cast<int>(count) - 1, index + delta));
}

void moveSelection(App& app, int delta) {
    Status& status = app.status;
    switch (status.currentView) {
        case Status::View::PLATFORMS:
            status.selectedPlatformIndex = clampStep(status.selectedPlatformIndex, delta, status.platforms.size());
            break;
        case Status::View::ROMS:
            status.selectedRomIndex =
                clampStep(status.selectedRomIndex, delta * static_cast<int>(ui::kGridCols), status.roms.size());
            break;
        case Status::View::DETAIL: // up/down on DETAIL steps through the ROM list
            ui::clearDetailDeleteConfirm();
            status.selectedRomIndex = clampStep(status.selectedRomIndex, delta, status.roms.size());
            break;
        case Status::View::QUEUE:
            moveQueueCursor(app, delta);
            break;
        default:
            break;
    }
}

void beginHeldScroll(App& app, int direction) {
    moveSelection(app, direction);
    app.heldScroll.direction = direction;
    app.heldScroll.nextRepeatMs = SDL_GetTicks() + kFirstRepeatAfterPressMs;
    app.heldScroll.repeats = 0;
}

void quit(App& app) {
    app.running = false;
    app.downloads.stop();
}

// Go back to `view`, logging where from.
void returnTo(App& app, Status::View view, const char* from) {
    app.status.currentView = view;
    app.render.traceNextFrames(kTraceFramesAfterNavigation);
    logLine(std::string("Back from ") + from + " to " + ui::viewName(view) + ".");
    app.viewChangedThisFrame = true;
}

bool onPlatformsAction(App& app, Action action) {
    Status& status = app.status;
    switch (action) {
        case Action::Select:
            openSelectedPlatform(app);
            return true;
        case Action::OpenSearch:
            if (!app.downloads.running()) {
                openAccountView(app);
            }
            return true;
        case Action::OpenDiagnostics: {
            bool probe = false;
            {
                status.prevDiagnosticsView = status.currentView;
                status.currentView = Status::View::DIAGNOSTICS;
                app.viewChangedThisFrame = true;
                probe = !status.diagnosticsProbeInFlight;
            }
            if (probe) {
                requestServerProbe(app);
            }
            return true;
        }
        case Action::OpenUpdater: {
            status.prevUpdaterView = status.currentView;
            status.currentView = Status::View::UPDATER;
        }
            logLine("Opened UPDATER view.");
            app.render.traceNextFrames(kTraceFramesAfterOpeningUpdater);
            app.viewChangedThisFrame = true;
            return true;
        case Action::Back: {
            if (status.netBusy) {
                cancelRomFetch(app); // B while a ROM list loads cancels it
                app.viewChangedThisFrame = true;
            } else {
                logLine("Back on PLATFORMS ignored.");
            }
            return true;
        }
        default:
            return false;
    }
}

bool onRomListAction(App& app, Action action) {
    Status& status = app.status;
    switch (action) {
        case Action::Left:
            status.selectedRomIndex = clampStep(status.selectedRomIndex, -1, status.roms.size());
            return true;
        case Action::Right:
            status.selectedRomIndex = clampStep(status.selectedRomIndex, 1, status.roms.size());
            return true;
        case Action::OpenUpdater: // L button inside ROM grid
            cycleRomFilter(app);
            return true;
        case Action::OpenDiagnostics: // R button inside ROM grid
            cycleRomSort(app);
            return true;
        case Action::OpenSearch:
            editRomSearch(app);
            return true;
        case Action::Select: {
            if (!status.roms.empty()) {
                status.currentView = Status::View::DETAIL;
                app.viewChangedThisFrame = true;
                logLine("Open DETAIL for idx=" + std::to_string(status.selectedRomIndex));
            }
        }
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            return true;
        case Action::Back: {
            status.currentView = Status::View::PLATFORMS;
            app.browser.remoteSearch.clear();
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            logLine("Back to PLATFORMS.");
            app.viewChangedThisFrame = true;
            return true;
        }
        default:
            return false;
    }
}

bool onDetailAction(App& app, Action action) {
    switch (action) {
        case Action::Select:
            launchSelectedRom(app);
            return true;
        case Action::StartDownload:
            app.autoStartAfterEnqueue = true;
            queueSelectedRom(app);
            return true;
        case Action::OpenSearch:
            app.autoStartAfterEnqueue = false;
            queueSelectedRom(app);
            return true;
        case Action::OpenUpdater: { // L button inside DETAIL deletes installed ROM (two-step confirm)
            if (!app.status.roms.empty()) {
                const int sel = std::max(0, std::min(static_cast<int>(app.status.roms.size()) - 1,
                                                     app.status.selectedRomIndex));
                ui::triggerDetailDelete(app.status.roms[static_cast<size_t>(sel)], app.config);
            }
            return true;
        }
        case Action::Back: {
            ui::clearDetailDeleteConfirm();
            app.status.currentView = Status::View::ROMS;
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            logLine("Back to ROMS from DETAIL.");
            app.viewChangedThisFrame = true;
            return true;
        }
        default:
            return false;
    }
}

bool onQueueAction(App& app, Action action) {
    Status& status = app.status;
    switch (action) {
        case Action::Select:
            toggleQueueReorder(app);
            return true;
        case Action::OpenSearch:
            removePickedUpQueueItem(app);
            return true;
        case Action::StartDownload:
            startQueuedDownloads(app);
            return true;
        case Action::Back: {
            bool droppedItem = false;
            {
                if (status.queueReorderActive) {
                    // B drops a picked-up item, like A.
                    status.queueReorderActive = false;
                    logLine("Queue reorder disabled.");
                    droppedItem = true;
                    app.viewChangedThisFrame = true;
                } else {
                    // The queue is never its own way back (or back into the progress screen).
                    Status::View destination = status.prevQueueView;
                    if (destination == Status::View::QUEUE || destination == Status::View::DOWNLOADING) {
                        destination = Status::View::PLATFORMS;
                    }
                    returnTo(app, destination, "QUEUE");
                }
            }
            if (droppedItem) {
                app.downloads.persist(); // save the new order once, not on every move
            }
            return true;
        }
        default:
            return false;
    }
}

bool onDownloadingAction(App& app, Action action) {
    Status& status = app.status;
    switch (action) {
        case Action::OpenDiagnostics: {
            status.burnInMode = !status.burnInMode;
            logLine(std::string("Burn-in prevention screen ") + (status.burnInMode ? "enabled" : "disabled") + ".");
            app.viewChangedThisFrame = true;
            return true;
        }
        case Action::Back: {
            status.currentView = Status::View::QUEUE;
            status.burnInMode = false;
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            logLine("Back to QUEUE from DOWNLOADING.");
            app.viewChangedThisFrame = true;
            return true;
        }
        default:
            return false;
    }
}

bool onDiagnosticsAction(App& app, Action action) {
    Status& status = app.status;
    switch (action) {
        case Action::Select:
            exportDiagnosticsSummary(app);
            if (!app.serverProbe.busy()) {
                requestServerProbe(app);
            }
            return true;
        case Action::OpenSearch:
            if (!app.downloads.running()) {
                openAccountView(app);
            }
            return true;
        case Action::OpenDiagnostics: {
            bool probe = false;
            {
                probe = !status.diagnosticsProbeInFlight;
            }
            if (probe) {
                requestServerProbe(app);
            }
            return true;
        }
        case Action::Back: {
            returnTo(app, status.prevDiagnosticsView, "DIAGNOSTICS");
            return true;
        }
        default:
            return false;
    }
}

bool onUpdaterAction(App& app, Action action) {
    switch (action) {
        case Action::Select:
            requestUpdateCheck(app);
            app.viewChangedThisFrame = true;
            return true;
        case Action::StartDownload:
            requestUpdateDownload(app);
            app.viewChangedThisFrame = true;
            return true;
        case Action::Back: {
            returnTo(app, app.status.prevUpdaterView, "UPDATER");
            return true;
        }
        default:
            return false;
    }
}

bool onErrorAction(App& app, Action action) {
    switch (action) {
        case Action::OpenSearch:
            if (!app.downloads.running()) {
                openAccountView(app);
            }
            return true;
        case Action::Back:
            app.running = false; // the error screen's B exits the app
            return true;
        default:
            return false;
    }
}

bool onViewAction(App& app, Status::View view, Action action) {
    switch (view) {
        case Status::View::PLATFORMS:
            return onPlatformsAction(app, action);
        case Status::View::ROMS:
            return onRomListAction(app, action);
        case Status::View::DETAIL:
            return onDetailAction(app, action);
        case Status::View::QUEUE:
            return onQueueAction(app, action);
        case Status::View::DOWNLOADING:
            return onDownloadingAction(app, action);
        case Status::View::DIAGNOSTICS:
            return onDiagnosticsAction(app, action);
        case Status::View::UPDATER:
            return onUpdaterAction(app, action);
        case Status::View::ERROR:
            return onErrorAction(app, action);
        case Status::View::ACCOUNT:
            handleAccountAction(app, action);
            return true;
    }
    return false;
}

} // namespace

namespace {

// Turn off a burn-in screen that came on by itself. A manually enabled one stays until R or B.
bool wakeFromIdleBurnIn(App& app) {
    if (!app.burnInStartedWhenIdle) {
        return false;
    }
    app.burnInStartedWhenIdle = false;
    if (!app.status.burnInMode) {
        return false;
    }
    app.status.burnInMode = false;
    logLine("Input received; burn-in prevention screen disabled.");
    app.viewChangedThisFrame = true;
    return true;
}

} // namespace

namespace {
constexpr float kTouchRowStepPx = 80.0f;
constexpr float kTouchTapSlopPx = 22.0f;

float sTouchDownY = 0.0f;
float sTouchDownX = 0.0f;
float sTouchLastY = 0.0f;
bool sTouchActive = false;
bool sTouchDragged = false;

void handleRomGridTouchMotion(App& app, float xNorm, float yNorm) {
    const float totalDx = (xNorm - sTouchDownX) * ui::kScreenWidth;
    const float totalDy = (yNorm - sTouchDownY) * ui::kScreenHeight;
    if (!sTouchDragged && (std::abs(totalDx) > kTouchTapSlopPx || std::abs(totalDy) > kTouchTapSlopPx)) {
        sTouchDragged = true;
    }
    const float stepDy = (yNorm - sTouchLastY) * ui::kScreenHeight;
    if (std::abs(stepDy) >= kTouchRowStepPx) {
        const int rows = static_cast<int>(std::abs(stepDy) / kTouchRowStepPx);
        const int dir = (stepDy < 0.0f) ? 1 : -1;
        moveSelection(app, dir * rows);
        sTouchLastY += (stepDy < 0.0f ? -1.0f : 1.0f) * (rows * kTouchRowStepPx) / ui::kScreenHeight;
    }
}

void handleRomGridTouchUp(App& app, float xNorm, float yNorm) {
    const int x = static_cast<int>(xNorm * ui::kScreenWidth);
    const int y = static_cast<int>(yNorm * ui::kScreenHeight);
    const float dyPx = (yNorm - sTouchDownY) * ui::kScreenHeight;
    const float dxPx = (xNorm - sTouchDownX) * ui::kScreenWidth;

    if (sTouchDragged || std::abs(dyPx) > kTouchTapSlopPx || std::abs(dxPx) > kTouchTapSlopPx) {
        return;
    }

    // Bottom-of-rail SYNC button tap
    const int syncX = ui::kRailX + 8;
    const int syncY = ui::kRailY + ui::kRailH - 46;
    const int syncW = ui::kRailW - 16;
    const int syncH = 38;
    if (x >= syncX && x <= syncX + syncW && y >= syncY && y <= syncY + syncH) {
        if (ui::isCoverSyncActive()) {
            ui::toggleCoverSync(app.status.romsAll, app.config);
            return;
        }
        int newCount = 0;
        const ui::SyncVerifyState st = ui::getPlatformSyncState(app.status.currentPlatformId, newCount);
        if (st == ui::SyncVerifyState::NewGames) {
            ui::requestPlatformSyncApply();
        } else if (st == ui::SyncVerifyState::InSync) {
            // Re-verify or download any missing cover art sequentially.
            ui::toggleCoverSync(app.status.romsAll, app.config);
        } else {
            ui::requestPlatformSyncCheck();
        }
        return;
    }

    // Letter strip tap: '*', '#', 'A'..'Z'
    if (y >= ui::kLetterBarY && y <= ui::kLetterBarY + ui::kLetterBarH &&
        x >= ui::kLetterBarX && x < ui::kLetterBarX + ui::kLetterCount * ui::kLetterCellW) {
        const int slot = (x - ui::kLetterBarX) / ui::kLetterCellW;
        const char value = (slot == 0) ? 0 : (slot == 1) ? '#' : static_cast<char>('A' + (slot - 2));
        app.status.romLetterFilter = value;
        app.status.selectedRomIndex = 0;
        app.status.romListOptionsRevision++;
        app.viewChangedThisFrame = true;
        return;
    }

    // Single tap on a grid tile opens DETAIL immediately.
    const size_t total = app.status.roms.size();
    if (total == 0) {
        return;
    }
    const int sel = std::max(0, std::min(static_cast<int>(total) - 1, app.status.selectedRomIndex));
    const size_t selectedRow = static_cast<size_t>(sel) / ui::kGridCols;
    const size_t startRow = (selectedRow >= ui::kGridRows) ? selectedRow - ui::kGridRows + 1 : 0;
    const size_t startIdx = startRow * ui::kGridCols;

    for (size_t i = 0; i < ui::kMaxGridItems && (startIdx + i) < total; ++i) {
        const int col = static_cast<int>(i % ui::kGridCols);
        const int row = static_cast<int>(i / ui::kGridCols);
        const int tx = ui::kGridX + col * (ui::kTileW + ui::kGridGapX);
        const int ty = ui::kGridY + row * (ui::kTileH + ui::kGridGapY);
        if (x >= tx && x <= tx + ui::kTileW && y >= ty && y <= ty + ui::kTileH) {
            app.status.selectedRomIndex = static_cast<int>(startIdx + i);
            app.status.currentView = Status::View::DETAIL;
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            app.viewChangedThisFrame = true;
            return;
        }
    }
}
} // namespace

namespace {
void activatePinnedGame(App& app, size_t pinIdx) {
    const auto& pinned = ui::getPinnedGames(app.config);
    if (pinIdx >= pinned.size()) {
        return;
    }
    const Game& g = pinned[pinIdx];
    // Load the game's platform offline-first so pressing B from DETAIL lands in its list.
    for (size_t i = 0; i < app.status.platforms.size(); ++i) {
        if (app.status.platforms[i].id == g.platformId ||
            (!g.platformSlug.empty() && app.status.platforms[i].slug == g.platformSlug)) {
            app.status.selectedPlatformIndex = static_cast<int>(i);
            ui::setHomeFocusOnFavorites(false);
            openSelectedPlatform(app);
            break;
        }
    }
    for (size_t i = 0; i < app.status.roms.size(); ++i) {
        if (app.status.roms[i].id == g.id) {
            app.status.selectedRomIndex = static_cast<int>(i);
            app.status.currentView = Status::View::DETAIL;
            app.render.traceNextFrames(kTraceFramesAfterNavigation);
            app.viewChangedThisFrame = true;
            return;
        }
    }
    // If an active filter (such as Installed) hid this pinned game, still open its DETAIL page.
    app.status.roms.insert(app.status.roms.begin(), g);
    app.status.selectedRomIndex = 0;
    app.status.currentView = Status::View::DETAIL;
    app.render.traceNextFrames(kTraceFramesAfterNavigation);
    app.viewChangedThisFrame = true;
}

void handleHomeTouchUp(App& app, float xNorm, float yNorm) {
    const int x = static_cast<int>(xNorm * ui::kScreenWidth);
    const int y = static_cast<int>(yNorm * ui::kScreenHeight);

    const int platIdx = ui::hitTestPlatformCard(x, y, app.status.platforms.size(), app.status.selectedPlatformIndex);
    if (platIdx >= 0) {
        app.status.selectedPlatformIndex = platIdx;
        ui::setHomeFocusOnFavorites(false);
        openSelectedPlatform(app);
        return;
    }

    const int pinIdx = ui::hitTestPinnedTile(x, y, app.config);
    if (pinIdx >= 0) {
        ui::setHomeFocusOnFavorites(true);
        ui::setHomeSelectedPin(pinIdx);
        activatePinnedGame(app, static_cast<size_t>(pinIdx));
        return;
    }

    const int pill = ui::hitTestHomePill(x, y);
    if (pill == 0) {
        app.status.prevQueueView = Status::View::PLATFORMS;
        app.status.currentView = Status::View::QUEUE;
        app.viewChangedThisFrame = true;
    } else if (pill == 1) {
        app.status.currentView = Status::View::ACCOUNT;
        app.viewChangedThisFrame = true;
    } else if (pill == 2) {
        app.status.prevDiagnosticsView = Status::View::PLATFORMS;
        app.status.currentView = Status::View::DIAGNOSTICS;
        app.viewChangedThisFrame = true;
    } else if (pill == 3) {
        app.status.prevUpdaterView = Status::View::PLATFORMS;
        app.status.currentView = Status::View::UPDATER;
        app.viewChangedThisFrame = true;
    } else if (pill == 4) {
        ui::toggleBgmMute();
    }
}
} // namespace

void handlePendingInput(App& app) {
    SDL_Event event;
    while (!app.viewChangedThisFrame && SDL_PollEvent(&event)) {
        if (event.type == SDL_CONTROLLERBUTTONDOWN &&
            event.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSTICK &&
            (app.status.currentView == Status::View::ROMS || app.status.currentView == Status::View::DETAIL)) {
            if (!app.status.roms.empty()) {
                const int sel = std::max(0, std::min(static_cast<int>(app.status.roms.size()) - 1,
                                                     app.status.selectedRomIndex));
                ui::togglePinGame(app.status.roms[static_cast<size_t>(sel)], app.config);
            }
            continue;
        }
        if (app.status.currentView == Status::View::PLATFORMS) {
            if (event.type == SDL_FINGERUP) {
                app.lastInputMs = app.nowMs;
                handleHomeTouchUp(app, event.tfinger.x, event.tfinger.y);
                continue;
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                app.lastInputMs = app.nowMs;
                const auto btn = event.cbutton.button;
                const auto& pinned = ui::getPinnedGames(app.config);
                if (btn == SDL_CONTROLLER_BUTTON_DPAD_LEFT) {
                    if (ui::isHomeFocusOnFavorites()) {
                        ui::moveHomeHorizontal(-1, app.status.platforms.size(), app.config);
                    } else if (!app.status.platforms.empty()) {
                        const int n = static_cast<int>(app.status.platforms.size());
                        app.status.selectedPlatformIndex = (app.status.selectedPlatformIndex - 1 + n) % n;
                    }
                    continue;
                }
                if (btn == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
                    if (ui::isHomeFocusOnFavorites()) {
                        ui::moveHomeHorizontal(1, app.status.platforms.size(), app.config);
                    } else if (!app.status.platforms.empty()) {
                        const int n = static_cast<int>(app.status.platforms.size());
                        app.status.selectedPlatformIndex = (app.status.selectedPlatformIndex + 1) % n;
                    }
                    continue;
                }
                if (btn == SDL_CONTROLLER_BUTTON_DPAD_DOWN) {
                    if (!pinned.empty()) {
                        ui::setHomeFocusOnFavorites(true);
                        if (ui::getHomeSelectedPin() >= static_cast<int>(pinned.size())) {
                            ui::setHomeSelectedPin(0);
                        }
                    }
                    continue;
                }
                if (btn == SDL_CONTROLLER_BUTTON_DPAD_UP) {
                    ui::setHomeFocusOnFavorites(false);
                    continue;
                }
                if (btn == SDL_CONTROLLER_BUTTON_RIGHTSTICK && ui::isHomeFocusOnFavorites() && !pinned.empty()) {
                    const int idx = std::max(0, std::min(static_cast<int>(pinned.size()) - 1, ui::getHomeSelectedPin()));
                    ui::togglePinGame(pinned[static_cast<size_t>(idx)], app.config);
                    continue;
                }
                if (btn == SDL_CONTROLLER_BUTTON_A && ui::isHomeFocusOnFavorites() && !pinned.empty()) {
                    const int idx = std::max(0, std::min(static_cast<int>(pinned.size()) - 1, ui::getHomeSelectedPin()));
                    activatePinnedGame(app, static_cast<size_t>(idx));
                    continue;
                }
            }
        }
        if (app.status.currentView == Status::View::DETAIL && event.type == SDL_FINGERUP) {
            app.lastInputMs = app.nowMs;
            const int x = static_cast<int>(event.tfinger.x * ui::kScreenWidth);
            const int y = static_cast<int>(event.tfinger.y * ui::kScreenHeight);
            if (!app.status.roms.empty()) {
                const int sel = std::max(0, std::min(static_cast<int>(app.status.roms.size()) - 1,
                                                     app.status.selectedRomIndex));
                const Game& g = app.status.roms[static_cast<size_t>(sel)];
                if (ui::hitTestDetailPrimaryButton(x, y)) {
                    if (!findInstalledRomPath(g, app.config).empty()) {
                        launchSelectedRom(app);
                    } else {
                        app.autoStartAfterEnqueue = true;
                        queueSelectedRom(app);
                    }
                } else if (ui::hitTestDetailPinButton(x, y)) {
                    ui::togglePinGame(g, app.config);
                } else if (ui::hitTestDetailDeleteButton(x, y)) {
                    ui::triggerDetailDelete(g, app.config);
                }
            }
            continue;
        }
        if (app.status.currentView == Status::View::ROMS) {
            if (event.type == SDL_FINGERDOWN) {
                sTouchDownX = event.tfinger.x;
                sTouchDownY = event.tfinger.y;
                sTouchLastY = event.tfinger.y;
                sTouchActive = true;
                sTouchDragged = false;
                app.lastInputMs = app.nowMs;
                continue;
            }
            if (event.type == SDL_FINGERMOTION && sTouchActive) {
                app.lastInputMs = app.nowMs;
                handleRomGridTouchMotion(app, event.tfinger.x, event.tfinger.y);
                continue;
            }
            if (event.type == SDL_FINGERUP && sTouchActive) {
                sTouchActive = false;
                app.lastInputMs = app.nowMs;
                handleRomGridTouchUp(app, event.tfinger.x, event.tfinger.y);
                continue;
            }
        }
        const Action action = translateEvent(event);
        if (action == Action::None) {
            continue;
        }
        logDebug("Input action: " + std::to_string(static_cast<int>(action)), "INPUT");
        app.lastInputMs = app.nowMs;
        // Quit (Plus, or the system asking the app to close) always goes through.
        if (action != Action::Quit && wakeFromIdleBurnIn(app)) {
            continue; // the press only wakes the display, like a screensaver
        }
        handleAction(app, action);
    }
}

void handleAction(App& app, Action action) {
    if (action == Action::Quit) {
        quit(app);
        return;
    }
    Status::View view;
    {
        view = app.status.currentView;
    }
    if (view != Status::View::ACCOUNT) {
        // These work the same in every view (the ACCOUNT view uses the buttons for pairing).
        switch (action) {
            case Action::Up:
                beginHeldScroll(app, -1);
                return;
            case Action::Down:
                beginHeldScroll(app, 1);
                return;
            case Action::OpenQueue:
                openQueue(app);
                return;
            case Action::Back:
                logLine(std::string("Back pressed in view=") + ui::viewName(view));
                break;
            default:
                break;
        }
    }
    const bool handled = onViewAction(app, view, action);
    if (!handled && action == Action::StartDownload) {
        logLine("StartDownload ignored: not in the queue view or the queue is empty.");
    }
}

void repeatHeldScroll(App& app, SDL_GameController* pad) {
    if (!pad) {
        return;
    }
    const bool upHeld = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
    const bool downHeld = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    int direction = 0;
    if (upHeld && !downHeld) {
        direction = -1;
    } else if (downHeld && !upHeld) {
        direction = 1;
    }
    HeldScroll& held = app.heldScroll;
    const Uint32 nowMs = SDL_GetTicks();
    if (direction == 0) {
        held.direction = 0;
        held.repeats = 0;
        return;
    }
    if (held.direction != direction) {
        held.direction = direction;
        held.repeats = 0;
        held.nextRepeatMs = nowMs + kFirstRepeatAfterHoldMs;
        return;
    }
    if (nowMs < held.nextRepeatMs) {
        return;
    }
    moveSelection(app, direction);
    held.repeats++;
    Uint32 interval = kSlowRepeatMs;
    if (held.repeats > kRepeatsBeforeMedium) {
        interval = kMediumRepeatMs;
    }
    if (held.repeats > kRepeatsBeforeFast) {
        interval = kFastRepeatMs;
    }
    held.nextRepeatMs = nowMs + interval;
}

} // namespace romm
