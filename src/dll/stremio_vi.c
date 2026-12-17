/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * Stremio VI - StremioVI.dll, the part of the mod that runs inside the game.
 *
 * What it does:
 *   1. Reads (never writes) the game's list of UI apps, to know when the character's phone or
 *      the TV is in use.
 *   2. Puts a filter between the game and the controller: while Stremio is open the game sees a
 *      controller at rest, and the buttons that open Stremio do not reach the game.
 *   3. Starts StremioVIHost.exe (the app itself) and talks to it through shared memory.
 *   4. Draws the app on the phone's screen (phone.c), on the screen of the TV's game console
 *      (tv.c) and, while you walk around, over the videos the TV is playing (video.c).
 *
 * Everything happens in memory while the game is running; no game file is read or changed.
 * To turn it off: delete StremioVI.dll and the StremioVI folder, or set Enabled=0 in
 * StremioVI\StremioVI.ini.
 *
 * The whole DLL is one translation unit: this file includes the others.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#define SP_VERSION_STR "1.8.0"
#define SP_VERSION 1

/* name of the DLL, of its folder, of the app and of the .ini */
#define SP_NAME "StremioVI"
#define SP_NAMEW L"StremioVI"

/* ------------------------------------------------------------------ XInput */
typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger, bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
} SpPad;
typedef struct {
    DWORD dwPacketNumber;
    SpPad Gamepad;
} SpXState;
typedef DWORD(WINAPI *XGetState_t)(DWORD, SpXState *);

/* the phone's screen (phone.c / phone_input.c, included further down) */
static volatile LONG g_gpHooked;
static WORD gp_input(const SpXState *s, WORD raw, WORD pressed, ULONGLONG now, int *openReq);
static int gp_phone_ready(void);
static void gp_announce(void);
static void gp_pre_open(ULONGLONG now);
/* the TV's game console (tv.c) */
static WORD tv_input(SpXState *s, WORD raw, WORD pressed, ULONGLONG now, int *openReq);
static int tv_ctx_ok(ULONGLONG now);
static int tv_combo_ok(ULONGLONG now);
static int tv_t3d(LONG want, ULONGLONG now);
static int tv_drop_app(void);
static void tv_init(void);

#define B_UP 0x0001
#define B_DOWN 0x0002
#define B_LEFT 0x0004
#define B_RIGHT 0x0008
#define B_START 0x0010
#define B_BACK 0x0020
#define B_L3 0x0040
#define B_R3 0x0080
#define B_LB 0x0100
#define B_RB 0x0200
#define B_A 0x1000
#define B_B 0x2000
#define B_X 0x4000
#define B_Y 0x8000

/* --------------------------------------------- shared memory (int32) */
enum {
    SH_MAGIC = 0,
    SH_VERSION = 1,
    SH_GAMEPID = 2,
    SH_HOSTPID = 3,
    SH_APPOPEN = 4,    /* host writes 1 while the app is open */
    SH_HOSTREADY = 5,  /* host writes 1 when it is ready */
    SH_OPENSEQ = 6,    /* dll adds 1 to ask for "open the app" */
    SH_OPENMODE = 7,   /* 0 = phone, 1 = TV */
    SH_OPENPAD = 8,    /* index of the controller that asked */
    SH_PHONEOPEN = 9,  /* dll: the character's phone is up */
    SH_TVACTIVE = 10,  /* dll: the TV / its console is in use */
    SH_GAMEFOUND = 11, /* dll: the game was found in this process */
    SH_UIAPPOK = 12,   /* dll: the list of UI apps can be read */
    SH_DLLBEAT = 13,   /* dll: GetTickCount() */
    SH_HOSTBEAT = 14,  /* host: GetTickCount() */
    SH_HOOKCALLS = 15, /* dll: calls that went through the filter */
    SH_PADBUTTONS = 16,
    SH_HOOKS = 17,     /* dll: import entries swapped */
    SH_ACTIVECOUNT = 18,
    SH_ACTIVE0 = 19,   /* hashes of the active UI apps (32) */
    SH_WALK = 51,      /* host: 1 = Stremio keeps playing on the TV while the player walks */
    SH_WALKREQ = 52,   /* dll: +1 = RB + B while walking */
    SH_TVCONSOLE = 53, /* dll: 1 = the TV in use shows the console (not the channels) */
    SH_COUNT = 64
};
#define SH_MAGIC_VALUE 0x31485053 /* "SPH1" */

/* ------------------------------------------------------------------ globals */
static HMODULE g_self;
static wchar_t g_modsDir[MAX_PATH];
static wchar_t g_appDir[MAX_PATH];
static wchar_t g_iniPath[MAX_PATH];
static wchar_t g_logPath[MAX_PATH];
static volatile LONG *g_sh;
static CRITICAL_SECTION g_cs, g_logcs;
static BOOL g_logReady;

/* texts drawn by the mod: English, or Portuguese on a Windows in Portuguese ([General] Language) */
static int g_pt;
#define TX(en, pt) (g_pt ? (pt) : (en))

static WORD g_ctxMask = B_RB;              /* button that opens the app on the phone/TV */
static WORD g_globalMask = B_L3 | B_R3;    /* global shortcut */
static int g_ctxEnabled = 1;
static int g_logApps = 1;

static XGetState_t g_origGet, g_origGetEx;
static volatile LONG g_firstCall;
static ULONGLONG g_pendingOpenUntil;

/* walk mode (RB + B in Stremio on the console): the game gets the controller back and the mod presses
   B in the game to leave the console's screen; Stremio is still drawn on the TV */
static int g_walkMaxB = 3;
static int g_walkTvOn = 1;       /* [Console] TurnTVOn: X once the console has closed in walk mode */
static int g_walkTvDelay = 1000; /* [Console] TurnTVOnDelay: ms between the console closing and that X */
static int g_walkPrev, g_walkInj;
static ULONGLONG g_walkSince, g_walkInjUntil, g_walkInjNext;

/* -------------------------------------------------------------------- log */
static void w2u(const wchar_t *w, char *out, int n)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL))
        out[0] = 0;
}

static void log_v(const wchar_t *path, const char *fmt, va_list ap)
{
    char buf[1400];
    SYSTEMTIME st;
    int n, m;
    if (!g_logReady || !path || !path[0])
        return;
    GetLocalTime(&st);
    n = snprintf(buf, sizeof buf, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0)
        n = 0;
    m = vsnprintf(buf + n, sizeof buf - (size_t)n - 3, fmt, ap);
    if (m < 0)
        m = 0;
    n += m;
    if (n > (int)sizeof buf - 3)
        n = (int)sizeof buf - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    EnterCriticalSection(&g_logcs);
    {
        HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w;
            WriteFile(f, buf, (DWORD)n, &w, NULL);
            CloseHandle(f);
        }
    }
    LeaveCriticalSection(&g_logcs);
}

static void splog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(g_logPath, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------- helpers */
static BOOL rd(ULONG_PTR addr, void *out, SIZE_T n)
{
    SIZE_T got = 0;
    if (addr < 0x10000)
        return FALSE;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, out, n, &got) && got == n;
}

/* ------------------------------------------------- fingerprint of a function */
/* FNV-1a, 64 bits */
static uint64_t code_print(const BYTE *p, int n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    while (n-- > 0)
        h = (h ^ *p++) * 0x100000001b3ull;
    return h;
}

/* is the function at this address (its first n bytes) the one with this fingerprint? */
static BOOL code_is(ULONG_PTR addr, int n, uint64_t print)
{
    BYTE b[64];
    return n > 0 && n <= (int)sizeof b && rd(addr, b, (SIZE_T)n) && code_print(b, n) == print;
}

static DWORD joaat(const char *s)
{
    DWORD h = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c + 32);
        h += c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

static void ini_str(const wchar_t *sec, const wchar_t *key, const wchar_t *def, wchar_t *out, DWORD n)
{
    wchar_t *c;
    GetPrivateProfileStringW(sec, key, def, out, n, g_iniPath);
    c = wcschr(out, L';');
    if (c)
        *c = 0;
    /* trim */
    {
        size_t len = wcslen(out);
        while (len && (out[len - 1] == L' ' || out[len - 1] == L'\t'))
            out[--len] = 0;
        c = out;
        while (*c == L' ' || *c == L'\t')
            c++;
        if (c != out)
            memmove(out, c, (wcslen(c) + 1) * sizeof(wchar_t));
    }
}

static int ini_int(const wchar_t *sec, const wchar_t *key, int def)
{
    wchar_t b[64];
    ini_str(sec, key, L"", b, 64);
    if (!b[0])
        return def;
    if (!_wcsicmp(b, L"yes") || !_wcsicmp(b, L"true") || !_wcsicmp(b, L"on"))
        return 1;
    if (!_wcsicmp(b, L"no") || !_wcsicmp(b, L"false") || !_wcsicmp(b, L"off"))
        return 0;
    return _wtoi(b);
}

static WORD button_by_name(const wchar_t *t)
{
    static const struct {
        const wchar_t *n;
        WORD b;
    } k[] = {{L"A", B_A},         {L"B", B_B},        {L"X", B_X},       {L"Y", B_Y},       {L"LB", B_LB},
             {L"RB", B_RB},       {L"L3", B_L3},      {L"R3", B_R3},     {L"LS", B_L3},     {L"RS", B_R3},
             {L"START", B_START}, {L"MENU", B_START}, {L"VIEW", B_BACK}, {L"BACK", B_BACK}, {L"SELECT", B_BACK},
             {L"UP", B_UP},       {L"DOWN", B_DOWN},  {L"LEFT", B_LEFT}, {L"RIGHT", B_RIGHT}, {NULL, 0}};
    int i;
    for (i = 0; k[i].n; i++)
        if (!_wcsicmp(k[i].n, t))
            return k[i].b;
    return 0;
}

static WORD parse_buttons(const wchar_t *s)
{
    WORD m = 0;
    wchar_t tok[32];
    int n = 0;
    for (;; s++) {
        wchar_t c = *s;
        if (c == L'+' || c == L',' || c == 0) {
            tok[n] = 0;
            if (n)
                m |= button_by_name(tok);
            n = 0;
            if (!c)
                break;
        } else if (c != L' ' && c != L'\t' && n < 31) {
            tok[n++] = c;
        }
    }
    return m;
}

/* --------------------------------------------------------- names of UI apps */
enum { KIND_NONE = 0, KIND_PHONE = 1, KIND_TV = 2 };

static const char *k_phoneNames[] = {
    "phone", "cellphone", "smartphone", "mobile", "mobilephone", "mobile_phone", "cell_phone", "phone_main",
    "phone_home", "phone_homescreen", "phone_app", "phone_apps", "phone_ui", "phoneui", "phone_os", "phone_menu",
    "phone_launcher", "homescreen", "home_screen", NULL};
/* "laptop" (0x4be46800) is active while the player uses the TV (channels and console) and
   "arcade_game" (0x232632eb) is the app of the console's games; the hashes match these names */
static const char *k_tvNames[] = {
    "laptop", "arcade_game",
    "tv", "television", "tv_screen", "tvscreen", "tv_console", "console", "games_console", "game_console",
    "gameconsole", "gaming_console", "videogame", "video_game", "videogames", "arcade", "arcade_machine",
    "minigame", "minigames", "watch_tv", "tv_show", "tvshow", "tv_channels", "tv_menu", "media_player",
    "mediaplayer", NULL};
typedef struct {
    DWORD hash;
    const char *name;
    int kind;
} NameEntry;
static NameEntry g_names[64];
static int g_nnames;

static DWORD g_phoneCfg[32], g_tvCfg[32];
static int g_nPhoneCfg, g_nTvCfg;
static int g_phoneAuto = 1, g_tvAuto = 1;

static void add_names(const char **list, int kind)
{
    int i;
    for (i = 0; list[i] && g_nnames < (int)(sizeof g_names / sizeof g_names[0]); i++) {
        g_names[g_nnames].hash = joaat(list[i]);
        g_names[g_nnames].name = list[i];
        g_names[g_nnames].kind = kind;
        g_nnames++;
    }
}

static const NameEntry *name_of(DWORD h)
{
    int i;
    for (i = 0; i < g_nnames; i++)
        if (g_names[i].hash == h)
            return &g_names[i];
    return NULL;
}

/* "auto" | "none" | a list: 0x1234abcd, phone, ... */
static void parse_app_list(const wchar_t *s, DWORD *out, int *n, int *autoFlag)
{
    wchar_t tok[64];
    int k = 0;
    *n = 0;
    *autoFlag = 0;
    if (!s[0] || !_wcsicmp(s, L"auto")) {
        *autoFlag = 1;
        return;
    }
    if (!_wcsicmp(s, L"none") || !_wcsicmp(s, L"0"))
        return;
    for (;; s++) {
        wchar_t c = *s;
        if (c == L',' || c == L' ' || c == 0) {
            tok[k] = 0;
            if (k && *n < 32) {
                if (!_wcsicmp(tok, L"auto")) {
                    *autoFlag = 1;
                } else if (tok[0] == L'0' && (tok[1] == L'x' || tok[1] == L'X')) {
                    out[(*n)++] = (DWORD)wcstoul(tok + 2, NULL, 16);
                } else {
                    char a[64];
                    w2u(tok, a, 64);
                    out[(*n)++] = joaat(a);
                }
            }
            k = 0;
            if (!c)
                break;
        } else if (k < 63) {
            tok[k++] = c;
        }
    }
}

/* -------------------------------------------------------- controller filter */
typedef struct {
    WORD prev;
    WORD swallow;
    WORD pend;
    ULONGLONG pendSince;
    WORD synth;
    ULONGLONG synthUntil;
} PadState;
static PadState g_pad[4];
static volatile LONG g_padBlocked; /* app open: the game sees nothing of the controller */

static BOOL host_alive(void)
{
    DWORD beat;
    if (!g_sh || !g_sh[SH_HOSTREADY])
        return FALSE;
    beat = (DWORD)g_sh[SH_HOSTBEAT];
    return (DWORD)(GetTickCount() - beat) < 2500;
}

static void request_open(int mode, DWORD pad, ULONGLONG now)
{
    g_sh[SH_OPENMODE] = mode;
    g_sh[SH_OPENPAD] = (LONG)pad;
    InterlockedIncrement(&g_sh[SH_OPENSEQ]);
    g_pendingOpenUntil = now + 3000; /* the game does not see the controller until the app takes over */
}

static int popcount16(WORD v)
{
    int c = 0;
    while (v) {
        v &= (WORD)(v - 1);
        c++;
    }
    return c;
}

/*
 * Walk mode. At the start the mod presses B in the game (a 120 ms tap, then it waits for the
 * reaction) while the TV/console is still in use, at most [Console] MaxBPresses times. When the
 * console closes, the game turns the TV off: with [Console] TurnTVOn=1 the character stands still
 * next to it for [Console] TurnTVOnDelay ms and the mod presses X once, so the TV turns on again
 * and shows its channels, where Stremio is being drawn. Returns the button the game must see now;
 * *hold = 1: the game sees only that button (controller at rest); *hold = 2: the wait is over.
 * Called from inside the filter (g_cs held).
 */
static WORD walk_inject(int walk, ULONGLONG now, int *hold)
{
    static int out; /* the player has left the TV: no more automatic B (they may go back to it) */
    static int xState; /* 0 waiting for the console to close, 1 waiting to press X, 2 X pressed, 3 done */
    static ULONGLONG exitAt, xUntil;
    *hold = 0;
    if (walk != g_walkPrev) {
        g_walkPrev = walk;
        g_walkInj = 0;
        g_walkInjUntil = 0;
        g_walkSince = now;
        g_walkInjNext = now + 250;
        out = 0;
        xState = 0;
        exitAt = xUntil = 0;
        splog(walk ? "walk mode: on; Stremio stays on the TV and the game gets the controller back"
                   : "walk mode: off");
    }
    if (!walk)
        return 0;
    if (g_walkInjUntil) {
        if (now < g_walkInjUntil)
            return B_B;
        g_walkInjUntil = 0;
    }
    /* X to turn the TV back on: only after a B of ours closed the console */
    if (g_walkTvOn && g_walkInj > 0 && xState < 3) {
        if (xState == 0 && !g_sh[SH_TVACTIVE]) {
            xState = 1;
            exitAt = now;
        }
        if (xState == 1) {
            if (g_sh[SH_TVACTIVE] || now - exitAt > (ULONGLONG)g_walkTvDelay + 3000) {
                xState = 3; /* the player went back to the TV first */
            } else if (now - exitAt >= (ULONGLONG)g_walkTvDelay) {
                xState = 2;
                xUntil = now + 120;
                splog("walk mode: the console closed (the game turns the TV off); pressing X to turn the TV on again "
                      "(%llu ms later)",
                      (unsigned long long)(now - exitAt));
                *hold = 1;
                return B_X;
            } else {
                *hold = 1; /* the character stands still next to the TV until the X */
                return 0;
            }
        }
        if (xState == 2) {
            if (now < xUntil) {
                *hold = 1;
                return B_X;
            }
            xState = 3;
            *hold = 2;
        }
    }
    if (!g_sh[SH_TVACTIVE] || now - g_walkSince > 6000)
        out = 1;
    if (!out && g_walkInj < g_walkMaxB && g_sh[SH_TVACTIVE] && now >= g_walkInjNext) {
        g_walkInj++;
        g_walkInjUntil = now + 120;
        g_walkInjNext = now + 120 + 900;
        splog("walk mode: pressing B in the game to leave the console's screen (%d of at most %d)", g_walkInj,
              g_walkMaxB);
        return B_B;
    }
    return 0;
}

static void filter_state(DWORD idx, SpXState *s)
{
    ULONGLONG now;
    PadState *p;
    WORD raw, pressed, out, walkInj = 0;
    BOOL alive;
    int walk, hold;

    if (!g_sh || idx > 3 || !s)
        return;
    if (InterlockedCompareExchange(&g_firstCall, 1, 0) == 0)
        splog("the controller filter got its first call (pad %lu)", idx);
    InterlockedIncrement(&g_sh[SH_HOOKCALLS]);

    EnterCriticalSection(&g_cs);
    now = GetTickCount64();
    p = &g_pad[idx];
    raw = s->Gamepad.wButtons;
    if (idx == 0)
        g_sh[SH_PADBUTTONS] = raw;
    alive = host_alive();
    walk = alive && g_sh[SH_APPOPEN] && g_sh[SH_WALK];

    if (alive && !walk && (g_sh[SH_APPOPEN] || (g_pendingOpenUntil && now < g_pendingOpenUntil))) {
        /* app open: the game sees a controller at rest; whatever is being held stays hidden after the
           app closes, until it is released */
        p->swallow = raw;
        p->pend = 0;
        p->synth = 0;
        p->prev = raw;
        if (g_sh[SH_APPOPEN])
            g_pendingOpenUntil = 0; /* the host has taken over */
        memset(&s->Gamepad, 0, sizeof s->Gamepad);
        g_padBlocked = 1;
        walk_inject(0, now, &hold);
        LeaveCriticalSection(&g_cs);
        return;
    }
    g_padBlocked = 0;
    if (walk)
        g_pendingOpenUntil = 0;

    p->swallow &= raw;
    pressed = (WORD)(raw & ~p->prev);

    /* walk mode: RB + B again -> the app decides (TV in use: control Stremio again; away: close it) */
    if (walk && (raw & B_RB) && (pressed & B_B)) {
        p->swallow |= (WORD)(B_B | B_RB);
        InterlockedIncrement(&g_sh[SH_WALKREQ]);
        splog("walk mode: RB + B (%s)", g_sh[SH_TVACTIVE] ? "TV in use: back to controlling Stremio"
                                                             : "away from the TV: closes Stremio");
    }
    walkInj = walk_inject(walk, now, &hold);
    if (hold == 1) {
        /* walk mode: the mod is turning the TV back on (X); the character stands still next to it */
        memset(&s->Gamepad, 0, sizeof s->Gamepad);
        s->Gamepad.wButtons = walkInj;
        p->swallow |= raw;
        p->pend = 0;
        p->synth = 0;
        p->prev = raw;
        LeaveCriticalSection(&g_cs);
        return;
    }
    if (hold == 2)
        p->swallow |= raw; /* what was held during the wait reaches the game only after it is released */

    if (alive) {
        /* Stremio's icon on the phone's home screen (arrows + A, like the other apps) */
        if (gp_phone_ready()) {
            int openReq = 0;
            WORD sw = gp_input(s, raw, pressed, now, &openReq);
            p->swallow |= sw;
            if (openReq) {
                request_open(0, idx, now);
                gp_pre_open(now); /* Stremio's opening screen right away, without waiting for the app */
                splog("asked to open Stremio from the icon on the phone");
                LeaveCriticalSection(&g_cs);
                s->Gamepad.wButtons = (WORD)(raw & ~p->swallow);
                p->prev = raw;
                return;
            }
        }
        /* the "Stremio" tile on the TV's console (arrows up to it + A, like the console's games); in walk
           mode Stremio is already on the TV and the player needs the stick to walk */
        if (g_sh[SH_TVACTIVE] && !g_sh[SH_PHONEOPEN] && !walk) {
            int openReq = 0;
            WORD sw = tv_input(s, raw, pressed, now, &openReq);
            p->swallow |= sw;
            if (openReq) {
                request_open(1, idx, now);
                splog("asked to open Stremio from the tile on the TV's console");
                LeaveCriticalSection(&g_cs);
                s->Gamepad.wButtons = (WORD)(raw & ~p->swallow);
                p->prev = raw;
                return;
            }
        }
        /* context button: on the phone only when the icon is not available; on the TV only on the channels
           and with [Console] ButtonOnTV=1 (on the console RB switches tabs) */
        if (g_ctxEnabled && g_ctxMask &&
            ((g_sh[SH_PHONEOPEN] && !gp_phone_ready()) || (g_sh[SH_TVACTIVE] && tv_ctx_ok(now))) &&
            (pressed & g_ctxMask) && (raw & g_ctxMask) == g_ctxMask) {
            int mode = g_sh[SH_PHONEOPEN] ? 0 : 1;
            request_open(mode, idx, now);
            p->swallow |= g_ctxMask;
            splog("asked to open Stremio (%s) with the context button", mode ? "TV" : "phone");
        }
        /* global shortcut (e.g. L3+R3): ONLY with the phone up (opens on the phone) or with the TV's
           console showing its games (opens on the TV). Anywhere else the buttons go straight to the
           game, with no delay, because the game uses L3 + R3 itself */
        if (g_globalMask) {
            WORD gm = g_globalMask;
            int gmode = g_sh[SH_PHONEOPEN] ? 0 : (g_sh[SH_TVACTIVE] && tv_combo_ok(now) ? 1 : -1);
            if (gmode >= 0 && (raw & gm) == gm && (pressed & gm)) {
                p->swallow |= gm;
                p->pend = 0;
                request_open(gmode, idx, now);
                splog("asked to open Stremio (%s) with the global shortcut", gmode ? "TV" : "phone");
            } else if (gmode >= 0 && (pressed & gm) && popcount16(gm) == 2 && !p->pend) {
                /* holds back the first button for up to 150 ms, waiting for the second one */
                p->pend = (WORD)(pressed & gm);
                p->pendSince = now;
            } else if (gmode < 0 && (raw & gm) == gm && (pressed & gm)) {
                static int passed;
                if (passed < 3) {
                    passed++;
                    splog("global shortcut away from the phone and the console: the buttons went to the game");
                }
            }
        }
    }
    if (p->pend) {
        if (!(raw & p->pend)) {
            /* released early: gives the game a short tap */
            if (now - p->pendSince < 150) {
                p->synth |= p->pend;
                p->synthUntil = now + 80;
            }
            p->pend = 0;
        } else if (now - p->pendSince >= 150) {
            p->pend = 0;
        }
    }
    out = (WORD)(raw & ~(p->swallow | p->pend));
    if (p->synth) {
        if (now < p->synthUntil)
            out |= p->synth;
        else
            p->synth = 0;
    }
    out |= walkInj;
    s->Gamepad.wButtons = out;
    p->prev = raw;
    LeaveCriticalSection(&g_cs);
}

/* ------------------------------------------------ controller read through SDL3 */
/*
 * The game may get its controller from SDL3 (SDL_GetGamepadButton / SDL_GetGamepadAxis) instead
 * of XInput. Each function exported by SDL3.dll is just a jump through a table of pointers (SDL's
 * "dynapi"): the mod swaps 3 pointers of that table, in memory only. The filter decides what the
 * game sees from the same data the game reads, at the same moment.
 */
typedef unsigned char (*SdlBtn_t)(void *gp, int button);
typedef short (*SdlAxis_t)(void *gp, int axis);
typedef void (*SdlUpd_t)(void);
static SdlBtn_t o_sdlBtn;
static SdlAxis_t o_sdlAxis;
static SdlUpd_t o_sdlUpd;
static volatile LONG g_sdlGen;   /* SDL_UpdateGamepads was called */
static volatile LONG64 g_sdlLast; /* last time the game read through SDL (ms) */
typedef struct {
    void *gp; /* SDL_Gamepad* of the game */
    DWORD idx; /* number of the same controller in XInput (state of the filter) */
    LONG gen;
    DWORD pkt;
    ULONGLONG at, used;
    SpXState in, out;
} SdlPad;
static SdlPad g_sdlPad[4];
static SRWLOCK g_sdlLock = SRWLOCK_INIT;
/* SDL_GamepadButton: SOUTH(A) EAST(B) WEST(X) NORTH(Y) BACK GUIDE START L3 R3 LB RB up down left right */
static const WORD k_sdlBit[15] = {B_A, B_B, B_X, B_Y, B_BACK, 0, B_START, B_L3, B_R3, B_LB, B_RB,
                                  B_UP, B_DOWN, B_LEFT, B_RIGHT};

static SHORT neg16(int v)
{
    v = -v;
    return (SHORT)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static BYTE trig8(int v)
{
    return (BYTE)(v <= 0 ? 0 : (v >= 32767 ? 255 : v * 255 / 32767));
}

/* the XInput controller that matches this SDL one (the first one connected and not taken) */
static DWORD sdl_pick_idx(const SdlPad *self)
{
    DWORD i;
    int j;
    if (g_origGet)
        for (i = 0; i < 4; i++) {
            SpXState t;
            int used = 0;
            if (g_origGet(i, &t) != ERROR_SUCCESS)
                continue;
            for (j = 0; j < 4; j++)
                if (&g_sdlPad[j] != self && g_sdlPad[j].gp && g_sdlPad[j].idx == i)
                    used = 1;
            if (!used)
                return i;
        }
    return (DWORD)(self - g_sdlPad);
}

/* the controller as the game reads it now (in) and as the game must see it (out) */
static int sdl_read(void *gp, SpXState *in, SpXState *out)
{
    ULONGLONG now = GetTickCount64();
    LONG gen = g_sdlGen;
    SdlPad *p = NULL;
    int i;
    if (!o_sdlBtn || !o_sdlAxis || !g_sh)
        return 0;
    AcquireSRWLockExclusive(&g_sdlLock);
    for (i = 0; i < 4 && !p; i++)
        if (g_sdlPad[i].gp == gp)
            p = &g_sdlPad[i];
    for (i = 0; i < 4 && !p; i++) /* a free slot, or one unused for 5 s (controller turned off) */
        if (!g_sdlPad[i].gp || now - g_sdlPad[i].used > 5000) {
            p = &g_sdlPad[i];
            memset(p, 0, sizeof *p);
            p->gp = gp;
            p->gen = gen - 1;
            p->idx = sdl_pick_idx(p);
            splog("controller: the game reads it through SDL3 (%p = XInput controller %lu)", gp,
                  (unsigned long)p->idx);
        }
    if (!p) {
        ReleaseSRWLockExclusive(&g_sdlLock);
        return 0;
    }
    p->used = now;
    if (p->gen != gen || now - p->at >= 8) {
        SpXState xs;
        WORD b = 0;
        int k;
        memset(&xs, 0, sizeof xs);
        for (k = 0; k < 15; k++)
            if (k_sdlBit[k] && o_sdlBtn(gp, k))
                b |= k_sdlBit[k];
        xs.Gamepad.wButtons = b;
        xs.Gamepad.sThumbLX = o_sdlAxis(gp, 0);
        xs.Gamepad.sThumbLY = neg16(o_sdlAxis(gp, 1)); /* in SDL the Y axis grows downwards */
        xs.Gamepad.sThumbRX = o_sdlAxis(gp, 2);
        xs.Gamepad.sThumbRY = neg16(o_sdlAxis(gp, 3));
        xs.Gamepad.bLeftTrigger = trig8(o_sdlAxis(gp, 4));
        xs.Gamepad.bRightTrigger = trig8(o_sdlAxis(gp, 5));
        xs.dwPacketNumber = ++p->pkt;
        p->in = xs;
        filter_state(p->idx, &xs);
        p->out = xs;
        p->gen = gen;
        p->at = now;
        g_sdlLast = (LONG64)now;
    }
    *in = p->in;
    *out = p->out;
    ReleaseSRWLockExclusive(&g_sdlLock);
    return 1;
}

static unsigned char hk_sdlBtn(void *gp, int button)
{
    unsigned char v = o_sdlBtn(gp, button);
    SpXState in, out;
    if (!gp || button < 0 || !sdl_read(gp, &in, &out))
        return v;
    if (g_padBlocked)
        return 0;
    if (button < 15 && k_sdlBit[button])
        return (out.Gamepad.wButtons & k_sdlBit[button]) ? 1 : 0;
    return v;
}

static short hk_sdlAxis(void *gp, int axis)
{
    short v = o_sdlAxis(gp, axis);
    SpXState in, out;
    if (!gp || axis < 0 || axis > 5 || !sdl_read(gp, &in, &out))
        return v;
    if (g_padBlocked)
        return 0;
    switch (axis) {
    case 0:
        return out.Gamepad.sThumbLX == in.Gamepad.sThumbLX ? v : out.Gamepad.sThumbLX;
    case 1:
        return out.Gamepad.sThumbLY == in.Gamepad.sThumbLY ? v : neg16(out.Gamepad.sThumbLY);
    case 2:
        return out.Gamepad.sThumbRX == in.Gamepad.sThumbRX ? v : out.Gamepad.sThumbRX;
    case 3:
        return out.Gamepad.sThumbRY == in.Gamepad.sThumbRY ? v : neg16(out.Gamepad.sThumbRY);
    case 4:
        return out.Gamepad.bLeftTrigger == in.Gamepad.bLeftTrigger ? v
                                                                   : (short)(out.Gamepad.bLeftTrigger * 32767 / 255);
    default:
        return out.Gamepad.bRightTrigger == in.Gamepad.bRightTrigger
                   ? v
                   : (short)(out.Gamepad.bRightTrigger * 32767 / 255);
    }
}

static void hk_sdlUpd(void)
{
    o_sdlUpd();
    InterlockedIncrement(&g_sdlGen);
}

/* address of the pointer in SDL's table used by the exported function ("jmp [rip+x]") */
static void **sdl_slot(BYTE *base, SIZE_T size, const char *name)
{
    BYTE *f = (BYTE *)(void *)GetProcAddress((HMODULE)base, name), *slot;
    if (!f || f < base || f + 8 > base + size)
        return NULL;
    if (f[0] == 0x48 && f[1] == 0xFF && f[2] == 0x25)
        slot = f + 7 + *(INT32 *)(f + 3);
    else if (f[0] == 0xFF && f[1] == 0x25)
        slot = f + 6 + *(INT32 *)(f + 2);
    else
        return NULL;
    if (slot < base || slot + sizeof(void *) > base + size)
        return NULL;
    return (void **)slot;
}

/* puts the filter in the pointer (again, if SDL resets the table) */
static void sdl_put(void **slot, void *hook, void **orig, const char *name)
{
    void *cur = *slot;
    DWORD old;
    if (!cur || cur == hook)
        return;
    *orig = cur; /* the original is ready before the pointer is swapped */
    MemoryBarrier();
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old))
        return;
    if (InterlockedCompareExchangePointer(slot, hook, cur) == cur)
        splog("controller: %s of SDL3 goes through the mod's filter (original %p)", name, cur);
    VirtualProtect(slot, sizeof(void *), old, &old);
}

static void sdl_ensure(void)
{
    static void **sBtn, **sAxis, **sUpd;
    static int state; /* 0 = looking for SDL3, 1 = ready, -1 = SDL3 is not what we expected */
    if (state < 0)
        return;
    if (!state) {
        HMODULE m = GetModuleHandleW(L"SDL3.dll");
        IMAGE_DOS_HEADER *dos;
        IMAGE_NT_HEADERS64 *nt;
        SIZE_T size;
        if (!m)
            return;
        dos = (IMAGE_DOS_HEADER *)m;
        nt = (IMAGE_NT_HEADERS64 *)((BYTE *)m + dos->e_lfanew);
        size = nt->OptionalHeader.SizeOfImage;
        sBtn = sdl_slot((BYTE *)m, size, "SDL_GetGamepadButton");
        sAxis = sdl_slot((BYTE *)m, size, "SDL_GetGamepadAxis");
        sUpd = sdl_slot((BYTE *)m, size, "SDL_UpdateGamepads");
        if (!sBtn || !sAxis) {
            state = -1;
            splog("controller: SDL3.dll is not what we expected; the filter stays on XInput only");
            return;
        }
        state = 1;
        splog("controller: SDL3.dll found at %p (the game's controller goes through it)", (void *)m);
    }
    sdl_put(sBtn, (void *)hk_sdlBtn, (void **)&o_sdlBtn, "SDL_GetGamepadButton");
    sdl_put(sAxis, (void *)hk_sdlAxis, (void **)&o_sdlAxis, "SDL_GetGamepadAxis");
    if (sUpd)
        sdl_put(sUpd, (void *)hk_sdlUpd, (void **)&o_sdlUpd, "SDL_UpdateGamepads");
}

/* the game is reading the controller through SDL now: SDL drives the filter */
static int sdl_driving(void)
{
    LONG64 t = g_sdlLast;
    return t && (LONG64)GetTickCount64() - t < 300;
}

/* XInput read by others while SDL drives: just applies what the filter has already decided */
static void filter_passive(DWORD idx, SpXState *s)
{
    if (!g_sh || idx > 3 || !s)
        return;
    EnterCriticalSection(&g_cs);
    if (g_padBlocked)
        memset(&s->Gamepad, 0, sizeof s->Gamepad);
    else
        s->Gamepad.wButtons &= (WORD) ~(g_pad[idx].swallow | g_pad[idx].pend);
    LeaveCriticalSection(&g_cs);
}

static DWORD WINAPI hk_get(DWORD idx, SpXState *s)
{
    DWORD r;
    if (!g_origGet)
        return ERROR_DEVICE_NOT_CONNECTED;
    r = g_origGet(idx, s);
    if (r == ERROR_SUCCESS) {
        if (sdl_driving())
            filter_passive(idx, s);
        else
            filter_state(idx, s);
    }
    return r;
}

static DWORD WINAPI hk_getEx(DWORD idx, SpXState *s)
{
    DWORD r;
    if (!g_origGetEx)
        return hk_get(idx, s);
    r = g_origGetEx(idx, s);
    if (r == ERROR_SUCCESS) {
        if (sdl_driving())
            filter_passive(idx, s);
        else
            filter_state(idx, s);
    }
    return r;
}

/* ---------------------------------------------------------- swaps in the import table */
static int hook_module(HMODULE mod)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS64 *nt;
    IMAGE_DATA_DIRECTORY dir;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    int hooked = 0;

    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return 0;
    dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size)
        return 0;

    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); imp->Name; imp++) {
        const char *dll = (const char *)(base + imp->Name);
        IMAGE_THUNK_DATA64 *oft, *ft;
        int i;
        if (_strnicmp(dll, "xinput", 6) != 0)
            continue;
        oft = imp->OriginalFirstThunk ? (IMAGE_THUNK_DATA64 *)(base + imp->OriginalFirstThunk) : NULL;
        ft = (IMAGE_THUNK_DATA64 *)(base + imp->FirstThunk);
        for (i = 0; ft[i].u1.Function; i++) {
            int which = 0; /* 1 = XInputGetState, 2 = XInputGetStateEx (ordinal 100) */
            void **slot = (void **)&ft[i].u1.Function;
            void *cur = *slot;
            DWORD old;
            if (oft) {
                ULONGLONG o = oft[i].u1.Ordinal;
                if (IMAGE_SNAP_BY_ORDINAL64(o)) {
                    if (IMAGE_ORDINAL64(o) == 100)
                        which = 2;
                } else {
                    IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + (ULONG_PTR)oft[i].u1.AddressOfData);
                    if (!strcmp((const char *)ibn->Name, "XInputGetState"))
                        which = 1;
                }
            } else if (cur && (cur == (void *)g_origGet)) {
                which = 1;
            }
            if (!which || cur == (void *)hk_get || cur == (void *)hk_getEx)
                continue;
            if (which == 1 && !g_origGet)
                g_origGet = (XGetState_t)cur;
            if (which == 2 && !g_origGetEx)
                g_origGetEx = (XGetState_t)cur;
            if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) {
                InterlockedExchangePointer(slot, which == 1 ? (void *)hk_get : (void *)hk_getEx);
                VirtualProtect(slot, sizeof(void *), old, &old);
                hooked++;
            }
        }
    }
    return hooked;
}

static ULONG_PTR g_hookedMods[96];
static int g_nHookedMods;
static wchar_t g_winDir[MAX_PATH];

static void scan_and_hook_modules(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    MODULEENTRY32W me;
    BOOL ok;
    size_t wl = wcslen(g_winDir);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    me.dwSize = sizeof me;
    for (ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
        ULONG_PTR b = (ULONG_PTR)me.modBaseAddr;
        int i, seen = 0, n;
        if ((HMODULE)me.hModule == g_self)
            continue;
        if (wl && !_wcsnicmp(me.szExePath, g_winDir, wl))
            continue; /* Windows' own DLLs are left alone */
        for (i = 0; i < g_nHookedMods; i++)
            if (g_hookedMods[i] == b)
                seen = 1;
        if (seen)
            continue;
        if (g_nHookedMods < (int)(sizeof g_hookedMods / sizeof g_hookedMods[0]))
            g_hookedMods[g_nHookedMods++] = b;
        n = hook_module(me.hModule);
        if (n > 0) {
            char nm[300];
            w2u(me.szModule, nm, sizeof nm);
            InterlockedExchangeAdd(&g_sh[SH_HOOKS], n);
            splog("controller filter installed in %s (%d entries)", nm, n);
        }
    }
    CloseHandle(snap);
}

/* --------------------------------------------- reading the game's list of UI apps */
#define GAME_SIZE 0x0b06d000u
#define RVA_GET_UIAPP_MGR 0x004c2ef0u
#define RVA_STATE_FASTPATH 0x04df8430u

static ULONG_PTR g_game;
static ULONG_PTR g_mgrGlobal;
static ULONG_PTR g_fastFn;
static int g_uiappReady;

static BOOL check_game_image(ULONG_PTR base)
{
    BYTE code[8];
    LONG disp;
    if (!rd(base + RVA_GET_UIAPP_MGR, code, 8) || code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x05 ||
        code[7] != 0xC3) {
        splog("phone/TV detection is off: the code of the UI app manager does not match (another version of the game?)");
        return FALSE;
    }
    memcpy(&disp, code + 3, 4);
    g_mgrGlobal = base + RVA_GET_UIAPP_MGR + 7 + (LONG_PTR)disp;
    if (!rd(base + RVA_STATE_FASTPATH, code, 5) || code[0] != 0x48 || code[1] != 0x8D || code[2] != 0x41 ||
        code[3] != 0x18 || code[4] != 0xC3) {
        splog("phone/TV detection is off: the code of the UI app state does not match");
        return FALSE;
    }
    g_fastFn = base + RVA_STATE_FASTPATH;
    splog("list of UI apps: global pointer at RVA 0x%llx", (unsigned long long)(g_mgrGlobal - base));
    return TRUE;
}

static BOOL find_game(void)
{
    HANDLE snap;
    MODULEENTRY32W me;
    BOOL ok;
    ULONG_PTR found = 0;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        me.dwSize = sizeof me;
        for (ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
            if (me.modBaseSize == GAME_SIZE) {
                found = (ULONG_PTR)me.modBaseAddr;
                splog("game image at %p", (void *)found);
                break;
            }
        }
        CloseHandle(snap);
    }
    if (!found) {
        /* mapped by hand? look for a PE image with the size of the game */
        ULONG_PTR a = 0x10000;
        MEMORY_BASIC_INFORMATION mbi;
        while (a < 0x7FFFFFFF0000ull && VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) {
            if (mbi.State == MEM_COMMIT && mbi.BaseAddress == mbi.AllocationBase && mbi.RegionSize >= 0x1000 &&
                !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                BYTE hdr[0x400];
                if (rd((ULONG_PTR)mbi.BaseAddress, hdr, sizeof hdr) && hdr[0] == 'M' && hdr[1] == 'Z') {
                    LONG lfa;
                    memcpy(&lfa, hdr + 0x3c, 4);
                    if (lfa > 0 && lfa < 0x300) {
                        IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(hdr + lfa);
                        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage == GAME_SIZE) {
                            found = (ULONG_PTR)mbi.BaseAddress;
                            splog("game image (mapped) at %p", (void *)found);
                            break;
                        }
                    }
                }
            }
            a = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
        }
    }
    if (!found)
        return FALSE;
    g_game = found;
    g_sh[SH_GAMEFOUND] = 1;
    g_uiappReady = check_game_image(found);
    g_sh[SH_UIAPPOK] = g_uiappReady;
    return TRUE;
}

typedef struct {
    DWORD hash;
    int state;
    int present;
    int seenInactive;
    ULONGLONG activeSince;
} AppTrack;
#define MAX_TRACK 768
static AppTrack g_track[MAX_TRACK];
static int g_ntrack;
static int g_dumped;
static int g_lastPhone = -1, g_lastTv = -1, g_lastRegOk = -1;

static AppTrack *track_of(DWORD h)
{
    int i;
    for (i = 0; i < g_ntrack; i++)
        if (g_track[i].hash == h)
            return &g_track[i];
    if (g_ntrack >= MAX_TRACK)
        return NULL;
    g_track[g_ntrack].hash = h;
    g_track[g_ntrack].state = -9;
    g_track[g_ntrack].present = 0;
    g_track[g_ntrack].seenInactive = 0;
    g_track[g_ntrack].activeSince = 0;
    return &g_track[g_ntrack++];
}

static int kind_of(DWORD h)
{
    int i;
    const NameEntry *ne;
    for (i = 0; i < g_nPhoneCfg; i++)
        if (g_phoneCfg[i] == h)
            return KIND_PHONE | 0x10;
    for (i = 0; i < g_nTvCfg; i++)
        if (g_tvCfg[i] == h)
            return KIND_TV | 0x10;
    ne = name_of(h);
    if (ne) {
        if (ne->kind == KIND_PHONE && g_phoneAuto)
            return KIND_PHONE;
        if (ne->kind == KIND_TV && g_tvAuto)
            return KIND_TV;
    }
    return KIND_NONE;
}

static const char *label_of(DWORD h)
{
    const NameEntry *ne = name_of(h);
    return ne ? ne->name : "?";
}

static void poll_uiapps(ULONGLONG now)
{
    static BYTE entries[16 * 1024];
    ULONG_PTR mgr = 0, arr = 0;
    WORD cnt = 0;
    int i, ok, phone = 0, tv = 0, nact = 0;
    DWORD phoneHash = 0, tvHash = 0;

    ok = rd(g_mgrGlobal, &mgr, 8) && mgr && rd(mgr + 0x20, &arr, 8) && rd(mgr + 0x28, &cnt, 2);
    if (ok && cnt > 1024)
        ok = 0;
    if (ok && cnt && !rd(arr, entries, (SIZE_T)cnt * 16))
        ok = 0;
    if (ok != g_lastRegOk) {
        splog(ok ? "list of UI apps is readable (%u apps)" : "list of UI apps not available yet", (unsigned)cnt);
        g_lastRegOk = ok;
    }
    g_sh[SH_UIAPPOK] = ok;
    if (!ok)
        return;

    for (i = 0; i < g_ntrack; i++)
        g_track[i].present = 0;

    for (i = 0; i < cnt; i++) {
        DWORD h;
        ULONG_PTR app;
        int st = -1;
        AppTrack *t;
        memcpy(&h, entries + i * 16, 4);
        memcpy(&app, entries + i * 16 + 8, 8);
        if (app) {
            BYTE obj[0x40];
            if (rd(app, obj, sizeof obj)) {
                ULONG_PTR vt, fn = 0;
                memcpy(&vt, obj, 8);
                if (vt && rd(vt + 0x28, &fn, 8) && fn == g_fastFn)
                    st = obj[0x3a];
                else
                    st = -2;
            }
        }
        t = track_of(h);
        if (!t)
            continue;
        t->present = 1;
        if (st != t->state) {
            int wasActive = t->state >= 2, isActive = st >= 2;
            if (g_dumped && g_logApps)
                splog("UI app 0x%08lx (%s): state %d -> %d", h, label_of(h), t->state, st);
            if (isActive && !wasActive)
                t->activeSince = now;
            t->state = st;
        }
        if (st >= 0 && st < 2)
            t->seenInactive = 1;
    }

    if (!g_dumped) {
        g_dumped = 1;
        if (g_logApps) {
            splog("the game's UI apps (%d):", g_ntrack);
            for (i = 0; i < g_ntrack; i++)
                if (g_track[i].present)
                    splog("   0x%08lx state=%d %s", g_track[i].hash, g_track[i].state, label_of(g_track[i].hash));
        }
    }

    for (i = 0; i < g_ntrack; i++) {
        AppTrack *t = &g_track[i];
        int k;
        if (!t->present) {
            if (t->state != -9) {
                if (g_logApps)
                    splog("UI app 0x%08lx (%s) left the list", t->hash, label_of(t->hash));
                t->state = -9;
            }
            continue;
        }
        if (t->state < 2)
            continue;
        if (nact < 32)
            g_sh[SH_ACTIVE0 + nact] = (LONG)t->hash;
        nact++;
        k = kind_of(t->hash);
        /* automatic mode trusts only apps that we have seen closed and that opened recently */
        if ((k & 0xF) == KIND_PHONE && ((k & 0x10) || (t->seenInactive && now - t->activeSince < 600000))) {
            phone = 1;
            phoneHash = t->hash;
        }
        if ((k & 0xF) == KIND_TV && ((k & 0x10) || (t->seenInactive && now - t->activeSince < 600000))) {
            tv = 1;
            if (!tvHash || t->hash == 0x232632ebu) /* the console's games have priority */
                tvHash = t->hash;
        }
    }
    g_sh[SH_ACTIVECOUNT] = nact;
    if (!g_ctxEnabled)
        phone = tv = 0;
    g_sh[SH_PHONEOPEN] = phone;
    g_sh[SH_TVACTIVE] = tv;
    if (phone != g_lastPhone) {
        if (g_lastPhone != -1 || phone)
            splog(phone ? "the phone is UP (0x%08lx)" : "the phone is down", phoneHash);
        g_lastPhone = phone;
    }
    if (tv != g_lastTv) {
        if (g_lastTv != -1 || tv)
            splog(tv ? "the TV/console is IN USE (0x%08lx %s)" : "the TV/console is not in use", tvHash,
                  label_of(tvHash));
        g_lastTv = tv;
    }
}

/* -------------------------------------------------------- starting the host */
static HANDLE g_job;

/* the app closes together with the game: it belongs to a job that dies with this process */
static void launch_host(void)
{
    wchar_t exe[MAX_PATH + 64], cmd[MAX_PATH * 2 + 128];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD pid = GetCurrentProcessId();
    char u[MAX_PATH * 3];

    _snwprintf(exe, sizeof exe / sizeof exe[0], L"%ls\\" SP_NAMEW L"Host.exe", g_appDir);
    exe[sizeof exe / sizeof exe[0] - 1] = 0;
    _snwprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --game-pid %lu --shm " SP_NAMEW L".%lu", exe, pid, pid);
    cmd[sizeof cmd / sizeof cmd[0] - 1] = 0;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, g_appDir, &si, &pi)) {
        w2u(exe, u, sizeof u);
        splog("ERROR: could not start %s (error %lu)", u, GetLastError());
        return;
    }
    g_job = CreateJobObjectW(NULL, NULL);
    if (g_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof li);
        if (!AssignProcessToJobObject(g_job, pi.hProcess))
            splog("warning: the host is outside of the job (error %lu); it closes by itself when the game closes", GetLastError());
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    splog(SP_NAME "Host started (pid %lu)", pi.dwProcessId);
}

#include "video.c"
#include "hooks.c"
#include "phone.c"
#include "phone_input.c"
#include "tv.c"

/* ------------------------------------------------------------- main thread */
static DWORD WINAPI main_thread(LPVOID unused)
{
    wchar_t buf[512], *slash;
    HANDLE map;
    ULONGLONG start, nextScan = 0, nextGame = 0, gameSince = 0;
    (void)unused;

    /* paths */
    GetModuleFileNameW(g_self, g_modsDir, MAX_PATH);
    slash = wcsrchr(g_modsDir, L'\\');
    if (slash)
        *slash = 0;
    _snwprintf(g_appDir, MAX_PATH, L"%ls\\" SP_NAMEW, g_modsDir);
    g_appDir[MAX_PATH - 1] = 0;
    _snwprintf(g_iniPath, MAX_PATH, L"%ls\\" SP_NAMEW L".ini", g_appDir);
    g_iniPath[MAX_PATH - 1] = 0;
    _snwprintf(buf, 512, L"%ls\\logs", g_appDir);
    buf[511] = 0;
    if (GetFileAttributesW(g_appDir) == INVALID_FILE_ATTRIBUTES)
        return 0; /* the mod's folder is missing: do nothing */
    CreateDirectoryW(buf, NULL);
    _snwprintf(g_logPath, MAX_PATH, L"%ls\\dll.log", buf);
    g_logPath[MAX_PATH - 1] = 0;
    {
        wchar_t old[MAX_PATH + 8];
        _snwprintf(old, MAX_PATH + 8, L"%ls.old", g_logPath);
        old[MAX_PATH + 7] = 0;
        MoveFileExW(g_logPath, old, MOVEFILE_REPLACE_EXISTING);
    }
    g_logReady = TRUE;
    GetWindowsDirectoryW(g_winDir, MAX_PATH);
    splog(SP_NAME ".dll %s loaded in process %lu", SP_VERSION_STR, GetCurrentProcessId());
    /* the first test versions had another file name; two copies would do everything twice */
    _snwprintf(buf, 512, L"%ls\\StremioPhone.dll", g_modsDir);
    buf[511] = 0;
    if (GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) {
        splog("an old test version (StremioPhone.dll) is in the same folder; delete one of the two. This one stays off");
        return 0;
    }

    /* settings */
    if (!ini_int(L"General", L"Enabled", 1)) {
        splog("Enabled=0 in " SP_NAME ".ini: the mod is off");
        return 0;
    }
    ini_str(L"General", L"Language", L"auto", buf, 512);
    g_pt = !_wcsnicmp(buf, L"pt", 2) ||
           (!_wcsicmp(buf, L"auto") && PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE);
    ini_str(L"Controls", L"OpenButton", L"RB", buf, 512);
    g_ctxMask = parse_buttons(buf);
    ini_str(L"Controls", L"GlobalShortcut", L"L3+R3", buf, 512);
    g_globalMask = parse_buttons(buf);
    g_ctxEnabled = ini_int(L"Detection", L"OpenFromPhone", 1);
    g_logApps = ini_int(L"Detection", L"LogGameApps", 0);
    add_names(k_phoneNames, KIND_PHONE);
    add_names(k_tvNames, KIND_TV);
    ini_str(L"Detection", L"PhoneApps", L"auto", buf, 512);
    parse_app_list(buf, g_phoneCfg, &g_nPhoneCfg, &g_phoneAuto);
    ini_str(L"Detection", L"TVApps", L"auto", buf, 512);
    parse_app_list(buf, g_tvCfg, &g_nTvCfg, &g_tvAuto);
    splog("settings: button=0x%04x shortcut=0x%04x context=%d phone=%s(%d) tv=%s(%d) language=%s", g_ctxMask,
          g_globalMask, g_ctxEnabled, g_phoneAuto ? "auto" : "list", g_nPhoneCfg, g_tvAuto ? "auto" : "list", g_nTvCfg,
          TX("en", "pt"));
    t3d_init();
    gp_init();

    _snwprintf(buf, 512, L"%ls\\" SP_NAMEW L"Host.exe", g_appDir);
    buf[511] = 0;
    if (GetFileAttributesW(buf) == INVALID_FILE_ATTRIBUTES) {
        splog("ERROR:" SP_NAME "Host.exe is missing from the folder" SP_NAME "; nothing will be done");
        return 0;
    }

    /* shared memory */
    _snwprintf(buf, 512, L"Local\\" SP_NAMEW L".%lu", GetCurrentProcessId());
    buf[511] = 0;
    map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, buf);
    if (!map) {
        splog("ERROR: CreateFileMapping failed (%lu)", GetLastError());
        return 0;
    }
    g_sh = (volatile LONG *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 4096);
    if (!g_sh) {
        splog("ERROR: MapViewOfFile failed (%lu)", GetLastError());
        return 0;
    }
    g_sh[SH_VERSION] = SP_VERSION;
    g_sh[SH_GAMEPID] = (LONG)GetCurrentProcessId();
    g_sh[SH_MAGIC] = SH_MAGIC_VALUE;

    /* controller filter in the main executable */
    {
        int n = hook_module(GetModuleHandleW(NULL));
        HMODULE xi;
        g_sh[SH_HOOKS] = n;
        splog("controller filter in the main executable: %d entries", n);
        xi = GetModuleHandleW(L"xinput1_4.dll");
        if (!xi)
            xi = LoadLibraryW(L"xinput1_4.dll");
        if (xi) {
            if (!g_origGet)
                g_origGet = (XGetState_t)GetProcAddress(xi, "XInputGetState");
            if (!g_origGetEx)
                g_origGetEx = (XGetState_t)GetProcAddress(xi, (LPCSTR)(ULONG_PTR)100);
        }
    }

    launch_host();

    start = GetTickCount64();
    for (;;) {
        ULONGLONG now = GetTickCount64();
        g_sh[SH_DLLBEAT] = (LONG)GetTickCount();
        sdl_ensure(); /* the same filter on SDL3 */
        if (now >= nextScan) {
            scan_and_hook_modules();
            nextScan = now + (now - start < 180000 ? 2000 : 15000);
        }
        if (!g_game && now >= nextGame) {
            if (find_game()) {
                gameSince = now;
                hooks_install(g_game, GAME_SIZE);
            }
            nextGame = now + 1000;
        }
        if (g_game && g_uiappReady)
            poll_uiapps(now);
        t3d_tick(now);
        gp_tick(now, gameSince);
        Sleep(g_fullWanted ? 50 : 100);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE t;
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_logcs);
        t = CreateThread(NULL, 0, main_thread, NULL, 0, NULL);
        if (t)
            CloseHandle(t);
    }
    return TRUE;
}

/* lets tools identify the mod */
__declspec(dllexport) const char *StremioVI_Version(void)
{
    return SP_VERSION_STR;
}

/* test program only ([Phone3D] TestWithoutGame=1): acts like a new frame of one of the game's videos */
__declspec(dllexport) void StremioVI_TestFrame(void *player)
{
    if (g_gpTest && g_t3dOn && player)
        t3d_on_writeback((BYTE *)player);
}
