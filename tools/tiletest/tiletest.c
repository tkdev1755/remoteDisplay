// tiletest: drive a DRM *tiled* display (e.g. an Apple 5K iMac with the patched amdgpu) from ONE
// framebuffer, and measure whether the tiles flip together.
//
// What it does:
//   1. reads the connectors' TILE property (kernel-parsed DisplayID tiled topology) and keeps the
//      tiles of the first group found (2 tiles of 2560x2880 on a 27" 5K iMac);
//   2. allocates two dumb framebuffers of the whole panel (5120x2880 XRGB8888) and paints a
//      pattern (dark red left tile, dark blue right tile, green marks on the seam);
//   3. sets one CRTC per tile with a single atomic commit; each CRTC's primary plane scans out
//      the same framebuffer at its tile offset (src x = h_loc * tile_w, ...);
//   4. flips both CRTCs in ONE atomic commit per frame, moving a white vertical bar across the
//      panel (it crosses the seam: a one-frame skew between tiles would show as a 16 px step);
//   5. prints, per run, how the page-flip events of the tiles compare: timestamp difference
//      (about 0 when both flip on the same vblank, about one frame, 16.7 ms, otherwise) and
//      whether the vblank-count offset between the CRTCs ever changes (each CRTC counts from its
//      own start, so the raw counts differ by a constant).
//
// Needs the DRM master: stop whatever holds the display (rd-helper / receiver_app) first.
// Build:  gcc -O2 -Wall -o tiletest tiletest.c $(pkg-config --cflags --libs libdrm)
// Usage:  tiletest [-d /dev/dri/card0] [-n frames] [-s px_per_frame]
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#define MAX_TILES 4
#define BAR_W 48

struct tile {
    uint32_t conn_id, crtc_id, plane_id;
    int crtc_idx;
    int h_loc, v_loc, w, h;            // from the TILE property
    drmModeModeInfo mode;
    uint32_t blob_id;
    // property ids
    uint32_t p_conn_crtc, p_crtc_mode, p_crtc_active;
    uint32_t p_fb, p_pcrtc, p_sx, p_sy, p_sw, p_sh, p_cx, p_cy, p_cw, p_ch;
    // last page-flip event
    uint32_t seq;
    int64_t t_us;
    int got;
};

struct fbuf {
    uint32_t handle, fb_id, pitch;
    size_t size;
    uint32_t *map;
    int bar_x;                          // where the bar is currently painted in this buffer
};

static int g_fd = -1;
static struct tile g_tiles[MAX_TILES];
static int g_ntiles;
static int g_pending;

static uint32_t find_prop(uint32_t obj, uint32_t type, const char *name, uint64_t *value) {
    drmModeObjectProperties *pr = drmModeObjectGetProperties(g_fd, obj, type);
    uint32_t id = 0;
    if (!pr) return 0;
    for (uint32_t i = 0; i < pr->count_props && !id; i++) {
        drmModePropertyRes *p = drmModeGetProperty(g_fd, pr->props[i]);
        if (p && !strcmp(p->name, name)) { id = p->prop_id; if (value) *value = pr->prop_values[i]; }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(pr);
    return id;
}

static uint32_t bg(int x, int tile_w) {
    if (x >= tile_w - 2 && x < tile_w + 2) return 0x0000c000;      // seam marks
    return x < tile_w ? 0x00300000 : 0x00000030;
}

static void paint_bg(struct fbuf *f, int W, int H, int tile_w) {
    for (int y = 0; y < H; y++) {
        uint32_t *row = f->map + (size_t)y * (f->pitch / 4);
        for (int x = 0; x < W; x++) row[x] = bg(x, tile_w);
    }
    f->bar_x = -1;
}

static void move_bar(struct fbuf *f, int W, int H, int tile_w, int x) {
    for (int y = 0; y < H; y++) {
        uint32_t *row = f->map + (size_t)y * (f->pitch / 4);
        if (f->bar_x >= 0)
            for (int i = f->bar_x; i < f->bar_x + BAR_W && i < W; i++) row[i] = bg(i, tile_w);
        for (int i = x; i < x + BAR_W && i < W; i++) row[i] = 0x00ffffff;
    }
    f->bar_x = x;
}

static int make_fb(struct fbuf *f, int W, int H) {
    struct drm_mode_create_dumb cr = { .width = W, .height = H, .bpp = 32 };
    if (drmIoctl(g_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cr)) { perror("CREATE_DUMB"); return -1; }
    f->handle = cr.handle; f->pitch = cr.pitch; f->size = cr.size;
    uint32_t handles[4] = { cr.handle }, pitches[4] = { cr.pitch }, offsets[4] = { 0 };
    if (drmModeAddFB2(g_fd, W, H, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &f->fb_id, 0)) {
        perror("AddFB2"); return -1;
    }
    struct drm_mode_map_dumb mp = { .handle = cr.handle };
    if (drmIoctl(g_fd, DRM_IOCTL_MODE_MAP_DUMB, &mp)) { perror("MAP_DUMB"); return -1; }
    f->map = mmap(NULL, cr.size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, mp.offset);
    if (f->map == MAP_FAILED) { perror("mmap"); return -1; }
    return 0;
}

static void on_flip(int fd, unsigned int seq, unsigned int sec, unsigned int usec,
                    unsigned int crtc_id, void *data) {
    (void)fd; (void)data;
    for (int i = 0; i < g_ntiles; i++)
        if (g_tiles[i].crtc_id == crtc_id) {
            g_tiles[i].seq = seq;
            g_tiles[i].t_us = (int64_t)sec * 1000000 + usec;
            g_tiles[i].got = 1;
            g_pending--;
        }
}

static void add_plane_fb(drmModeAtomicReq *rq, struct tile *t, uint32_t fb, int full) {
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_fb, fb);
    if (!full) return;
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_pcrtc, t->crtc_id);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_sx, (uint64_t)(t->h_loc * t->w) << 16);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_sy, (uint64_t)(t->v_loc * t->h) << 16);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_sw, (uint64_t)t->w << 16);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_sh, (uint64_t)t->h << 16);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_cx, 0);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_cy, 0);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_cw, t->w);
    drmModeAtomicAddProperty(rq, t->plane_id, t->p_ch, t->h);
}

int main(int argc, char **argv) {
    const char *dev = "/dev/dri/card0";
    int nframes = 600, step = 16;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) nframes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) step = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [-d dev] [-n frames] [-s px_per_frame]\n", argv[0]); return 2; }
    }
    g_fd = open(dev, O_RDWR | O_CLOEXEC);
    if (g_fd < 0) { perror(dev); return 1; }
    if (drmSetClientCap(g_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
        drmSetClientCap(g_fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
        fprintf(stderr, "atomic KMS not available\n"); return 1;
    }
    if (drmSetMaster(g_fd)) {
        fprintf(stderr, "cannot become DRM master (%s): stop rd-helper / receiver_app first\n",
                strerror(errno));
        return 1;
    }
    drmModeRes *res = drmModeGetResources(g_fd);
    if (!res) { fprintf(stderr, "no DRM resources\n"); return 1; }

    // --- 1. tiles: connected connectors that carry a TILE property
    int group = -1, nh = 0, nv = 0;
    for (int c = 0; c < res->count_connectors && g_ntiles < MAX_TILES; c++) {
        drmModeConnector *cn = drmModeGetConnector(g_fd, res->connectors[c]);
        if (!cn) continue;
        uint64_t blobid = 0;
        uint32_t pid = find_prop(cn->connector_id, DRM_MODE_OBJECT_CONNECTOR, "TILE", &blobid);
        drmModePropertyBlobRes *blob = (pid && blobid) ? drmModeGetPropertyBlob(g_fd, blobid) : NULL;
        if (cn->connection == DRM_MODE_CONNECTED && blob) {
            int gid, single, h, v, hl, vl, tw, th;
            char buf[128] = {0};
            memcpy(buf, blob->data, blob->length < 127 ? blob->length : 127);
            if (sscanf(buf, "%d:%d:%d:%d:%d:%d:%d:%d", &gid, &single, &h, &v, &hl, &vl, &tw, &th) == 8
                && (group < 0 || gid == group)) {
                group = gid; nh = h; nv = v;
                struct tile *t = &g_tiles[g_ntiles++];
                t->conn_id = cn->connector_id;
                t->h_loc = hl; t->v_loc = vl; t->w = tw; t->h = th;
                printf("connector %u: TILE \"%s\"\n", cn->connector_id, buf);
                int found = 0;
                for (int m = 0; m < cn->count_modes; m++) {
                    drmModeModeInfo *mi = &cn->modes[m];
                    if (mi->hdisplay == tw && mi->vdisplay == th && (!found || mi->vrefresh == 60)) {
                        t->mode = *mi; found = 1;
                    }
                }
                if (!found) { fprintf(stderr, "no %dx%d mode on connector %u\n", tw, th, cn->connector_id); return 1; }
                // CRTC: keep the one the connector already uses, else any compatible one
                uint32_t enc_id = cn->encoder_id ? cn->encoder_id : cn->encoders[0];
                drmModeEncoder *en = drmModeGetEncoder(g_fd, enc_id);
                int idx = -1;
                if (en && en->crtc_id)
                    for (int k = 0; k < res->count_crtcs; k++) if (res->crtcs[k] == en->crtc_id) idx = k;
                if (idx < 0 && en)
                    for (int k = 0; k < res->count_crtcs; k++) {
                        int used = 0;
                        for (int j = 0; j < g_ntiles - 1; j++) if (g_tiles[j].crtc_idx == k) used = 1;
                        if (!used && (en->possible_crtcs & (1u << k))) { idx = k; break; }
                    }
                drmModeFreeEncoder(en);
                if (idx < 0) { fprintf(stderr, "no CRTC for connector %u\n", cn->connector_id); return 1; }
                t->crtc_idx = idx; t->crtc_id = res->crtcs[idx];
            }
        }
        if (blob) drmModeFreePropertyBlob(blob);
        drmModeFreeConnector(cn);
    }
    if (g_ntiles < 2) { fprintf(stderr, "found %d tile(s): need a tiled display\n", g_ntiles); return 1; }
    int tile_w = g_tiles[0].w, tile_h = g_tiles[0].h;
    int W = nh * tile_w, H = nv * tile_h;
    printf("tiled display: group %d, %dx%d tiles of %dx%d -> %dx%d panel\n", group, nh, nv, tile_w, tile_h, W, H);

    // --- 2. planes and property ids
    drmModePlaneRes *pres = drmModeGetPlaneResources(g_fd);
    for (int i = 0; i < g_ntiles; i++) {
        struct tile *t = &g_tiles[i];
        for (uint32_t p = 0; p < pres->count_planes && !t->plane_id; p++) {
            drmModePlane *pl = drmModeGetPlane(g_fd, pres->planes[p]);
            uint64_t type = 0;
            find_prop(pres->planes[p], DRM_MODE_OBJECT_PLANE, "type", &type);
            if (pl && (pl->possible_crtcs & (1u << t->crtc_idx)) && type == DRM_PLANE_TYPE_PRIMARY)
                t->plane_id = pl->plane_id;
            drmModeFreePlane(pl);
        }
        if (!t->plane_id) { fprintf(stderr, "no primary plane for CRTC %u\n", t->crtc_id); return 1; }
        t->p_conn_crtc = find_prop(t->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
        t->p_crtc_mode = find_prop(t->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
        t->p_crtc_active = find_prop(t->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
        t->p_fb = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
        t->p_pcrtc = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
        t->p_sx = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X", NULL);
        t->p_sy = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y", NULL);
        t->p_sw = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W", NULL);
        t->p_sh = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H", NULL);
        t->p_cx = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL);
        t->p_cy = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y", NULL);
        t->p_cw = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W", NULL);
        t->p_ch = find_prop(t->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H", NULL);
        if (drmModeCreatePropertyBlob(g_fd, &t->mode, sizeof t->mode, &t->blob_id)) { perror("mode blob"); return 1; }
        printf("tile (%d,%d): connector %u -> CRTC %u (idx %d) -> plane %u, mode %s %dx%d@%d clock %d kHz\n",
               t->h_loc, t->v_loc, t->conn_id, t->crtc_id, t->crtc_idx, t->plane_id,
               t->mode.name, t->mode.hdisplay, t->mode.vdisplay, t->mode.vrefresh, t->mode.clock);
    }

    // --- 3. framebuffers, first modeset
    struct fbuf fb[2] = {0};
    for (int i = 0; i < 2; i++) {
        if (make_fb(&fb[i], W, H)) return 1;
        paint_bg(&fb[i], W, H, tile_w);
    }
    drmModeAtomicReq *rq = drmModeAtomicAlloc();
    for (int i = 0; i < g_ntiles; i++) {
        struct tile *t = &g_tiles[i];
        drmModeAtomicAddProperty(rq, t->conn_id, t->p_conn_crtc, t->crtc_id);
        drmModeAtomicAddProperty(rq, t->crtc_id, t->p_crtc_mode, t->blob_id);
        drmModeAtomicAddProperty(rq, t->crtc_id, t->p_crtc_active, 1);
        add_plane_fb(rq, t, fb[0].fb_id, 1);
    }
    if (drmModeAtomicCommit(g_fd, rq, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL)) {
        fprintf(stderr, "initial atomic modeset failed: %s\n", strerror(errno));
        return 1;
    }
    drmModeAtomicFree(rq);
    printf("modeset OK: both tiles scan out one %dx%d framebuffer\n", W, H);

    // --- 4. animation loop: one atomic commit flips every tile
    drmEventContext ctx = { .version = 3, .page_flip_handler2 = on_flip };
    int cur = 0, x = 0;
    long frames = 0, seq_mismatch = 0, vblank_jumps = 0, late = 0;
    int64_t max_skew = 0, sum_skew = 0, first_us = 0, last_us = 0;
    uint32_t last_seq = 0;
    int64_t base_off[MAX_TILES] = {0};   // each CRTC counts vblanks from its own start: compare offsets
    for (int n = 0; n < nframes; n++) {
        int back = cur ^ 1;
        x = (x + step) % (W - BAR_W);
        move_bar(&fb[back], W, H, tile_w, x);
        rq = drmModeAtomicAlloc();
        for (int i = 0; i < g_ntiles; i++) { add_plane_fb(rq, &g_tiles[i], fb[back].fb_id, 0); g_tiles[i].got = 0; }
        g_pending = g_ntiles;
        int ret = drmModeAtomicCommit(g_fd, rq, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL);
        drmModeAtomicFree(rq);
        if (ret) { fprintf(stderr, "flip %d failed: %s\n", n, strerror(errno)); break; }
        while (g_pending > 0) {
            struct pollfd pf = { .fd = g_fd, .events = POLLIN };
            if (poll(&pf, 1, 500) <= 0) { fprintf(stderr, "timeout waiting for flip events (frame %d)\n", n); goto done; }
            drmHandleEvent(g_fd, &ctx);
        }
        cur = back;
        frames++;
        int64_t lo = g_tiles[0].t_us, hi = lo;
        int same = 1;
        for (int i = 1; i < g_ntiles; i++) {
            if (g_tiles[i].t_us < lo) lo = g_tiles[i].t_us;
            if (g_tiles[i].t_us > hi) hi = g_tiles[i].t_us;
            int64_t off = (int64_t)g_tiles[i].seq - (int64_t)g_tiles[0].seq;
            if (n == 0) base_off[i] = off;
            else if (off != base_off[i]) same = 0;
        }
        if (!same) seq_mismatch++;
        if (hi - lo > max_skew) max_skew = hi - lo;
        sum_skew += hi - lo;
        if (n == 0) first_us = hi;
        last_us = hi;
        if (n > 0 && g_tiles[0].seq != last_seq + 1) vblank_jumps++;   // missed at least one vblank
        if (n > 0 && g_tiles[0].seq > last_seq + 1) late += g_tiles[0].seq - last_seq - 1;
        last_seq = g_tiles[0].seq;
    }
done:
    printf("\n== result: %ld frames in %.2f s (%.2f fps)\n", frames, (last_us - first_us) / 1e6,
           frames > 1 ? (frames - 1) * 1e6 / (double)(last_us - first_us) : 0.0);
    printf("   frames where one tile slipped by a vblank vs the other: %ld / %ld\n", seq_mismatch, frames);
    printf("   timestamp skew between tiles: max %lld us, mean %.1f us\n", (long long)max_skew,
           frames ? (double)sum_skew / frames : 0.0);
    printf("   frames not on the next vblank: %ld (%ld vblanks missed)\n", vblank_jumps, late);
    return 0;
}
