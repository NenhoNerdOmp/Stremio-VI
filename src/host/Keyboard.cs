// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Stremio VI contributors
//
// On-screen phone keyboard (used with the D-pad of the controller).
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Windows.Forms;

namespace StremioVI
{
    class KeyboardPanel : Control
    {
        public class Key
        {
            public string Label;
            public string Text;
            public int Act;
            public float W;
        }

        public const int ACT_CHAR = 0, ACT_SHIFT = 1, ACT_BACK = 2, ACT_LAYOUT = 3, ACT_SPACE = 4, ACT_OK = 5;

        List<List<Key>> rows = new List<List<Key>>();
        string layout = "abc";
        int selR, selC;
        public bool Shift, Caps;
        public string Value = "";
        public string Placeholder = "";
        public bool Password;
        long flashUntil;
        Key flashKey;
        readonly Timer flashTimer;

        public KeyboardPanel()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
            BackColor = Color.FromArgb(16, 16, 24);
            SetLayout("abc");
            selR = 1; selC = 4;
            flashTimer = new Timer { Interval = 130 };
            flashTimer.Tick += delegate { flashTimer.Stop(); Invalidate(); };
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing) flashTimer.Dispose();
            base.Dispose(disposing);
        }

        static Key K(string label, string text, int act, float w)
        {
            return new Key { Label = label, Text = text, Act = act, W = w };
        }

        static List<Key> Chars(string s)
        {
            var l = new List<Key>();
            foreach (char c in s) l.Add(K(c.ToString(), c.ToString(), ACT_CHAR, 1f));
            return l;
        }

        static List<Key> Join(params object[] parts)
        {
            var l = new List<Key>();
            foreach (object p in parts)
            {
                var k = p as Key;
                if (k != null) l.Add(k);
                else l.AddRange((List<Key>)p);
            }
            return l;
        }

        public void SetLayout(string name)
        {
            layout = name;
            rows = new List<List<Key>>();
            if (name == "123")
            {
                rows.Add(Chars("1234567890"));
                rows.Add(Chars("@#$%&*-+=_"));
                rows.Add(Join(Chars("!?/\\:;'\""), K("⌫", "", ACT_BACK, 2f)));
                rows.Add(Chars("()[]{}<>~|"));
                rows.Add(Join(K("ABC", "abc", ACT_LAYOUT, 1.5f), K("áé", "acc", ACT_LAYOUT, 1.2f), K(",", ",", ACT_CHAR, 1f),
                    K(T.S("space", "espaço"), " ", ACT_SPACE, 3.6f), K(".", ".", ACT_CHAR, 1f), K("OK", "", ACT_OK, 1.7f)));
            }
            else if (name == "acc")
            {
                rows.Add(Chars("áàâãäéèêëí"));
                rows.Add(Chars("ìîïóòôõöúù"));
                rows.Add(Join(K("⇧", "", ACT_SHIFT, 1.5f), Chars("ûüçñý€£°"), K("⌫", "", ACT_BACK, 1.5f)));
                rows.Add(Join(K("ABC", "abc", ACT_LAYOUT, 1.5f), K("?123", "123", ACT_LAYOUT, 1.2f), K(",", ",", ACT_CHAR, 1f),
                    K(T.S("space", "espaço"), " ", ACT_SPACE, 3.6f), K(".", ".", ACT_CHAR, 1f), K("OK", "", ACT_OK, 1.7f)));
            }
            else
            {
                layout = "abc";
                rows.Add(Chars("qwertyuiop"));
                rows.Add(Chars(T.S("asdfghjkl'", "asdfghjklç")));
                rows.Add(Join(K("⇧", "", ACT_SHIFT, 1.5f), Chars("zxcvbnm"), K("⌫", "", ACT_BACK, 1.5f)));
                rows.Add(Join(K("?123", "123", ACT_LAYOUT, 1.5f), K("áé", "acc", ACT_LAYOUT, 1.2f), K("@", "@", ACT_CHAR, 1f),
                    K(T.S("space", "espaço"), " ", ACT_SPACE, 3.6f), K(".", ".", ACT_CHAR, 1f), K("OK", "", ACT_OK, 1.7f)));
            }
            if (selR >= rows.Count) selR = rows.Count - 1;
            if (selC >= rows[selR].Count) selC = rows[selR].Count - 1;
            Invalidate();
        }

        public void Reset(string kind, string value, string placeholder)
        {
            Password = kind == "password";
            Value = value ?? "";
            Placeholder = placeholder ?? "";
            Shift = false;
            Caps = false;
            SetLayout(kind == "number" || kind == "tel" ? "123" : "abc");
            Invalidate();
        }

        public Key Selected { get { return rows[selR][selC]; } }

        float RowWidth(int r)
        {
            float t = 0;
            foreach (var k in rows[r]) t += k.W;
            return t;
        }

        float CenterOf(int r, int c)
        {
            float x = 0;
            for (int i = 0; i < c; i++) x += rows[r][i].W;
            return (x + rows[r][c].W / 2) / RowWidth(r);
        }

        public void MoveSel(int dx, int dy)
        {
            if (dy != 0)
            {
                float cx = CenterOf(selR, selC);
                int nr = (selR + dy + rows.Count) % rows.Count;
                int best = 0;
                float bestD = float.MaxValue;
                for (int i = 0; i < rows[nr].Count; i++)
                {
                    float d = Math.Abs(CenterOf(nr, i) - cx);
                    if (d < bestD) { bestD = d; best = i; }
                }
                selR = nr;
                selC = best;
            }
            else if (dx != 0)
            {
                int n = rows[selR].Count;
                selC = (selC + dx + n) % n;
            }
            Invalidate();
        }

        public void Flash(Key k)
        {
            flashKey = k;
            flashUntil = Environment.TickCount + 120;
            Invalidate();
            flashTimer.Stop();
            flashTimer.Start();
        }

        public string Apply(Key k)
        {
            if (k.Act != ACT_CHAR) return k.Text;
            string t = k.Text;
            if (Shift || Caps) t = t.ToUpperInvariant();
            if (Shift && !Caps) { Shift = false; Invalidate(); }
            return t;
        }

        public void ToggleShift()
        {
            if (Caps) { Caps = false; Shift = false; }
            else if (Shift) { Caps = true; }
            else Shift = true;
            Invalidate();
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            g.Clear(BackColor);
            int w = Width, h = Height;
            if (w < 50 || h < 50 || rows.Count == 0) return;
            float pad = Math.Max(3f, Math.Min(w, h) * 0.012f);
            float previewH = Math.Max(22f, h * 0.17f);

            // preview of the text field
            var pr = new RectangleF(pad * 2, pad * 1.5f, w - pad * 4, previewH - pad * 2);
            using (var br = new SolidBrush(Color.FromArgb(34, 33, 48)))
            using (var p = Theme.Rounded(pr, pr.Height / 2))
                g.FillPath(br, p);
            string shown = Password ? new string('•', Value.Length) : Value;
            bool empty = shown.Length == 0;
            using (var f = new Font("Segoe UI", Math.Max(9f, pr.Height * 0.5f), FontStyle.Regular, GraphicsUnit.Pixel))
            using (var sf = new StringFormat { LineAlignment = StringAlignment.Center, Trimming = StringTrimming.None, FormatFlags = StringFormatFlags.NoWrap })
            using (var br = new SolidBrush(empty ? Color.FromArgb(130, 130, 150) : Color.White))
            {
                string txt = empty ? (Placeholder.Length > 0 ? Placeholder : T.S("Type...", "Digite...")) : shown;
                var tr = new RectangleF(pr.X + pr.Height * 0.5f, pr.Y, pr.Width - pr.Height, pr.Height);
                // shows the end of the text when it does not fit
                SizeF sz = g.MeasureString(txt + "|", f);
                if (!empty && sz.Width > tr.Width)
                {
                    sf.Alignment = StringAlignment.Far;
                }
                g.DrawString(empty ? txt : txt + "|", f, br, tr, sf);
            }

            // keys
            float top = previewH + pad * 0.5f;
            float rowH = (h - top - pad) / rows.Count;
            using (var fKey = new Font("Segoe UI", Math.Max(9f, rowH * 0.4f), FontStyle.Regular, GraphicsUnit.Pixel))
            using (var fSmall = new Font("Segoe UI Semibold", Math.Max(8f, rowH * 0.3f), FontStyle.Regular, GraphicsUnit.Pixel))
            using (var sf = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
            {
                for (int r = 0; r < rows.Count; r++)
                {
                    float total = RowWidth(r);
                    float unit = (w - pad * 2) / total;
                    float x = pad;
                    for (int c = 0; c < rows[r].Count; c++)
                    {
                        var k = rows[r][c];
                        var kr = new RectangleF(x + pad * 0.5f, top + r * rowH + pad * 0.5f, k.W * unit - pad, rowH - pad);
                        x += k.W * unit;
                        bool sel = r == selR && c == selC;
                        bool flash = k == flashKey && Environment.TickCount - flashUntil < 0;
                        Color fill = k.Act == ACT_OK ? Theme.Accent
                            : (k.Act == ACT_CHAR ? Color.FromArgb(44, 42, 60) : Color.FromArgb(62, 58, 84));
                        if (k.Act == ACT_SHIFT && (Shift || Caps)) fill = Color.FromArgb(200, 200, 215);
                        if (sel) fill = flash ? Color.White : Color.FromArgb(150, 120, 255);
                        using (var br = new SolidBrush(fill))
                        using (var p = Theme.Rounded(kr, Math.Min(kr.Height, kr.Width) * 0.18f))
                        {
                            g.FillPath(br, p);
                            if (sel)
                                using (var pen = new Pen(Color.White, Math.Max(1.5f, pad * 0.6f)))
                                    g.DrawPath(pen, p);
                        }
                        string label = k.Label;
                        if (k.Act == ACT_CHAR && (Shift || Caps)) label = label.ToUpperInvariant();
                        if (k.Act == ACT_SHIFT && Caps) label = "⇪";
                        Color tc = (k.Act == ACT_SHIFT && (Shift || Caps)) || (sel && flash) ? Color.Black : Color.White;
                        using (var br = new SolidBrush(tc))
                            g.DrawString(label, k.Act == ACT_CHAR ? fKey : fSmall, br, kr, sf);
                    }
                }
            }
            if (flashKey != null && Environment.TickCount - flashUntil >= 0) flashKey = null;
        }
    }
}
