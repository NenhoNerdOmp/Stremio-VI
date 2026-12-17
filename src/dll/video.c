/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * video.c - Stremio drawn INSIDE one of the videos the game is playing (the channels of the TV).
 *
 *   1. StremioVIHost.exe draws the app out of sight and copies each frame (BGRA) to the shared
 *      memory "Local\StremioVI.<pid>.screen".
 *   2. A worker thread converts the frame to Y/Cr/Cb planes of the size of the chosen video.
 *   3. The hook on the call that publishes each decoded frame (hooks.c) copies those planes over
 *      the frame of the video, right before they go to the graphics card. When the app closes,
 *      the video goes back to normal.
 *
 * No file of the game changes. [Screen3D] Enabled=0 in StremioVI.ini turns all of this off.
 */

#include <math.h>

#define T3D_MAGIC 0x31443354 /* "T3D1" */
#define T3D_HDR 4096u
#define T3D_BUF (1920u * 1088u * 4u)
#define T3D_SIZE (T3D_HDR + 2u * T3D_BUF)

enum {
    T_MAGIC = 0,
    T_VERSION = 1,
    T_WANT = 2,      /* host: 1 = the app is open and wants a screen in the game */
    T_SEQ = 3,       /* host: +1 on each frame copied */
    T_FRONT = 4,     /* host: buffer (0/1) with the newest frame */
    T_W0 = 5,        /* buffer 0: width, height, bytes per row, rotated (0/1); */
    T_H0 = 6,        /* buffer 1 = the same fields + 4 */
    T_S0 = 7,
    T_R0 = 8,
    T_CYCLE = 13,    /* host: +1 = switch to the next video of the game */
    T_TGTW = 14,     /* dll: size of the chosen video (0 = none: app in 2D) */
    T_TGTH = 15,
    T_TGTSEQ = 16,   /* dll: +1 when the chosen video changes */
    T_PAINTED = 17,  /* dll: frames painted */
    T_NPLAYERS = 18, /* dll: videos the game is playing now */
    T_TGTIDX = 19,   /* dll: position of the chosen one in the list (1..n) */
    T_HOSTFPS = 20,  /* host: frames copied per second x10 */
    T_CAPMS = 21,    /* host: ms of the last copy */
    T_DLLON = 22,    /* dll: 1 = the hook of the videos is active */
    T_CLOSEREQ = 23, /* dll: +1 = close the app (the phone was put away) */
    T_MODE = 24,     /* host: 0 = the phone, 1 = the TV/console */
    T_GPUON = 25     /* dll: 1 = drawing straight on the phone's screen is on */
};

/* fields of the game's video player */
#define BK_SET 0x6C        /* set of planes that has just been decoded */
#define BK_PLANES 0x70     /* 3 sets x 5 planes {pointer, alloc, bytes per row} */
#define BK_SETSTRIDE 0x50
#define BK_TEXARR 0x160    /* pointer to the 15 textures of the planes (+0x38 width, +0x3A height) */

static int g_t3dOn; /* [Screen3D] Enabled */
static int g_t3dFit, g_t3dMatrix = 601, g_t3dFull = 1, g_t3dSwapC;
/* the game's videos are full range and the game uses the result as linear light: [Screen3D]
   GameColors=1 reads the matrix from the video itself; Linear=1 converts the app to linear light first */
static int g_t3dAuto = 1, g_t3dLinear = 1, g_t3dColorsGame;
static volatile LONG *g_t;
static BYTE *g_tBase;
static HANDLE g_tEvent;
static CRITICAL_SECTION g_tcs;

typedef struct {
    ULONG_PTR p;
    ULONGLONG first, last;
    DWORD frames;
    int w, h, cw, ch;
    int phone;
    ULONG_PTR muteDec; /* decoder of this video whose sound was already checked by the mute */
} T3P;
#define T3P_MAX 48
static T3P g_tp[T3P_MAX];
static int g_ntp;

static ULONG_PTR g_tgt;
static int g_tgtW, g_tgtH, g_tgtCW, g_tgtCH;
static LONG g_tgtGen;
static LONG g_lastWant, g_lastCycle;
static int g_userNone;
static int g_t3dAllow2D; /* [Screen3D] Allow2D: 0 = LB+RB only goes through the game's videos */

typedef struct {
    BYTE *y, *u, *v; /* u = Cb, v = Cr */
    int w, h, cw, ch;
    size_t cap;
} YuvSlot;
static YuvSlot g_slot[3];
static int g_front = -1;
static LONG g_slotUse[3]; /* video hooks reading each buffer right now (under g_tcs) */
static volatile LONG g_convMs, g_convN;

/* walking mode on the console (tv.c): the player left the TV and it went back to the channels. The app
   goes into every TV channel of the same size (the game plays several channels at once), so the TV
   shows Stremio whatever the channel is */
static volatile LONG g_walkAll;
static volatile LONG s_walkPaint;
static volatile LONG64 g_walkPaintAt;
static ULONG_PTR g_walkSeen[16];
static int g_walkSeenN;

typedef struct {
    int yr, yg, yb, yo, ur, ug, ub, vr, vg, vb;
} Coef;
static Coef g_coef;

static void t3d_set_coef(void)
{
    Coef c;
    if (g_t3dMatrix == 709) {
        if (g_t3dFull) {
            Coef k = {54, 183, 19, 0, -29, -99, 128, 128, -116, -12};
            c = k;
        } else {
            Coef k = {47, 157, 16, 16, -26, -86, 112, 112, -102, -10};
            c = k;
        }
    } else {
        if (g_t3dFull) {
            Coef k = {77, 150, 29, 0, -43, -85, 128, 128, -107, -21};
            c = k;
        } else {
            Coef k = {66, 129, 25, 16, -38, -74, 112, 112, -94, -18};
            c = k;
        }
    }
    g_coef = c;
}

static BYTE clamp8(int v)
{
    return (BYTE)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* sRGB (0..255) -> linear light (0..65535) */
static unsigned short g_t3dLin[256];
static void t3d_lin_init(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        double c = i / 255.0, l = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
        g_t3dLin[i] = (unsigned short)(l * 65535.0 + 0.5);
    }
}
/* 4x4 dither: linear light in 8 bits loses steps in the dark parts; the dither spreads the error */
static const BYTE k_bayer4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

/* player+0x50 = the decoder; its colour matrix is at +0x60 (Cr), +0x70 (Cb), +0x90 (Y) */
#define BK_DECODER 0x50
static void t3d_game_colors(ULONG_PTR pl)
{
    static int failed;
    ULONG_PTR hb = 0;
    float f[16], y, cr, cb;
    int mat = 0, full = -1;
    if (!g_t3dAuto || g_t3dColorsGame || failed >= 3 || !pl)
        return;
    if (!rd(pl + BK_DECODER, &hb, 8) || !hb || !rd(hb + 0x60, f, sizeof f))
        return;
    cr = f[0]; /* +0x60: Cr -> R */
    cb = f[6]; /* +0x78: Cb -> B */
    y = f[12]; /* +0x90: Y  -> R */
    if (isfinite(y) && isfinite(cr) && isfinite(cb)) {
        if (fabsf(y - 1.0f) < 0.02f) {
            full = 1;
            mat = fabsf(cr - 1.402f) < 0.02f && fabsf(cb - 1.772f) < 0.02f      ? 601
                  : fabsf(cr - 1.5748f) < 0.02f && fabsf(cb - 1.8556f) < 0.02f ? 709
                                                                                : 0;
        } else if (fabsf(y - 1.164f) < 0.02f) {
            full = 0;
            mat = fabsf(cr - 1.596f) < 0.02f && fabsf(cb - 2.017f) < 0.02f   ? 601
                  : fabsf(cr - 1.793f) < 0.02f && fabsf(cb - 2.112f) < 0.02f ? 709
                                                                              : 0;
        }
    }
    if (!mat) {
        failed++;
        splog("screen 3D: colour matrix of video %p not recognised (Y %.3f Cr %.3f Cb %.3f); using the .ini colours "
              "(BT.%d %s)",
              (void *)pl, y, cr, cb, g_t3dMatrix, g_t3dFull ? "full range" : "limited range");
        return;
    }
    g_t3dMatrix = mat;
    g_t3dFull = full;
    t3d_set_coef();
    g_t3dColorsGame = 1;
    splog("screen 3D: colours taken from the game's video: BT.%d %s (Y %.3f Cr %.3f Cb %.3f)%s", mat,
          full ? "full range" : "limited range", y, cr, cb, g_t3dLinear ? "; app converted to linear light" : "");
}

/* ------------------------------------------------------- BGRA -> YUV conversion */
#define T3D_MAXDIM 8192
static int g_mx[T3D_MAXDIM], g_my[T3D_MAXDIM];

static BOOL slot_alloc(YuvSlot *s, int w, int h, int cw, int ch)
{
    size_t need = (size_t)w * h + 2 * (size_t)cw * ch;
    if (s->cap < need) {
        if (s->y)
            VirtualFree(s->y, 0, MEM_RELEASE);
        s->y = (BYTE *)VirtualAlloc(NULL, need, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        s->cap = s->y ? need : 0;
        if (!s->y)
            return FALSE;
    }
    s->u = s->y + (size_t)w * h;
    s->v = s->u + (size_t)cw * ch;
    s->w = w;
    s->h = h;
    s->cw = cw;
    s->ch = ch;
    return TRUE;
}

/*
 * Converts the frame of the app (src: sw x sh, ss bytes per row) to the size of the video.
 * rot=1: the frame is sideways relative to the video (rotated phone): turns it 90 degrees.
 * Stretch (default) fills the whole video; otherwise it keeps the proportion, with black bars.
 */
static void t3d_convert(const BYTE *src, int sw, int sh, int ss, int rot, YuvSlot *d)
{
    const Coef k = g_coef;
    const unsigned short *L = g_t3dLin;
    const int lin = g_t3dLinear;
    int tw = d->w, th = d->h, x, y;
    int rx = 0, ry = 0, rw = tw, rh = th;
    BYTE yBlack = (BYTE)k.yo;
    if (tw > T3D_MAXDIM || th > T3D_MAXDIM || sw <= 0 || sh <= 0)
        return;
    if (g_t3dFit) {
        double ca = rot ? (double)sh / sw : (double)sw / sh, ta = (double)tw / th;
        if (ca > ta) {
            rh = (int)(tw / ca + 0.5);
            ry = (th - rh) / 2;
        } else {
            rw = (int)(th * ca + 0.5);
            rx = (tw - rw) / 2;
        }
        if (rw < 1)
            rw = 1;
        if (rh < 1)
            rh = 1;
    }
    /* maps: without rotation mx = column of the source, my = row; with rotation mx = row, my = column */
    for (x = 0; x < tw; x++) {
        int i = x - rx;
        if (i < 0 || i >= rw) {
            g_mx[x] = -1;
            continue;
        }
        g_mx[x] = rot ? (int)((long long)(rw - 1 - i) * sh / rw) : (int)((long long)i * sw / rw);
    }
    for (y = 0; y < th; y++) {
        int j = y - ry;
        if (j < 0 || j >= rh) {
            g_my[y] = -1;
            continue;
        }
        g_my[y] = rot ? (int)((long long)j * sw / rh) : (int)((long long)j * sh / rh);
    }

#define PIX(xx, yy) (rot ? src + (size_t)g_mx[xx] * ss + (size_t)g_my[yy] * 4 : src + (size_t)g_my[yy] * ss + (size_t)g_mx[xx] * 4)

    for (y = 0; y < th; y++) {
        BYTE *row = d->y + (size_t)y * tw;
        const BYTE *bay = k_bayer4[y & 3];
        if (g_my[y] < 0) {
            memset(row, yBlack, (size_t)tw);
            continue;
        }
        for (x = 0; x < tw; x++) {
            const BYTE *p;
            if (g_mx[x] < 0) {
                row[x] = yBlack;
                continue;
            }
            p = PIX(x, y);
            if (lin)
                row[x] = clamp8(((k.yr * L[p[2]] + k.yg * L[p[1]] + k.yb * L[p[0]] + (bay[x & 3] << 12) + 2048) >> 16) +
                                k.yo);
            else
                row[x] = clamp8(((k.yr * p[2] + k.yg * p[1] + k.yb * p[0] + 128) >> 8) + k.yo);
        }
    }
    for (y = 0; y < d->ch; y++) {
        BYTE *ru = d->u + (size_t)y * d->cw, *rv = d->v + (size_t)y * d->cw;
        int y0 = 2 * y < th ? 2 * y : th - 1, y1 = 2 * y + 1 < th ? 2 * y + 1 : y0;
        for (x = 0; x < d->cw; x++) {
            int x0 = 2 * x < tw ? 2 * x : tw - 1, x1 = 2 * x + 1 < tw ? 2 * x + 1 : x0;
            int r, g, b;
            const BYTE *a, *bb, *c, *e;
            if (g_my[y0] < 0 || g_my[y1] < 0 || g_mx[x0] < 0 || g_mx[x1] < 0) {
                ru[x] = 128;
                rv[x] = 128;
                continue;
            }
            a = PIX(x0, y0);
            bb = PIX(x1, y0);
            c = PIX(x0, y1);
            e = PIX(x1, y1);
            if (lin) {
                r = (L[a[2]] + L[bb[2]] + L[c[2]] + L[e[2]] + 2) >> 2;
                g = (L[a[1]] + L[bb[1]] + L[c[1]] + L[e[1]] + 2) >> 2;
                b = (L[a[0]] + L[bb[0]] + L[c[0]] + L[e[0]] + 2) >> 2;
                ru[x] = clamp8(((k.ur * r + k.ug * g + k.ub * b + 32768) >> 16) + 128);
                rv[x] = clamp8(((k.vr * r + k.vg * g + k.vb * b + 32768) >> 16) + 128);
                continue;
            }
            r = (a[2] + bb[2] + c[2] + e[2] + 2) >> 2;
            g = (a[1] + bb[1] + c[1] + e[1] + 2) >> 2;
            b = (a[0] + bb[0] + c[0] + e[0] + 2) >> 2;
            ru[x] = clamp8(((k.ur * r + k.ug * g + k.ub * b + 128) >> 8) + 128);
            rv[x] = clamp8(((k.vr * r + k.vg * g + k.vb * b + 128) >> 8) + 128);
        }
    }
#undef PIX
}

/* test pattern (colour bars) while the app has not sent any frame yet */
static void t3d_pattern(YuvSlot *d)
{
    static BYTE img[180 * 320 * 4];
    static const BYTE bars[8][3] = {{235, 235, 235}, {16, 235, 235}, {235, 235, 16}, {16, 235, 16},
                                    {235, 16, 235},  {16, 16, 235},  {235, 16, 16},  {16, 16, 16}};
    int x, y;
    for (y = 0; y < 180; y++)
        for (x = 0; x < 320; x++) {
            BYTE *p = img + ((size_t)y * 320 + x) * 4;
            if (y < 130) {
                const BYTE *c = bars[x / 40];
                p[0] = c[0]; /* B */
                p[1] = c[1]; /* G */
                p[2] = c[2]; /* R */
            } else {
                BYTE v = (BYTE)(x * 255 / 319);
                p[0] = p[1] = p[2] = v;
            }
            p[3] = 255;
        }
    t3d_convert(img, 320, 180, 320 * 4, 0, d);
}

/* -------------------------------------------------------- the game's videos */
static void t3p_dims(T3P *t)
{
    ULONG_PTR arr = 0, tex = 0;
    WORD w = 0, h = 0;
    t->w = t->h = t->cw = t->ch = 0;
    if (!rd(t->p + BK_TEXARR, &arr, 8) || !arr)
        return;
    if (rd(arr, &tex, 8) && tex && rd(tex + 0x38, &w, 2) && rd(tex + 0x3A, &h, 2)) {
        t->w = w;
        t->h = h;
    }
    tex = 0;
    w = h = 0;
    if (rd(arr + 8, &tex, 8) && tex && rd(tex + 0x38, &w, 2) && rd(tex + 0x3A, &h, 2)) {
        t->cw = w;
        t->ch = h;
    }
    if (t->w <= 0 || t->h <= 0 || t->w > T3D_MAXDIM || t->h > T3D_MAXDIM || t->cw <= 0 || t->ch <= 0 ||
        t->cw > t->w || t->ch > t->h)
        t->w = t->h = t->cw = t->ch = 0;
}

/* called under g_tcs */
static T3P *t3p_track(ULONG_PTR pl, ULONGLONG now)
{
    int i, pick = -1;
    T3P *t;
    for (i = 0; i < g_ntp; i++)
        if (g_tp[i].p == pl) {
            t = &g_tp[i];
            if (now - t->last > 3000) { /* it stopped and came back: another video in the same object */
                t->first = now;
                t->frames = 0;
                t->phone = g_sh ? (int)g_sh[SH_PHONEOPEN] : 0;
                t3p_dims(t);
            }
            t->last = now;
            t->frames++;
            return t;
        }
    if (g_ntp < T3P_MAX) {
        pick = g_ntp++;
    } else {
        ULONGLONG best = ~0ull;
        for (i = 0; i < g_ntp; i++)
            if (g_tp[i].p != g_tgt && g_tp[i].last < best) {
                best = g_tp[i].last;
                pick = i;
            }
        if (pick < 0)
            return NULL;
    }
    t = &g_tp[pick];
    memset(t, 0, sizeof *t);
    t->p = pl;
    t->first = t->last = now;
    t->frames = 1;
    t->phone = g_sh ? (int)g_sh[SH_PHONEOPEN] : 0;
    t3p_dims(t);
    return t;
}

static T3P *t3p_find(ULONG_PTR pl)
{
    int i;
    for (i = 0; i < g_ntp; i++)
        if (g_tp[i].p == pl)
            return &g_tp[i];
    return NULL;
}

/* called under g_tcs */
static void t3d_set_target(T3P *t, ULONGLONG now, const char *why, int idx, int n)
{
    if (t)
        t3d_game_colors(t->p);
    g_tgt = t ? t->p : 0;
    g_tgtW = t ? t->w : 0;
    g_tgtH = t ? t->h : 0;
    g_tgtCW = t ? t->cw : 0;
    g_tgtCH = t ? t->ch : 0;
    g_front = -1;
    g_tgtGen++;
    g_t[T_TGTW] = g_tgtW;
    g_t[T_TGTH] = g_tgtH;
    g_t[T_TGTIDX] = t ? idx : 0;
    InterlockedIncrement(&g_t[T_TGTSEQ]);
    if (why) {
        if (t)
            splog("screen 3D: using video %d of %d (player %p, %dx%d, chroma %dx%d, playing for %llu s%s) - %s", idx, n,
                  (void *)t->p, t->w, t->h, t->cw, t->ch, (unsigned long long)((now - t->first) / 1000),
                  t->phone ? ", started with the phone up" : "", why);
        else
            splog("screen 3D: no video of the game in use (app in 2D) - %s", why);
    }
    if (g_tEvent)
        SetEvent(g_tEvent);
}

/* called under g_tcs; cycle=1 goes to the next one in the list (after the last: back to the first,
   or none = 2D if Allow2D=1) */
static void t3d_pick(ULONGLONG now, int cycle, const char *why)
{
    int order[T3P_MAX], n = 0, i, j, cur = -1, choice;
    for (i = 0; i < g_ntp; i++)
        if (now - g_tp[i].last < 1500 && g_tp[i].w > 0 && g_tp[i].h > 0)
            order[n++] = i;
    for (i = 1; i < n; i++) { /* newest first */
        int k = order[i];
        j = i - 1;
        while (j >= 0 && g_tp[order[j]].first < g_tp[k].first) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = k;
    }
    for (i = 0; i < n; i++)
        if (g_tp[order[i]].p == g_tgt)
            cur = i;
    if (!cycle) {
        choice = n ? 0 : -1;
    } else {
        choice = cur < 0 ? (n ? 0 : -1) : (cur + 1 < n ? cur + 1 : (g_t3dAllow2D ? -1 : 0));
        g_userNone = choice < 0;
    }
    if (why && n) {
        splog("screen 3D: %d video(s) of the game playing now:", n);
        for (i = 0; i < n; i++) {
            T3P *t = &g_tp[order[i]];
            splog("   %d) player %p %dx%d, playing for %llu s, %lu frames%s", i + 1, (void *)t->p, t->w, t->h,
                  (unsigned long long)((now - t->first) / 1000), t->frames, t->phone ? ", phone up" : "");
        }
    }
    if (!why) {
        if (choice < 0)
            return; /* silent attempt and still no video: nothing changes */
        why = "a video of the game showed up right after the app opened";
    }
    t3d_set_target(choice >= 0 ? &g_tp[order[choice]] : NULL, now, why, choice + 1, n);
}

/* ------------------------------------------------------- background work */
static DWORD WINAPI t3d_worker(LPVOID unused)
{
    LONG lastSeq = -1, lastGen = -1;
    (void)unused;
    for (;;) {
        int tw, th, cw, ch, s, f, sw, sh, ss, rot, haveFrame;
        LONG gen, seq;
        ULONGLONG t0;
        WaitForSingleObject(g_tEvent, 50);
        if (!g_lastWant) {
            lastSeq = -1;
            lastGen = -1;
            continue;
        }
        EnterCriticalSection(&g_tcs);
        tw = g_tgtW;
        th = g_tgtH;
        cw = g_tgtCW;
        ch = g_tgtCH;
        gen = g_tgtGen;
        LeaveCriticalSection(&g_tcs);
        if (tw <= 0 || th <= 0)
            continue;
        seq = g_t[T_SEQ];
        if (seq == lastSeq && gen == lastGen)
            continue;
        f = g_t[T_FRONT] & 1;
        sw = g_t[T_W0 + f * 4];
        sh = g_t[T_H0 + f * 4];
        ss = g_t[T_S0 + f * 4];
        rot = g_t[T_R0 + f * 4] & 1;
        haveFrame = seq > 0 && sw > 0 && sh > 0 && sw <= 4096 && sh <= 4096 && ss >= sw * 4 &&
                    (size_t)ss * (size_t)sh <= T3D_BUF;
        if (!haveFrame && gen == lastGen)
            continue; /* the test pattern is already done for this video */
        EnterCriticalSection(&g_tcs);
        for (s = 0; s < 3; s++)
            if (s != g_front && g_slotUse[s] == 0)
                break;
        LeaveCriticalSection(&g_tcs);
        if (s >= 3 || !slot_alloc(&g_slot[s], tw, th, cw, ch))
            continue;
        t0 = GetTickCount64();
        if (haveFrame)
            t3d_convert(g_tBase + (size_t)f * T3D_BUF, sw, sh, ss, rot, &g_slot[s]);
        else
            t3d_pattern(&g_slot[s]);
        InterlockedExchangeAdd(&g_convMs, (LONG)(GetTickCount64() - t0));
        InterlockedIncrement(&g_convN);
        EnterCriticalSection(&g_tcs);
        if (gen == g_tgtGen)
            g_front = s;
        LeaveCriticalSection(&g_tcs);
        lastSeq = seq;
        lastGen = gen;
    }
    return 0;
}

/* ------------------------------------------------ hook (each frame of a video) */
static ULONG_PTR g_okPtr[16];
static size_t g_okLen[16];
static int g_okN;

static BOOL plane_ok(ULONG_PTR p, size_t len)
{
    MEMORY_BASIC_INFORMATION mbi;
    int i;
    for (i = 0; i < 16; i++)
        if (g_okPtr[i] == p && g_okLen[i] >= len)
            return TRUE;
    if (p < 0x10000 || !VirtualQuery((LPCVOID)p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)
        return FALSE;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return FALSE;
    if ((ULONG_PTR)mbi.BaseAddress + mbi.RegionSize < p + len)
        return FALSE;
    g_okPtr[g_okN & 15] = p;
    g_okLen[g_okN & 15] = len;
    g_okN++;
    return TRUE;
}

static void put_plane(ULONG_PTR dst, DWORD pitch, const BYTE *src, int w, int h)
{
    int y;
    if (pitch == (DWORD)w) {
        memcpy((void *)dst, src, (size_t)w * h);
        return;
    }
    for (y = 0; y < h; y++)
        memcpy((BYTE *)dst + (size_t)y * pitch, src + (size_t)y * w, (size_t)w);
}

/* ----------------------------------------- channels muted while they show Stremio
 * The sound of the game's videos goes from the decoder to the game's sound engine in buffers: each
 * sound track of the video (decoder+0x1B8, 0x1C0 bytes each, decoder+0x12C tracks) has two functions
 * of the game, Lock (+0x178) and Unlock (+0x180); Lock returns base (+0xA4) + index (+0x84) * size
 * (+0x98). In the channels that show Stremio the mod swaps only the pointer to Unlock (in the track of
 * that video) for one that clears the buffer before the game gets it: the video keeps its pace, with no
 * sound. Outside of the walking mode it just passes the call on. ([Console] MuteChannels) */
#define HB_NTRACKS 0x12C
#define HB_BSND 0x1B8
#define BSND_SIZE 0x1C0
#define BSND_OWNER 0x74 /* the decoder this track belongs to (the fields are packed: not a multiple of 8) */
#define BSND_LOCK 0x178
#define BSND_UNLOCK 0x180
#define BSND_IDX 0x84
#define BSND_BUFSZ 0x98
#define BSND_BASE 0xA4
typedef int (*SndUnlock)(void *bsnd, unsigned filled);
static SndUnlock volatile g_sndUnlock; /* the game's Unlock */
static int g_muteCfg = 1;
static int g_muteState; /* 0 not seen yet, 1 ok, -1 the game's sound is different: no mute */
static volatile LONG s_muteBufs, s_muteTracks;
#define LOCK_LEN 41
#define LOCK_PRINT 0xcdc1a784650836feull
#define UNLOCK_LEN 18
#define UNLOCK_PRINT 0x21413409f7253897ull

static int mute_unlock(void *bsnd, unsigned filled)
{
    SndUnlock orig = g_sndUnlock;
    if (g_walkAll && bsnd) {
        BYTE *b = (BYTE *)bsnd, *base = NULL;
        int idx = *(volatile int *)(b + BSND_IDX);
        unsigned sz = *(volatile unsigned *)(b + BSND_BUFSZ);
        memcpy(&base, b + BSND_BASE, sizeof base);
        if (idx >= 0 && idx < 4096 && sz && sz <= (1u << 22) && base) {
            memset(base + (size_t)idx * sz, 0, filled < sz ? filled : sz);
            InterlockedIncrement(&s_muteBufs);
        }
    }
    return orig ? orig(bsnd, filled) : 0;
}

/* called under g_tcs, in the hook of the video, for each channel that shows Stremio */
static void mute_check(T3P *tr)
{
    static int ownerBad;
    ULONG_PTR hb = 0, arr = 0;
    int n = 0, t, done = 0;
    if (!g_muteCfg || g_muteState < 0 || !tr)
        return;
    if (!rd(tr->p + BK_DECODER, &hb, 8) || !hb || hb == tr->muteDec)
        return;
    tr->muteDec = hb;
    if (!rd(hb + HB_NTRACKS, &n, 4) || n < 1 || n > 8 || !rd(hb + HB_BSND, &arr, 8) || !arr)
        return; /* video with no sound */
    for (t = 0; t < n; t++) {
        ULONG_PTR bs = arr + (ULONG_PTR)t * BSND_SIZE, owner = 0, lock = 0, unl = 0;
        if (!rd(bs + BSND_OWNER, &owner, 8) || !rd(bs + BSND_LOCK, &lock, 8) || !rd(bs + BSND_UNLOCK, &unl, 8))
            continue;
        if (unl == (ULONG_PTR)mute_unlock) {
            done++;
            continue;
        }
        if (owner != hb) {
            if (ownerBad++ < 3)
                splog("channel mute: sound track %d of video %p is not what we expected; it keeps its sound", t,
                      (void *)tr->p);
            continue;
        }
        if (!g_sndUnlock) {
            if (!code_is(lock, LOCK_LEN, LOCK_PRINT) || !code_is(unl, UNLOCK_LEN, UNLOCK_PRINT)) {
                g_muteState = -1;
                splog("channel mute: the sound of the game's videos is not what we expected (Lock %p, Unlock %p); "
                      "the channels keep their sound",
                      (void *)lock, (void *)unl);
                return;
            }
            g_sndUnlock = (SndUnlock)unl;
            g_muteState = 1;
            splog("channel mute: ready (the game's Unlock is at %p)", (void *)unl);
        } else if (unl != (ULONG_PTR)g_sndUnlock) {
            continue;
        }
        InterlockedExchangePointer((PVOID volatile *)(bs + BSND_UNLOCK), (PVOID)mute_unlock);
        InterlockedIncrement(&s_muteTracks);
        done++;
    }
    if (done)
        splog("channel mute: channel %p is silent while it shows Stremio", (void *)tr->p);
}

static void t3d_on_writeback(BYTE *player)
{
    ULONG_PTR pl = (ULONG_PTR)player;
    ULONGLONG now;
    int s, s0, set = -1, ok = 0, walk, newWalk = 0, tw = 0, th = 0;
    YuvSlot sl;
    BYTE raw[0x30];
    T3P *tr;
    if (!g_t)
        return;
    now = GetTickCount64();
    EnterCriticalSection(&g_tcs);
    tr = t3p_track(pl, now);
    /* walking mode: every channel of the chosen size gets the app */
    walk = g_walkAll && tr && g_tgtW > 0 && tr->w == g_tgtW && tr->h == g_tgtH && tr->cw == g_tgtCW &&
           tr->ch == g_tgtCH;
    if ((!walk && (!g_tgt || pl != g_tgt)) || !g_lastWant || g_front < 0) {
        LeaveCriticalSection(&g_tcs);
        return;
    }
    if (walk) {
        int i, seen = 0;
        for (i = 0; i < g_walkSeenN; i++)
            if (g_walkSeen[i] == pl)
                seen = 1;
        if (!seen && g_walkSeenN < 16) {
            g_walkSeen[g_walkSeenN++] = pl;
            newWalk = 1;
            tw = tr->w;
            th = tr->h;
        }
        mute_check(tr);
    }
    s = s0 = g_front;
    g_slotUse[s0]++;
    sl = g_slot[s];
    if (sl.w != g_tgtW || sl.h != g_tgtH || sl.cw != g_tgtCW || sl.ch != g_tgtCH)
        s = -1;
    LeaveCriticalSection(&g_tcs);
    if (newWalk)
        splog("console (walking): channel %p (%dx%d) now shows Stremio", (void *)pl, tw, th);

    if (s >= 0 && rd(pl + BK_SET, &set, 4) && set >= 0 && set < 3 &&
        rd(pl + BK_PLANES + (ULONG_PTR)set * BK_SETSTRIDE, raw, sizeof raw)) {
        ULONG_PTR m0, m1, m2;
        DWORD p0, p1, p2;
        memcpy(&m0, raw + 0x00, 8);
        memcpy(&p0, raw + 0x0C, 4);
        memcpy(&m1, raw + 0x10, 8);
        memcpy(&p1, raw + 0x1C, 4);
        memcpy(&m2, raw + 0x20, 8);
        memcpy(&p2, raw + 0x2C, 4);
        if (p0 >= (DWORD)sl.w && p1 >= (DWORD)sl.cw && p2 >= (DWORD)sl.cw && plane_ok(m0, (size_t)p0 * sl.h) &&
            plane_ok(m1, (size_t)p1 * sl.ch) && plane_ok(m2, (size_t)p2 * sl.ch)) {
            put_plane(m0, p0, sl.y, sl.w, sl.h);
            put_plane(m1, p1, g_t3dSwapC ? sl.u : sl.v, sl.cw, sl.ch); /* plane 1 = Cr */
            put_plane(m2, p2, g_t3dSwapC ? sl.v : sl.u, sl.cw, sl.ch); /* plane 2 = Cb */
            ok = 1;
        }
    }
    EnterCriticalSection(&g_tcs);
    g_slotUse[s0]--;
    LeaveCriticalSection(&g_tcs);
    if (ok) {
        InterlockedIncrement(&g_t[T_PAINTED]);
        if (walk) {
            InterlockedIncrement(&s_walkPaint);
            g_walkPaintAt = (LONG64)now;
        }
    }
}

static int walk_size_ok(const T3P *t)
{
    return t->w >= 960 && t->w <= 1920 && t->h >= 540 && t->h <= 1088 && t->w > t->h && t->cw > 0 && t->ch > 0;
}

/* walking mode (called by tv_work): 1 = the app goes into the TV channels, 0 = it leaves them */
static void t3d_walk_set(int on, ULONGLONG now)
{
    if (!g_t3dOn || !g_t || !on == !g_walkAll)
        return;
    EnterCriticalSection(&g_tcs);
    if (on) {
        int i, j, best = -1, bestN = 0;
        for (i = 0; i < g_ntp; i++) {
            T3P *t = &g_tp[i];
            int c = 0;
            if (now - t->last > 3000 || !walk_size_ok(t))
                continue;
            for (j = 0; j < g_ntp; j++)
                if (now - g_tp[j].last <= 3000 && g_tp[j].w == t->w && g_tp[j].h == t->h && g_tp[j].cw == t->cw &&
                    g_tp[j].ch == t->ch)
                    c++;
            if (c > bestN) {
                bestN = c;
                best = i;
            }
        }
        g_tgt = 0;
        if (best >= 0) {
            t3d_game_colors(g_tp[best].p);
            g_tgtW = g_tp[best].w;
            g_tgtH = g_tp[best].h;
            g_tgtCW = g_tp[best].cw;
            g_tgtCH = g_tp[best].ch;
        } else { /* the size of the TV channels in the game */
            g_tgtW = 1920;
            g_tgtH = 1088;
            g_tgtCW = 960;
            g_tgtCH = 544;
        }
        g_walkSeenN = 0;
        g_front = -1;
        g_tgtGen++;
        g_walkPaintAt = (LONG64)now;
        InterlockedExchange(&g_walkAll, 1);
        splog("console (walking): the player left the TV and it went back to the channels; Stremio goes into the channels "
              "of %dx%d (%d playing now)",
              g_tgtW, g_tgtH, bestN);
    } else {
        InterlockedExchange(&g_walkAll, 0);
        g_tgtW = g_tgtH = g_tgtCW = g_tgtCH = 0;
        g_front = -1;
        g_tgtGen++;
        splog("console (walking): Stremio left the TV channels (%ld frames painted on them)", s_walkPaint);
    }
    LeaveCriticalSection(&g_tcs);
    if (g_tEvent)
        SetEvent(g_tEvent);
}

/* ------------------------------------------------------------ start / tick */
static void t3d_init(void)
{
    wchar_t name[96];
    HANDLE map;
    g_t3dOn = ini_int(L"Screen3D", L"Enabled", 1);
    if (!g_t3dOn) {
        splog("screen 3D: off ([Screen3D] Enabled=0): the app opens only in 2D");
        return;
    }
    g_t3dFit = !ini_int(L"Screen3D", L"Stretch", 1);
    g_t3dMatrix = ini_int(L"Screen3D", L"Matrix", 601) == 709 ? 709 : 601;
    g_t3dFull = ini_int(L"Screen3D", L"FullRange", 1);
    g_t3dAuto = ini_int(L"Screen3D", L"GameColors", 1);
    g_t3dLinear = ini_int(L"Screen3D", L"Linear", 1);
    g_t3dSwapC = ini_int(L"Screen3D", L"SwapChroma", 0);
    g_t3dAllow2D = ini_int(L"Screen3D", L"Allow2D", 0);
    g_muteCfg = ini_int(L"Console", L"MuteChannels", 1);
    t3d_lin_init();
    t3d_set_coef();
    InitializeCriticalSection(&g_tcs);
    _snwprintf(name, 96, L"Local\\StremioVI.%lu.screen", GetCurrentProcessId());
    name[95] = 0;
    map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, T3D_SIZE, name);
    if (!map) {
        splog("screen 3D: CreateFileMapping failed (%lu); app only in 2D", GetLastError());
        g_t3dOn = 0;
        return;
    }
    g_t = (volatile LONG *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, T3D_SIZE);
    if (!g_t) {
        splog("screen 3D: MapViewOfFile failed (%lu); app only in 2D", GetLastError());
        g_t3dOn = 0;
        return;
    }
    g_tBase = (BYTE *)g_t + T3D_HDR;
    _snwprintf(name, 96, L"Local\\StremioVI.%lu.screen.frame", GetCurrentProcessId());
    name[95] = 0;
    g_tEvent = CreateEventW(NULL, FALSE, FALSE, name);
    g_t[T_VERSION] = 1;
    g_t[T_MAGIC] = T3D_MAGIC;
    {
        HANDLE th = CreateThread(NULL, 0, t3d_worker, NULL, 0, NULL);
        if (th)
            CloseHandle(th);
    }
    splog("screen 3D: on (stretch=%d colours=BT.%d %s%s linear=%d swapCr/Cb=%d channel mute=%d)", !g_t3dFit,
          g_t3dMatrix, g_t3dFull ? "full range" : "limited range", g_t3dAuto ? " or the game's" : "",
          g_t3dLinear, g_t3dSwapC, g_muteCfg);
}

static void t3d_tick(ULONGLONG now)
{
    static ULONGLONG wantSince, nextStat;
    static LONG lastPainted, lastConvN, lastConvMs;
    LONG want;
    int i, n = 0;
    if (!g_t3dOn || !g_t)
        return;
    want = g_t[T_WANT] && host_alive();
    /* the app left the TV without closing (it went to the phone): the TV goes back to the game and the phone is announced */
    if (g_t[T_MODE] != 1 && tv_drop_app())
        g_lastWant = 0;
    if (g_t[T_MODE] == 0 && g_t[T_GPUON]) {
        /* phone: the image goes straight to the phone's screen (phone.c), without the game's videos */
        if (want != g_lastWant) {
            g_lastWant = want;
            EnterCriticalSection(&g_tcs);
            if (g_tgt) /* lets go of a video of the game that was in use (TV) before announcing the phone */
                t3d_set_target(NULL, now, want ? "the phone" : "app closed", 0, 0);
            LeaveCriticalSection(&g_tcs);
            if (want)
                gp_announce();
        }
        return;
    }
    /* the TV's console: the app covers the whole screen of the console (tv.c), without the game's videos */
    if (tv_t3d(want, now))
        return;
    EnterCriticalSection(&g_tcs);
    for (i = 0; i < g_ntp; i++)
        if (now - g_tp[i].last < 1500)
            n++;
    g_t[T_NPLAYERS] = n;
    if (want != g_lastWant) {
        g_lastWant = want;
        g_userNone = 0;
        if (want) {
            wantSince = now;
            g_lastCycle = g_t[T_CYCLE];
            if (!g_t[T_DLLON])
                splog("screen 3D: the hook of the videos is not active; the app stays in 2D");
            else
                t3d_pick(now, 0, "app open");
        } else if (g_tgt) {
            t3d_set_target(NULL, now, "app closed", 0, 0);
        }
    }
    if (want && g_t[T_DLLON]) {
        LONG c = g_t[T_CYCLE];
        if (c != g_lastCycle) {
            g_lastCycle = c;
            t3d_pick(now, 1, "asked with the controller (LB+RB)");
        } else if (!g_tgt && !g_userNone && now - wantSince < 2500) {
            t3d_pick(now, 0, NULL);
        }
        if (g_tgt) {
            T3P *t = t3p_find(g_tgt);
            if (!t || now - t->last > 2000)
                t3d_set_target(NULL, now, "the game's video stopped playing", 0, 0);
        }
    }
    LeaveCriticalSection(&g_tcs);
    if (now >= nextStat) {
        LONG p = g_t[T_PAINTED], cn = g_convN, cm = g_convMs;
        if (nextStat && g_tgt && p != lastPainted)
            splog("screen 3D: %ld frames painted in 10 s; app sending %.1f frames/s (copy %ld ms); conversion %.1f ms",
                  p - lastPainted, g_t[T_HOSTFPS] / 10.0, g_t[T_CAPMS],
                  cn != lastConvN ? (double)(cm - lastConvMs) / (cn - lastConvN) : 0.0);
        lastPainted = p;
        lastConvN = cn;
        lastConvMs = cm;
        nextStat = now + 10000;
    }
}
