// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Automatic tests (only with --standalone --script file): plays the controller from a text file and
// saves pictures of the window to logs\, to test the app without the game.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text;

namespace StremioVI
{
    class TestScript
    {
        readonly App app;
        readonly List<string[]> steps = new List<string[]>();
        int idx;
        long waitUntil = -1;
        Func<bool> cond;
        long condUntil;
        ushort held, tap;
        long tapUntil, stickUntil;
        double lx, ly, rx, ry;
        bool busy;

        public TestScript(App app, string path)
        {
            this.app = app;
            foreach (string raw in File.ReadAllLines(path, Encoding.UTF8))
            {
                string line = raw.Trim();
                if (line.Length == 0 || line.StartsWith("#")) continue;
                int sp = line.IndexOf(' ');
                steps.Add(sp < 0 ? new[] { line.ToLowerInvariant(), "" } : new[] { line.Substring(0, sp).ToLowerInvariant(), line.Substring(sp + 1).Trim() });
            }
            Log.W("test script: {0} steps", steps.Count);
        }

        static double D(string s) { return double.Parse(s, NumberStyles.Float, CultureInfo.InvariantCulture); }

        long lastNow;

        bool ignoreRealPad;

        public void Apply(ref PadSnapshot p, long now)
        {
            lastNow = now;
            if (ignoreRealPad)
            {
                // only the script touches the controller (a real one plugged to the PC does not disturb the test)
                p.Buttons = 0;
                p.LX = p.LY = p.RX = p.RY = 0;
            }
            p.Buttons |= held;
            if (tap != 0)
            {
                if (now < tapUntil) p.Buttons |= tap;
                else tap = 0;
            }
            if (now < stickUntil)
            {
                if (lx != 0 || ly != 0) { p.LX = lx; p.LY = ly; }
                if (rx != 0 || ry != 0) { p.RX = rx; p.RY = ry; }
            }
            if (busy) return;
            if (cond != null)
            {
                if (!cond() && now < condUntil) return;
                cond = null;
            }
            if (waitUntil >= 0 && now < waitUntil) return;
            waitUntil = -1;
            while (idx < steps.Count && !busy && waitUntil < 0 && cond == null)
            {
                string[] s = steps[idx++];
                try { Exec(s[0], s[1], now); }
                catch (Exception ex) { Log.W("test: step '{0} {1}' failed: {2}", s[0], s[1], ex.Message); }
            }
        }

        void Exec(string cmd, string arg, long now)
        {
            string[] a = arg.Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
            switch (cmd)
            {
                case "wait":
                    waitUntil = now + (long)D(a[0]);
                    break;
                case "waitload":
                    cond = delegate { return app.PageReady; };
                    condUntil = now + (a.Length > 0 ? (long)D(a[0]) : 30000);
                    break;
                case "press":
                    {
                        int ms = a.Length > 1 ? (int)D(a[1]) : 120;
                        tap = App.ParseButtonsPublic(a[0]);
                        tapUntil = now + ms;
                        waitUntil = tapUntil + 120;
                        Log.W("test: press {0}", a[0]);
                        break;
                    }
                case "hold":
                    held |= App.ParseButtonsPublic(a[0]);
                    break;
                case "release":
                    held &= (ushort)~App.ParseButtonsPublic(a[0]);
                    break;
                case "stick":
                    {
                        double x = D(a[1]), y = D(a[2]);
                        if (a[0].ToUpperInvariant() == "L") { lx = x; ly = y; rx = 0; ry = 0; }
                        else { rx = x; ry = y; lx = 0; ly = 0; }
                        stickUntil = now + (long)D(a[3]);
                        waitUntil = stickUntil + 60;
                        break;
                    }
                case "capture":
                    app.TestCapture(arg);
                    break;
                case "capweb":
                    busy = true;
                    app.TestCaptureWeb(arg, delegate { busy = false; });
                    break;
                case "eval":
                    busy = true;
                    app.TestEval(arg, delegate (string r)
                    {
                        Log.W("test: eval {0} => {1}", arg.Length > 120 ? arg.Substring(0, 120) + "..." : arg, r);
                        busy = false;
                    });
                    break;
                case "cursorto":
                    {
                        if (arg.StartsWith("xy:"))
                        {
                            string[] xy = arg.Substring(3).Split(',');
                            app.TestCursor(D(xy[0]), D(xy[1]));
                            waitUntil = now + 120;
                            break;
                        }
                        busy = true;
                        string find = arg.StartsWith("text:")
                            ? "(function(t){var best=null,ba=1e12;document.querySelectorAll('body *').forEach(function(x){var r=x.getBoundingClientRect();" +
                              "if(r.width<2||r.height<2)return;if((x.textContent||'').indexOf(t)<0&&(x.getAttribute('placeholder')||'').indexOf(t)<0)return;" +
                              "var a=r.width*r.height;if(a<ba){ba=a;best=x;}});return best;})(" + Json.Str(arg.Substring(5)) + ")"
                            : "document.querySelector(" + Json.Str(arg) + ")";
                        string js = "(function(){var e=" + find + ";if(!e)return null;" +
                            "e.scrollIntoView({block:'nearest',inline:'nearest',behavior:'instant'});var r=e.getBoundingClientRect();" +
                            "return [r.left+r.width/2,r.top+r.height/2];})()";
                        app.TestEval(js, delegate (string r)
                        {
                            var o = Json.Parse(r) as object[];
                            if (o != null && o.Length == 2)
                            {
                                app.TestCursor(Json.ToDouble(o[0], 0), Json.ToDouble(o[1], 0));
                                Log.W("test: cursor at {0} ({1}, {2})", arg, o[0], o[1]);
                            }
                            else Log.W("test: element not found: {0}", arg);
                            busy = false;
                            waitUntil = lastNow + 120; // lets the next tick send the move
                        });
                        break;
                    }
                case "insert":
                    app.TestInsert(arg);
                    break;
                case "mpv":
                    app.TestMpv(a);
                    break;
                case "screen3d":
                    app.TestT3d(a);
                    break;
                case "log":
                    Log.W("test: {0}", arg);
                    break;
                case "shm":
                    app.TestShm((int)D(a[0]), (int)D(a[1]));
                    break;
                case "scriptonly":
                    ignoreRealPad = true;
                    Log.W("test: the real controller is ignored");
                    break;
                case "state":
                    Log.W("test: state {0} -> {1}", arg, app.TestState());
                    break;
                case "game":
                    // rectangle of the "game" in the test (full screen covers only it)
                    app.TestGameRect((int)D(a[0]), (int)D(a[1]), (int)D(a[2]), (int)D(a[3]));
                    break;
                case "fullscreen":
                    // like the player's full screen button (1), or the player leaving full screen (0)
                    app.OnWebFullscreen(a.Length > 0 && a[0] == "1");
                    break;
                case "exit":
                    Log.W("test: end of the script");
                    app.ExitAll();
                    break;
                default:
                    Log.W("test: unknown command {0}", cmd);
                    break;
            }
        }
    }
}
