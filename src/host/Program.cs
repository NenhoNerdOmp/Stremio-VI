// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Entry point of StremioVIHost.exe, the app itself.
// Normally started by StremioVI.dll together with the game, and closed together with it.
// To try it without the game: StremioVIHost.exe --standalone   (add --tv for the TV layout)
using System;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Threading;
using System.Windows.Forms;

[assembly: AssemblyTitle("Stremio VI")]
[assembly: AssemblyProduct("Stremio VI")]
[assembly: AssemblyDescription("App of the Stremio VI mod (unofficial)")]
[assembly: AssemblyVersion(StremioVI.App.Version + ".0")]
[assembly: AssemblyFileVersion(StremioVI.App.Version + ".0")]

namespace StremioVI
{
    static class Program
    {
        public static string AppDir;

        // name of the mod's files
        public const string Name = "StremioVI";

        [STAThread]
        static int Main(string[] args)
        {
            string windowsLanguage = CultureInfo.CurrentUICulture.Name;
            CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
            CultureInfo.DefaultThreadCurrentUICulture = CultureInfo.InvariantCulture;
            Thread.CurrentThread.CurrentCulture = CultureInfo.InvariantCulture;
            Thread.CurrentThread.CurrentUICulture = CultureInfo.InvariantCulture;

            AppDir = Path.GetDirectoryName(Application.ExecutablePath);
            uint gamePid = 0;
            string shmName = null;
            bool standalone = false;
            string script = null;
            for (int i = 0; i < args.Length; i++)
            {
                if (args[i] == "--game-pid" && i + 1 < args.Length) uint.TryParse(args[++i], out gamePid);
                else if (args[i] == "--shm" && i + 1 < args.Length) shmName = args[++i];
                else if (args[i] == "--standalone") standalone = true;
                else if (args[i] == "--tv") App.StandaloneTv = true;
                else if (args[i] == "--script" && i + 1 < args.Length) script = args[++i];
            }

            string logDir = Path.Combine(AppDir, "logs");
            try { Directory.CreateDirectory(logDir); } catch { }
            Log.Init(Path.Combine(logDir, standalone ? "host-test.log" : "host.log"));
            Log.W(Name + "Host {0} | game pid={1} | shm={2} | standalone={3}", App.Version, gamePid, shmName, standalone);

            if (!standalone && gamePid == 0)
            {
                Log.W("started without the game; use --standalone to try it");
                return 1;
            }

            bool created;
            var mutex = new Mutex(true, "Local\\" + Name + "Host." + (standalone ? "test" : gamePid.ToString(CultureInfo.InvariantCulture)), out created);
            if (!created)
            {
                Log.W("there is already one running for this game; leaving");
                return 0;
            }

            try
            {
                if (!Native.SetProcessDpiAwarenessContext(new IntPtr(-4))) Native.SetProcessDPIAware();
            }
            catch
            {
                try { Native.SetProcessDPIAware(); } catch { }
            }

            Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
            Application.ThreadException += delegate (object s, ThreadExceptionEventArgs e) { Log.W("ERROR (interface): {0}", e.Exception); };
            AppDomain.CurrentDomain.UnhandledException += delegate (object s, UnhandledExceptionEventArgs e) { Log.W("FATAL ERROR: {0}", e.ExceptionObject); };
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);

            var cfg = new Config(Path.Combine(AppDir, Name + ".ini"));
            if (!cfg.B("General", "Enabled", true))
            {
                Log.W("Enabled=0 in " + Name + ".ini; leaving");
                return 0;
            }
            T.Init(cfg.S("General", "Language", "auto"), windowsLanguage);

            Shared shm = null;
            if (standalone)
            {
                shm = Shared.Create(Name + ".test");
            }
            else if (!string.IsNullOrEmpty(shmName))
            {
                for (int i = 0; i < 50 && shm == null; i++)
                {
                    shm = Shared.Open(shmName);
                    if (shm == null) Thread.Sleep(100);
                }
            }

            try
            {
                using (var app = new App(cfg, shm, gamePid, standalone, script))
                    Application.Run(app);
            }
            catch (Exception ex)
            {
                Log.W("FATAL ERROR: {0}", ex);
            }
            if (shm != null) shm.Dispose();
            GC.KeepAlive(mutex);
            Log.W("host closed");
            return 0;
        }
    }
}
