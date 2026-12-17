// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// Small transparent windows on top of the game, used only in 2D mode ([Screen3D] Allow2D=1): the app's
// icon next to the phone, the hint of the TV and short messages.
using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Drawing.Text;
using System.Windows.Forms;

namespace StremioVI
{
    class LayeredWindow : Form
    {
        public LayeredWindow()
        {
            FormBorderStyle = FormBorderStyle.None;
            ShowInTaskbar = false;
            StartPosition = FormStartPosition.Manual;
            AutoScaleMode = AutoScaleMode.None;
            Size = new Size(1, 1);
            Text = Program.Name;
        }

        protected override CreateParams CreateParams
        {
            get
            {
                var cp = base.CreateParams;
                cp.ExStyle |= Native.WS_EX_LAYERED | Native.WS_EX_TOOLWINDOW | Native.WS_EX_NOACTIVATE | Native.WS_EX_TOPMOST | Native.WS_EX_TRANSPARENT;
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

        public void Present(Bitmap bmp, int x, int y, byte alpha)
        {
            if (!IsHandleCreated) CreateHandle();
            IntPtr screenDc = Native.GetDC(IntPtr.Zero);
            IntPtr memDc = Native.CreateCompatibleDC(screenDc);
            IntPtr hBmp = IntPtr.Zero, old = IntPtr.Zero;
            try
            {
                hBmp = bmp.GetHbitmap(Color.FromArgb(0));
                old = Native.SelectObject(memDc, hBmp);
                var size = new Native.SIZE { cx = bmp.Width, cy = bmp.Height };
                var src = new Native.POINT { X = 0, Y = 0 };
                var dst = new Native.POINT { X = x, Y = y };
                var blend = new Native.BLENDFUNCTION { BlendOp = 0, BlendFlags = 0, SourceConstantAlpha = alpha, AlphaFormat = 1 };
                Native.UpdateLayeredWindow(Handle, screenDc, ref dst, ref size, memDc, ref src, 0, ref blend, 2);
            }
            finally
            {
                Native.ReleaseDC(IntPtr.Zero, screenDc);
                if (hBmp != IntPtr.Zero)
                {
                    Native.SelectObject(memDc, old);
                    Native.DeleteObject(hBmp);
                }
                Native.DeleteDC(memDc);
            }
            if (!Visible) Show();
            Native.KeepOnTop(Handle);
        }
    }

    static class OverlayArt
    {
        static Graphics G(Bitmap b)
        {
            var g = Graphics.FromImage(b);
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAlias;
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.Clear(Color.Transparent);
            return g;
        }

        public static void Badge(Graphics g, string text, RectangleF r)
        {
            using (var p = Theme.Rounded(r, r.Height / 2))
            {
                using (var br = new SolidBrush(Color.FromArgb(235, 20, 20, 26)))
                    g.FillPath(br, p);
                using (var pen = new Pen(Color.FromArgb(230, 255, 255, 255), Math.Max(1.2f, r.Height * 0.07f)))
                    g.DrawPath(pen, p);
            }
            using (var f = new Font("Segoe UI", r.Height * 0.48f, FontStyle.Bold, GraphicsUnit.Pixel))
            using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                g.DrawString(text, f, Brushes.White, r, sf);
        }

        // the "Stremio" icon that shows up next to the phone
        public static Bitmap DockIcon(float s, string button)
        {
            int w = (int)(128 * s), h = (int)(150 * s);
            var b = new Bitmap(w, h, PixelFormat.Format32bppArgb);
            using (var g = G(b))
            {
                var panel = new RectangleF(4 * s, 4 * s, w - 8 * s, h - 8 * s);
                using (var p = Theme.Rounded(panel, 22 * s))
                using (var br = new SolidBrush(Color.FromArgb(170, 10, 10, 16)))
                    g.FillPath(br, p);
                Theme.DrawLogo(g, w / 2f, 58 * s, 72 * s);
                using (var f = new Font("Segoe UI Semibold", 17 * s, FontStyle.Regular, GraphicsUnit.Pixel))
                using (var sf = new StringFormat { Alignment = StringAlignment.Center })
                    g.DrawString("Stremio", f, Brushes.White, new RectangleF(0, 100 * s, w, 24 * s), sf);
                if (!string.IsNullOrEmpty(button))
                    Badge(g, button, new RectangleF(w - 50 * s, 12 * s, 40 * s, 26 * s));
            }
            return b;
        }

        public static Bitmap Pill(string button, string text, float s)
        {
            using (var f = new Font("Segoe UI Semibold", 18 * s, FontStyle.Regular, GraphicsUnit.Pixel))
            {
                SizeF sz;
                using (var tmp = new Bitmap(1, 1))
                using (var tg = Graphics.FromImage(tmp))
                    sz = tg.MeasureString(text, f);
                float bw = string.IsNullOrEmpty(button) ? 0 : 52 * s;
                int w = (int)(sz.Width + bw + 44 * s), h = (int)(48 * s);
                var b = new Bitmap(Math.Max(10, w), Math.Max(10, h), PixelFormat.Format32bppArgb);
                using (var g = G(b))
                {
                    var r = new RectangleF(2 * s, 2 * s, w - 4 * s, h - 4 * s);
                    using (var p = Theme.Rounded(r, r.Height / 2))
                    {
                        using (var br = new SolidBrush(Color.FromArgb(225, 16, 14, 28)))
                            g.FillPath(br, p);
                        using (var pen = new Pen(Color.FromArgb(200, Theme.Accent), 2 * s))
                            g.DrawPath(pen, p);
                    }
                    float x = 18 * s;
                    if (bw > 0)
                    {
                        Badge(g, button, new RectangleF(x, (h - 28 * s) / 2, 40 * s, 28 * s));
                        x += bw;
                    }
                    using (var sf = new StringFormat { LineAlignment = StringAlignment.Center })
                        g.DrawString(text, f, Brushes.White, new RectangleF(x, 0, w - x, h), sf);
                }
                return b;
            }
        }
    }
}
