// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Log, settings (.ini), texts in two languages, shared memory and JSON.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

namespace StremioVI
{
    static class Log
    {
        static readonly object L = new object();
        static string path;

        // A log may end up in a public bug report: only the site of a link is kept (addons often put account
        // keys in the address), and the name of the Windows user is taken out of the paths.
        static readonly Regex Links = new Regex(@"\b([a-z][a-z0-9+.\-]*://)(?:[^/\s@""'<>]*@)?([^/\s?#""'<>\\]+)[^\s""'<>]*",
            RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
        static readonly Regex Magnets = new Regex(@"magnet:\?\S+", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
        static readonly Regex Users = new Regex(@"([a-z]:[\\/]+users[\\/]+)[^\\/\r\n]+", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);

        public static string Clean(string s)
        {
            if (string.IsNullOrEmpty(s)) return s;
            s = Magnets.Replace(s, "magnet:...");
            s = Links.Replace(s, "$1$2/...");
            return Users.Replace(s, "$1...");
        }

        public static void Init(string p)
        {
            path = p;
            try
            {
                if (File.Exists(p)) File.Copy(p, p + ".old", true);
                File.WriteAllText(p, "");
            }
            catch { }
        }

        public static void W(string fmt, params object[] a)
        {
            string s;
            try { s = a != null && a.Length > 0 ? string.Format(CultureInfo.InvariantCulture, fmt, a) : fmt; }
            catch { s = fmt; }
            try { s = Clean(s); } catch { return; }
            lock (L)
            {
                try
                {
                    if (path != null)
                        File.AppendAllText(path, DateTime.Now.ToString("HH:mm:ss.fff", CultureInfo.InvariantCulture) + "  " + s + "\r\n", Encoding.UTF8);
                }
                catch { }
            }
        }
    }

    class Config
    {
        readonly string path;
        public Config(string path) { this.path = path; }
        public string FilePath { get { return path; } }

        public string S(string sec, string key, string def)
        {
            var sb = new StringBuilder(2048);
            Native.GetPrivateProfileString(sec, key, "", sb, sb.Capacity, path);
            string v = sb.ToString();
            int c = v.IndexOf(';');
            if (c >= 0) v = v.Substring(0, c);
            v = v.Trim();
            return v.Length == 0 ? (def ?? "") : v;
        }

        public double D(string sec, string key, double def)
        {
            double d;
            string v = S(sec, key, "").Replace(',', '.');
            return double.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d) ? d : def;
        }

        public int I(string sec, string key, int def)
        {
            int i;
            return int.TryParse(S(sec, key, ""), NumberStyles.Integer, CultureInfo.InvariantCulture, out i) ? i : def;
        }

        public bool B(string sec, string key, bool def)
        {
            string v = S(sec, key, "").ToLowerInvariant();
            if (v.Length == 0) return def;
            return v == "1" || v == "true" || v == "yes" || v == "on";
        }
    }

    // Texts shown to the player: in English, or in Portuguese on a Windows in Portuguese ([General] Language).
    static class T
    {
        static bool pt;
        // language the pages see (Stremio Web has its own translations for many languages)
        public static string Locale = "en-US";

        public static void Init(string setting, string windowsLanguage)
        {
            string l = (setting ?? "").Trim();
            if (l.Length == 0 || l.Equals("auto", StringComparison.OrdinalIgnoreCase)) l = windowsLanguage;
            if (string.IsNullOrEmpty(l) || l.Equals("en", StringComparison.OrdinalIgnoreCase)) l = "en-US";
            else if (l.Equals("pt", StringComparison.OrdinalIgnoreCase)) l = "pt-BR";
            Locale = l;
            pt = l.StartsWith("pt", StringComparison.OrdinalIgnoreCase);
        }

        public static string Code { get { return pt ? "pt" : "en"; } }
        public static string S(string english, string portuguese) { return pt ? portuguese : english; }
    }

    class Shared : IDisposable
    {
        public const int MAGIC = 0, VERSION = 1, GAMEPID = 2, HOSTPID = 3, APPOPEN = 4, HOSTREADY = 5, OPENSEQ = 6,
            OPENMODE = 7, OPENPAD = 8, PHONEOPEN = 9, TVACTIVE = 10, GAMEFOUND = 11, UIAPPOK = 12, DLLBEAT = 13,
            HOSTBEAT = 14, HOOKCALLS = 15, PADBUTTONS = 16, HOOKS = 17, ACTIVECOUNT = 18, ACTIVE0 = 19,
            WALK = 51, WALKREQ = 52, // walking mode: the host turns it on; the DLL counts RB + B
            TVCONSOLE = 53;          // dll: 1 = the TV in use is showing the console (not the channels)
        public const int MAGIC_VALUE = 0x31485053;

        MemoryMappedFile mmf;
        MemoryMappedViewAccessor view;

        public static Shared Open(string name)
        {
            try
            {
                var s = new Shared();
                s.mmf = MemoryMappedFile.OpenExisting("Local\\" + name, MemoryMappedFileRights.ReadWrite);
                s.view = s.mmf.CreateViewAccessor(0, 4096, MemoryMappedFileAccess.ReadWrite);
                return s;
            }
            catch (Exception ex)
            {
                Log.W("shared memory {0} is not available: {1}", name, ex.Message);
                return null;
            }
        }

        public static Shared Create(string name)
        {
            try
            {
                var s = new Shared();
                s.mmf = MemoryMappedFile.CreateOrOpen("Local\\" + name, 4096, MemoryMappedFileAccess.ReadWrite);
                s.view = s.mmf.CreateViewAccessor(0, 4096, MemoryMappedFileAccess.ReadWrite);
                s.Set(MAGIC, MAGIC_VALUE);
                return s;
            }
            catch (Exception ex)
            {
                Log.W("could not create the shared memory: {0}", ex.Message);
                return null;
            }
        }

        public int Get(int i) { return view.ReadInt32(i * 4); }
        public void Set(int i, int v) { view.Write(i * 4, v); }

        public void Dispose()
        {
            try { if (view != null) view.Dispose(); } catch { }
            try { if (mmf != null) mmf.Dispose(); } catch { }
        }
    }

    static class Json
    {
        static readonly JavaScriptSerializer js = new JavaScriptSerializer { MaxJsonLength = int.MaxValue, RecursionLimit = 512 };

        public static object Parse(string s) { return js.DeserializeObject(s); }

        public static string Str(string s)
        {
            if (s == null) return "null";
            var sb = new StringBuilder(s.Length + 8);
            sb.Append('"');
            foreach (char c in s)
            {
                switch (c)
                {
                    case '"': sb.Append("\\\""); break;
                    case '\\': sb.Append("\\\\"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\t': sb.Append("\\t"); break;
                    case '\b': sb.Append("\\b"); break;
                    case '\f': sb.Append("\\f"); break;
                    default:
                        if (c < 0x20 || c == '\u2028' || c == '\u2029') sb.AppendFormat(CultureInfo.InvariantCulture, "\\u{0:x4}", (int)c);
                        else sb.Append(c);
                        break;
                }
            }
            sb.Append('"');
            return sb.ToString();
        }

        public static string Num(double d)
        {
            if (double.IsNaN(d) || double.IsInfinity(d)) return "null";
            return d.ToString("R", CultureInfo.InvariantCulture);
        }

        public static string Bool(bool b) { return b ? "true" : "false"; }

        public static double ToDouble(object o, double def)
        {
            if (o == null) return def;
            try { return Convert.ToDouble(o, CultureInfo.InvariantCulture); } catch { return def; }
        }

        public static string ValueToMpvString(object o)
        {
            if (o == null) return "";
            if (o is bool) return (bool)o ? "yes" : "no";
            if (o is string) return (string)o;
            if (o is int) return ((int)o).ToString(CultureInfo.InvariantCulture);
            if (o is long) return ((long)o).ToString(CultureInfo.InvariantCulture);
            if (o is decimal) return ((decimal)o).ToString(CultureInfo.InvariantCulture);
            if (o is double) return ((double)o).ToString("R", CultureInfo.InvariantCulture);
            if (o is float) return ((float)o).ToString("R", CultureInfo.InvariantCulture);
            return Convert.ToString(o, CultureInfo.InvariantCulture);
        }

        public static string Get(Dictionary<string, object> d, string key)
        {
            object o;
            if (d == null || !d.TryGetValue(key, out o) || o == null) return null;
            return Convert.ToString(o, CultureInfo.InvariantCulture);
        }

        public static double GetD(Dictionary<string, object> d, string key, double def)
        {
            object o;
            if (d == null || !d.TryGetValue(key, out o)) return def;
            return ToDouble(o, def);
        }

        public static bool GetB(Dictionary<string, object> d, string key)
        {
            object o;
            if (d == null || !d.TryGetValue(key, out o) || o == null) return false;
            if (o is bool) return (bool)o;
            return ToDouble(o, 0) != 0;
        }
    }
}
