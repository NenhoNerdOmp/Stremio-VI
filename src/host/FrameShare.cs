// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// The app stays out of sight and each one of its frames goes to a shared memory; StremioVI.dll draws
// those frames inside the game (on the phone in the character's hand or on the TV).
using System;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

namespace StremioVI
{
    class FrameShare : IDisposable
    {
        public const int MAGIC = 0x31443354, HDR = 4096, BUF = 1920 * 1088 * 4, SIZE = HDR + 2 * BUF;
        public const int T_MAGIC = 0, T_VERSION = 1, T_WANT = 2, T_SEQ = 3, T_FRONT = 4, T_W0 = 5, T_H0 = 6, T_S0 = 7, T_R0 = 8,
            T_CYCLE = 13, T_TGTW = 14, T_TGTH = 15, T_TGTSEQ = 16, T_PAINTED = 17, T_NPLAYERS = 18, T_TGTIDX = 19,
            T_HOSTFPS = 20, T_CAPMS = 21, T_DLLON = 22,
            T_CLOSEREQ = 23, // dll: +1 = close the app (the phone was put away)
            T_MODE = 24,     // host: 0 = the phone, 1 = the TV/console
            T_GPUON = 25;    // dll: 1 = drawing straight on the phone's screen is on

        IntPtr map, view, ev;
        IntPtr memDC, dib, bits, oldBmp;
        int dibW, dibH;
        public readonly bool Owner;
        readonly Stopwatch sw = Stopwatch.StartNew();
        int statFrames, statFails;
        long statStart;
        double statMs, statLuma;
        bool warnedBlack;

        FrameShare(bool owner) { Owner = owner; }

        public static FrameShare Open(string name, bool create)
        {
            string full = "Local\\" + name;
            IntPtr m = create
                ? CreateFileMapping(new IntPtr(-1), IntPtr.Zero, PAGE_READWRITE, 0, (uint)SIZE, full)
                : OpenFileMapping(FILE_MAP_ALL_ACCESS, false, full);
            if (m == IntPtr.Zero) return null;
            IntPtr v = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, (UIntPtr)(uint)SIZE);
            if (v == IntPtr.Zero) { CloseHandle(m); return null; }
            var t = new FrameShare(create) { map = m, view = v };
            t.ev = create ? CreateEvent(IntPtr.Zero, false, false, full + ".frame") : OpenEvent(EVENT_MODIFY_STATE, false, full + ".frame");
            if (create)
            {
                t.Set(T_VERSION, 1);
                t.Set(T_MAGIC, MAGIC);
            }
            if (t.Get(T_MAGIC) != MAGIC) { t.Dispose(); return null; }
            return t;
        }

        public int Get(int i) { return Marshal.ReadInt32(view, i * 4); }
        public void Set(int i, int v) { Marshal.WriteInt32(view, i * 4, v); }

        // Copies the whole window (the app, out of sight) to the free buffer and publishes it.
        public bool Capture(IntPtr hwnd, int w, int h, int rot)
        {
            if (w < 2 || h < 2 || w > 1920 || h > 1920 || (long)w * h * 4 > BUF) return false;
            if (w != dibW || h != dibH) MakeDib(w, h);
            if (memDC == IntPtr.Zero) return false;
            long t0 = sw.ElapsedTicks;
            bool ok = PrintWindow(hwnd, memDC, PW_RENDERFULLCONTENT);
            GdiFlush();
            double ms = (sw.ElapsedTicks - t0) * 1000.0 / Stopwatch.Frequency;
            long now = sw.ElapsedMilliseconds;
            if (statStart == 0) statStart = now;
            if (!ok) statFails++;
            else
            {
                int back = 1 - (Get(T_FRONT) & 1), o = back * 4;
                CopyMemory(IntPtr.Add(view, HDR + back * BUF), bits, (UIntPtr)(uint)(w * h * 4));
                Set(T_W0 + o, w);
                Set(T_H0 + o, h);
                Set(T_S0 + o, w * 4);
                Set(T_R0 + o, rot);
                Set(T_FRONT, back);
                Set(T_SEQ, Get(T_SEQ) + 1);
                if (ev != IntPtr.Zero) SetEvent(ev);
                statFrames++;
                statMs += ms;
                statLuma += Luma(w, h);
            }
            if (now - statStart >= 5000)
            {
                double secs = (now - statStart) / 1000.0;
                double fps = statFrames / secs, avg = statFrames > 0 ? statMs / statFrames : 0, luma = statFrames > 0 ? statLuma / statFrames : 0;
                Set(T_HOSTFPS, (int)Math.Round(fps * 10));
                Set(T_CAPMS, (int)Math.Round(avg));
                Log.W("screen 3D: {0:0.0} frames/s, copy {1:0.0} ms, average brightness {2:0}, failures {3} ({4}x{5})", fps, avg, luma, statFails, w, h);
                if (statFrames > 0 && luma < 1 && !warnedBlack)
                {
                    warnedBlack = true;
                    Log.W("screen 3D: WARNING the copied frames are black (Windows did not give us the image of the window)");
                }
                statFrames = 0;
                statFails = 0;
                statMs = 0;
                statLuma = 0;
                statStart = now;
            }
            return ok;
        }

        // average brightness of a 16x16 grid (to know if the copy is black)
        double Luma(int w, int h)
        {
            long sum = 0;
            for (int gy = 0; gy < 16; gy++)
                for (int gx = 0; gx < 16; gx++)
                {
                    int x = (2 * gx + 1) * w / 32, y = (2 * gy + 1) * h / 32;
                    int px = Marshal.ReadInt32(bits, (y * w + x) * 4);
                    sum += ((px >> 16) & 255) * 3 + ((px >> 8) & 255) * 6 + (px & 255);
                }
            return sum / (256.0 * 10);
        }

        public void SaveFront(string path)
        {
            int f = Get(T_FRONT) & 1, o = f * 4;
            int w = Get(T_W0 + o), h = Get(T_H0 + o), s = Get(T_S0 + o);
            if (w < 1 || h < 1 || s < w * 4) { Log.W("screen 3D: no frame to save"); return; }
            using (var bmp = new Bitmap(w, h, PixelFormat.Format32bppRgb))
            {
                var bd = bmp.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.WriteOnly, PixelFormat.Format32bppRgb);
                for (int y = 0; y < h; y++)
                    CopyMemory(IntPtr.Add(bd.Scan0, y * bd.Stride), IntPtr.Add(view, HDR + f * BUF + y * s), (UIntPtr)(uint)(w * 4));
                bmp.UnlockBits(bd);
                bmp.Save(path, ImageFormat.Png);
            }
            Log.W("screen 3D: frame {0}x{1} (rotated={2}) saved to {3}", w, h, Get(T_R0 + o), path);
        }

        void MakeDib(int w, int h)
        {
            FreeDib();
            IntPtr screen = GetDC(IntPtr.Zero);
            memDC = CreateCompatibleDC(screen);
            var bi = new BITMAPINFOHEADER { biSize = 40, biWidth = w, biHeight = -h, biPlanes = 1, biBitCount = 32 };
            dib = CreateDIBSection(screen, ref bi, 0, out bits, IntPtr.Zero, 0);
            ReleaseDC(IntPtr.Zero, screen);
            if (dib == IntPtr.Zero || memDC == IntPtr.Zero)
            {
                Log.W("screen 3D: CreateDIBSection failed ({0}x{1})", w, h);
                FreeDib();
                return;
            }
            oldBmp = SelectObject(memDC, dib);
            dibW = w;
            dibH = h;
        }

        void FreeDib()
        {
            if (memDC != IntPtr.Zero && oldBmp != IntPtr.Zero) SelectObject(memDC, oldBmp);
            if (dib != IntPtr.Zero) DeleteObject(dib);
            if (memDC != IntPtr.Zero) DeleteDC(memDC);
            memDC = dib = bits = oldBmp = IntPtr.Zero;
            dibW = dibH = 0;
        }

        public void Dispose()
        {
            FreeDib();
            if (view != IntPtr.Zero) { UnmapViewOfFile(view); view = IntPtr.Zero; }
            if (map != IntPtr.Zero) { CloseHandle(map); map = IntPtr.Zero; }
            if (ev != IntPtr.Zero) { CloseHandle(ev); ev = IntPtr.Zero; }
        }

        // ------------------------------------------------------------ native
        [StructLayout(LayoutKind.Sequential)]
        struct BITMAPINFOHEADER
        {
            public int biSize, biWidth, biHeight;
            public short biPlanes, biBitCount;
            public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant;
        }

        const uint PAGE_READWRITE = 4, FILE_MAP_ALL_ACCESS = 0xF001F, EVENT_MODIFY_STATE = 0x2, PW_RENDERFULLCONTENT = 2;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr CreateFileMapping(IntPtr hFile, IntPtr attr, uint protect, uint sizeHigh, uint sizeLow, string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr OpenFileMapping(uint access, bool inherit, string name);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern IntPtr MapViewOfFile(IntPtr map, uint access, uint offHigh, uint offLow, UIntPtr bytes);
        [DllImport("kernel32.dll")] static extern bool UnmapViewOfFile(IntPtr p);
        [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        static extern IntPtr CreateEvent(IntPtr attr, bool manual, bool initial, string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        static extern IntPtr OpenEvent(uint access, bool inherit, string name);
        [DllImport("kernel32.dll")] static extern bool SetEvent(IntPtr h);
        [DllImport("kernel32.dll", EntryPoint = "RtlMoveMemory")] static extern void CopyMemory(IntPtr dst, IntPtr src, UIntPtr len);
        [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
        [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr hWnd);
        [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr hWnd, IntPtr hDC);
        [DllImport("gdi32.dll")] static extern IntPtr CreateCompatibleDC(IntPtr hDC);
        [DllImport("gdi32.dll")] static extern bool DeleteDC(IntPtr hdc);
        [DllImport("gdi32.dll")] static extern IntPtr SelectObject(IntPtr hDC, IntPtr obj);
        [DllImport("gdi32.dll")] static extern bool DeleteObject(IntPtr obj);
        [DllImport("gdi32.dll")] static extern bool GdiFlush();
        [DllImport("gdi32.dll")]
        static extern IntPtr CreateDIBSection(IntPtr hdc, ref BITMAPINFOHEADER bmi, uint usage, out IntPtr bits, IntPtr section, uint offset);
    }
}
