// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// The browser (WebView2) with Stremio Web inside the phone's screen.
// Offers the same "shell" as the official PC app, so that Stremio Web can use mpv.
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Text;
using System.Threading.Tasks;
using Microsoft.Web.WebView2.Core;

namespace StremioVI
{
    class Browser : IDisposable
    {
        public static CoreWebView2Environment Env;

        readonly App app;
        readonly PhoneWindow phone;
        public CoreWebView2Controller Ctrl, PopCtrl;
        public CoreWebView2 Core, PopCore;
        public MpvPlayer Mpv;
        public bool UseMpv;
        public bool Ready, Starting, Failed;
        public string ServerUrl = "http://127.0.0.1:11470/";
        string script;
        bool webFullscreen;

        public Browser(App app, PhoneWindow phone)
        {
            this.app = app;
            this.phone = phone;
        }

        public CoreWebView2 Active { get { return PopCore ?? Core; } }

        string BuildScript(bool html5)
        {
            string path = Path.Combine(Program.AppDir, "inject.js");
            string js = File.ReadAllText(path, Encoding.UTF8);
            string cfg = "{\"html5\":" + Json.Bool(html5) + ",\"version\":" + Json.Str(App.Version) + ",\"lang\":" + Json.Str(T.Code) +
                ",\"helpButton\":" + Json.Str(app.HelpButtonName) + "}";
            return js.Replace("__SP_CONFIG__", cfg);
        }

        public async void Start(bool wantMpv, string stremioDir, string webUrl, StreamingServer server)
        {
            if (Starting || Ready) return;
            Starting = true;
            Failed = false;
            try
            {
                if (server != null && !server.Ready)
                {
                    phone.ScreenArea.Message = T.S("Starting Stremio's server...", "Iniciando o servidor do Stremio...");
                    phone.ScreenArea.Invalidate();
                    await Task.Run(() => server.WaitReady(9000));
                }
                if (server != null) ServerUrl = server.Url;
                phone.ScreenArea.Message = T.S("Loading Stremio...", "Carregando o Stremio...");
                phone.ScreenArea.Invalidate();
                if (wantMpv)
                {
                    string err;
                    Mpv = MpvPlayer.Create(phone, phone.ScreenArea.Handle, stremioDir, SendSignal, out err);
                    if (Mpv == null)
                    {
                        Log.W("mpv is not available ({0}); using the browser's player", err);
                        app.Toast(T.S("Stremio for PC was not found: using the browser's player", "Player do Stremio de PC não encontrado: usando o player do navegador"), 5000);
                    }
                }
                UseMpv = Mpv != null;
                script = BuildScript(!UseMpv);

                if (Env == null)
                {
                    Environment.SetEnvironmentVariable("WEBVIEW2_DEFAULT_BACKGROUND_COLOR", "00000000");
                    var opts = new CoreWebView2EnvironmentOptions();
                    // the last 3 + CalculateNativeWinOcclusion: keep drawing while the window is out of sight
                    // (its image goes inside the game)
                    opts.AdditionalBrowserArguments = "--autoplay-policy=no-user-gesture-required " +
                        "--disable-features=msWebOOUI,msPdfOOUI,msSmartScreenProtection,LocalNetworkAccessChecks," +
                        "BlockInsecurePrivateNetworkRequests,PrivateNetworkAccessSendPreflights,PrivateNetworkAccessRespectPreflightResults," +
                        "CalculateNativeWinOcclusion " +
                        "--disable-backgrounding-occluded-windows --disable-renderer-backgrounding --disable-background-timer-throttling";
                    opts.Language = T.Locale;
                    Env = await CoreWebView2Environment.CreateAsync(null, Path.Combine(Program.AppDir, "webview-data"), opts);
                    Log.W("WebView2 {0}", Env.BrowserVersionString);
                }
                var ctrl = await Env.CreateCoreWebView2ControllerAsync(phone.ScreenArea.Handle);
                Ctrl = ctrl;
                Ctrl.DefaultBackgroundColor = Color.FromArgb(0, 0, 0, 0);
                Core = Ctrl.CoreWebView2;
                await Configure(Core, true);
                Layout();
                Ctrl.IsVisible = true;
                string url = webUrl.TrimEnd('/') + "/#/?streamingServerUrl=" + Uri.EscapeDataString(ServerUrl.TrimEnd('/'));
                Log.W("opening {0} (player: {1})", url, UseMpv ? "mpv" : "html5");
                Core.Navigate(url);
                Ready = true;
                phone.ScreenArea.Message = "";
                phone.ScreenArea.ShowLogo = false;
                phone.ScreenArea.Invalidate();
            }
            catch (Exception ex)
            {
                Failed = true;
                Log.W("ERROR starting the browser: {0}", ex);
                phone.ScreenArea.Message = T.S("Could not open the browser (WebView2).", "Não consegui abrir o navegador (WebView2).") + "\n" + ex.Message;
                phone.ScreenArea.Invalidate();
            }
            finally
            {
                Starting = false;
            }
        }

        async Task Configure(CoreWebView2 c, bool main)
        {
            var s = c.Settings;
            s.IsStatusBarEnabled = false;
            s.AreDefaultContextMenusEnabled = false;
            s.AreDevToolsEnabled = app.DebugMode;
            s.IsZoomControlEnabled = false;
            s.AreBrowserAcceleratorKeysEnabled = false;
            s.AreDefaultScriptDialogsEnabled = false;
            s.IsBuiltInErrorPageEnabled = true;
            s.AreHostObjectsAllowed = false;
            try { s.IsPinchZoomEnabled = false; } catch { }
            try { s.IsSwipeNavigationEnabled = false; } catch { }
            try { s.IsGeneralAutofillEnabled = false; } catch { }
            try { s.IsPasswordAutosaveEnabled = false; } catch { }

            await c.AddScriptToExecuteOnDocumentCreatedAsync(script);

            c.WebMessageReceived += OnWebMessage;
            c.PermissionRequested += delegate (object o, CoreWebView2PermissionRequestedEventArgs e)
            {
                switch (e.PermissionKind)
                {
                    // Stremio needs none of these; no page can turn them on without the user knowing
                    case CoreWebView2PermissionKind.Microphone:
                    case CoreWebView2PermissionKind.Camera:
                    case CoreWebView2PermissionKind.Geolocation:
                    case CoreWebView2PermissionKind.Notifications:
                    case CoreWebView2PermissionKind.OtherSensors:
                        e.State = CoreWebView2PermissionState.Deny;
                        break;
                    default:
                        e.State = CoreWebView2PermissionState.Allow;
                        break;
                }
            };
            c.ScriptDialogOpening += delegate (object o, CoreWebView2ScriptDialogOpeningEventArgs e)
            {
                if (!string.IsNullOrEmpty(e.Message)) app.Toast(e.Message, 4000);
                e.Accept();
            };
            c.DownloadStarting += delegate (object o, CoreWebView2DownloadStartingEventArgs e)
            {
                e.Cancel = true;
                app.Toast(T.S("Downloads are not supported here", "Downloads não são suportados no celular"), 3000);
            };
            c.NavigationStarting += delegate (object o, CoreWebView2NavigationStartingEventArgs e)
            {
                string u = e.Uri ?? "";
                if (!(u.StartsWith("https://", StringComparison.OrdinalIgnoreCase) || u.StartsWith("http://", StringComparison.OrdinalIgnoreCase) ||
                      u.StartsWith("about:", StringComparison.OrdinalIgnoreCase) || u.StartsWith("data:", StringComparison.OrdinalIgnoreCase)))
                {
                    e.Cancel = true;
                    Log.W("navigation blocked: {0}", u.Length > 80 ? u.Substring(0, 80) : u);
                    app.Toast(T.S("External links are not supported here", "Link externo não suportado no celular"), 3000);
                }
            };
            c.NavigationCompleted += delegate (object o, CoreWebView2NavigationCompletedEventArgs e)
            {
                FocusEmulation(c);
                if (!e.IsSuccess) Log.W("navigation failed: {0}", e.WebErrorStatus);
            };
            c.DOMContentLoaded += delegate { FocusEmulation(c); };
            c.ContainsFullScreenElementChanged += delegate
            {
                if (!UseMpv || !main) app.OnWebFullscreen(c.ContainsFullScreenElement);
            };
            c.ProcessFailed += delegate (object o, CoreWebView2ProcessFailedEventArgs e)
            {
                Log.W("the browser's process failed: {0}", e.ProcessFailedKind);
                if (e.ProcessFailedKind == CoreWebView2ProcessFailedKind.BrowserProcessExited)
                {
                    Failed = true;
                    phone.ScreenArea.Message = T.S("The browser closed. Close the app and open it again.", "O navegador fechou. Feche e abra o app de novo.");
                    phone.ScreenArea.Invalidate();
                }
                else if (e.ProcessFailedKind == CoreWebView2ProcessFailedKind.RenderProcessExited ||
                         e.ProcessFailedKind == CoreWebView2ProcessFailedKind.RenderProcessUnresponsive)
                {
                    try { c.Reload(); } catch { }
                }
            };
            if (main)
            {
                c.NewWindowRequested += OnNewWindow;
            }
            else
            {
                c.NewWindowRequested += delegate (object o, CoreWebView2NewWindowRequestedEventArgs e)
                {
                    e.Handled = true;
                    try { c.Navigate(e.Uri); } catch { }
                };
                c.WindowCloseRequested += delegate { ClosePopup(); };
            }
            FocusEmulation(c);
        }

        static void FocusEmulation(CoreWebView2 c)
        {
            try { var t = c.CallDevToolsProtocolMethodAsync("Emulation.setFocusEmulationEnabled", "{\"enabled\":true}"); } catch { }
        }

        // ----------------------------------------------------- popup windows
        async void OnNewWindow(object sender, CoreWebView2NewWindowRequestedEventArgs e)
        {
            if (PopCore != null)
            {
                e.Handled = true;
                try { PopCore.Navigate(e.Uri); } catch { }
                return;
            }
            var def = e.GetDeferral();
            try
            {
                phone.ShowPopup(true);
                var pc = await Env.CreateCoreWebView2ControllerAsync(phone.PopupArea.Handle);
                PopCtrl = pc;
                PopCore = pc.CoreWebView2;
                pc.DefaultBackgroundColor = Color.White;
                await Configure(PopCore, false);
                LayoutPopup();
                pc.IsVisible = true;
                e.NewWindow = PopCore;
                e.Handled = true;
                Log.W("popup window open: {0}", e.Uri);
                app.OnPopupChanged(true);
            }
            catch (Exception ex)
            {
                Log.W("popup failed: {0}", ex.Message);
                e.Handled = true;
                ClosePopup();
            }
            finally
            {
                def.Complete();
            }
        }

        public void ClosePopup()
        {
            if (PopCtrl == null && !phone.PopupShown) return;
            try { if (PopCtrl != null) PopCtrl.Close(); } catch { }
            PopCtrl = null;
            PopCore = null;
            phone.ShowPopup(false);
            app.OnPopupChanged(false);
        }

        // ------------------------------------------------------------ layout
        public double Scale
        {
            get
            {
                double s = 1;
                try { if (Ctrl != null) s = Ctrl.RasterizationScale; } catch { }
                return s <= 0 ? 1 : s;
            }
        }

        public double Zoom { get { try { return Ctrl != null ? Ctrl.ZoomFactor : 1; } catch { return 1; } } }

        public void Layout()
        {
            if (Ctrl == null) return;
            var r = phone.ScreenArea.ClientRectangle;
            try
            {
                Ctrl.Bounds = new Rectangle(0, 0, Math.Max(1, r.Width), Math.Max(1, r.Height));
                double z = r.Width / (Scale * app.TargetCssWidth());
                z = Math.Max(0.3, Math.Min(4.0, z));
                if (Math.Abs(Ctrl.ZoomFactor - z) > 0.002) Ctrl.ZoomFactor = z;
                LayoutPopup();
            }
            catch (Exception ex) { Log.W("browser layout: {0}", ex.Message); }
        }

        void LayoutPopup()
        {
            if (PopCtrl == null) return;
            var r = phone.PopupArea.ClientRectangle;
            try
            {
                PopCtrl.Bounds = new Rectangle(0, 0, Math.Max(1, r.Width), Math.Max(1, r.Height));
                PopCtrl.ZoomFactor = Ctrl != null ? Ctrl.ZoomFactor : 1;
            }
            catch { }
        }

        // ------------------------------------------------- messages from the page
        void OnWebMessage(object sender, CoreWebView2WebMessageReceivedEventArgs e)
        {
            string s = null;
            try { s = e.TryGetWebMessageAsString(); }
            catch { try { s = e.WebMessageAsJson; } catch { } }
            if (string.IsNullOrEmpty(s)) return;
            Dictionary<string, object> d;
            try { d = Json.Parse(s) as Dictionary<string, object>; }
            catch { return; }
            if (d == null) return;
            if (d.ContainsKey("sp"))
            {
                app.OnPageMessage(d, sender == PopCore);
                return;
            }
            if (!UseMpv || sender != Core) return;

            object idObj, argsObj;
            d.TryGetValue("id", out idObj);
            d.TryGetValue("args", out argsObj);
            var args = argsObj as object[];
            string method = args != null && args.Length > 0 ? args[0] as string : null;
            object param = args != null && args.Length > 1 ? args[1] : null;
            if (method == null)
            {
                if (Json.ToDouble(idObj, -1) == 0) SendHandshake();
                return;
            }
            switch (method)
            {
                case "app-ready":
                    SendVisibility();
                    break;
                case "win-set-visibility":
                    {
                        var p = param as Dictionary<string, object>;
                        if (p != null && p.ContainsKey("fullscreen")) app.OnWebFullscreen(Json.GetB(p, "fullscreen"));
                        break;
                    }
                case "open-external":
                case "play-external":
                    app.Toast(T.S("Opening outside of the app is not supported here", "Abrir fora do app não é suportado no celular"), 3000);
                    break;
                case "app-error":
                case "app-load-error":
                    Log.W("Stremio Web: {0} {1}", method, param);
                    break;
                default:
                    if (method.StartsWith("mpv-"))
                    {
                        if (Mpv != null) Mpv.HandleWeb(method, param);
                    }
                    break;
            }
        }

        static string Prop(string name, string value)
        {
            return "[\"\"," + Json.Str(name) + ",\"\"," + Json.Str(value) + "]";
        }

        void SendHandshake()
        {
            string hs = "{\"id\":0,\"object\":\"transport\",\"type\":3,\"data\":{\"transport\":{\"properties\":[[]," +
                Prop("shellVersion", "5.0.29") + "," +
                Prop("gpuVideoProcessing", "false") + "," +
                Prop("cacheDirectoryPicker", "false") + "," +
                Prop("streamingServerUrl", ServerUrl) + "," +
                Prop("nativeInterfaceScale", "false") + "," +
                Prop("pictureInPicture", "false") + "," +
                Prop("nativeAssSubtitles", "true") + "," +
                Prop("mpvConfig", "") +
                "],\"signals\":[],\"methods\":[[\"onEvent\",\"\"]]}}}";
            PostMain(hs);
            Log.W("Stremio Web connected to the app's player");
        }

        public void SendSignal(string argsJson)
        {
            PostMain("{\"id\":1,\"object\":\"transport\",\"type\":1,\"args\":" + argsJson + "}");
        }

        public void SetFullscreenState(bool fs)
        {
            webFullscreen = fs;
            if (UseMpv) SendVisibility();
        }

        // the app took the player out of full screen (B on the TV): tells Stremio Web (mpv) or leaves the page's full screen
        public void ExitWebFullscreen()
        {
            if (UseMpv && webFullscreen)
            {
                webFullscreen = false;
                SendVisibility();
            }
            PostPage("{\"sp\":\"exitfs\"}");
        }

        void SendVisibility()
        {
            SendSignal("[\"win-visibility-changed\",{\"visible\":true,\"visibility\":1,\"isFullscreen\":" + Json.Bool(webFullscreen) + "}]");
        }

        void PostMain(string s)
        {
            try { if (Core != null) Core.PostWebMessageAsString(s); } catch (Exception ex) { Log.W("post: {0}", ex.Message); }
        }

        public void PostPage(string json)
        {
            try { var c = Active; if (c != null) c.PostWebMessageAsString(json); } catch { }
        }

        // ------------------------------------------ input (DevTools Protocol)
        public void Cdp(string method, string json)
        {
            var c = Active;
            if (c == null) return;
            try
            {
                var t = c.CallDevToolsProtocolMethodAsync(method, json);
                t.ContinueWith(delegate (Task<string> x) { var ex = x.Exception; }, TaskContinuationOptions.OnlyOnFaulted);
            }
            catch (Exception ex) { Log.W("cdp {0}: {1}", method, ex.Message); }
        }

        static string N(double d) { return d.ToString("0.##", CultureInfo.InvariantCulture); }

        // Factor between the coordinates of the page (CSS) and the ones of DevTools; measured at run time
        // (with page zoom, Chromium may expect "DIP" pixels instead of CSS ones).
        public double K = 1.0;

        public void MouseRaw(string type, double x, double y, bool leftDown, int clicks)
        {
            string button = type == "mouseMoved" ? (leftDown ? "left" : "none") : "left";
            Cdp("Input.dispatchMouseEvent", "{\"type\":\"" + type + "\",\"x\":" + N(x) + ",\"y\":" + N(y) +
                ",\"button\":\"" + button + "\",\"buttons\":" + (leftDown ? "1" : "0") + ",\"clickCount\":" + clicks + ",\"pointerType\":\"mouse\"}");
        }

        public void Mouse(string type, double x, double y, bool leftDown, int clicks)
        {
            MouseRaw(type, x * K, y * K, leftDown, clicks);
        }

        public void Wheel(double x, double y, double dx, double dy)
        {
            Cdp("Input.dispatchMouseEvent", "{\"type\":\"mouseWheel\",\"x\":" + N(x * K) + ",\"y\":" + N(y * K) +
                ",\"deltaX\":" + N(dx) + ",\"deltaY\":" + N(dy) + ",\"pointerType\":\"mouse\"}");
        }

        public void InsertText(string t)
        {
            Cdp("Input.insertText", "{\"text\":" + Json.Str(t) + "}");
        }

        public void Key(string key, string code, int vk, string text)
        {
            string common = "\"key\":" + Json.Str(key) + ",\"code\":" + Json.Str(code) + ",\"windowsVirtualKeyCode\":" + vk + ",\"nativeVirtualKeyCode\":" + vk;
            if (text != null)
                Cdp("Input.dispatchKeyEvent", "{\"type\":\"keyDown\"," + common + ",\"text\":" + Json.Str(text) + ",\"unmodifiedText\":" + Json.Str(text) + "}");
            else
                Cdp("Input.dispatchKeyEvent", "{\"type\":\"rawKeyDown\"," + common + "}");
            Cdp("Input.dispatchKeyEvent", "{\"type\":\"keyUp\"," + common + "}");
        }

        // goes back one page; false = already on Stremio's home page (nowhere to go back to)
        public bool GoBack()
        {
            if (PopCore != null)
            {
                try { if (PopCore.CanGoBack) PopCore.GoBack(); else ClosePopup(); } catch { ClosePopup(); }
                return true;
            }
            try
            {
                if (Core != null && Core.CanGoBack && !AtHome())
                {
                    Core.GoBack();
                    return true;
                }
            }
            catch { }
            return false;
        }

        // Stremio Web's home page (#/ or the sign-in page): B does not go back any further from there
        bool AtHome()
        {
            string s = null;
            try { s = Core.Source; } catch { }
            if (string.IsNullOrEmpty(s)) return false;
            int h = s.IndexOf('#');
            string r = h < 0 ? "" : s.Substring(h + 1);
            int q = r.IndexOf('?');
            if (q >= 0) r = r.Substring(0, q);
            r = r.Trim('/');
            return r.Length == 0 || r == "board" || r == "intro";
        }

        public void PauseMedia()
        {
            if (Mpv != null) Mpv.SetPause(true);
            PostPage("{\"sp\":\"pause\"}");
        }

        public void Dispose()
        {
            try { ClosePopup(); } catch { }
            try { if (Ctrl != null) Ctrl.Close(); } catch { }
            Ctrl = null;
            Core = null;
            try { if (Mpv != null) Mpv.Dispose(); } catch { }
            Mpv = null;
        }
    }
}
