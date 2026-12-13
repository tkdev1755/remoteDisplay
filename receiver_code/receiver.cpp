/*
 * LINUX RECEIVER (C++ SDL2) - VERSION MULTITHREAD
 *
 * Architecture :
 *   - Thread RÉSEAU (coeur NET_CPU, SCHED_FIFO 50) : ne fait QUE lire le socket
 *     et réassembler les frames. Ne bloque jamais sur l'affichage.
 *   - Thread AFFICHAGE = main (coeur DISPLAY_CPU, SCHED_FIFO 20) : récupère la
 *     dernière frame complète et la présente, synchronisé sur le vblank (VSync).
 *   - Échange via une "boîte aux lettres" triple-tampon : le producteur écrit
 *     dans un slot, le consommateur lit un autre, le 3e sert de zone de passage.
 *     Le consommateur voit toujours la frame la plus fraîche ; les frames
 *     intermédiaires (source 120 fps vs dalle 60 Hz) sont jetées sans douleur.
 *
 * Résultat : plus de tearing (présentation calée vblank) et plus d'à-coups de
 * drain (le socket est vidé en continu, il ne se remplit plus pendant qu'on rend).
 *
 * Compile : g++ -o receiver receiver.cpp display_sdl.cpp -lSDL2 -O3 -march=native -pthread
 * Run     : sudo ./receiver --debug        (root ou setcap cap_sys_nice=eip)
 */

#define _GNU_SOURCE
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "display_output.h"
#include "receiver_log.h"

#define PORT 5000
#define MAX_UDP_PAYLOAD 65000
#define VLEN 64
// Coeurs par défaut ; --net-cpu / --display-cpu (ou RD_NET_CPU / RD_DISPLAY_CPU) les changent.
// Sur l'iMac 27", l'interruption Thunderbolt et la réception réseau (softirq) tombent sur le
// coeur 3 : le thread d'affichage (SCHED_FIFO) y partage donc le coeur avec le réseau du noyau.
static int g_netCpu = 2;      // coeur dédié à la réception réseau
static int g_displayCpu = 3;  // coeur dédié à l'affichage
// --vstats (ou RD_VSTATS=1) : une ligne [VS] par seconde qui sépare ce que la source a produit de ce
// que l'écran a reçu (images neuves ou doublons, vsyncs sans image neuve, images écartées). Un
// échantillonnage de hachage détecte les doublons (keepalive) : léger, mais seulement si activé.
static bool g_vstats = false;
// Borne haute d'une frame NV12 : 5120x2880 * 1.5 -> ~21 Mio. Les 3 slots sont
// alloués à cette taille une fois pour toutes : zéro realloc en cours de flux.
#define MAX_FRAME_BYTES (5120 * 2880 * 3 / 2)
#define DRAIN_THRESHOLD (28 * 1024 * 1024)


bool isDebugMode = false;

// Horloge monotone en nanosecondes (même base pour les deux threads).
static inline int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct __attribute__((packed)) UDPFrameHeader {
    uint32_t frameId;
    uint16_t chunkId;
    uint16_t totalChunks;
    uint16_t width;
    uint16_t height;
    uint32_t totalSize;
};

// ---------------------------------------------------------------------------
// Boîte aux lettres triple-tampon (single-producer / single-consumer)
// ---------------------------------------------------------------------------
class FrameMailbox {
public:
    struct Slot {
        std::vector<uint8_t> data;
        int w = 0, h = 0;
        uint32_t frameId = 0;
        int64_t tFirstNs = 0;   // arrivée du 1er chunk de la frame (mesure de latence)
        int64_t tPublishNs = 0; // frame complète, publiée par le thread réseau
        bool dup = false;       // identique à la précédente (keepalive) ; --vstats seulement
    };

    FrameMailbox() {
        for (auto& s : slots_) s.data.resize(MAX_FRAME_BYTES);
    }

    // --- côté producteur (thread réseau) ---
    Slot& writeSlot() { return slots_[write_]; }

    void publish(int w, int h, uint32_t id, int64_t tFirstNs, int64_t tPublishNs,
                 bool dup = false) {
        std::lock_guard<std::mutex> lk(mtx_);
        // La frame prête n'a pas été prise par l'affichage : celle-ci la remplace (elle est écartée).
        if (fresh_) {
            ++superseded_;
            if (!slots_[ready_].dup) ++supersededReal_;
        }
        slots_[write_].dup = dup;
        slots_[write_].w = w;
        slots_[write_].h = h;
        slots_[write_].frameId = id;
        slots_[write_].tFirstNs = tFirstNs;
        slots_[write_].tPublishNs = tPublishNs;
        std::swap(write_, ready_);
        fresh_ = true;
    }

    // --- côté consommateur (thread affichage) ---
    // true si une nouvelle frame vient d'être basculée dans readSlot()
    bool tryAcquire() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!fresh_) return false;
        std::swap(read_, ready_);
        fresh_ = false;
        return true;
    }
    Slot& readSlot() { return slots_[read_]; }

    // Frames écartées depuis le dernier appel : toutes, et celles qui n'étaient pas des doublons.
    void takeSuperseded(uint32_t& all, uint32_t& real) {
        std::lock_guard<std::mutex> lk(mtx_);
        all = superseded_;
        real = supersededReal_;
        superseded_ = supersededReal_ = 0;
    }

private:
    std::array<Slot, 3> slots_;
    std::mutex mtx_;
    int write_ = 0, ready_ = 1, read_ = 2; // toujours une permutation de {0,1,2}
    bool fresh_ = false;
    uint32_t superseded_ = 0, supersededReal_ = 0;
};

// ---------------------------------------------------------------------------
// Compteurs de stats partagés entre les deux threads
// ---------------------------------------------------------------------------
struct Stats {
    std::atomic<uint32_t> producedFrames{0};
    std::atomic<uint32_t> drainEvents{0};
    std::atomic<uint32_t> lostFrames{0};
    std::atomic<uint32_t> maxQueueBytes{0};
    std::atomic<uint32_t> freshPublished{0}; // --vstats : frames publiées qui n'étaient pas des doublons
    std::atomic<uint32_t> dupPublished{0};   // --vstats : frames publiées identiques à la précédente
};

// Empreinte d'environ 8000 mots de 8 octets répartis sur toute la frame : sert seulement à repérer
// qu'une frame est identique à la précédente (keepalive). Peu coûteuse ; pas un hachage complet.
static uint64_t sampledHash(const uint8_t* p, size_t size) {
    const size_t samples = 8192;
    size_t stride = (size / samples) & ~(size_t)7;
    if (stride < 8) stride = 8;
    uint64_t h = 1469598103934665603ULL;
    for (size_t off = 0; off + 8 <= size; off += stride) {
        uint64_t v;
        memcpy(&v, p + off, 8);
        h = (h ^ v) * 1099511628211ULL;
        h ^= h >> 29;
    }
    return h;
}

// ---------------------------------------------------------------------------
// Épingle le thread courant sur un coeur + priorité temps réel SCHED_FIFO
// ---------------------------------------------------------------------------
static void pinThread(int cpu, int rtPrio, const char* label) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        DEBUG_COUT << "⚠️ [" << label << "] affinité coeur " << cpu << " : "
                   << strerror(errno) << "\n";
    } else {
        DEBUG_COUT << "✅ [" << label << "] épinglé coeur " << cpu << "\n";
    }

    struct sched_param sp;
    sp.sched_priority = rtPrio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        DEBUG_COUT << "⚠️ [" << label << "] SCHED_FIFO " << rtPrio << " : "
                   << strerror(errno) << " (setcap cap_sys_nice=eip ?)\n";
    } else {
        DEBUG_COUT << "✅ [" << label << "] SCHED_FIFO prio " << rtPrio << "\n";
    }
}

// ---------------------------------------------------------------------------
// THREAD RÉSEAU : lit le socket, réassemble, publie les frames complètes.
// ---------------------------------------------------------------------------
static void networkThread(FrameMailbox& mailbox, Stats& stats,
                          std::atomic<bool>& running) {
    pinThread(g_netCpu, 50, "net");

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        DEBUG_COUT << "❌ socket() : " << strerror(errno) << "\n";
        running = false;
        return;
    }

    int rcvbuf = 40 * 1024 * 1024;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof(rcvbuf)) < 0)
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    int busy = 50;
    setsockopt(sock, SOL_SOCKET, SO_BUSY_POLL, &busy, sizeof(busy));

    struct timeval tv = {1, 0}; // recvmmsg rend la main au moins 1x/s
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(PORT);
    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        DEBUG_COUT << "❌ bind() : " << strerror(errno) << "\n";
        close(sock);
        running = false;
        return;
    }

    // Buffers recvmmsg : VLEN datagrammes récupérés par appel.
    const size_t PKTSZ = MAX_UDP_PAYLOAD + sizeof(UDPFrameHeader);
    std::vector<uint8_t> pktbuf(VLEN * PKTSZ); // sur le tas, pas sur la pile
    struct mmsghdr msgs[VLEN];
    struct iovec iovecs[VLEN];
    for (int i = 0; i < VLEN; ++i) {
        memset(&msgs[i], 0, sizeof(msgs[i]));
        iovecs[i].iov_base = pktbuf.data() + i * PKTSZ;
        iovecs[i].iov_len = PKTSZ;
        msgs[i].msg_hdr.msg_iov = &iovecs[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
    }

    // État de réassemblage de la frame en cours.
    uint32_t curId = 0;
    int chunks = 0, expected = 0;
    int curW = 0, curH = 0;
    int64_t curFirstNs = 0; // instant d'arrivée du 1er chunk de la frame courante
    bool published = false;

    auto lastPacket = std::chrono::steady_clock::now();
    bool slpSent = false;

    while (running) {
        // --- Drain : si le buffer noyau enfle trop, on purge et on repart neuf ---
        int avail = 0;
        if (ioctl(sock, FIONREAD, &avail) == 0) {
            if ((uint32_t)avail > stats.maxQueueBytes.load())
                stats.maxQueueBytes.store(avail);
            if (avail > DRAIN_THRESHOLD) {
                stats.drainEvents.fetch_add(1);
                while (avail > 0) {
                    if (recvmmsg(sock, msgs, VLEN, MSG_DONTWAIT, nullptr) <= 0) break;
                    ioctl(sock, FIONREAD, &avail);
                }
                curId = 0;
                chunks = 0;
                published = false;
                continue;
            }
        }

        // --- Lecture par lot ---
        // MSG_WAITFORONE : bloque jusqu'au PREMIER datagramme seulement, puis
        // vide ce qui est déjà là sans attendre. Sans ce flag, recvmmsg() sur un
        // socket bloquant attend d'avoir VLEN datagrammes : la fin d'une frame
        // (218 chunks = 3 lots de 64 + 26 restants) restait coincée tant que 38
        // chunks de la frame SUIVANTE n'étaient pas arrivés -> +1 période de
        // frame de latence sur CHAQUE image.
        int n = recvmmsg(sock, msgs, VLEN, MSG_WAITFORONE, nullptr);
        if (n <= 0) {
            // Timeout : aucun paquet. Après 5 s -> signal de veille au helper.
            auto now = std::chrono::steady_clock::now();
            auto silent =
                std::chrono::duration_cast<std::chrono::seconds>(now - lastPacket)
                    .count();
            if (silent >= 5 && !slpSent) {
                int a = socket(AF_INET, SOCK_DGRAM, 0);
                if (a >= 0) {
                    struct sockaddr_in d = {};
                    d.sin_family = AF_INET;
                    d.sin_port = htons(5002);
                    inet_pton(AF_INET, "127.0.0.1", &d.sin_addr);
                    const char* m = "SLP_DETECTED";
                    sendto(a, m, strlen(m), 0, (struct sockaddr*)&d, sizeof(d));
                    close(a);
                    DEBUG_COUT << "💤 5 s sans paquet -> SLP_DETECTED\n";
                    slpSent = true;
                }
            }
            continue;
        }
        lastPacket = std::chrono::steady_clock::now();
        slpSent = false;

        for (int i = 0; i < n; ++i) {
            auto* h = reinterpret_cast<UDPFrameHeader*>(iovecs[i].iov_base);
            uint8_t* payload =
                (uint8_t*)iovecs[i].iov_base + sizeof(UDPFrameHeader);
            int plen = (int)msgs[i].msg_len - (int)sizeof(UDPFrameHeader);
            if (plen < 0) continue;

            // Début d'une nouvelle frame ? (id plus grand, ou grand écart = reset)
            if (h->frameId > curId || (curId - h->frameId) > 500) {
                if (curId != 0 && h->frameId > curId + 1)
                    stats.lostFrames.fetch_add(h->frameId - curId - 1);
                curId = h->frameId;
                chunks = 0;
                expected = h->totalChunks;
                curW = h->width;
                curH = h->height;
                curFirstNs = nowNs();
                published = false;
            }

            if (h->frameId != curId || published) continue; // chunk hors sujet

            size_t off = (size_t)h->chunkId * MAX_UDP_PAYLOAD;
            std::vector<uint8_t>& wb = mailbox.writeSlot().data;
            if (off + (size_t)plen <= wb.size()) {
                memcpy(wb.data() + off, payload, plen);
                chunks++;
            }

            // Frame complète -> on la publie (bascule de slot) et on passe à la suite
            if (expected > 0 && chunks >= expected) {
                bool dup = false;
                if (g_vstats) {
                    static uint64_t lastHash = 0;
                    const size_t sz = std::min((size_t)curW * curH * 3 / 2, wb.size());
                    const uint64_t hsh = sampledHash(wb.data(), sz);
                    dup = (lastHash != 0 && hsh == lastHash);
                    lastHash = hsh;
                    (dup ? stats.dupPublished : stats.freshPublished).fetch_add(1);
                }
                mailbox.publish(curW, curH, curId, curFirstNs, nowNs(), dup);
                stats.producedFrames.fetch_add(1);
                published = true;
            }
        }
    }

    close(sock);
}

// SIGTERM / SIGINT (rd-helper arrête le récepteur par SIGTERM) : sortie propre. Le chemin SDL le
// faisait déjà via SDL_QUIT ; sans SDL (sortie tuilée) il faut le faire soi-même.
static std::atomic<bool> g_stop{false};
static void onSignal(int) { g_stop.store(true); }

// ---------------------------------------------------------------------------
// --pattern N : mire NV12 pendant N secondes, sans réseau. Teste la sortie d'affichage seule :
// couleurs (barres Rec.709 100 %), rampe de gris, et une barre blanche qui défile (elle traverse
// la jonction des tuiles). Affiche les temps de rendu / vblank.
// ---------------------------------------------------------------------------
static int runPattern(DisplayOutput& out, int seconds) {
    int W = 0, H = 0;
    out.panelSize(W, H);
    out.setStreamSize(W, H);
    const size_t ySize = (size_t)W * H;
    std::vector<uint8_t> bg(ySize * 3 / 2), frame;

    // 8 barres (blanc, jaune, cyan, vert, magenta, rouge, bleu, noir) sur les 3/4 hauts.
    static const float rgb[8][3] = {{1, 1, 1}, {1, 1, 0}, {0, 1, 1}, {0, 1, 0},
                                    {1, 0, 1}, {1, 0, 0}, {0, 0, 1}, {0, 0, 0}};
    uint8_t* Y = bg.data();
    uint8_t* UV = bg.data() + ySize;
    auto clamp8 = [](float v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f); };
    const int barsH = (H * 3 / 4) & ~1;
    for (int x = 0; x < W; ++x) {
        const float* c = rgb[x * 8 / W];
        const float yn = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        const uint8_t y8 = clamp8(16 + 219 * yn);
        const uint8_t u8 = clamp8(128 + 224 * (c[2] - yn) / 1.8556f);
        const uint8_t v8 = clamp8(128 + 224 * (c[0] - yn) / 1.5748f);
        for (int y = 0; y < H; ++y) {
            if (y < barsH) {
                Y[(size_t)y * W + x] = y8;
                if ((y & 1) == 0 && (x & 1) == 0) {
                    UV[(size_t)(y / 2) * W + x] = u8;
                    UV[(size_t)(y / 2) * W + x + 1] = v8;
                }
            } else {  // rampe de gris, chroma neutre
                Y[(size_t)y * W + x] = clamp8(16 + 219.0f * x / (W - 1));
                if ((y & 1) == 0 && (x & 1) == 0) {
                    UV[(size_t)(y / 2) * W + x] = 128;
                    UV[(size_t)(y / 2) * W + x + 1] = 128;
                }
            }
        }
    }
    frame = bg;

    const int barW = 48;  // pair : la chroma NV12 est sous-échantillonnée 2x2
    int barX = -1;        // position actuelle de la barre blanche dans `frame`
    const int64_t tStart = nowNs();
    const int64_t tEnd = tStart + (int64_t)seconds * 1000000000LL;
    int64_t tSecond = nowNs(), sumRender = 0, sumPresent = 0;
    long frames = 0, inSecond = 0;
    int x = 0;
    while (nowNs() < tEnd && !g_stop.load()) {
        x = (x + 16) % (W - barW);
        x &= ~1;
        for (int y = 0; y < H; ++y) {              // efface l'ancienne barre, dessine la nouvelle
            uint8_t* row = frame.data() + (size_t)y * W;
            if (barX >= 0) memcpy(row + barX, bg.data() + (size_t)y * W + barX, barW);
            memset(row + x, 235, barW);
        }
        for (int y = 0; y < H / 2; ++y) {
            uint8_t* row = frame.data() + ySize + (size_t)y * W;
            if (barX >= 0) memcpy(row + barX, bg.data() + ySize + (size_t)y * W + barX, barW);
            for (int i = 0; i < barW; ++i) row[x + i] = 128;
        }
        barX = x;

        const int64_t t0 = nowNs();
        if (!out.render(frame.data(), W, H)) { fprintf(stderr, "render() n'a rien dessiné\n"); return 1; }
        const int64_t t1 = nowNs();
        out.present();  // bloque sur le vblank
        const int64_t t2 = nowNs();
        sumRender += t1 - t0;
        sumPresent += t2 - t1;
        ++frames;
        ++inSecond;
        if (t2 - tSecond >= 1000000000LL) {
            DEBUG_COUT << "[pattern] " << inSecond << " img/s\n";
            tSecond = t2;
            inSecond = 0;
        }
    }
    if (frames > 0)
        std::cout << "[pattern] " << frames << " images en " << (nowNs() - tStart) / 1e9
                  << " s | rendu moy "
                  << sumRender / 1e6 / frames << " ms | attente vblank moy "
                  << sumPresent / 1e6 / frames << " ms" << std::endl;
    return 0;
}

// ---------------------------------------------------------------------------
// MAIN = THREAD AFFICHAGE
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    int forcedW = 0, forcedH = 0;
    // Late-latch : actif par défaut (--no-latelatch pour le couper). Il est coupé par défaut sur une
    // dalle 5K (largeur >= 5000 px ; --latelatch pour le remettre) : sur l'iMac 27", l'horloge de la
    // dalle (~59,98 Hz) et celle de l'écran virtuel du Mac (60,00 Hz) battent toutes les ~55 s, et le
    // late-latch produit alors ~4,9 accrocs/s (une image répétée + une jetée) contre ~0,6 sans lui,
    // pour ~7 ms de latence en plus (mesuré avec --vstats, 71 s par réglage). Sur le 21,5" 4K
    // (4096x2304, sortie tuilée aussi) la même mesure n'a montré aucun effet nuisible du late-latch
    // (0,4 accroc/s avec une source régulière, contre 0,57 sans) : il y reste actif, pour ~7,7 ms de
    // latence en moins.
    bool lateLatch = true;
    bool forceLateLatch = false; // --latelatch
    bool doubleBuffer = true;    // --triple-buffer pour revenir au défaut SDL
    if (const char* e = getenv("RD_NET_CPU")) g_netCpu = atoi(e);
    if (const char* e = getenv("RD_DISPLAY_CPU")) g_displayCpu = atoi(e);
    if (const char* e = getenv("RD_VSTATS")) g_vstats = atoi(e) > 0;
    int patternSeconds = 0;     // --pattern N : mire de test pendant N s, sans réseau
    bool blankMode = false;      // --blank : éteint la dalle tuilée et attend SIGTERM (veille)
    // --output sdl|tiled|auto (ou RD_OUTPUT) : auto = tuilée si la dalle est tuilée, SDL sinon.
    OutputKind outputKind = parseOutputKind(getenv("RD_OUTPUT"));
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--debug") == 0)
            isDebugMode = true;
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc)
            forcedW = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc)
            forcedH = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-latelatch") == 0)
            lateLatch = false;
        else if (strcmp(argv[i], "--latelatch") == 0)
            forceLateLatch = true;
        else if (strcmp(argv[i], "--triple-buffer") == 0)
            doubleBuffer = false;
        else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc)
            outputKind = parseOutputKind(argv[++i]);
        else if (strcmp(argv[i], "--pattern") == 0 && i + 1 < argc)
            patternSeconds = atoi(argv[++i]);
        else if (strcmp(argv[i], "--blank") == 0)
            blankMode = true;
        else if (strcmp(argv[i], "--vstats") == 0)
            g_vstats = true;
        else if (strcmp(argv[i], "--net-cpu") == 0 && i + 1 < argc)
            g_netCpu = atoi(argv[++i]);
        else if (strcmp(argv[i], "--display-cpu") == 0 && i + 1 < argc)
            g_displayCpu = atoi(argv[++i]);
    }
    const bool followStream = (forcedW <= 0 || forcedH <= 0);

    std::ios_base::sync_with_stdio(false);

    // --blank : veille. Pas de réseau, pas de rendu : on éteint la dalle tuilée en gardant le DRM
    // master jusqu'à SIGTERM (voir blankTiledPanel). Code 2 = pas possible -> le helper retombe
    // sur fbN/blank.
    if (blankMode) {
        signal(SIGTERM, onSignal);
        signal(SIGINT, onSignal);
        return blankTiledPanel(g_stop);
    }

    // L'affichage vit derrière DisplayOutput (SDL, ou KMS tuilé pour les dalles tuilées) : voir
    // display_output.h. Ici on ne sait pas lequel on a.
    auto out = openDisplayOutput(outputKind, forcedW, forcedH, followStream, doubleBuffer);
    if (!out) return 1;
    {
        int panelW = 0, panelH = 0;
        out->panelSize(panelW, panelH);
        if (forceLateLatch) lateLatch = true;
        else if (panelW >= 5000) lateLatch = false;
    }
    // Après l'ouverture : SDL_Init a posé son propre gestionnaire, on reprend la main.
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    if (patternSeconds > 0) return runPattern(*out, patternSeconds);

    int texW = 0, texH = 0;

    // --- Pacing "late-latch" ---------------------------------------------------
    // Idée : au lieu de prendre la frame dès que le vblank précédent est passé
    // (elle vieillirait ~16 ms avant d'être scannée), on dort jusqu'à
    // (prochain vblank - budget) puis on prend la frame LA PLUS FRAÎCHE, on la
    // rend et on la présente juste à temps. `budget` = durée de rendu + marge,
    // ajustée en continu : plus tôt si on rate un vblank, plus tard si on a trop
    // de marge. Repose sur : RenderPresent (double buffer + vsync) revient au
    // vblank. Si ce n'est pas le cas (Present non bloquant), on désactive.
    double nominalPeriodNs =
        1e9 / (out->refreshHz() > 0 ? out->refreshHz() : 60);
    double periodNs = nominalPeriodNs;  // affiné par mesure
    int64_t lastFlipNs = 0;             // instant où le dernier Present est revenu
    double budgetNs = 5.0e6;            // avance sur le vblank (départ prudent)
    int noBlockStreak = 0;
    bool waited = false;                // déjà dormi pour ce vblank ?
    int64_t wakeNs = 0;

    // (Re)configure la sortie quand la définition du flux change.
    auto applyStreamResolution = [&](int w, int h) {
        if (out->setStreamSize(w, h)) {
            // Le modeset casse la phase vblank : on repart de zéro.
            const double hz = out->refreshHz();
            nominalPeriodNs = 1e9 / (hz > 0 ? hz : 60);
            periodNs = nominalPeriodNs;
            lastFlipNs = 0;
            budgetNs = 5.0e6;
            noBlockStreak = 0;
        }
        texW = w;
        texH = h;
    };

    // --- Démarrage du thread réseau ---
    FrameMailbox mailbox;
    Stats stats;
    std::atomic<bool> running{true};
    std::thread net(networkThread, std::ref(mailbox), std::ref(stats),
                    std::ref(running));

    pinThread(g_displayCpu, 20, "display");
    DEBUG_COUT << "🚀 Receiver multithread prêt.\n";

    auto lastLog = std::chrono::steady_clock::now();
    uint32_t displayedFps = 0;
    // --vstats : issue de chaque présentation (voir la ligne [VS])
    uint32_t vsShownNew = 0, vsShownDup = 0, vsStale = 0, vsHitches = 0, vsMaxGap = 0;

    // Accumulateur de mesures de latence (moyenne + max sur 1 s, en ms).
    struct Acc {
        double sum = 0, mx = 0;
        uint32_t n = 0;
        void add(double v) { sum += v; if (v > mx) mx = v; ++n; }
        double avg() const { return n ? sum / n : 0.0; }
        void reset() { sum = mx = 0; n = 0; }
    };
    Acc aWire, aMailbox, aRender, aPresent, aTotal;

    DEBUG_COUT << "⏱️  late-latch: " << (lateLatch ? "ON" : "OFF")
               << " | double buffer: " << (doubleBuffer ? "ON" : "OFF") << "\n";

    while (running) {
        if (!out->pollEvents() || g_stop.load()) running = false;

        // --- late-latch : on dort jusqu'à (prochain vblank - budget) ---
        // Projection du vblank à partir du dernier retour de Present, puis
        // `waited` évite de redormir tant qu'on n'a pas présenté une frame.
        if (lateLatch && lastFlipNs != 0 && !waited) {
            const int64_t now = nowNs();
            const int64_t k = (int64_t)((now - lastFlipNs) / periodNs) + 1;
            const int64_t nextV = lastFlipNs + (int64_t)(k * periodNs);
            wakeNs = nextV - (int64_t)budgetNs;
            if (wakeNs > now) {
                std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
                    std::chrono::nanoseconds(wakeNs)));
            }
            waited = true;
        }

        if (mailbox.tryAcquire()) {
            const int64_t tAcq = nowNs();
            FrameMailbox::Slot& slot = mailbox.readSlot();

            if (slot.w != texW || slot.h != texH)
                applyStreamResolution(slot.w, slot.h);

            if (out->render(slot.data.data(), texW, texH)) {
                const int64_t tBefore = nowNs();
                out->present(); // <-- bloque sur le vblank
                const int64_t tDone = nowNs();
                displayedFps++;

                // --- mesures : où part le temps entre la 1re donnée reçue et le flip ---
                aWire.add((slot.tPublishNs - slot.tFirstNs) / 1e6);   // réseau + réassemblage
                aMailbox.add((tAcq - slot.tPublishNs) / 1e6);          // attente en boîte
                aRender.add((tBefore - tAcq) / 1e6);                   // upload + rendu CPU
                aPresent.add((tDone - tBefore) / 1e6);                 // attente vblank
                aTotal.add((tDone - slot.tFirstNs) / 1e6);             // total

                // --- suivi de phase vblank + contrôleur du budget ---
                const int64_t blockNs = tDone - tBefore;
                if (lastFlipNs != 0) {
                    const double interval = (double)(tDone - lastFlipNs);
                    if (interval > 0.85 * nominalPeriodNs &&
                        interval < 1.15 * nominalPeriodNs)
                        periodNs = 0.98 * periodNs + 0.02 * interval;
                }
                if (g_vstats) {
                    // Combien de vsyncs depuis la présentation précédente : 1 = régulier ; 2 ou plus =
                    // l'écran a gardé l'image précédente (vsyncs sans image neuve).
                    (slot.dup ? vsShownDup : vsShownNew)++;
                    if (lastFlipNs != 0) {
                        const long p = std::lround((double)(tDone - lastFlipNs) / periodNs);
                        if (p >= 2) {
                            vsStale += (uint32_t)(p - 1);
                            ++vsHitches;
                            if ((uint32_t)p > vsMaxGap) vsMaxGap = (uint32_t)p;
                        }
                    }
                }
                lastFlipNs = tDone;
                waited = false;

                if (lateLatch) {
                    // Garde-fou : Present qui ne bloque jamais (pas de vsync réel)
                    // alors que le budget est déjà au maximum -> pacing impossible.
                    if (blockNs < 500000 && budgetNs >= 0.79 * periodNs) {
                        if (++noBlockStreak >= 30) {
                            lateLatch = false;
                            DEBUG_COUT << "⚠️ Present ne bloque pas sur le vblank : "
                                          "late-latch désactivé.\n";
                        }
                    } else {
                        noBlockStreak = 0;
                    }

                    // On n'apprend que des frames réellement servies "à l'heure".
                    const bool onSchedule = wakeNs != 0 && (tAcq - wakeNs) < 1000000;
                    if (onSchedule) {
                        const double cap = 0.8 * periodNs;
                        if ((double)blockNs > cap) {
                            // vblank raté (flip repoussé d'une période) : plus de marge
                            budgetNs = std::min(budgetNs + 1.5e6, cap);
                        } else {
                            // viser ~2 ms de marge entre fin de rendu et vblank
                            budgetNs -= 0.05 * ((double)blockNs - 2.0e6);
                            if (budgetNs < 2.5e6) budgetNs = 2.5e6;
                            if (budgetNs > cap) budgetNs = cap;
                        }
                    }
                }
            }
        } else {
            out->idle(); // pas de frame neuve : on rend la main brièvement
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastLog)
                .count() >= 1000) {
            DEBUG_COUT << "[RX] Affichées: " << displayedFps
                       << " | Produites: " << stats.producedFrames.exchange(0)
                       << " | Drain: " << stats.drainEvents.exchange(0)
                       << " | Pertes: " << stats.lostFrames.exchange(0)
                       << " | Buffer max: "
                       << (stats.maxQueueBytes.exchange(0) / 1048576.0) << " MB\n";
            if (aTotal.n > 0) {
                char buf[256];
                snprintf(buf, sizeof(buf),
                         "[LAT ms moy(max)] réseau %.1f(%.1f) | boîte %.1f(%.1f) | "
                         "rendu %.1f(%.1f) | vblank %.1f(%.1f) | TOTAL %.1f(%.1f)"
                         " | budget %.1f",
                         aWire.avg(), aWire.mx, aMailbox.avg(), aMailbox.mx,
                         aRender.avg(), aRender.mx, aPresent.avg(), aPresent.mx,
                         aTotal.avg(), aTotal.mx, budgetNs / 1e6);
                DEBUG_COUT << buf << "\n";
            }
            if (g_vstats) {
                uint32_t supAll = 0, supReal = 0;
                mailbox.takeSuperseded(supAll, supReal);
                char vb[256];
                snprintf(vb, sizeof(vb),
                         "[VS] source: neuves %u doublons %u | affichées: neuves %u doublons %u | "
                         "vsyncs sans image neuve %u (accrocs %u, max %u périodes) | "
                         "écartées: neuves %u doublons %u",
                         stats.freshPublished.exchange(0), stats.dupPublished.exchange(0),
                         vsShownNew, vsShownDup, vsStale, vsHitches, vsMaxGap, supReal,
                         supAll - supReal);
                DEBUG_COUT << vb << "\n";
                vsShownNew = vsShownDup = vsStale = vsHitches = vsMaxGap = 0;
            }
            aWire.reset(); aMailbox.reset(); aRender.reset();
            aPresent.reset(); aTotal.reset();
            displayedFps = 0;
            lastLog = now;
        }
    }

    running = false;
    if (net.joinable()) net.join();

    out.reset();  // ferme l'affichage (après la fin du thread réseau)
    return 0;
}
