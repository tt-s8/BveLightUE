// The settings of bvelightue.ini shown in the window, grouped by category. Defaults are the values the
// proxy (src\BveLightUE\src\main.cpp and the files it calls) uses when a key is not in the file.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;

namespace BveLightUESettings
{
    // Heading: a title (Label) and an optional note (Help) between groups of a tab, not a setting.
    // Action: a button (Label) that does something (Key names what; SettingsPanel.RunAction), not a setting.
    internal enum Kind { Bool, Choice, Combo, Int, Float, Text, Path, Key, Hotkey, Heading, Action }

    internal sealed class Setting
    {
        public string Section, Key, Label, Help, Default;
        public string When;              // null: takes effect as soon as it is saved; otherwise when (shown next to it)
        public Kind Kind;
        public string[] Values, Labels;  // Choice / Combo
        public int Min, Max;             // Int
        public double FMin, FMax, Step;  // Float
        public int Decimals;             // Float
        public int Width = 160;          // Text / Path
        // VR settings (docs/VR.md): the value is a "-BlVr...=value" token inside [UE] Args, not a
        // key of its own (VrArgs.cs). Token is its name; VrSwitch is the -BveVR -vr pair itself.
        public string Token;
        public bool VrSwitch;
    }

    internal sealed class Category
    {
        public string Title, Note;
        public readonly List<Setting> Items = new List<Setting>();
        public Category(string title, string note) { Title = title; Note = note; }

        public const string AfterRestart = "再起動後に反映";
        // Since 2026-12-01 the Unreal application's settings reach it while BVE runs; what the engine
        // cannot change on the fly restarts only the application (uelink.cpp, BveSettings.cpp).
        public const string AfterAppRestart = "UE アプリの再起動で反映";
        public const string PartlyAppRestart = "一部は UE アプリの再起動で反映";
        // The setting added last takes effect only when BVE is started again (d3d9.dll reads it once:
        // the Direct3D device, Streamline and the Unreal application are made with it).
        public Category Restart() { return Applies(AfterRestart); }
        // ... or only under a condition, told in a few words
        public Category Applies(string when) { Items[Items.Count - 1].When = when; return this; }
        // The setting added last is shown only when this installation can use it (Features)
        public Category OnlyIf(bool shown) { if (!shown) Items.RemoveAt(Items.Count - 1); return this; }

        public Category Heading(string title, string note)
        {
            Items.Add(new Setting { Label = title, Help = note, Kind = Kind.Heading });
            return this;
        }
        public Category Action(string action, string label, string help)
        {
            Items.Add(new Setting { Key = action, Label = label, Help = help, Kind = Kind.Action });
            return this;
        }

        public Category Bool(string sec, string key, string label, string def, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def, Help = help, Kind = Kind.Bool });
            return this;
        }
        public Category Int(string sec, string key, string label, int def, int min, int max, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def.ToString(CultureInfo.InvariantCulture), Help = help, Kind = Kind.Int, Min = min, Max = max });
            return this;
        }
        public Category Text(string sec, string key, string label, string def, int width, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def, Help = help, Kind = Kind.Text, Width = width });
            return this;
        }
        public Category Path(string sec, string key, string label, string def, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def, Help = help, Kind = Kind.Path, Width = 420 });
            return this;
        }
        public Category Key(string sec, string key, string label, int def, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def.ToString(CultureInfo.InvariantCulture), Help = help, Kind = Kind.Key });
            return this;
        }
        public Category Hotkey(string sec, string key, string label, string def, string help)
        {
            Items.Add(new Setting { Section = sec, Key = key, Label = label, Default = def, Help = help, Kind = Kind.Hotkey });
            return this;
        }
        // pairs: "value|label", ...; an empty value means "key not set" (the program's own default)
        public Category Choice(string sec, string key, string label, string def, string help, params string[] pairs)
        {
            return AddChoice(Kind.Choice, sec, key, label, def, help, pairs);
        }
        // like Choice, but other values can be typed in
        public Category Combo(string sec, string key, string label, string def, string help, params string[] pairs)
        {
            return AddChoice(Kind.Combo, sec, key, label, def, help, pairs);
        }
        private Category AddChoice(Kind kind, string sec, string key, string label, string def, string help, string[] pairs)
        {
            var s = new Setting { Section = sec, Key = key, Label = label, Default = def, Help = help, Kind = kind };
            s.Values = new string[pairs.Length];
            s.Labels = new string[pairs.Length];
            for (int i = 0; i < pairs.Length; i++)
            {
                int bar = pairs[i].IndexOf('|');
                s.Values[i] = bar < 0 ? pairs[i] : pairs[i].Substring(0, bar);
                s.Labels[i] = bar < 0 ? pairs[i] : pairs[i].Substring(bar + 1);
            }
            Items.Add(s);
            return this;
        }

        // The VR settings: tokens of [UE] Args (VrArgs.cs). A value at its default is written as
        // no token at all. All of them restart only the Unreal application (the caller says so
        // with Applies), because the application reads them from its command line at its start.
        public Category VrSwitch(string label, string help)
        {
            Items.Add(new Setting { Label = label, Help = help, Default = "0", Kind = Kind.Bool, VrSwitch = true });
            return this;
        }
        public Category VrBool(string token, string label, string def, string help)
        {
            Items.Add(new Setting { Token = token, Label = label, Default = def, Help = help, Kind = Kind.Bool });
            return this;
        }
        public Category VrInt(string token, string label, int def, int min, int max, string help)
        {
            Items.Add(new Setting { Token = token, Label = label, Default = def.ToString(CultureInfo.InvariantCulture), Help = help, Kind = Kind.Int, Min = min, Max = max });
            return this;
        }
        public Category VrFloat(string token, string label, string def, double min, double max, int decimals, double step, string help)
        {
            Items.Add(new Setting { Token = token, Label = label, Default = def, Help = help, Kind = Kind.Float, FMin = min, FMax = max, Decimals = decimals, Step = step });
            return this;
        }
        public Category VrChoice(string token, string label, string def, string help, params string[] pairs)
        {
            AddChoice(Kind.Combo, null, null, label, def, help, pairs);
            Items[Items.Count - 1].Token = token;
            return this;
        }
    }

    // What this installation has. The distribution leaves NVIDIA DLSS out (docs/DISTRIBUTION.md §2.6-2.7):
    // then the DLSS settings are not shown at all, rather than shown and doing nothing.
    internal static class Features
    {
        private static string OwnDir()
        {
            try { return System.IO.Path.GetDirectoryName(typeof(Features).Assembly.Location) ?? ""; }
            catch (Exception) { return ""; }
        }

        // [Render] FrameGen: the DLLs the user installed with the DLSS installer (DlssInstall.cs), or the
        // Streamline DLLs next to d3d9.dll (build.ps1 puts them there in the development setup; streamline.cpp)
        public static bool FrameGen()
        {
            if (DlssPackage.Has("sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll")) return true;
            string dir = OwnDir();
            foreach (string f in new[] { "sl.interposer.dll", "sl.dlss_g.dll", "nvngx_dlssg.dll" })
                if (!System.IO.File.Exists(System.IO.Path.Combine(dir, f))) return false;
            return true;
        }

        // [Render] FrameGen with FrameGenType fsr / auto: the AMD FSR API DLLs next to d3d9.dll (the
        // distribution ships them; ffxframegen.cpp)
        public static bool FsrFrameGen()
        {
            string dir = OwnDir();
            foreach (string f in new[] { "amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll" })
                if (!System.IO.File.Exists(System.IO.Path.Combine(dir, f))) return false;
            return true;
        }

        // [UE] Dlss: the DLSS the user installed (DlssInstall.cs; the application's BveDLSS plug-in uses it
        // unless [UE] DlssInstalled = 0), or the application of [UE] Path was staged with NVIDIA's DLSS
        // plug-in (the development package, not the one made by package.ps1 -NoDLSS): its folder holds
        // Plugins\DLSS\...\nvngx_dlss.dll
        public static bool UeDlss()
        {
            try
            {
                if (Ini.Read("UE", "DlssInstalled") != "0" && DlssPackage.Has("sl.interposer.dll", "sl.common.dll", "sl.dlss.dll", "nvngx_dlss.dll")) return true;
                string exe = Environment.GetEnvironmentVariable("BVELIGHTUE_UE_PATH");
                if (string.IsNullOrEmpty(exe)) exe = Ini.Read("UE", "Path");
                if (string.IsNullOrEmpty(exe)) return false;
                // relative: from d3d9.dll's folder, as main.cpp takes it
                if (!System.IO.Path.IsPathRooted(exe)) exe = System.IO.Path.Combine(OwnDir(), exe);
                const string dll = @"Plugins\DLSS\Binaries\ThirdParty\Win64\nvngx_dlss.dll";
                // the launcher (Windows\BveLightUE.exe) or the program itself (...\BveLightUE\Binaries\Win64\BveLightUE.exe)
                string dir = System.IO.Path.GetDirectoryName(exe);
                // (three levels at most: one more would reach the project folder, whose source Plugins\DLSS
                // holds the same file whichever application was built)
                for (int up = 0; up < 3 && !string.IsNullOrEmpty(dir); up++)
                {
                    if (System.IO.File.Exists(System.IO.Path.Combine(dir, dll))) return true;
                    if (System.IO.Directory.Exists(dir))
                        foreach (string sub in System.IO.Directory.GetDirectories(dir))
                            if (System.IO.File.Exists(System.IO.Path.Combine(sub, dll))) return true;
                    dir = System.IO.Path.GetDirectoryName(dir);
                }
            }
            catch (Exception) { }
            return false;
        }
    }

    // [Render] Adapter: the graphics adapters (GPUs) as d3d9.dll finds them (src\BveLightUE\src\gpuadapter.cpp).
    // This window runs inside BVE, where d3d9.dll is loaded, so the list comes from the same code that makes
    // the choice when BVE starts: the names written into the file are always the ones it looks for.
    internal static class Gpus
    {
        [DllImport("d3d9.dll", CharSet = CharSet.Unicode, EntryPoint = "BveLightUE_Adapters")]
        private static extern int NativeAdapters(StringBuilder buf, int size);

        // "auto" and one choice per adapter (value: its name in the file), in the order of the automatic
        // choice; autoName: the adapter "auto" takes now (null when none is known). A d3d9.dll without the
        // function (an older one): only "auto".
        public static string[] Choices(out string autoName)
        {
            autoName = null;
            var pairs = new List<string> { "auto|自動 (高性能な方)" };
            try
            {
                var sb = new StringBuilder(1024);
                int n = NativeAdapters(sb, sb.Capacity);
                if (n >= sb.Capacity)
                {
                    sb = new StringBuilder(n + 1);
                    NativeAdapters(sb, sb.Capacity);
                }
                // one line each: "<name>\t<video memory in MB>"
                foreach (string line in sb.ToString().Split(new[] { '\n' }, StringSplitOptions.RemoveEmptyEntries))
                {
                    string[] p = line.Split('\t');
                    long mb;
                    if (p.Length != 2 || !long.TryParse(p[1], NumberStyles.Integer, CultureInfo.InvariantCulture, out mb)) continue;
                    if (autoName == null) autoName = p[0];
                    string memory = mb >= 1024 ? (mb / 1024.0).ToString("0.#", CultureInfo.InvariantCulture) + " GB" : mb + " MB";
                    pairs.Add(p[0] + "|" + p[0] + " (" + memory + ")");
                }
            }
            catch (DllNotFoundException) { }
            catch (EntryPointNotFoundException) { }
            return pairs.ToArray();
        }
    }

    internal static class Catalog
    {
        public const string DefaultHotkey = "Ctrl+Shift+F9";

        // The BVE keys a controller operation can send (BveVr.cpp ParseVk): a letter or digit,
        // or one of the named keys. Typed values are taken too (the editor is a combo box).
        private static string[] VrKeyChoices()
        {
            var l = new List<string>();
            for (char c = 'A'; c <= 'Z'; c++) l.Add(c.ToString());
            for (char c = '0'; c <= '9'; c++) l.Add(c.ToString());
            l.AddRange(new[] { "Enter", "Space", "Comma|Comma (,)", "Period|Period (.)", "Up", "Down", "Left", "Right",
                               "Home", "End", "Delete", "Backspace", "Escape", "Tab" });
            for (int i = 1; i <= 12; i++) l.Add("F" + i);
            return l.ToArray();
        }

        // Every control can also do the two internal actions (board cycle / recentre) or
        // nothing, besides sending a key (BveVr.cpp ParseBinding).
        private static string[] VrBindingChoices()
        {
            var l = new List<string> { "BoardCycle", "Recenter", "None" };
            l.AddRange(VrKeyChoices());
            return l.ToArray();
        }

        public static List<Category> Build()
        {
            var list = new List<Category>();
            bool dlssFg = Features.FrameGen(), fsrFg = Features.FsrFrameGen(), dlss = Features.UeDlss();
            bool frameGen = dlssFg || fsrFg;
            string autoGpu;
            string[] gpus = Gpus.Choices(out autoGpu);

            // The first four tabs hold what is commonly changed; everything else is in the last one,
            // in groups (2026-12-10: the window had 7 tabs and about 60 rows side by side).
            list.Add(new Category("画面と画質", null)
                .Bool("UE", "Enabled", "UE5 で風景を描く", "1", "オフ: DX12 の簡易な描画 (影と HDR) で表示する")
                .Choice("UE", "Quality", "画質", "", "重いときは下げる",
                        "|既定 (epic)", "low|low", "medium|medium", "high|high", "epic|epic")
                .Choice("UE", "Look", "見た目", "", null,
                        "|既定 (real)", "real|real: 写真に近い", "bve|bve: BVE 本来の明るさ + 影").Applies(Category.AfterAppRestart)
                .Choice("UE", "Dlss", "DLSS (拡大)", "quality", "低い解像度で描いて拡大し、軽くする。RTX 以外のカードではエンジンが同じ割合で拡大",
                        "off|オフ (100%)", "dlaa|DLAA (100%, 画質優先)", "quality|Quality (67%)", "balanced|Balanced (58%)",
                        "performance|Performance (50%)", "ultra|Ultra Performance (33%)").OnlyIf(dlss)
                .Choice("UE", "Fsr", "AMD FSR (拡大)", "", "低い解像度で描いて拡大し、軽くする。どのカードでも使える" + (dlss ? "。DLSS が働いているときは使わない" : ""),
                        "|オフ (既定)", "native|Native AA (100%)", "quality|Quality (67%)", "balanced|Balanced (59%)",
                        "performance|Performance (50%)", "ultra|Ultra Performance (33%)")
                .Action("dlss", "NVIDIA DLSS を入れる / 外す...", "DLSS はこのアドオンに含まれていません。NVIDIA の配布物から入れます")
                .Choice("Render", "FrameGen", dlssFg && !fsrFg ? "フレーム生成 (DLSS)" : "フレーム生成", "off",
                        fsrFg ? "コマの間に補間したコマを入れて滑らかにする (AMD FSR は 2 倍まで。3 倍・4 倍は DLSS の RTX 50 だけ)"
                              : "RTX 40 / 50 のカードで、コマの間に補間したコマを入れて滑らかにする",
                        "off|オフ", "2x|2 倍", "3x|3 倍", "4x|4 倍", "auto|自動 (モニターに合わせる)")
                .Applies("オフで起動時は再起動後").OnlyIf(frameGen)
                .Choice("Render", "FrameGenType", "フレーム生成の方式", "auto", "自動: DLSS が使える RTX 40 / 50 では DLSS、それ以外は AMD FSR",
                        "auto|自動", "dlss|NVIDIA DLSS", "fsr|AMD FSR")
                .Restart().OnlyIf(dlssFg && fsrFg)
                .Combo("Render", "MaxFps", "最大フレームレート", "auto", "数字も入れられる",
                       "auto|auto (モニターに合わせる)", "unlimited|unlimited (制限なし)", "30", "60", "120", "144")
                .Bool("Render", "Borderless", "枠なしで画面全体に表示", "0", "タイトルバーと枠を消してモニター全体を覆う")
                .Choice("UE", "Cine", "映画風の効果", "0", null,
                        "0|オフ", "1|弱 (レンズフレア・色調・粒子・ブレ)", "2|強 (被写界深度付き)").Applies(Category.AfterAppRestart));

            list.Add(new Category("空と天気", "UE5 が風景を描いているときに働きます。")
                .Choice("UE", "Sky", "空", "engine", null,
                        "engine|エンジンの空と雲 (太陽に合わせて色が変わる)", "route|路線の空の画像 (BVE と同じ)").Applies(Category.AfterAppRestart)
                .Choice("UE", "Weather", "天気", "", "空が「エンジンの空」のとき。雨なら前面ガラスに雨粒とワイパー",
                        "|既定 (晴れ)", "clear|快晴", "fair|晴れ", "partly|晴れ時々曇り", "cloudy|曇り", "overcast|曇天", "rain|雨", "heavyrain|大雨")
                .Choice("Sun", "ByTime", "時刻で太陽を動かす", "auto", null,
                        "auto|自動 (シナリオに向きの指定があるとき)", "on|常に", "off|しない (路線の光のまま)")
                .Text("Sun", "Date", "太陽の日付", "", 110, "例 2019-03-16 / 3-16。空欄 = シナリオの指定、なければ今日")
                .Bool("Sun", "AskHeading", "向きの指定がないシナリオで方角を聞く", "1", "読み込んだときに小さな窓で出発駅の方角を聞き、シナリオの隣に保存する"));

            list.Add(new Category("ライトと雨", "UE5 が風景を描いているときに働きます。")
                .Choice("UE", "Headlight", "起動時の前照灯", "on", null, "on|点灯 (ロービーム)", "high|ハイビーム", "off|消灯")
                .Bool("UE", "AutoLamps", "路線のランプを光源にする", "1", "蛍光灯・トンネル灯・駅の照明・信号")
                .Bool("Glass", "GlassRain", "前面ガラスの雨粒", "1", "天気が雨・大雨のとき")
                .Choice("Glass", "Wiper", "ワイパー", "auto", "車両のワイパーに合わせるのは、パネルにワイパーの針がある車両だけ",
                        "auto|車両のワイパーに合わせる", "off|使わない"));

            list.Add(new Category("キー", "走行中に押すキーです。")
                .Key("Render", "ToggleKey", "DX12 / DX9 の表示の切替", 120, null)
                .Hotkey("Render", "BorderlessKey", "枠なし表示の切替", "Ctrl+Shift+F11", "例 Ctrl+Shift+F11")
                .Key("UE", "HeadlightKey", "前照灯の入 / 切", 76, null)
                .Key("UE", "HighBeamKey", "前照灯のロー / ハイ", 75, "前照灯のキーと同じなら Shift+キー")
                .Hotkey("Settings", "Key", "この設定ウィンドウを開く", DefaultHotkey, "例 Ctrl+Shift+F9"));

            // VR display (the fork's addition, docs/VR.md): every item is a token of [UE] Args
            // (VrArgs.cs), read by the Unreal application at its start, so a change restarts only
            // the application. The key names are the ones BveVr.cpp ParseVk takes.
            list.Add(new Category("VR", "Quest などの PC VR ヘッドセット (Quest Link / OpenXR) で景色を立体視する設定です。変更は UE アプリの再起動で反映されます (BVE の再起動は不要)。")
                .Heading("VR 表示", null)
                .VrSwitch("VR 表示を使う", "オン: [UE] Args に -BveVR -vr を入れ、-RenderOffscreen を外す / オフ: 戻す。ヘッドセットは Quest Link で接続しておく")
                .Applies(Category.AfterAppRestart)
                .VrInt("-BlVrPanelKey", "板の切替キー (運転台 / 計器 / 非表示)", 122, 0, 255, "仮想キーコード (122 = F11、0 = なし)。左グリップでも切り替わる")
                .Applies(Category.AfterAppRestart)

                .Heading("コントローラー操作", "トリガー長押しで力行・ブレーキのノッチが連続で入ります。BVE が管理者実行だとキー注入が止められて効きません (BVE を通常実行に)。")
                .VrBool("-BlVrController", "コントローラーで運転する", "1", null).Applies(Category.AfterAppRestart)
                .VrBool("-BlVrOneHandle", "ワンハンドル車両", "1", "オフ: ツーハンドル (ブレーキは . と , のキー)").Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrRepeatStart", "長押しリピートの初期間隔 (秒)", "0.2", 0.03, 1, 3, 0.01, null).Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrRepeatMin", "長押しリピートの最速間隔 (秒)", "0.045", 0.02, 1, 3, 0.005, "深く長く押したときの間隔 (0.045 = 毎秒 20 ノッチ超)").Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrRepeatAccel", "最速になるまでの長押し時間 (秒)", "0.9", 0.1, 5, 2, 0.1, null).Applies(Category.AfterAppRestart)

                .Heading("コントローラーのキー割り当て", "左がコントローラーのボタン、右がそのボタンで BVE に送るキーボードキーです。ボタンごとに独立していて、同じキーを複数のボタンに割り当てるかどうかもここで決められます。右の欄は一覧から選ぶほか、直接入力もできます。BoardCycle = 板の切替、Recenter = リセンター、None = なし。トリガーとスティックは長押し・倒し続けで連続投入、A / B は押し続けている間キーを押し続けます。VR 表示中に F10 を押すと学習モードに入り、コントローラーのボタンを押してからキーボードのキーを押すと、その割り当てがここに保存されます (もう一度 F10 で終了)。")
                .VrChoice("-BlVrKeyRightTrigger", "右トリガー", "Z", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftTrigger", "左トリガー", "Q", "ツーハンドル車両の既定は . (Period)", VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightGrip", "右グリップ", "Recenter", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftGrip", "左グリップ", "BoardCycle", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightStickUp", "右スティック上", "Z", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightStickDown", "右スティック下", "A", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightStickLeft", "右スティック左", "None", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightStickRight", "右スティック右", "None", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftStickUp", "左スティック上", "A", "ツーハンドル車両の既定は , (Comma)", VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftStickDown", "左スティック下", "Q", "ツーハンドル車両の既定は . (Period)", VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftStickLeft", "左スティック左", "None", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftStickRight", "左スティック右", "None", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyRightStickClick", "右スティック押し込み", "Delete", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyLeftStickClick", "左スティック押し込み", "End", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyButtonA", "A", "Enter", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyButtonB", "B", "Space", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyButtonX", "X", "Up", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyButtonY", "Y", "Down", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrChoice("-BlVrKeyMenu", "メニュー", "None", null, VrBindingChoices()).Applies(Category.AfterAppRestart)
                .VrBool("-BlVrLearn", "学習モードで起動", "0", "オンで保存すると学習モードに入る (VR 表示中)。コントローラーのボタンを押してからキーボードのキーを押すと割り当てが保存される。F10 でも入 / 切できる。学習中はコントローラーから BVE へキーは送られないが、学習で押したキーボードのキーは BVE にも届くので停車中に行うこと")

                .Heading("運転台パネルの板", "眼点の前に置く運転台パネルの板です。絵はヘッドセットの解像度で描かれるので、BVE ウィンドウの大きさには依りません。")
                .VrBool("-BlVrPanel", "運転台パネルの板を使う", "1", "オフでも計器 HUD の板は出る").Applies(Category.AfterAppRestart)
                .VrInt("-BlVrPanelDist", "距離 (cm)", 70, 20, 300, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrPanelWidth", "幅 (cm)", 100, 20, 400, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrPanelDrop", "眼点より下げる量 (cm)", 12, -50, 100, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrPanelTilt", "傾き (度、上端を遠ざける)", 12, -45, 45, null).Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrPanelAlpha", "不透明度 (倍率)", "1.35", 0.1, 3, 2, 0.05, "スタフなど半透明部分が薄く見えるときに上げる").Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrPanelGain", "明るさ (倍率)", "1.1", 0.1, 3, 2, 0.05, null).Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrPanelBacking", "暗い下地の濃さ", "0.3", 0, 0.9, 2, 0.05, "0 = 下地なし。白い文字が景色に埋もれるときに上げる").Applies(Category.AfterAppRestart)
                .VrFloat("-BlVrPanelScale", "パネルの描画解像度 (ウィンドウ比)", "0", 0, 4, 2, 0.25, "0 = 自動 (幅 2560 px で描く)。1 = BVE ウィンドウと同じ大きさ。大きいほど文字は鮮明だが重くなる (最大 4 倍・4096 px)").Applies(Category.AfterAppRestart)

                .Heading("計器 HUD", "速度・次の停車駅と時刻・停止位置・制限速度を文字で出す板です (板の切替キーで表示)。既定では頭の動きに追従して視界の固定位置に出ます。")
                .VrBool("-BlVrHud", "計器 HUD を使う", "1", null).Applies(Category.AfterAppRestart)
                .VrBool("-BlVrHudHeadLocked", "視界に固定する (頭に追従)", "1", "オフ: 運転台パネルと同じく眼点の前に固定され、頭を動かすと視界の中で位置が変わる").Applies(Category.AfterAppRestart)
                .VrInt("-BlVrHudDist", "距離 (cm)", 65, 20, 300, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrHudWidth", "幅 (cm)", 62, 20, 300, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrHudDrop", "眼点より下げる量 (cm)", 16, -50, 100, null).Applies(Category.AfterAppRestart)
                .VrInt("-BlVrHudTilt", "傾き (度、上端を遠ざける)", 12, -45, 45, null).Applies(Category.AfterAppRestart));

            list.Add(new Category("高度な設定", "ふだんは変える必要のない設定です。項目にマウスを重ねると、設定ファイル (bvelightue.ini) のキーの名前が出ます。")
                .Heading("UE5 の描画", null)
                .Int("UE", "ScreenPercent", "描画解像度 (%)", 0, 0, 100,
                     dlss ? "0 = 画質と DLSS に任せる / 50-100 (指定すると DLSS より優先)" : "0 = 画質に任せる / 50-100 (エンジンの TSR で拡大)")
                .Bool("UE", "EdgeFade", "遠くの物をゆっくり出す", "1", "オン = 遠くで描き始める物を 2 秒かけて少しずつ出す / オフ = BVE と同じく急に出す").Applies(Category.AfterAppRestart)
                .Bool("UE", "RouteFog", "路線の霧を描く", "0", "オフ = 空気感は UE の大気に任せる / オン = 路線が指定した霧の色を遠くに重ねる").Applies(Category.AfterAppRestart)
                .Text("UE", "FogScale", "霧の濃さ (倍率)", "", 80, "「路線の霧を描く」がオンのとき。空欄 = アプリの既定")
                .Int("UE", "LightRange", "ランプを点ける距離 (m)", 450, 50, 5000, "カメラの前方")
                .Int("UE", "MaxLights", "ランプの最大数", 384, 16, 512, "多いときは遠くのランプをまとめて描く")

                .Heading("起動と表示", null)
                .Bool("Render", "Enabled", "起動時は DX12 の出力にする", "1", "オフ: 元の DX9 の出力で始まる (切替キーでいつでも切替)")
                .Bool("Render", "FrameGenFps", "フレーム生成後の fps を表示", "1", "BVE の fps 表示の上に、補間したコマを含めた fps を出す").OnlyIf(frameGen)
                .Bool("Render", "ShowModeInTitle", "タイトルバーに表示状態を出す", "1", null)
                .Bool("Settings", "EmbedInBve", "BVE の設定画面と右クリックメニューに追加", "1", "オフ: キーで開くウィンドウだけ").Restart()

                .Heading("GPU とログ", null)
                .Choice("Render", "Adapter", "使用する GPU", "auto",
                        "BveLightUE と UE5 アプリが描く GPU (グラフィックカード)。GPU が 2 つあるパソコン向け。自動 = Windows が高性能とする方" +
                        (autoGpu != null ? " (今は " + autoGpu + ")" : ""), gpus).Restart()
                .Bool("Log", "DeleteOld", "古いログを自動で消す", "1", "BVE の起動のたびに、BveLightUELogs の古いログと保存した画像を消す (新しい方から下の回数分は残す)").Restart()
                .Int("Log", "KeepRuns", "残すログの数 (起動の回数)", 10, 1, 1000, "起動 1 回分 = ログ 1 つと、その回に保存した画像").Restart()

                .Heading("時刻", null)
                .Bool("UE", "AtsClock", "時刻を ATS プラグインの時計から読む", "1", "オフ: 開始時刻 + 経過時間").Restart()
                .Text("Sun", "TimeScale", "時間の速さ (倍)", "1", 80, "テスト用")
                .Text("Sun", "TimeOffsetMin", "時刻のずらし (分)", "0", 80, "テスト用")

                .Heading("ワイパー", "「ワイパー」が自動のときに、どの針と絵を使うか。")
                .Text("Glass", "WiperPanel", "車両のワイパーのパネル番号", "", 80, "空欄 = 自動 (絵の名前か注記にワイパーとある針) / ほかの針なら Subject = ats<N> の N")
                .Text("Glass", "WiperImages", "拭くワイパーの絵", "", 240, "空欄 = ワイパーの絵の全部 / 例 Wiper3.bmp (コンマで区切る。ログの「glass: wiper images」に一覧)")

                .Heading("DX12 の影と後処理", "UE5 が風景を描いていないとき (UE5 オフ・起動待ち・使えないとき) の DX12 の描画に使われます。")
                .Bool("Shadow", "Enabled", "影 (レイトレーシング)", "1", "DXR 1.1 対応のグラフィックカードが必要")
                .Key("Shadow", "Key", "影の切替キー", 120, "DX12 / DX9 の切替と同じキーなら Shift+キー")
                .Bool("Shadow", "Auto", "影の濃さを路線の光から決める", "1", null)
                .Int("Shadow", "ContrastPercent", "日なたと影の明るさの比 (%)", 350, 100, 1000, "自動のとき。350 = 3.5 倍")
                .Int("Shadow", "StrengthPercent", "影の濃さ (%)", 150, 0, 200, "自動でないとき。100 = 直射光だけ消える / 200 = 真っ黒")
                .Bool("Post", "Enabled", "HDR (ブルーム・トーンマッピング)", "1", null)
                .Key("Post", "Key", "HDR の切替キー", 120, "DX12 / DX9 の切替と同じキーなら Ctrl+キー")
                .Int("Post", "SunBoostPercent", "太陽光の明るさ (%)", 175, 100, 400, "100 = 路線の指定どおり")
                .Int("Post", "SkyBoostPercent", "空の明るさ (%)", 130, 50, 400, null)
                .Int("Post", "BloomPercent", "明るい所のにじみ (%)", 100, 0, 500, "0 = なし")
                .Int("Post", "AoPercent", "隅の陰り (AO) (%)", 80, 0, 100, "隅や物の足元を暗くする。0 = オフ")
                .Int("Post", "AoRangeCm", "AO の範囲 (cm)", 200, 20, 2000, null)

                .Heading("UE5 アプリ", null)
                .Path("UE", "Path", "UE5 アプリ (BveLightUE.exe)", "", null).Applies(Category.AfterAppRestart)
                .Text("UE", "Args", "UE5 アプリの追加引数", "-RenderOffscreen", 420, "VR の設定は「VR」タブで。-Bl... の一覧は bvelightue.ini のコメント").Applies(Category.PartlyAppRestart)
                .Bool("UE", "TextureThreads", "テクスチャを別スレッドで準備", "1", null).Restart()
                .Int("UE", "NewPerFrameMs", "新しい物の準備時間 (ms/フレーム)", 4, 0, 100, "多いと早く出るが駅で一瞬止まる。0 = 制限なし").Restart()
                .Int("UE", "LayerStepTenthMm", "重なった面のずらし (0.1 mm)", 40, 0, 1000, null).Restart()

                .Heading("開発・テスト用", null)
                .Bool("Render", "Renderer", "DX12 レンダラーを作る", "1", "オフ = ログを取るだけ").Restart()
                .Bool("Render", "DebugLayer", "Direct3D 12 デバッグレイヤー", "0", "Windows の「グラフィックス ツール」が必要").Restart()
                .Int("Phase0", "StatsIntervalSec", "ログの統計の間隔 (秒)", 5, 1, 600, null)
                .Choice("Test", "Mute", "BVE の音 (自動テスト用)", "", "既定は Windows の音量ミキサーの状態に触らない",
                        "|触らない (既定)", "0|起動時に音を出す", "1|起動時に音を消す")
                .Bool("Settings", "Enabled", "この設定画面を使う", "1", "オフにすると次の起動から無効 (戻すには bvelightue.ini を編集)").Restart()

                // Three keys of their own, no switch over them: "なし" is off, so one more setting would only
                // be a second place to look (2026-12-11)
                .Heading("開発用のキー", "どれも既定は「なし」(押しても何も起きない)。使うときだけキーを選びます。大きなファイルを書き、BVE が少し止まります。")
                .Key("Render", "CompareKey", "比較画像の保存キー", 0, "DX9 と DX12 の画像を BveLightUELogs に保存 (画面の大きさの BMP、1 枚 10 MB ほど)")
                .Key("Export", "Key", "シーン書き出しキー (glTF)", 0, "次のコマの 3D シーンを BveLightUEExport に書き出す (数十〜数百 MB。路線・車両のデータの複製になる)")
                .Key("Phase0", "DumpKey", "フレームダンプキー", 0, "次のコマの描画の命令をすべて BveLightUELogs に書く")
                .Action("ini", "bvelightue.ini をメモ帳で開く", null));

            return list;
        }
    }

    // Names of virtual-key codes as the user sees them ("F9", "L") and back.
    internal static class KeyNames
    {
        public static string Name(int vk)
        {
            if (vk == 0) return "なし";
            if (vk >= 0x70 && vk <= 0x87) return "F" + (vk - 0x70 + 1);
            if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return ((char)vk).ToString();
            return "0x" + vk.ToString("X2");
        }

        // -1 when the text is not a key
        public static int Parse(string text)
        {
            string t = (text ?? "").Trim();
            if (t.Length == 0 || t == "なし") return 0;
            int n;
            if (t.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
                return int.TryParse(t.Substring(2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out n) && n > 0 && n < 256 ? n : -1;
            if (t.Length > 1 && (t[0] == 'F' || t[0] == 'f') && int.TryParse(t.Substring(1), NumberStyles.None, CultureInfo.InvariantCulture, out n))
                return n >= 1 && n <= 24 ? 0x70 + n - 1 : -1;
            if (t.Length == 1)
            {
                char c = char.ToUpperInvariant(t[0]);
                if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
            }
            if (int.TryParse(t, NumberStyles.None, CultureInfo.InvariantCulture, out n)) return n > 0 && n < 256 ? n : -1;
            return -1;
        }

        public static string[] Common()
        {
            var l = new List<string> { "なし" };
            for (int i = 1; i <= 12; i++) l.Add("F" + i);
            for (char c = 'A'; c <= 'Z'; c++) l.Add(c.ToString());
            for (char c = '0'; c <= '9'; c++) l.Add(c.ToString());
            return l.ToArray();
        }

        // "Ctrl+Shift+F9" -> key and modifiers; false when it cannot be read
        public static bool ParseHotkey(string text, out int vk, out bool ctrl, out bool shift, out bool alt)
        {
            vk = 0; ctrl = shift = alt = false;
            if (string.IsNullOrEmpty(text)) return false;
            foreach (string part in text.Split('+'))
            {
                string p = part.Trim();
                if (p.Equals("Ctrl", StringComparison.OrdinalIgnoreCase) || p.Equals("Control", StringComparison.OrdinalIgnoreCase)) ctrl = true;
                else if (p.Equals("Shift", StringComparison.OrdinalIgnoreCase)) shift = true;
                else if (p.Equals("Alt", StringComparison.OrdinalIgnoreCase)) alt = true;
                else
                {
                    if (vk != 0) return false;
                    vk = Parse(p);
                    if (vk <= 0) return false;
                }
            }
            return vk > 0;
        }
    }
}
