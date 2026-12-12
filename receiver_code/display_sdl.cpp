// Sortie d'affichage SDL2 (backend KMS/DRM de SDL en production). C'est le code qui vivait dans
// main() de receiver.cpp, déplacé tel quel : mêmes appels SDL, même ordre, mêmes messages.
#include "display_output.h"
#include "receiver_log.h"

#include <SDL2/SDL.h>

namespace {

class SdlOutput : public DisplayOutput {
public:
    ~SdlOutput() override {
        if (texture_) SDL_DestroyTexture(texture_);
        SDL_DestroyRenderer(renderer_);
        SDL_DestroyWindow(window_);
        SDL_Quit();
    }

    bool open(int forcedW, int forcedH, bool followStream, bool doubleBuffer) override {
        followStream_ = followStream;

        // Double buffering KMS : SDL attend le vblank juste après avoir posté le
        // flip, au lieu de laisser une 3e image en file. Le défaut (triple) coûte
        // une frame complète de latence (16,6 ms @60 Hz). À poser AVANT la fenêtre.
        if (doubleBuffer) SDL_SetHint("SDL_VIDEO_DOUBLE_BUFFER", "1");

        if (SDL_Init(SDL_INIT_VIDEO) < 0) return false;

        // Matrice de conversion YCbCr->RGB : Rec.709 (cf. sender en Display P3).
        SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT709);

        // --- Choix du mode d'affichage : on prend la plus haute définition offerte
        //     (ou celle forcée), puis un vrai modeset via SDL_WINDOW_FULLSCREEN. ---
        SDL_zero(targetMode_);
        bool haveMode = false;
        const int nModes = SDL_GetNumDisplayModes(0);
        for (int m = 0; m < nModes; ++m) {
            SDL_DisplayMode dm;
            if (SDL_GetDisplayMode(0, m, &dm) != 0) continue;
            if (forcedW > 0 && forcedH > 0) {
                if (dm.w == forcedW && dm.h == forcedH &&
                    (!haveMode || dm.refresh_rate > targetMode_.refresh_rate)) {
                    targetMode_ = dm;
                    haveMode = true;
                }
            } else if (!haveMode || (long long)dm.w * dm.h >
                                        (long long)targetMode_.w * targetMode_.h) {
                targetMode_ = dm;
                haveMode = true;
            }
        }
        if (!haveMode) {
            if (SDL_GetDesktopDisplayMode(0, &targetMode_) != 0) {
                SDL_zero(targetMode_);
                targetMode_.w = 3840;
                targetMode_.h = 2160;
                targetMode_.refresh_rate = 60;
            }
        }
        panelW_ = targetMode_.w;
        panelH_ = targetMode_.h;
        refreshHz_ = targetMode_.refresh_rate;
        DEBUG_COUT << "🖥️  Mode retenu : " << panelW_ << "x" << panelH_ << " @ "
                   << targetMode_.refresh_rate << "Hz\n";

        window_ = SDL_CreateWindow("TBT RX", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   panelW_, panelH_, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIDDEN);
        if (window_ && haveMode) SDL_SetWindowDisplayMode(window_, &targetMode_);
        if (window_) SDL_ShowWindow(window_);

        // Renderer AVEC VSync : SDL_RenderPresent bloquera jusqu'au page-flip vblank.
        // Possible sans à-coups uniquement parce que la réception vit dans un autre
        // thread (elle continue de vider le socket pendant qu'on attend le vblank).
        renderer_ = SDL_CreateRenderer(window_, -1,
                                       SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

        SDL_ShowCursor(SDL_DISABLE);
        return true;
    }

    double refreshHz() const override { return refreshHz_; }
    void panelSize(int& w, int& h) const override { w = panelW_; h = panelH_; }

    bool setStreamSize(int w, int h) override {
        bool modeChanged = false;
        if (followStream_ && (w != panelW_ || h != panelH_)) {
            SDL_DisplayMode want;
            SDL_zero(want);
            want.w = w;
            want.h = h;
            SDL_DisplayMode got;
            if (SDL_GetClosestDisplayMode(0, &want, &got) && got.w == w && got.h == h) {
                SDL_SetWindowFullscreen(window_, 0);
                SDL_SetWindowSize(window_, got.w, got.h);
                SDL_SetWindowDisplayMode(window_, &got);
                SDL_SetWindowFullscreen(window_, SDL_WINDOW_FULLSCREEN);
                DEBUG_COUT << "🔄 Recalage dalle -> " << got.w << "x" << got.h << " @ "
                           << got.refresh_rate << "Hz\n";
                refreshHz_ = got.refresh_rate;
                modeChanged = true;  // le modeset casse la phase vblank
            }
            int ow = panelW_, oh = panelH_;
            SDL_GetRendererOutputSize(renderer_, &ow, &oh);
            if (ow > 0 && oh > 0) {
                panelW_ = ow;
                panelH_ = oh;
            }
            SDL_RenderSetLogicalSize(renderer_, panelW_, panelH_);
        }

        const bool match = (w == panelW_ && h == panelH_);
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, match ? "0" : "1");
        if (match) {
            DEBUG_COUT << "✅ Flux " << w << "x" << h << " == dalle : 1:1 plein écran.\n";
        } else if (w <= panelW_ && h <= panelH_) {
            DEBUG_COUT << "ℹ️ Flux " << w << "x" << h << " < dalle : 1:1 centré.\n";
        } else {
            DEBUG_COUT << "⚠️ Flux " << w << "x" << h << " > dalle : réduction.\n";
        }

        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_NV12,
                                     SDL_TEXTUREACCESS_STREAMING, w, h);
        texW_ = w;
        texH_ = h;
        return modeChanged;
    }

    bool render(const uint8_t* nv12, int /*w*/, int /*h*/) override {
        if (!texture_) return false;
        SDL_UpdateTexture(texture_, nullptr, nv12, texW_);
        const bool fullCover = (texW_ == panelW_ && texH_ == panelH_);
        // Plein écran 1:1 : chaque pixel est réécrit, le clear est du
        // travail GPU perdu. Bandes noires : on garde le clear.
        if (!fullCover) SDL_RenderClear(renderer_);
        if (texW_ <= panelW_ && texH_ <= panelH_) {
            SDL_Rect dst = {(panelW_ - texW_) / 2, (panelH_ - texH_) / 2, texW_, texH_};
            SDL_RenderCopy(renderer_, texture_, nullptr, &dst);
        } else {
            SDL_RenderCopy(renderer_, texture_, nullptr, nullptr);
        }
        return true;
    }

    void present() override { SDL_RenderPresent(renderer_); }  // bloque sur le vblank

    bool pollEvents() override {
        bool keepRunning = true;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT ||
                (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE))
                keepRunning = false;
        }
        return keepRunning;
    }

    void idle() override { SDL_Delay(1); }

private:
    bool followStream_ = true;
    SDL_DisplayMode targetMode_{};
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    SDL_Texture* texture_ = nullptr;
    int panelW_ = 0, panelH_ = 0;
    int texW_ = 0, texH_ = 0;
    double refreshHz_ = 0;
};

}  // namespace

std::unique_ptr<DisplayOutput> createSdlOutput() {
    return std::make_unique<SdlOutput>();
}
