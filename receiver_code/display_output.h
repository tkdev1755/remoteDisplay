#pragma once
// Ce que le récepteur demande à "l'écran". receiver.cpp ne connaît que cette interface : il ne
// sait ni comment la dalle est pilotée (SDL, KMS direct), ni si elle est faite de plusieurs
// tuiles. Une implémentation par type de sortie ; createDisplayOutput() choisit.
//
// Contrat à respecter par toute implémentation, car le pacing "late-latch" de receiver.cpp en
// dépend :
//   - render() dessine la frame mais NE BLOQUE PAS sur le vblank ;
//   - present() bloque jusqu'au vblank (flip) quand la sortie est synchronisée.
#include <atomic>
#include <cstdint>
#include <memory>

class DisplayOutput {
public:
    virtual ~DisplayOutput() = default;

    // Choisit le mode de la dalle (la plus haute définition offerte, ou forcedW x forcedH si > 0)
    // et démarre la sortie. followStream : changer de mode pour suivre la résolution du flux
    // quand la dalle l'offre. Retourne false si l'affichage ne peut pas démarrer.
    virtual bool open(int forcedW, int forcedH, bool followStream, bool doubleBuffer) = 0;

    // Fréquence du mode courant en Hz (0 si inconnue).
    virtual double refreshHz() const = 0;

    // Définition de la dalle (en pixels, toutes tuiles comprises).
    virtual void panelSize(int& w, int& h) const = 0;

    // La résolution du flux change (ou première frame). Retourne true si le MODE de la dalle a
    // changé : la phase vblank est alors cassée et le pacing doit repartir de zéro.
    virtual bool setStreamSize(int w, int h) = 0;

    // Téléverse une frame NV12 (w x h, pitch = w) et la dessine. Retourne false s'il n'y a rien à
    // présenter.
    virtual bool render(const uint8_t* nv12, int w, int h) = 0;

    // Bascule la frame dessinée à l'écran. Bloque jusqu'au vblank.
    virtual void present() = 0;

    // Événements utilisateur en attente. Retourne false si on demande de quitter.
    virtual bool pollEvents() = 0;

    // Courte cession de la main quand il n'y a pas de frame neuve.
    virtual void idle() = 0;
};

// Quelle sortie utiliser. Auto : tuilée si le noyau expose une dalle tuilée (iMac 5K / 4K avec un
// amdgpu patché), SDL sinon. Les deux autres forcent le choix (diagnostic).
enum class OutputKind { Auto, Sdl, Tiled };

// "sdl" | "tiled" | "auto" (autre chose -> Auto).
OutputKind parseOutputKind(const char* name);

// Crée ET ouvre la sortie voulue. En mode Auto, si la sortie tuilée est détectée mais n'arrive pas
// à démarrer, on se replie sur SDL. nullptr si rien ne démarre.
std::unique_ptr<DisplayOutput> openDisplayOutput(OutputKind kind, int forcedW, int forcedH,
                                                 bool followStream, bool doubleBuffer);

// Une implémentation par fichier.
std::unique_ptr<DisplayOutput> createSdlOutput();         // display_sdl.cpp
std::unique_ptr<DisplayOutput> createTiledKmsOutput();    // display_tiled_kms.cpp
bool tiledDisplayAvailable();                              // display_tiled_kms.cpp

// Veille d'une dalle tuilée. Éteint les deux tuiles (DPMS off) en GARDANT le DRM master, puis
// attend que `stop` passe à vrai. Tant qu'un programme tient le master, le gestionnaire hotplug
// de la console du noyau ne peut pas re-commiter : la dalle ne se rallume pas quand la seconde
// tuile se ré-annonce après l'extinction. Retourne 0 après une veille menée à terme, 2 s'il n'y a
// pas de dalle tuilée ou si l'extinction échoue (l'appelant retombe alors sur fbN/blank).
int blankTiledPanel(const std::atomic<bool>& stop);       // display_tiled_kms.cpp
