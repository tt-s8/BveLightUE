// The settings panel: one tab per category, a row per setting, and Save / Reload buttons. The same
// panel is put into BVE's own settings window and into our stand-alone window.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace BveLightUESettings
{
    internal sealed class SettingsPanel : UserControl
    {
        private sealed class Row
        {
            public Setting S;
            public Control Editor;
            public Label State;       // "既定" when the key is not in the file
            public bool Dirty;
            public decimal Loaded;    // Kind.Int: the value as loaded (a number field is dirty only when it differs)
        }

        public const string RestartNote = "保存すると、「" + Category.AfterRestart + "」と書かれた設定のほかは走行中でもすぐに反映されます。";

        private static readonly Color WhenColor = Color.FromArgb(0xA0, 0x52, 0x00);
        private readonly List<Row> rows = new List<Row>();
        private readonly List<TableLayoutPanel> tables = new List<TableLayoutPanel>();
        private readonly Label status;
        private readonly ToolTip tips = new ToolTip();
        private bool loading;

        public SettingsPanel()
        {
            Dock = DockStyle.Fill;
            var tabs = new TabControl { Dock = DockStyle.Fill, Multiline = true };
            foreach (Category c in Catalog.Build()) tabs.TabPages.Add(BuildPage(c));

            var bar = new FlowLayoutPanel { Dock = DockStyle.Bottom, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, Padding = new Padding(4), WrapContents = true };
            var save = new Button { Text = "保存", AutoSize = true };
            save.Click += delegate { Guard(delegate { Save(); }); };
            // drops what was not saved (reads the file again)
            var reload = new Button { Text = "変更を取り消す", AutoSize = true };
            reload.Click += delegate { Guard(delegate { LoadValues(); SetStatus("保存していない変更を取り消しました。", false); }); };
            status = new Label { AutoSize = true, Margin = new Padding(8, 8, 0, 0), MaximumSize = new Size(560, 0), Text = RestartNote };
            bar.Controls.AddRange(new Control[] { save, reload, status });

            Controls.Add(tabs);
            Controls.Add(bar);
            LoadValues();
        }

        public bool Dirty
        {
            get { foreach (Row r in rows) if (r.Dirty) return true; return false; }
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing) tips.Dispose();
            base.Dispose(disposing);
        }

        private TabPage BuildPage(Category c)
        {
            var page = new TabPage(c.Title) { UseVisualStyleBackColor = true };
            var scroll = new Panel { Dock = DockStyle.Fill, AutoScroll = true };
            var table = new TableLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 4, Location = new Point(4, 4) };
            table.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            table.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            table.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            table.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            // One layout pass at the end: a table that sizes itself laid all of its rows out again for
            // every control added, which made building the panel take a second (2026-12-03).
            table.SuspendLayout();
            tables.Add(table);
            int r = 0;
            if (c.Note != null)
            {
                var note = new Label { Text = c.Note, AutoSize = true, MaximumSize = new Size(620, 0), Margin = new Padding(3, 3, 3, 10) };
                table.Controls.Add(note, 0, r);
                table.SetColumnSpan(note, 4);
                r++;
            }
            foreach (Setting s in c.Items)
            {
                if (s.Kind == Kind.Heading)
                {
                    var bold = new Font(Font, FontStyle.Bold);
                    var head = new Label { Text = s.Label, AutoSize = true, Font = bold, Margin = new Padding(3, r == 0 ? 3 : 16, 3, 2) };
                    head.Disposed += delegate { bold.Dispose(); };
                    table.Controls.Add(head, 0, r);
                    table.SetColumnSpan(head, 4);
                    r++;
                    if (s.Help != null) AddHelp(table, s.Help, 0, ref r);
                    continue;
                }
                if (s.Kind == Kind.Action)
                {
                    var button = new Button { Text = s.Label, AutoSize = true, Margin = new Padding(3, 6, 3, 3) };
                    string action = s.Key;
                    button.Click += delegate { Guard(delegate { RunAction(action); }); };
                    table.Controls.Add(button, 1, r);
                    table.SetColumnSpan(button, 3);
                    r++;
                    if (s.Help != null) AddHelp(table, s.Help, 1, ref r);
                    continue;
                }
                var row = new Row { S = s };
                var label = new Label { Text = s.Label, AutoSize = true, Anchor = AnchorStyles.Left, Margin = new Padding(3, 6, 8, 3) };
                row.Editor = MakeEditor(s, row);
                row.State = new Label { AutoSize = true, Anchor = AnchorStyles.Left, ForeColor = SystemColors.GrayText, MaximumSize = new Size(260, 0), Margin = new Padding(8, 6, 3, 3) };
                string tip = (s.VrSwitch ? "[UE] Args の -BveVR -vr" : s.Token != null ? "[UE] Args の " + s.Token : "[" + s.Section + "] " + s.Key)
                             + (s.Help != null ? "\n" + s.Help : "");
                tips.SetToolTip(label, tip);
                tips.SetToolTip(row.Editor, tip);
                // when a change takes effect, for the settings that do not apply at once
                var when = new Label { Text = s.When ?? "", AutoSize = true, Anchor = AnchorStyles.Left, ForeColor = WhenColor, Margin = new Padding(8, 6, 3, 3) };
                if (s.When != null) tips.SetToolTip(when, s.When == Category.AfterRestart ? "BVE を次に起動したときに反映されます" : s.When);
                table.Controls.Add(label, 0, r);
                table.Controls.Add(row.Editor, 1, r);
                table.Controls.Add(when, 2, r);
                table.Controls.Add(row.State, 3, r);
                rows.Add(row);
                r++;
                // what the setting does, in small grey text under its editor (also in the tooltip)
                if (s.Help != null) AddHelp(table, s.Help, 1, ref r);
            }
            table.ResumeLayout();
            scroll.Controls.Add(table);
            page.Controls.Add(scroll);
            return page;
        }

        private void AddHelp(TableLayoutPanel table, string text, int column, ref int r)
        {
            var help = new Label { Text = text, AutoSize = true, ForeColor = SystemColors.GrayText, MaximumSize = new Size(520, 0), Margin = new Padding(3, 0, 3, 6) };
            table.Controls.Add(help, column, r);
            table.SetColumnSpan(help, 4 - column);
            r++;
        }

        // the buttons in the tabs (Category.Action)
        private void RunAction(string action)
        {
            switch (action)
            {
                // NVIDIA DLSS is not part of the add-on: the user installs it from NVIDIA's release (DlssInstall.cs)
                case "dlss": using (var f = new DlssInstallForm()) f.ShowDialog(FindForm()); break;
                case "ini": Process.Start("notepad.exe", "\"" + Ini.FilePath + "\""); break;
                default: throw new InvalidOperationException("unknown action " + action);
            }
        }

        private Control MakeEditor(Setting s, Row row)
        {
            EventHandler changed = delegate { if (!loading) { row.Dirty = true; ShowState(row); SetStatus("未保存の変更があります。", false); } };
            switch (s.Kind)
            {
                case Kind.Bool:
                {
                    var cb = new CheckBox { AutoSize = true, Text = "オン", Margin = new Padding(3, 4, 3, 3) };
                    cb.CheckedChanged += changed;
                    return cb;
                }
                case Kind.Choice:
                case Kind.Combo:
                {
                    var cb = new ComboBox { Width = 260, DropDownStyle = s.Kind == Kind.Choice ? ComboBoxStyle.DropDownList : ComboBoxStyle.DropDown };
                    for (int i = 0; i < s.Values.Length; i++) cb.Items.Add(new Item(s.Values[i], s.Labels[i]));
                    // the open list as wide as its longest entry (the names of graphics cards are long)
                    int widest = cb.Width;
                    foreach (object it in cb.Items)
                        widest = Math.Max(widest, TextRenderer.MeasureText(it.ToString(), cb.Font).Width + SystemInformation.VerticalScrollBarWidth);
                    cb.DropDownWidth = widest;
                    cb.SelectedIndexChanged += changed;
                    cb.TextChanged += changed;
                    return cb;
                }
                case Kind.Int:
                {
                    var n = new NumericUpDown { Width = 90, Minimum = s.Min, Maximum = s.Max };
                    // Tab or an arrow key leaving the field is not a change; typed text counts only when it differs from the loaded number
                    n.ValueChanged += delegate { if (n.Value != row.Loaded) changed(n, EventArgs.Empty); };
                    n.KeyUp += delegate
                    {
                        decimal typed;
                        if (!decimal.TryParse(n.Text, NumberStyles.Integer, CultureInfo.CurrentCulture, out typed) || typed != row.Loaded) changed(n, EventArgs.Empty);
                    };
                    return n;
                }
                case Kind.Float:
                {
                    var n = new NumericUpDown
                    {
                        Width = 90,
                        DecimalPlaces = s.Decimals,
                        Minimum = (decimal)s.FMin,
                        Maximum = (decimal)s.FMax,
                        Increment = (decimal)s.Step
                    };
                    n.ValueChanged += delegate { if (n.Value != row.Loaded) changed(n, EventArgs.Empty); };
                    n.KeyUp += delegate
                    {
                        decimal typed;
                        if (!decimal.TryParse(n.Text, NumberStyles.Number, CultureInfo.CurrentCulture, out typed) || typed != row.Loaded) changed(n, EventArgs.Empty);
                    };
                    return n;
                }
                case Kind.Key:
                {
                    var cb = new ComboBox { Width = 90, DropDownStyle = ComboBoxStyle.DropDown };
                    cb.Items.AddRange(KeyNames.Common());
                    cb.SelectedIndexChanged += changed;
                    cb.TextChanged += changed;
                    return cb;
                }
                case Kind.Path:
                {
                    var p = new FlowLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, WrapContents = false, Margin = Padding.Empty };
                    var tb = new TextBox { Width = s.Width };
                    tb.TextChanged += changed;
                    var browse = new Button { Text = "...", Width = 30, Height = tb.Height };
                    browse.Click += delegate
                    {
                        Guard(delegate
                        {
                            using (var dlg = new OpenFileDialog { Filter = "BveLightUE.exe|*.exe", FileName = tb.Text })
                                if (dlg.ShowDialog(this) == DialogResult.OK) tb.Text = dlg.FileName;
                        });
                    };
                    p.Controls.Add(tb);
                    p.Controls.Add(browse);
                    p.Tag = tb;
                    return p;
                }
                default:  // Text, Hotkey
                {
                    var tb = new TextBox { Width = s.Kind == Kind.Hotkey ? 120 : s.Width };
                    tb.TextChanged += changed;
                    return tb;
                }
            }
        }

        private sealed class Item
        {
            public readonly string Value, Label;
            public Item(string value, string label) { Value = value; Label = label; }
            public override string ToString() { return Label; }
        }

        // Puts the effective values into the controls: the file's value, or the default when the key is absent.
        public void LoadValues()
        {
            loading = true;
            foreach (TableLayoutPanel t in tables) t.SuspendLayout();  // the texts next to the editors change their width
            try
            {
                foreach (Row r in rows)
                {
                    // the VR settings live in [UE] Args (VrArgs.cs), the others in their own key
                    string v = r.S.VrSwitch ? (VrArgs.VrEnabled() ? "1" : "0")
                             : r.S.Token != null ? VrArgs.Read(r.S.Token)
                             : Ini.Read(r.S.Section, r.S.Key);
                    SetEditor(r, v ?? r.S.Default);
                    r.Dirty = false;
                    ShowState(r);
                }
            }
            finally
            {
                foreach (TableLayoutPanel t in tables) t.ResumeLayout();
                loading = false;
            }
        }

        // Next to a setting: nothing while it has its default value; otherwise what the default is.
        private void ShowState(Row r)
        {
            string def = DefaultText(r.S);
            string tail = def != null && !IsDefault(r) ? "既定: " + def : "";
            r.State.Text = r.Dirty ? "変更あり" + (tail.Length > 0 ? " (" + tail + ")" : "") : tail;
        }

        private static bool IsDefault(Row r)
        {
            string error;
            string v = GetValue(r, out error);
            if (v == null) return false;
            Setting s = r.S;
            switch (s.Kind)
            {
                case Kind.Bool: return v == (s.Default == "1" ? "1" : "0");
                case Kind.Int:
                case Kind.Key: return v == s.Default;  // both are written as plain numbers
                case Kind.Float:
                {
                    decimal a, b;
                    return decimal.TryParse(v, NumberStyles.Number, CultureInfo.InvariantCulture, out a)
                        && decimal.TryParse(s.Default, NumberStyles.Number, CultureInfo.InvariantCulture, out b) && a == b;
                }
                case Kind.Choice:
                case Kind.Combo:
                    // an empty default ("既定 (epic)") is also met by choosing what it stands for ("epic")
                    if (string.Equals(v.Trim(), s.Default, StringComparison.OrdinalIgnoreCase)) return true;
                    return s.Default.Length == 0 && string.Equals(v.Trim(), DefaultText(s), StringComparison.OrdinalIgnoreCase);
                default: return string.Equals(v.Trim(), s.Default, StringComparison.OrdinalIgnoreCase);
            }
        }

        private static string DefaultText(Setting s)
        {
            switch (s.Kind)
            {
                case Kind.Bool: return s.Default == "1" ? "オン" : "オフ";
                case Kind.Float: return s.Default;
                case Kind.Key: return KeyNames.Name(int.Parse(s.Default, CultureInfo.InvariantCulture));
                case Kind.Choice:
                case Kind.Combo:
                    for (int i = 0; i < s.Values.Length; i++)
                        if (string.Equals(s.Values[i], s.Default, StringComparison.OrdinalIgnoreCase))
                        {
                            // "既定 (epic)" -> "epic", "オフ (既定)" -> "オフ": shown after "既定: "
                            string l = s.Labels[i];
                            if (l.StartsWith("既定 (", StringComparison.Ordinal) && l.EndsWith(")", StringComparison.Ordinal)) return l.Substring(4, l.Length - 5);
                            if (l.EndsWith(" (既定)", StringComparison.Ordinal)) return l.Substring(0, l.Length - 5);
                            return l;
                        }
                    return s.Default;
                case Kind.Path: return null;
                default: return s.Default.Length == 0 ? "空欄" : s.Default;
            }
        }

        private static void SetEditor(Row r, string v)
        {
            Setting s = r.S;
            v = (v ?? "").Trim();
            switch (s.Kind)
            {
                case Kind.Bool:
                {
                    int n;
                    ((CheckBox)r.Editor).Checked = int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out n) ? n != 0 : s.Default == "1";
                    break;
                }
                case Kind.Choice:
                case Kind.Combo:
                {
                    var cb = (ComboBox)r.Editor;
                    int idx = -1;
                    for (int i = 0; i < cb.Items.Count; i++)
                        if (string.Equals(((Item)cb.Items[i]).Value, v, StringComparison.OrdinalIgnoreCase)) idx = i;
                    if (idx < 0 && s.Kind == Kind.Choice)
                    {
                        // a value this window does not know: keep it selectable so that nothing is lost
                        cb.Items.Add(new Item(v, v + " (ファイルの値)"));
                        idx = cb.Items.Count - 1;
                    }
                    if (idx >= 0) cb.SelectedIndex = idx;
                    else cb.Text = v;
                    break;
                }
                case Kind.Int:
                {
                    var n = (NumericUpDown)r.Editor;
                    int x;
                    if (!int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out x)) x = int.Parse(s.Default, CultureInfo.InvariantCulture);
                    n.Value = Math.Max(s.Min, Math.Min(s.Max, x));
                    r.Loaded = n.Value;
                    break;
                }
                case Kind.Float:
                {
                    var n = (NumericUpDown)r.Editor;
                    decimal x;
                    if (!decimal.TryParse(v, NumberStyles.Number, CultureInfo.InvariantCulture, out x))
                        x = decimal.Parse(s.Default, CultureInfo.InvariantCulture);
                    n.Value = Math.Max(n.Minimum, Math.Min(n.Maximum, x));
                    r.Loaded = n.Value;
                    break;
                }
                case Kind.Key:
                {
                    int vk;
                    if (!int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out vk)) vk = KeyNames.Parse(v);
                    if (vk < 0) vk = int.Parse(s.Default, CultureInfo.InvariantCulture);
                    ((ComboBox)r.Editor).Text = KeyNames.Name(vk);
                    break;
                }
                case Kind.Path:
                    ((TextBox)r.Editor.Tag).Text = v;
                    break;
                default:
                    ((TextBox)r.Editor).Text = v;
                    break;
            }
        }

        // The text written into the file; null with an error message when the control's value is not valid.
        private static string GetValue(Row r, out string error)
        {
            error = null;
            Setting s = r.S;
            switch (s.Kind)
            {
                case Kind.Bool: return ((CheckBox)r.Editor).Checked ? "1" : "0";
                case Kind.Choice:
                {
                    var it = ((ComboBox)r.Editor).SelectedItem as Item;
                    return it != null ? it.Value : "";
                }
                case Kind.Combo:
                {
                    var cb = (ComboBox)r.Editor;
                    var it = cb.SelectedItem as Item;
                    if (it != null && it.Label == cb.Text) return it.Value;
                    return cb.Text.Trim();
                }
                case Kind.Int: return ((int)((NumericUpDown)r.Editor).Value).ToString(CultureInfo.InvariantCulture);
                case Kind.Float:
                    // as the application reads it: invariant, no trailing zeros ("0.2", "0.045")
                    return ((NumericUpDown)r.Editor).Value.ToString("0.###", CultureInfo.InvariantCulture);
                case Kind.Key:
                {
                    int vk = KeyNames.Parse(((ComboBox)r.Editor).Text);
                    if (vk < 0) { error = s.Label + ": キーの名前が読めません (F1-F24, A-Z, 0-9, 数字, 0x..)"; return null; }
                    return vk.ToString(CultureInfo.InvariantCulture);
                }
                case Kind.Hotkey:
                {
                    string t = ((TextBox)r.Editor).Text.Trim();
                    int vk; bool c, sh, a;
                    if (!KeyNames.ParseHotkey(t, out vk, out c, out sh, out a)) { error = s.Label + ": 例のように書いてください (Ctrl+Shift+F9)"; return null; }
                    return t;
                }
                case Kind.Path: return ((TextBox)r.Editor.Tag).Text.Trim();
                default: return ((TextBox)r.Editor).Text.Trim();
            }
        }

        // the [UE] Args text row before the VR token rows (Save)
        private static int ArgsRank(Row r)
        {
            return r.S.Section == "UE" && r.S.Key == "Args" ? 0 : 1;
        }

        // Writes only the settings the user changed; everything else in the file stays as it is.
        public bool Save()
        {
            var changes = new List<KeyValuePair<Row, string>>();
            foreach (Row r in rows)
            {
                if (!r.Dirty) continue;
                string err;
                string v = GetValue(r, out err);
                if (err != null) { SetStatus(err, true); return false; }
                changes.Add(new KeyValuePair<Row, string>(r, v));
            }
            if (changes.Count == 0) { SetStatus("変更はありません。", false); return true; }
            // The [UE] Args text itself first: the VR tokens are then put into the value just
            // written, instead of the one from before this save.
            changes.Sort(delegate(KeyValuePair<Row, string> a, KeyValuePair<Row, string> b)
            {
                return ArgsRank(a.Key).CompareTo(ArgsRank(b.Key));
            });
            var names = new List<string>();
            int later = 0;
            foreach (var ch in changes)
            {
                if (ch.Key.S.When != null) later++;
                Setting s = ch.Key.S;
                if (s.VrSwitch)
                {
                    VrArgs.SetVrEnabled(ch.Value == "1");
                    names.Add("[UE] Args " + (ch.Value == "1" ? "-BveVR -vr" : "-RenderOffscreen"));
                }
                else if (s.Token != null)
                {
                    // at its default the token is taken out: Args keeps only what differs
                    bool isDefault = IsDefault(ch.Key);
                    VrArgs.Write(s.Token, isDefault ? null : ch.Value);
                    names.Add("[UE] Args " + s.Token + (isDefault ? " (既定に戻す)" : "=" + ch.Value));
                }
                else
                {
                    Ini.Write(s.Section, s.Key, ch.Value);
                    names.Add("[" + s.Section + "] " + s.Key + "=" + ch.Value);
                }
                ch.Key.Dirty = false;
                ShowState(ch.Key);
            }
            Entry.Log("saved " + string.Join(", ", names.ToArray()));
            // d3d9.dll notices the file within a second and applies what it can (its log lists each change)
            SetStatus(changes.Count + " 件を保存しました。" + (later == 0 ? "すぐに反映されます。" :
                      later == changes.Count ? "BVE を次に起動したときに反映されます。" :
                      "うち " + later + " 件は BVE を次に起動したとき (または条件つき)、ほかはすぐに反映されます。"), false);
            Entry.SettingsSaved();
            return true;
        }

        // the last error message shown (null after a successful action), for callers that report it themselves
        public string LastError { get; private set; }

        private void SetStatus(string text, bool error)
        {
            LastError = error ? text : null;
            status.Text = text;
            status.ForeColor = error ? Color.Firebrick : SystemColors.ControlText;
        }

        private void Guard(Action a)
        {
            try { a(); }
            catch (Exception e)
            {
                Entry.Log("error: " + e.Message);
                SetStatus("エラー: " + e.Message, true);
            }
        }
    }

    // The panel as a window of its own (opened with the key or from BVE's right-click menu). It lives on a
    // thread of its own (Entry.ShowWindow) and has no owner.
    internal sealed class SettingsForm : Form
    {
        [DllImport("user32.dll")] private static extern IntPtr GetForegroundWindow();
        [DllImport("user32.dll")] private static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
        [DllImport("user32.dll")] private static extern IntPtr GetWindow(IntPtr h, uint cmd);

        private readonly SettingsPanel panel;
        private readonly Timer follow = new Timer { Interval = 200 };

        // over: BVE's main window in screen coordinates; the window opens centred on it
        public SettingsForm(Rectangle over)
        {
            Text = "BveLightUE の設定";
            Size = new Size(820, 600);
            if (over.Width > 0 && over.Height > 0)
            {
                Rectangle area = Screen.FromRectangle(over).WorkingArea;
                int x = over.Left + (over.Width - Width) / 2, y = over.Top + (over.Height - Height) / 2;
                StartPosition = FormStartPosition.Manual;
                Location = new Point(Math.Max(area.Left, Math.Min(x, area.Right - Width)), Math.Max(area.Top, Math.Min(y, area.Bottom - Height)));
            }
            else StartPosition = FormStartPosition.CenterScreen;
            ShowInTaskbar = false;
            KeyPreview = true;
            panel = new SettingsPanel();
            Controls.Add(panel);
            KeyDown += (s, e) => { if (e.KeyCode == System.Windows.Forms.Keys.Escape) Close(); };
            // Without an owner the window would stay behind BVE's window once that is clicked. While
            // BVE's main window has the foreground, this one is kept above it; the keyboard stays with
            // BVE. (Windows does not move a window above the foreground window of another thread when
            // asked for the top; it does on the way through the top-most windows and back.)
            follow.Tick += delegate
            {
                try
                {
                    IntPtr fg = GetForegroundWindow();
                    if (WindowState != FormWindowState.Minimized && Entry.IsBveMainWindow(fg) && IsBelow(fg))
                    {
                        const uint keep = 0x0001 | 0x0002 | 0x0010;  // SWP_NOSIZE, SWP_NOMOVE, SWP_NOACTIVATE
                        SetWindowPos(Handle, (IntPtr)(-1), 0, 0, 0, 0, keep);  // HWND_TOPMOST
                        SetWindowPos(Handle, (IntPtr)(-2), 0, 0, 0, 0, keep);  // HWND_NOTOPMOST: above the other ordinary windows
                    }
                }
                catch (Exception ex) { Entry.Log("settings window: " + ex.Message); }
            };
            follow.Start();
        }

        // true when the other window is above this one on the screen
        private bool IsBelow(IntPtr other)
        {
            IntPtr h = Handle;
            for (int i = 0; i < 1000 && h != IntPtr.Zero; i++)  // bounded: the order can change while it is read
            {
                h = GetWindow(h, 3);  // GW_HWNDPREV: the next window above
                if (h == other) return true;
            }
            return false;
        }

        // the key or the menu item again while the window is open
        public void ComeForward()
        {
            if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal;
            Activate();
        }

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            Entry.Log("settings window closing (" + e.CloseReason + ", changed " + panel.Dirty + ")");
            try
            {
                if (panel.Dirty && e.CloseReason == CloseReason.UserClosing)
                {
                    var a = MessageBox.Show(this, "変更を保存しますか?", Text, MessageBoxButtons.YesNoCancel, MessageBoxIcon.Question);
                    if (a == DialogResult.Cancel) e.Cancel = true;
                    else if (a == DialogResult.Yes && !panel.Save())
                    {
                        // not valid: the window stays open so that nothing typed is lost
                        e.Cancel = true;
                        MessageBox.Show(this, panel.LastError ?? "保存できませんでした。", Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                    }
                }
            }
            catch (Exception ex)
            {
                // the file could not be written (read-only, no right to write ...): keep the window and the changes, and say why
                e.Cancel = true;
                Entry.Log("error on close: " + ex.Message);
                MessageBox.Show(this, "保存できませんでした。\n" + ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            }
            base.OnFormClosing(e);
            if (e.Cancel) Entry.Log("settings window: closing cancelled");
        }

        protected override void OnFormClosed(FormClosedEventArgs e)
        {
            follow.Dispose();
            Entry.WindowClosed(this);
            base.OnFormClosed(e);
            Entry.Log("settings window closed");
        }
    }
}
