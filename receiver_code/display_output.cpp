// Choix de la sortie d'affichage. receiver.cpp ne connaît que display_output.h.
#include "display_output.h"
#include "receiver_log.h"

#include <cstring>

OutputKind parseOutputKind(const char* name) {
    if (name && strcmp(name, "sdl") == 0) return OutputKind::Sdl;
    if (name && strcmp(name, "tiled") == 0) return OutputKind::Tiled;
    return OutputKind::Auto;
}

std::unique_ptr<DisplayOutput> openDisplayOutput(OutputKind kind, int forcedW, int forcedH,
                                                 bool followStream, bool doubleBuffer) {
    const bool tiled = kind == OutputKind::Tiled ||
                       (kind == OutputKind::Auto && tiledDisplayAvailable());
    if (tiled) {
        DEBUG_COUT << "🖥️  Sortie : KMS tuilée"
                   << (kind == OutputKind::Tiled ? " (forcée)" : " (dalle tuilée détectée)") << "\n";
        auto t = createTiledKmsOutput();
        if (t->open(forcedW, forcedH, followStream, doubleBuffer)) return t;
        if (kind == OutputKind::Tiled) return nullptr;
        DEBUG_COUT << "⚠️ Sortie tuilée indisponible : repli sur SDL\n";
        t.reset();  // rend le DRM master avant que SDL ouvre la carte
    } else {
        DEBUG_COUT << "🖥️  Sortie : SDL"
                   << (kind == OutputKind::Sdl ? " (forcée)" : " (pas de dalle tuilée)") << "\n";
    }
    auto s = createSdlOutput();
    if (s->open(forcedW, forcedH, followStream, doubleBuffer)) return s;
    return nullptr;
}
