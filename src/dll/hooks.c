/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Stremio VI contributors */
/*
 * hooks.c - redirects a few functions of the running process to our code (included by stremio_vi.c).
 *
 * Nothing on disk is ever touched: a hook exists only in memory, while the game is running.
 * Each one goes in only if the function at that address is exactly the one this mod was written
 * for, which a numeric fingerprint tells (the mod does not carry any code of the game). If it is
 * not (another version of the game), that hook stays off and the log says so.
 */
#include <stdlib.h>

#define RVA_VIDEO_CALL 0x002ef35du /* call to the function below, once per decoded video frame */
#define RVA_VIDEO_DONE 0x0532f140u /* "this video frame is ready": receives the video player */

/* ------------------------------------------------- memory close to the game */
#define STUBS_SIZE 0x10000
static BYTE *g_stubs;
static SIZE_T g_stubUsed;

/* free memory within reach of a 32-bit relative jump from the game's code */
static BYTE *alloc_near(ULONG_PTR target, ULONG_PTR imageSize, SIZE_T size)
{
    SYSTEM_INFO si;
    ULONG_PTR gran, p, lo, hi;
    GetSystemInfo(&si);
    gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    lo = target > 0x70000000ull + gran ? target - 0x70000000ull : gran;
    p = target & ~(gran - 1);
    while (p > lo + gran) {
        MEMORY_BASIC_INFORMATION mbi;
        p -= gran;
        if (!VirtualQuery((LPCVOID)p, &mbi, sizeof mbi))
            continue;
        if (mbi.State == MEM_FREE) {
            void *r = VirtualAlloc((LPVOID)p, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (r)
                return (BYTE *)r;
        } else if ((ULONG_PTR)mbi.AllocationBase && (ULONG_PTR)mbi.AllocationBase < p) {
            p = ((ULONG_PTR)mbi.AllocationBase + gran - 1) & ~(gran - 1);
        }
    }
    hi = target + 0x70000000ull;
    p = (target + imageSize + gran - 1) & ~(gran - 1);
    while (p < hi) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)p, &mbi, sizeof mbi))
            break;
        if (mbi.State == MEM_FREE) {
            void *r = VirtualAlloc((LPVOID)p, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (r)
                return (BYTE *)r;
            p += gran;
        } else {
            ULONG_PTR end = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
            p = (end + gran - 1) & ~(gran - 1);
        }
    }
    return NULL;
}

static BOOL stubs_ready(ULONG_PTR game, ULONG_PTR imageSize)
{
    if (!g_stubs)
        g_stubs = alloc_near(game, imageSize, STUBS_SIZE);
    return g_stubs != NULL;
}

static BYTE *stub_take(SIZE_T n)
{
    BYTE *p;
    if (!g_stubs || g_stubUsed + n > STUBS_SIZE)
        return NULL;
    p = g_stubs + g_stubUsed;
    g_stubUsed += (n + 15) & ~(SIZE_T)15;
    return p;
}

/* FF 25 00000000 <address>: a 14-byte absolute jump */
static BYTE *stub_absjmp(const void *to)
{
    BYTE *s = stub_take(14);
    ULONG_PTR a = (ULONG_PTR)to;
    if (!s)
        return NULL;
    s[0] = 0xFF;
    s[1] = 0x25;
    memset(s + 2, 0, 4);
    memcpy(s + 6, &a, 8);
    return s;
}

static BOOL rel32_to(ULONG_PTR nextIp, ULONG_PTR to, LONG *out)
{
    LONG_PTR d = (LONG_PTR)to - (LONG_PTR)nextIp;
    if (d < -(LONG_PTR)0x7FFFFFF0 || d > (LONG_PTR)0x7FFFFFF0)
        return FALSE;
    *out = (LONG)d;
    return TRUE;
}

static BOOL make_writable(ULONG_PTR a, SIZE_T n, DWORD *old)
{
    if (VirtualProtect((LPVOID)a, n, PAGE_EXECUTE_READWRITE, old))
        return TRUE;
    return VirtualProtect((LPVOID)a, n, PAGE_EXECUTE_WRITECOPY, old);
}

/*
 * Hook at the entry of a function: the first copyLen bytes (whole instructions, none of them
 * RIP-relative) move to a trampoline, and the entry becomes a "jmp rel32" to an absolute jump
 * to fn. The swap is one atomic 8-byte write (the entry is aligned to 8).
 */
static BOOL hook_entry(ULONG_PTR site, int len, uint64_t print, int copyLen, const void *fn, void **tramp,
                       const char *what)
{
    BYTE cur[24], nw[8], *t, *j;
    LONG rel;
    DWORD old;
    LONG64 v;
    /* copyLen can be more than 8 (a whole instruction): only the first 8 bytes are swapped, and the
       rest of the copied instruction is never executed from the entry again */
    if ((site & 7) || copyLen < 5 || copyLen > 16 || len < copyLen || len < 8 || len > (int)sizeof cur) {
        splog("hook %s: invalid parameters", what);
        return FALSE;
    }
    if (!rd(site, cur, (SIZE_T)len) || code_print(cur, len) != print) {
        splog("hook %s: the function at that address is not the expected one; off", what);
        return FALSE;
    }
    t = stub_take((SIZE_T)copyLen + 14);
    j = stub_absjmp(fn);
    if (!t || !j || !rel32_to(site + 5, (ULONG_PTR)j, &rel)) {
        splog("hook %s: no memory close to the game; off", what);
        return FALSE;
    }
    memcpy(t, cur, (size_t)copyLen);
    t[copyLen] = 0xFF;
    t[copyLen + 1] = 0x25;
    memset(t + copyLen + 2, 0, 4);
    {
        ULONG_PTR back = site + (ULONG_PTR)copyLen;
        memcpy(t + copyLen + 6, &back, 8);
    }
    FlushInstructionCache(GetCurrentProcess(), g_stubs, STUBS_SIZE);
    *tramp = t;
    memcpy(nw, cur, 8);
    nw[0] = 0xE9;
    memcpy(nw + 1, &rel, 4);
    {
        int i;
        for (i = 5; i < copyLen && i < 8; i++)
            nw[i] = 0x90;
    }
    if (!make_writable(site, 8, &old)) {
        splog("hook %s: VirtualProtect failed (%lu); off", what, GetLastError());
        return FALSE;
    }
    memcpy(&v, nw, 8);
    InterlockedExchange64((volatile LONG64 *)site, v);
    VirtualProtect((LPVOID)site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (LPCVOID)site, 8);
    splog("hook %s installed at %p", what, (void *)site);
    return TRUE;
}

/* Hook on a "call rel32": only the destination of the call changes (4 bytes, one atomic write). */
static BOOL hook_call(ULONG_PTR site, ULONG_PTR expectTarget, const void *fn, void **orig, const char *what)
{
    BYTE cur[5], *j;
    LONG rel, nrel;
    DWORD old;
    if (!rd(site, cur, 5) || cur[0] != 0xE8) {
        splog("hook %s: there is no call at the expected place; off", what);
        return FALSE;
    }
    memcpy(&rel, cur + 1, 4);
    if (site + 5 + (ULONG_PTR)(LONG_PTR)rel != expectTarget) {
        splog("hook %s: the call goes somewhere else; off", what);
        return FALSE;
    }
    j = stub_absjmp(fn);
    if (!j || !rel32_to(site + 5, (ULONG_PTR)j, &nrel)) {
        splog("hook %s: no memory close to the game; off", what);
        return FALSE;
    }
    FlushInstructionCache(GetCurrentProcess(), g_stubs, STUBS_SIZE);
    *orig = (void *)expectTarget;
    if (!make_writable(site + 1, 4, &old)) {
        splog("hook %s: VirtualProtect failed (%lu); off", what, GetLastError());
        return FALSE;
    }
    InterlockedExchange((volatile LONG *)(site + 1), nrel);
    VirtualProtect((LPVOID)(site + 1), 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (LPCVOID)site, 5);
    splog("hook %s installed at %p", what, (void *)site);
    return TRUE;
}

/* ------------------------------------------------- frames of the game's own videos */
typedef void (*VideoDone_t)(BYTE *);
static VideoDone_t g_videoDone;

static void hk_video_done(BYTE *player)
{
    if (g_t3dOn)
        t3d_on_writeback(player); /* video.c: swaps the planes of the chosen video */
    g_videoDone(player);
}

static void hooks_install(ULONG_PTR game, ULONG_PTR imageSize)
{
    if (!g_t3dOn)
        return;
    if (!stubs_ready(game, imageSize)) {
        splog("no free memory close to the game; the hooks stay off");
        return;
    }
    splog("hook memory at %p", (void *)g_stubs);
    if (hook_call(game + RVA_VIDEO_CALL, game + RVA_VIDEO_DONE, (const void *)hk_video_done, (void **)&g_videoDone,
                  "game videos") &&
        g_t)
        g_t[T_DLLON] = 1;
}
