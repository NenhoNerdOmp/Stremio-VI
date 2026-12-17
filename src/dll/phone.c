/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * phone.c - Stremio drawn INSIDE the screen of the phone the character is holding.
 *
 * The game draws the phone's interface into a 512x1024 texture (R8G8B8A8_UNORM_SRGB), and the
 * phone in the character's hand uses that texture as its screen. This file:
 *   - hooks a few D3D12 functions, in memory only: CreateRenderTargetView, OMSetRenderTargets,
 *     Close, Reset, ResourceBarrier, Barrier, ExecuteCommandLists;
 *   - when the game finishes drawing into that texture (before the phone uses it), records
 *     copies in the same command list:
 *       app open    -> the whole frame of Stremio;
 *       home screen -> Stremio's icon in the grid (4th row, 3rd column), the selection ring and
 *                      the name below, like the phone's own apps;
 *   - reads the texture back to recognise the home screen and the selection ring.
 * Turning the phone sideways is in phone_input.c.
 *
 * detect_home(), erase_ring() and the positions of the grid are adapted from Pocket-iOS by FaZeBuns
 * (GPL-3.0-or-later): rewritten in C and changed for this mod in December 2026.
 */
#include <d3d12.h>
#include <math.h>

#define GP_W 512
#define GP_H 1024
#define GP_PITCH 2048u
#define GP_SLOT (2048u * 1024u)
#define GP_NUP 12
#define GP_NRB 6
#define GP_SRCW 576 /* the app draws at 9:16 (576x1024); the phone's screen stretches 512 to 9:16 */
#define GP_NRTV 64
#define GP_NLS 1024
enum { UK_NONE = 0, UK_FULL = 1, UK_HOME = 2 };
enum { RK_PHONE = 1, RK_TV = 2 };

static const IID k_iidDevice = {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
static const IID k_iidAlloc = {0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24}};
static const IID k_iidList = {0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55}};
static const IID k_iidList7 = {0xdd171223, 0x8b61, 0x4769, {0x90, 0xe3, 0x16, 0x0c, 0xcd, 0xe4, 0xe2, 0xc1}};
static const IID k_iidResource = {0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad}};
static const IID k_iidQueue = {0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
static const IID k_iidFence = {0x0a753dcf, 0xc4d8, 0x4b91, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76}};

typedef void(STDMETHODCALLTYPE *PFN_CRTV)(ID3D12Device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *,
                                          D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void(STDMETHODCALLTYPE *PFN_CDS)(ID3D12Device *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                         D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void(STDMETHODCALLTYPE *PFN_CD)(ID3D12Device *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT,
                                        const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void(STDMETHODCALLTYPE *PFN_OMRT)(ID3D12GraphicsCommandList *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE *);
typedef HRESULT(STDMETHODCALLTYPE *PFN_CLOSE)(ID3D12GraphicsCommandList *);
typedef HRESULT(STDMETHODCALLTYPE *PFN_RESET)(ID3D12GraphicsCommandList *, ID3D12CommandAllocator *,
                                              ID3D12PipelineState *);
typedef void(STDMETHODCALLTYPE *PFN_RBAR)(ID3D12GraphicsCommandList *, UINT, const D3D12_RESOURCE_BARRIER *);
typedef void(STDMETHODCALLTYPE *PFN_BAR)(ID3D12GraphicsCommandList7 *, UINT32, const D3D12_BARRIER_GROUP *);
typedef void(STDMETHODCALLTYPE *PFN_ECL)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *);

/* ------------------------------------------------------------- settings */
static int g_gpOn, g_gpIcon = 1, g_gpRot3D = 1, g_gpFlipLand;
static volatile LONG g_gpLegacy = -1; /* -1 = not known yet, 0 = new Barrier calls, 1 = old ResourceBarrier calls */

/* ------------------------------------------------------------------ hooks */
static PFN_CRTV o_crtv;
static PFN_CDS o_cds;
static PFN_CD o_cd;
static PFN_OMRT o_omrt;
static PFN_CLOSE o_close;
static PFN_RESET o_reset;
static PFN_RBAR o_rbar;
static PFN_BAR o_bar;
static PFN_ECL o_ecl;
static LONG_PTR g_l7delta;
static volatile LONG g_gpHooked, g_gpTried;
static UINT g_rtvInc = 32;

/* --------------------------------------------------- resources (on the game's device) */
static ID3D12Device *volatile g_gpDev;
static volatile LONG g_gpReady, g_gpFailed;
static ID3D12Resource *g_up[GP_NUP];
static BYTE *g_upMap[GP_NUP];
static volatile LONG64 g_upUsed[GP_NUP];
typedef struct {
    LONG kind, n, bgra;
    D3D12_BOX box[6];
} UpMeta;
static UpMeta g_upMeta[GP_NUP];
static volatile LONG g_upFront = -1;
static ID3D12Resource *g_rb[GP_NRB];
static volatile LONG64 g_rbAt[GP_NRB];  /* 0 free, >0 recorded at (ms), -1 being read */
static volatile LONG64 g_rbFence[GP_NRB];
static ID3D12Resource *volatile g_rbFrom[GP_NRB];
static volatile LONG g_rbFmt[GP_NRB];
static volatile LONG g_rbNext;
static volatile LONG64 g_lastRb;
static ID3D12Fence *g_fence;
static volatile LONG64 g_fenceVal;
static HANDLE g_gpEvent;

/* ------------------------------------------------ RTV handle -> texture */
typedef struct {
    SIZE_T h;
    ID3D12Resource *res;
    int kind, fmt;
} RtvEnt;
static RtvEnt g_rtv[GP_NRTV];
static volatile LONG g_rtvCount;
static SRWLOCK g_rtvLock = SRWLOCK_INIT;
static int g_rtvRR;

/* --------------------------------------------------- state of each command list */
typedef struct {
    void *volatile key;
    ID3D12Resource *bound; /* watched texture bound as a target, still without our copy */
    int kind, fmt, didRb, l7ok;
    ID3D12GraphicsCommandList7 *l7;
    LONG rbMask;   /* readbacks of the phone recorded in this list */
    LONG tvRbMask; /* readbacks of the console's screen (tv.c) */
    LONG tvUpMask; /* copies to the console's screen (tv.c) */
} LState;
static LState g_ls[GP_NLS];
static volatile LONG g_boundN;

/* the TV's console (tv.c, included later) */
static volatile LONG g_tvLists; /* some list already recorded readbacks/copies of the console */
static int tv_desc_match(const D3D12_RESOURCE_DESC *d, const D3D12_RENDER_TARGET_VIEW_DESC *vd);
static void tv_inject(ID3D12GraphicsCommandList *l, LState *st, ID3D12Resource *rt, int fmt);
static void tv_ecl_mark(LONG rb, LONG up, LONG64 v);
static void tv_work(ULONGLONG now);
static void tv_test(LONG want);

/* ------------------------------------------------- home screen / selection */
static ID3D12Resource *volatile g_phoneRes[4]; /* textures where the home screen was seen */
static volatile LONG g_phoneFmt = 29;
static volatile LONG64 g_homeUntil;
/* the icon in the grid is drawn only while the last readback showed the home screen: it goes away on
   the first readback without it (another app opened) and on the same frame as an A on a game app */
static volatile LONG64 g_iconUntil;
static volatile LONG64 g_iconBlockAt;
/* after an A on one of the game's apps, the icon comes back only when a readback has shown that the app
   opened (no home screen) and then two in a row show the home screen (the player came back): the app
   can take more than half a second to cover the grid */
static volatile LONG g_iconWait;
static int g_iconHomeN; /* readbacks in a row with the home screen (only gp_worker touches it) */
/* A on one of the game's apps: our icon stays until the phone's grid starts to change (the app opening
   on top), like the game's own icons. Meanwhile the screen is read every frame and some points of the
   other icons are compared with the readback from before the A ([Phone3D] WaitForApp) */
static int g_iconWatchOn = 1;
static volatile LONG g_iconWatch;
static volatile LONG g_iconWatchCell = -1; /* the game's app selected at the A (left out of the comparison) */
#define GS_PER 5
#define GS_N (15 * GS_PER)
static float g_gsHome[GS_N][3], g_gsRef[GS_N][3]; /* only gp_worker touches these */
static int g_gsHomeOk;
static LONG64 g_gsHomeAt, g_gsRefFor, g_homeSince;
static ID3D12Resource *volatile g_homeRes;
static volatile LONG g_nativeCell = -1;
static volatile LONG64 g_nativeAt;
static volatile LONG g_focus, g_focusFrom = -1;
static volatile LONG g_fullWanted;
static volatile LONG g_landWant; /* the app's current frame is in landscape */
static BYTE *g_bg;
static int g_bgBgra;
static ULONGLONG g_bgAt;

/* ------------------------------------------------------------- statistics */
static volatile LONG s_crtv, s_phoneRtv, s_bind, s_inj, s_injFull, s_injHome, s_rbRec, s_rbDone, s_home, s_conv,
    s_ecl, s_iconCut, s_iconA, s_iconWatchCut;
static volatile LONG g_eclSeen; /* the ExecuteCommandLists hook has run at least once */
static float g_lastScore, g_lastSecond;

/* ======================================================= helpers */
static float g_lin[256];

static void gp_init_lut(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        float c = i / 255.0f;
        g_lin[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    }
}

static int fmt_rgba8(int f) { return f == 27 || f == 28 || f == 29; }
static int fmt_bgra8(int f) { return f == 87 || f == 90 || f == 91; }

static int desc_is_phone(const D3D12_RESOURCE_DESC *d)
{
    return d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d->Width == GP_W && d->Height == GP_H &&
           d->DepthOrArraySize == 1 && d->SampleDesc.Count == 1 && (fmt_rgba8(d->Format) || fmt_bgra8(d->Format));
}

static int rtv_view_ok(const D3D12_RENDER_TARGET_VIEW_DESC *vd)
{
    return !vd || (vd->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && vd->Texture2D.MipSlice == 0 &&
                   vd->Texture2D.PlaneSlice == 0);
}

static const char *mod_of(const void *p, char *out, int n)
{
    HMODULE m = NULL;
    wchar_t w[MAX_PATH], *s;
    out[0] = 0;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)p, &m) &&
        GetModuleFileNameW(m, w, MAX_PATH)) {
        s = wcsrchr(w, L'\\');
        w2u(s ? s + 1 : w, out, n);
    } else {
        _snprintf(out, (size_t)n, "?");
        out[n - 1] = 0;
    }
    return out;
}

/* ======================================================= map of RTVs */
static void rtv_put(SIZE_T h, ID3D12Resource *res, int kind, int fmt)
{
    int i, fr = -1;
    AcquireSRWLockExclusive(&g_rtvLock);
    for (i = 0; i < GP_NRTV; i++) {
        if (g_rtv[i].h == h)
            break;
        if (!g_rtv[i].h && fr < 0)
            fr = i;
    }
    if (i == GP_NRTV) {
        if (fr < 0)
            fr = (g_rtvRR++) % GP_NRTV;
        else
            InterlockedIncrement(&g_rtvCount);
        i = fr;
    }
    g_rtv[i].h = h;
    g_rtv[i].res = res;
    g_rtv[i].kind = kind;
    g_rtv[i].fmt = fmt;
    ReleaseSRWLockExclusive(&g_rtvLock);
}

static void rtv_drop_range(SIZE_T lo, SIZE_T hi)
{
    int i;
    AcquireSRWLockExclusive(&g_rtvLock);
    for (i = 0; i < GP_NRTV; i++)
        if (g_rtv[i].h && g_rtv[i].h >= lo && g_rtv[i].h < hi) {
            g_rtv[i].h = 0;
            g_rtv[i].res = NULL;
            InterlockedDecrement(&g_rtvCount);
        }
    ReleaseSRWLockExclusive(&g_rtvLock);
}

static ID3D12Resource *rtv_get(SIZE_T h, int *kind, int *fmt)
{
    int i;
    ID3D12Resource *r = NULL;
    AcquireSRWLockShared(&g_rtvLock);
    for (i = 0; i < GP_NRTV; i++)
        if (g_rtv[i].h == h) {
            r = g_rtv[i].res;
            *kind = g_rtv[i].kind;
            *fmt = g_rtv[i].fmt;
            break;
        }
    ReleaseSRWLockShared(&g_rtvLock);
    return r;
}

/* ======================================================= state of the lists */
static LState *ls_get(void *key, int create)
{
    ULONG_PTR k = (ULONG_PTR)key;
    unsigned i = (unsigned)((((unsigned long long)k >> 4) * 0x9E3779B97F4A7C15ull) >> 54) & (GP_NLS - 1);
    int n;
    for (n = 0; n < GP_NLS; n++, i = (i + 1) & (GP_NLS - 1)) {
        void *cur = g_ls[i].key;
        if (cur == key)
            return &g_ls[i];
        if (!cur) {
            if (!create)
                return NULL;
            if (InterlockedCompareExchangePointer((PVOID volatile *)&g_ls[i].key, key, NULL) == NULL)
                return &g_ls[i];
            if (g_ls[i].key == key)
                return &g_ls[i];
        }
    }
    return NULL;
}

/* ======================================================= barriers and copies */
static const D3D12_BARRIER_SYNC k_sync[3] = {D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY};
static const D3D12_BARRIER_ACCESS k_acc[3] = {D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST,
                                              D3D12_BARRIER_ACCESS_COPY_SOURCE};
static const D3D12_BARRIER_LAYOUT k_lay[3] = {D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_COPY_DEST,
                                              D3D12_BARRIER_LAYOUT_COPY_SOURCE};
static const D3D12_RESOURCE_STATES k_st[3] = {D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST,
                                              D3D12_RESOURCE_STATE_COPY_SOURCE};
enum { L_RT = 0, L_CD = 1, L_CS = 2 };

static int gp_enhanced(ID3D12GraphicsCommandList *l, LState *st)
{
    if (g_gpLegacy == 1)
        return 0;
    if (!st->l7ok) {
        ID3D12GraphicsCommandList7 *l7 = NULL;
        if (SUCCEEDED(l->lpVtbl->QueryInterface(l, &k_iidList7, (void **)&l7)) && l7) {
            st->l7 = l7;
            st->l7ok = 1;
            l7->lpVtbl->Release(l7); /* the list stays alive: it belongs to the game */
        } else {
            st->l7ok = -1;
        }
    }
    return st->l7ok == 1;
}

static void gp_bar(ID3D12GraphicsCommandList *l, LState *st, ID3D12Resource *rt, int from, int to)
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
        tb.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFFu;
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
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = k_st[from];
        b.Transition.StateAfter = k_st[to];
        if (o_rbar)
            o_rbar(l, 1, &b);
        else
            l->lpVtbl->ResourceBarrier(l, 1, &b);
    }
}

static void loc_tex(D3D12_TEXTURE_COPY_LOCATION *c, ID3D12Resource *r)
{
    memset(c, 0, sizeof *c);
    c->pResource = r;
    c->Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    c->SubresourceIndex = 0;
}

static void loc_buf(D3D12_TEXTURE_COPY_LOCATION *c, ID3D12Resource *r, int fmt, UINT w, UINT h, UINT pitch)
{
    memset(c, 0, sizeof *c);
    c->pResource = r;
    c->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    c->PlacedFootprint.Offset = 0;
    c->PlacedFootprint.Footprint.Format = (DXGI_FORMAT)fmt;
    c->PlacedFootprint.Footprint.Width = w;
    c->PlacedFootprint.Footprint.Height = h;
    c->PlacedFootprint.Footprint.Depth = 1;
    c->PlacedFootprint.Footprint.RowPitch = pitch;
}

static int phone_res_ok(ID3D12Resource *rt)
{
    int i, any = 0;
    for (i = 0; i < 4; i++) {
        ID3D12Resource *p = g_phoneRes[i];
        if (p == rt)
            return 1;
        if (p)
            any = 1;
    }
    return !any; /* no home screen seen yet: take any 512x1024 texture */
}

static void phone_res_add(ID3D12Resource *rt)
{
    int i;
    for (i = 0; i < 4; i++)
        if (g_phoneRes[i] == rt)
            return;
    for (i = 0; i < 4; i++)
        if (!g_phoneRes[i]) {
            g_phoneRes[i] = rt;
            splog("phone: home screen recognised in texture %p", (void *)rt);
            return;
        }
    g_phoneRes[3] = rt;
}

/*
 * Called when the game has just finished drawing into the watched texture (another target is
 * set, a barrier takes it out of RENDER_TARGET, or Close). The texture is in the RENDER_TARGET
 * layout.
 */
static void gp_inject(ID3D12GraphicsCommandList *l, LState *st, ID3D12Resource *rt, int kind, int fmt)
{
    ULONGLONG now;
    LONG f;
    UpMeta m;
    int full = 0, home = 0, rbk = -1, i;
    D3D12_TEXTURE_COPY_LOCATION dst, src;

    if (kind == RK_TV) {
        tv_inject(l, st, rt, fmt);
        return;
    }
    if (!g_gpReady || !g_sh || !g_sh[SH_PHONEOPEN])
        return;
    now = GetTickCount64();
    InterlockedIncrement(&s_inj);
    g_phoneFmt = fmt;
    f = g_upFront;
    if (f >= 0 && f < GP_NUP)
        m = g_upMeta[f];
    else
        m.kind = UK_NONE;
    if (g_fullWanted) {
        if (m.kind == UK_FULL && phone_res_ok(rt))
            full = 1;
    } else {
        if (g_gpIcon && m.kind == UK_HOME && rt == g_homeRes && (LONG64)now < g_iconUntil)
            home = 1;
        /* with the icon on screen, read more often: it goes away faster when another app opens; after an
           A on one of the game's apps, read every frame */
        if (!st->didRb &&
            (LONG64)(now - (ULONGLONG)g_lastRb) >= (g_iconWatch ? 0 : (LONG64)now < g_iconUntil ? 30 : 50)) {
            int tries;
            for (tries = 0; tries < GP_NRB; tries++) {
                int k = (int)((ULONG)InterlockedIncrement(&g_rbNext) % GP_NRB);
                LONG64 at = g_rbAt[k];
                if ((at == 0 || (at > 0 && (LONG64)now - at > 1500)) &&
                    InterlockedCompareExchange64(&g_rbAt[k], (LONG64)now, at) == at) {
                    rbk = k;
                    break;
                }
            }
        }
    }
    if (!full && !home && rbk < 0)
        return;

    if (rbk >= 0) {
        g_rbFence[rbk] = 0;
        g_rbFrom[rbk] = rt;
        g_rbFmt[rbk] = fmt;
        g_lastRb = (LONG64)now;
        gp_bar(l, st, rt, L_RT, L_CS);
        loc_buf(&dst, g_rb[rbk], fmt, GP_W, GP_H, GP_PITCH);
        loc_tex(&src, rt);
        l->lpVtbl->CopyTextureRegion(l, &dst, 0, 0, 0, &src, NULL);
        st->didRb = 1;
        st->rbMask |= 1 << rbk;
        InterlockedIncrement(&s_rbRec);
        if (full || home)
            gp_bar(l, st, rt, L_CS, L_CD);
        else
            gp_bar(l, st, rt, L_CS, L_RT);
    } else {
        gp_bar(l, st, rt, L_RT, L_CD);
    }
    if (full || home) {
        loc_tex(&dst, rt);
        loc_buf(&src, g_up[f], fmt, GP_W, GP_H, GP_PITCH);
        if (full) {
            l->lpVtbl->CopyTextureRegion(l, &dst, 0, 0, 0, &src, NULL);
            InterlockedIncrement(&s_injFull);
        } else {
            for (i = 0; i < m.n && i < 6; i++)
                l->lpVtbl->CopyTextureRegion(l, &dst, m.box[i].left, m.box[i].top, 0, &src, &m.box[i]);
            InterlockedIncrement(&s_injHome);
        }
        g_upUsed[f] = (LONG64)now;
        gp_bar(l, st, rt, L_CD, L_RT);
    }
}

static void gp_flush(ID3D12GraphicsCommandList *l, LState *st, int inject)
{
    ID3D12Resource *rt = st->bound;
    if (!rt)
        return;
    st->bound = NULL;
    InterlockedDecrement(&g_boundN);
    if (inject)
        gp_inject(l, st, rt, st->kind, st->fmt);
}

/* ======================================================= hooks */
static void gp_set_device(ID3D12Device *dev)
{
    if (InterlockedCompareExchangePointer((PVOID volatile *)&g_gpDev, dev, NULL) == NULL) {
        dev->lpVtbl->AddRef(dev);
        g_rtvInc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        splog("phone: the game's device is %p (RTV step %u)", (void *)dev, g_rtvInc);
        if (g_gpEvent)
            SetEvent(g_gpEvent);
    }
}

static void STDMETHODCALLTYPE hk_crtv(ID3D12Device *dev, ID3D12Resource *res, const D3D12_RENDER_TARGET_VIEW_DESC *vd,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    int kind = 0, fmt = 0;
    o_crtv(dev, res, vd, h);
    InterlockedIncrement(&s_crtv);
    if (res) {
        D3D12_RESOURCE_DESC d;
        res->lpVtbl->GetDesc(res, &d);
        if (desc_is_phone(&d) && rtv_view_ok(vd)) {
            kind = RK_PHONE;
            fmt = (int)d.Format;
            InterlockedIncrement(&s_phoneRtv);
            if (!g_gpDev)
                gp_set_device(dev);
        } else if (tv_desc_match(&d, vd)) {
            kind = RK_TV;
            fmt = (int)d.Format;
            if (!g_gpDev)
                gp_set_device(dev);
        }
    }
    if (kind)
        rtv_put(h.ptr, res, kind, fmt);
    else if (g_rtvCount)
        rtv_drop_range(h.ptr, h.ptr + 1);
}

static void STDMETHODCALLTYPE hk_cds(ID3D12Device *dev, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                     D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_cds(dev, n, dst, src, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && g_rtvCount)
        rtv_drop_range(dst.ptr, dst.ptr + (SIZE_T)n * g_rtvInc);
}

static void STDMETHODCALLTYPE hk_cd(ID3D12Device *dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE *ds, const UINT *dn,
                                    UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE *ss, const UINT *sn,
                                    D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_cd(dev, nd, ds, dn, ns, ss, sn, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && g_rtvCount && ds) {
        UINT i;
        for (i = 0; i < nd; i++)
            rtv_drop_range(ds[i].ptr, ds[i].ptr + (SIZE_T)(dn ? dn[i] : 1) * g_rtvInc);
    }
}

static void STDMETHODCALLTYPE hk_omrt(ID3D12GraphicsCommandList *l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rts,
                                      BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *ds)
{
    ID3D12Resource *nb = NULL;
    int nk = 0, nf = 0;
    if (g_rtvCount && rts && n) {
        UINT i;
        for (i = 0; i < n && i < 8; i++) {
            SIZE_T h = single ? rts[0].ptr + (SIZE_T)i * g_rtvInc : rts[i].ptr;
            nb = rtv_get(h, &nk, &nf);
            if (nb)
                break;
        }
    }
    if (nb || g_boundN) {
        LState *st = ls_get(l, nb != NULL);
        if (st) {
            if (st->bound && st->bound != nb)
                gp_flush(l, st, 1);
            if (nb && st->bound != nb) {
                st->bound = nb;
                st->kind = nk;
                st->fmt = nf;
                InterlockedIncrement(&g_boundN);
                if (nk == RK_PHONE)
                    InterlockedIncrement(&s_bind);
            }
        }
    }
    o_omrt(l, n, rts, single, ds);
}

static HRESULT STDMETHODCALLTYPE hk_close(ID3D12GraphicsCommandList *l)
{
    if (g_boundN) {
        LState *st = ls_get(l, 0);
        if (st && st->bound)
            gp_flush(l, st, 1);
    }
    return o_close(l);
}

static HRESULT STDMETHODCALLTYPE hk_reset(ID3D12GraphicsCommandList *l, ID3D12CommandAllocator *a,
                                          ID3D12PipelineState *p)
{
    HRESULT hr = o_reset(l, a, p);
    LState *st = ls_get(l, 0);
    if (st) {
        if (st->bound) {
            st->bound = NULL;
            InterlockedDecrement(&g_boundN);
        }
        st->didRb = 0;
        st->rbMask = 0;
        st->tvRbMask = 0;
        st->tvUpMask = 0;
    }
    return hr;
}

static void STDMETHODCALLTYPE hk_rbar(ID3D12GraphicsCommandList *l, UINT n, const D3D12_RESOURCE_BARRIER *b)
{
    if (g_boundN && b) {
        LState *st = ls_get(l, 0);
        if (st && st->bound) {
            UINT i;
            for (i = 0; i < n; i++)
                if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == st->bound) {
                    int ok = (b[i].Transition.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) != 0;
                    if ((st->kind == RK_PHONE || st->kind == RK_TV) &&
                        InterlockedCompareExchange(&g_gpLegacy, 1, -1) == -1)
                        splog("phone: the game uses the old barriers (ResourceBarrier) on its screens");
                    gp_flush(l, st, ok);
                    break;
                }
        }
    }
    o_rbar(l, n, b);
}

static void STDMETHODCALLTYPE hk_bar(ID3D12GraphicsCommandList7 *l7, UINT32 n, const D3D12_BARRIER_GROUP *g)
{
    if (g_boundN && g) {
        ID3D12GraphicsCommandList *l = (ID3D12GraphicsCommandList *)((char *)l7 - g_l7delta);
        LState *st = ls_get(l, 0);
        if (st && st->bound) {
            UINT32 i, j;
            for (i = 0; i < n; i++) {
                if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers)
                    continue;
                for (j = 0; j < g[i].NumBarriers; j++)
                    if (g[i].pTextureBarriers[j].pResource == st->bound) {
                        int ok = g[i].pTextureBarriers[j].LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET;
                        if ((st->kind == RK_PHONE || st->kind == RK_TV) &&
                            InterlockedCompareExchange(&g_gpLegacy, 0, -1) == -1)
                            splog("phone: the game uses the new barriers (Barrier) on its screens");
                        gp_flush(l, st, ok);
                        goto done;
                    }
            }
        }
    }
done:
    o_bar(l7, n, g);
}

static void STDMETHODCALLTYPE hk_ecl(ID3D12CommandQueue *q, UINT n, ID3D12CommandList *const *lists)
{
    LONG rb = 0, tvrb = 0, tvup = 0;
    UINT i;
    if (lists && (g_rbFrom[0] || g_rbFrom[1] || g_rbFrom[2] || g_rbFrom[3] || g_rbFrom[4] || g_rbFrom[5] ||
                  g_tvLists)) {
        for (i = 0; i < n; i++) {
            LState *st = lists[i] ? ls_get((void *)lists[i], 0) : NULL;
            if (st && (st->rbMask || st->tvRbMask || st->tvUpMask)) {
                rb |= st->rbMask;
                tvrb |= st->tvRbMask;
                tvup |= st->tvUpMask;
                st->rbMask = 0;
                st->tvRbMask = 0;
                st->tvUpMask = 0;
            }
        }
    }
    o_ecl(q, n, lists);
    InterlockedIncrement(&s_ecl);
    g_eclSeen = 1;
    if ((rb || tvrb || tvup) && g_fence) {
        LONG64 v = InterlockedIncrement64(&g_fenceVal);
        int k;
        q->lpVtbl->Signal(q, g_fence, (UINT64)v);
        if (tvrb || tvup)
            tv_ecl_mark(tvrb, tvup, v);
        for (k = 0; k < GP_NRB; k++)
            if (rb & (1 << k))
                g_rbFence[k] = v;
    }
}

static BOOL vt_patch(void **vt, size_t idx, void *fn, void **orig, const char *what)
{
    DWORD old;
    void *cur = vt[idx];
    char m[64];
    if (cur == fn)
        return TRUE;
    if (!VirtualProtect(&vt[idx], sizeof(void *), PAGE_READWRITE, &old)) {
        splog("phone: could not swap %s (VirtualProtect %lu)", what, GetLastError());
        return FALSE;
    }
    *orig = cur;
    MemoryBarrier();
    InterlockedExchangePointer(&vt[idx], fn);
    VirtualProtect(&vt[idx], sizeof(void *), old, &old);
    splog("phone: hook %s (table %p[%u], original in %s)", what, (void *)vt, (unsigned)idx,
          mod_of(cur, m, sizeof m));
    return TRUE;
}

#define VT_INDEX(type, member) (offsetof(type, member) / sizeof(void *))

/*
 * D3D12Core 1.620.2 gives each list created after a certain point its own copy of the table of
 * functions, so swapping the table misses those lists. That is why the functions of the lists
 * are hooked at their entry (after checking that each one is the expected function).
 */
typedef struct {
    int idx;        /* position in the table of the list (or of the queue, for ExecuteCommandLists) */
    DWORD rva;      /* in D3D12Core.dll 1.620.2 */
    int copy;       /* bytes of whole instructions copied to the trampoline */
    uint64_t print; /* fingerprint of the first SITE_LEN bytes of the function */
} D3dSite;
#define SITE_LEN 12
static const D3dSite k_siteClose = {9, 0x320050, 7, 0x37f42d3de82adfbeull};
static const D3dSite k_siteReset = {10, 0x31fde0, 5, 0x02f8bbe43a7d6060ull};
static const D3dSite k_siteRBar = {26, 0x31edb0, 5, 0x19a9069e03da6675ull};
static const D3dSite k_siteOMRT = {46, 0x31eaf0, 5, 0xa56cf15cab6efa68ull};
static const D3dSite k_siteBar = {80, 0x31b700, 5, 0x96a265c98274fdffull};
static const D3dSite k_siteECL = {10, 0x112210, 5, 0x2195b46043d06ab7ull};
#define D3D12CORE_LIST_VT_RVA 0x45a720u
static BYTE *g_coreStubs;
static SIZE_T g_coreStubUsed;

/* hooks the entry of the function; if it is another function, swaps D3D12Core's fixed table */
static BOOL d3d_hook(BYTE *core, void **vt, const D3dSite *s, void *fn, void **orig, const char *name)
{
    ULONG_PTR site = (ULONG_PTR)core + s->rva;
    BYTE *saveS = g_stubs;
    SIZE_T saveU = g_stubUsed;
    BOOL ok = FALSE;
    if (vt && (ULONG_PTR)vt[s->idx] == site && g_coreStubs) {
        g_stubs = g_coreStubs;
        g_stubUsed = g_coreStubUsed;
        ok = hook_entry(site, SITE_LEN, s->print, s->copy, fn, orig, name);
        g_coreStubUsed = g_stubUsed;
        g_stubs = saveS;
        g_stubUsed = saveU;
    } else {
        splog("phone: %s is not where we expected (%p, expected %p): another D3D12Core", name,
              vt ? vt[s->idx] : NULL, (void *)site);
    }
    if (!ok && vt) {
        /* plan B: swap the entry in the table; lists that get their own table later will escape */
        ok = vt_patch(vt, (size_t)s->idx, fn, orig, name);
        if (ok && s != &k_siteECL && core) {
            IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(core + ((IMAGE_DOS_HEADER *)core)->e_lfanew);
            void **sv = (void **)(core + D3D12CORE_LIST_VT_RVA);
            if (D3D12CORE_LIST_VT_RVA + 96 * sizeof(void *) < nt->OptionalHeader.SizeOfImage && sv != vt &&
                sv[s->idx] == *orig)
                vt_patch(sv, (size_t)s->idx, fn, orig, name);
        }
        splog("phone: %s is on plan B (through the table)", name);
    }
    return ok;
}

static void gp_install(void)
{
    HMODULE m = GetModuleHandleW(L"d3d12.dll");
    PFN_D3D12_CREATE_DEVICE create;
    ID3D12Device *dev = NULL;
    ID3D12CommandAllocator *al = NULL;
    ID3D12GraphicsCommandList *cl = NULL;
    ID3D12GraphicsCommandList7 *cl7 = NULL;
    ID3D12CommandQueue *q = NULL;
    D3D12_COMMAND_QUEUE_DESC qd;
    void **dvt, **lvt;
    HRESULT hr;
    int ok = 1;
    char mn[64];

    if (InterlockedExchange(&g_gpTried, 1))
        return;
    if (!m) {
        splog("phone: d3d12.dll is not loaded; drawing on the phone's screen is off");
        return;
    }
    create = (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(m, "D3D12CreateDevice");
    if (!create) {
        splog("phone: D3D12CreateDevice not found");
        return;
    }
    hr = create(NULL, D3D_FEATURE_LEVEL_11_0, &k_iidDevice, (void **)&dev);
    if (FAILED(hr) || !dev) {
        splog("phone: D3D12CreateDevice failed (0x%08lx)", (unsigned long)hr);
        return;
    }
    dvt = *(void ***)dev;
    splog("phone: test device %p, table %p in %s", (void *)dev, (void *)dvt, mod_of(dvt[0], mn, sizeof mn));
    hr = dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &k_iidAlloc, (void **)&al);
    if (SUCCEEDED(hr))
        hr = dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &k_iidList, (void **)&cl);
    if (FAILED(hr) || !cl) {
        splog("phone: could not create the test list (0x%08lx)", (unsigned long)hr);
        ok = 0;
    }
    memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->lpVtbl->CreateCommandQueue(dev, &qd, &k_iidQueue, (void **)&q)))
        q = NULL;

    if (ok) {
        lvt = *(void ***)cl;
        if (SUCCEEDED(cl->lpVtbl->QueryInterface(cl, &k_iidList7, (void **)&cl7)) && cl7)
            g_l7delta = (char *)cl7 - (char *)cl;
        splog("phone: list %p table %p in %s; CommandList7 %s (delta %ld); [9]=%p [10]=%p [46]=%p", (void *)cl,
              (void *)lvt, mod_of(lvt[0], mn, sizeof mn), cl7 ? "yes" : "no", (long)g_l7delta, lvt[9], lvt[10],
              lvt[46]);
        BYTE *core = (BYTE *)GetModuleHandleW(L"D3D12Core.dll");
        void **lvt7 = cl7 ? *(void ***)cl7 : NULL;
        if (core && !g_coreStubs) {
            IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(core + ((IMAGE_DOS_HEADER *)core)->e_lfanew);
            g_coreStubs = alloc_near((ULONG_PTR)core, nt->OptionalHeader.SizeOfImage, STUBS_SIZE);
        }
        /* D3D12Core's fixed table too, in case one of the game's lists uses it */
        if (core && (void **)(core + D3D12CORE_LIST_VT_RVA) != lvt &&
            ((void **)(core + D3D12CORE_LIST_VT_RVA))[46] == lvt[46])
            splog("phone: the test list has its own table (%p); the fixed one is %p", (void *)lvt,
                  (void *)(core + D3D12CORE_LIST_VT_RVA));
        ok = vt_patch(dvt, VT_INDEX(ID3D12DeviceVtbl, CreateRenderTargetView), (void *)hk_crtv, (void **)&o_crtv,
                      "CreateRenderTargetView");
        if (ok && core) {
            vt_patch(dvt, VT_INDEX(ID3D12DeviceVtbl, CopyDescriptorsSimple), (void *)hk_cds, (void **)&o_cds,
                     "CopyDescriptorsSimple");
            vt_patch(dvt, VT_INDEX(ID3D12DeviceVtbl, CopyDescriptors), (void *)hk_cd, (void **)&o_cd,
                     "CopyDescriptors");
            ok = d3d_hook(core, lvt, &k_siteRBar, (void *)hk_rbar, (void **)&o_rbar, "ResourceBarrier") &&
                 d3d_hook(core, lvt, &k_siteReset, (void *)hk_reset, (void **)&o_reset, "Reset") &&
                 d3d_hook(core, lvt, &k_siteClose, (void *)hk_close, (void **)&o_close, "Close");
            if (ok && lvt7)
                d3d_hook(core, lvt7, &k_siteBar, (void *)hk_bar, (void **)&o_bar, "Barrier");
            if (ok && q)
                d3d_hook(core, *(void ***)q, &k_siteECL, (void *)hk_ecl, (void **)&o_ecl, "ExecuteCommandLists");
            if (ok)
                ok = d3d_hook(core, lvt, &k_siteOMRT, (void *)hk_omrt, (void **)&o_omrt, "OMSetRenderTargets");
        } else {
            ok = 0;
        }
        g_rtvInc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        cl->lpVtbl->Close(cl);
    }
    if (cl7)
        cl7->lpVtbl->Release(cl7);
    if (cl)
        cl->lpVtbl->Release(cl);
    if (al)
        al->lpVtbl->Release(al);
    if (q)
        q->lpVtbl->Release(q);
    dev->lpVtbl->Release(dev);
    if (ok && o_crtv && o_omrt && o_close && o_reset && o_rbar) {
        g_gpHooked = 1;
        if (g_t)
            g_t[T_GPUON] = 1;
        splog("phone: hooks ready; waiting for the game to draw the phone's screen (512x1024)");
    } else {
        splog("phone: some hooks are missing; drawing on the phone's screen is off");
    }
}

/* ======================================================= resources */
static int gp_create(void)
{
    ID3D12Device *dev = g_gpDev;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    D3D12_RANGE none = {0, 0};
    HRESULT hr;
    int i;
    memset(&hp, 0, sizeof hp);
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = GP_SLOT;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    for (i = 0; i < GP_NUP; i++) {
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  NULL, &k_iidResource, (void **)&g_up[i]);
        if (SUCCEEDED(hr))
            hr = g_up[i]->lpVtbl->Map(g_up[i], 0, &none, (void **)&g_upMap[i]);
        if (FAILED(hr) || !g_upMap[i]) {
            splog("phone: upload buffer %d failed (0x%08lx)", i, (unsigned long)hr);
            return 0;
        }
    }
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    for (i = 0; i < GP_NRB; i++) {
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  NULL, &k_iidResource, (void **)&g_rb[i]);
        if (FAILED(hr)) {
            splog("phone: readback buffer %d failed (0x%08lx)", i, (unsigned long)hr);
            return 0;
        }
    }
    hr = dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &k_iidFence, (void **)&g_fence);
    if (FAILED(hr)) {
        splog("phone: fence failed (0x%08lx)", (unsigned long)hr);
        return 0;
    }
    g_bg = (BYTE *)malloc(GP_SLOT);
    if (!g_bg)
        return 0;
    memset(g_bg, 0, GP_SLOT);
    splog("phone: %d upload buffers + %d readback buffers ready (%u MB)", GP_NUP, GP_NRB,
          (unsigned)((GP_NUP + GP_NRB) * (GP_SLOT >> 20)));
    return 1;
}

/* picks a free upload buffer (not the current one, and not used a moment ago) */
static int up_take(ULONGLONG now)
{
    int i, k;
    static int next;
    for (i = 0; i < GP_NUP; i++) {
        k = (next + i) % GP_NUP;
        if (k == g_upFront)
            continue;
        if (g_upUsed[k] && (LONG64)now - g_upUsed[k] < 400)
            continue;
        next = k + 1;
        return k;
    }
    return -1;
}

static void up_publish(int k, LONG kind)
{
    g_upMeta[k].kind = kind;
    MemoryBarrier();
    InterlockedExchange(&g_upFront, k);
}

/* ======================================================= drawing (CPU) */
static void px_put(BYTE *p, int bgra, float r, float g, float b, float a)
{
    float ia;
    if (a <= 0.0f)
        return;
    if (a > 1.0f)
        a = 1.0f;
    ia = 1.0f - a;
    if (bgra) {
        float t = r;
        r = b;
        b = t;
    }
    p[0] = (BYTE)(r * a + p[0] * ia + 0.5f);
    p[1] = (BYTE)(g * a + p[1] * ia + 0.5f);
    p[2] = (BYTE)(b * a + p[2] * ia + 0.5f);
    p[3] = 255;
}

static int in_ell(float x, float y, float cx, float cy, float rx, float ry)
{
    float dx = (x - cx) / rx, dy = (y - cy) / ry;
    return dx * dx + dy * dy <= 1.0f;
}

static float ell_dist(float x, float y, float cx, float cy, float rx, float ry)
{
    float dx = (x - cx) / rx, dy = (y - cy) / ry;
    return (sqrtf(dx * dx + dy * dy) - 1.0f) * (rx + ry) * 0.5f;
}

static int in_tri(float x, float y, const float *t)
{
    float d1 = (x - t[2]) * (t[1] - t[3]) - (t[0] - t[2]) * (y - t[3]);
    float d2 = (x - t[4]) * (t[3] - t[5]) - (t[2] - t[4]) * (y - t[5]);
    float d3 = (x - t[0]) * (t[5] - t[1]) - (t[4] - t[0]) * (y - t[1]);
    int neg = (d1 < 0) || (d2 < 0) || (d3 < 0), pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

/* Stremio's icon: a purple gradient disc with a white "play"; ring = the phone's selection ring */
static void draw_icon(BYTE *img, int bgra, float cx, float cy, float rx, float ry, int ring)
{
    int x, y, x0, x1, y0, y1;
    float tri[6];
    float rrx = 43.5f * rx / 37.5f, rry = 48.8f * ry / 42.0f;
    tri[0] = cx - 0.28f * rx;
    tri[1] = cy - 0.42f * ry;
    tri[2] = cx - 0.28f * rx;
    tri[3] = cy + 0.42f * ry;
    tri[4] = cx + 0.46f * rx;
    tri[5] = cy;
    x0 = (int)(cx - rrx - 6);
    x1 = (int)(cx + rrx + 7);
    y0 = (int)(cy - rry - 6);
    y1 = (int)(cy + rry + 9);
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > GP_W)
        x1 = GP_W;
    if (y1 > GP_H)
        y1 = GP_H;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            int sx, sy, cSh = 0, cDisc = 0, cTri = 0, cRs = 0, cR = 0, cHi = 0;
            BYTE *p = img + (size_t)y * GP_PITCH + (size_t)x * 4;
            float t;
            for (sy = 0; sy < 4; sy++)
                for (sx = 0; sx < 4; sx++) {
                    float fx = x + (sx + 0.5f) * 0.25f, fy = y + (sy + 0.5f) * 0.25f;
                    if (in_ell(fx, fy, cx, cy + 4.0f, rx + 1.2f, ry + 1.5f))
                        cSh++;
                    if (in_ell(fx, fy, cx, cy, rx, ry)) {
                        cDisc++;
                        if (in_tri(fx, fy, tri))
                            cTri++;
                        if (fabsf(ell_dist(fx, fy, cx, cy, rx - 1.6f, ry - 1.8f)) < 0.8f)
                            cHi++;
                    }
                    if (ring) {
                        float d = fabsf(ell_dist(fx, fy, cx, cy, rrx, rry));
                        if (d <= 2.7f)
                            cRs++;
                        if (d <= 1.6f)
                            cR++;
                    }
                }
            t = (y - (cy - ry)) / (2.0f * ry);
            if (t < 0)
                t = 0;
            if (t > 1)
                t = 1;
            px_put(p, bgra, 0, 0, 0, cSh / 16.0f * (88.0f / 255.0f));
            px_put(p, bgra, 140 + (88 - 140) * t, 108 + (52 - 108) * t, 248 + (200 - 248) * t, cDisc / 16.0f);
            px_put(p, bgra, 255, 255, 255, cHi / 16.0f * 0.30f);
            px_put(p, bgra, 255, 255, 255, cTri / 16.0f);
            if (ring) {
                px_put(p, bgra, 0, 0, 0, cRs / 16.0f * (90.0f / 255.0f));
                px_put(p, bgra, 255, 255, 255, cR / 16.0f);
            }
        }
}

/* white text as a mask (GDI), already narrowed to make up for the screen the game stretches */
static BYTE *text_mask(const wchar_t *s, int w, int h, int px, int weight)
{
    int W = w * 9 / 8, x, y;
    BITMAPINFO bi;
    void *bits = NULL;
    HDC dc;
    HBITMAP bmp, ob;
    HFONT f, of;
    RECT rc;
    BYTE *out;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    out = (BYTE *)calloc((size_t)w * h, 1);
    if (!out)
        return NULL;
    dc = CreateCompatibleDC(NULL);
    if (!dc)
        return out;
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) {
        DeleteDC(dc);
        return out;
    }
    ob = (HBITMAP)SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * h * 4);
    f = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                    CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    of = (HFONT)SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    rc.left = 0;
    rc.top = 0;
    rc.right = W;
    rc.bottom = h;
    DrawTextW(dc, s, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();
    for (y = 0; y < h; y++) {
        const BYTE *row = (const BYTE *)bits + (size_t)y * W * 4;
        for (x = 0; x < w; x++) {
            float sx = (x + 0.5f) * W / w - 0.5f, a;
            int i0 = (int)floorf(sx), i1;
            a = sx - i0;
            if (i0 < 0) {
                i0 = 0;
                a = 0;
            }
            i1 = i0 + 1 < W ? i0 + 1 : i0;
            out[(size_t)y * w + x] = (BYTE)(row[i0 * 4 + 1] * (1 - a) + row[i1 * 4 + 1] * a + 0.5f);
        }
    }
    SelectObject(dc, of);
    DeleteObject(f);
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
    return out;
}

static void draw_mask(BYTE *img, int bgra, const BYTE *mask, int w, int h, int ox, int oy, float r, float g, float b,
                      float a)
{
    int x, y;
    if (!mask)
        return;
    for (y = 0; y < h; y++) {
        int yy = oy + y;
        if (yy < 0 || yy >= GP_H)
            continue;
        for (x = 0; x < w; x++) {
            int xx = ox + x;
            BYTE m = mask[(size_t)y * w + x];
            if (xx < 0 || xx >= GP_W || !m)
                continue;
            px_put(img + (size_t)yy * GP_PITCH + (size_t)xx * 4, bgra, r, g, b, a * m / 255.0f);
        }
    }
}

/* the "pill" with the app's name below the grid (as the phone does it) */
static BYTE *g_txtPill, *g_txtBig, *g_txtSmall;

static void draw_pill(BYTE *img, int bgra)
{
    const float L = 108.0f, R = 404.0f, T = 853.0f, B = 917.0f, rx = 28.4f, ry = 32.0f, cy = (T + B) * 0.5f;
    int x, y;
    for (y = (int)T - 2; y < (int)B + 2; y++)
        for (x = (int)L - 2; x < (int)R + 2; x++) {
            int sx, sy, cIn = 0, cSt = 0;
            for (sy = 0; sy < 4; sy++)
                for (sx = 0; sx < 4; sx++) {
                    float fx = x + (sx + 0.5f) * 0.25f, fy = y + (sy + 0.5f) * 0.25f;
                    float qx = fx < L + rx ? L + rx : (fx > R - rx ? R - rx : fx);
                    float d = ell_dist(fx, fy, qx, cy, rx, ry);
                    if (d <= 0)
                        cIn++;
                    if (fabsf(d) <= 0.9f)
                        cSt++;
                }
            px_put(img + (size_t)y * GP_PITCH + (size_t)x * 4, bgra, 46, 50, 58, cIn / 16.0f * (248.0f / 255.0f));
            px_put(img + (size_t)y * GP_PITCH + (size_t)x * 4, bgra, 198, 208, 224, cSt / 16.0f * (155.0f / 255.0f));
        }
    if (!g_txtPill)
        g_txtPill = text_mask(L"Stremio", 280, 48, 30, FW_SEMIBOLD);
    draw_mask(img, bgra, g_txtPill, 280, 48, 116, 861, 255, 255, 255, 1.0f);
}

/* ======================================================= home screen: recognise + compose */
static const float k_colX[4] = {99.5f, 203.7f, 307.9f, 412.1f};
static const float k_rowY[4] = {373.0f, 490.5f, 608.0f, 725.5f};
#define CELL_ICON_X 307.9f
#define CELL_ICON_Y 725.5f

static void samp(const BYTE *img, int bgra, float x, float y, float o[3])
{
    float fx = x - 0.5f, fy = y - 0.5f, ax, ay;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy), x1, y1, c;
    const BYTE *p00, *p01, *p10, *p11;
    ax = fx - x0;
    ay = fy - y0;
    if (x0 < 0) {
        x0 = 0;
        ax = 0;
    }
    if (y0 < 0) {
        y0 = 0;
        ay = 0;
    }
    if (x0 > GP_W - 1)
        x0 = GP_W - 1;
    if (y0 > GP_H - 1)
        y0 = GP_H - 1;
    x1 = x0 + 1 < GP_W ? x0 + 1 : x0;
    y1 = y0 + 1 < GP_H ? y0 + 1 : y0;
    p00 = img + (size_t)y0 * GP_PITCH + (size_t)x0 * 4;
    p01 = img + (size_t)y0 * GP_PITCH + (size_t)x1 * 4;
    p10 = img + (size_t)y1 * GP_PITCH + (size_t)x0 * 4;
    p11 = img + (size_t)y1 * GP_PITCH + (size_t)x1 * 4;
    for (c = 0; c < 3; c++) {
        int ci = bgra ? 2 - c : c;
        float a = g_lin[p00[ci]] * (1 - ax) + g_lin[p01[ci]] * ax;
        float b = g_lin[p10[ci]] * (1 - ax) + g_lin[p11[ci]] * ax;
        o[c] = a * (1 - ay) + b * ay;
    }
}

static float min3f(const float *c) { return c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]); }

/* signature of the home screen (green phone + red news) and the cell with the white ring */
static int detect_home(const BYTE *img, int bgra, int *cellOut, float *bestOut, float *secondOut)
{
    float g[3], r[3], best = 0, second = 0;
    int cell, bestIdx = -1;
    samp(img, bgra, 432.0f, 353.0f, g);
    samp(img, bgra, 204.0f, 577.0f, r);
    if (!(g[1] > g[0] * 1.4f + 0.02f && g[1] > g[2] * 1.15f && r[0] > r[1] * 1.7f + 0.04f &&
          r[0] > r[2] * 1.7f + 0.04f)) {
        *cellOut = -1;
        return 0;
    }
    for (cell = 0; cell < 14; cell++) {
        float cx = k_colX[cell % 4], cy = k_rowY[cell / 4], score = 0;
        int k;
        for (k = 0; k < 24; k++) {
            float a = (k + 0.5f) * (6.28318530718f / 24.0f), dx = cosf(a), dy = sinf(a), c[3], w0, w1, w2, wr, wb;
            samp(img, bgra, cx + dx * 41.8f, cy + dy * 46.8f, c);
            w0 = min3f(c);
            samp(img, bgra, cx + dx * 43.5f, cy + dy * 48.8f, c);
            w1 = min3f(c);
            samp(img, bgra, cx + dx * 45.2f, cy + dy * 50.8f, c);
            w2 = min3f(c);
            samp(img, bgra, cx + dx * 52.0f, cy + dy * 58.2f, c);
            wb = min3f(c);
            wr = w0 > w1 ? (w0 > w2 ? w0 : w2) : (w1 > w2 ? w1 : w2);
            if (wr > 0.36f && wr - wb > 0.08f)
                score += 1.0f + (wr - wb);
        }
        if (score > best) {
            second = best;
            best = score;
            bestIdx = cell;
        } else if (score > second) {
            second = score;
        }
    }
    *bestOut = best;
    *secondOut = second;
    *cellOut = best >= 10.0f ? bestIdx : -1;
    return 1;
}

/* points of each cell of the grid (centre and 18 px around): 15 cells, the 15th is Stremio's */
static void grid_samples(const BYTE *img, int bgra, float out[GS_N][3])
{
    static const float off[GS_PER][2] = {{0, 0}, {-18, 0}, {18, 0}, {0, -18}, {0, 18}};
    int c, k;
    for (c = 0; c < 15; c++)
        for (k = 0; k < GS_PER; k++)
            samp(img, bgra, k_colX[c % 4] + off[k][0], k_rowY[c / 4] + off[k][1], out[c * GS_PER + k]);
}

/* how many points changed (outside of the cells skip and skip2: the selected one is animated) */
static int grid_changed(float a[GS_N][3], float b[GS_N][3], int skip, int skip2, float *worst)
{
    int i, c, n = 0;
    float w = 0;
    for (i = 0; i < GS_N; i++) {
        float d = 0;
        if (i / GS_PER == skip || i / GS_PER == skip2)
            continue;
        for (c = 0; c < 3; c++) {
            float e = fabsf(a[i][c] - b[i][c]);
            if (e > d)
                d = e;
        }
        if (d > w)
            w = d;
        if (d > 0.03f)
            n++;
    }
    *worst = w;
    return n;
}

static void box_set(D3D12_BOX *b, int l, int t, int r, int bo)
{
    if (l < 0)
        l = 0;
    if (t < 0)
        t = 0;
    if (r > GP_W)
        r = GP_W;
    if (bo > GP_H)
        bo = GP_H;
    b->left = (UINT)l;
    b->top = (UINT)t;
    b->right = (UINT)r;
    b->bottom = (UINT)bo;
    b->front = 0;
    b->back = 1;
}

static void box_copy_bg(BYTE *dst, const D3D12_BOX *b)
{
    UINT y;
    for (y = b->top; y < b->bottom; y++)
        memcpy(dst + (size_t)y * GP_PITCH + (size_t)b->left * 4, g_bg + (size_t)y * GP_PITCH + (size_t)b->left * 4,
               (size_t)(b->right - b->left) * 4);
}

/* erases the phone's white ring around 'cell' (background sampled from outside of the ring) */
static void erase_ring(BYTE *dst, int bgra, int cell, const D3D12_BOX *b)
{
    float cx = k_colX[cell % 4], cy = k_rowY[cell / 4];
    UINT x, y;
    for (y = b->top; y < b->bottom; y++)
        for (x = b->left; x < b->right; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, ex = dx / 43.5f, ey = dy / 48.8f;
            float ell = sqrtf(ex * ex + ey * ey), c[3], len;
            int bx, by;
            if (ell <= 0.88f || ell >= 1.14f)
                continue;
            samp(g_bg, bgra, x + 0.5f, y + 0.5f, c);
            if (min3f(c) <= 0.32f)
                continue;
            len = sqrtf(dx * dx + dy * dy) + 1e-4f;
            bx = (int)(cx + dx / len * 52.5f);
            by = (int)(cy + dy / len * 58.5f);
            if (bx < 0 || bx >= GP_W || by < 0 || by >= GP_H)
                continue;
            memcpy(dst + (size_t)y * GP_PITCH + (size_t)x * 4, g_bg + (size_t)by * GP_PITCH + (size_t)bx * 4, 4);
        }
}

static void compose_home(int k, int bgra, int focus, int nativeCell)
{
    BYTE *dst = g_upMap[k];
    UpMeta *m = &g_upMeta[k];
    int n = 0, i;
    /* without the selection ring the copied box is just the disc + shadow (covers less of an app opening next to it) */
    if (focus)
        box_set(&m->box[n++], 256, 668, 360, 784);
    else
        box_set(&m->box[n++], 268, 681, 348, 775);
    if (focus) {
        box_set(&m->box[n++], 104, 849, 408, 921);
        if (nativeCell >= 0 && nativeCell < 14) {
            float cx = k_colX[nativeCell % 4], cy = k_rowY[nativeCell / 4];
            box_set(&m->box[n++], (int)(cx - 60), (int)(cy - 66), (int)(cx + 61), (int)(cy + 67));
        }
    }
    for (i = 0; i < n; i++)
        box_copy_bg(dst, &m->box[i]);
    if (focus && nativeCell >= 0 && nativeCell < 14)
        erase_ring(dst, bgra, nativeCell, &m->box[2]);
    draw_icon(dst, bgra, CELL_ICON_X, CELL_ICON_Y, 37.5f, 42.0f, focus);
    if (focus)
        draw_pill(dst, bgra);
    m->n = n;
    m->bgra = bgra;
}

/* "loading" screen until the app sends its first frame */
static void compose_splash(int k, int bgra)
{
    BYTE *dst = g_upMap[k];
    int x, y;
    for (y = 0; y < GP_H; y++) {
        float t = y / (float)(GP_H - 1);
        BYTE r = (BYTE)(20 + (43 - 20) * t), g = (BYTE)(15 + (29 - 15) * t), b = (BYTE)(36 + (87 - 36) * t);
        BYTE *row = dst + (size_t)y * GP_PITCH;
        for (x = 0; x < GP_W; x++) {
            row[x * 4 + 0] = bgra ? b : r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = bgra ? r : b;
            row[x * 4 + 3] = 255;
        }
    }
    draw_icon(dst, bgra, 256.0f, 420.0f, 80.0f, 90.0f, 0);
    if (!g_txtBig)
        g_txtBig = text_mask(L"Stremio", 400, 64, 46, FW_SEMIBOLD);
    if (!g_txtSmall)
        g_txtSmall = text_mask(TX(L"opening\x2026", L"abrindo\x2026"), 400, 40, 24, FW_NORMAL);
    draw_mask(dst, bgra, g_txtBig, 400, 64, 56, 540, 255, 255, 255, 1.0f);
    draw_mask(dst, bgra, g_txtSmall, 400, 40, 56, 610, 200, 190, 235, 1.0f);
    g_upMeta[k].n = 0;
    g_upMeta[k].bgra = bgra;
}

/* frame of the app (BGRA from the host) -> the phone's 512x1024 screen, rotated and scaled (bilinear) */
static int g_ax0[1024], g_ax1[1024], g_axf[1024], g_ay0[1024], g_ay1[1024], g_ayf[1024];

static void axis_map(int *i0, int *i1, int *fr, int dn, int sn, int reverse)
{
    int i;
    for (i = 0; i < dn; i++) {
        float s = ((reverse ? dn - 1 - i : i) + 0.5f) * sn / dn - 0.5f;
        int a = (int)floorf(s);
        float f = s - a;
        if (a < 0) {
            a = 0;
            f = 0;
        }
        if (a > sn - 1)
            a = sn - 1;
        i0[i] = a;
        i1[i] = a + 1 < sn ? a + 1 : a;
        fr[i] = (int)(f * 256.0f + 0.5f);
    }
}

static void convert_frame(int k, const BYTE *src, int sw, int sh, int ss, int rot, int bgra)
{
    BYTE *dst = g_upMap[k];
    int x, y;
    if (!rot) {
        axis_map(g_ax0, g_ax1, g_axf, GP_W, sw, 0); /* x -> column */
        axis_map(g_ay0, g_ay1, g_ayf, GP_H, sh, 0); /* y -> row */
    } else {
        /* landscape: x of the screen -> row of the source (reversed), y of the screen -> column of the source */
        axis_map(g_ax0, g_ax1, g_axf, GP_W, sh, !g_gpFlipLand);
        axis_map(g_ay0, g_ay1, g_ayf, GP_H, sw, g_gpFlipLand);
    }
    for (y = 0; y < GP_H; y++) {
        BYTE *o = dst + (size_t)y * GP_PITCH;
        int fy = g_ayf[y];
        for (x = 0; x < GP_W; x++) {
            const BYTE *a, *b, *c, *d;
            int fx = g_axf[x], ch;
            if (!rot) {
                const BYTE *r0 = src + (size_t)g_ay0[y] * ss, *r1 = src + (size_t)g_ay1[y] * ss;
                a = r0 + g_ax0[x] * 4;
                b = r0 + g_ax1[x] * 4;
                c = r1 + g_ax0[x] * 4;
                d = r1 + g_ax1[x] * 4;
            } else {
                const BYTE *r0 = src + (size_t)g_ax0[x] * ss, *r1 = src + (size_t)g_ax1[x] * ss;
                /* here a = (row ax0, column ay0) ... fx moves along the rows, fy along the columns */
                a = r0 + g_ay0[y] * 4;
                b = r1 + g_ay0[y] * 4;
                c = r0 + g_ay1[y] * 4;
                d = r1 + g_ay1[y] * 4;
            }
            for (ch = 0; ch < 3; ch++) {
                int top = a[ch] * (256 - fx) + b[ch] * fx, bot = c[ch] * (256 - fx) + d[ch] * fx;
                int v = (top * (256 - fy) + bot * fy + 32768) >> 16;
                o[x * 4 + (bgra ? ch : 2 - ch)] = (BYTE)v;
            }
            o[x * 4 + 3] = 255;
        }
    }
    g_upMeta[k].n = 0;
    g_upMeta[k].bgra = bgra;
}

/* ======================================================= background work */
static void gp_set_focus(int f, int from, const char *why)
{
    if (InterlockedExchange(&g_focus, f) != f) {
        g_focusFrom = from;
        splog("phone: Stremio's icon %s (%s)", f ? "selected" : "not selected", why);
        if (g_gpEvent)
            SetEvent(g_gpEvent);
    }
}

static void gp_read_back(ULONGLONG now)
{
    int k, best = -1, ok = 0, cell = -1, home;
    LONG64 bestAt = 0;
    UINT64 done = g_fence ? g_fence->lpVtbl->GetCompletedValue(g_fence) : 0;
    ID3D12Resource *from;
    float sc = 0, sc2 = 0;
    for (k = 0; k < GP_NRB; k++) {
        LONG64 at = g_rbAt[k], fv = g_rbFence[k];
        /* without the ExecuteCommandLists hook (another mod in front of us): read after 250 ms */
        int ready = (fv > 0 && (UINT64)fv <= done) || (!g_eclSeen && fv == 0 && (LONG64)now - at > 250);
        if (at > 0 && ready && at > bestAt) {
            best = k;
            bestAt = at;
        }
    }
    if (best < 0)
        return;
    if (InterlockedCompareExchange64(&g_rbAt[best], -1, bestAt) != bestAt)
        return;
    {
        D3D12_RANGE rr = {0, GP_SLOT}, wr = {0, 0};
        BYTE *p = NULL;
        if (SUCCEEDED(g_rb[best]->lpVtbl->Map(g_rb[best], 0, &rr, (void **)&p)) && p) {
            memcpy(g_bg, p, GP_SLOT);
            g_rb[best]->lpVtbl->Unmap(g_rb[best], 0, &wr);
            ok = 1;
        }
    }
    from = g_rbFrom[best];
    g_bgBgra = fmt_bgra8(g_rbFmt[best]);
    g_rbFence[best] = 0;
    InterlockedExchange64(&g_rbAt[best], 0);
    for (k = 0; k < GP_NRB; k++) {
        LONG64 at = g_rbAt[k];
        if (at > 0 && at < bestAt && g_rbFence[k] && (UINT64)g_rbFence[k] <= done)
            InterlockedCompareExchange64(&g_rbAt[k], 0, at); /* older readbacks: drop them */
    }
    if (!ok)
        return;
    InterlockedIncrement(&s_rbDone);
    g_bgAt = now;
    home = detect_home(g_bg, g_bgBgra, &cell, &sc, &sc2);
    g_lastScore = sc;
    g_lastSecond = sc2;
    if (home) {
        float gs[GS_N][3];
        InterlockedIncrement(&s_home);
        g_homeRes = from;
        phone_res_add(from);
        InterlockedExchange64(&g_homeUntil, (LONG64)now + 450);
        grid_samples(g_bg, g_bgBgra, gs);
        /* A on one of the game's apps: the icon stays until the grid starts to change (the app opening) */
        if (g_iconWatch && bestAt > g_iconBlockAt) {
            float worst = 0;
            int n;
            LONG64 blockAt = g_iconBlockAt;
            if (g_gsRefFor != blockAt) {
                /* reference: the last readback with the home screen before the A (or this one) */
                memcpy(g_gsRef, g_gsHomeOk && blockAt - g_gsHomeAt < 700 ? g_gsHome : gs, sizeof g_gsRef);
                g_gsRefFor = blockAt;
            }
            n = grid_changed(gs, g_gsRef, g_iconWatchCell, -1, &worst);
            if (n >= 3) {
                InterlockedExchange64(&g_iconUntil, 0);
                InterlockedExchange(&g_iconWait, 1); /* back when the player returns to the home screen */
                InterlockedExchange(&g_iconWatch, 0);
                InterlockedIncrement(&s_iconWatchCut);
                splog("phone: the grid started to change %lld ms after the A (%d points, up to %.2f); the icon is gone",
                      bestAt - blockAt, n, worst);
            } else if (bestAt - blockAt > 1500) {
                InterlockedExchange(&g_iconWatch, 0); /* nothing opened: the icon stays */
            }
        }
        /* is the grid still? (same as the previous readback, outside of the selected cell and of Stremio's):
           while the phone comes up or an app opens/closes it moves, and the icon waits */
        {
            float worst = 0;
            int moving = !g_gsHomeOk || grid_changed(gs, g_gsHome, cell, 14, &worst) >= 3;
            if (!g_homeSince)
                g_homeSince = bestAt;
            g_iconHomeN = moving ? 0 : g_iconHomeN < 100 ? g_iconHomeN + 1 : 100;
        }
        if (!g_iconWatch) {
            memcpy(g_gsHome, gs, sizeof g_gsHome);
            g_gsHomeOk = 1;
            g_gsHomeAt = bestAt;
        }
        /* after an A on one of the game's apps the icon waits for the app; if nothing opened in 1.5 s, it returns */
        if (g_iconWait && bestAt - g_iconBlockAt > 1500)
            InterlockedExchange(&g_iconWait, 0);
        if (!g_iconWait &&
            (g_iconWatch || (bestAt >= g_iconBlockAt + 250 && (g_iconHomeN >= 2 || bestAt - g_homeSince > 1500))))
            InterlockedExchange64(&g_iconUntil, (LONG64)now + 300);
        g_nativeCell = cell;
        g_nativeAt = (LONG64)now;
    } else {
        /* the phone no longer shows the home screen (another app opened): the icon goes away right now */
        if (InterlockedExchange64(&g_iconUntil, 0) > (LONG64)now)
            InterlockedIncrement(&s_iconCut);
        if (g_iconWatch && bestAt > g_iconBlockAt && InterlockedExchange(&g_iconWatch, 0))
            splog("phone: the game's app opened %lld ms after the A; the icon is gone", bestAt - g_iconBlockAt);
        if (g_iconWait && bestAt > g_iconBlockAt)
            InterlockedExchange(&g_iconWait, 0); /* the game's app opened */
        g_iconHomeN = 0;
        g_homeSince = 0;
        g_gsHomeOk = 0;
        g_nativeCell = -1;
    }
}

/* A on Stremio's icon: the opening screen shows right away, without waiting for the app */
static volatile LONG64 g_gpPreUntil;
static void gp_pre_open(ULONGLONG now)
{
    g_gpPreUntil = (LONG64)now + 4000;
    if (g_gpEvent)
        SetEvent(g_gpEvent);
}

static DWORD WINAPI gp_worker(LPVOID unused)
{
    HANDLE ev[2];
    int nev = 0;
    LONG lastSeq = -1, lastFocus = -1, lastCell = -2, staleSeq = -1;
    ULONGLONG lastCompose = 0, wantSince = 0;
    int haveFrame = 0, splashDone = 0;
    (void)unused;
    ev[nev++] = g_gpEvent;
    if (g_tEvent)
        ev[nev++] = g_tEvent;
    for (;;) {
        ULONGLONG now;
        int want, pre;
        WaitForMultipleObjects((DWORD)nev, ev, FALSE, g_iconWatch ? 2 : 15);
        now = GetTickCount64();
        if (!g_gpReady) {
            if (g_gpDev && !g_gpFailed) {
                if (gp_create())
                    g_gpReady = 1;
                else
                    g_gpFailed = 1;
            }
            continue;
        }
        tv_work(now); /* the TV's console (tv.c) */
        want = g_t && g_t[T_WANT] && g_t[T_MODE] == 0 && host_alive();
        pre = 0;
        if (!want && g_t && g_sh && g_sh[SH_PHONEOPEN] && (LONG64)now < g_gpPreUntil && host_alive()) {
            want = 1; /* asked from the icon: opening screen until the app sends its first frame */
            pre = 1;
        }
        if (want != g_fullWanted) {
            g_fullWanted = want;
            haveFrame = 0;
            splashDone = 0;
            lastSeq = -1;
            /* the last frame of the previous time is still in memory: only a new frame counts */
            staleSeq = (pre && g_t) ? g_t[T_SEQ] : -1;
            wantSince = now;
            lastCompose = 0;
            if (!want)
                lastFocus = -1;
        }
        if (want) {
            LONG seq = g_t[T_SEQ];
            int f = g_t[T_FRONT] & 1, sw = g_t[T_W0 + f * 4], sh = g_t[T_H0 + f * 4], ss = g_t[T_S0 + f * 4],
                rot = g_t[T_R0 + f * 4] & 1;
            int valid = seq > 0 && sw >= 64 && sh >= 64 && sw <= 4096 && sh <= 4096 && ss >= sw * 4 &&
                        (size_t)ss * (size_t)sh <= T3D_BUF;
            int bgra = fmt_bgra8(g_phoneFmt);
            if (!pre && valid && seq != lastSeq && seq != staleSeq) {
                int k = up_take(now);
                if (k >= 0) {
                    convert_frame(k, g_tBase + (size_t)f * T3D_BUF, sw, sh, ss, rot, bgra);
                    up_publish(k, UK_FULL);
                    InterlockedIncrement(&s_conv);
                    lastSeq = seq;
                    haveFrame = 1;
                    g_landWant = rot;
                }
            } else if (!haveFrame && !splashDone) {
                int k = up_take(now);
                if (k >= 0) {
                    compose_splash(k, bgra);
                    up_publish(k, UK_FULL);
                    splashDone = 1;
                }
            }
            (void)wantSince;
            continue;
        }
        g_landWant = 0;
        gp_read_back(now);
        if (g_gpIcon && (LONG64)now < g_homeUntil) {
            LONG foc = g_focus, cell = g_nativeCell;
            if (foc != lastFocus || (foc && cell != lastCell) || now - lastCompose > 250 ||
                g_upMeta[g_upFront < 0 ? 0 : g_upFront].kind != UK_HOME || g_upFront < 0) {
                int k = up_take(now);
                if (k >= 0) {
                    compose_home(k, g_bgBgra, foc, foc ? (cell >= 0 ? cell : g_focusFrom) : -1);
                    up_publish(k, UK_HOME);
                    lastCompose = now;
                    lastFocus = foc;
                    lastCell = cell;
                }
            }
        }
    }
    return 0;
}
