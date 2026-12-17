// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// The window of the phone (frame, status bar) or of the TV. In the game only its screen is used.
using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Globalization;
using System.Windows.Forms;

namespace StremioVI
{
    enum PhoneMode { Portrait, Landscape, TV }

    static class Theme
    {
        public static readonly Color Accent = Color.FromArgb(123, 91, 245);
        public static readonly Color AccentDark = Color.FromArgb(78, 52, 190);

        public static GraphicsPath Rounded(RectangleF r, float rad)
        {
            var p = new GraphicsPath();
            float d = Math.Max(1f, Math.Min(rad * 2, Math.Min(r.Width, r.Height)));
            p.AddArc(r.X, r.Y, d, d, 180, 90);
            p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
            p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
            p.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
            p.CloseFigure();
            return p;
        }

        // logo: purple circle with a "play"
        public static void DrawLogo(Graphics g, float cx, float cy, float size)
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            var r = new RectangleF(cx - size / 2, cy - size / 2, size, size);
            using (var br = new LinearGradientBrush(r, Color.FromArgb(150, 120, 255), AccentDark, 45f))
            using (var path = Rounded(r, size * 0.28f))
                g.FillPath(br, path);
            float t = size * 0.36f;
            var tri = new[] {
                new PointF(cx - t * 0.42f, cy - t * 0.55f),
                new PointF(cx - t * 0.42f, cy + t * 0.55f),
                new PointF(cx + t * 0.58f, cy)
            };
            g.FillPolygon(Brushes.White, tri);
        }
    }

    // The screen: mpv draws the video here and the browser stays on top of it (transparent).
    class ScreenPanel : Control
    {
        public string Message = T.S("Loading Stremio...", "Carregando o Stremio...");
        public bool ShowLogo = true;

        public ScreenPanel()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.Opaque, true);
            BackColor = Color.Black;
        }

        protected override CreateParams CreateParams
        {
            get
            {
                var cp = base.CreateParams;
                cp.Style |= Native.WS_CLIPCHILDREN | Native.WS_CLIPSIBLINGS;
                return cp;
            }
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.Clear(Color.Black);
            float s = Math.Min(Width, Height);
            if (s < 40 || (!ShowLogo && string.IsNullOrEmpty(Message))) return;
            float logo = Math.Max(36, s * 0.16f);
            float cy = Height * 0.44f;
            Theme.DrawLogo(g, Width / 2f, cy, logo);
            if (!string.IsNullOrEmpty(Message))
            {
                g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
                using (var f = new Font("Segoe UI", Math.Max(9f, s * 0.035f), FontStyle.Regular, GraphicsUnit.Pixel))
                using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Near })
                using (var br = new SolidBrush(Color.FromArgb(220, 220, 230)))
                    g.DrawString(Message, f, br, new RectangleF(Width * 0.08f, cy + logo * 0.8f, Width * 0.84f, Height * 0.4f), sf);
            }
        }
    }

    class PhoneWindow : Form
    {
        public readonly ScreenPanel ScreenArea;
        public readonly ScreenPanel PopupArea;
        public readonly ScreenPanel Cover;
        public readonly KeyboardPanel Keyboard;
        public PhoneMode Mode = PhoneMode.Portrait;
        // inside the game: no frame (only the screen), out of sight; the image goes into the game
        public bool Bare;
        public bool KeyboardShown;
        public bool PopupShown;

        Rectangle inner, content;
        int bezel, radius, statusH, homeH, chin;
        readonly Timer clockTimer;
        readonly Timer animTimer;
        Rectangle animFrom, animTo;
        int animStart, animDur;
        bool animResize;
        Action animDone;
        public bool Animating { get { return animTimer.Enabled; } }

        public PhoneWindow()
        {
            FormBorderStyle = FormBorderStyle.None;
            ShowInTaskbar = false;
            StartPosition = FormStartPosition.Manual;
            AutoScaleMode = AutoScaleMode.None;
            BackColor = Color.FromArgb(22, 22, 28);
            Text = "Stremio";
            DoubleBuffered = true;
            SetStyle(ControlStyles.ResizeRedraw, true);

            ScreenArea = new ScreenPanel();
            PopupArea = new ScreenPanel { Message = "", ShowLogo = false, Visible = false };
            Cover = new ScreenPanel { Message = "", Visible = false };
            Keyboard = new KeyboardPanel { Visible = false };
            Controls.Add(Cover);
            Controls.Add(PopupArea);
            Controls.Add(Keyboard);
            Controls.Add(ScreenArea);
            Cover.BringToFront();

            clockTimer = new Timer { Interval = 15000 };
            clockTimer.Tick += delegate { if (Visible && Mode == PhoneMode.Portrait) Invalidate(new Rectangle(0, 0, Width, bezel + statusH + 2)); };
            clockTimer.Start();
            animTimer = new Timer { Interval = 10 };
            animTimer.Tick += OnAnim;
        }

        protected override CreateParams CreateParams
        {
            get
            {
                var cp = base.CreateParams;
                cp.ExStyle |= Native.WS_EX_TOOLWINDOW | Native.WS_EX_NOACTIVATE | Native.WS_EX_TOPMOST;
                cp.Style |= Native.WS_CLIPCHILDREN;
                return cp;
            }
        }

        protected override bool ShowWithoutActivation { get { return true; } }

        protected override void WndProc(ref Message m)
        {
            if (m.Msg == Native.WM_MOUSEACTIVATE)
            {
                m.Result = (IntPtr)Native.MA_NOACTIVATE;
                return;
            }
            base.WndProc(ref m);
        }

        // ----------------------------------------------------------- layout
        public static Size OuterSize(PhoneMode mode, Rectangle game, double portraitHeight, double landscapeWidth, double tvWidth)
        {
            int gw = Math.Max(320, game.Width), gh = Math.Max(240, game.Height);
            if (mode == PhoneMode.Portrait)
            {
                int h = (int)Math.Round(Math.Min(gh * 0.96, Math.Max(320, gh * portraitHeight)));
                int w = (int)Math.Round(h * 0.49);
                return new Size(w, h);
            }
            if (mode == PhoneMode.Landscape)
            {
                int w = (int)Math.Round(Math.Max(480, gw * landscapeWidth));
                int h = (int)Math.Round(w * 0.49);
                if (h > gh * 0.92) { h = (int)(gh * 0.92); w = (int)(h / 0.49); }
                return new Size(w, h);
            }
            {
                int w = (int)Math.Round(Math.Max(480, gw * tvWidth));
                int b = Math.Max(4, (int)Math.Round(w * 0.008));
                int c = Math.Max(10, (int)Math.Round(w * 0.018));
                int h = (int)Math.Round((w - 2 * b) * 9.0 / 16.0) + 2 * b + c;
                if (h > gh * 0.97)
                {
                    double k = gh * 0.97 / h;
                    w = (int)(w * k); h = (int)(h * k);
                }
                return new Size(w, h);
            }
        }

        void ComputeMetrics(int w, int h)
        {
            chin = 0; statusH = 0; homeH = 0;
            if (Bare)
            {
                bezel = 0;
                radius = 0;
                inner = new Rectangle(0, 0, w, h);
                content = inner;
                return;
            }
            if (Mode == PhoneMode.Portrait)
            {
                bezel = Math.Max(6, (int)Math.Round(h * 0.016));
                radius = Math.Max(14, (int)Math.Round(w * 0.12));
                statusH = Math.Max(14, (int)Math.Round(h * 0.032));
                homeH = Math.Max(10, (int)Math.Round(h * 0.022));
                inner = new Rectangle(bezel, bezel, w - 2 * bezel, h - 2 * bezel);
                content = new Rectangle(inner.X, inner.Y + statusH, inner.Width, inner.Height - statusH - homeH);
            }
            else if (Mode == PhoneMode.Landscape)
            {
                bezel = Math.Max(6, (int)Math.Round(w * 0.016));
                radius = Math.Max(14, (int)Math.Round(h * 0.12));
                inner = new Rectangle(bezel, bezel, w - 2 * bezel, h - 2 * bezel);
                content = inner;
            }
            else
            {
                bezel = Math.Max(4, (int)Math.Round(w * 0.008));
                chin = Math.Max(10, (int)Math.Round(w * 0.018));
                radius = 8;
                inner = new Rectangle(bezel, bezel, w - 2 * bezel, h - 2 * bezel - chin);
                content = inner;
            }
        }

        public void ApplyBounds(Rectangle r)
        {
            SuspendLayout();
            Bounds = r;
            ComputeMetrics(r.Width, r.Height);
            UpdateRegion(r.Width, r.Height);
            LayoutChildren();
            ResumeLayout(false);
            Invalidate();
        }

        void UpdateRegion(int w, int h)
        {
            if (!IsHandleCreated) CreateHandle();
            if (Bare)
            {
                Native.SetWindowRgn(Handle, IntPtr.Zero, true);
                return;
            }
            IntPtr rgn = Native.CreateRoundRectRgn(0, 0, w + 1, h + 1, radius * 2, radius * 2);
            Native.SetWindowRgn(Handle, rgn, true);
        }

        public void LayoutChildren()
        {
            Rectangle web = content;
            if (KeyboardShown)
            {
                double frac = Mode == PhoneMode.Portrait ? 0.40 : Mode == PhoneMode.Landscape ? 0.54 : 0.42;
                int kh = (int)Math.Round(content.Height * frac);
                Keyboard.Bounds = new Rectangle(content.X, content.Bottom - kh, content.Width, kh);
                web = new Rectangle(content.X, content.Y, content.Width, content.Height - kh);
            }
            ScreenArea.Bounds = web;
            PopupArea.Bounds = web;
            Cover.Bounds = inner;
            Keyboard.Visible = KeyboardShown;
            PopupArea.Visible = PopupShown;
            if (PopupShown) PopupArea.BringToFront();
            if (Cover.Visible) Cover.BringToFront();
        }

        public void SetKeyboard(bool show)
        {
            if (KeyboardShown == show) return;
            KeyboardShown = show;
            LayoutChildren();
            Invalidate();
        }

        public void ShowPopup(bool show)
        {
            PopupShown = show;
            LayoutChildren();
        }

        // ------------------------------------------------------------ animation
        public void StopAnim()
        {
            if (!animTimer.Enabled) return;
            animTimer.Stop();
            animDone = null;
            Cover.Visible = false;
        }

        public void Animate(Rectangle from, Rectangle to, int ms, bool resize, Action done)
        {
            animFrom = from;
            animTo = to;
            animStart = Environment.TickCount;
            animDur = Math.Max(1, ms);
            animResize = resize;
            animDone = done;
            if (resize)
            {
                Cover.Bounds = new Rectangle(0, 0, Math.Max(from.Width, to.Width), Math.Max(from.Height, to.Height));
                Cover.Visible = true;
                Cover.BringToFront();
            }
            Bounds = from;
            animTimer.Start();
        }

        void OnAnim(object s, EventArgs e)
        {
            double t = Math.Min(1.0, (Environment.TickCount - animStart) / (double)animDur);
            double k = animResize ? (t < 0.5 ? 4 * t * t * t : 1 - Math.Pow(-2 * t + 2, 3) / 2) : 1 - Math.Pow(1 - t, 3);
            var r = new Rectangle(
                (int)Math.Round(animFrom.X + (animTo.X - animFrom.X) * k),
                (int)Math.Round(animFrom.Y + (animTo.Y - animFrom.Y) * k),
                (int)Math.Round(animFrom.Width + (animTo.Width - animFrom.Width) * k),
                (int)Math.Round(animFrom.Height + (animTo.Height - animFrom.Height) * k));
            if (animResize)
            {
                Bounds = r;
                ComputeMetrics(r.Width, r.Height);
                UpdateRegion(r.Width, r.Height);
                Cover.Bounds = new Rectangle(bezel, bezel, Math.Max(1, r.Width - 2 * bezel), Math.Max(1, r.Height - 2 * bezel - chin));
                Invalidate();
            }
            else
            {
                Location = r.Location;
            }
            if (t >= 1.0)
            {
                animTimer.Stop();
                if (animResize)
                {
                    ApplyBounds(animTo);
                    Cover.Visible = false;
                }
                var d = animDone;
                animDone = null;
                if (d != null) d();
            }
        }

        // ------------------------------------------------------------- drawing
        protected override void OnPaintBackground(PaintEventArgs e) { }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            int w = ClientSize.Width, h = ClientSize.Height;
            g.Clear(Color.Black);
            if (Bare) return;
            var body = new RectangleF(0, 0, w, h);
            if (Mode == PhoneMode.TV)
            {
                using (var br = new LinearGradientBrush(body, Color.FromArgb(30, 30, 34), Color.FromArgb(12, 12, 14), 90f))
                using (var p = Theme.Rounded(body, radius))
                    g.FillPath(br, p);
                g.FillRectangle(Brushes.Black, inner);
                // the TV's "chin" with the name and the LED
                float cy = h - chin / 2f - bezel / 2f;
                using (var f = new Font("Segoe UI", Math.Max(7f, chin * 0.42f), FontStyle.Bold, GraphicsUnit.Pixel))
                using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                using (var br = new SolidBrush(Color.FromArgb(120, 120, 135)))
                    g.DrawString("STREMIO", f, br, new RectangleF(0, cy - chin / 2f, w, chin), sf);
                float led = Math.Max(3f, chin * 0.18f);
                using (var br = new SolidBrush(Color.FromArgb(200, 255, 70, 70)))
                    g.FillEllipse(br, w - bezel * 3 - led * 2, cy - led / 2, led, led);
                return;
            }

            // body of the phone
            using (var br = new LinearGradientBrush(body, Color.FromArgb(58, 58, 66), Color.FromArgb(18, 18, 22), 60f))
            using (var p = Theme.Rounded(body, radius))
                g.FillPath(br, p);
            using (var pen = new Pen(Color.FromArgb(90, 255, 255, 255), Math.Max(1f, bezel * 0.18f)))
            using (var p = Theme.Rounded(new RectangleF(1, 1, w - 2, h - 2), radius - 1))
                g.DrawPath(pen, p);
            float ir = Math.Max(4, radius - bezel);
            using (var p = Theme.Rounded(inner, ir))
                g.FillPath(Brushes.Black, p);

            if (Mode == PhoneMode.Portrait)
            {
                // status bar
                var sb = new RectangleF(inner.X + ir * 0.55f, inner.Y, inner.Width - ir * 1.1f, statusH);
                using (var f = new Font("Segoe UI Semibold", statusH * 0.52f, FontStyle.Regular, GraphicsUnit.Pixel))
                using (var sf = new StringFormat { LineAlignment = StringAlignment.Center })
                    g.DrawString(DateTime.Now.ToString("HH:mm", CultureInfo.InvariantCulture), f, Brushes.White, sb, sf);
                // camera
                float cam = statusH * 0.42f;
                g.FillEllipse(Brushes.Black, inner.X + inner.Width / 2f - cam / 2, inner.Y + statusH / 2f - cam / 2, cam, cam);
                using (var pen = new Pen(Color.FromArgb(60, 60, 70), 1.2f))
                    g.DrawEllipse(pen, inner.X + inner.Width / 2f - cam / 2, inner.Y + statusH / 2f - cam / 2, cam, cam);
                DrawStatusIcons(g, sb.Right, inner.Y + statusH / 2f, statusH);
                // "home" indicator
                float hw = inner.Width * 0.34f, hh = Math.Max(3f, homeH * 0.22f);
                using (var p = Theme.Rounded(new RectangleF(inner.X + (inner.Width - hw) / 2, content.Bottom + (homeH - hh) / 2, hw, hh), hh / 2))
                using (var br = new SolidBrush(Color.FromArgb(220, 235, 235, 240)))
                    g.FillPath(br, p);
            }
            else
            {
                // camera at the edge (phone in landscape)
                float cam = Math.Max(4f, bezel * 0.55f);
                g.FillEllipse(Brushes.Black, bezel / 2f - cam / 2, h / 2f - cam / 2, cam, cam);
            }
        }

        static void DrawStatusIcons(Graphics g, float right, float cy, float sh)
        {
            float u = sh * 0.12f;
            // battery
            float bw = sh * 0.95f, bh = sh * 0.46f;
            var bat = new RectangleF(right - bw - u, cy - bh / 2, bw, bh);
            using (var pen = new Pen(Color.FromArgb(230, 255, 255, 255), Math.Max(1f, u * 0.8f)))
            using (var p = Theme.Rounded(bat, bh * 0.25f))
                g.DrawPath(pen, p);
            g.FillRectangle(Brushes.White, bat.Right + u * 0.2f, cy - bh * 0.18f, u * 0.6f, bh * 0.36f);
            using (var p = Theme.Rounded(new RectangleF(bat.X + u * 1.1f, bat.Y + u * 1.1f, (bat.Width - u * 2.2f) * 0.8f, bat.Height - u * 2.2f), bh * 0.12f))
                g.FillPath(Brushes.White, p);
            // signal
            float x = bat.X - u * 3 - sh * 0.9f;
            for (int i = 0; i < 4; i++)
            {
                float bh2 = sh * (0.18f + 0.1f * i);
                g.FillRectangle(Brushes.White, x + i * sh * 0.2f, cy + sh * 0.25f - bh2, sh * 0.13f, bh2);
            }
            // "5G"
            using (var f = new Font("Segoe UI Semibold", sh * 0.42f, FontStyle.Regular, GraphicsUnit.Pixel))
            using (var sf = new StringFormat { Alignment = StringAlignment.Far, LineAlignment = StringAlignment.Center })
                g.DrawString("5G", f, Brushes.White, new RectangleF(x - sh * 1.6f, cy - sh / 2, sh * 1.5f, sh), sf);
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing)
            {
                clockTimer.Dispose();
                animTimer.Dispose();
            }
            base.Dispose(disposing);
        }
    }
}
