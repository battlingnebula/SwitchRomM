// RomM Switch Client: browse a RomM server's library on the Switch and download ROMs to the SD card.
//
// main() only wires the pieces together. The app's state and logic live in source/app/
// (App plus one file per area), drawing lives in source/ui/, and startup.cpp brings the console
// services and SDL up and down.

#include "romm/app/app.hpp"
#include "romm/app/account_flow.hpp"
#include "romm/app/input_router.hpp"
#include "romm/app/startup.hpp"
#include "romm/logger.hpp"
#include "romm/ui/render.hpp"

#include <SDL2/SDL_mixer.h>
#include <switch.h>

namespace {

uint64_t millisecondsSinceBoot() {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

} // namespace

int main(int argc, char** argv) {
    romm::startSystemServices();
    romm::installStagedUpdate(argc, argv);
    const bool romfsMounted = romm::mountRomfs();

    romm::App app;
    app.status.appletMode = romm::launchedAsApplet();
    romm::initializeUpdaterStatus(app);
    romm::startBackgroundWorkers(app);

    romm::SdlVideo video;
    Mix_Music* bgm = nullptr;
    bool audioOpen = false;
    if (romm::openSdlVideo(video)) {
        app.render.covers.start();
        romm::loadConfiguration(app);

        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            romm::logWarn(std::string("BGM: SDL_InitSubSystem(AUDIO) failed: ") + SDL_GetError());
        } else if (Mix_OpenAudio(48000, MIX_DEFAULT_FORMAT, 2, 2048) != 0) {
            romm::logWarn(std::string("BGM: Mix_OpenAudio failed: ") + Mix_GetError());
        } else {
            audioOpen = true;
            const int initted = Mix_Init(MIX_INIT_MP3);
            if ((initted & MIX_INIT_MP3) == 0) {
                romm::logWarn(std::string("BGM: Mix_Init(MP3) warning: ") + Mix_GetError());
            }
            const std::string candidates[] = {
                app.config.downloadDir + "/music/theme.mp3",
                app.config.downloadDir + "/music/wiishop.mp3",
            };
            for (const auto& bgmPath : candidates) {
                bgm = Mix_LoadMUS(bgmPath.c_str());
                if (bgm) {
                    Mix_VolumeMusic(96);
                    if (Mix_PlayMusic(bgm, -1) == 0) {
                        romm::logLine("BGM: playing " + bgmPath);
                    } else {
                        romm::logWarn(std::string("BGM: Mix_PlayMusic failed: ") + Mix_GetError());
                    }
                    break;
                }
            }
            if (!bgm) {
                romm::logWarn(std::string("BGM: could not load theme.mp3 or wiishop.mp3: ") + Mix_GetError());
            }
        }

        app.lastInputMs = millisecondsSinceBoot(); // the idle timer starts at launch
        // Each frame: apply finished background work, handle input, draw.
        while (app.running && appletMainLoop()) {
            app.nowMs = millisecondsSinceBoot();
            app.viewChangedThisFrame = false;
            romm::updateAccount(app);
            romm::pollBackgroundJobs(app);
            romm::keepAwakeWhileDownloading(app);
            app.render.covers.uploadFinishedCover(video.renderer);
            romm::handlePendingInput(app);
            romm::startBurnInWhenIdle(app);
            romm::repeatHeldScroll(app, video.pad);
            romm::ui::renderFrame(video.renderer, app.status, app.downloads, app.config, app.account.snapshot(),
                                  app.render);
            romm::logEarlyFrame(app);
        }
    }

    romm::stopApp(app);
    if (app.keepingAwake) {
        romm::setKeepAwake(false);
    }
    if (bgm) {
        Mix_HaltMusic();
        Mix_FreeMusic(bgm);
        bgm = nullptr;
    }
    if (audioOpen) {
        Mix_CloseAudio();
        Mix_Quit();
    }
    app.render.covers.releaseTexture(); // before the renderer that owns it goes away
    romm::closeSdlVideo(video);
    if (romfsMounted) {
        romfsExit();
    }
    app.render.covers.stop();
    if (!app.pendingLaunchCore.empty() && !app.pendingLaunchRom.empty()) {
        const std::string& core = app.pendingLaunchCore;
        const std::string& rom = app.pendingLaunchRom;
        const bool needsQuotes = (rom.find(' ') != std::string::npos);
        const std::string args = core + " " + (needsQuotes ? ("\"" + rom + "\"") : rom);
        romm::logLine("envSetNextLoad core=" + core + " args=" + args);
        envSetNextLoad(app.pendingLaunchCore.c_str(), args.c_str());
    }
    romm::stopSystemServices();
    return 0;
}
