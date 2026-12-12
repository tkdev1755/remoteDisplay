// Sortie KMS directe pour les dalles TUILÉES (iMac 5K / 4K Retina avec un amdgpu patché, voir
// ../image/kernel-patches). Le noyau expose alors la dalle en plusieurs connecteurs (une tuile
// chacun, propriété TILE) ; SDL ne sait en piloter qu'un. Ici :
//   - un CRTC par tuile, tous alimentés par UN SEUL framebuffer de la dalle entière (chaque plan
//     primaire lit le framebuffer à l'offset de sa tuile) ;
//   - un seul `atomic commit` bascule toutes les tuiles : elles changent d'image au même vblank
//     (mesuré par tools/tiletest : écart < 20 us) ;
//   - le NV12 est converti en RGB par le GPU (GLES 3 sur GBM/EGL, sans surface) dans le
//     framebuffer, avec la même matrice Rec.709 que le chemin SDL.
//
// Contrat de DisplayOutput : render() ne bloque pas, present() bloque jusqu'au vblank (on attend
// les événements de page-flip des tuiles).
#include "display_output.h"
#include "receiver_log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

struct Tile {
    uint32_t connId = 0, crtcId = 0, planeId = 0, modeBlob = 0;
    uint32_t origFb = 0;  // framebuffer de la console (fbcon) avant notre modeset, 0 = inconnu
    int crtcIdx = -1;
    int hLoc = 0, vLoc = 0, w = 0, h = 0;  // propriété TILE du connecteur
    drmModeModeInfo mode{};
    uint32_t pConnCrtc = 0, pCrtcMode = 0, pCrtcActive = 0;
    uint32_t pFb = 0, pPlaneCrtc = 0, pSx = 0, pSy = 0, pSw = 0, pSh = 0;
    uint32_t pCx = 0, pCy = 0, pCw = 0, pCh = 0;
};

struct Layout {
    std::vector<Tile> tiles;
    int group = -1, nh = 0, nv = 0, panelW = 0, panelH = 0;
};

uint32_t findProp(int fd, uint32_t obj, uint32_t type, const char* name,
                  uint64_t* value = nullptr) {
    drmModeObjectProperties* pr = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;
    if (!pr) return 0;
    for (uint32_t i = 0; i < pr->count_props && !id; i++) {
        drmModePropertyRes* p = drmModeGetProperty(fd, pr->props[i]);
        if (p && !strcmp(p->name, name)) {
            id = p->prop_id;
            if (value) *value = pr->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(pr);
    return id;
}

// Lit la topologie de tuiles exposée par le noyau (connecteurs connectés portant TILE). Ne demande
// pas le DRM master. Vrai s'il y a au moins 2 tuiles d'un même groupe.
bool probeTiles(int fd, Layout& out) {
    out = Layout();
    drmModeRes* res = drmModeGetResources(fd);
    if (!res) return false;
    for (int c = 0; c < res->count_connectors; c++) {
        drmModeConnector* cn = drmModeGetConnector(fd, res->connectors[c]);
        if (!cn) continue;
        uint64_t blobId = 0;
        uint32_t pid = findProp(fd, cn->connector_id, DRM_MODE_OBJECT_CONNECTOR, "TILE", &blobId);
        drmModePropertyBlobRes* blob = (pid && blobId) ? drmModeGetPropertyBlob(fd, blobId) : nullptr;
        if (cn->connection == DRM_MODE_CONNECTED && blob) {
            char buf[128] = {0};
            memcpy(buf, blob->data, blob->length < 127 ? blob->length : 127);
            int gid, single, nh, nv, hl, vl, tw, th;
            if (sscanf(buf, "%d:%d:%d:%d:%d:%d:%d:%d", &gid, &single, &nh, &nv, &hl, &vl, &tw,
                       &th) == 8 &&
                (out.group < 0 || gid == out.group)) {
                Tile t;
                t.connId = cn->connector_id;
                t.hLoc = hl; t.vLoc = vl; t.w = tw; t.h = th;
                bool found = false;
                for (int m = 0; m < cn->count_modes; m++) {
                    const drmModeModeInfo& mi = cn->modes[m];
                    if (mi.hdisplay == tw && mi.vdisplay == th && (!found || mi.vrefresh == 60)) {
                        t.mode = mi;
                        found = true;
                    }
                }
                if (found) {
                    out.group = gid; out.nh = nh; out.nv = nv;
                    out.tiles.push_back(t);
                }
            }
        }
        if (blob) drmModeFreePropertyBlob(blob);
        drmModeFreeConnector(cn);
    }
    drmModeFreeResources(res);
    if (out.tiles.size() < 2 || (int)out.tiles.size() != out.nh * out.nv) return false;
    out.panelW = out.nh * out.tiles[0].w;
    out.panelH = out.nv * out.tiles[0].h;
    return true;
}

// Ouvre le premier /dev/dri/cardN dont une dalle est tuilée. -1 si aucun.
int openTiledDevice(Layout& layout) {
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = ::open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (probeTiles(fd, layout)) return fd;
        ::close(fd);
    }
    return -1;
}

const char* kVertexShader = R"(#version 300 es
out vec2 uv;
void main() {
    vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// NV12 (limited range) -> RGB, Rec.709 : même matrice que SDL_YUV_CONVERSION_BT709.
const char* kFragmentShader = R"(#version 300 es
precision highp float;
in vec2 uv;
out vec4 color;
uniform sampler2D texY;
uniform sampler2D texUV;
void main() {
    float y = texture(texY, uv).r;
    vec2 c = texture(texUV, uv).rg;
    vec3 yuv = vec3(y - 0.0627451017856598, c.x - 0.501960813999176, c.y - 0.501960813999176);
    const mat3 m = mat3(1.1644, 1.1644, 1.1644,
                        0.0,   -0.2132, 2.1124,
                        1.7927, -0.5329, 0.0);
    color = vec4(clamp(m * yuv, 0.0, 1.0), 1.0);
}
)";

class TiledKmsOutput : public DisplayOutput {
public:
    ~TiledKmsOutput() override { teardown(); }

    bool open(int /*forcedW*/, int /*forcedH*/, bool /*followStream*/,
              bool /*doubleBuffer*/) override {
        fd_ = openTiledDevice(layout_);
        if (fd_ < 0) {
            DEBUG_COUT << "❌ [tuiles] aucune dalle tuilée trouvée\n";
            return false;
        }
        if (drmSetClientCap(fd_, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
            drmSetClientCap(fd_, DRM_CLIENT_CAP_ATOMIC, 1)) {
            DEBUG_COUT << "❌ [tuiles] KMS atomique indisponible\n";
            return false;
        }
        if (drmSetMaster(fd_)) {
            DEBUG_COUT << "❌ [tuiles] DRM master : " << strerror(errno) << "\n";
            return false;
        }
        W_ = layout_.panelW;
        H_ = layout_.panelH;
        if (!assignHardware() || !initGl() || !initBuffers() || !initShader() || !modeset())
            return false;

        const drmModeModeInfo& m = layout_.tiles[0].mode;
        refresh_ = m.vtotal && m.htotal ? m.clock * 1000.0 / ((double)m.htotal * m.vtotal) : 60.0;
        DEBUG_COUT << "🖥️  Mode retenu : " << W_ << "x" << H_ << " @ " << refresh_ << "Hz ("
                   << layout_.tiles.size() << " tuiles de " << layout_.tiles[0].w << "x"
                   << layout_.tiles[0].h << ")\n";
        return true;
    }

    // Éteint les tuiles sans rien afficher : ACTIVE=0, plans et connecteurs détachés, un seul
    // commit. Le master reste tenu jusqu'à la destruction de l'objet.
    bool blankPanel() {
        fd_ = openTiledDevice(layout_);
        if (fd_ < 0) {
            DEBUG_COUT << "❌ [tuiles] aucune dalle tuilée trouvée\n";
            return false;
        }
        if (drmSetClientCap(fd_, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
            drmSetClientCap(fd_, DRM_CLIENT_CAP_ATOMIC, 1)) {
            DEBUG_COUT << "❌ [tuiles] KMS atomique indisponible\n";
            return false;
        }
        if (drmSetMaster(fd_)) {
            DEBUG_COUT << "❌ [tuiles] DRM master : " << strerror(errno) << "\n";
            return false;
        }
        if (!assignHardware()) return false;
        drmModeAtomicReq* rq = drmModeAtomicAlloc();
        for (const Tile& t : layout_.tiles) {
            drmModeAtomicAddProperty(rq, t.planeId, t.pFb, 0);
            drmModeAtomicAddProperty(rq, t.planeId, t.pPlaneCrtc, 0);
            drmModeAtomicAddProperty(rq, t.connId, t.pConnCrtc, 0);
            drmModeAtomicAddProperty(rq, t.crtcId, t.pCrtcActive, 0);
            drmModeAtomicAddProperty(rq, t.crtcId, t.pCrtcMode, 0);
        }
        int ret = drmModeAtomicCommit(fd_, rq, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        drmModeAtomicFree(rq);
        if (ret) {
            DEBUG_COUT << "❌ [tuiles] extinction atomique : " << strerror(errno) << "\n";
            return false;
        }
        return true;  // modeDone_ reste faux : à la sortie on ne remet pas de framebuffer
    }

    double refreshHz() const override { return refresh_; }
    void panelSize(int& w, int& h) const override { w = W_; h = H_; }

    // Le mode de la dalle ne change jamais : seules la texture et la géométrie suivent le flux.
    bool setStreamSize(int w, int h) override {
        streamW_ = w;
        streamH_ = h;
        if (w <= W_ && h <= H_) {
            dstX_ = (W_ - w) / 2; dstY_ = (H_ - h) / 2; dstW_ = w; dstH_ = h;
        } else {
            dstX_ = 0; dstY_ = 0; dstW_ = W_; dstH_ = H_;
        }
        fullCover_ = (w == W_ && h == H_);
        const bool match = fullCover_;
        if (match) {
            DEBUG_COUT << "✅ Flux " << w << "x" << h << " == dalle : 1:1 plein écran.\n";
        } else if (w <= W_ && h <= H_) {
            DEBUG_COUT << "ℹ️ Flux " << w << "x" << h << " < dalle : 1:1 centré.\n";
        } else {
            DEBUG_COUT << "⚠️ Flux " << w << "x" << h << " > dalle : réduction.\n";
        }

        if (texY_) glDeleteTextures(1, &texY_);
        if (texUV_) glDeleteTextures(1, &texUV_);
        const GLint filter = match ? GL_NEAREST : GL_LINEAR;   // comme SDL_HINT_RENDER_SCALE_QUALITY
        auto make = [&](GLuint& tex, GLenum fmt, int tw, int th) {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexStorage2D(GL_TEXTURE_2D, 1, fmt, tw, th);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        };
        glActiveTexture(GL_TEXTURE0);
        make(texY_, GL_R8, w, h);
        glActiveTexture(GL_TEXTURE1);
        make(texUV_, GL_RG8, (w + 1) / 2, (h + 1) / 2);
        return false;
    }

    bool render(const uint8_t* nv12, int /*w*/, int /*h*/) override {
        if (!texY_ || !texUV_) return false;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texY_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, streamW_, streamH_, GL_RED, GL_UNSIGNED_BYTE, nv12);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texUV_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (streamW_ + 1) / 2, (streamH_ + 1) / 2, GL_RG,
                        GL_UNSIGNED_BYTE, nv12 + (size_t)streamW_ * streamH_);

        glBindFramebuffer(GL_FRAMEBUFFER, buf_[back_].fbo);
        if (!fullCover_) {  // bandes noires : on garde le clear (comme le chemin SDL)
            glViewport(0, 0, W_, H_);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glViewport(dstX_, dstY_, dstW_, dstH_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();  // le GPU doit avoir fini avant que l'écran lise le tampon
        return true;
    }

    void present() override {
        drmModeAtomicReq* rq = drmModeAtomicAlloc();
        for (const Tile& t : layout_.tiles) drmModeAtomicAddProperty(rq, t.planeId, t.pFb, buf_[back_].fbId);
        pending_ = (int)layout_.tiles.size();
        int ret = drmModeAtomicCommit(fd_, rq, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, this);
        if (ret && errno == EBUSY) {          // un flip précédent n'est pas fini : on l'attend
            waitFlips();
            pending_ = (int)layout_.tiles.size();
            ret = drmModeAtomicCommit(fd_, rq, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, this);
        }
        drmModeAtomicFree(rq);
        if (ret) {
            logError("atomic commit", errno);
            pending_ = 0;
            usleep(2000);  // évite de tourner à vide si le noyau refuse tout
            return;
        }
        waitFlips();                          // <-- bloque jusqu'au vblank
        std::swap(front_, back_);
    }

    bool pollEvents() override { return true; }
    void idle() override { usleep(1000); }

private:
    struct Buffer {
        gbm_bo* bo = nullptr;
        uint32_t fbId = 0;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint tex = 0, fbo = 0;
    };

    static void onFlip(int, unsigned int, unsigned int, unsigned int, unsigned int, void* data) {
        static_cast<TiledKmsOutput*>(data)->pending_--;
    }

    void waitFlips() {
        drmEventContext ctx{};
        ctx.version = 3;
        ctx.page_flip_handler2 = onFlip;
        while (pending_ > 0) {
            pollfd pf = {fd_, POLLIN, 0};
            const int pr = poll(&pf, 1, 500);
            if (pr < 0 && errno == EINTR) continue;  // un signal (SIGTERM) : l'événement viendra
            if (pr <= 0) {
                logError("attente du page-flip", ETIMEDOUT);
                pending_ = 0;
                return;
            }
            drmHandleEvent(fd_, &ctx);
        }
    }

    void logError(const char* what, int err) {
        // Un noyau qui refuse tout ferait des milliers de lignes par seconde : on en garde 1 sur 120.
        if ((errCount_++ % 120) == 0)
            DEBUG_COUT << "❌ [tuiles] " << what << " : " << strerror(err) << " (x" << errCount_ << ")\n";
    }

    bool assignHardware() {
        drmModeRes* res = drmModeGetResources(fd_);
        drmModePlaneRes* pres = drmModeGetPlaneResources(fd_);
        if (!res || !pres) return false;
        std::vector<int> usedCrtc;
        for (Tile& t : layout_.tiles) {
            drmModeConnector* cn = drmModeGetConnector(fd_, t.connId);
            uint32_t encId = cn && cn->encoder_id ? cn->encoder_id : (cn && cn->count_encoders ? cn->encoders[0] : 0);
            drmModeEncoder* en = encId ? drmModeGetEncoder(fd_, encId) : nullptr;
            int idx = -1;
            if (en && en->crtc_id)
                for (int k = 0; k < res->count_crtcs; k++)
                    if (res->crtcs[k] == en->crtc_id) idx = k;
            if (idx < 0 && en)
                for (int k = 0; k < res->count_crtcs && idx < 0; k++) {
                    bool used = false;
                    for (int u : usedCrtc) used |= (u == k);
                    if (!used && (en->possible_crtcs & (1u << k))) idx = k;
                }
            drmModeFreeEncoder(en);
            drmModeFreeConnector(cn);
            if (idx < 0) { DEBUG_COUT << "❌ [tuiles] pas de CRTC pour le connecteur " << t.connId << "\n"; return false; }
            usedCrtc.push_back(idx);
            t.crtcIdx = idx;
            t.crtcId = res->crtcs[idx];
            for (uint32_t p = 0; p < pres->count_planes && !t.planeId; p++) {
                drmModePlane* pl = drmModeGetPlane(fd_, pres->planes[p]);
                uint64_t type = 0;
                findProp(fd_, pres->planes[p], DRM_MODE_OBJECT_PLANE, "type", &type);
                if (pl && (pl->possible_crtcs & (1u << idx)) && type == DRM_PLANE_TYPE_PRIMARY) {
                    t.planeId = pl->plane_id;
                    // Seulement si ce plan alimente déjà ce CRTC : c'est la console du noyau.
                    if (pl->crtc_id == t.crtcId) t.origFb = pl->fb_id;
                }
                drmModeFreePlane(pl);
            }
            if (!t.planeId) { DEBUG_COUT << "❌ [tuiles] pas de plan primaire pour le CRTC " << t.crtcId << "\n"; return false; }
            t.pConnCrtc = findProp(fd_, t.connId, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
            t.pCrtcMode = findProp(fd_, t.crtcId, DRM_MODE_OBJECT_CRTC, "MODE_ID");
            t.pCrtcActive = findProp(fd_, t.crtcId, DRM_MODE_OBJECT_CRTC, "ACTIVE");
            t.pFb = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "FB_ID");
            t.pPlaneCrtc = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
            t.pSx = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "SRC_X");
            t.pSy = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "SRC_Y");
            t.pSw = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "SRC_W");
            t.pSh = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "SRC_H");
            t.pCx = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "CRTC_X");
            t.pCy = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
            t.pCw = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "CRTC_W");
            t.pCh = findProp(fd_, t.planeId, DRM_MODE_OBJECT_PLANE, "CRTC_H");
            if (drmModeCreatePropertyBlob(fd_, &t.mode, sizeof t.mode, &t.modeBlob)) return false;
        }
        drmModeFreePlaneResources(pres);
        drmModeFreeResources(res);
        return true;
    }

    bool initGl() {
        gbm_ = gbm_create_device(fd_);
        if (!gbm_) { DEBUG_COUT << "❌ [tuiles] gbm_create_device\n"; return false; }
        auto getPlatformDisplay =
            (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        dpy_ = getPlatformDisplay ? getPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm_, nullptr)
                                  : eglGetDisplay((EGLNativeDisplayType)gbm_);
        EGLint maj, min;
        if (dpy_ == EGL_NO_DISPLAY || !eglInitialize(dpy_, &maj, &min)) {
            DEBUG_COUT << "❌ [tuiles] EGL indisponible\n";
            return false;
        }
        eglBindAPI(EGL_OPENGL_ES_API);
        const char* ext = eglQueryString(dpy_, EGL_EXTENSIONS);
        if (!ext || !strstr(ext, "EGL_KHR_surfaceless_context") || !strstr(ext, "EGL_KHR_image_base")) {
            DEBUG_COUT << "❌ [tuiles] EGL sans surfaceless_context / image_base\n";
            return false;
        }
        const EGLint cfgAttr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
        EGLConfig cfg;
        EGLint n = 0;
        if (!eglChooseConfig(dpy_, cfgAttr, &cfg, 1, &n) || n < 1) {
            DEBUG_COUT << "❌ [tuiles] pas de config EGL GLES3\n";
            return false;
        }
        const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx_ = eglCreateContext(dpy_, cfg, EGL_NO_CONTEXT, ctxAttr);
        if (ctx_ == EGL_NO_CONTEXT || !eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx_)) {
            DEBUG_COUT << "❌ [tuiles] contexte EGL\n";
            return false;
        }
        createImage_ = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        destroyImage_ = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        imageTargetTexture_ =
            (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        if (!createImage_ || !destroyImage_ || !imageTargetTexture_) {
            DEBUG_COUT << "❌ [tuiles] extensions EGL image manquantes\n";
            return false;
        }
        DEBUG_COUT << "🎨 [tuiles] GL " << glGetString(GL_VERSION) << " | " << glGetString(GL_RENDERER) << "\n";
        return true;
    }

    bool initBuffers() {
        for (Buffer& b : buf_) {
            b.bo = gbm_bo_create(gbm_, W_, H_, GBM_FORMAT_XRGB8888,
                                 GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
            if (!b.bo) { DEBUG_COUT << "❌ [tuiles] gbm_bo_create " << W_ << "x" << H_ << "\n"; return false; }
            uint32_t handles[4] = {gbm_bo_get_handle(b.bo).u32}, pitches[4] = {gbm_bo_get_stride(b.bo)},
                     offsets[4] = {0};
            if (drmModeAddFB2(fd_, W_, H_, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &b.fbId, 0)) {
                DEBUG_COUT << "❌ [tuiles] AddFB2 : " << strerror(errno) << "\n";
                return false;
            }
            b.image = createImage_(dpy_, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR, (EGLClientBuffer)b.bo, nullptr);
            if (b.image == EGL_NO_IMAGE_KHR) { DEBUG_COUT << "❌ [tuiles] eglCreateImage du tampon\n"; return false; }
            glGenTextures(1, &b.tex);
            glBindTexture(GL_TEXTURE_2D, b.tex);
            imageTargetTexture_(GL_TEXTURE_2D, b.image);
            glGenFramebuffers(1, &b.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, b.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b.tex, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                DEBUG_COUT << "❌ [tuiles] framebuffer GL incomplet\n";
                return false;
            }
        }
        return true;
    }

    static GLuint compile(GLenum type, const char* src) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512] = {0};
            glGetShaderInfoLog(s, sizeof log, nullptr, log);
            DEBUG_COUT << "❌ [tuiles] shader : " << log << "\n";
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    bool initShader() {
        GLuint vs = compile(GL_VERTEX_SHADER, kVertexShader), fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
        if (!vs || !fs) return false;
        prog_ = glCreateProgram();
        glAttachShader(prog_, vs);
        glAttachShader(prog_, fs);
        glLinkProgram(prog_);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(prog_, GL_LINK_STATUS, &ok);
        if (!ok) { DEBUG_COUT << "❌ [tuiles] édition de liens du shader\n"; return false; }
        glUseProgram(prog_);
        glUniform1i(glGetUniformLocation(prog_, "texY"), 0);
        glUniform1i(glGetUniformLocation(prog_, "texUV"), 1);
        glGenVertexArrays(1, &vao_);
        glBindVertexArray(vao_);
        return true;
    }

    // Premier modeset : tampon noir, un seul commit pour toutes les tuiles.
    bool modeset() {
        glBindFramebuffer(GL_FRAMEBUFFER, buf_[0].fbo);
        glViewport(0, 0, W_, H_);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        drmModeAtomicReq* rq = drmModeAtomicAlloc();
        for (const Tile& t : layout_.tiles) {
            drmModeAtomicAddProperty(rq, t.connId, t.pConnCrtc, t.crtcId);
            drmModeAtomicAddProperty(rq, t.crtcId, t.pCrtcMode, t.modeBlob);
            drmModeAtomicAddProperty(rq, t.crtcId, t.pCrtcActive, 1);
            drmModeAtomicAddProperty(rq, t.planeId, t.pFb, buf_[0].fbId);
            drmModeAtomicAddProperty(rq, t.planeId, t.pPlaneCrtc, t.crtcId);
            drmModeAtomicAddProperty(rq, t.planeId, t.pSx, (uint64_t)(t.hLoc * t.w) << 16);
            drmModeAtomicAddProperty(rq, t.planeId, t.pSy, (uint64_t)(t.vLoc * t.h) << 16);
            drmModeAtomicAddProperty(rq, t.planeId, t.pSw, (uint64_t)t.w << 16);
            drmModeAtomicAddProperty(rq, t.planeId, t.pSh, (uint64_t)t.h << 16);
            drmModeAtomicAddProperty(rq, t.planeId, t.pCx, 0);
            drmModeAtomicAddProperty(rq, t.planeId, t.pCy, 0);
            drmModeAtomicAddProperty(rq, t.planeId, t.pCw, t.w);
            drmModeAtomicAddProperty(rq, t.planeId, t.pCh, t.h);
        }
        int ret = drmModeAtomicCommit(fd_, rq, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        drmModeAtomicFree(rq);
        if (ret) {
            DEBUG_COUT << "❌ [tuiles] modeset atomique : " << strerror(errno) << "\n";
            return false;
        }
        front_ = 0;
        back_ = 1;
        modeDone_ = true;
        return true;
    }

    // Rend la dalle à la console du noyau SANS modeset : on remet sur chaque plan le framebuffer
    // que fbcon affichait avant nous (même mode, même rectangle source -> simple changement
    // de FB_ID). Sans cela, supprimer nos framebuffers (RmFB / close) éteint les CRTC, puis le
    // noyau refait un modeset complet des deux tuiles, et l'entraînement du lien de la seconde
    // tuile échoue parfois pendant plusieurs secondes (écran en mode dégradé).
    void handBackToConsole() {
        if (!modeDone_ || fd_ < 0) return;
        drmModeAtomicReq* rq = drmModeAtomicAlloc();
        int n = 0;
        for (const Tile& t : layout_.tiles)
            if (t.origFb) {
                drmModeAtomicAddProperty(rq, t.planeId, t.pFb, t.origFb);
                n++;
            }
        if (n == (int)layout_.tiles.size()) {
            // Commit synchrone, sans ALLOW_MODESET : s'il fallait un modeset, il est refusé
            // et on retombe sur le comportement précédent.
            if (drmModeAtomicCommit(fd_, rq, 0, nullptr) == 0)
                DEBUG_COUT << "🖥️  [tuiles] console rendue au noyau sans modeset\n";
            else
                DEBUG_COUT << "⚠️  [tuiles] retour console sans modeset refusé : " << strerror(errno) << "\n";
        } else {
            DEBUG_COUT << "⚠️  [tuiles] framebuffer de la console inconnu : retour avec modeset\n";
        }
        drmModeAtomicFree(rq);
        modeDone_ = false;
    }

    void teardown() {
        handBackToConsole();
        if (dpy_ != EGL_NO_DISPLAY && ctx_ != EGL_NO_CONTEXT) {
            eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx_);
            if (texY_) glDeleteTextures(1, &texY_);
            if (texUV_) glDeleteTextures(1, &texUV_);
            if (prog_) glDeleteProgram(prog_);
            if (vao_) glDeleteVertexArrays(1, &vao_);
            for (Buffer& b : buf_) {
                if (b.fbo) glDeleteFramebuffers(1, &b.fbo);
                if (b.tex) glDeleteTextures(1, &b.tex);
                if (b.image != EGL_NO_IMAGE_KHR && destroyImage_) destroyImage_(dpy_, b.image);
            }
            eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(dpy_, ctx_);
        }
        for (Buffer& b : buf_) {
            if (b.fbId && fd_ >= 0) drmModeRmFB(fd_, b.fbId);
            if (b.bo) gbm_bo_destroy(b.bo);
        }
        if (dpy_ != EGL_NO_DISPLAY) eglTerminate(dpy_);
        if (gbm_) gbm_device_destroy(gbm_);
        if (fd_ >= 0) {
            drmDropMaster(fd_);  // le noyau rend alors la console (fbcon) à la dalle
            ::close(fd_);
        }
    }

    int fd_ = -1;
    Layout layout_;
    int W_ = 0, H_ = 0;
    double refresh_ = 60;

    gbm_device* gbm_ = nullptr;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    PFNEGLCREATEIMAGEKHRPROC createImage_ = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage_ = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture_ = nullptr;

    Buffer buf_[2];
    int front_ = 0, back_ = 1;
    GLuint prog_ = 0, vao_ = 0, texY_ = 0, texUV_ = 0;

    int streamW_ = 0, streamH_ = 0;
    int dstX_ = 0, dstY_ = 0, dstW_ = 0, dstH_ = 0;
    bool fullCover_ = false;

    int pending_ = 0;
    bool modeDone_ = false;
    unsigned long errCount_ = 0;
};

}  // namespace

bool tiledDisplayAvailable() {
    Layout l;
    int fd = openTiledDevice(l);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

std::unique_ptr<DisplayOutput> createTiledKmsOutput() {
    return std::make_unique<TiledKmsOutput>();
}

int blankTiledPanel(const std::atomic<bool>& stop) {
    TiledKmsOutput panel;
    if (!panel.blankPanel()) return 2;
    DEBUG_COUT << "🌙 [tuiles] dalle éteinte, DRM master conservé\n";
    while (!stop.load()) usleep(50 * 1000);
    DEBUG_COUT << "☀️  [tuiles] fin de veille\n";
    return 0;
}
