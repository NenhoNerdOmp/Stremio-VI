// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Stremio's streaming server and the volume of the game.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace StremioVI
{
    // Uses the server that is already running (the Stremio app is open) or starts the one from the
    // Stremio installed on the PC (stremio-runtime.exe + server.js), like the official app does.
    class StreamingServer : IDisposable
    {
        public string Url = "http://127.0.0.1:11470/";
        Process proc;
        string logPath;
        volatile bool ready, attempted;
        public bool Ready { get { return ready; } }

        public static bool IsListening(int port)
        {
            try
            {
                using (var c = new TcpClient())
                {
                    var ar = c.BeginConnect("127.0.0.1", port, null, null);
                    bool ok = ar.AsyncWaitHandle.WaitOne(400);
                    if (!ok) return false;
                    c.EndConnect(ar);
                    return c.Connected;
                }
            }
            catch { return false; }
        }

        public void Start(string stremioDir, int port, string logDir)
        {
            try { StartCore(stremioDir, port, logDir); }
            finally { attempted = true; }
        }

        void StartCore(string stremioDir, int port, string logDir)
        {
            Url = "http://127.0.0.1:" + port.ToString(CultureInfo.InvariantCulture) + "/";
            logPath = Path.Combine(logDir, "server.log");
            if (IsListening(port))
            {
                ready = true;
                Log.W("streaming server was already running at {0}", Url);
                return;
            }
            if (string.IsNullOrEmpty(stremioDir))
            {
                Log.W("streaming server: Stremio is not installed on this PC");
                return;
            }
            string runtime = Path.Combine(stremioDir, "stremio-runtime.exe");
            string server = Path.Combine(stremioDir, "server.js");
            if (!File.Exists(runtime) || !File.Exists(server))
            {
                Log.W("streaming server: stremio-runtime.exe/server.js not found in {0}", stremioDir);
                return;
            }
            try
            {
                try { File.WriteAllText(logPath, ""); } catch { }
                var psi = new ProcessStartInfo(runtime, "\"" + server + "\"");
                psi.UseShellExecute = false;
                psi.CreateNoWindow = true;
                psi.RedirectStandardOutput = true;
                psi.RedirectStandardError = true;
                psi.WorkingDirectory = stremioDir;
                proc = new Process();
                proc.StartInfo = psi;
                proc.OutputDataReceived += OnLine;
                proc.ErrorDataReceived += OnLine;
                proc.Start();
                proc.BeginOutputReadLine();
                proc.BeginErrorReadLine();
                Log.W("streaming server started (pid {0})", proc.Id);
            }
            catch (Exception ex)
            {
                Log.W("streaming server failed: {0}", ex.Message);
                proc = null;
            }
        }

        void OnLine(object s, DataReceivedEventArgs e)
        {
            if (e.Data == null) return;
            const string prefix = "EngineFS server started at ";
            int i = e.Data.IndexOf(prefix, StringComparison.Ordinal);
            if (i >= 0)
            {
                string u = e.Data.Substring(i + prefix.Length).Trim();
                if (u.StartsWith("http://127.0.0.1:") || u.StartsWith("http://localhost:"))
                {
                    Url = u.TrimEnd('/') + "/";
                    ready = true;
                    Log.W("streaming server ready at {0}", Url);
                }
            }
            try { File.AppendAllText(logPath, Log.Clean(e.Data) + "\r\n"); } catch { }
        }

        public bool WaitReady(int ms)
        {
            var sw = Stopwatch.StartNew();
            while (!ready && sw.ElapsedMilliseconds < ms)
            {
                var p = proc;
                if (attempted && p == null) return false;
                try { if (p != null && p.HasExited) return false; } catch { }
                Thread.Sleep(100);
            }
            return ready;
        }

        public void Dispose()
        {
            try
            {
                if (proc != null && !proc.HasExited) proc.Kill();
            }
            catch { }
            proc = null;
        }
    }

    // Lowers the volume of the game (only the audio session of its process) while the app is open and puts
    // it back afterwards. If the host dies in between, the volume goes back the next time.
    class AudioDucker
    {
        [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")]
        class MMDeviceEnumeratorCom { }

        [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IMMDeviceEnumerator
        {
            [PreserveSig] int EnumAudioEndpoints(int dataFlow, int mask, out IntPtr devices);
            [PreserveSig] int GetDefaultAudioEndpoint(int dataFlow, int role, out IMMDevice device);
        }

        [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IMMDevice
        {
            [PreserveSig] int Activate(ref Guid iid, int clsCtx, IntPtr activationParams, [MarshalAs(UnmanagedType.IUnknown)] out object iface);
        }

        [ComImport, Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IAudioSessionManager2
        {
            [PreserveSig] int GetAudioSessionControl(IntPtr guid, int flags, out IntPtr ctl);
            [PreserveSig] int GetSimpleAudioVolume(IntPtr guid, int flags, out IntPtr vol);
            [PreserveSig] int GetSessionEnumerator(out IAudioSessionEnumerator e);
        }

        [ComImport, Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IAudioSessionEnumerator
        {
            [PreserveSig] int GetCount(out int count);
            [PreserveSig] int GetSession(int index, out IAudioSessionControl2 session);
        }

        [ComImport, Guid("bfb7ff88-7239-4fc9-8fa2-07c950be9c6d"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IAudioSessionControl2
        {
            [PreserveSig] int GetState(out int state);
            [PreserveSig] int GetDisplayName(out IntPtr name);
            [PreserveSig] int SetDisplayName(IntPtr name, IntPtr ctx);
            [PreserveSig] int GetIconPath(out IntPtr path);
            [PreserveSig] int SetIconPath(IntPtr path, IntPtr ctx);
            [PreserveSig] int GetGroupingParam(out Guid g);
            [PreserveSig] int SetGroupingParam(IntPtr g, IntPtr ctx);
            [PreserveSig] int RegisterAudioSessionNotification(IntPtr n);
            [PreserveSig] int UnregisterAudioSessionNotification(IntPtr n);
            [PreserveSig] int GetSessionIdentifier(out IntPtr id);
            [PreserveSig] int GetSessionInstanceIdentifier(out IntPtr id);
            [PreserveSig] int GetProcessId(out uint pid);
        }

        [ComImport, Guid("87CE5498-68D6-44E5-9215-6DA47EF883D8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface ISimpleAudioVolume
        {
            [PreserveSig] int SetMasterVolume(float level, ref Guid ctx);
            [PreserveSig] int GetMasterVolume(out float level);
        }

        readonly uint pid;
        readonly string statePath;
        float saved = -1;
        bool ducked;
        long recoverUntil;

        public AudioDucker(uint pid, string statePath)
        {
            this.pid = pid;
            this.statePath = statePath;
            if (File.Exists(statePath)) recoverUntil = Environment.TickCount + 180000;
        }

        List<ISimpleAudioVolume> Sessions()
        {
            var list = new List<ISimpleAudioVolume>();
            if (pid == 0) return list;
            var en = (IMMDeviceEnumerator)new MMDeviceEnumeratorCom();
            IMMDevice dev;
            if (en.GetDefaultAudioEndpoint(0, 1, out dev) != 0 || dev == null) return list;
            Guid iid = typeof(IAudioSessionManager2).GUID;
            object o;
            if (dev.Activate(ref iid, 23, IntPtr.Zero, out o) != 0 || o == null) return list;
            var mgr = (IAudioSessionManager2)o;
            IAudioSessionEnumerator se;
            if (mgr.GetSessionEnumerator(out se) != 0 || se == null) return list;
            int n;
            se.GetCount(out n);
            for (int i = 0; i < n; i++)
            {
                IAudioSessionControl2 c;
                if (se.GetSession(i, out c) != 0 || c == null) continue;
                uint p;
                if (c.GetProcessId(out p) == 0 && p == pid)
                {
                    var v = c as ISimpleAudioVolume;
                    if (v != null) list.Add(v);
                }
            }
            return list;
        }

        public void Duck(double level)
        {
            if (level >= 0.999 || ducked) return;
            try
            {
                var ss = Sessions();
                if (ss.Count == 0) return;
                float cur;
                ss[0].GetMasterVolume(out cur);
                saved = cur;
                try { File.WriteAllText(statePath, cur.ToString("R", CultureInfo.InvariantCulture)); } catch { }
                Guid g = Guid.Empty;
                float target = (float)Math.Max(0, Math.Min(1, cur * level));
                foreach (var v in ss) v.SetMasterVolume(target, ref g);
                ducked = true;
            }
            catch (Exception ex) { Log.W("game volume: {0}", ex.Message); }
        }

        public void Restore()
        {
            if (!ducked) return;
            ducked = false;
            try
            {
                Guid g = Guid.Empty;
                foreach (var v in Sessions()) v.SetMasterVolume(saved < 0 ? 1f : saved, ref g);
                try { File.Delete(statePath); } catch { }
            }
            catch (Exception ex) { Log.W("game volume: {0}", ex.Message); }
        }

        // called from time to time: puts back a volume that stayed low because the host died
        public void Recover()
        {
            if (recoverUntil == 0 || ducked) return;
            if (Environment.TickCount - recoverUntil > 0) { recoverUntil = 0; return; }
            try
            {
                var ss = Sessions();
                if (ss.Count == 0) return;
                float v;
                if (!float.TryParse(File.ReadAllText(statePath).Trim(), NumberStyles.Float, CultureInfo.InvariantCulture, out v)) v = 1f;
                Guid g = Guid.Empty;
                foreach (var s in ss) s.SetMasterVolume(v, ref g);
                File.Delete(statePath);
                Log.W("game volume back to {0}", v);
            }
            catch { }
            recoverUntil = 0;
        }
    }
}
