// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// The controller of everything: opens/closes the app, reads the gamepad, moves the cursor,
// on-screen keyboard, phone rotation, TV mode and the messages shown to the player.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Threading;
using System.Windows.Forms;

namespace StremioVI
{
    struct PadSnapshot
    {
        public ushort Buttons;
        public double LX, LY, RX, RY, LT, RT;
        public bool Any;
    }

    class App : ApplicationContext
    {
        public const string Version = "1.8.0";

        // buttons (XInput) + triggers as extra bits
        const ushort UP = 0x0001, DOWN = 0x0002, LEFT = 0x0004, RIGHT = 0x0008, START = 0x0010, BACK = 0x0020,
            L3 = 0x0040, R3 = 0x0080, LB = 0x0100, RB = 0x0200, LT = 0x0400, RT = 0x0800, A = 0x1000, B = 0x2000,
            X = 0x4000, Y = 0x8000;

        readonly Config cfg;
        readonly Shared shm;
        readonly uint gamePid;
        readonly IntPtr gameProc;
        readonly bool standalone;
        readonly uint ownPid;
        public bool DebugMode;
        public string HelpButtonName = "Start";

        PhoneWindow phone;
        Browser browser;
        LayeredWindow dockWin, tvWin, toastWin;
        readonly AudioDucker ducker;
        readonly StreamingServer server = new StreamingServer();
        readonly System.Windows.Forms.Timer timer;
        readonly Stopwatch clock = Stopwatch.StartNew();
        readonly string helpFlagPath;

        // settings
        string ctxButtonName;
        int pcKey;
        double cursorSpeed, scrollSpeed;
        bool invertScroll;
        double portraitH, posX, posY, landscapeW, tvW, iconX, iconY;
        int cssPortrait, cssLandscape, cssTV;
        bool wantMpv, pauseOnClose, keyboardControls;
        string stremioDir, webUrl;
        double gameVolume;

        // state
        bool open, exiting;
        PhoneMode mode = PhoneMode.Portrait, phoneMode = PhoneMode.Portrait;
        bool autoRotated, kbOpen, menuOn, popupOpen, hiddenByFocus;
        int menuSel;
        string[] menuActs = { "back", "exit" };
        long backArmAt, reopenPhoneAt;
        string pendingToast;
        int pendingToastMs;
        long pendingToastUntil;

        // walking mode (RB + B on the console): Stremio stays on the TV and the game gets the controller
        bool walking, walkOffLong;
        long walkSince, walkOffSince;
        int lastWalkReq;
        // real full screen (only on the TV's console): the player's full screen button makes the app cover
        // the whole screen of the game; B goes back to the TV
        bool cinema, cinemaCfg;
        Rectangle cinemaBack, testGameRect;
        // the cursor hides by itself when it stops and comes back when it moves
        long lastCurActivity;
        bool curIdleSent;
        int cursorHideMs;
        // RB on the console: waits a little before acting (RB + B turns the walking mode on)
        long rbDownAt, rbNext;
        bool rbRepeating;
        int lastOpenSeq;
        bool prevPcKey;
        IntPtr gameHwnd;
        Rectangle gameRect;
        bool gameFg;
        long lastWinCheck, lastBeat, lastTopmost, lastRecover, startedAt;
        bool welcomed;
        bool timerFast;

        // messages
        bool dockShown, tvShown;
        string toastText;
        long toastUntil, toastShownAt;
        float lastOverlayScale;

        // input
        ushort prevEff, ignoreMask;
        long lastTick;
        int repDir;
        long repNext;
        readonly Dictionary<ushort, long> btnRepeat = new Dictionary<ushort, long>();
        double curX = 200, curY = 300, vw = 400, vh = 800;
        bool curInit, aDown, curDirty, moveDirty, r3Pending;
        long lastCurSent, lastMoveSent, lastWheel;
        double wheelX, wheelY;
        bool navAnim;
        double navFromX, navFromY, navToX, navToY;
        long navStart;
        bool pendingRemap;
        double remapX, remapY;
        long blurAt;
        bool lastSentCursorOn;
        int lastHookCalls;
        long lastHookChange = -100000;
        ushort comboMask;
        string comboName;
        bool comboLatch, startServer;
        double calibX, calibY;
        long calibAt;
        string kbField;

        // 3D screen (the app drawn inside the game: see FrameShare.cs)
        FrameShare t3d;
        bool t3dCfg, allow2D, present3D, pending3D, capFailLogged;
        long pending3DUntil, lastCap;
        int lastTgtSeq = -1, t3dFps, t3dMaxRes, cap3Rot, lastCloseReq;

        TestScript script;
        readonly string scriptPath;

        public App(Config cfg, Shared shm, uint gamePid, bool standalone, string scriptPath)
        {
            this.cfg = cfg;
            this.shm = shm;
            this.gamePid = gamePid;
            this.standalone = standalone;
            this.scriptPath = standalone ? scriptPath : null;
            ownPid = (uint)Process.GetCurrentProcess().Id;
            helpFlagPath = Path.Combine(Program.AppDir, "help-seen.txt");
            LoadConfig();
            if (this.scriptPath != null) script = new TestScript(this, this.scriptPath);

            if (gamePid != 0)
                gameProc = Native.OpenProcess(Native.SYNCHRONIZE | Native.PROCESS_QUERY_LIMITED_INFORMATION, false, gamePid);
            ducker = new AudioDucker(gamePid, Path.Combine(Program.AppDir, "logs", "game-volume.txt"));

            if (shm != null)
            {
                shm.Set(Shared.HOSTPID, (int)ownPid);
                shm.Set(Shared.APPOPEN, 0);
                shm.Set(Shared.HOSTBEAT, (int)Native.GetTickCount());
                lastOpenSeq = shm.Get(Shared.OPENSEQ);
                shm.Set(Shared.HOSTREADY, 1);
            }

            if (t3dCfg)
            {
                t3d = FrameShare.Open(Program.Name + "." + (standalone ? "test" : gamePid.ToString(CultureInfo.InvariantCulture)) + ".screen", standalone);
                Log.W(t3d != null ? "screen 3D: ready" : "screen 3D: not available (the DLL did not create its memory); the app opens in 2D");
            }

            phone = new PhoneWindow();
            phone.Keyboard.Visible = false;
            var h = phone.Handle; // creates the window (hidden) so that BeginInvoke works
            browser = new Browser(this, phone);

            startServer = cfg.B("Advanced", "StartServer", true);
            if (startServer)
            {
                int port = cfg.I("Advanced", "ServerPort", 11470);
                string logDir = Path.Combine(Program.AppDir, "logs");
                ThreadPool.QueueUserWorkItem(delegate { server.Start(stremioDir, port, logDir); });
            }

            timer = new System.Windows.Forms.Timer();
            timer.Interval = 33;
            timer.Tick += OnTick;
            timer.Start();
            startedAt = clock.ElapsedMilliseconds;
            Log.W("ready. Stremio is in: {0}", stremioDir ?? "(not found)");

            if (standalone)
            {
                var t = new System.Windows.Forms.Timer { Interval = 400 };
                t.Tick += delegate { t.Stop(); t.Dispose(); Open(StandaloneTv ? PhoneMode.TV : PhoneMode.Portrait); };
                t.Start();
            }
        }

        // only for tests (--standalone --tv): opens as if it were from the TV's console
        public static bool StandaloneTv;

        void LoadConfig()
        {
            DebugMode = cfg.B("Advanced", "Debug", false);
            ctxButtonName = cfg.S("Controls", "OpenButton", "RB").ToUpperInvariant();
            if (ctxButtonName == "NONE") ctxButtonName = "";
            string k = cfg.S("Controls", "PCKey", "F2").ToUpperInvariant();
            pcKey = 0;
            if (k.StartsWith("F"))
            {
                int n;
                if (int.TryParse(k.Substring(1), out n) && n >= 1 && n <= 24) pcKey = 0x70 + n - 1;
            }
            cursorSpeed = Clamp(cfg.D("Controls", "CursorSpeed", 1.0), 0.2, 4);
            cursorHideMs = (int)(Clamp(cfg.D("Controls", "HideCursorAfter", 3.0), 0, 60) * 1000);
            cinemaCfg = cfg.B("Console", "FullScreen", true);
            scrollSpeed = Clamp(cfg.D("Controls", "ScrollSpeed", 1.0), 0.2, 4);
            invertScroll = cfg.B("Controls", "InvertScroll", false);
            keyboardControls = (standalone && scriptPath == null) || cfg.B("Controls", "PCKeyboard", false);
            comboName = cfg.S("Controls", "GlobalShortcut", "L3+R3").ToUpperInvariant();
            comboMask = ParseButtons(comboName);
            if (comboMask == 0) comboName = "";
            HelpButtonName = "Start";

            portraitH = Clamp(cfg.D("Phone", "Height", 0.80), 0.4, 0.96);
            posX = Clamp(cfg.D("Phone", "PosX", 0.77), 0.1, 0.9);
            posY = Clamp(cfg.D("Phone", "PosY", 0.52), 0.2, 0.8);
            landscapeW = Clamp(cfg.D("Phone", "LandscapeWidth", 0.72), 0.35, 0.98);
            tvW = Clamp(cfg.D("Phone", "TVWidth", 0.92), 0.4, 1.0);
            iconX = Clamp(cfg.D("Phone", "IconX", 0.90), 0.02, 0.98);
            iconY = Clamp(cfg.D("Phone", "IconY", 0.80), 0.02, 0.98);
            cssPortrait = (int)Clamp(cfg.I("Phone", "WebWidthPortrait", 400), 280, 1200);
            cssLandscape = (int)Clamp(cfg.I("Phone", "WebWidthLandscape", 960), 480, 2400);
            cssTV = (int)Clamp(cfg.I("Phone", "WebWidthTV", 1280), 640, 3000);

            wantMpv = !cfg.S("Video", "Player", "mpv").Equals("html5", StringComparison.OrdinalIgnoreCase);
            stremioDir = MpvPlayer.FindStremioDir(cfg.S("Video", "StremioFolder", ""));
            gameVolume = Clamp(cfg.D("Video", "GameVolume", 0.25), 0, 1);
            pauseOnClose = cfg.B("Video", "PauseOnClose", true);
            webUrl = cfg.S("Advanced", "WebUrl", "https://web.stremio.com/");

            t3dCfg = cfg.B("Screen3D", "Enabled", true);
            // default: the app only shows up inside the game (never the 2D phone on top of it)
            allow2D = !t3dCfg || cfg.B("Screen3D", "Allow2D", false);
            t3dFps = (int)Clamp(cfg.I("Screen3D", "FPS", 30), 5, 60);
            t3dMaxRes = (int)Clamp(cfg.I("Screen3D", "MaxResolution", 1280), 480, 1920);
        }

        static double Clamp(double v, double a, double b) { return v < a ? a : v > b ? b : v; }

        static ushort ButtonByName(string n)
        {
            switch (n)
            {
                case "A": return A;
                case "B": return B;
                case "X": return X;
                case "Y": return Y;
                case "LB": return LB;
                case "RB": return RB;
                case "L3": case "LS": return L3;
                case "R3": case "RS": return R3;
                case "START": case "MENU": return START;
                case "VIEW": case "BACK": case "SELECT": return BACK;
                case "UP": return UP;
                case "DOWN": return DOWN;
                case "LEFT": return LEFT;
                case "RIGHT": return RIGHT;
            }
            return 0;
        }

        public static ushort ParseButtonsPublic(string s)
        {
            string u = s.ToUpperInvariant();
            if (u == "LT") return LT;
            if (u == "RT") return RT;
            return ParseButtons(u);
        }

        // ------------------------------------------------- used by the test scripts
        public bool PageReady { get { return curInit && browser.Ready; } }

        public void TestCapture(string name)
        {
            try
            {
                Rectangle r = phone.Visible ? phone.Bounds : Game;
                if (r.Width < 2 || r.Height < 2) return;
                using (var bmp = new Bitmap(r.Width, r.Height, System.Drawing.Imaging.PixelFormat.Format32bppArgb))
                {
                    using (var g = Graphics.FromImage(bmp))
                        g.CopyFromScreen(r.Location, Point.Empty, r.Size);
                    string path = Path.Combine(Program.AppDir, "logs", name + ".png");
                    bmp.Save(path, System.Drawing.Imaging.ImageFormat.Png);
                    Log.W("picture saved: {0}", path);
                }
            }
            catch (Exception ex) { Log.W("picture failed: {0}", ex.Message); }
        }

        public async void TestCaptureWeb(string name, Action done)
        {
            try
            {
                var c = browser.Active;
                if (c != null)
                {
                    string path = Path.Combine(Program.AppDir, "logs", name + ".png");
                    using (var fs = File.Create(path))
                        await c.CapturePreviewAsync(Microsoft.Web.WebView2.Core.CoreWebView2CapturePreviewImageFormat.Png, fs);
                    Log.W("picture of the page saved: {0}", path);
                }
            }
            catch (Exception ex) { Log.W("picture of the page failed: {0}", ex.Message); }
            done();
        }

        public async void TestEval(string js, Action<string> done)
        {
            string res;
            try
            {
                var c = browser.Active;
                res = c == null ? "null" : await c.ExecuteScriptAsync(js);
            }
            catch (Exception ex) { res = "\"ERROR: " + ex.Message.Replace("\"", "'") + "\""; }
            done(res);
        }

        public void TestCursor(double x, double y)
        {
            navAnim = false;
            curX = x;
            curY = y;
            ClampCursor();
            curDirty = true;
            moveDirty = true;
        }

        public void TestInsert(string text)
        {
            browser.InsertText(text);
        }

        // only for tests: writes to the shared memory as the DLL would (e.g. TV in use, RB + B while walking)
        public void TestShm(int idx, int value)
        {
            if (shm == null || idx < 0 || idx >= 64) return;
            shm.Set(idx, value);
            Log.W("test: memory[{0}] = {1} (walking={2}, open={3})", idx, value, walking, open);
        }

        public string TestState()
        {
            return "open=" + open + " console=" + OnConsole + " walking=" + walking + " menu=" + menuOn + " keyboard=" + kbOpen +
                " fullscreen=" + cinema + " window=" + phone.Bounds + " visible=" + phone.Visible + " cursor_hidden=" + curIdleSent +
                " WALK=" + (shm != null ? shm.Get(Shared.WALK) : -1) + " APPOPEN=" + (shm != null ? shm.Get(Shared.APPOPEN) : -1);
        }

        // only for tests: the "game" is this rectangle of the screen (full screen covers only it)
        public void TestGameRect(int x, int y, int w, int h)
        {
            testGameRect = new Rectangle(x, y, w, h);
            UpdateGame();
            Log.W("test: game at {0}", gameRect);
        }

        public void TestMpv(string[] a)
        {
            if (browser.Mpv == null) { Log.W("test: mpv is not available"); return; }
            if (a.Length >= 2 && a[0] == "cmd")
            {
                var args = new object[a.Length - 1];
                Array.Copy(a, 1, args, 0, args.Length);
                browser.Mpv.HandleWeb("mpv-command", args);
            }
            else if (a.Length >= 3 && a[0] == "prop")
            {
                browser.Mpv.HandleWeb("mpv-set-prop", new object[] { a[1], a[2] });
            }
            else if (a.Length >= 2 && a[0] == "observe")
            {
                browser.Mpv.HandleWeb("mpv-observe-prop", a[1]);
            }
            else if (a.Length >= 2 && a[0] == "get")
            {
                for (int i = 1; i < a.Length; i++)
                    Log.W("test: mpv {0} = {1}", a[i], browser.Mpv.GetProp(a[i]) ?? "(null)");
            }
        }

        static ushort ParseButtons(string s)
        {
            ushort m = 0;
            foreach (string part in s.Split('+', ','))
            {
                string t = part.Trim();
                if (t.Length > 0) m |= ButtonByName(t);
            }
            return m;
        }

        public int TargetCssWidth()
        {
            return mode == PhoneMode.Portrait ? cssPortrait : mode == PhoneMode.Landscape ? cssLandscape : cssTV;
        }

        // ================================================================ tick
        void OnTick(object sender, EventArgs e)
        {
            if (exiting) return;
            long now = clock.ElapsedMilliseconds;
            double dt = Math.Min(0.05, Math.Max(0.001, (now - lastTick) / 1000.0));
            lastTick = now;
            try
            {
                if (shm != null && now - lastBeat >= 100)
                {
                    lastBeat = now;
                    shm.Set(Shared.HOSTBEAT, (int)Native.GetTickCount());
                }
                if (now - lastWinCheck >= (open ? 150 : 400))
                {
                    lastWinCheck = now;
                    UpdateGame();
                    if (exiting) return;
                }
                if (now - lastRecover > 5000)
                {
                    lastRecover = now;
                    ducker.Recover();
                }
                PadSnapshot p = ReadPads();
                if (script != null) script.Apply(ref p, now);
                if (exiting) return;
                if (!open) TickClosed(now, p);
                else TickOpen(now, dt, p);
                UpdateOverlays(now);
                if (now - lastTopmost > 700)
                {
                    lastTopmost = now;
                    if (phone.Visible && (!present3D || cinema)) Native.KeepOnTop(phone.Handle);
                }
            }
            catch (Exception ex)
            {
                Log.W("error in the tick: {0}", ex);
            }
        }

        void SetFastTimer(bool fast)
        {
            if (fast == timerFast) return;
            timerFast = fast;
            if (fast) { Native.timeBeginPeriod(1); timer.Interval = 10; }
            else { timer.Interval = 33; Native.timeEndPeriod(1); }
        }

        // ============================================================ game
        void UpdateGame()
        {
            if (standalone)
            {
                gameRect = testGameRect.Width > 100 ? testGameRect : Screen.PrimaryScreen.Bounds;
                gameFg = true;
                return;
            }
            if (gameProc != IntPtr.Zero && Native.WaitForSingleObject(gameProc, 0) == 0)
            {
                Log.W("the game closed; leaving");
                ExitAll();
                return;
            }
            if (gameHwnd == IntPtr.Zero || !Native.IsWindow(gameHwnd) || !Native.IsWindowVisible(gameHwnd))
                gameHwnd = FindGameWindow();
            if (gameHwnd != IntPtr.Zero && !Native.IsIconic(gameHwnd))
            {
                Native.RECT r;
                var pt = new Native.POINT();
                if (Native.GetClientRect(gameHwnd, out r) && Native.ClientToScreen(gameHwnd, ref pt) && r.Right > 100 && r.Bottom > 100)
                {
                    var nr = new Rectangle(pt.X, pt.Y, r.Right, r.Bottom);
                    if (nr != gameRect)
                    {
                        gameRect = nr;
                        Log.W("window of the game: {0}", gameRect);
                        if (open && !phone.Animating && !present3D && !pending3D)
                        {
                            phone.ApplyBounds(TargetRect(mode));
                            browser.Layout();
                        }
                    }
                }
            }
            IntPtr fg = Native.GetForegroundWindow();
            uint fpid;
            Native.GetWindowThreadProcessId(fg, out fpid);
            gameFg = gameHwnd != IntPtr.Zero && !Native.IsIconic(gameHwnd) && (fpid == gamePid || fpid == ownPid);
        }

        IntPtr FindGameWindow()
        {
            IntPtr best = IntPtr.Zero;
            long bestArea = 0;
            Native.EnumWindows(delegate (IntPtr hw, IntPtr l)
            {
                uint p;
                Native.GetWindowThreadProcessId(hw, out p);
                if (p == gamePid && Native.IsWindowVisible(hw))
                {
                    Native.RECT r;
                    if (Native.GetWindowRect(hw, out r))
                    {
                        long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
                        if (a > bestArea) { bestArea = a; best = hw; }
                    }
                }
                return true;
            }, IntPtr.Zero);
            return best;
        }

        Rectangle Game
        {
            get
            {
                if (gameRect.Width > 100 && gameRect.Height > 100) return gameRect;
                return Screen.PrimaryScreen.Bounds;
            }
        }

        Rectangle TargetRect(PhoneMode m)
        {
            Rectangle g = Game;
            Size s = PhoneWindow.OuterSize(m, g, portraitH, landscapeW, tvW);
            int cx, cy;
            if (m == PhoneMode.Portrait)
            {
                cx = g.X + (int)(g.Width * posX);
                cy = g.Y + (int)(g.Height * posY);
            }
            else
            {
                cx = g.X + g.Width / 2;
                cy = g.Y + g.Height / 2;
            }
            int x = cx - s.Width / 2, y = cy - s.Height / 2;
            x = Math.Max(g.X + 4, Math.Min(x, g.Right - s.Width - 4));
            y = Math.Max(g.Y + 4, Math.Min(y, g.Bottom - s.Height - 4));
            return new Rectangle(x, y, s.Width, s.Height);
        }

        // ========================================================== controller
        static double Norm(short v) { return Math.Max(-1.0, v / 32767.0); }

        static bool KeyDown(int vk) { return (Native.GetAsyncKeyState(vk) & 0x8000) != 0; }

        PadSnapshot ReadPads()
        {
            var s = new PadSnapshot();
            double bestL = -1, bestR = -1;
            for (uint i = 0; i < 4; i++)
            {
                Native.XINPUT_STATE st;
                uint r;
                try { r = Native.XInputGetState(i, out st); }
                catch { break; }
                if (r != 0) continue;
                s.Any = true;
                var g = st.Gamepad;
                s.Buttons |= (ushort)(g.wButtons & 0xF3FF);
                double lx = Norm(g.sThumbLX), ly = Norm(g.sThumbLY), rx = Norm(g.sThumbRX), ry = Norm(g.sThumbRY);
                double ml = lx * lx + ly * ly, mr = rx * rx + ry * ry;
                if (ml > bestL) { bestL = ml; s.LX = lx; s.LY = ly; }
                if (mr > bestR) { bestR = mr; s.RX = rx; s.RY = ry; }
                s.LT = Math.Max(s.LT, g.bLeftTrigger / 255.0);
                s.RT = Math.Max(s.RT, g.bRightTrigger / 255.0);
            }
            if (keyboardControls && (standalone || gameFg))
            {
                if (KeyDown(0x26)) s.Buttons |= UP;
                if (KeyDown(0x28)) s.Buttons |= DOWN;
                if (KeyDown(0x25)) s.Buttons |= LEFT;
                if (KeyDown(0x27)) s.Buttons |= RIGHT;
                if (KeyDown(0x0D)) s.Buttons |= A;
                if (KeyDown(0x08)) s.Buttons |= B;
                if (KeyDown('X')) s.Buttons |= X;
                if (KeyDown('Y')) s.Buttons |= Y;
                if (KeyDown('Q')) s.Buttons |= LB;
                if (KeyDown('E')) s.Buttons |= RB;
                if (KeyDown('Z')) s.Buttons |= LT;
                if (KeyDown('C')) s.Buttons |= RT;
                if (KeyDown('R')) s.Buttons |= R3;
                if (KeyDown('F')) s.Buttons |= L3;
                if (KeyDown(0x70)) s.Buttons |= START;
                if (KeyDown(0x1B)) s.Buttons |= BACK;
                double kx = (KeyDown('D') ? 1 : 0) - (KeyDown('A') ? 1 : 0), ky = (KeyDown('W') ? 1 : 0) - (KeyDown('S') ? 1 : 0);
                if (kx != 0 || ky != 0) { s.LX = kx; s.LY = ky; }
                double jx = (KeyDown('L') ? 1 : 0) - (KeyDown('J') ? 1 : 0), jy = (KeyDown('I') ? 1 : 0) - (KeyDown('K') ? 1 : 0);
                if (jx != 0 || jy != 0) { s.RX = jx; s.RY = jy; }
            }
            if (s.LT > 0.55) s.Buttons |= LT;
            if (s.RT > 0.55) s.Buttons |= RT;
            return s;
        }

        int RepeatDir(ushort dirs, long now)
        {
            dirs &= 0x000F;
            if (dirs == 0) { repDir = 0; return 0; }
            int d = (dirs & UP) != 0 ? UP : (dirs & DOWN) != 0 ? DOWN : (dirs & LEFT) != 0 ? LEFT : RIGHT;
            if (d != repDir) { repDir = d; repNext = now + 380; return d; }
            if (now >= repNext) { repNext = now + 85; return d; }
            return 0;
        }

        // press that repeats while it is held
        bool Rep(ushort bit, ushort eff, ushort pressed, long now, int first, int every)
        {
            if ((pressed & bit) != 0) { btnRepeat[bit] = now + first; return true; }
            if ((eff & bit) == 0) { btnRepeat.Remove(bit); return false; }
            long next;
            if (btnRepeat.TryGetValue(bit, out next) && now >= next) { btnRepeat[bit] = now + every; return true; }
            return false;
        }

        // ======================================================= app closed
        void TickClosed(long now, PadSnapshot p)
        {
            if (reopenPhoneAt != 0 && now >= reopenPhoneAt)
            {
                // the walking mode ended because the phone asked for the app: Stremio goes to the phone
                reopenPhoneAt = 0;
                Log.W("opening on the phone (Stremio was playing on the TV)");
                Open(phoneMode);
                return;
            }
            if (shm != null)
            {
                int seq = shm.Get(Shared.OPENSEQ);
                if (seq != lastOpenSeq)
                {
                    lastOpenSeq = seq;
                    int m = shm.Get(Shared.OPENMODE);
                    Log.W("the game asked to open the app (mode {0})", m == 1 ? "TV" : "phone");
                    Open(m == 1 ? PhoneMode.TV : phoneMode);
                    return;
                }
            }
            bool k = pcKey != 0 && KeyDown(pcKey);
            if (k && !prevPcKey && (gameFg || standalone)) { prevPcKey = k; Open(phoneMode); return; }
            prevPcKey = k;

            // Global shortcut on the controller. Normally the DLL inside the game is the one that sees it
            // (and it also hides the buttons from the game); if its hook is not active, the app looks for
            // it on its own.
            if (shm != null)
            {
                int calls = shm.Get(Shared.HOOKCALLS);
                if (calls != lastHookCalls) { lastHookCalls = calls; lastHookChange = now; }
            }
            bool hookAlive = shm != null && now - lastHookChange < 3000;
            bool combo = comboMask != 0 && (p.Buttons & comboMask) == comboMask;
            if (!combo) comboLatch = false;
            // only with the phone up: in the rest of the game L3 + R3 already does something else
            else if (!comboLatch && !hookAlive &&
                     (standalone || (gameFg && shm != null && shm.Get(Shared.PHONEOPEN) != 0)))
            {
                comboLatch = true;
                Log.W("global shortcut seen by the app (the DLL's hook is not active)");
                Open(phoneMode);
                return;
            }

            if (!welcomed && !standalone && gameFg && now - startedAt > 40000)
            {
                welcomed = true;
                string key = cfg.S("Controls", "PCKey", "F2").ToUpperInvariant();
                Toast(T.S("Stremio is ready on the phone • " + comboName + " (or " + key + ") opens the app",
                    "Stremio no celular pronto • " + comboName + " (ou " + key + ") abre o app"), 7000);
            }
        }

        // ======================================================== app open
        public void Open(PhoneMode m)
        {
            if (open || exiting) return;
            if (!allow2D && (t3d == null || (!standalone && t3d.Get(FrameShare.T_DLLON) == 0 && t3d.Get(FrameShare.T_GPUON) == 0)))
            {
                Log.W("the app did not open: the 3D screen is off and Allow2D=0");
                string log = Program.Name + "\\logs\\dll.log";
                Toast(T.S("Stremio: the 3D screen did not start (see " + log + ")",
                    "Stremio: a tela 3D não ligou neste jogo (veja " + log + ")"), 5000);
                return;
            }
            if (!standalone && gameRect.Width < 100) UpdateGame();
            open = true;
            hiddenByFocus = false;
            mode = m;
            if (m != PhoneMode.TV) phoneMode = m;
            phone.Mode = m;
            present3D = false;
            pending3D = false;
            if (t3d != null && (standalone || t3d.Get(FrameShare.T_DLLON) != 0 || t3d.Get(FrameShare.T_GPUON) != 0))
            {
                // asks the DLL for a screen in the game (the phone or the console); the app stays out of sight
                // until it answers
                lastTgtSeq = t3d.Get(FrameShare.T_TGTSEQ);
                lastCloseReq = t3d.Get(FrameShare.T_CLOSEREQ);
                t3d.Set(FrameShare.T_MODE, m == PhoneMode.TV ? 1 : 0);
                t3d.Set(FrameShare.T_WANT, 1);
                pending3D = true;
                pending3DUntil = clock.ElapsedMilliseconds + 900;
            }
            else ShowPhone2D(true);
            if (shm != null) shm.Set(Shared.APPOPEN, 1);
            var pad = ReadPads();
            ignoreMask = pad.Buttons;
            prevEff = 0;
            aDown = false;
            CursorActivity();
            SetFastTimer(true);
            dockShown = false;
            tvShown = false;
            HideOverlay(dockWin);
            HideOverlay(tvWin);

            if (shm != null) lastOpenSeq = shm.Get(Shared.OPENSEQ);
            if (!browser.Ready && !browser.Starting && !browser.Failed)
            {
                browser.Start(wantMpv, stremioDir, webUrl, startServer ? server : null);
            }
            else
            {
                browser.Layout();
                SendCursor(true);
            }
            ducker.Duck(gameVolume);
            Log.W("app open ({0})", m);
        }

        // the plain 2D phone, on top of the game
        void ShowPhone2D(bool animate)
        {
            phone.StopAnim();
            phone.Bare = false;
            phone.Mode = mode;
            var to = TargetRect(mode);
            phone.ApplyBounds(to);
            if (animate)
            {
                var g = Game;
                var from = new Rectangle(to.X, g.Bottom + 8, to.Width, to.Height);
                phone.Bounds = from;
                phone.Show();
                Native.KeepOnTop(phone.Handle);
                phone.Animate(from, to, 260, false, null);
            }
            else
            {
                phone.Show();
                Native.KeepOnTop(phone.Handle);
            }
        }

        public void Close()
        {
            if (!open) return;
            if (walking) LeaveWalk(false, "app closed");
            if (cinema)
            {
                // the window goes away with the app; the player leaves full screen for the next time
                cinema = false;
                browser.ExitWebFullscreen();
                Log.W("full screen: over (app closed)");
            }
            open = false;
            backArmAt = 0;
            rbDownAt = 0;
            if (t3d != null) t3d.Set(FrameShare.T_WANT, 0);
            if (shm != null)
            {
                shm.Set(Shared.APPOPEN, 0);
                lastOpenSeq = shm.Get(Shared.OPENSEQ);
            }
            comboLatch = true;
            if (aDown) { aDown = false; browser.Mouse("mouseReleased", curX, curY, false, 1); }
            if (kbOpen) CloseKeyboard(true);
            if (menuOn) ShowMenu(false);
            if (pauseOnClose) browser.PauseMedia();
            ducker.Restore();
            SetFastTimer(false);
            if (present3D || pending3D)
            {
                // it was inside the game (or still deciding): just hide it
                present3D = false;
                pending3D = false;
                phone.Hide();
                phone.Bare = false;
                if (standalone) ExitAll();
                Log.W("app closed");
                return;
            }
            var from = phone.Bounds;
            var to = new Rectangle(from.X, Game.Bottom + 8, from.Width, from.Height);
            phone.Animate(from, to, 200, false, delegate
            {
                if (!open) phone.Hide();
                if (standalone && !open) ExitAll();
            });
            Log.W("app closed");
        }

        // ------------------------------------------------------------ 3D screen
        void UpdateT3d(long now)
        {
            int seq = t3d.Get(FrameShare.T_TGTSEQ), tw = t3d.Get(FrameShare.T_TGTW), th = t3d.Get(FrameShare.T_TGTH);
            int creq = t3d.Get(FrameShare.T_CLOSEREQ);
            if (creq != lastCloseReq)
            {
                lastCloseReq = creq;
                Log.W("the DLL asked to close the app (the phone was put away)");
                Close();
                return;
            }
            if (pending3D)
            {
                if (tw > 0 && th > 0)
                {
                    pending3D = false;
                    lastTgtSeq = seq;
                    ModeForTarget(tw, th);
                    Enter3D(tw, th);
                    AnnounceTarget(tw, th);
                }
                else if (now >= pending3DUntil)
                {
                    lastTgtSeq = seq;
                    if (!allow2D)
                    {
                        Log.W("screen 3D: the game is not playing any video; the app did not open");
                        Toast(T.S("The game is not playing any video. Open Stremio from the phone or from the TV's console",
                            "Nenhum vídeo do jogo tocando. Abra o Stremio pelo celular ou pelo console da TV"), 6500);
                        Close(); // pending3D still on: just hide it
                        return;
                    }
                    pending3D = false;
                    ShowPhone2D(true);
                    Log.W("screen 3D: the game is not playing any video; app in 2D");
                    Toast(T.S("The game is not playing any video now: Stremio in 2D • LB+RB looks again",
                        "Nenhum vídeo do jogo tocando agora: Stremio em 2D • LB+RB procura de novo"), 4500);
                }
                return;
            }
            if (seq != lastTgtSeq)
            {
                lastTgtSeq = seq;
                if (tw > 0 && th > 0)
                {
                    ModeForTarget(tw, th);
                    Enter3D(tw, th);
                    AnnounceTarget(tw, th);
                }
                else if (present3D)
                {
                    if (!allow2D)
                    {
                        Log.W("screen 3D: the game's video stopped; app closed");
                        Toast(T.S("The game's video stopped. Open Stremio again from the phone or from the TV's console",
                            "O vídeo do jogo parou. Abra o Stremio de novo pelo celular ou pelo console da TV"), 5500);
                        Close(); // present3D still on: just hide it
                        return;
                    }
                    Leave3D();
                    Toast(T.S("Stremio in 2D • LB+RB looks for a video of the game", "Stremio em 2D • LB+RB procura um vídeo do jogo"), 3500);
                }
                else Toast(T.S("The game is not playing any video now • LB+RB looks again", "Nenhum vídeo do jogo tocando agora • LB+RB procura de novo"), 3000);
            }
            // in full screen the TV keeps the last frame (the window is covering the game)
            if (present3D && !cinema && !phone.Animating && now - lastCap >= 1000 / t3dFps - 2)
            {
                lastCap = now;
                if (!t3d.Capture(phone.Handle, phone.Width, phone.Height, cap3Rot) && !capFailLogged)
                {
                    capFailLogged = true;
                    Log.W("screen 3D: copying the window failed ({0}x{1})", phone.Width, phone.Height);
                }
            }
        }

        // wide target (TV) -> TV mode; tall target (phone) -> upright phone
        void ModeForTarget(int tw, int th)
        {
            PhoneMode m = tw >= th ? (mode == PhoneMode.Portrait ? PhoneMode.TV : mode) : PhoneMode.Portrait;
            if (m == mode) return;
            mode = m;
            if (m != PhoneMode.TV) phoneMode = m;
            autoRotated = false;
            Log.W("mode {0} (from the shape of the game's screen)", m);
        }

        void AnnounceTarget(int tw, int th)
        {
            int idx = t3d.Get(FrameShare.T_TGTIDX), n = Math.Max(idx, t3d.Get(FrameShare.T_NPLAYERS));
            Log.W("screen 3D: inside the game at {0}x{1} ({2} of {3})", tw, th, idx, n);
            if (OnConsole)
                Toast(T.S("Start: options • B on the home page: back to the games • RB + B: keep it playing on the TV",
                    "Start: opções • B no início: voltar aos jogos • RB + B: deixar passando na TV"), 6000);
            else if (t3d.Get(FrameShare.T_MODE) == 0 && t3d.Get(FrameShare.T_GPUON) != 0)
                Toast(T.S("Start: options • Y rotates the phone • View closes", "Start: opções • Y gira o celular • View fecha"), 4500);
            else
                Toast(T.S("Stremio on the game's screen (video " + idx + " of " + n + ") • LB+RB switches • View closes",
                    "Stremio na tela do jogo (vídeo " + idx + " de " + n + ") • LB+RB troca • View fecha"), 4500);
        }

        // Keeps the app out of sight, without a frame, with the shape of the game's screen; if the
        // orientation is different (rotated phone) the DLL turns the image.
        void Enter3D(int tw, int th)
        {
            bool was = present3D;
            present3D = true;
            phone.StopAnim();
            bool tgtLand = tw >= th, capLand = mode != PhoneMode.Portrait;
            cap3Rot = tgtLand == capLand ? 0 : 1;
            double a = (double)tw / th, ca = cap3Rot == 0 ? a : 1 / a;
            int L = (int)Clamp(Math.Max(tw, th), 640, t3dMaxRes);
            int cw, ch;
            if (ca >= 1) { cw = L; ch = (int)Math.Round(L / ca); }
            else { ch = L; cw = (int)Math.Round(L * ca); }
            // Windows does not let a window be larger than the screen (MaxWindowTrackSize)
            var mt = SystemInformation.MaxWindowTrackSize;
            double fit = Math.Min(1.0, Math.Min((mt.Width - 8) / (double)cw, (mt.Height - 8) / (double)ch));
            if (fit < 1)
            {
                cw = (int)(cw * fit);
                ch = (int)(ch * fit);
            }
            cw = Math.Max(160, cw & ~1);
            ch = Math.Max(160, ch & ~1);
            while ((long)cw * ch * 4 > FrameShare.BUF || cw > 1920 || ch > 1920)
            {
                cw = (cw * 9 / 10) & ~1;
                ch = (ch * 9 / 10) & ~1;
            }
            if (!was)
            {
                pendingRemap = true;
                remapX = curX / Math.Max(1, vw);
                remapY = curY / Math.Max(1, vh);
            }
            var vs = SystemInformation.VirtualScreen;
            var away = new Rectangle(vs.Right + 200, vs.Top + 40, cw, ch);
            phone.Bare = true;
            phone.Mode = mode;
            if (cinema) cinemaBack = away; // in full screen: it comes back here when that ends
            else phone.ApplyBounds(away);
            if (!phone.Visible) phone.Show();
            browser.Layout();
            SendCursor(true);
            lastCap = 0;
            capFailLogged = false;
            Log.W("screen 3D: app out of sight at {0}x{1} (rotated={2}) for a {3}x{4} screen", cw, ch, cap3Rot, tw, th);
        }

        void Leave3D()
        {
            if (cinema)
            {
                cinema = false;
                browser.ExitWebFullscreen();
                Log.W("full screen: over (the TV is no longer in use)");
            }
            present3D = false;
            pendingRemap = true;
            remapX = curX / Math.Max(1, vw);
            remapY = curY / Math.Max(1, vh);
            ShowPhone2D(false);
            browser.Layout();
            SendCursor(true);
            Log.W("screen 3D: app back to 2D");
        }

        public void TestT3d(string[] a)
        {
            if (t3d == null || a.Length == 0) { Log.W("test: screen 3D is not available"); return; }
            switch (a[0])
            {
                case "target":
                    t3d.Set(FrameShare.T_TGTW, int.Parse(a[1], CultureInfo.InvariantCulture));
                    t3d.Set(FrameShare.T_TGTH, int.Parse(a[2], CultureInfo.InvariantCulture));
                    t3d.Set(FrameShare.T_TGTIDX, 1);
                    t3d.Set(FrameShare.T_NPLAYERS, 1);
                    t3d.Set(FrameShare.T_TGTSEQ, t3d.Get(FrameShare.T_TGTSEQ) + 1);
                    break;
                case "none":
                    t3d.Set(FrameShare.T_TGTW, 0);
                    t3d.Set(FrameShare.T_TGTH, 0);
                    t3d.Set(FrameShare.T_TGTSEQ, t3d.Get(FrameShare.T_TGTSEQ) + 1);
                    break;
                case "save":
                    t3d.SaveFront(Path.Combine(Program.AppDir, "logs", (a.Length > 1 ? a[1] : "screen3d") + ".png"));
                    break;
            }
        }

        void TickOpen(long now, double dt, PadSnapshot p)
        {
            if (t3d != null)
            {
                UpdateT3d(now);
                if (!open) return;
            }
            if (walking)
            {
                // the app keeps sending the image to the TV; the controller belongs to the game
                TickWalk(now);
                return;
            }
            if (!standalone && !gameFg)
            {
                // the game lost the focus (Alt+Tab): full screen gets out of the way
                if (cinema) ExitCinema(true, "the game lost the focus");
                // on the 3D screen the window is already out of sight: keep copying
                if (!present3D && !pending3D && phone.Visible && !phone.Animating) { phone.Hide(); hiddenByFocus = true; }
                return;
            }
            if (hiddenByFocus && !present3D && !pending3D)
            {
                hiddenByFocus = false;
                phone.ApplyBounds(TargetRect(mode));
                phone.Show();
                Native.KeepOnTop(phone.Handle);
                browser.Layout();
            }
            if (blurAt != 0 && now >= blurAt)
            {
                blurAt = 0;
                browser.PostPage("{\"sp\":\"blur\"}");
            }
            HandleInput(now, dt, p);
        }

        void HandleInput(long now, double dt, PadSnapshot p)
        {
            ushort b = p.Buttons;
            ignoreMask &= b;
            ushort eff = (ushort)(b & ~ignoreMask);
            ushort pressed = (ushort)(eff & ~prevEff);
            ushort released = (ushort)(~eff & prevEff);
            prevEff = eff;

            if ((pressed & BACK) != 0) { Close(); return; }
            if ((eff & (L3 | R3)) == (L3 | R3) && (pressed & (L3 | R3)) != 0) { r3Pending = false; Close(); return; }
            if (aDown && (released & A) != 0)
            {
                aDown = false;
                FlushMove(now);
                browser.Mouse("mouseReleased", curX, curY, false, 1);
                SendCursor(true);
            }
            // RB + B on the console: Stremio keeps playing on the TV and the game gets the controller back
            if (OnConsole && (eff & RB) != 0 && (pressed & B) != 0)
            {
                ignoreMask |= (ushort)(RB | B);
                rbDownAt = 0;
                rbRepeating = false;
                btnRepeat.Remove(RB);
                EnterWalk(now);
                return;
            }
            if (phone.Animating || !browser.Ready) return;

            if (menuOn) { MenuInput(now, eff, pressed, p); return; }
            if (kbOpen) { KeyboardInput(now, eff, pressed, p); return; }

            if ((pressed & START) != 0) { ShowMenu(true); return; }
            MoveCursor(dt, p, (eff & L3) != 0);
            if ((pressed & A) != 0)
            {
                navAnim = false;
                calibAt = 0;
                FlushMove(now);
                aDown = true;
                CursorActivity();
                browser.Mouse("mousePressed", curX, curY, true, 1);
                SendCursor(true);
            }
            if ((pressed & B) != 0)
            {
                // in full screen B only leaves it (the video goes on, back on the TV)
                if (cinema) ExitCinema(true, "B");
                // B goes back one page; on Stremio's home page, B twice leaves (on the console: back to the games)
                else if (browser.GoBack()) backArmAt = 0;
                else BackAtTop(now);
            }
            if ((pressed & X) != 0) browser.Key(" ", "Space", 32, " ");
            if ((pressed & Y) != 0) Rotate();
            if (VideoMode && (eff & (LB | RB)) == (LB | RB) && (pressed & (LB | RB)) != 0)
            {
                // LB+RB: next video of the game (after the last one, back to 2D)
                ignoreMask |= (ushort)(LB | RB);
                btnRepeat.Remove(LB);
                btnRepeat.Remove(RB);
                if (standalone || t3d.Get(FrameShare.T_DLLON) != 0)
                {
                    t3d.Set(FrameShare.T_CYCLE, t3d.Get(FrameShare.T_CYCLE) + 1);
                    Toast(T.S("Looking for another video of the game...", "Procurando outro vídeo do jogo..."), 1500);
                }
                else Toast(T.S("The 3D screen is not available (see logs\\dll.log)", "Tela 3D indisponível (veja logs\\dll.log)"), 3000);
                return;
            }
            if (Rep(LB, eff, pressed, now, 450, 160)) browser.Key("ArrowLeft", "ArrowLeft", 37, null);
            if (OnConsole) ConsoleRb(now, eff, pressed, released);
            else if (Rep(RB, eff, pressed, now, 450, 160)) browser.Key("ArrowRight", "ArrowRight", 39, null);
            if (Rep(LT, eff, pressed, now, 350, 110)) browser.Key("ArrowDown", "ArrowDown", 40, null);
            if (Rep(RT, eff, pressed, now, 350, 110)) browser.Key("ArrowUp", "ArrowUp", 38, null);
            if (!OnConsole)
            {
                // on the TV, Stremio always has the shape of a TV
                if ((pressed & R3) != 0) r3Pending = true;
                if ((eff & L3) != 0 && (eff & R3) != 0) r3Pending = false;
                if ((released & R3) != 0 && r3Pending) { r3Pending = false; ToggleTv(); }
            }

            int d = RepeatDir(eff, now);
            if (d != 0) RequestNav(d);
            Scroll(dt, p, now);
            StepNav(now);
            FlushCursor(now);
        }

        // the app is on the TV's console (opened from the "Stremio" tile or with the shortcut)
        bool OnConsole
        {
            get { return open && mode == PhoneMode.TV && t3d != null && t3d.Get(FrameShare.T_MODE) == 1 && (present3D || pending3D); }
        }

        // the app drawn inside a video of the game (fallback mode): LB+RB switches videos
        bool VideoMode
        {
            get { return t3d != null && !OnConsole && !(t3d.Get(FrameShare.T_MODE) == 0 && t3d.Get(FrameShare.T_GPUON) != 0); }
        }

        // RB on the console: a tap seeks forward (on release); holding repeats; RB + B turns the walking mode on
        void ConsoleRb(long now, ushort eff, ushort pressed, ushort released)
        {
            if ((pressed & RB) != 0) { rbDownAt = now; rbRepeating = false; }
            if (rbDownAt == 0) return;
            if ((released & RB) != 0 || (eff & RB) == 0)
            {
                if ((released & RB) != 0 && !rbRepeating) browser.Key("ArrowRight", "ArrowRight", 39, null);
                rbDownAt = 0;
                rbRepeating = false;
                return;
            }
            if (!rbRepeating && now - rbDownAt >= 650) { rbRepeating = true; rbNext = now; }
            if (rbRepeating && now >= rbNext)
            {
                browser.Key("ArrowRight", "ArrowRight", 39, null);
                rbNext = now + 160;
            }
        }

        // B with no page to go back to: the first one warns, the second one (within 2.5 s) leaves
        void BackAtTop(long now)
        {
            if (backArmAt != 0 && now - backArmAt < 2500)
            {
                backArmAt = 0;
                Log.W("B on Stremio's home page: {0}", OnConsole ? "back to the console's games" : "closing the app");
                Close();
                return;
            }
            backArmAt = now;
            Toast(OnConsole ? T.S("Press B again to go back to the console's games", "Aperte B de novo para voltar aos jogos do console")
                : T.S("Press B again to close Stremio", "Aperte B de novo para fechar o Stremio"), 2500);
        }

        // ------------------------------------------------------- menu (Start)
        void ShowMenu(bool show)
        {
            if (show)
            {
                menuSel = 0;
                menuActs = OnConsole ? new[] { "back", "exit", "walk" } : new[] { "back", "exit" };
                if (aDown) { aDown = false; browser.Mouse("mouseReleased", curX, curY, false, 1); }
                navAnim = false;
            }
            menuOn = show;
            SendMenu();
            SendCursor(true);
        }

        void SendMenu()
        {
            var items = new List<string>();
            foreach (string act in menuActs)
            {
                string label, hint;
                switch (act)
                {
                    case "exit":
                        label = OnConsole ? T.S("Back to the console's games", "Voltar aos jogos do console") : T.S("Close Stremio", "Fechar o Stremio");
                        hint = "View";
                        break;
                    case "walk":
                        label = T.S("Keep it playing on the TV and walk away", "Deixar passando na TV e sair andando");
                        hint = "RB + B";
                        break;
                    default:
                        label = T.S("Stay in Stremio", "Continuar no Stremio");
                        hint = "B";
                        break;
                }
                items.Add("[" + Json.Str(label) + "," + Json.Str(hint) + "]");
            }
            browser.PostPage("{\"sp\":\"menu\",\"show\":" + Json.Bool(menuOn) + ",\"sel\":" + menuSel.ToString(CultureInfo.InvariantCulture) +
                ",\"items\":[" + string.Join(",", items.ToArray()) + "]}");
        }

        void MenuInput(long now, ushort eff, ushort pressed, PadSnapshot p)
        {
            ushort dirs = (ushort)(eff & 0x000F);
            if (Math.Abs(p.LY) > 0.6 && Math.Abs(p.LY) >= Math.Abs(p.LX)) dirs |= p.LY > 0 ? UP : DOWN;
            int d = RepeatDir(dirs, now), n = menuActs.Length;
            if (d == UP || d == LEFT) { menuSel = (menuSel + n - 1) % n; SendMenu(); }
            else if (d == DOWN || d == RIGHT) { menuSel = (menuSel + 1) % n; SendMenu(); }
            if ((pressed & A) != 0)
            {
                string act = menuActs[Math.Max(0, Math.Min(n - 1, menuSel))];
                ShowMenu(false);
                Log.W("menu: {0}", act);
                if (act == "exit") Close();
                else if (act == "walk") EnterWalk(now);
                return;
            }
            if ((pressed & (B | START)) != 0) ShowMenu(false);
        }

        // ------------------------------------------------------ walking mode
        void EnterWalk(long now)
        {
            if (!open || walking || !OnConsole || !present3D) return;
            if (cinema) ExitCinema(true, "walking mode");
            if (menuOn) ShowMenu(false);
            if (kbOpen) CloseKeyboard(true);
            if (aDown) { aDown = false; browser.Mouse("mouseReleased", curX, curY, false, 1); }
            navAnim = false;
            backArmAt = 0;
            walking = true;
            walkSince = now;
            walkOffSince = 0;
            walkOffLong = false;
            if (shm != null)
            {
                lastWalkReq = shm.Get(Shared.WALKREQ);
                lastOpenSeq = shm.Get(Shared.OPENSEQ);
                shm.Set(Shared.WALK, 1);
            }
            ducker.Restore();
            SendCursor(true);
            Toast(T.S("Stremio keeps playing on the TV • RB + B again to stop", "O Stremio continua na TV • RB + B de novo para parar"), 5000);
            Log.W("walking mode: Stremio stays on the TV and the game gets the controller back");
        }

        void LeaveWalk(bool resume, string why)
        {
            if (!walking) return;
            walking = false;
            if (shm != null) shm.Set(Shared.WALK, 0);
            Log.W("walking mode: over ({0})", why);
            if (!resume) return;
            var pad = ReadPads();
            ignoreMask = pad.Buttons;
            prevEff = 0;
            btnRepeat.Clear();
            ducker.Duck(gameVolume);
            CursorActivity();
            SendCursor(true);
            Toast(T.S("You are controlling Stremio again • B on the home page goes back to the games", "Stremio no controle de novo • B no início volta aos jogos"), 3500);
        }

        void TickWalk(long now)
        {
            if (shm == null) return;
            bool tv = shm.Get(Shared.TVACTIVE) != 0;
            // the TV in use is showing the console (on the channels the DLL closes the app)
            bool console = tv && shm.Get(Shared.TVCONSOLE) != 0;
            int req = shm.Get(Shared.WALKREQ);
            if (req != lastWalkReq)
            {
                // RB + B again: on the TV's console it takes control back; away from it (or on the channels) it stops Stremio
                lastWalkReq = req;
                if (console) LeaveWalk(true, "RB + B with the console on the TV");
                else
                {
                    LeaveWalk(false, tv ? "RB + B with the TV on the channels" : "RB + B away from the TV");
                    Close();
                }
                return;
            }
            int seq = shm.Get(Shared.OPENSEQ);
            if (seq != lastOpenSeq)
            {
                lastOpenSeq = seq;
                if (shm.Get(Shared.OPENMODE) == 1)
                {
                    LeaveWalk(true, "the game asked to open the app on the TV");
                    return;
                }
                // the player asked for Stremio on the phone: it leaves the TV and opens on the phone
                LeaveWalk(false, "the game asked to open the app on the phone");
                Close();
                reopenPhoneAt = now + 350;
                return;
            }
            // the player left the TV (the console was not in use) and then came back: with the console on
            // screen, Stremio is controlled again (View, or B on the home page, goes back to the games)
            if (!tv)
            {
                if (walkOffSince == 0) walkOffSince = now;
                if (now - walkOffSince >= 1500) walkOffLong = true;
            }
            else
            {
                walkOffSince = 0;
                if (walkOffLong && console) LeaveWalk(true, "the player is back at the TV's console");
            }
        }

        // ------------------------------------------------- full screen (the TV's console)
        void EnterCinema()
        {
            if (cinema || !cinemaCfg || walking || !open || !present3D || (!standalone && !gameFg)) return;
            cinema = true;
            cinemaBack = phone.Bounds;
            pendingRemap = true;
            remapX = curX / Math.Max(1, vw);
            remapY = curY / Math.Max(1, vh);
            var g = Game;
            phone.StopAnim();
            phone.ApplyBounds(g);
            if (!phone.Visible) phone.Show();
            Native.KeepOnTop(phone.Handle);
            browser.Layout();
            CursorActivity();
            SendCursor(true);
            Toast(T.S("Full screen • B goes back to the TV", "Tela cheia • B volta para a TV"), 2500);
            Log.W("full screen: the app covers the game's screen ({0})", g);
        }

        void ExitCinema(bool tellWeb, string why)
        {
            if (!cinema) return;
            cinema = false;
            pendingRemap = true;
            remapX = curX / Math.Max(1, vw);
            remapY = curY / Math.Max(1, vh);
            if (tellWeb) browser.ExitWebFullscreen();
            if (open && present3D && cinemaBack.Width > 0)
            {
                phone.ApplyBounds(cinemaBack); // out of sight again: the image goes back to the TV
                browser.Layout();
            }
            lastCap = 0;
            SendCursor(true);
            Log.W("full screen: over ({0}); the app goes back to the TV", why);
        }

        // ------------------------------------------------------------ cursor
        void ClampCursor()
        {
            curX = Clamp(curX, 1, Math.Max(2, vw - 2));
            curY = Clamp(curY, 1, Math.Max(2, vh - 2));
        }

        void MoveCursor(double dt, PadSnapshot p, bool slow)
        {
            double lx = p.LX, ly = -p.LY;
            double mag = Math.Sqrt(lx * lx + ly * ly);
            const double dz = 0.18;
            if (mag <= dz) return;
            double m = Math.Min(1.0, (mag - dz) / (1 - dz));
            double speed = (vw + vh) * 0.55 * cursorSpeed * (0.07 + 0.93 * m * m) * (slow ? 0.35 : 1.0);
            navAnim = false;
            CursorActivity();
            curX += lx / mag * speed * dt;
            curY += ly / mag * speed * dt;
            ClampCursor();
            curDirty = true;
            moveDirty = true;
        }

        void SendCursor(bool force)
        {
            bool on = open && !kbOpen && !menuOn && !walking;
            bool idle = CursorIdle();
            browser.PostPage("{\"sp\":\"cur\",\"x\":" + Json.Num(Math.Round(curX, 1)) + ",\"y\":" + Json.Num(Math.Round(curY, 1)) +
                ",\"on\":" + Json.Bool(on) + ",\"down\":" + Json.Bool(aDown) + ",\"idle\":" + Json.Bool(idle) + "}");
            lastCurSent = clock.ElapsedMilliseconds;
            curDirty = false;
            lastSentCursorOn = on;
            curIdleSent = idle;
        }

        // a cursor that has not moved for [Controls] HideCursorAfter seconds hides (0 = never) until it moves
        bool CursorIdle()
        {
            return cursorHideMs > 0 && !aDown && !navAnim && clock.ElapsedMilliseconds - lastCurActivity >= cursorHideMs;
        }

        void CursorActivity()
        {
            lastCurActivity = clock.ElapsedMilliseconds;
            if (curIdleSent) curDirty = true;
        }

        void FlushMove(long now)
        {
            if (!moveDirty) return;
            // no "real" mouse while calibrating (it would spoil the measure)
            if (calibAt != 0 && now - calibAt < 700 && !aDown) return;
            browser.Mouse("mouseMoved", curX, curY, aDown, 0);
            moveDirty = false;
            lastMoveSent = now;
        }

        void FlushCursor(long now)
        {
            if (!curDirty && CursorIdle() != curIdleSent) curDirty = true;
            if (curDirty && now - lastCurSent >= 15) SendCursor(false);
            if (moveDirty && now - lastMoveSent >= (aDown ? 16 : 33)) FlushMove(now);
        }

        void Scroll(double dt, PadSnapshot p, long now)
        {
            double rx = p.RX, ry = p.RY;
            double mag = Math.Sqrt(rx * rx + ry * ry);
            const double dz = 0.2;
            if (mag > dz)
            {
                double m = Math.Min(1.0, (mag - dz) / (1 - dz));
                double sp = 1500 * scrollSpeed * (0.15 + 0.85 * m * m);
                double sy = invertScroll ? 1 : -1;
                wheelX += rx / mag * sp * dt;
                wheelY += sy * ry / mag * sp * dt;
            }
            if (now - lastWheel >= 33 && (Math.Abs(wheelX) >= 1 || Math.Abs(wheelY) >= 1))
            {
                browser.Wheel(curX, curY, Math.Round(wheelX), Math.Round(wheelY));
                wheelX = 0;
                wheelY = 0;
                lastWheel = now;
            }
        }

        void RequestNav(int dir)
        {
            CursorActivity();
            string d = dir == UP ? "up" : dir == DOWN ? "down" : dir == LEFT ? "left" : "right";
            browser.PostPage("{\"sp\":\"nav\",\"dir\":\"" + d + "\",\"x\":" + Json.Num(Math.Round(curX, 1)) + ",\"y\":" + Json.Num(Math.Round(curY, 1)) + "}");
        }

        void StepNav(long now)
        {
            if (!navAnim) return;
            double t = Math.Min(1.0, (now - navStart) / 90.0);
            double k = 1 - Math.Pow(1 - t, 3);
            curX = navFromX + (navToX - navFromX) * k;
            curY = navFromY + (navToY - navFromY) * k;
            curDirty = true;
            if (t >= 1.0)
            {
                navAnim = false;
                moveDirty = true;
            }
        }

        // ---------------------------------------------------------- keyboard
        void KeyboardInput(long now, ushort eff, ushort pressed, PadSnapshot p)
        {
            var kb = phone.Keyboard;
            ushort dirs = (ushort)(eff & 0x000F);
            if (Math.Abs(p.LX) > 0.6 || Math.Abs(p.LY) > 0.6)
            {
                if (Math.Abs(p.LX) > Math.Abs(p.LY)) dirs |= p.LX > 0 ? RIGHT : LEFT;
                else dirs |= p.LY > 0 ? UP : DOWN;
            }
            int d = RepeatDir(dirs, now);
            if (d == UP) kb.MoveSel(0, -1);
            else if (d == DOWN) kb.MoveSel(0, 1);
            else if (d == LEFT) kb.MoveSel(-1, 0);
            else if (d == RIGHT) kb.MoveSel(1, 0);

            if (Rep(A, eff, pressed, now, 500, 120)) PressKey(kb.Selected);
            if (Rep(X, eff, pressed, now, 450, 70)) Backspace();
            if ((pressed & Y) != 0) kb.ToggleShift();
            if (Rep(LB, eff, pressed, now, 400, 90)) browser.Key("ArrowLeft", "ArrowLeft", 37, null);
            if (Rep(RB, eff, pressed, now, 400, 90)) browser.Key("ArrowRight", "ArrowRight", 39, null);
            if ((pressed & START) != 0) KeyboardOk();
            if ((pressed & B) != 0) CloseKeyboard(true);
        }

        void PressKey(KeyboardPanel.Key k)
        {
            var kb = phone.Keyboard;
            kb.Flash(k);
            switch (k.Act)
            {
                case KeyboardPanel.ACT_CHAR:
                    browser.InsertText(kb.Apply(k));
                    break;
                case KeyboardPanel.ACT_SPACE:
                    browser.InsertText(" ");
                    break;
                case KeyboardPanel.ACT_BACK:
                    Backspace();
                    break;
                case KeyboardPanel.ACT_SHIFT:
                    kb.ToggleShift();
                    break;
                case KeyboardPanel.ACT_LAYOUT:
                    kb.SetLayout(k.Text);
                    break;
                case KeyboardPanel.ACT_OK:
                    KeyboardOk();
                    break;
            }
        }

        void Backspace()
        {
            browser.Key("Backspace", "Backspace", 8, null);
        }

        void KeyboardOk()
        {
            browser.PostPage("{\"sp\":\"kbok\"}");
        }

        void ShowKeyboard(string kind, string value, string label)
        {
            string field = (kind ?? "") + "|" + (label ?? "");
            if (kbOpen && field == kbField)
            {
                phone.Keyboard.Value = value ?? "";
                phone.Keyboard.Invalidate();
                return;
            }
            kbField = field;
            phone.Keyboard.Reset(kind, value, label);
            if (!kbOpen)
            {
                kbOpen = true;
                if (aDown) { aDown = false; browser.Mouse("mouseReleased", curX, curY, false, 1); }
                phone.SetKeyboard(true);
                browser.Layout();
                SendCursor(true);
                Log.W("keyboard open ({0})", kind);
            }
            var t = new System.Windows.Forms.Timer { Interval = 220 };
            t.Tick += delegate { t.Stop(); t.Dispose(); browser.PostPage("{\"sp\":\"reveal\"}"); };
            t.Start();
        }

        void HideKeyboard()
        {
            if (!kbOpen) return;
            kbOpen = false;
            kbField = null;
            phone.SetKeyboard(false);
            browser.Layout();
            SendCursor(true);
        }

        void CloseKeyboard(bool blur)
        {
            HideKeyboard();
            if (blur) browser.PostPage("{\"sp\":\"blur\"}");
        }

        // ------------------------------------------------- rotation / TV mode
        void Rotate()
        {
            if (OnConsole) return; // the TV does not rotate
            if (mode == PhoneMode.TV)
            {
                Toast(T.S("In TV mode: press R3 to go back to the phone", "No modo TV: aperte R3 para voltar ao celular"), 2500);
                return;
            }
            autoRotated = false;
            SetMode(mode == PhoneMode.Portrait ? PhoneMode.Landscape : PhoneMode.Portrait);
        }

        void ToggleTv()
        {
            SetMode(mode == PhoneMode.TV ? phoneMode : PhoneMode.TV);
            Toast(mode == PhoneMode.TV ? T.S("TV mode", "Modo TV") : T.S("Phone mode", "Modo celular"), 1500);
        }

        void SetMode(PhoneMode m)
        {
            if (m == mode) return;
            if (present3D)
            {
                // inside the game: only the size/orientation of the copied image changes
                mode = m;
                if (m != PhoneMode.TV) phoneMode = m;
                pendingRemap = true;
                remapX = curX / Math.Max(1, vw);
                remapY = curY / Math.Max(1, vh);
                Enter3D(t3d.Get(FrameShare.T_TGTW), t3d.Get(FrameShare.T_TGTH));
                Log.W("mode {0}", m);
                return;
            }
            var from = phone.Bounds;
            mode = m;
            if (m != PhoneMode.TV) phoneMode = m;
            phone.Mode = m;
            var to = TargetRect(m);
            pendingRemap = true;
            remapX = curX / Math.Max(1, vw);
            remapY = curY / Math.Max(1, vh);
            phone.Animate(from, to, 300, true, delegate
            {
                browser.Layout();
                SendCursor(true);
            });
            Log.W("mode {0}", m);
        }

        public void OnWebFullscreen(bool fs)
        {
            browser.SetFullscreenState(fs);
            if (!open) return;
            if (OnConsole)
            {
                // on the TV's console the player's full screen button covers the whole screen of the game (B goes back);
                // on the phone it stays as it was (turns the phone sideways)
                if (fs) EnterCinema();
                else ExitCinema(false, "the player left full screen");
                return;
            }
            if (fs && mode == PhoneMode.Portrait)
            {
                autoRotated = true;
                SetMode(PhoneMode.Landscape);
            }
            else if (!fs && autoRotated)
            {
                autoRotated = false;
                if (mode == PhoneMode.Landscape) SetMode(PhoneMode.Portrait);
            }
        }

        public void OnPopupChanged(bool isOpen)
        {
            popupOpen = isOpen;
            if (isOpen) Toast(T.S("Window open • B closes it", "Janela aberta • B fecha"), 2500);
            var t = new System.Windows.Forms.Timer { Interval = 300 };
            t.Tick += delegate { t.Stop(); t.Dispose(); SendCursor(true); };
            t.Start();
        }

        // ------------------------------------------------- messages from the page
        public void OnPageMessage(Dictionary<string, object> d, bool fromPopup)
        {
            if (fromPopup != popupOpen) return; // only the active page
            string t = Json.Get(d, "sp");
            switch (t)
            {
                case "hello":
                    {
                        double w = Json.GetD(d, "w", vw), h = Json.GetD(d, "h", vh);
                        if (w > 10 && h > 10) { vw = w; vh = h; }
                        if (!curInit) { curInit = true; curX = vw / 2; curY = vh * 0.42; }
                        if (pendingRemap) { pendingRemap = false; curX = remapX * vw; curY = remapY * vh; }
                        ClampCursor();
                        SendCursor(true);
                        Calibrate();
                        if (menuOn) SendMenu();
                        if (!File.Exists(helpFlagPath) && open && !fromPopup && !walking)
                        {
                            // the first time: the menu with the options and the help
                            try { File.WriteAllText(helpFlagPath, "menu shown on " + DateTime.Now.ToString("s", CultureInfo.InvariantCulture)); } catch { }
                            if (!menuOn) ShowMenu(true);
                        }
                        if (pendingToast != null && !fromPopup)
                        {
                            string pt = pendingToast;
                            pendingToast = null;
                            if (open && clock.ElapsedMilliseconds < pendingToastUntil) Toast(pt, pendingToastMs);
                        }
                        break;
                    }
                case "kb":
                    if (Json.GetB(d, "open")) ShowKeyboard(Json.Get(d, "kind"), Json.Get(d, "value"), Json.Get(d, "label"));
                    else HideKeyboard();
                    break;
                case "kbval":
                    phone.Keyboard.Value = Json.Get(d, "value") ?? "";
                    phone.Keyboard.Invalidate();
                    break;
                case "navto":
                    navFromX = curX;
                    navFromY = curY;
                    navToX = Json.GetD(d, "x", curX);
                    navToY = Json.GetD(d, "y", curY);
                    navStart = clock.ElapsedMilliseconds;
                    navAnim = true;
                    break;
                case "navscroll":
                    {
                        string dir = Json.Get(d, "dir");
                        double amt = (dir == "up" || dir == "down" ? vh : vw) * 0.45;
                        double dx = dir == "left" ? -amt : dir == "right" ? amt : 0;
                        double dy = dir == "up" ? -amt : dir == "down" ? amt : 0;
                        browser.Wheel(curX, curY, dx, dy);
                        break;
                    }
                case "enter":
                    browser.Key("Enter", "Enter", 13, "\r");
                    HideKeyboard();
                    blurAt = clock.ElapsedMilliseconds + 150;
                    break;
                case "calib":
                    {
                        double cx = Json.GetD(d, "x", -1), cy = Json.GetD(d, "y", -1);
                        if (calibAt == 0 || cx <= 1 || cy <= 1)
                        {
                            if (calibAt != 0) Log.W("no answer to the click calibration; keeping factor {0}", browser.K);
                            calibAt = 0;
                            break;
                        }
                        double kx = calibX / cx, ky = calibY / cy;
                        if (Math.Abs(kx - ky) > 0.05 * Math.Max(kx, ky))
                        {
                            Log.W("the click calibration does not add up ({0:0.###} x {1:0.###}); trying again later", kx, ky);
                            calibAt = 0;
                            break;
                        }
                        double k = (kx + ky) / 2;
                        double z = browser.Zoom;
                        if (Math.Abs(k - 1) < 0.03) k = 1;
                        else if (Math.Abs(k - z) < 0.03 * z) k = z;
                        if (Math.Abs(k - browser.K) > 0.001) Log.W("click calibration: factor {0:0.###} (zoom {1:0.###})", k, z);
                        browser.K = k;
                        calibAt = 0;
                        moveDirty = true;
                        FlushMove(clock.ElapsedMilliseconds);
                        break;
                    }
                case "log":
                    Log.W("page: {0}", Json.Get(d, "msg"));
                    break;
            }
        }

        // Finds out which unit DevTools expects for the mouse coordinates: sends a move to a known
        // point and asks the page where it arrived.
        void Calibrate()
        {
            if (aDown) return;
            double z = browser.Zoom;
            calibX = Math.Round(Math.Min(vw, vw * z) * 0.6, 1);
            calibY = Math.Round(Math.Min(vh, vh * z) * 0.6, 1);
            calibAt = clock.ElapsedMilliseconds;
            browser.MouseRaw("mouseMoved", calibX, calibY, false, 0);
            var t = new System.Windows.Forms.Timer { Interval = 250 };
            t.Tick += delegate { t.Stop(); t.Dispose(); browser.PostPage("{\"sp\":\"calib\"}"); };
            t.Start();
        }

        // ============================================================ messages
        public void Toast(string text, int ms)
        {
            if (!allow2D)
            {
                // nothing in 2D over the game: the message shows up inside the app, on the 3D screen
                if (open && browser.Ready && (present3D || pending3D))
                {
                    browser.PostPage("{\"sp\":\"toast\",\"text\":" + Json.Str(text) + ",\"ms\":" + ms.ToString(CultureInfo.InvariantCulture) + "}");
                    Log.W("message (on the app's screen): {0}", text);
                }
                else if (open)
                {
                    // the page is still loading: show it when it says it is ready
                    pendingToast = text;
                    pendingToastMs = ms;
                    pendingToastUntil = clock.ElapsedMilliseconds + 9000;
                    Log.W("message (when the page loads): {0}", text);
                }
                else Log.W("message (only in the log): {0}", text);
                return;
            }
            toastText = text;
            toastUntil = clock.ElapsedMilliseconds + ms;
            toastShownAt = 0;
            Log.W("message: {0}", text);
        }

        static void HideOverlay(LayeredWindow w)
        {
            if (w != null && w.Visible) w.Hide();
        }

        void UpdateOverlays(long now)
        {
            var g = Game;
            float s = (float)Math.Max(0.6, Math.Min(2.5, g.Height / 1080.0));
            bool scaleChanged = Math.Abs(s - lastOverlayScale) > 0.01;
            lastOverlayScale = s;

            bool phoneOpen = shm != null && shm.Get(Shared.PHONEOPEN) != 0;
            bool tvActive = shm != null && shm.Get(Shared.TVACTIVE) != 0;
            bool wantDock = allow2D && !open && gameFg && phoneOpen && ctxButtonName.Length > 0;
            bool wantTv = allow2D && !open && gameFg && tvActive && !phoneOpen && ctxButtonName.Length > 0;

            if (wantDock != dockShown || (wantDock && scaleChanged))
            {
                dockShown = wantDock;
                if (wantDock)
                {
                    if (dockWin == null) dockWin = new LayeredWindow();
                    using (var bmp = OverlayArt.DockIcon(s, ctxButtonName))
                        dockWin.Present(bmp, g.X + (int)(g.Width * iconX) - bmp.Width / 2, g.Y + (int)(g.Height * iconY) - bmp.Height / 2, 255);
                }
                else HideOverlay(dockWin);
            }
            if (wantTv != tvShown || (wantTv && scaleChanged))
            {
                tvShown = wantTv;
                if (wantTv)
                {
                    if (tvWin == null) tvWin = new LayeredWindow();
                    using (var bmp = OverlayArt.Pill(ctxButtonName, T.S("Watch Stremio on the TV", "Assistir Stremio na TV"), s))
                        tvWin.Present(bmp, g.X + (g.Width - bmp.Width) / 2, g.Y + (int)(g.Height * 0.86), 255);
                }
                else HideOverlay(tvWin);
            }

            if (toastText != null)
            {
                bool visibleNow = gameFg || standalone;
                if (now >= toastUntil || !visibleNow)
                {
                    if (now >= toastUntil) toastText = null;
                    HideOverlay(toastWin);
                }
                else
                {
                    if (toastWin == null) toastWin = new LayeredWindow();
                    long left = toastUntil - now;
                    byte alpha = (byte)(left < 300 ? Math.Max(0, left * 255 / 300) : 255);
                    if (toastShownAt == 0 || left < 320)
                    {
                        using (var bmp = OverlayArt.Pill(null, toastText, s))
                            toastWin.Present(bmp, g.X + (g.Width - bmp.Width) / 2, g.Y + (int)(g.Height * 0.06), alpha);
                        if (toastShownAt == 0) toastShownAt = now;
                    }
                }
            }
        }

        // ============================================================ exit
        public void ExitAll()
        {
            if (exiting) return;
            exiting = true;
            Log.W("leaving");
            try { timer.Stop(); } catch { }
            if (timerFast) { timerFast = false; Native.timeEndPeriod(1); }
            try { ducker.Restore(); } catch { }
            try { browser.Dispose(); } catch { }
            try { server.Dispose(); } catch { }
            if (shm != null)
            {
                try { shm.Set(Shared.APPOPEN, 0); shm.Set(Shared.HOSTREADY, 0); } catch { }
            }
            if (t3d != null)
            {
                try { t3d.Set(FrameShare.T_WANT, 0); t3d.Dispose(); } catch { }
                t3d = null;
            }
            try { phone.Hide(); } catch { }
            ExitThread();
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing && !exiting)
            {
                exiting = true;
                try { ducker.Restore(); } catch { }
                try { browser.Dispose(); } catch { }
                try { server.Dispose(); } catch { }
            }
            base.Dispose(disposing);
        }
    }
}
