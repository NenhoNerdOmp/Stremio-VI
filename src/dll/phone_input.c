/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * phone_input.c - the rest of phone.c: turning the phone sideways, the controller on the home
 * screen, statistics and the on/off switch. Included after phone.c.
 *
 * The hook that turns the phone (hk_attach) and the search for the phone in the game's list of
 * objects are adapted from Pocket-iOS by FaZeBuns (GPL-3.0-or-later): rewritten in C and changed for
 * this mod in December 2026.
 */

/* ======================================================= the phone sideways */
/* (matrix *out, object *child, bool) -> bool: where an object attached to the character is, every frame */
#define RVA_ATTACH 0x04FAA1E0u
#define RVA_OBJPOOL 0x0ABBE2E8u
#define RVA_PLAYERPED 0x0AB56E38u
#define PHONE_MODEL_HASH 0x2FD67485u
/* the model that is really in the player's hand */
#define PHONE_HAND_HASH 0xd6ff7b83u
#define PHONE_MODEL_KEY 0x27FF07A669B198F4ull
#define ATTACH_LEN 19
#define ATTACH_PRINT 0x4420b709bb1b990eull
typedef BYTE (*Attach_t)(float *, ULONG_PTR, BYTE);
static Attach_t g_attachTramp;
static int g_gpTest;
static ULONGLONG g_gpStart;
static volatile ULONG_PTR g_phoneEnt;
static volatile LONG g_landTarget;
static volatile LONG64 g_landT0;
static volatile LONG g_landFromBits;
static volatile LONG s_attach;
/* where the phone goes when sideways, in metres, along the axes of the upright phone (side, towards the
   camera, up): close to the thumb. Can be changed in the .ini while the game runs. */
static volatile float g_landSide = -0.012f, g_landFront = 0.042f, g_landUp = -0.004f;

static float land_t(void)
{
    LONG fb = g_landFromBits;
    float from, to = g_landTarget ? 1.0f : 0.0f, k;
    memcpy(&from, &fb, 4);
    k = (float)((LONG64)GetTickCount64() - g_landT0) / 380.0f;
    if (k >= 1.0f)
        return to;
    if (k <= 0.0f)
        return from;
    return from + (to - from) * k;
}

static void land_set(int target)
{
    float cur;
    LONG b;
    if (g_landTarget == target)
        return;
    cur = land_t();
    memcpy(&b, &cur, 4);
    g_landFromBits = b;
    g_landT0 = (LONG64)GetTickCount64();
    g_landTarget = target;
    splog("phone: turning it %s", target ? "sideways" : "upright");
}

/*
 * Objects attached close to the player. The model alone does not always tell which one is the
 * phone in the hand, so it is found by its movement: when the phone comes up, the object shows up
 * (or leaves the pocket) and goes to the front of the chest. The horizontal distance and the
 * height relative to the player do not change when they just turn around.
 */
#define NEAR_MAX 48
typedef struct {
    ULONG_PTR ent;
    DWORD hash;
    float rad, hgt;         /* now: horizontal distance and height relative to the player (m) */
    float radDown, hgtDown; /* the last time it was seen with the phone down */
    ULONGLONG first, last, lastDown;
    LONG hits;
} NearEnt;
static NearEnt g_near[NEAR_MAX];
static SRWLOCK g_nearLock = SRWLOCK_INIT;
static volatile ULONG_PTR g_nearPed; /* the player */
static float g_nearPos[3];           /* position of the player, copied on every frame (the hook does not read the player) */
static volatile LONG g_nearUp;       /* the phone is up */
static volatile LONG64 g_nearUpAt;   /* when it came up */
static float g_lastOut[16];          /* last rotated matrix (for the log) */
static volatile ULONG_PTR g_lastOutEnt;

static void near_note(ULONG_PTR ent, float rad, float hgt)
{
    ULONGLONG now = GetTickCount64(), oldT = ~0ull;
    int i, fr = -1, old = -1, up = g_nearUp != 0;
    NearEnt *n;
    AcquireSRWLockExclusive(&g_nearLock);
    for (i = 0; i < NEAR_MAX; i++) {
        if (g_near[i].ent == ent)
            break;
        if (!g_near[i].ent) {
            if (fr < 0)
                fr = i;
        } else if (g_near[i].last < oldT) {
            oldT = g_near[i].last;
            old = i;
        }
    }
    if (i == NEAR_MAX) {
        i = fr >= 0 ? fr : old;
        if (i < 0 || (fr < 0 && now - oldT < 3000)) {
            ReleaseSRWLockExclusive(&g_nearLock);
            return;
        }
        memset(&g_near[i], 0, sizeof g_near[i]);
        g_near[i].ent = ent;
        g_near[i].first = now;
    }
    n = &g_near[i];
    n->rad = rad;
    n->hgt = hgt;
    n->last = now;
    n->hits++;
    if (!up) {
        n->radDown = rad;
        n->hgtDown = hgt;
        n->lastDown = now;
    }
    ReleaseSRWLockExclusive(&g_nearLock);
}

static BYTE hk_attach(float *m, ULONG_PTR ent, BYTE flag)
{
    BYTE ok = g_attachTramp(m, ent, flag);
    float t, s, th, sn, cs, r0[3], r1[3], r2[3], p[3];
    int i;
    ULONG_PTR ped = g_nearPed;
    if (ok && m && ent && ped && ent != ped) {
        float dx = m[12] - g_nearPos[0], dy = m[13] - g_nearPos[1], dz = m[14] - g_nearPos[2],
              d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < 1.44f)
            near_note(ent, sqrtf(dx * dx + dy * dy), dz);
    }
    if (!ok || !m || !ent || ent != g_phoneEnt)
        return ok;
    t = land_t();
    if (t <= 0.0005f)
        return ok;
    InterlockedIncrement(&s_attach);
    s = t * t * (3.0f - 2.0f * t);
    th = 1.5707963f * s;
    sn = sinf(th);
    cs = cosf(th);
    for (i = 0; i < 3; i++) {
        r0[i] = m[i];
        r1[i] = m[4 + i];
        r2[i] = m[8 + i];
        p[i] = m[12 + i];
    }
    if (!isfinite(r0[0]) || !isfinite(r1[0]) || !isfinite(r2[0]) || !isfinite(p[0]))
        return ok;
    {
        float side = g_landSide * s, front = -g_landFront * s, up = g_landUp * s;
        for (i = 0; i < 3; i++) {
            /* turns in the plane of the screen, around its normal (r1); the speaker goes to the left */
            m[i] = cs * r0[i] + sn * r2[i];
            m[8 + i] = -sn * r0[i] + cs * r2[i];
            m[12 + i] = p[i] + r0[i] * side + r1[i] * front + r2[i] * up;
        }
    }
    memcpy(g_lastOut, m, sizeof g_lastOut);
    g_lastOutEnt = ent;
    return ok;
}

/* reads the model (hash of its name) of an object without trusting that it still exists */
static DWORD ent_model_hash(ULONG_PTR e)
{
    ULONG_PTR mi = 0;
    DWORD h = 0;
    if (!rd(e + 0x20, &mi, 8) || mi < 0x10000 || !rd(mi + 0x68, &h, 4))
        return 0;
    return h;
}

/* picks the phone in the hand among the objects attached close to the player */
static ULONG_PTR near_pick(ULONGLONG now, int log)
{
    static NearEnt c[NEAR_MAX];
    LONG64 upAt = g_nearUpAt;
    ULONG_PTR best = 0;
    float bestS = -1e9f;
    int i, n = 0;
    AcquireSRWLockShared(&g_nearLock);
    memcpy(c, g_near, sizeof c);
    ReleaseSRWLockShared(&g_nearLock);
    for (i = 0; i < NEAR_MAX; i++) {
        NearEnt *e = &c[i];
        int isNew, moved, cand;
        float mv = 0, sc;
        if (!e->ent || now - e->last > 400)
            continue;
        n++;
        isNew = (LONG64)e->first + 300 >= upAt || !e->lastDown || (LONG64)e->lastDown < upAt - 15000;
        if (!isNew)
            mv = sqrtf((e->rad - e->radDown) * (e->rad - e->radDown) + (e->hgt - e->hgtDown) * (e->hgt - e->hgtDown));
        moved = !isNew && mv > 0.10f;
        e->hash = ent_model_hash(e->ent);
        cand = (isNew || moved || e->hash == PHONE_MODEL_HASH || e->hash == PHONE_HAND_HASH) && e->rad < 0.9f &&
               e->hgt > -0.5f && e->hgt < 0.9f;
        /* the phone in the hand is in front of the chest: it shows up (or leaves the pocket) when the phone
           comes up. Hats and glasses move little and are higher. */
        sc = (e->hash == PHONE_MODEL_HASH ? 2.0f : 0.0f) + (e->hash == PHONE_HAND_HASH ? 3.0f : 0.0f) +
             (isNew ? 1.0f : 0.0f) +
             (moved ? 0.5f + (mv > 0.5f ? 0.5f : mv) : 0.0f) - 0.5f * (fabsf(e->hgt - 0.3f) + fabsf(e->rad - 0.35f));
        if (log)
            splog("phone:   object %p model 0x%08lx %s%s dist %.2f height %.2f (phone down: %.2f/%.2f) %ld times%s",
                  (void *)e->ent, (unsigned long)e->hash, isNew ? "new" : (moved ? "moved" : "still"),
                  e->hash == PHONE_MODEL_HASH ? " (phone)" : "", e->rad, e->hgt, e->radDown, e->hgtDown, e->hits,
                  cand ? " <- candidate" : "");
        if (cand && sc > bestS) {
            bestS = sc;
            best = e->ent;
        }
    }
    if (log)
        splog("phone: %d objects attached close to the player; picked %p", n, (void *)best);
    return best;
}

/* centimetres in the .ini ([Phone3D] LandscapeSide/LandscapeForward/LandscapeUp) -> metres */
static float ini_cm(const wchar_t *key, float defM)
{
    wchar_t b[32], *q, *end = NULL;
    double v;
    ini_str(L"Phone3D", key, L"", b, 32);
    if (!b[0])
        return defM;
    for (q = b; *q; q++)
        if (*q == L',')
            *q = L'.';
    v = wcstod(b, &end);
    if (end == b || !isfinite(v) || v < -30.0 || v > 30.0)
        return defM;
    return (float)(v / 100.0);
}

static void land_load(int log)
{
    float s = ini_cm(L"LandscapeSide", -0.012f), f = ini_cm(L"LandscapeForward", 0.042f),
          u = ini_cm(L"LandscapeUp", -0.004f);
    if (s != g_landSide || f != g_landFront || u != g_landUp || log) {
        g_landSide = s;
        g_landFront = f;
        g_landUp = u;
        splog("phone: position when sideways: side %.1f cm, forward %.1f cm, up %.1f cm", s * 100.0f, f * 100.0f,
              u * 100.0f);
    }
}

static DWORD *g_poolMeta;
static DWORD g_poolMetaCap;
static ULONG_PTR g_phoneModelInfo;

/* the player's phone in the game's list of objects */
static ULONG_PTR find_phone_entity(int *count, float *distOut)
{
    ULONG_PTR pool = 0, base = 0, meta = 0, ped = 0, best = 0;
    DWORD stride = 0, cap = 0, mask = 0, i;
    float pp[3], bestD = 1e30f;
    int havePed = 0;
    *count = 0;
    *distOut = -1.0f;
    if (!g_game || !rd(g_game + RVA_OBJPOOL, &pool, 8) || pool < 0x10000)
        return 0;
    if (!rd(pool, &base, 8) || !rd(pool + 0x08, &stride, 4) || !rd(pool + 0x0C, &cap, 4) ||
        !rd(pool + 0x28, &meta, 8) || !rd(pool + 0x30, &mask, 4))
        return 0;
    if (base < 0x10000 || meta < 0x10000 || !stride || stride > 0x10000 || !cap || cap > 0x1FFFF)
        return 0;
    if (g_poolMetaCap < cap) {
        free(g_poolMeta);
        g_poolMeta = (DWORD *)malloc((size_t)cap * 4);
        g_poolMetaCap = g_poolMeta ? cap : 0;
        if (!g_poolMeta)
            return 0;
    }
    if (!rd(meta, g_poolMeta, (SIZE_T)cap * 4))
        return 0;
    if (rd(g_game + RVA_PLAYERPED, &ped, 8) && ped > 0x10000 && rd(ped + 0x70, pp, 12) && isfinite(pp[0]))
        havePed = 1;
    for (i = 0; i < cap; i++) {
        ULONG_PTR e, mi = 0;
        if (mask & ~g_poolMeta[i])
            continue;
        e = base + (ULONG_PTR)i * stride;
        if (!rd(e + 0x20, &mi, 8) || mi < 0x10000)
            continue;
        if (mi != g_phoneModelInfo) {
            DWORD h = 0;
            unsigned long long key = 0;
            if (!rd(mi + 0x68, &h, 4))
                continue;
            if (h != PHONE_MODEL_HASH && (!rd(mi + 0x60, &key, 8) || key != PHONE_MODEL_KEY))
                continue;
            g_phoneModelInfo = mi;
        }
        (*count)++;
        if (havePed) {
            float ep[3], d;
            if (!rd(e + 0x70, ep, 12) || !isfinite(ep[0]))
                continue;
            d = (ep[0] - pp[0]) * (ep[0] - pp[0]) + (ep[1] - pp[1]) * (ep[1] - pp[1]) +
                (ep[2] - pp[2]) * (ep[2] - pp[2]);
            if (d < bestD) {
                bestD = d;
                best = e;
            }
        } else if (!best) {
            best = e;
        }
    }
    if (best && havePed)
        *distOut = sqrtf(bestD);
    return best;
}

static void land_install(void)
{
    if (!g_gpRot3D || !g_game)
        return;
    if (!stubs_ready(g_game, GAME_SIZE)) {
        splog("phone: no memory close to the game; the phone will not turn (the app turns only the image)");
        return;
    }
    if (hook_entry(g_game + RVA_ATTACH, ATTACH_LEN, ATTACH_PRINT, 10, (const void *)hk_attach, (void **)&g_attachTramp,
                   "phone rotation"))
        splog("phone: hook that turns the phone installed");
    else
        splog("phone: the hook that turns the phone is off (the app turns only the image)");
}

/* ======================================================= controller on the home screen */
static WORD gp_input(const SpXState *s, WORD raw, WORD pressed, ULONGLONG now, int *openReq)
{
    LONG cell;
    int home;
    if (!g_gpOn || !g_gpHooked || !g_gpIcon || !g_gpReady || !g_sh)
        return 0;
    home = g_sh[SH_PHONEOPEN] && (LONG64)now < g_homeUntil;
    if (!home) {
        if (g_focus)
            gp_set_focus(0, -1, "left the home screen");
        return 0;
    }
    cell = (LONG64)now - g_nativeAt < 700 ? g_nativeCell : -1;
    if (!g_focus) {
        if (pressed & B_A) {
            /* A on one of the game's apps: the game takes up to ~1 s to start opening it. Stremio's icon
               stays in the grid, like the others, until a readback shows the grid changing (phone.c);
               without that ([Phone3D] WaitForApp=0) it goes away on this very frame */
            InterlockedExchange64(&g_iconBlockAt, (LONG64)now);
            InterlockedIncrement(&s_iconA);
            if (g_iconWatchOn && (LONG64)now < g_iconUntil) {
                g_iconWatchCell = cell;
                InterlockedExchange(&g_iconWait, 0);
                InterlockedExchange(&g_iconWatch, 1);
                if (g_gpEvent)
                    SetEvent(g_gpEvent);
            } else {
                InterlockedExchange(&g_iconWait, 1);
                InterlockedExchange64(&g_iconUntil, 0);
            }
            return 0;
        }
        if ((pressed & B_RIGHT) && cell == 13) {
            gp_set_focus(1, 13, "right, from the last app");
            return B_RIGHT;
        }
        if ((pressed & B_DOWN) && (cell == 10 || cell == 11)) {
            gp_set_focus(1, cell, "down");
            return B_DOWN;
        }
        return 0;
    }
    {
        WORD sw = (WORD)(raw & (B_UP | B_DOWN | B_LEFT | B_RIGHT | B_A | B_X | B_Y));
        int stick = s && (s->Gamepad.sThumbLX > 20000 || s->Gamepad.sThumbLX < -20000 ||
                          s->Gamepad.sThumbLY > 20000 || s->Gamepad.sThumbLY < -20000);
        if (pressed & B_A) {
            *openReq = 1;
            return sw;
        }
        if ((pressed & (B_LEFT | B_UP | B_B)) || stick)
            gp_set_focus(0, -1, (pressed & B_B) ? "B" : "back to the phone's apps");
        return sw; /* B is not hidden: the game gets it too */
    }
}

/* the icon in the grid works (the home screen was recognised at least once); before that, OpenButton
   still opens the app on the phone */
static int gp_phone_ready(void) { return g_gpOn && g_gpHooked && g_gpIcon && g_gpReady && g_phoneRes[0] != NULL; }

/* the app opened on the phone: the DLL announces the size the app must draw (9:16) */
static void gp_announce(void)
{
    if (!g_t)
        return;
    g_t[T_TGTW] = GP_SRCW;
    g_t[T_TGTH] = GP_H;
    g_t[T_TGTIDX] = 1;
    g_t[T_NPLAYERS] = 1;
    InterlockedIncrement(&g_t[T_TGTSEQ]);
    splog("phone: app open; drawing %dx%d on the phone's screen", GP_SRCW, GP_H);
}

/* ======================================================= start / tick */
static void gp_init(void)
{
    HANDLE th;
    g_gpOn = ini_int(L"Phone3D", L"Enabled", 1);
    if (!g_gpOn) {
        splog("phone: off ([Phone3D] Enabled=0)");
        return;
    }
    g_gpIcon = ini_int(L"Phone3D", L"GridIcon", 1);
    g_iconWatchOn = ini_int(L"Phone3D", L"WaitForApp", 1);
    g_gpRot3D = ini_int(L"Phone3D", L"Rotate3D", 1);
    g_gpFlipLand = ini_int(L"Phone3D", L"FlipLandscape", 0);
    g_gpTest = ini_int(L"Phone3D", L"TestWithoutGame", 0); /* only for the test program */
    tv_init();
    land_load(1);
    g_gpStart = GetTickCount64();
    gp_init_lut();
    g_gpEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    th = CreateThread(NULL, 0, gp_worker, NULL, 0, NULL);
    if (th)
        CloseHandle(th);
    splog("phone: on (icon=%d rotate=%d)", g_gpIcon, g_gpRot3D);
}

static void gp_tick(ULONGLONG now, ULONGLONG gameSince)
{
    static ULONGLONG nextStat, nextScan, downSince;
    static int landHooked, closeSent;
    int phoneUp;
    if (!g_gpOn)
        return;
    if (g_gpTest && g_sh && g_gpHooked) { /* test: the test program picks the focus */
        gp_set_focus(g_sh[60] != 0, 13, "test");
        tv_test(g_sh[61]);
    }
    if (!g_gpTried) {
        if ((g_game && gameSince && now - gameSince > 4000 &&
             (GetModuleHandleW(L"D3D12Core.dll") || now - gameSince > 30000)) ||
            (g_gpTest && g_sh && now - g_gpStart > 1500)) {
            gp_install();
        }
        return;
    }
    if (!g_gpHooked)
        return;
    if (!landHooked) {
        landHooked = 1;
        land_install();
    }
    phoneUp = g_sh && g_sh[SH_PHONEOPEN];

    /* the phone was put away with the app open: ask the app to close */
    if (g_fullWanted && !phoneUp) {
        if (!downSince)
            downSince = now;
        if (!closeSent && now - downSince > 2000 && g_t) {
            closeSent = 1;
            InterlockedIncrement(&g_t[T_CLOSEREQ]);
            splog("phone: the phone was put away; closing the app");
        }
    } else {
        downSince = 0;
        closeSent = 0;
    }

    /* the player and the phone being up, to find the phone in the hand by its movement */
    if (g_attachTramp) {
        ULONG_PTR ped = 0;
        float pp[3];
        if (g_game && rd(g_game + RVA_PLAYERPED, &ped, 8) && ped > 0x10000 && rd(ped + 0x70, pp, 12) &&
            isfinite(pp[0]) && isfinite(pp[1]) && isfinite(pp[2])) {
            g_nearPos[0] = pp[0]; /* +0x70 = position of the player */
            g_nearPos[1] = pp[1];
            g_nearPos[2] = pp[2];
            g_nearPed = ped;
        } else {
            g_nearPed = 0;
        }
        if (phoneUp != (g_nearUp != 0)) {
            if (phoneUp)
                g_nearUpAt = (LONG64)now;
            g_nearUp = phoneUp;
        }
    }

    /* the phone sideways */
    if (g_attachTramp) {
        static int logged, checked;
        static ULONGLONG fullSince;
        int want = g_fullWanted && phoneUp && g_landWant;
        if (!phoneUp) {
            logged = 0;
            checked = 0;
        }
        if (want && now >= nextScan) {
            int cnt = 0, logIt = !logged;
            float dist = -1.0f;
            ULONG_PTR e = near_pick(now, logIt), pool = find_phone_entity(&cnt, &dist);
            if (logIt)
                splog("phone: phones in the list of objects: %d (closest %p at %.2f m from the player)", cnt,
                      (void *)pool, dist);
            logged = 1;
            if (!e && pool && dist >= 0 && dist < 1.2f)
                e = pool;
            if (e != g_phoneEnt) {
                g_phoneEnt = e;
                checked = 0;
                if (e)
                    splog("phone: the phone in the hand = %p (model 0x%08lx)", (void *)e,
                          (unsigned long)ent_model_hash(e));
                else
                    splog("phone: could not find the phone in the hand; only the image turns");
            }
            nextScan = now + (e ? 700 : 200);
        }
        land_set(want && g_phoneEnt);
        /* check: did the rotated matrix reach the object? (once each time the phone comes up) */
        if (want && g_phoneEnt && land_t() >= 0.999f) {
            if (!fullSince)
                fullSince = now;
            if (!checked && now - fullSince > 700 && g_lastOutEnt == g_phoneEnt) {
                float em[16], d = 0;
                int k;
                checked = 1;
                if (rd(g_phoneEnt + 0x40, em, sizeof em)) {
                    for (k = 0; k < 15; k++)
                        if (k % 4 != 3)
                            d += fabsf(em[k] - g_lastOut[k]);
                    splog("phone: matrix in the object is %s the rotated one (diff %.4f); object x=(%.2f %.2f %.2f) "
                          "ours x=(%.2f %.2f %.2f) pos (%.2f %.2f %.2f)/(%.2f %.2f %.2f)",
                          d < 0.01f ? "THE SAME as" : "different from", d, em[0], em[1], em[2], g_lastOut[0], g_lastOut[1],
                          g_lastOut[2], em[12], em[13], em[14], g_lastOut[12], g_lastOut[13], g_lastOut[14]);
                }
            }
        } else {
            fullSince = 0;
        }
    }

    /* position of the sideways phone: read again from the .ini every 2 s with the app open */
    {
        static ULONGLONG nextIni;
        if (g_fullWanted && now >= nextIni) {
            land_load(0);
            nextIni = now + 2000;
        }
    }

    if (now >= nextStat) {
        if (nextStat)
            splog("phone: 10s -> rtv %ld (phone %ld) bound %ld copies %ld (app %ld, icon %ld) readbacks "
                  "%ld/%ld home %ld cell %ld score %.1f/%.1f focus %ld frames %ld submits %ld turns %ld "
                  "barriers %s ready %ld icon cut %ld/A %ld/grid changed %ld",
                  InterlockedExchange(&s_crtv, 0), InterlockedExchange(&s_phoneRtv, 0),
                  InterlockedExchange(&s_bind, 0), InterlockedExchange(&s_inj, 0), InterlockedExchange(&s_injFull, 0),
                  InterlockedExchange(&s_injHome, 0), InterlockedExchange(&s_rbDone, 0),
                  InterlockedExchange(&s_rbRec, 0), InterlockedExchange(&s_home, 0), g_nativeCell, g_lastScore,
                  g_lastSecond, g_focus, InterlockedExchange(&s_conv, 0), InterlockedExchange(&s_ecl, 0),
                  InterlockedExchange(&s_attach, 0),
                  g_gpLegacy < 0 ? "?" : (g_gpLegacy ? "old" : "new"), g_gpReady,
                  InterlockedExchange(&s_iconCut, 0), InterlockedExchange(&s_iconA, 0),
                  InterlockedExchange(&s_iconWatchCut, 0));
        nextStat = now + 10000;
    }
}
