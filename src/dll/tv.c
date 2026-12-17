/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * tv.c - Stremio on the video game console of the TV in the game (the "Games" tab of the console).
 *
 * The console draws its screen into a 2048x2048 texture (R8G8B8A8_UNORM_SRGB) that is stretched over a
 * 16:9 TV (so everything in it is "tall and thin": 1 pixel of the texture is 9/16 shorter on the TV).
 * With the same D3D12 hooks as the phone (phone.c), this file:
 *   - recognises that texture (2048x2048, created with the TV/console on) and reads two bands of it
 *     back (the bar at the top and the row of games) to know if the Games tab is on screen and which
 *     game is selected, and to keep the image of the tiles;
 *   - draws a 4th game, "Stremio", after the last one: its edge shows at the right of the row; with the
 *     last game selected, pressing right selects Stremio (the row moves one place and the big picture
 *     shows Stremio) and A opens the app;
 *   - with the app open, the image of Stremio covers the whole screen of the console, on the TV.
 * All of it only in memory: remove the mod from the mods folder and nothing is left.
 */

#define TV_W 2048
#define TV_H 2048
#define TV_PITCH 8192u
#define TV_FRAME ((size_t)TV_PITCH * TV_H)
#define TV_NUP 4
#define TV_NRB 3
#define TV_TOPR 160 /* rows of the bar at the top that are read back */
#define TV_BOT0 1440 /* first row of the band at the bottom that is read back */
#define TV_RBROWS (TV_TOPR + TV_H - TV_BOT0)
#define TV_RBSIZE ((size_t)TV_PITCH * TV_RBROWS)
/* row of games (measured on the console's screen) */
#define TV_SX0 35 /* x of the 1st tile */
#define TV_SW 646 /* width of a tile */
#define TV_SP 666 /* step between tiles */
#define TV_TY 1596 /* top of the tiles */
#define TV_TH 396 /* height of a tile */
#define TV_CH (TV_H - TV_TY) /* tile + reflection below */
/* selected tile: white frame (3 px at the sides, 6 at the top, 5 at the bottom) */
#define TV_FX0 28
#define TV_FX1 686
#define TV_FY0 1587
#define TV_FY1 2004
#define TV_IX0 31
#define TV_IY0 1593
#define TV_IW 652
#define TV_IH 406
#define TV_PEEK 15 /* visible part of a tile that is off the screen */
#define TV_PEEKP 256u
#define TV_PEEKSZ ((size_t)TV_PEEKP * TV_CH)
#define TV_HEROH 1600 /* rows with art; below it is black (behind the tiles) */
#define TV_ASP 0.5625f /* 9/16 */

enum { TS_OFF = 0, TS_GAMES = 1, TS_TILE = 2 };

static int g_tvOn = 1, g_tvCtxBtn;
static ID3D12Resource *volatile g_tvRes[4]; /* textures where the Games tab was seen */
static volatile LONG64 g_tvSeenAt, g_tvConfAt;
static volatile LONG g_tvFmt = 29, g_tvLogRes;
static volatile LONG g_tvWantRes, g_tvReady, g_tvFailed;
static ID3D12Resource *g_tvUp[TV_NUP];
static BYTE *g_tvUpMap[TV_NUP];
static volatile LONG64 g_tvUpRec[TV_NUP], g_tvUpFence[TV_NUP];
static volatile LONG g_tvUpBgra[TV_NUP];
static volatile LONG g_tvAppFront = -1, g_tvTileBuf = -1;
static ID3D12Resource *g_tvRb[TV_NRB];
static volatile LONG64 g_tvRbAt[TV_NRB], g_tvRbFence[TV_NRB];
static ID3D12Resource *volatile g_tvRbFrom[TV_NRB];
static volatile LONG g_tvRbFmt[TV_NRB], g_tvRbNext;
static volatile LONG64 g_tvLastRb;
static ID3D12Resource *g_tvPeekBuf;
static BYTE *g_tvPeekMap;
static volatile LONG g_tvPeekFmt; /* format the edge is ready in (0 = not yet) */
static volatile LONG g_tvState, g_tvGames, g_tvFocus = -1, g_tvAppOn;
static volatile LONG64 g_tvDetAt;
/* app on the TV: when it was last drawn; walking mode (RB + B) */
static volatile LONG64 g_tvPaintAt;
static volatile LONG g_tvWalk, g_tvWalkFmt = 29;
static ID3D12Resource *volatile g_tvWalkRt[8];
static volatile LONG g_tvWalkRtN;
static volatile LONG s_tvInj, s_tvCopy, s_tvRb, s_tvRbDone, s_tvPeek, s_tvConv, s_tvComp;
/* only the background work (gp_worker) touches these */
static BYTE *g_tvBand, *g_tvHero, *g_tvComp, *g_tvArtF, *g_tvArtU, *g_tvRowA, *g_tvRowB, *g_tvRowO;
static BYTE *g_capT[3], *g_capNav, *g_navA, *g_navMin;
static int g_capQ[3], g_capBgra = -1, g_navOk, g_navSeen, g_tvArtOk;
static LONG g_capGen;

/* ======================================================= the console's texture */
static int tv_desc_match(const D3D12_RESOURCE_DESC *d, const D3D12_RENDER_TARGET_VIEW_DESC *vd)
{
    if (!g_tvOn || !g_sh || d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->Width != TV_W ||
        d->Height != TV_H || d->DepthOrArraySize != 1 || d->SampleDesc.Count != 1 ||
        !(fmt_rgba8(d->Format) || fmt_bgra8(d->Format)) || !rtv_view_ok(vd))
        return 0;
    /* TV/console active; in walking mode also after leaving the console, with the same format as its screen */
    if (!g_sh[SH_TVACTIVE] && !(g_tvWalk && (LONG)d->Format == g_tvWalkFmt))
        return 0;
    if (InterlockedCompareExchange(&g_tvLogRes, 1, 0) == 0)
        splog("console: 2048x2048 screen texture (format %d, %u level(s)) drawn with the TV on",
              (int)d->Format, (unsigned)d->MipLevels);
    return 1;
}

static int tv_res_ok(ID3D12Resource *r)
{
    int i;
    for (i = 0; i < 4; i++)
        if (g_tvRes[i] == r)
            return 1;
    return 0;
}

static int tv_res_add(ID3D12Resource *r)
{
    int i;
    if (tv_res_ok(r))
        return 0;
    for (i = 0; i < 4; i++)
        if (!g_tvRes[i]) {
            g_tvRes[i] = r;
            return 1;
        }
    g_tvRes[3] = r;
    return 1;
}

static void tv_res_clear(void)
{
    int i;
    for (i = 0; i < 4; i++)
        g_tvRes[i] = NULL;
}

/* barrier only on the main image (subresource 0) of the console's texture */
static void tv_bar(ID3D12GraphicsCommandList *l, LState *st, ID3D12Resource *rt, int from, int to)
{
    if (gp_enhanced(l, st)) {
        D3D12_TEXTURE_BARRIER tb;
        D3D12_BARRIER_GROUP g;
        memset(&tb, 0, sizeof tb);
        memset(&g, 0, sizeof g);
        tb.SyncBefore = k_sync[from];
        tb.SyncAfter = k_sync[to];
        tb.AccessBefore = k_acc[from];
        tb.AccessAfter = k_acc[to];
        tb.LayoutBefore = k_lay[from];
        tb.LayoutAfter = k_lay[to];
        tb.pResource = rt;
        tb.Subresources.IndexOrFirstMipLevel = 0; /* NumMipLevels = 0: it is a subresource index */
        tb.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
        g.Type = D3D12_BARRIER_TYPE_TEXTURE;
        g.NumBarriers = 1;
        g.pTextureBarriers = &tb;
        if (o_bar)
            o_bar(st->l7, 1, &g);
        else
            st->l7->lpVtbl->Barrier(st->l7, 1, &g);
    } else {
        D3D12_RESOURCE_BARRIER b;
        memset(&b, 0, sizeof b);
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = rt;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = k_st[from];
        b.Transition.StateAfter = k_st[to];
        if (o_rbar)
            o_rbar(l, 1, &b);
        else
            l->lpVtbl->ResourceBarrier(l, 1, &b);
    }
}

/*
 * Called (by gp_inject) when the game has just finished drawing into the console's texture. It is in
 * the RENDER_TARGET layout. Reads the bands back (before our copy: it is the game's image) and covers
 * the screen with the app or with the row where Stremio is selected, or just adds the tile's edge.
 */
static void tv_inject(ID3D12GraphicsCommandList *l, LState *st, ID3D12Resource *rt, int fmt)
{
    ULONGLONG now = GetTickCount64();
    int bgra = fmt_bgra8(fmt) ? 1 : 0, copyK = -1, peek = 0, rbk = -1;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    D3D12_BOX b;
    InterlockedIncrement(&s_tvInj);
    g_tvSeenAt = (LONG64)now;
    g_tvFmt = fmt;
    if (!g_tvReady) {
        if (!g_tvWantRes) {
            g_tvWantRes = 1;
            if (g_gpEvent)
                SetEvent(g_gpEvent);
        }
        return;
    }
    /* app open: it goes to whatever TV screen the game draws (in walking mode, also after leaving the
       console); the row with the tile and the edge only go to the texture where the Games tab was seen */
    if (g_tvAppOn) {
        LONG f = g_tvAppFront;
        if (f >= 0 && f < TV_NUP && g_tvUpBgra[f] == bgra)
            copyK = f;
        if (g_tvWalk) {
            LONG n = g_tvWalkRtN, i;
            int seen = 0;
            for (i = 0; i < n && i < 8; i++)
                if (g_tvWalkRt[i] == rt)
                    seen = 1;
            if (!seen && n < 8) {
                g_tvWalkRt[n] = rt;
                InterlockedExchange(&g_tvWalkRtN, n + 1);
                splog("console (walking): the game draws screen %p (format %d) with the TV %s; Stremio goes into it", (void *)rt,
                      fmt, g_sh && g_sh[SH_TVACTIVE] ? "active" : "not in use (player walking)");
            }
        }
    }
    if (tv_res_ok(rt)) {
        LONG s0 = g_tvState, f;
        g_tvConfAt = (LONG64)now;
        if (copyK < 0 && s0 == TS_TILE) {
            f = g_tvTileBuf;
            if (f >= 0 && f < TV_NUP && g_tvUpBgra[f] == bgra)
                copyK = f;
        }
        if (copyK < 0 && !g_tvAppOn && s0 == TS_GAMES && g_tvGames && (LONG64)now - g_tvDetAt < 600 &&
            g_tvPeekFmt == fmt)
            peek = 1;
    }
    if (!g_tvAppOn && (LONG64)now - g_tvLastRb >= 120) {
        int tries;
        for (tries = 0; tries < TV_NRB; tries++) {
            int k = (int)((ULONG)InterlockedIncrement(&g_tvRbNext) % TV_NRB);
            LONG64 at = g_tvRbAt[k];
            if ((at == 0 || (at > 0 && (LONG64)now - at > 1500)) &&
                InterlockedCompareExchange64(&g_tvRbAt[k], (LONG64)now, at) == at) {
                rbk = k;
                break;
            }
        }
    }
    if (copyK < 0 && !peek && rbk < 0)
        return;

    if (rbk >= 0) {
        g_tvRbFence[rbk] = 0;
        g_tvRbFrom[rbk] = rt;
        g_tvRbFmt[rbk] = fmt;
        g_tvLastRb = (LONG64)now;
        tv_bar(l, st, rt, L_RT, L_CS);
        loc_tex(&src, rt);
        loc_buf(&dst, g_tvRb[rbk], fmt, TV_W, TV_TOPR, TV_PITCH);
        b.left = 0;
        b.top = 0;
        b.front = 0;
        b.right = TV_W;
        b.bottom = TV_TOPR;
        b.back = 1;
        l->lpVtbl->CopyTextureRegion(l, &dst, 0, 0, 0, &src, &b);
        loc_buf(&dst, g_tvRb[rbk], fmt, TV_W, TV_H - TV_BOT0, TV_PITCH);
        dst.PlacedFootprint.Offset = (UINT64)TV_PITCH * TV_TOPR;
        b.top = TV_BOT0;
        b.bottom = TV_H;
        l->lpVtbl->CopyTextureRegion(l, &dst, 0, 0, 0, &src, &b);
        st->tvRbMask |= 1 << rbk;
        g_tvLists = 1;
        InterlockedIncrement(&s_tvRb);
        tv_bar(l, st, rt, L_CS, (copyK >= 0 || peek) ? L_CD : L_RT);
    } else {
        tv_bar(l, st, rt, L_RT, L_CD);
    }
    if (copyK >= 0) {
        loc_tex(&dst, rt);
        loc_buf(&src, g_tvUp[copyK], fmt, TV_W, TV_H, TV_PITCH);
        l->lpVtbl->CopyTextureRegion(l, &dst, 0, 0, 0, &src, NULL);
        g_tvUpRec[copyK] = (LONG64)now;
        g_tvUpFence[copyK] = 0;
        st->tvUpMask |= 1 << copyK;
        g_tvLists = 1;
        InterlockedIncrement(&s_tvCopy);
        if (copyK == g_tvAppFront)
            g_tvPaintAt = (LONG64)now;
        tv_bar(l, st, rt, L_CD, L_RT);
    } else if (peek) {
        loc_tex(&dst, rt);
        loc_buf(&src, g_tvPeekBuf, fmt, TV_PEEKP / 4, TV_CH, TV_PEEKP);
        b.left = 0;
        b.top = 0;
        b.front = 0;
        b.right = TV_PEEK;
        b.bottom = TV_CH;
        b.back = 1;
        l->lpVtbl->CopyTextureRegion(l, &dst, TV_SX0 + 3 * TV_SP, TV_TY, 0, &src, &b);
        InterlockedIncrement(&s_tvPeek);
        tv_bar(l, st, rt, L_CD, L_RT);
    }
}

/* ExecuteCommandLists: fence v marks when the GPU has finished the lists with these copies */
static void tv_ecl_mark(LONG rb, LONG up, LONG64 v)
{
    int k;
    for (k = 0; k < TV_NRB; k++)
        if (rb & (1 << k))
            g_tvRbFence[k] = v;
    for (k = 0; k < TV_NUP; k++)
        if (up & (1 << k))
            g_tvUpFence[k] = v;
}

static int tv_create(void)
{
    ID3D12Device *dev = g_gpDev;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    D3D12_RANGE none = {0, 0};
    HRESULT hr;
    int i;
    if (!dev || !g_fence)
        return 0;
    memset(&hp, 0, sizeof hp);
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    rd.Width = TV_FRAME;
    for (i = 0; i < TV_NUP; i++) {
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  NULL, &k_iidResource, (void **)&g_tvUp[i]);
        if (SUCCEEDED(hr))
            hr = g_tvUp[i]->lpVtbl->Map(g_tvUp[i], 0, &none, (void **)&g_tvUpMap[i]);
        if (FAILED(hr) || !g_tvUpMap[i]) {
            splog("console: upload buffer %d failed (0x%08lx)", i, (unsigned long)hr);
            return 0;
        }
    }
    rd.Width = TV_PEEKSZ;
    hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              NULL, &k_iidResource, (void **)&g_tvPeekBuf);
    if (SUCCEEDED(hr))
        hr = g_tvPeekBuf->lpVtbl->Map(g_tvPeekBuf, 0, &none, (void **)&g_tvPeekMap);
    if (FAILED(hr) || !g_tvPeekMap) {
        splog("console: buffer of the edge failed (0x%08lx)", (unsigned long)hr);
        return 0;
    }
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    rd.Width = TV_RBSIZE;
    for (i = 0; i < TV_NRB; i++) {
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  NULL, &k_iidResource, (void **)&g_tvRb[i]);
        if (FAILED(hr)) {
            splog("console: readback buffer %d failed (0x%08lx)", i, (unsigned long)hr);
            return 0;
        }
    }
    g_tvBand = (BYTE *)malloc(TV_RBSIZE);
    g_tvHero = (BYTE *)malloc(TV_FRAME);
    g_tvComp = (BYTE *)malloc(TV_FRAME);
    g_tvArtF = (BYTE *)malloc((size_t)TV_IW * TV_IH * 4);
    g_tvArtU = (BYTE *)malloc((size_t)TV_SW * TV_TH * 4);
    g_tvRowA = (BYTE *)malloc(TV_PITCH);
    g_tvRowB = (BYTE *)malloc(TV_PITCH);
    g_tvRowO = (BYTE *)malloc(TV_PITCH);
    g_capNav = (BYTE *)malloc((size_t)TV_PITCH * TV_TOPR);
    g_navA = (BYTE *)malloc((size_t)TV_W * TV_TOPR);
    g_navMin = (BYTE *)malloc((size_t)TV_W * TV_TOPR);
    for (i = 0; i < 3; i++)
        g_capT[i] = (BYTE *)calloc((size_t)TV_SW * TV_CH, 4);
    if (!g_tvBand || !g_tvHero || !g_tvComp || !g_tvArtF || !g_tvArtU || !g_tvRowA || !g_tvRowB || !g_tvRowO ||
        !g_capNav || !g_navA || !g_navMin || !g_capT[0] || !g_capT[1] || !g_capT[2]) {
        splog("console: no memory for the images");
        return 0;
    }
    splog("console: %d upload buffers (%u MB) + %d readback buffers ready", TV_NUP,
          (unsigned)((TV_NUP * TV_FRAME) >> 20), TV_NRB);
    return 1;
}

/* free upload buffer: not the app's nor the row's, and the GPU has already finished copying from it */
static int tv_take(ULONGLONG now)
{
    UINT64 done = g_fence ? g_fence->lpVtbl->GetCompletedValue(g_fence) : 0;
    int i;
    for (i = 0; i < TV_NUP; i++) {
        LONG64 rec = g_tvUpRec[i], fv = g_tvUpFence[i];
        if (i == g_tvAppFront || i == g_tvTileBuf)
            continue;
        if (!rec || (fv > 0 && (UINT64)fv <= done && (LONG64)now - rec > 20) || (LONG64)now - rec > 400)
            return i;
    }
    return -1;
}

/* ======================================================= drawing (CPU, RGBA) */
static float tv_cl(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

static float tv_smooth(float e0, float e1, float x)
{
    float t = tv_cl((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void cblend(BYTE *p, float r, float g, float b, float a)
{
    if (a <= 0.0f)
        return;
    if (a > 1.0f)
        a = 1.0f;
    p[0] = (BYTE)tv_cl(p[0] + (r - p[0]) * a + 0.5f, 0.0f, 255.0f);
    p[1] = (BYTE)tv_cl(p[1] + (g - p[1]) * a + 0.5f, 0.0f, 255.0f);
    p[2] = (BYTE)tv_cl(p[2] + (b - p[2]) * a + 0.5f, 0.0f, 255.0f);
    p[3] = 255;
}

/* distance to a rounded square (negative inside) */
static float sd_rrect(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0, in = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

typedef struct {
    float nx[3], ny[3], c[3];
} TvTri;

static void tri_make(TvTri *t, const float *v)
{
    int i;
    for (i = 0; i < 3; i++) {
        float ax = v[i * 2], ay = v[i * 2 + 1], bx = v[((i + 1) % 3) * 2], by = v[((i + 1) % 3) * 2 + 1];
        float ox = v[((i + 2) % 3) * 2], oy = v[((i + 2) % 3) * 2 + 1];
        float nx = by - ay, ny = -(bx - ax), l = sqrtf(nx * nx + ny * ny);
        if (l <= 0)
            l = 1;
        nx /= l;
        ny /= l;
        if ((ox - ax) * nx + (oy - ay) * ny > 0) {
            nx = -nx;
            ny = -ny;
        }
        t->nx[i] = nx;
        t->ny[i] = ny;
        t->c[i] = -(ax * nx + ay * ny);
    }
}

static float sd_tri(const TvTri *t, float px, float py)
{
    float d = -1e9f;
    int i;
    for (i = 0; i < 3; i++) {
        float e = px * t->nx[i] + py * t->ny[i] + t->c[i];
        if (e > d)
            d = e;
    }
    return d;
}

/* Shapes in "screen" coordinates (same x, y * 9/16), drawn on the image of the texture. */
static void c_rrect(BYTE *img, int pitch, int iw, int ih, float cx, float cy, float hw, float hh, float r,
                    const float *top, const float *bot, float a, float glow, const float *gc, float ga)
{
    int x0 = (int)floorf(cx - hw - glow - 2), x1 = (int)ceilf(cx + hw + glow + 2);
    int y0 = (int)floorf((cy - hh - glow - 2) / TV_ASP), y1 = (int)ceilf((cy + hh + glow + 2) / TV_ASP), x, y;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > iw)
        x1 = iw;
    if (y1 > ih)
        y1 = ih;
    for (y = y0; y < y1; y++) {
        float sy = (y + 0.5f) * TV_ASP, u = tv_cl((sy - (cy - hh)) / (2.0f * hh), 0.0f, 1.0f);
        float cr = top[0] + (bot[0] - top[0]) * u, cg = top[1] + (bot[1] - top[1]) * u,
              cb = top[2] + (bot[2] - top[2]) * u;
        BYTE *row = img + (size_t)y * pitch;
        for (x = x0; x < x1; x++) {
            float d = sd_rrect(x + 0.5f, sy, cx, cy, hw, hh, r), cov;
            if (glow > 0 && gc && d > 0 && d < glow) {
                float t = 1.0f - d / glow;
                cblend(row + x * 4, gc[0], gc[1], gc[2], ga * t * t);
            }
            cov = tv_cl(0.5f - d, 0.0f, 1.0f);
            if (cov > 0)
                cblend(row + x * 4, cr, cg, cb, a * cov);
        }
    }
}

static void c_tri(BYTE *img, int pitch, int iw, int ih, const float *v, float r, float g, float b, float a)
{
    TvTri t;
    float mnx = v[0], mxx = v[0], mny = v[1], mxy = v[1];
    int i, x, y, x0, x1, y0, y1;
    for (i = 1; i < 3; i++) {
        mnx = v[i * 2] < mnx ? v[i * 2] : mnx;
        mxx = v[i * 2] > mxx ? v[i * 2] : mxx;
        mny = v[i * 2 + 1] < mny ? v[i * 2 + 1] : mny;
        mxy = v[i * 2 + 1] > mxy ? v[i * 2 + 1] : mxy;
    }
    tri_make(&t, v);
    x0 = (int)floorf(mnx - 2);
    x1 = (int)ceilf(mxx + 2);
    y0 = (int)floorf((mny - 2) / TV_ASP);
    y1 = (int)ceilf((mxy + 2) / TV_ASP);
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > iw)
        x1 = iw;
    if (y1 > ih)
        y1 = ih;
    for (y = y0; y < y1; y++) {
        float sy = (y + 0.5f) * TV_ASP;
        BYTE *row = img + (size_t)y * pitch;
        for (x = x0; x < x1; x++) {
            float cov = tv_cl(0.5f - sd_tri(&t, x + 0.5f, sy), 0.0f, 1.0f);
            if (cov > 0)
                cblend(row + x * 4, r, g, b, a * cov);
        }
    }
}

static void c_disc(BYTE *img, int pitch, int iw, int ih, float cx, float cy, float rad, float soft, float r, float g,
                   float b, float a)
{
    int x0 = (int)floorf(cx - rad - 2), x1 = (int)ceilf(cx + rad + 2), y0 = (int)floorf((cy - rad - 2) / TV_ASP),
        y1 = (int)ceilf((cy + rad + 2) / TV_ASP), x, y;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > iw)
        x1 = iw;
    if (y1 > ih)
        y1 = ih;
    for (y = y0; y < y1; y++) {
        float sy = (y + 0.5f) * TV_ASP;
        BYTE *row = img + (size_t)y * pitch;
        for (x = x0; x < x1; x++) {
            float dx = x + 0.5f - cx, dy = sy - cy, cov = tv_cl((rad - sqrtf(dx * dx + dy * dy)) / soft, 0.0f, 1.0f);
            if (cov > 0)
                cblend(row + x * 4, r, g, b, a * cov);
        }
    }
}

/*
 * Text as a mask (0..255), already squeezed horizontally (9/16) like the console's own texts: on the
 * TV it looks normal again. px = height of the font in rows of the texture.
 */
static BYTE *tv_text(const wchar_t *s, int px, int weight, int *ow, int *oh)
{
    HDC dc;
    HFONT f, of;
    HBITMAP bmp, ob;
    BITMAPINFO bi;
    SIZE sz;
    void *bits = NULL;
    BYTE *out = NULL;
    int W, H, w, x, y, n = (int)wcslen(s);
    *ow = *oh = 0;
    dc = CreateCompatibleDC(NULL);
    if (!dc)
        return NULL;
    f = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                    CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    of = (HFONT)SelectObject(dc, f);
    if (!GetTextExtentPoint32W(dc, s, n, &sz)) {
        sz.cx = px * n;
        sz.cy = px * 4 / 3;
    }
    W = sz.cx + px / 2 + 8;
    H = sz.cy + 8;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (bmp && bits) {
        ob = (HBITMAP)SelectObject(dc, bmp);
        memset(bits, 0, (size_t)W * H * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, 4, 4, s, n);
        GdiFlush();
        w = (int)ceilf(W * TV_ASP);
        out = (BYTE *)calloc((size_t)w * H, 1);
        if (out) {
            for (y = 0; y < H; y++) {
                const BYTE *row = (const BYTE *)bits + (size_t)y * W * 4;
                for (x = 0; x < w; x++) {
                    float s0 = x / TV_ASP, s1 = (x + 1) / TV_ASP, sum = 0;
                    int i;
                    for (i = (int)s0; i < W && i < s1; i++) {
                        float lo = s0 > i ? s0 : (float)i, hi = s1 < i + 1 ? s1 : (float)(i + 1);
                        sum += row[i * 4 + 1] * (hi - lo);
                    }
                    out[(size_t)y * w + x] = (BYTE)tv_cl(sum / (s1 - s0) + 0.5f, 0.0f, 255.0f);
                }
            }
            *ow = w;
            *oh = H;
        }
        SelectObject(dc, ob);
        DeleteObject(bmp);
    }
    SelectObject(dc, of);
    DeleteObject(f);
    DeleteDC(dc);
    return out;
}

/* rows/columns where the mask has ink */
static void mask_ink(const BYTE *m, int w, int h, int *top, int *bot, int *left)
{
    int x, y;
    *top = -1;
    *bot = -1;
    *left = w;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            if (m[(size_t)y * w + x] > 40) {
                if (*top < 0)
                    *top = y;
                *bot = y;
                if (x < *left)
                    *left = x;
            }
    if (*top < 0) {
        *top = 0;
        *bot = h - 1;
        *left = 0;
    }
}

static void c_mask(BYTE *img, int pitch, int iw, int ih, const BYTE *m, int w, int h, int ox, int oy, float r,
                   float g, float b, float a)
{
    int x, y;
    if (!m)
        return;
    for (y = 0; y < h; y++) {
        int yy = oy + y;
        if (yy < 0 || yy >= ih)
            continue;
        for (x = 0; x < w; x++) {
            int xx = ox + x;
            BYTE v = m[(size_t)y * w + x];
            if (xx < 0 || xx >= iw || !v)
                continue;
            cblend(img + (size_t)yy * pitch + (size_t)xx * 4, r, g, b, a * v / 255.0f);
        }
    }
}

/* text with the ink starting at (x, inkTop); vcenter >= 0: centres the ink on that row */
static void c_text(BYTE *img, int pitch, int iw, int ih, const wchar_t *s, int px, int weight, int x, int inkTop,
                   int vcenter, float a)
{
    int w, h, t, bo, l;
    BYTE *m = tv_text(s, px, weight, &w, &h);
    if (!m)
        return;
    mask_ink(m, w, h, &t, &bo, &l);
    if (vcenter >= 0)
        inkTop = vcenter - (bo - t) / 2;
    c_mask(img, pitch, iw, ih, m, w, h, x - l, inkTop - t, 255, 255, 255, a);
    free(m);
}

/* Stremio's icon: purple rounded square with a white "play" */
static void c_logo(BYTE *img, int pitch, int iw, int ih, float cx, float cy, float half, float glow)
{
    static const float top[3] = {164, 114, 255}, bot[3] = {94, 42, 206}, gc[3] = {150, 95, 255};
    float v[6];
    c_rrect(img, pitch, iw, ih, cx, cy, half, half, half * 0.30f, top, bot, 1.0f, glow, gc, 0.45f);
    v[0] = cx - half * 0.26f;
    v[1] = cy - half * 0.42f;
    v[2] = cx - half * 0.26f;
    v[3] = cy + half * 0.42f;
    v[4] = cx + half * 0.46f;
    v[5] = cy;
    c_tri(img, pitch, iw, ih, v, 255, 255, 255, 0.97f);
}

/* Stremio's tile in the row (RGBA art, w x h) */
static void tv_render_tile(BYTE *img, int w, int h)
{
    int x, y, pitch = w * 4;
    float hs = h * TV_ASP, cy = hs * 0.5f, half = hs * 0.27f, cx = w * 0.23f;
    for (y = 0; y < h; y++) {
        float sy = (y + 0.5f) * TV_ASP;
        BYTE *row = img + (size_t)y * pitch;
        for (x = 0; x < w; x++) {
            float t = tv_cl((x + 0.5f) / w * 0.75f + (1.0f - sy / hs) * 0.35f, 0.0f, 1.0f);
            float dx = (x + 0.5f - cx) / (hs * 1.1f), dy = (sy - cy) / (hs * 0.8f), g1 = expf(-(dx * dx + dy * dy) * 2.2f);
            row[x * 4 + 0] = (BYTE)tv_cl(30 + 95 * t + 60 * g1, 0.0f, 255.0f);
            row[x * 4 + 1] = (BYTE)tv_cl(16 + 50 * t + 28 * g1, 0.0f, 255.0f);
            row[x * 4 + 2] = (BYTE)tv_cl(72 + 160 * t + 80 * g1, 0.0f, 255.0f);
            row[x * 4 + 3] = 255;
        }
    }
    c_logo(img, pitch, w, h, cx, cy, half, half * 0.35f);
    c_text(img, pitch, w, h, L"STREMIO", (int)(h * 0.30f), FW_BLACK, (int)(cx + half + w * 0.045f), 0,
           (int)(cy / TV_ASP), 1.0f);
}

/* big picture with Stremio selected (RGBA 2048x2048; below the art it is black) */
static void tv_render_hero(BYTE *img)
{
    static const float bk[][7] = {{1130, 150, 85, 170, 120, 255, 0.10f}, {1710, 120, 55, 255, 120, 220, 0.12f},
                                  {1985, 380, 120, 140, 90, 255, 0.08f}, {1050, 610, 65, 255, 100, 210, 0.08f},
                                  {1880, 760, 85, 120, 150, 255, 0.10f}, {1290, 880, 48, 255, 160, 235, 0.13f},
                                  {1640, 1000, 105, 175, 85, 255, 0.07f}, {960, 300, 36, 210, 170, 255, 0.10f}};
    static const float mtop[3] = {150, 100, 250}, mbot[3] = {86, 36, 190}, mgc[3] = {140, 90, 255},
                       white[3] = {255, 255, 255};
    int x, y, i;
    float v[6];
    for (y = 0; y < TV_H; y++) {
        BYTE *row = img + (size_t)y * TV_PITCH;
        float sy = (y + 0.5f) * TV_ASP;
        if (y >= TV_HEROH) {
            for (x = 0; x < TV_W; x++) {
                row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 0;
                row[x * 4 + 3] = 255;
            }
            continue;
        }
        for (x = 0; x < TV_W; x++) {
            float sx = x + 0.5f, t = tv_cl(sx / 2048.0f * 0.8f + (1.0f - sy / 900.0f) * 0.3f, 0.0f, 1.0f);
            float dx = (sx - 1480.0f) / 820.0f, dy = (sy - 420.0f) / 560.0f, g1 = expf(-(dx * dx + dy * dy) * 1.7f), g2;
            dx = (sx - 1950.0f) / 520.0f;
            dy = (sy - 820.0f) / 330.0f;
            g2 = expf(-(dx * dx + dy * dy) * 2.0f);
            row[x * 4 + 0] = (BYTE)tv_cl(12 + 40 * t + 110 * g1 + 95 * g2, 0.0f, 255.0f);
            row[x * 4 + 1] = (BYTE)tv_cl(8 + 16 * t + 48 * g1 + 18 * g2, 0.0f, 255.0f);
            row[x * 4 + 2] = (BYTE)tv_cl(30 + 80 * t + 185 * g1 + 105 * g2, 0.0f, 255.0f);
            row[x * 4 + 3] = 255;
        }
    }
    for (i = 0; i < (int)(sizeof bk / sizeof bk[0]); i++)
        c_disc(img, TV_PITCH, TV_W, TV_HEROH, bk[i][0], bk[i][1], bk[i][2], 3.0f, bk[i][3], bk[i][4], bk[i][5],
               bk[i][6]);
    /* large mark at the right (like the art of the games) */
    c_rrect(img, TV_PITCH, TV_W, TV_HEROH, 1480, 470, 300, 300, 90, mtop, mbot, 0.92f, 90.0f, mgc, 0.30f);
    c_rrect(img, TV_PITCH, TV_W, TV_HEROH, 1480, 330, 276, 120, 70, white, white, 0.06f, 0, NULL, 0);
    v[0] = 1408;
    v[1] = 350;
    v[2] = 1408;
    v[3] = 590;
    v[4] = 1624;
    v[5] = 470;
    c_tri(img, TV_PITCH, TV_W, TV_HEROH, v, 255, 255, 255, 0.95f);
    /* darkens the left (where the texts are), the top (the bar) and the bottom (before the tiles) */
    for (y = 0; y < TV_HEROH; y++) {
        BYTE *row = img + (size_t)y * TV_PITCH;
        float top = y < 300 ? 0.40f * (1.0f - y / 300.0f) : 0.0f, bot = 0.6f * tv_smooth(1250, 1590, (float)y);
        for (x = 0; x < TV_W; x++) {
            float a = x < 760 ? 1.0f - tv_smooth(180, 720, x + 0.5f) : 0.0f;
            a = 1.0f - (1.0f - a) * (1.0f - top) * (1.0f - bot);
            if (y >= 1590)
                a = 1.0f;
            cblend(row + x * 4, 0, 0, 0, a);
        }
    }
    /* glow above the selected tile (3rd place) */
    for (y = 1465; y < TV_FY0; y++) {
        BYTE *row = img + (size_t)y * TV_PITCH;
        float a = 0.53f * powf((y - 1465) / 122.0f, 1.15f);
        for (x = TV_FX0 + 2 * TV_SP - 10; x < TV_FX1 + 2 * TV_SP + 10 && x < TV_W; x++) {
            float e = tv_cl((x - (TV_FX0 + 2 * TV_SP - 10)) / 50.0f, 0.0f, 1.0f) *
                      tv_cl((TV_FX1 + 2 * TV_SP + 10 - x) / 50.0f, 0.0f, 1.0f);
            cblend(row + x * 4, 255, 255, 255, a * e);
        }
    }
    /* logo + name, title, description and hint (same positions as the texts of the games) */
    c_logo(img, TV_PITCH, TV_W, TV_HEROH, 160, 372, 92, 40);
    c_text(img, TV_PITCH, TV_W, TV_HEROH, L"STREMIO", 230, FW_BLACK, 286, 0, (int)(372 / TV_ASP), 1.0f);
    c_text(img, TV_PITCH, TV_W, TV_HEROH, L"Stremio", 50, FW_BOLD, 38, 1091, -1, 1.0f);
    c_text(img, TV_PITCH, TV_W, TV_HEROH, TX(L"Movies, series and live channels from your Stremio account,",
              L"Filmes, séries e canais ao vivo da sua conta do Stremio,"),
           40, FW_NORMAL, 38, 1184, -1, 1.0f);
    c_text(img, TV_PITCH, TV_W, TV_HEROH,
           TX(L"now on the console's TV. With sound, subtitles and a cursor",
              L"agora na TV do console. Com som, legendas e a bolinha"),
           40, FW_NORMAL, 38, 1237, -1, 1.0f);
    c_text(img, TV_PITCH, TV_W, TV_HEROH,
           TX(L"to click, just like the real app.", L"para clicar, igual ao app de verdade."), 40, FW_NORMAL, 38,
           1290, -1, 1.0f);
    v[0] = 42;
    v[1] = 780;
    v[2] = 42;
    v[3] = 800;
    v[4] = 60;
    v[5] = 790;
    c_tri(img, TV_PITCH, TV_W, TV_HEROH, v, 255, 255, 255, 1.0f);
    c_text(img, TV_PITCH, TV_W, TV_HEROH, TX(L"Press A to open", L"Aperte A para abrir"), 42, FW_SEMIBOLD, 76, 0,
           (int)(790 / TV_ASP), 1.0f);
}

static void tv_render_art(void)
{
    ULONGLONG t0 = GetTickCount64();
    tv_render_hero(g_tvHero);
    tv_render_tile(g_tvArtF, TV_IW, TV_IH);
    tv_render_tile(g_tvArtU, TV_SW, TV_TH);
    g_tvArtOk = 1;
    splog("console: art of Stremio's tile ready (%llu ms)", (unsigned long long)(GetTickCount64() - t0));
}

/* ======================================================= recognise the Games tab */
typedef struct {
    int games, focus, tab, other, gapL, gapR, bord[3], lum[3];
} TvDet;

static const BYTE *tvb(int x, int y)
{
    int r = y < TV_TOPR ? y : y - TV_BOT0 + TV_TOPR;
    return g_tvBand + (size_t)r * TV_PITCH + (size_t)x * 4;
}

static int tvb_min(int x, int y)
{
    const BYTE *p = tvb(x, y);
    int m = p[0] < p[1] ? p[0] : p[1];
    return m < p[2] ? m : p[2];
}

static int tvb_lum(int x, int y)
{
    const BYTE *p = tvb(x, y);
    return (p[0] + 2 * p[1] + p[2]) >> 2;
}

/* average brightness of the gap between two tiles (the darkest column of x0..x1) */
static int tv_gap(int x0, int x1)
{
    int best = 255, x, y;
    for (x = x0; x <= x1; x++) {
        int s = 0, n = 0;
        for (y = 1650; y < 1950; y += 10, n++)
            s += tvb_lum(x, y);
        if (s / n < best)
            best = s / n;
    }
    return best;
}

static void tv_detect(TvDet *d)
{
    int k, x, y, n, ok, best = -1, nb = 0;
    long s;
    memset(d, 0, sizeof *d);
    d->focus = -1;
    for (x = 90; x < 240; x++) /* Games tab selected (white strip at the top) */
        if (tvb_min(x, 3) >= 200)
            d->tab++;
    for (x = 240; x < 760; x++) /* no other tab selected */
        if (tvb_min(x, 3) >= 200)
            d->other++;
    d->gapL = tv_gap(687, 692);
    d->gapR = tv_gap(1353, 1358);
    for (k = 0; k < 3; k++) {
        int off = k * TV_SP;
        ok = 0;
        n = 0;
        for (y = 1588; y <= 1591; y++)
            for (x = 80 + off; x < 630 + off; x += 10, n++)
                if (tvb_min(x, y) >= 200)
                    ok++;
        for (y = 2000; y <= 2002; y++)
            for (x = 80 + off; x < 630 + off; x += 10, n++)
                if (tvb_min(x, y) >= 200)
                    ok++;
        for (y = 1620; y < 1970; y += 10, n += 2) {
            if (tvb_min(29 + off, y) >= 200)
                ok++;
            if (tvb_min(684 + off, y) >= 200)
                ok++;
        }
        d->bord[k] = ok * 100 / n;
        for (s = 0, n = 0, y = 1650; y < 1940; y += 20)
            for (x = TV_SX0 + off + 60; x < TV_SX0 + off + 586; x += 20, n++)
                s += tvb_lum(x, y);
        d->lum[k] = (int)(s / n);
        if (d->bord[k] >= 75) {
            best = k;
            nb++;
        }
    }
    if (nb == 1) {
        int clean = 1;
        for (k = 0; k < 3; k++)
            if (k != best && d->bord[k] > 25)
                clean = 0;
        if (clean)
            d->focus = best;
    }
    d->games = d->tab >= 100 && d->other < 40 && d->gapL < 60 && d->gapR < 60 && d->focus >= 0 && d->lum[0] > 15 &&
               d->lum[1] > 15 && d->lum[2] > 15;
}

/* bar at the top: how much each pixel is "white of the interface" (text/icon) and not art of a game.
   g_navMin = the lowest value of each point among the pictures of the bar with different games behind
   (the text stays white in all of them, the art does not). The background of each point is estimated
   by the minimum around it (the text is thin, the art is not). */
static void tv_nav_matte(void)
{
    static BYTE tmp[TV_TOPR * TV_W];
    const BYTE *mn = g_navMin;
    int x, y, i;
    for (y = 0; y < TV_TOPR; y++)
        for (x = 0; x < TV_W; x++) {
            int a = x - 7 < 0 ? 0 : x - 7, b = x + 7 >= TV_W ? TV_W - 1 : x + 7, m = 255;
            for (i = a; i <= b; i++)
                if (mn[y * TV_W + i] < m)
                    m = mn[y * TV_W + i];
            tmp[y * TV_W + x] = (BYTE)m;
        }
    for (y = 0; y < TV_TOPR; y++)
        for (x = 0; x < TV_W; x++) {
            int a = y - 9 < 0 ? 0 : y - 9, b = y + 9 >= TV_TOPR ? TV_TOPR - 1 : y + 9, m = 255, v = mn[y * TV_W + x],
                al = 0;
            for (i = a; i <= b; i++)
                if (tmp[i * TV_W + x] < m)
                    m = tmp[i * TV_W + x];
            /* only where the bar has text (tabs, x 266-694) or icons (x 1500-2000), rows 87-147 */
            if (y >= 84 && y < 152 && ((x >= 240 && x < 720) || (x >= 1480 && x < 2016)) && v > m + 32 &&
                m < 220) {
                /* small differences are texture of the art, not interface */
                al = (v - m - 32) * 255 / (255 - m - 32);
                al = al * 10 / 9;
                if (al > 255)
                    al = 255;
            }
            g_navA[y * TV_W + x] = (BYTE)al;
        }
}

/* keeps the tiles (with the reflection) and the bar at the top from the game's image */
static void tv_capture(const TvDet *d, int bgra, ULONGLONG now)
{
    static ULONGLONG lastNav, lastTiles;
    int k, y, x;
    if (g_capBgra != bgra) {
        g_capBgra = bgra;
        g_capQ[0] = g_capQ[1] = g_capQ[2] = 0;
        g_navOk = 0;
        g_navSeen = 0;
    }
    if (now - lastTiles >= 250 || !g_capQ[0] || !g_capQ[1] || !g_capQ[2]) {
        lastTiles = now;
        for (k = 0; k < 3; k++) {
            int x0 = TV_SX0 + k * TV_SP;
            BYTE *o = g_capT[k];
            if (d->focus != k) {
                for (y = 0; y < TV_CH; y++)
                    memcpy(o + (size_t)y * TV_SW * 4, tvb(x0, TV_TY + y), (size_t)TV_SW * 4);
                g_capQ[k] = 2;
            } else if (g_capQ[k] < 2) {
                /* only seen while selected: uses the inner part of the frame, reduced */
                for (y = 0; y < TV_TH; y++) {
                    int sy = TV_IY0 + y * TV_IH / TV_TH;
                    for (x = 0; x < TV_SW; x++)
                        memcpy(o + ((size_t)y * TV_SW + x) * 4, tvb(TV_IX0 + k * TV_SP + x * TV_IW / TV_SW, sy), 4);
                }
                for (y = TV_TH; y < TV_CH; y++)
                    for (x = 0; x < TV_SW; x++) {
                        BYTE *p = o + ((size_t)y * TV_SW + x) * 4;
                        p[0] = p[1] = p[2] = 0;
                        p[3] = 255;
                    }
                g_capQ[k] = 1;
            }
        }
        g_capGen++;
    }
    /* bar at the top: one picture per selected game (different backgrounds), at most 1 per second */
    if (d->focus >= 0 && d->focus < 3 && (now - lastNav >= 1000 || !(g_navSeen & (1 << d->focus)))) {
        lastNav = now;
        for (y = 0; y < TV_TOPR; y++) {
            const BYTE *s = tvb(0, y);
            BYTE *mn = g_navMin + (size_t)y * TV_W;
            for (x = 0; x < TV_W; x++) {
                int m = s[x * 4] < s[x * 4 + 1] ? s[x * 4] : s[x * 4 + 1];
                if (s[x * 4 + 2] < m)
                    m = s[x * 4 + 2];
                if (!g_navSeen || m < mn[x])
                    mn[x] = (BYTE)m;
            }
        }
        /* the left part (home and the Games tab) is copied straight: preferably with the 3rd game */
        if (d->focus == 2 || !g_navOk)
            for (y = 0; y < TV_TOPR; y++)
                memcpy(g_capNav + (size_t)y * TV_PITCH, tvb(0, y), TV_PITCH);
        if (!(g_navSeen & (1 << d->focus)))
            splog("console: bar at the top captured with game %d behind it", d->focus + 1);
        g_navSeen |= 1 << d->focus;
        tv_nav_matte();
        g_navOk = 1;
        g_capGen++;
    }
}

/* ======================================================= put the images together */
/* RGBA (normal order) -> order of the texture */
static void tv_put_px(BYTE *o, const BYTE *c, int bgra)
{
    o[0] = bgra ? c[2] : c[0];
    o[1] = c[1];
    o[2] = bgra ? c[0] : c[2];
    o[3] = 255;
}

static void tv_blit_cap(BYTE *dst, int dx, const BYTE *cap, int sx, int w)
{
    int y;
    for (y = 0; y < TV_CH; y++)
        memcpy(dst + (size_t)(TV_TY + y) * TV_PITCH + (size_t)dx * 4, cap + ((size_t)y * TV_SW + sx) * 4, (size_t)w * 4);
}

/* the row with Stremio selected: the 2nd and the 3rd game move one place to the left */
static void tv_compose(int bgra)
{
    BYTE *d = g_tvComp;
    int x, y, sx2 = TV_FX0 + 2 * TV_SP, ex2 = TV_FX1 + 2 * TV_SP;
    if (!bgra) {
        memcpy(d, g_tvHero, TV_FRAME);
    } else {
        for (y = 0; y < TV_H; y++) {
            const BYTE *s = g_tvHero + (size_t)y * TV_PITCH;
            BYTE *o = d + (size_t)y * TV_PITCH;
            for (x = 0; x < TV_W; x++)
                tv_put_px(o + x * 4, s + x * 4, 1);
        }
    }
    /* the console's bar (tabs and icons) over Stremio's art */
    if (g_navOk) {
        for (y = 0; y < TV_TOPR; y++) {
            const BYTE *c = g_capNav + (size_t)y * TV_PITCH;
            const BYTE *al = g_navA + (size_t)y * TV_W;
            BYTE *o = d + (size_t)y * TV_PITCH;
            memcpy(o, c, 240 * 4); /* home, Games tab selected (the same black background) */
            for (x = 240; x < TV_W; x++) {
                int a = al[x], ch;
                if (!a)
                    continue;
                for (ch = 0; ch < 3; ch++)
                    o[x * 4 + ch] = (BYTE)(o[x * 4 + ch] + ((255 - o[x * 4 + ch]) * a + 127) / 255);
            }
        }
    }
    /* edge of the 1st game at the left, 2nd and 3rd games at places 1 and 2 */
    if (g_capQ[0])
        tv_blit_cap(d, 0, g_capT[0], TV_SW - TV_PEEK, TV_PEEK);
    if (g_capQ[1])
        tv_blit_cap(d, TV_SX0, g_capT[1], 0, TV_SW);
    if (g_capQ[2])
        tv_blit_cap(d, TV_SX0 + TV_SP, g_capT[2], 0, TV_SW);
    /* Stremio selected at place 3: white frame, art and reflection */
    for (y = TV_FY0; y < TV_FY1; y++)
        for (x = sx2; x < ex2; x++) {
            BYTE *o = d + (size_t)y * TV_PITCH + (size_t)x * 4;
            o[0] = o[1] = o[2] = o[3] = 255;
        }
    for (y = 0; y < TV_IH; y++)
        for (x = 0; x < TV_IW; x++)
            tv_put_px(d + (size_t)(TV_IY0 + y) * TV_PITCH + (size_t)(TV_IX0 + 2 * TV_SP + x) * 4,
                      g_tvArtF + ((size_t)y * TV_IW + x) * 4, bgra);
    for (y = TV_FY1; y < TV_H; y++) {
        int r = y - TV_FY1;
        float a = y >= 2041 ? 0.9f : 0.55f * (1.0f - r / 40.0f) + 0.1f;
        for (x = sx2; x < ex2; x++) {
            BYTE *o = d + (size_t)y * TV_PITCH + (size_t)x * 4, c[4];
            if (y >= 2041) {
                c[0] = c[1] = c[2] = 255;
            } else {
                int ix = x - (TV_IX0 + 2 * TV_SP), iy = TV_IH - 1 - r;
                const BYTE *s;
                if (ix < 0)
                    ix = 0;
                if (ix >= TV_IW)
                    ix = TV_IW - 1;
                s = g_tvArtF + ((size_t)iy * TV_IW + ix) * 4;
                c[0] = s[0];
                c[1] = s[1];
                c[2] = s[2];
            }
            c[3] = 255;
            {
                BYTE t[4];
                tv_put_px(t, c, bgra);
                o[0] = (BYTE)(o[0] + (t[0] - o[0]) * a);
                o[1] = (BYTE)(o[1] + (t[1] - o[1]) * a);
                o[2] = (BYTE)(o[2] + (t[2] - o[2]) * a);
                o[3] = 255;
            }
        }
    }
    InterlockedIncrement(&s_tvComp);
}

/* edge of Stremio's tile (off the screen, after the last game) */
static void tv_prep_peek(LONG fmt)
{
    int bgra = fmt_bgra8(fmt) ? 1 : 0, x, y;
    BYTE row[TV_PEEKP];
    for (y = 0; y < TV_CH; y++) {
        memset(row, 0, sizeof row);
        for (x = 0; x < TV_PEEK; x++) {
            BYTE *o = row + x * 4;
            if (y < TV_TH) {
                tv_put_px(o, g_tvArtU + ((size_t)y * TV_SW + x) * 4, bgra);
            } else {
                int r = y - TV_TH;
                const BYTE *s = g_tvArtU + ((size_t)(TV_TH - 1 - r) * TV_SW + x) * 4;
                float a = 0.35f * (1.0f - r / (float)(TV_CH - TV_TH));
                BYTE c[4];
                c[0] = (BYTE)(s[0] * a);
                c[1] = (BYTE)(s[1] * a);
                c[2] = (BYTE)(s[2] * a);
                c[3] = 255;
                tv_put_px(o, c, bgra);
            }
        }
        memcpy(g_tvPeekMap + (size_t)y * TV_PEEKP, row, TV_PEEKP);
    }
    MemoryBarrier();
    g_tvPeekFmt = fmt;
}

/* frame of the app (BGRA, sw x sh) stretched to the whole screen of the console */
static void tv_hrow(BYTE *out, const BYTE *srow, int sw, const int *xi, const int *xf)
{
    int x;
    for (x = 0; x < TV_W; x++) {
        const BYTE *a = srow + xi[x] * 4, *b = xi[x] + 1 < sw ? a + 4 : a;
        int f = xf[x];
        out[x * 4 + 0] = (BYTE)((a[0] * (256 - f) + b[0] * f + 128) >> 8);
        out[x * 4 + 1] = (BYTE)((a[1] * (256 - f) + b[1] * f + 128) >> 8);
        out[x * 4 + 2] = (BYTE)((a[2] * (256 - f) + b[2] * f + 128) >> 8);
    }
}

static void tv_convert(BYTE *dst, const BYTE *src, int sw, int sh, int ss, int bgra)
{
    static int xi[TV_W], xf[TV_W];
    BYTE *ra = g_tvRowA, *rb = g_tvRowB, *ro = g_tvRowO, *t;
    int x, y, ya = -1, yb = -1;
    for (x = 0; x < TV_W; x++) {
        float s = (x + 0.5f) * sw / TV_W - 0.5f, f;
        int i = (int)floorf(s);
        f = s - i;
        if (i < 0) {
            i = 0;
            f = 0;
        }
        if (i > sw - 1) {
            i = sw - 1;
            f = 0;
        }
        xi[x] = i;
        xf[x] = (int)(f * 256.0f + 0.5f);
    }
    for (y = 0; y < TV_H; y++) {
        float s = (y + 0.5f) * sh / TV_H - 0.5f, f;
        int y0 = (int)floorf(s), y1, fy;
        f = s - y0;
        if (y0 < 0) {
            y0 = 0;
            f = 0;
        }
        if (y0 > sh - 1) {
            y0 = sh - 1;
            f = 0;
        }
        y1 = y0 + 1 < sh ? y0 + 1 : y0;
        fy = (int)(f * 256.0f + 0.5f);
        if (ya != y0) {
            if (yb == y0) {
                t = ra;
                ra = rb;
                rb = t;
                yb = ya;
                ya = y0;
            } else {
                tv_hrow(ra, src + (size_t)y0 * ss, sw, xi, xf);
                ya = y0;
            }
        }
        if (yb != y1) {
            tv_hrow(rb, src + (size_t)y1 * ss, sw, xi, xf);
            yb = y1;
        }
        for (x = 0; x < TV_W; x++) {
            int c;
            for (c = 0; c < 3; c++)
                ro[x * 4 + (bgra ? c : 2 - c)] = (BYTE)((ra[x * 4 + c] * (256 - fy) + rb[x * 4 + c] * fy + 128) >> 8);
            ro[x * 4 + 3] = 255;
        }
        memcpy(dst + (size_t)y * TV_PITCH, ro, TV_PITCH);
    }
}

/* ======================================================= readback and background work */
static void tv_analyze(ULONGLONG now, ID3D12Resource *from, int bgra)
{
    static int lastG = -1, lastF = -9, miss;
    TvDet d;
    tv_detect(&d);
    if (d.games) {
        miss = 0;
        if (tv_res_add(from))
            splog("console: Games tab recognised in texture %p", (void *)from);
        g_tvFocus = d.focus;
        g_tvDetAt = (LONG64)now;
        g_tvGames = 1;
        tv_capture(&d, bgra, now);
        InterlockedCompareExchange(&g_tvState, TS_GAMES, TS_OFF);
    } else if (tv_res_ok(from) && ++miss >= 3 && g_tvGames) {
        LONG prev;
        g_tvGames = 0;
        prev = InterlockedExchange(&g_tvState, TS_OFF);
        if (prev == TS_TILE)
            splog("console: the Games tab left the screen; Stremio's tile is no longer selected");
    }
    if (d.games != lastG || (d.games && d.focus != lastF)) {
        splog("console: Games tab %s%s%s (frame %d/%d/%d%%, tabs %d/%d, gaps %d/%d, tiles %d/%d/%d)",
              d.games ? "on screen, selected game:" : "off screen",
              d.games ? (d.focus == 0 ? "1st" : (d.focus == 1 ? "2nd" : "3rd (the last one)")) : "",
              tv_res_ok(from) ? "" : " [texture not confirmed yet]", d.bord[0], d.bord[1], d.bord[2], d.tab,
              d.other, d.gapL, d.gapR, d.lum[0], d.lum[1], d.lum[2]);
        lastG = d.games;
        lastF = d.focus;
    }
}

static void tv_read_back(ULONGLONG now)
{
    int k, best = -1, ok = 0, bgra;
    LONG64 bestAt = 0;
    UINT64 done = g_fence ? g_fence->lpVtbl->GetCompletedValue(g_fence) : 0;
    ID3D12Resource *from;
    for (k = 0; k < TV_NRB; k++) {
        LONG64 at = g_tvRbAt[k], fv = g_tvRbFence[k];
        int ready = (fv > 0 && (UINT64)fv <= done) || (!g_eclSeen && fv == 0 && at > 0 && (LONG64)now - at > 250);
        if (at > 0 && ready && at > bestAt) {
            best = k;
            bestAt = at;
        }
    }
    if (best < 0)
        return;
    if (InterlockedCompareExchange64(&g_tvRbAt[best], -1, bestAt) != bestAt)
        return;
    {
        D3D12_RANGE rr = {0, TV_RBSIZE}, wr = {0, 0};
        BYTE *p = NULL;
        if (SUCCEEDED(g_tvRb[best]->lpVtbl->Map(g_tvRb[best], 0, &rr, (void **)&p)) && p) {
            memcpy(g_tvBand, p, TV_RBSIZE);
            g_tvRb[best]->lpVtbl->Unmap(g_tvRb[best], 0, &wr);
            ok = 1;
        }
    }
    from = g_tvRbFrom[best];
    bgra = fmt_bgra8(g_tvRbFmt[best]) ? 1 : 0;
    g_tvRbFence[best] = 0;
    InterlockedExchange64(&g_tvRbAt[best], 0);
    for (k = 0; k < TV_NRB; k++) {
        LONG64 at = g_tvRbAt[k];
        if (at > 0 && at < bestAt && g_tvRbFence[k] && (UINT64)g_tvRbFence[k] <= done)
            InterlockedCompareExchange64(&g_tvRbAt[k], 0, at);
    }
    if (!ok)
        return;
    InterlockedIncrement(&s_tvRbDone);
    tv_analyze(now, from, bgra);
}

static int tv_console_live(ULONGLONG now);

static void tv_work(ULONGLONG now)
{
    static int lastActive, closeSent;
    static LONG lastGen = -1, lastSeq = -1;
    static ULONGLONG lastCompose, nextStat, goneSince, walkSince, nextWalkLog;
    int active = g_sh && g_sh[SH_TVACTIVE] ? 1 : 0, bgra;
    LONG fmt, walk;
    if (!g_tvOn)
        return;
    /* walking mode (RB + B in the app): Stremio stays on the TV while the player walks */
    walk = g_tvAppOn && g_sh && g_sh[SH_WALK] && g_sh[SH_APPOPEN] && host_alive() ? 1 : 0;
    if (walk != g_tvWalk) {
        if (walk) {
            g_tvWalkFmt = g_tvFmt;
            InterlockedExchange(&g_tvWalkRtN, 0);
            memset((void *)g_tvWalkRt, 0, sizeof g_tvWalkRt);
            walkSince = now;
            nextWalkLog = now + 2000;
            InterlockedExchange(&g_tvState, TS_OFF);
            splog("console (walking): Stremio stays on the TV (screen format %ld) while the player walks",
                  g_tvWalkFmt);
        } else {
            splog("console (walking): over (%s)", g_tvAppOn ? "the app is being controlled again" : "app closed");
        }
        InterlockedExchange(&g_tvWalk, walk);
    }
    /* walking away from the TV: the TV went back to the channels and Stremio goes into them (video.c);
       when the player uses the TV again, it goes back to the console's screen */
    t3d_walk_set(walk && !active, now);
    if (g_sh)
        g_sh[SH_TVCONSOLE] = active && (LONG64)now - g_tvSeenAt < 800 ? 1 : 0;
    if (walk && now >= nextWalkLog) {
        LONG pc = s_walkPaint;
        splog("console (walking): %llu s; TV %s; console's screen drawn %lld ms ago; frames on the channels %ld (%ld "
              "video(s)); last one %lld ms ago; B presses %d; channel sound cleared: %ld buffers (%ld tracks)",
              (unsigned long long)((now - walkSince) / 1000), active ? "in use" : "not in use",
              g_tvSeenAt ? (long long)((LONG64)now - g_tvSeenAt) : -1LL, pc, (LONG)g_walkSeenN,
              g_walkAll ? (long long)((LONG64)now - g_walkPaintAt) : -1LL, g_walkInj, s_muteBufs, s_muteTracks);
        nextWalkLog = now + (now - walkSince < 30000 ? 3000 : 30000);
    }
    /* left the console (or turned the TV off) with the app open: closes the app, like putting the phone
       away. In walking mode the app stays on the channels while the player is away; when they use the TV
       again, it has to show the console (if it shows the channels, the app closes) */
    if (g_tvAppOn) {
        int live;
        if (walk)
            live = !active || (LONG64)now - g_tvSeenAt < 800 || now - walkSince < 3000;
        else
            live = active && (tv_console_live(now) || (LONG64)now - g_tvSeenAt < 800);
        if (!live) {
            if (!goneSince)
                goneSince = now;
            if (!closeSent && now - goneSince > (ULONGLONG)(walk ? 2000 : 1500) && g_t) {
                closeSent = 1;
                InterlockedIncrement(&g_t[T_CLOSEREQ]);
                splog(walk ? "console (walking): the player is back at the TV and it is showing the channels (not the console); "
                             "closing the app"
                           : "console: the console's screen is gone; closing the app");
            }
        } else {
            goneSince = 0;
            closeSent = 0;
        }
    } else {
        goneSince = 0;
        closeSent = 0;
    }
    if (active != lastActive) {
        lastActive = active;
        tv_res_clear();
        g_tvGames = 0;
        g_tvFocus = -1;
        g_tvLogRes = 0;
        InterlockedExchange(&g_tvState, TS_OFF);
        InterlockedExchange(&g_tvTileBuf, -1);
        lastGen = -1;
    }
    if (!g_tvReady) {
        if (g_tvWantRes && !g_tvFailed) {
            if (tv_create())
                g_tvReady = 1;
            else
                g_tvFailed = 1;
        }
        return;
    }
    if (!g_tvArtOk)
        tv_render_art();
    tv_read_back(now);
    fmt = g_tvFmt;
    bgra = fmt_bgra8(fmt) ? 1 : 0;
    if (g_tvPeekFmt != fmt)
        tv_prep_peek(fmt);

    /* app open on the console: each new frame of the app goes to the whole screen (walking away from the
       TV, only if the game still draws a screen of the console) */
    if (g_tvAppOn && g_t && g_t[T_WANT] && host_alive() && !(walk && !active && (LONG64)now - g_tvSeenAt > 1000)) {
        LONG seq = g_t[T_SEQ];
        int f = g_t[T_FRONT] & 1, sw = g_t[T_W0 + f * 4], sh = g_t[T_H0 + f * 4], ss = g_t[T_S0 + f * 4];
        int valid = seq > 0 && sw >= 64 && sh >= 64 && sw <= 4096 && sh <= 4096 && ss >= sw * 4 &&
                    (size_t)ss * (size_t)sh <= T3D_BUF;
        if (valid && seq != lastSeq) {
            int k = tv_take(now);
            if (k >= 0) {
                tv_convert(g_tvUpMap[k], g_tBase + (size_t)f * T3D_BUF, sw, sh, ss, bgra);
                g_tvUpBgra[k] = bgra;
                MemoryBarrier();
                InterlockedExchange(&g_tvAppFront, k);
                InterlockedIncrement(&s_tvConv);
                lastSeq = seq;
            }
        }
    } else {
        lastSeq = -1;
        if (!g_tvAppOn && g_tvAppFront >= 0)
            InterlockedExchange(&g_tvAppFront, -1);
    }

    /* row with Stremio selected: ready before the player presses right (with the last game selected) */
    if (!g_tvAppOn) {
        LONG st = g_tvState;
        int want = st == TS_TILE || (g_tvGames && g_tvFocus == 2 && (LONG64)now - g_tvDetAt < 1000);
        LONG tb = g_tvTileBuf;
        if (want && (tb < 0 || g_tvUpBgra[tb] != bgra || (g_capGen != lastGen && now - lastCompose >= 500))) {
            int k = tv_take(now);
            if (k >= 0) {
                tv_compose(bgra);
                memcpy(g_tvUpMap[k], g_tvComp, TV_FRAME);
                g_tvUpBgra[k] = bgra;
                MemoryBarrier();
                InterlockedExchange(&g_tvTileBuf, k);
                lastGen = g_capGen;
                lastCompose = now;
            }
        }
    }

    if ((active || walk) && now >= nextStat) {
        if (nextStat)
            splog("console: 10s -> draws %ld readbacks %ld/%ld copies %ld edge %ld frames %ld compositions %ld "
                  "state %ld focus %ld app %ld",
                  InterlockedExchange(&s_tvInj, 0), InterlockedExchange(&s_tvRb, 0), InterlockedExchange(&s_tvRbDone, 0),
                  InterlockedExchange(&s_tvCopy, 0), InterlockedExchange(&s_tvPeek, 0),
                  InterlockedExchange(&s_tvConv, 0), InterlockedExchange(&s_tvComp, 0), g_tvState, g_tvFocus,
                  g_tvAppOn);
        nextStat = now + 10000;
    } else if (!active && !walk) {
        nextStat = 0;
    }
}

/* ======================================================= controller and link with the app */
static void tv_set_state(LONG to, const char *why)
{
    LONG prev = InterlockedExchange(&g_tvState, to);
    if (prev != to) {
        splog("console: %s (%s)",
              to == TS_TILE ? "Stremio's tile selected" : (to == TS_GAMES ? "back to the games" : "left the row"),
              why);
        if (g_gpEvent)
            SetEvent(g_gpEvent);
    }
}

static int tv_console_live(ULONGLONG now)
{
    return g_tvOn && g_tvReady && g_tvRes[0] != NULL && (LONG64)now - g_tvConfAt < 800;
}

/* OpenButton (RB) on the TV: only on the channels and with [Console] ButtonOnTV=1 (on the console RB changes tabs) */
static int tv_ctx_ok(ULONGLONG now)
{
    if (!g_tvOn)
        return 1;
    return g_tvCtxBtn && !tv_console_live(now);
}

/* global shortcut (L3+R3) with the TV on: always on the console; on the channels only with [Console] ButtonOnTV=1 */
static int tv_combo_ok(ULONGLONG now)
{
    return !g_tvOn || g_tvCtxBtn || tv_console_live(now);
}

/* called by the controller filter with the console on; returns the buttons hidden from the game */
static WORD tv_input(SpXState *s, WORD raw, WORD pressed, ULONGLONG now, int *openReq)
{
    static int stick, hold;
    int sx = s->Gamepad.sThumbLX, dir = stick, pr, pl;
    LONG st;
    if (!g_tvOn)
        return 0;
    if (sx > 7000)
        dir = 1;
    else if (sx < -7000)
        dir = -1;
    else if (sx > -4000 && sx < 4000)
        dir = 0;
    pr = dir == 1 && stick != 1;
    pl = dir == -1 && stick != -1;
    stick = dir;
    if (hold) { /* the stick we used stays hidden from the game until it goes back to the centre */
        if (dir == 0)
            hold = 0;
        else
            s->Gamepad.sThumbLX = 0;
    }
    if (!tv_console_live(now)) {
        if (g_tvState == TS_TILE)
            tv_set_state(TS_OFF, "console off");
        return 0;
    }
    st = g_tvState;
    if (st == TS_TILE) {
        WORD sw = (WORD)(raw & (B_UP | B_DOWN | B_LEFT | B_RIGHT | B_A | B_X | B_Y));
        s->Gamepad.sThumbLX = 0;
        s->Gamepad.sThumbLY = 0;
        if (pressed & B_A) {
            *openReq = 1;
            return sw;
        }
        if ((pressed & B_LEFT) || pl) {
            if (pl)
                hold = 1;
            tv_set_state(TS_GAMES, "left");
            return sw;
        }
        if (pressed & (B_B | B_LB | B_RB | B_START | B_BACK)) {
            tv_set_state(TS_OFF, "another button");
            return 0;
        }
        return sw;
    }
    if (st == TS_GAMES && g_tvGames && g_tvFocus == 2 && (LONG64)now - g_tvDetAt < 700 && ((pressed & B_RIGHT) || pr)) {
        if (pr)
            hold = 1;
        s->Gamepad.sThumbLX = 0;
        s->Gamepad.sThumbLY = 0;
        tv_set_state(TS_TILE, "right, from the last game");
        return (WORD)(raw & B_RIGHT);
    }
    return 0;
}

static void tv_announce(void)
{
    g_t[T_TGTW] = 1920;
    g_t[T_TGTH] = 1080;
    g_t[T_TGTIDX] = 1;
    g_t[T_NPLAYERS] = 1;
    InterlockedIncrement(&g_t[T_TGTSEQ]);
    splog("console: app open; drawing 1920x1080 on the whole screen of the console");
}

/* called by t3d_tick: 1 = the app is (or will be) on the console's screen, without the game's videos */
static int tv_t3d(LONG want, ULONGLONG now)
{
    if (!g_tvOn)
        return 0;
    if (want == g_lastWant)
        return g_tvAppOn;
    if (want && g_t[T_MODE] == 1 && tv_console_live(now)) {
        g_lastWant = want;
        EnterCriticalSection(&g_tcs);
        if (g_tgt)
            t3d_set_target(NULL, now, "the TV's console", 0, 0);
        LeaveCriticalSection(&g_tcs);
        InterlockedExchange(&g_tvAppFront, -1);
        g_tvAppOn = 1;
        tv_announce();
        if (g_gpEvent)
            SetEvent(g_gpEvent);
        return 1;
    }
    if (!want && g_tvAppOn) {
        g_lastWant = want;
        g_tvAppOn = 0;
        splog("console: app closed%s", g_tvState == TS_TILE ? "; back to Stremio's tile" : "");
        if (g_gpEvent)
            SetEvent(g_gpEvent);
        return 1;
    }
    return 0;
}

/* the app went to the phone without closing: let go of the TV (1 = it was on the TV) */
static int tv_drop_app(void)
{
    if (!g_tvAppOn)
        return 0;
    g_tvAppOn = 0;
    InterlockedExchange(&g_tvAppFront, -1);
    splog("console: the app left the TV (it went to the phone)");
    if (g_gpEvent)
        SetEvent(g_gpEvent);
    return 1;
}

/* only for the test program (TestWithoutGame=1): 1 = like pressing right, 2 = left */
static void tv_test(LONG want)
{
    static LONG last;
    if (want == last)
        return;
    last = want;
    if (want == 1)
        tv_set_state(TS_TILE, "test");
    else if (want == 2)
        tv_set_state(TS_GAMES, "test");
}

static void tv_init(void)
{
    g_tvOn = ini_int(L"Console", L"Enabled", 1);
    g_tvCtxBtn = ini_int(L"Console", L"ButtonOnTV", 0);
    g_walkMaxB = ini_int(L"Console", L"MaxBPresses", 3);
    if (g_walkMaxB < 0)
        g_walkMaxB = 0;
    if (g_walkMaxB > 6)
        g_walkMaxB = 6;
    g_walkTvOn = ini_int(L"Console", L"TurnTVOn", 1);
    g_walkTvDelay = ini_int(L"Console", L"TurnTVOnDelay", 1000);
    if (g_walkTvDelay < 200)
        g_walkTvDelay = 200;
    if (g_walkTvDelay > 5000)
        g_walkTvDelay = 5000;
    splog("console: Stremio's tile %s (button on the TV channels=%d, B presses to walk away=%d, X to turn the TV back on=%d "
          "after %d ms)",
          g_tvOn ? "on" : "off", g_tvCtxBtn, g_walkMaxB, g_walkTvOn, g_walkTvDelay);
}
