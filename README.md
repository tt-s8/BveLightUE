# BveLightUE

> [!IMPORTANT]
> **これは VR 表示用のフォークです。** [KEIO8000/BveLightUE](https://github.com/KEIO8000/BveLightUE) をフォークし、Quest 3S などの PC VR ヘッドセット（Quest Link / OpenXR）で景色を立体視・ヘッドトラッキングできるようにする実験的な変更を `vr` ブランチで加えています。**このフォークの VR 機能は AI（Muse）が開発したものです。** 上流の作者によるものではなく、上流への問い合わせはしないでください。VR の使い方と制限は [docs/VR.md](docs/VR.md) を読んでください。

**BVE Trainsim 6 用 Unreal Engine 描画アドオン（仮）**

> [!WARNING]
> これはベータ版（0.2.4）です。不具合が残っています。
> 機能、設定、シナリオに書く設定の書式、文書の内容は、**予告なく変更されることがあります**。
> 詳しくは [ベータ版の注意・既知の問題](docs/BETA_NOTES.md) を読んでください。

BveLightUE は、BVE Trainsim 6 の景色を Unreal Engine 5 で描き直して、BVE のウィンドウに表示するアドオンです。
太陽の光と影、空、雲、霧、明るさの自動調整（露出）をつけます。列車の運転と路線のシミュレーションは、これまでどおり BVE が行います。

このアドオンは個人が作った非公式のものです。BVE Trainsim の作者、Epic Games、NVIDIA、Advanced Micro Devices, Inc. (AMD) とは関係がなく、これらの方々の承認や保証を受けたものではありません。
問い合わせは、BVE の作者や路線・車両の作者ではなく、このリポジトリの [Issues](https://github.com/KEIO8000/BveLightUE/issues) にお願いします。

## ダウンロード

利用者向けのファイルは、このリポジトリの [Releases](https://github.com/KEIO8000/BveLightUE/releases) から取ってください（`BveLightUE-0.2.4.zip`）。
ソースコードからビルドする必要はありません。

## かんたんな使い方

1. BVE Trainsim 6 を終了します。
2. zip を展開します。
3. 展開したフォルダの `BveLightUE\Engine\Extras\Redist\en-us\vc_redist.x64.exe`（Microsoft Visual C++ ランタイムのインストーラ）を実行し、画面に従って入れます。
   - 同じ版がもう入っているときは「セットアップの変更」（修復 / アンインストール）の画面が出ます。何もせず「閉じる」を押してください。
   - もっと新しい版が入っているときは、「別のバージョンが既にインストールされています」（0x80070666）と出て止まります。そのままで大丈夫です。閉じてください。
   - 再起動を求められたら、再起動してください。
4. `d3d9.dll`、`BveLightUESettings.dll`、`bvelightue.ini`、`bvelightue-rules.ini`、`amd_fidelityfx_loader_dx12.dll`、`amd_fidelityfx_framegeneration_dx12.dll`、`BveLightUE` フォルダの 7 つを、`BveTs.exe` があるフォルダにコピーします。
5. BVE を起動します。景色が Unreal Engine 5 の描画に切り替わります。
6. 設定は、BVE の右クリックメニュー、または Ctrl+Shift+F9 で開きます。
7. （任意）RTX シリーズのカードなら、設定画面の「NVIDIA DLSS を入れる / 外す...」で NVIDIA DLSS を自分で入れられます。NVIDIA DLSS と NVIDIA Streamline のファイルは配布物に入っておらず、NVIDIA の配布場所から直接ダウンロードします。
8. （任意）AMD FSR（拡大とフレーム生成）は配布物に入っています。設定画面でオンにできます。どのメーカーのカードでも使えます。詳しくは [操作説明書](docs/USER_GUIDE.md) 5.9 を読んでください。

景色が UE5 にならず、BVE のタイトルバーに「Visual C++ ランタイム (x64) が必要です」と出たとき、または「Microsoft Visual C++ ... Redistributable (x64)」を入れるか尋ねる画面が出たときは、手順 3 のインストーラを実行してください（尋ねる画面なら「はい」）。

前の版から更新するときは、[操作説明書](docs/USER_GUIDE.md) 3 章の「前の版から更新する」の手順に従ってください（`BveLightUE` フォルダは入れ替え、古い `bvelightue.ini` を残すときは、開発用の比較画像のキー（`F10`）を「なし」にします）。

元に戻すには、コピーしたものを消します。詳しくは [操作説明書](docs/USER_GUIDE.md) を読んでください。

### 動作環境

- Windows 10 / 11（64 ビット）、BVE Trainsim 6
- DirectX 12 とレイトレーシング（DXR）に対応した GPU
- Microsoft Visual C++ 再頒布可能パッケージ（x64、14.50.35719 以上。インストーラは配布物に入っています。上の手順 3）

## 文書

| 文書 | 内容 |
|---|---|
| [操作説明書](docs/USER_GUIDE.md) | プレイヤー向け。インストール、設定画面、キー操作、困ったとき |
| [路線制作者向け仕様書](docs/ROUTE_AUTHOR_SPEC.md) | 路線・シナリオの作者向け。シナリオに書く設定、路線ごとの設定ファイル、光と質感のルール |
| [ベータ版の注意・既知の問題](docs/BETA_NOTES.md) | ベータ版の注意、入っていないもの、既知の問題、不具合の報告 |
| [変更履歴](docs/CHANGELOG.md) | 版ごとの変更 |
| [利用許諾（EULA）](docs/EULA.md) | 配布物を使う条件 |
| [自作部分のライセンス（LICENSE）](LICENSE) | 作者が書いたコードと文書の MIT ライセンス |
| [第三者ライセンス表記](docs/THIRD_PARTY_NOTICES.md) | Unreal Engine とその部品、Streamline のヘッダー、AMD FSR、Visual C++ ランタイムのインストーラ |
| [クレジット・商標表記](docs/CREDITS.md) | Unreal Engine のクレジット、商標 |
| [データの扱い](docs/DATA_HANDLING.md) | 通信（DLSS を入れるときだけ）、書き出すファイル、ログの中身 |
| [ソースからのビルド](docs/BUILDING.md) | 開発者向け。ビルドの手順 |

## ライセンス

- BveLightUE（作者が書いたコードと文書）: Copyright © 2026 KEIO8000
- 作者が書いたコードと文書は、オープンソースの [MIT ライセンス](LICENSE) です。
- 次のものは作者が作ったものではなく、MIT ライセンスの対象外です。それぞれの権利者のライセンスに従います。
  - Unreal® Engine（配布物の描画アプリに含まれます。Unreal Engine EULA）
  - Unreal Engine に付属する部品（[第三者ライセンス表記](docs/THIRD_PARTY_NOTICES.md)）
  - NVIDIA Streamline のヘッダー（MIT ライセンス、NVIDIA。ソースの `ue5/BveLightUE/Plugins/BveDLSS/Source/ThirdParty/Streamline`）
  - AMD FSR の Unreal Engine プラグイン（MIT ライセンス、AMD。配布物の描画アプリに含まれます）
  - AMD FidelityFX の DLL（`amd_fidelityfx_loader_dx12.dll`、`amd_fidelityfx_framegeneration_dx12.dll`、プラグイン内の `amd_fidelityfx_upscaler_dx12.dll`。AMD FidelityFX SDK のバイナリ用ライセンス、AMD。配布物に含まれます。ライセンスの文は配布物の `licenses` フォルダにあります）
  - AMD FSR の API ヘッダー（MIT ライセンス、AMD。ソースの `src/BveLightUE/third_party/ffx`）
  - Microsoft Visual C++ 再頒布可能パッケージのインストーラ（`BveLightUE\Engine\Extras\Redist\en-us` の `vc_redist.x64.exe`、`vc_redist.arm64.exe`。Microsoft の使用許諾。配布物に含まれます）
  - NVIDIA DLSS（配布物には入っていません。利用者が自分で入れたものは NVIDIA のライセンスに従います）
  - BVE Trainsim、路線・車両のデータ（入っていません）
- 配布物（Releases の zip）を使う条件は [利用許諾（EULA）](docs/EULA.md) にあります。

BveLightUE uses Unreal® Engine. Unreal® is a trademark or registered trademark of Epic Games, Inc. in the United States of America and elsewhere.
Unreal® Engine, Copyright 1998 – 2026, Epic Games, Inc. All rights reserved.
