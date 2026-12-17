// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Video player that uses the libmpv-2.dll of the Stremio installed on the PC and speaks the same
// protocol that the official app (stremio-shell-ng) uses with Stremio Web.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;

namespace StremioVI
{
    static class MpvApi
    {
        const string L = "libmpv-2.dll";
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr mpv_create();
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_initialize(IntPtr ctx);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern void mpv_terminate_destroy(IntPtr ctx);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_set_option_string(IntPtr ctx, byte[] name, byte[] data);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_set_property_string(IntPtr ctx, byte[] name, byte[] data);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr mpv_get_property_string(IntPtr ctx, byte[] name);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern void mpv_free(IntPtr p);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_command(IntPtr ctx, IntPtr[] args);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_command_async(IntPtr ctx, ulong ud, IntPtr[] args);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern void mpv_abort_async_command(IntPtr ctx, ulong ud);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_observe_property(IntPtr ctx, ulong ud, byte[] name, int format);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_unobserve_property(IntPtr ctx, ulong ud);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr mpv_wait_event(IntPtr ctx, double timeout);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern void mpv_wakeup(IntPtr ctx);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern IntPtr mpv_error_string(int err);
        [DllImport(L, CallingConvention = CallingConvention.Cdecl)] public static extern int mpv_request_log_messages(IntPtr ctx, byte[] minLevel);

        public static byte[] U(string s) { return Encoding.UTF8.GetBytes((s ?? "") + "\0"); }

        public static string FromUtf8(IntPtr p)
        {
            if (p == IntPtr.Zero) return null;
            int n = 0;
            while (Marshal.ReadByte(p, n) != 0) n++;
            var b = new byte[n];
            Marshal.Copy(p, b, 0, n);
            return Encoding.UTF8.GetString(b);
        }

        public static string Err(int e)
        {
            try { return FromUtf8(mpv_error_string(e)) ?? e.ToString(CultureInfo.InvariantCulture); }
            catch { return e.ToString(CultureInfo.InvariantCulture); }
        }

        public static int Run(IntPtr ctx, string[] args, bool async, ulong ud)
        {
            var ptrs = new IntPtr[args.Length + 1];
            try
            {
                for (int i = 0; i < args.Length; i++)
                {
                    byte[] b = Encoding.UTF8.GetBytes(args[i] ?? "");
                    IntPtr p = Marshal.AllocHGlobal(b.Length + 1);
                    Marshal.Copy(b, 0, p, b.Length);
                    Marshal.WriteByte(p, b.Length, 0);
                    ptrs[i] = p;
                }
                ptrs[args.Length] = IntPtr.Zero;
                return async ? mpv_command_async(ctx, ud, ptrs) : mpv_command(ctx, ptrs);
            }
            finally
            {
                for (int i = 0; i < args.Length; i++)
                    if (ptrs[i] != IntPtr.Zero) Marshal.FreeHGlobal(ptrs[i]);
            }
        }
    }

    class MpvPlayer : IDisposable
    {
        const int FMT_NONE = 0, FMT_STRING = 1, FMT_FLAG = 3, FMT_INT64 = 4, FMT_DOUBLE = 5;
        const int EV_SHUTDOWN = 1, EV_LOG_MESSAGE = 2, EV_COMMAND_REPLY = 5, EV_START_FILE = 6, EV_END_FILE = 7, EV_FILE_LOADED = 8,
            EV_VIDEO_RECONFIG = 17, EV_PLAYBACK_RESTART = 21, EV_PROPERTY_CHANGE = 22;
        const ulong UD_AUDIO_DEVICES = 1;

        static readonly string[] BoolProps = { "pause", "paused-for-cache", "seeking", "eof-reached", "keepaspect", "sub-bold" };
        static readonly string[] IntProps = { "aid", "vid", "sid" };
        static readonly string[] FpProps = { "time-pos", "mute", "volume", "duration", "sub-delay", "sub-scale", "cache-buffering-state", "demuxer-cache-time", "sub-pos", "speed", "panscan" };
        static readonly string[] JsonProps = { "track-list", "video-params", "metadata" };

        static bool libLoaded;

        IntPtr ctx;
        readonly Control ui;
        readonly IntPtr wid;
        readonly Action<string> sendArgs;
        Thread thread;
        volatile bool alive;
        int logLines;

        readonly Dictionary<string, ulong> observed = new Dictionary<string, ulong>();
        ulong nextObs = 100;
        readonly object subLock = new object();
        readonly HashSet<ulong> subInFlight = new HashSet<ulong>();
        ulong nextSub = 1000000;

        // "video ready" state, the same as in the official app
        long nextLoadId;
        long currentLoadId = -1;
        readonly Queue<long> pendingLoadIds = new Queue<long>();
        long activeLoadId = -1, fileLoadedId = -1, readySentId = -1;

        public bool HasMedia;

        public static string FindStremioDir(string configured)
        {
            var cands = new List<string>();
            if (!string.IsNullOrEmpty(configured)) cands.Add(configured);
            string la = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            cands.Add(Path.Combine(la, "Programs", "Stremio"));
            cands.Add(Path.Combine(la, "Programs", "LNV", "Stremio-5"));
            cands.Add(Path.Combine(la, "Programs", "LNV", "Stremio-4"));
            cands.Add(@"C:\Program Files\Stremio");
            cands.Add(@"C:\Program Files (x86)\Stremio");
            foreach (string c in cands)
            {
                try
                {
                    if (File.Exists(Path.Combine(c, "libmpv-2.dll")) || File.Exists(Path.Combine(c, "server.js"))) return c;
                }
                catch { }
            }
            return null;
        }

        public static MpvPlayer Create(Control ui, IntPtr wid, string stremioDir, Action<string> sendArgs, out string error)
        {
            error = null;
            try
            {
                if (!libLoaded)
                {
                    if (string.IsNullOrEmpty(stremioDir) || !File.Exists(Path.Combine(stremioDir, "libmpv-2.dll")))
                    {
                        error = "libmpv-2.dll not found (install Stremio for PC or set StremioFolder in the .ini)";
                        return null;
                    }
                    IntPtr h = Native.LoadLibraryEx(Path.Combine(stremioDir, "libmpv-2.dll"), IntPtr.Zero, Native.LOAD_WITH_ALTERED_SEARCH_PATH);
                    if (h == IntPtr.Zero)
                    {
                        error = "could not load libmpv-2.dll (error " + Marshal.GetLastWin32Error() + ")";
                        return null;
                    }
                    libLoaded = true;
                }
                var p = new MpvPlayer(ui, wid, sendArgs);
                if (!p.Init(out error)) { p.Dispose(); return null; }
                return p;
            }
            catch (Exception ex)
            {
                error = ex.Message;
                return null;
            }
        }

        MpvPlayer(Control ui, IntPtr wid, Action<string> sendArgs)
        {
            this.ui = ui;
            this.wid = wid;
            this.sendArgs = sendArgs;
        }

        void Opt(string name, string value)
        {
            int r = MpvApi.mpv_set_option_string(ctx, MpvApi.U(name), MpvApi.U(value));
            if (r < 0) Log.W("mpv: option {0}={1} refused: {2}", name, value, MpvApi.Err(r));
        }

        bool Init(out string error)
        {
            error = null;
            ctx = MpvApi.mpv_create();
            if (ctx == IntPtr.Zero) { error = "mpv_create failed"; return false; }
            Opt("wid", wid.ToInt64().ToString(CultureInfo.InvariantCulture));
            Opt("title", "Stremio");
            Opt("audio-client-name", "Stremio");
            Opt("media-controls", "no");
            Opt("audio-fallback-to-null", "yes");
            Opt("terminal", "no");
            Opt("msg-level", "all=no");
            Opt("quiet", "yes");
            Opt("hwdec", "auto");
            Opt("stream-lavf-o", "reconnect=1,reconnect_on_network_error=1,reconnect_on_http_error=%23%408,429,500,502,503,504,reconnect_delay_max=15");
            Opt("vo", "gpu-next,gpu,");
            Opt("gpu-context", "d3d11");
            Opt("d3d11-output-format", "auto");
            Opt("d3d11-output-csp", "auto");
            Opt("target-colorspace-hint", "auto");
            Opt("target-colorspace-hint-mode", "target");
            Opt("tone-mapping", "bt.2390");
            Opt("dither-depth", "auto");
            Opt("deband", "yes");
            Opt("scale", "spline36");
            Opt("cscale", "spline36");
            Opt("keep-open", "no");
            Opt("loop-file", "no");
            Opt("input-default-bindings", "no");
            Opt("input-vo-keyboard", "no");
            Opt("input-cursor", "no");
            Opt("cursor-autohide", "no");
            Opt("osc", "no");
            Opt("focus-on", "never");
            int r = MpvApi.mpv_initialize(ctx);
            if (r < 0) { error = "mpv_initialize: " + MpvApi.Err(r); return false; }
            MpvApi.mpv_observe_property(ctx, UD_AUDIO_DEVICES, MpvApi.U("audio-device-list"), FMT_STRING);
            MpvApi.mpv_request_log_messages(ctx, MpvApi.U("warn"));
            alive = true;
            thread = new Thread(EventLoop);
            thread.IsBackground = true;
            thread.Name = "mpv-events";
            thread.Start();
            Log.W("mpv started (window 0x{0:x})", wid.ToInt64());
            return true;
        }

        // ------------------------------------------------------------ events
        void Post(Action a)
        {
            try { if (ui.IsHandleCreated && !ui.IsDisposed) ui.BeginInvoke(a); } catch { }
        }

        void EventLoop()
        {
            while (alive)
            {
                IntPtr ev = MpvApi.mpv_wait_event(ctx, 0.5);
                if (ev == IntPtr.Zero) continue;
                int id = Marshal.ReadInt32(ev, 0);
                if (id == 0) continue;
                int err = Marshal.ReadInt32(ev, 4);
                ulong ud = (ulong)Marshal.ReadInt64(ev, 8);
                IntPtr data = Marshal.ReadIntPtr(ev, 16);
                try
                {
                    switch (id)
                    {
                        case EV_SHUTDOWN:
                            alive = false;
                            break;
                        case EV_LOG_MESSAGE:
                            if (data != IntPtr.Zero && logLines < 400)
                            {
                                logLines++;
                                string pre = MpvApi.FromUtf8(Marshal.ReadIntPtr(data, 0));
                                string lvl = MpvApi.FromUtf8(Marshal.ReadIntPtr(data, 8));
                                string txt = MpvApi.FromUtf8(Marshal.ReadIntPtr(data, 16));
                                Log.W("mpv [{0}/{1}] {2}", pre, lvl, (txt ?? "").TrimEnd());
                            }
                            break;
                        case EV_COMMAND_REPLY:
                            lock (subLock) subInFlight.Remove(ud);
                            if (err < 0) Log.W("mpv: async command {0} failed: {1}", ud, MpvApi.Err(err));
                            break;
                        case EV_START_FILE:
                            Post(OnStartFile);
                            break;
                        case EV_END_FILE:
                            {
                                int reason = data != IntPtr.Zero ? Marshal.ReadInt32(data, 0) : 0;
                                int ferr = data != IntPtr.Zero ? Marshal.ReadInt32(data, 4) : 0;
                                Post(delegate { OnEndFile(reason, ferr); });
                                break;
                            }
                        case EV_FILE_LOADED:
                            Post(OnFileLoaded);
                            break;
                        case EV_VIDEO_RECONFIG:
                            Post(FixZOrder);
                            break;
                        case EV_PLAYBACK_RESTART:
                            Post(OnPlaybackRestart);
                            break;
                        case EV_PROPERTY_CHANGE:
                            {
                                string name = MpvApi.FromUtf8(Marshal.ReadIntPtr(data, 0));
                                int fmt = Marshal.ReadInt32(data, 8);
                                IntPtr p = Marshal.ReadIntPtr(data, 16);
                                if (ud == UD_AUDIO_DEVICES) { Post(CheckAudioOutput); break; }
                                string json = PropJson(name, fmt, p);
                                Post(delegate { OnProp(name, json); });
                                break;
                            }
                    }
                }
                catch (Exception ex)
                {
                    Log.W("mpv: error in event {0}: {1}", id, ex.Message);
                }
            }
        }

        static bool In(string[] arr, string s) { return Array.IndexOf(arr, s) >= 0; }

        static string PropJson(string name, int fmt, IntPtr p)
        {
            if (p == IntPtr.Zero) return "null";
            switch (fmt)
            {
                case FMT_STRING:
                    {
                        string s = MpvApi.FromUtf8(Marshal.ReadIntPtr(p));
                        if (s == null) return "null";
                        if (In(JsonProps, name))
                        {
                            string t = s.TrimStart();
                            if (t.StartsWith("{") || t.StartsWith("[")) return s;
                        }
                        return Json.Str(s);
                    }
                case FMT_FLAG: return Marshal.ReadInt32(p) != 0 ? "true" : "false";
                case FMT_INT64: return Json.Num(Marshal.ReadInt64(p));
                case FMT_DOUBLE: return Json.Num(BitConverter.Int64BitsToDouble(Marshal.ReadInt64(p)));
                default: return "null";
            }
        }

        void Send(string argsJson)
        {
            try { sendArgs(argsJson); } catch (Exception ex) { Log.W("mpv: could not send an event: {0}", ex.Message); }
        }

        void OnProp(string name, string json)
        {
            Send("[\"mpv-prop-change\",{\"name\":" + Json.Str(name) + ",\"data\":" + json + "}]");
        }

        void OnStartFile()
        {
            activeLoadId = pendingLoadIds.Count > 0 ? pendingLoadIds.Dequeue() : -1;
            fileLoadedId = -1;
        }

        void OnFileLoaded()
        {
            HasMedia = true;
            if (activeLoadId == currentLoadId) fileLoadedId = activeLoadId;
        }

        void OnPlaybackRestart()
        {
            if (currentLoadId < 0 || fileLoadedId != currentLoadId || readySentId == currentLoadId) return;
            readySentId = currentLoadId;
            SendReady(currentLoadId, true);
        }

        void OnEndFile(int reason, int err)
        {
            string r;
            switch (reason)
            {
                case 0: r = "eof"; break;
                case 2: r = "stop"; break;
                case 3: r = "quit"; break;
                case 4: r = "error"; break;
                case 5: r = "redirect"; break;
                default: r = "other"; break;
            }
            if (reason == 4) Log.W("mpv: could not play ({0})", MpvApi.Err(err));
            HasMedia = false;
            string extra = reason == 4 ? ",\"error\":{\"message\":\"Unknown error\",\"critical\":false}" : "";
            Send("[\"mpv-event-ended\",{\"reason\":\"" + r + "\"" + extra + "}]");
        }

        void SendReady(long loadId, bool ready)
        {
            Send("[\"mpv-event-video-ready\",{\"loadId\":" + loadId.ToString(CultureInfo.InvariantCulture) + ",\"ready\":" + Json.Bool(ready) + "}]");
        }

        long BeginTransition(bool loadsFile)
        {
            nextLoadId++;
            currentLoadId = nextLoadId;
            fileLoadedId = -1;
            readySentId = -1;
            if (loadsFile) pendingLoadIds.Enqueue(nextLoadId);
            return nextLoadId;
        }

        void CheckAudioOutput()
        {
            if (ctx == IntPtr.Zero) return;
            IntPtr p = MpvApi.mpv_get_property_string(ctx, MpvApi.U("current-ao"));
            string ao = MpvApi.FromUtf8(p);
            if (p != IntPtr.Zero) MpvApi.mpv_free(p);
            if (ao == "null")
            {
                Log.W("mpv: no audio output, reloading the audio");
                MpvApi.Run(ctx, new[] { "ao-reload" }, true, 1);
            }
        }

        // mpv creates the window of the video inside the phone's screen; it has to stay below the
        // browser's window (which is transparent while a video plays).
        public void FixZOrder()
        {
            try
            {
                Native.EnumChildWindows(wid, delegate (IntPtr h, IntPtr l)
                {
                    var sb = new StringBuilder(64);
                    Native.GetClassName(h, sb, 64);
                    if (sb.ToString() == "mpv")
                        Native.SetWindowPos(h, Native.HWND_BOTTOM, 0, 0, 0, 0, Native.SWP_NOMOVE | Native.SWP_NOSIZE | Native.SWP_NOACTIVATE);
                    return true;
                }, IntPtr.Zero);
            }
            catch { }
        }

        // ------------------------------------------------- messages from Stremio Web
        public void HandleWeb(string method, object param)
        {
            if (ctx == IntPtr.Zero) return;
            switch (method)
            {
                case "mpv-observe-prop":
                    Observe(param as string);
                    break;
                case "mpv-set-prop":
                    {
                        var a = param as object[];
                        if (a != null && a.Length >= 2 && a[0] is string) SetProp((string)a[0], a[1]);
                        break;
                    }
                case "mpv-command":
                    {
                        var a = param as object[];
                        if (a != null) Command(a);
                        break;
                    }
                case "mpv-set-gpu-video-processing":
                    break;
                default:
                    Log.W("mpv: method not supported {0}", method);
                    break;
            }
        }

        void Observe(string name)
        {
            if (string.IsNullOrEmpty(name)) return;
            int fmt = In(BoolProps, name) ? FMT_FLAG : In(IntProps, name) ? FMT_INT64 : In(FpProps, name) ? FMT_DOUBLE : FMT_STRING;
            ulong ud;
            if (observed.TryGetValue(name, out ud))
                MpvApi.mpv_unobserve_property(ctx, ud);   // observing again sends the first event again
            else
                ud = nextObs++;
            observed[name] = ud;
            int r = MpvApi.mpv_observe_property(ctx, ud, MpvApi.U(name), fmt);
            if (r < 0) Log.W("mpv: could not observe {0}: {1}", name, MpvApi.Err(r));
        }

        void SetProp(string name, object value)
        {
            string v = Json.ValueToMpvString(value);
            if (name == "vo")
            {
                var outs = new List<string>();
                foreach (string o in v.Split(',')) if (o.Length > 0) outs.Add(o);
                bool hasNext = outs.Contains("gpu-next"), hasGpu = outs.Contains("gpu");
                if (outs.Count == 0) { outs.Add("gpu-next"); outs.Add("gpu"); }
                else if (hasNext && !hasGpu) outs.Add("gpu");
                else if (hasGpu && !hasNext) outs.Add("gpu-next");
                v = string.Join(",", outs.ToArray()) + ",";
            }
            int r = MpvApi.mpv_set_property_string(ctx, MpvApi.U(name), MpvApi.U(v));
            if (r < 0 && name != "sub-ass-force-margins") Log.W("mpv: set {0}={1} failed: {2}", name, v, MpvApi.Err(r));
        }

        // only the start of the address (debrid links may carry keys in the path)
        static string UrlHint(string url)
        {
            if (string.IsNullOrEmpty(url)) return "?";
            int s = url.IndexOf("://", StringComparison.Ordinal);
            if (s < 0) return url.Length > 24 ? url.Substring(0, 24) + "..." : url;
            int e = url.IndexOf('/', s + 3);
            return e < 0 ? url : url.Substring(0, e) + "/...";
        }

        static bool SafeStart(string opt)
        {
            if (opt == null || !opt.StartsWith("start=+")) return false;
            double d;
            return double.TryParse(opt.Substring(7), NumberStyles.Float, CultureInfo.InvariantCulture, out d) && d >= 0 && !double.IsInfinity(d);
        }

        void AbortSubtitleCommands()
        {
            lock (subLock)
            {
                foreach (ulong id in subInFlight) MpvApi.mpv_abort_async_command(ctx, id);
                subInFlight.Clear();
            }
        }

        void Command(object[] raw)
        {
            var a = new string[raw.Length];
            for (int i = 0; i < raw.Length; i++) a[i] = Json.ValueToMpvString(raw[i]);
            if (a.Length == 0) return;
            string[] cmd = null;
            bool? loads = null;
            if (a[0] == "stop" && a.Length == 1) { cmd = a; loads = false; }
            else if (a[0] == "loadfile" && a.Length == 2) { cmd = a; loads = true; }
            else if (a[0] == "loadfile" && a.Length == 4 && a[2] == "replace" && SafeStart(a[3])) { cmd = new[] { "loadfile", a[1], "replace", "-1", a[3] }; loads = true; }
            else if (a[0] == "loadfile" && a.Length == 5 && a[2] == "replace" && a[3] == "-1" && SafeStart(a[4])) { cmd = a; loads = true; }
            else if (a[0] == "sub-add" && a.Length == 5 && a[2] == "auto")
            {
                ulong id;
                lock (subLock) { id = nextSub++; subInFlight.Add(id); }
                int r = MpvApi.Run(ctx, a, true, id);
                if (r < 0) { lock (subLock) subInFlight.Remove(id); Log.W("mpv: sub-add failed: {0}", MpvApi.Err(r)); }
                return;
            }
            else if (a[0] == "sub-remove" && a.Length == 2)
            {
                ulong id;
                lock (subLock) { id = nextSub++; subInFlight.Add(id); }
                int r = MpvApi.Run(ctx, a, true, id);
                if (r < 0) lock (subLock) subInFlight.Remove(id);
                return;
            }
            if (cmd == null)
            {
                Log.W("mpv: command not supported: {0}", a[0]);
                return;
            }
            AbortSubtitleCommands();
            long loadId = BeginTransition(loads.Value);
            SendReady(loadId, false);
            int res = MpvApi.Run(ctx, cmd, false, 0);
            if (res < 0) Log.W("mpv: {0} failed: {1}", cmd[0], MpvApi.Err(res));
            else if (loads.Value) Log.W("mpv: loading a video ({0})", UrlHint(cmd[1]));
        }

        // ------------------------------------------------------------- control
        public string GetProp(string name)
        {
            if (ctx == IntPtr.Zero) return null;
            IntPtr p = MpvApi.mpv_get_property_string(ctx, MpvApi.U(name));
            string s = MpvApi.FromUtf8(p);
            if (p != IntPtr.Zero) MpvApi.mpv_free(p);
            return s;
        }

        public void SetPause(bool pause)
        {
            if (ctx == IntPtr.Zero) return;
            MpvApi.mpv_set_property_string(ctx, MpvApi.U("pause"), MpvApi.U(pause ? "yes" : "no"));
        }

        public void Dispose()
        {
            if (ctx == IntPtr.Zero) return;
            alive = false;
            try { MpvApi.mpv_wakeup(ctx); } catch { }
            try { if (thread != null) thread.Join(1500); } catch { }
            try { MpvApi.mpv_terminate_destroy(ctx); } catch { }
            ctx = IntPtr.Zero;
        }
    }
}
