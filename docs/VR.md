# VR表示（景色の立体視・ヘッドトラッキング・運転台パネル）

フォーク（tt-s8/BveLightUE）の `vr` ブランチで追加した実験的な機能です。上流
（KEIO8000/BveLightUE）にはありません。

Quest 3S などの PC VR ヘッドセット（Quest Link / OpenXR）で、BVE の景色を運転士の眼点から
立体視し、頭を振って側窓や信号を見られるようにします。運転台パネルもヘッドセット内に
表示されます（Phase 2）。

**現時点の制限**

- パネルは「BVE の画面全体（窓＋パネル＋2D 表示）を眼点前方の板に貼ったもの」です。
  実車の運転台のような立体形状ではありません。板の位置・大きさ・傾きは調整できます
  （下の「パネルの調整」）。
- パネルの解像度は BVE ウィンドウの解像度と同じです（BVE がパネルを描く解像度に縛られます）。
  計器がぼやける場合は BVE ウィンドウを大きくしてください。
- 前面ガラスの雨粒・ワイパー（[Glass] GlassRain）はモニタ側の合成にだけ出ます。
  ヘッドセット内のパネル板には出ません（景色側の雨は出ます）。
- 景色の立体視とパネル表示は 2026-12-23 に Quest 3S（Quest Link）で実機確認済みです
  （パネルは「概ねいい感じ」）。Phase 2.2（計器 HUD・トリガー長押し・DLSS 両眼対応）は
  実機未確認です。
- DLSS 超解像は、利用者が入れた DLSS（`BveLightUE-DLSS` フォルダ）がある場合に VR でも
  両眼に効くようになりました（Phase 2.2、下の「DLSS」）。フレーム生成（DLSS-G）は VR では
  引き続き無効です。
- Quest コントローラーで運転操作できます（Phase 2.1、下の「コントローラー操作」）。
  ただし BVE を管理者として実行している場合、UE アプリも同じ権限でないとキー注入が
  Windows に止められます（後述）。

## 仕組み

- UE アプリ側に OpenXR プラグインを有効化し、カメラコンポーネントを HMD にロック
  （`bLockToHmd`）しています。カメラアクターは従来どおり毎フレーム運転士の眼点へ移動し、
  ヘッドセットの姿勢がその相対変換として合成されます。投影はヘッドセット側のものを使い、
  BVE の投影行列・画角は VR 時には適用しません。
- VR 時は UE アプリが BVE の次フレームを待たずに描画します（ヘッドセットのリフレッシュに
  合わせて頭の姿勢をサンプリングするため）。景色の更新は BVE のフレームレートのままです。
- モニタ側の表示は従来どおりです。UE アプリのウィンドウ（ミラー表示）の絵が共有テクスチャ
  経由で BVE ウィンドウに合成され続けるので、パネル込みの画面はモニタで見えます。
  d3d9.dll 側の「新しい絵が出ていない＝ハング」判定もこの経路で満たされます。
- VR 時はモニタ側でマウスカーソルを表示し続けます（UE アプリのミラーウィンドウが
  アクティブになっても、BVE の運転画面でカーソルが隠されても）。モニタ側はメニューや
  設定の操作画面として使うためです。非 VR 時の挙動は従来どおりです。
- フレーム生成（[Render] FrameGen）は VR 時は自動でオフになります（再投影は OpenXR
  ランタイム側の仕事のため）。DLSS / FSR のアップスケーリングは従来どおり使えます。
- パネル（Phase 2）: d3d9.dll 側が、3D シーンより後の描画（運転台パネルと BVE の 2D 表示）を
  モニタ用に合成するのとは別に、透明な背景の上にもう一度描いて共有テクスチャで UE アプリへ
  渡します（色はアルファで乗算済み、アルファは覆っている割合。窓の部分は透明のまま）。
  UE アプリはそれを運転士の眼点（カメラアクター）の前方に置いた板に貼ります。板は頭の
  動きには追従しません（運転台の位置に固定）。パネルの絵は BVE のフレームレートで更新され、
  最大で 1 フレーム遅れます。
- パネルの絵は BVE ウィンドウ解像度ではなく、ヘッドセットの解像度で描きます。板
  （既定で幅 100cm・眼点から 70cm）は視野角で約 71 度を占め、Quest 3S の片眼
  （1832px、Link のレンダー解像度を上げればそれ以上）では 1400〜2000px ほどに見えるので、
  余裕を持って幅 2560px（縦横比はウィンドウのまま）で描画します。ウィンドウがそれより
  大きければウィンドウの大きさのままです。倍率は `-BlVrPanelScale=` で上書きできます
  （0 = 自動、1 = ウィンドウと同じ大きさ、上限 4 倍かつ各辺 4096px）。設定画面の VR タブ
  でも変更できます。ただし元のパネル画像自体の解像度は上がらないので、計器の絵そのものは
  車両データの解像度が上限です。文字表示（スタフなど）のように描画で作られる部分は
  高解像度の恩恵を受けます。計器 HUD の板も同じ考えで 1600x1000px で描きます。
- パネルの文字が見にくい主因は、(1) 絵が板に拡大されること（上記のとおり解消）、
  (2) 色がアルファ乗算済みなのに半透明マテリアルがブレンドでもう一度アルファを掛けるため、
  半透明の部分（スタフ表示など）が明るい景色の上で白っぽく薄くなることです。Phase 2.1 では
  マテリアルの Tint で不透明度と明るさを補正し（`-BlVrPanelAlpha` / `-BlVrPanelGain`）、
  板の後ろに暗い下地の板を置いてコントラストを戻しています（`-BlVrPanelBacking`）。
  板の幅の既定も 110cm から 100cm に下げ、拡大のぼやけと視界の占有を減らしました。
  ミップマップは、絵を毎フレーム GPU コピーする都合で生成していません
  （縮小時のちらつきが残る場合があります）。
- コントローラー（Phase 2.1/2.2）: UE アプリが OpenXR のモーションコントローラー入力
  （スティック・トリガー・ボタン）を読み、BVE のキー操作に変換して SendInput で送ります。
  キーボードのフォーカスは BVE ウィンドウのままです。主操作はトリガーの長押しです
  （下の「コントローラー操作」）。
- 計器 HUD（Phase 2.2）: F11（左グリップ）で「運転台パネル → 計器 HUD → すべて非表示」と
  切り替わります。計器 HUD は文字の板で、現在速度・現在時刻・次の停車駅と着発時刻・
  次の停車までの距離（300m 以内は停止位置までの距離を小数で）・速度制限（と次の制限）を
  出します。速度・位置・時刻は車両の ATS プラグインへ BVE が渡す値（atshook）から、
  次の停車駅・着発時刻はマップの `Station[key].Put` と停車場リストから、速度制限は
  マップの `SpeedLimit.Begin/End` から取ります。信号現示による制限
  （`Section.SetSpeedLimit`）は、どの現示が出ているか分からないため出しません。
  ATS プラグインが無い車両では速度・位置が取れず `--` 表示になります。
  文字はエンジン既定フォントで描きます（日本語システムフォントは実機で計測できても
  グリフが板に届かなかったため。`-BlVrHudSystemFont=1` で游ゴシック等に戻せます）。
- DLSS（Phase 2.2）: 利用者が入れた DLSS を使う自作 BveDLSS プラグインは、以前は
  「ビューが 1 つだけ」の場合にしか超解像を差し込まなかったため、両眼（2 ビュー）の VR では
  効いていませんでした。両眼それぞれに Streamline のビューポートを割り当て、両眼とも
  DLSS 超解像で描くようにしました。ビルドは従来どおり `-NoDLSS` で構いません
  （NVIDIA のプラグインは使わず、利用者が入れた DLL を読みます）。

## ビルド

[BUILDING.md](BUILDING.md) の手順どおりです。必要なものは同文書の 1 章を参照してください
（Visual Studio 2022、Unreal Engine 5.8、PowerShell 7）。

```powershell
# d3d9.dll と設定画面（リポジトリのフォルダで実行）
.\src\BveLightUE\build.ps1 -NoDeploy

# UE アプリ。最初は Development がおすすめです（UE のログが出るため。
# Shipping にはログがありません。動くことが確認できたら Shipping に替えてください）
$env:UE_ROOT = 'C:\Program Files\Epic Games\UE_5.8'
.\tools\ue5\package.ps1 -NoDLSS -Config Development
```

できたもの（`src\BveLightUE\build` の DLL 類と、パッケージ先の `BveLightUE\` フォルダ一式）を、
操作説明書 3 章のとおり `BveTs.exe` のあるフォルダへコピーします。`d3d9.dll` と UE アプリは
同じビルドの組み合わせで使ってください。

## 設定（bvelightue.ini）

設定ウィンドウ（Ctrl+Shift+F9、または BVE の右クリックメニュー）の「VR」タブで、
VR 表示の入／切、コントローラー操作とキー割り当て（左にコントローラーのボタン・
操作、右にその操作で BVE に送るキーボードキーを登録する形です。右の欄は一覧から
選ぶほか直接入力もできます）、長押しリピート、運転台パネルと
計器 HUD の板の位置・大きさ・濃さを GUI で変更できます。保存すると実際に読まれる
ini（`%LOCALAPPDATA%\BveLightUE\bvelightue.ini` など）の `[UE] Args` の VR 関連の
引数だけが書き換わり、ほかの手書きの引数はそのまま残ります。既定値に戻した項目は
引数自体が取り除かれます。変更は UE アプリの自動再起動で反映されます
（BVE の再起動は不要です）。

ini を直接編集する場合は、`[UE] Args` を次のように書き換えます
（`-RenderOffscreen` を外し、`-BveVR -vr` を入れます）。

```ini
[UE]
Args=-BveVR -vr
```

- `-BveVR` がこのフォークの VR モードのスイッチです。`-vr` は Unreal Engine 自身の
  「VR で起動する」スイッチです。
- VR をやめて元に戻すときは `Args=-RenderOffscreen` に戻します（UE アプリは自動で
  起動し直されます）。
- 画質はまず `[UE] Quality=medium` 程度から始めるのがおすすめです。重い場合は
  `low` や `ScreenPercent` を下げてください。Quest 3S のリフレッシュレートは
  まず 72Hz 固定を推奨します。

## パネルの調整

板の位置・大きさ・見やすさは `[UE] Args` に追加の引数で調整できます（センチメートル単位）。

```ini
[UE]
Args=-BveVR -vr -BlVrPanelDist=70 -BlVrPanelWidth=100 -BlVrPanelDrop=12 -BlVrPanelTilt=12
```

- `-BlVrPanelDist`（既定 70）: 眼点から板までの距離
- `-BlVrPanelWidth`（既定 100）: 板の幅。高さはパネルの絵の縦横比で決まります。
  小さくすると拡大のぼやけは減りますが文字も小さくなります
- `-BlVrPanelDrop`（既定 12）: 板の中心が眼点より下にある量
- `-BlVrPanelTilt`（既定 12）: 板の上端を遠ざける傾き（度）
- `-BlVrPanelAlpha`（既定 1.35）: 不透明度の倍率。スタフなどが薄く見える場合は上げます
- `-BlVrPanelGain`（既定 1.1）: パネルの明るさの倍率
- `-BlVrPanelBacking`（既定 0.30）: 板の後ろの暗い下地の濃さ（0〜0.9、0 で下地なし）。
  下地は窓の部分の景色も暗くします。気になる場合は下げてください
- `-BlVrPanelKey`（既定 122 = F11）: 板の切り替えキーの仮想キーコード。0 で無効
- `-BlVrPanelScale`（既定 0 = 自動）: パネルの絵の描画解像度の、ウィンドウに対する倍率。
  自動では幅 2560px になる倍率で描きます（ウィンドウがそれより大きければ等倍）。
  1 で従来どおりウィンドウと同じ大きさ、上限は 4 倍かつ各辺 4096px。大きくするほど
  文字は鮮明になりますが、共有テクスチャと描画のコストが増えます
- `-BlVrPanel=0`: 運転台パネルの板を出さない（計器 HUD の板は出ます）

計器 HUD の板も同じ形で調整できます。運転台パネルの板と違い、計器 HUD は既定で
頭の動きに追従し、視界の固定位置（正面やや下）に出ます。頭を回しても視界の中で
位置は変わりません。

- `-BlVrHudDist`（既定 65）/ `-BlVrHudWidth`（既定 62）/ `-BlVrHudDrop`（既定 16）/
  `-BlVrHudTilt`（既定 12）: 計器 HUD の板の距離・幅・下げ量・傾き（cm / 度）。
  視界固定のときは頭からの距離・視線より下げる量として読み替えます
- `-BlVrHudHeadLocked=0`: 視界固定をやめて、運転台パネルと同じく眼点の前に固定します
  （頭を動かすと視界の中で位置が変わります）
- `-BlVrHud=0`: 計器 HUD の板を作らない（F11 の循環ではその段階は空になります）

車両によってパネルの見え方が違うので、計器が読みやすい位置に合わせてください。
引数を変えると UE アプリは自動で起動し直されます。

## 起動順序

1. Quest 3S を Link ケーブルで接続し、Meta Quest Link を起動して、ヘッドセット側で
   Link の画面（PC VR のホーム）が出る状態にします。OpenXR ランタイムが Meta のものに
   なっていることを確認してください（Meta Quest Link アプリの設定）。
2. BVE を起動し、シナリオを選んで走行を始めます。UE アプリは自動で起動します。
3. ヘッドセット内に景色が出れば成功です。出ない場合は下の確認項目へ。
   （UE アプリ起動後にヘッドセットを接続しても、1 秒おきに有効化を試みます。）

## 操作

- **F12**: リセンター（今の頭の位置・向きを運転士の眼点として取り直します）。
  キーボードのフォーカスは BVE ウィンドウのままで構いません。
- **F11**: 板を「運転台パネル → 計器 HUD → すべて非表示 → 運転台パネル…」と切り替えます
  （左グリップでも同じ）。初期状態は運転台パネルです。
- ヘッドセットが有効になった直後にも一度自動でリセンターします。
- 運転操作はキーボード／マスコンのほか、Quest コントローラーでもできます（次項）。

## コントローラー操作

既定で有効です（`-BlVrController=0` で無効）。コントローラーのボタン・トリガー・
スティックの各方向はすべて独立に割り当てられます（同じ動作を複数のボタンに割り当てる
かどうかは設定画面の VR タブ「コントローラーのキー割り当て」で決められます。左欄は
ボタン名のみ、右欄で送るキーを選びます）。既定マッピングは BVE の既定キーに合わせた
ワンハンドル前提で、ツーハンドルの車両では `-BlVrOneHandle=0` を付けると左トリガーと
左スティック下／上の既定がブレーキ（`.` / `,`）になります。

| コントローラー | 既定 | 動作 |
|---|---|---|
| **右トリガー（長押し）** | Z | **力行ノッチ上げを連続投入**（押し込み具合と長押し時間で加速） |
| **左トリガー（長押し）** | Q（ワンハンドル）/ .（ツーハンドル） | **ブレーキノッチ上げを連続投入**（同上） |
| 右グリップ | Recenter | リセンター（F12 と同じ）。スティック／トリガーと同時押しで最速リピート |
| 左グリップ | BoardCycle | 板の切り替え（F11 と同じ）。同上 |
| 右スティック上／下（倒し続ける） | Z / A | 力行ノッチ上げ／中立へ戻す（連続、加速あり） |
| 右スティック左／右 | None | 既定ではなし（割り当て可能、連続投入） |
| 左スティック下／上（倒し続ける） | Q / A（ワンハンドル既定）、. / ,（`-BlVrOneHandle=0`） | ブレーキノッチ上げ／中立へ戻す（連続、加速あり） |
| 左スティック左／右 | None | 既定ではなし（割り当て可能、連続投入） |
| 右／左スティック押し込み | Delete / End | 保安装置のリセット類（車両の定義による） |
| A ボタン（押し続け） | Enter | 警笛（押し続けている間キーを押し続ける） |
| B ボタン（押し続け） | Space | ATS 確認（同上） |
| X / Y ボタン | ↑ / ↓ | レバーサー前進／後退 |
| メニュー | None | 既定ではなし（割り当て可能） |

- トリガーは押し込み 0.25 を超えると 1 ノッチ入り、押し続ける間ノッチが連続で入ります。
  間隔は最初約 0.20 秒で、押し込みが深いほど・長く押すほど短くなり、最速約 0.045 秒
  （毎秒 20 ノッチ以上）まで加速します。まとめて力行／ブレーキを入れたいときは深く長く、
  1〜2 ノッチだけなら軽く短く押してください。
- スティックの各方向も同じ加速リピートです（倒し具合 0.55 超で開始）。
- リピート間隔は引数で調整できます: `-BlVrRepeatStart`（最初の間隔、既定 0.20 秒）、
  `-BlVrRepeatMin`（最速の間隔、既定 0.045 秒）、`-BlVrRepeatAccel`
  （最速に達するまでの長押し時間、既定 0.9 秒）。
- 各ボタンの割り当ては引数でも変えられます: `-BlVrKeyRightTrigger=Z`
  `-BlVrKeyLeftTrigger=Q` `-BlVrKeyRightGrip=Recenter` `-BlVrKeyLeftGrip=BoardCycle`
  `-BlVrKeyRightStickUp=Z` `-BlVrKeyRightStickDown=A` `-BlVrKeyRightStickLeft=None`
  `-BlVrKeyRightStickRight=None` `-BlVrKeyLeftStickUp=A` `-BlVrKeyLeftStickDown=Q`
  `-BlVrKeyLeftStickLeft=None` `-BlVrKeyLeftStickRight=None`
  `-BlVrKeyRightStickClick=Delete` `-BlVrKeyLeftStickClick=End` `-BlVrKeyButtonA=Enter`
  `-BlVrKeyButtonB=Space` `-BlVrKeyButtonX=Up` `-BlVrKeyButtonY=Down`
  `-BlVrKeyMenu=None`。値は英数字 1 文字か、Enter / Space / Comma / Period / Up / Down /
  Left / Right / Home / End / Delete / Backspace / Escape / Tab / F1〜F12 か、
  `BoardCycle`（板の切替）/ `Recenter`（リセンター）/ `None`（なし）です。
  トリガーとスティック方向に `BoardCycle` / `Recenter` を割り当てた場合は、倒した瞬間に
  1 回だけ働きます（連続投入はキーのときだけ）。
- 旧形式の共有トークン（`-BlVrKeyPowerUp` `-BlVrKeyPowerDown` `-BlVrKeyBrakeUp`
  `-BlVrKeyBrakeDown` `-BlVrKeyHorn` `-BlVrKeyAts` `-BlVrKeyReverserF` `-BlVrKeyReverserB`
  `-BlVrKeyReset1` `-BlVrKeyReset2`）も読みます。そのトークンが駆動していたボタン全部の
  既定として扱われ、ボタンごとのトークンがあればそちらが優先されます。設定画面でも
  旧トークンの値が各行に表示され、行を変更するとボタンごとのトークンとして保存されます
  （既存の設定は壊れません）。
- **管理者実行の注意**: BVE を管理者として実行している場合、通常権限の UE アプリからの
  キー注入は Windows（UIPI）に止められ、コントローラー操作が効きません。その場合は
  BVE を通常権限で起動するか、UE アプリ側も管理者権限になるよう BVE の起動方法を
  そろえてください。F11 / F12（キー状態の読み取り）は権限が違っても効きます。
- コントローラーが接続されていない場合は何もしません。入力を受け取ると UE アプリの
  ログに `vr: controller input received` が一度出ます。出ない場合は入力が UE アプリに
  届いていないので、その旨を控えてください。

## テスト確認項目

- [ ] ビルドが通る（d3d9.dll / UE アプリの両方）
- [ ] VR 設定で BVE を起動し、タイトルバーに「風景: UE5」が出る
- [ ] ヘッドセット内に景色が立体視で出る（両眼で視差がある）
- [ ] 頭を左右・上下に振ると視点が追従する（側窓の外・後方が見える）
- [ ] F12 でリセンターできる
- [ ] ヘッドセット内に運転台パネルが出て、計器（速度計・圧力計・ランプ）が読める
- [ ] パネルの窓部分が透けて景色が見える（板全体が不透明になっていない）
- [ ] 頭を振ってもパネルが運転台の位置に留まる（頭に付いてこない）
- [ ] 針・ランプ・補助表示が BVE のフレームに合わせて更新される
- [ ] F11 と左グリップで「運転台パネル → 計器 HUD → すべて非表示」と切り替わる
- [ ] 計器 HUD に速度・時刻・次の停車駅と着発時刻・次の停車までの距離・速度制限が出る
      （取れない項目は `--`。d3d9 側ログに `vr hud: N stops, M speed limit marks` が出る）
- [ ] スタフ表示の文字が読める（薄い場合は `-BlVrPanelAlpha` / `-BlVrPanelBacking` を上げる）
- [ ] 右トリガー長押しで力行が、左トリガー長押しでブレーキが連続で入る
      （深く長く押すほど速くなる）。A で警笛、B で ATS 確認、X/Y でレバーサー
      （ログに `vr: controller input received` が出る）
- [ ] DLSS が効いている（UE ログに `DLSS 'performance' (installed): on` と
      `installed DLSS: stereo view family (VR) - scaling both eyes` が出る）
- [ ] モニタ側の BVE ウィンドウにも従来どおりパネル込みで表示され続ける
      （数十秒待っても UE アプリが再起動ループにならない）
- [ ] `Args=-RenderOffscreen` に戻すと従来のモニタ表示に戻る
- [ ] フレームレート（ヘッドセット内がカクつかないか、酔いがないか）

## ログの場所

VR モード（`-BveVR`）では、UE アプリのログは d3d9.dll 側のログと同じフォルダに
`BveLightUE_ue_native_<日時>.log` として出ます（起動時に `-abslog` で指定しています。
既定の `Saved\Logs` は、BVE の置き場所や管理者実行かどうかで場所が変わり、Program Files
配下では書けないことがあるためです）。フォルダは、BVE フォルダに書ける場合は
`BVE フォルダ\BveLightUELogs\`、書けない場合は `%LOCALAPPDATA%\BveLightUE\BveLightUELogs\`
で、d3d9.dll 側ログ（`BveLightUE_native_<日時>.log`）と同じ場所です。d3d9.dll 側ログにも
`ue: VR mode: the application's log goes to ...` とフルパスが出ます。

確認は PowerShell で、例えば:

```powershell
$log = (Get-ChildItem "$env:LOCALAPPDATA\BveLightUE\BveLightUELogs\BveLightUE_ue_*.log" |
  Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
Select-String -Path $log -Pattern 'vr:|DLSS' | Select-Object -First 40
```

## うまくいかないときの見分け方

- **ヘッドセット内に何も出ない／Link のホームのまま**:
  OpenXR ランタイムが Meta になっていない、または Link が接続できていない可能性。
  ほかの PC VR アプリで表示できるか先に確認してください。
- **モニタには出るがヘッドセットは真っ黒**:
  UE アプリのログ（上の「ログの場所」）で `vr:` で始まる行を
  確認してください。`vr: -BveVR given, HMD enabled` が出ていれば HMD 有効化までは成功です。
  `not up yet` のままならランタイム側の問題です。
- **数十秒ごとに景色がリセットされる（UE アプリ再起動ループ）**:
  d3d9.dll 側のログ（`BveLightUELogs\BveLightUE_native_*.log`）で
  `it is hung: no new picture` が出ていないか確認してください。出ている場合は
  ミラー表示の絵が共有テクスチャへ届いていないので、そのログを控えてください。
- **視点がずれている／向きが合わない**: 正面を向いて F12 でリセンターしてください。
- **パネルが出ない**: UE アプリのログで `vr: cab panel` の行を確認してください。
  `cab panel board ...` が出ていれば板は作られています。`cab panel picture <幅>x<高さ>` が
  出ていなければ、d3d9.dll 側からパネルの絵が届いていません（DLL と UE アプリが同じビルドの
  組み合わせか確認してください。リンク版が上がっているので、古い DLL との組み合わせでは
  UE アプリが起動しません）。d3d9.dll 側のログに `shared panel textures` が出ているかも
  確認してください。
- **パネルが近すぎる／遠すぎる／傾きが逆**: 上の「パネルの調整」の引数で合わせてください。
- **パネルの文字が薄い／ぼやける**: `-BlVrPanelAlpha` と `-BlVrPanelBacking` を上げて
  ください。パネルの絵はヘッドセットの解像度（幅 2560px）で描かれるので、BVE ウィンドウの
  大きさは関係ありません（d3d9.dll 側のログの `shared panel textures` の行で実際の
  解像度を確認できます）。それでもぼやける場合は元のパネル画像の解像度が上限か、
  Link のレンダー解像度が低い可能性があります。
- **コントローラーが効かない**: UE アプリのログ
  （`%LOCALAPPDATA%\BveLightUE\BveLightUELogs\BveLightUE_ue_*.log`）で次の行を
  確認してください。`vr: controller driving on`（操作が有効）、
  `vr: controller keys ...` と `vr: controller Enhanced Input context added`
  （入力の受け口が用意できたか）、`vr: controller input received`（実際に入力が
  届いたか）。最後の行が出ない場合は `vr: controller input not received yet ...`
  が 15 秒ごとに最大 5 回出ます（トリガー・スティックの生値、ボタンの状態、
  Enhanced Input の用意ができたか、HMD の接続状態を含みます）。その行を控えて
  ください。`vr: OpenXR interaction profiles in config:` の行も確認してください
  （Oculus Touch を含む一覧が出るはずです。Khronos Simple だけの場合は設定が
  壊れています）。入力キーは `OculusTouch_*`（UE 5.8 の OpenXR プラグインは
  `Profile_Hand_Identifier_Component` 形式のキー名しかバインドしません。旧
  `MotionController_*` 名では値が常に 0 でした）。`-BlVrControllerDebug=1` を
  `[UE] Args` に足すと、左右トリガー・グリップ・スティック Y・A/B/X/Y の生値が
  1 秒ごとに `vr: controller debug ...` と出ます。あわせて、ヘッドセットを
  被っているか、コントローラーが起きているか、
  Link が接続できているか確認してください（OpenXR の入力はセッションがフォーカス
  状態になるまで届きません）。`controller input received` が出ていて BVE が反応
  しない場合は、BVE が管理者実行になっていないか確認してください
  （上の「管理者実行の注意」）。
- **頭を振ると景色が遅れてついてくる・酔う**: 画質を下げてフレームレートを確保して
  ください（Quality=low、ScreenPercent を下げる、72Hz 固定）。

- **DLSS が効いていない気がする**: UE アプリのログで `vr: DLSS super resolution` の行
  （要求されているか）、`DLSS '...' (installed): on`（有効化できたか）、
  `installed DLSS: stereo view family (VR) - scaling both eyes`（両眼に差し込めたか）を
  確認してください。`not installed` / `not available` の場合は `BveLightUE-DLSS` フォルダと
  ini の DLSS 設定を確認してください。画質設定の ScreenPercent が DLSS の倍率より
  優先される場合があります（DLSS 使用時は ScreenPercent を空にするのがおすすめです）。
- **計器 HUD にしても何も出ない**: UE アプリのログに
  `vr: instrument HUD board ...`（板が作られたか）、`vr: board instrument HUD`
  （F11 で切り替わったか）、`vr: instrument HUD first drawn`（文字が描かれたか）、
  `vr: HUD font measure ...`（フォントが読めたか。読めない場合はエンジン既定
  フォントに切り替わります）が出ているか確認してください。情報が取れていない
  場合でも `-- km/h` の板は出ます。板は出るのに文字だけ出なかった問題
  （2026-12-23）は、日本語システムフォントのグリフがキャンバスに届いていなかった
  ため、エンジン既定フォントを既定にし、下地タイルも外して ClearColor のみに
  しています（`vr: HUD font engine default` の行が出ます）。
- **計器 HUD が `--` ばかり**: 車両に ATS プラグインが無いと速度・位置が取れません。
  次の停車駅が出ない場合は d3d9 側ログの `vr hud:` 行で、停車位置が何件読めたか
  確認してください（マップに `Station[key].Put` が無い路線では出ません）。
