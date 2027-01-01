<img src="icon.png" width="128" alt="iBolo64">

# iBolo64

[English](../README.md) | **日本語** | [한국어](README.ko.md) | [简体中文](README.zh-Hans.md) | [繁體中文](README.zh-Hant.md)

iBolo64 は iDroid をもとに開発された、x64 Windows PC で iOS を実行するソフトウェアです。仮想マシンは使用しません。

- iOS の各プロセスは Windows のプロセスとして動作します。
- JIT が arm64 命令を x86-64 に変換し、ikernel が XNU に代わってシステムコールに応答します。
- Metal の描画は Vulkan に変換し、GPU で処理します。

現在、iOS 27.2.1 のホーム画面まで起動でき、マウスとキーボードの操作、ネットワーク、サウンド、カメラ、マイクに対応しています。

<p align="center">
  <img src="images/window-ja.png" width="560" alt="iBolo64 のコントロールウィンドウ">
  <img src="images/home.jpg" width="254" alt="Windows 上の iOS 27 のホーム画面">
</p>

## インストール方法

### 動作要件

- x64 プロセッサと 64 ビット版 Windows。現在、動作を確認しているのは Windows 11 のみです。
- Vulkan 1.3 に対応した NVIDIA の GPU。ほかの GPU ではテストしていません。
- 16 GB のメモリ（32 GB を推奨）と、SSD（NTFS 形式）に 32 GB の空き容量。

### 手順

1. [Releases](https://github.com/git9976/iBolo64/releases/latest) から `iBolo64-setup.exe` をダウンロードするか、[自分でビルド](#ビルドとパッケージ化)して実行します。現在のユーザー用にインストールされ、管理者権限は不要です。
2. iBolo64 を開き、[**対応ファームウェア**](https://github.com/git9976/iBolo64/releases/latest)の完全な IPSW をコントロールウィンドウにドロップします。IPSW はご自身で用意してください。インポートにはネットワーク接続と 22 GB 以上の空き容量が必要で、約 5 分かかります。
3. コントロールウィンドウで「起動」をクリックします。iOS は別のウィンドウに表示されます。初回の起動は時間がかかり、約 5 分後にホーム画面が表示されます。
4. **コンパイルを待ちます**。iOS とそのアプリは ARM 向けに作られており、実行するには x86 の命令への変換が必要です。そのため、初めてホーム画面が表示されたときは、CPU 使用率の上昇、壁紙が黒くなる、アプリの読み込みが遅い、システムの動作がカクつくといった症状が出ることがあります。変換した結果は保存されるため、ほかに互換性の問題がなければ、通常は約 **15 分**使用すると滑らかになります。

## 使い方

### アプリのインストール

復号済みの IPA をコントロールウィンドウ（iOS のウィンドウではありません）にドロップするとインストールできます。iOS の再起動は不要です。iOS が起動していない場合は、次に iOS を起動したときにインストールされます。復号されていない IPA はインストールできません。

### マウスとキーボードの操作

iOS のウィンドウでの操作：

| 操作 | 方法 |
|---|---|
| タップ、長押し、スワイプ | マウスの左ボタンでクリック、長押し、ドラッグ |
| ページのスクロール | ホイールを回す |
| 2 本指での拡大と縮小 | 左ボタンを押したままホイールを回す（上で拡大、下で縮小） |
| ホーム画面に戻る | 右クリック、または Esc |
| 開いているアプリの表示 | ホイールをクリック、または F8 |
| 画面の向きの切り替え（縦、横） | F7、またはコントロールウィンドウの「回転」 |
| 画面のロックと点灯 | F9 |
| 音量ボタン | PgUp、PgDn |
| コピーとペースト | Ctrl+C、Ctrl+V（Windows との間で文字をコピー可能） |

### 設定

次の設定は、コントロールウィンドウまたは[コマンドライン](#コマンドライン)で変更できます。

| 設定 | 既定値 | 反映 |
|---|---|---|
| カメラ | オフ | すぐに |
| マイク | オフ | すぐに |
| サウンド | オン | すぐに |
| メモリ上限（4～16 GB） | 6 GB | 次回の起動時 |
| リフレッシュレート（60、90、120 Hz） | 60 Hz | 次回の起動時 |
| グラフィック高速化 | オン | 次回の起動時 |
| iOS の言語 | — | 次回の起動時 |
| シリアル番号 | 内蔵の番号 | 次回の起動時 |
| システムの保存場所 | ユーザーフォルダーの `iBolo64\instances` | すぐに |

- **カメラ：** PC の Web カメラを使用します。Web カメラは、iOS のアプリがカメラを使用している間だけ動作します。フラッシュには対応していません。初めてオンにした後は、すでに開いているアプリを開き直してください。
- **保存場所：** 変更すると、コントロールウィンドウには新しい場所にあるシステムだけが表示されます。既存のシステムは削除されず、元の場所に戻すと再び表示されます。既存のシステムも移動するには、先に iOS を終了してから `ibolo64 folder C:\iOS move` を実行します。移動できるのは同じドライブ内だけで、ほかのドライブには移動できません。
- **キャッシュを消去：** iOS の以前の起動で残った一時ファイルを、コントロールウィンドウのボタンで削除します。アプリとデータは残ります。先に iOS を終了してください。
- **コントロールウィンドウの言語：** 簡体字中国語、繁体字中国語、英語、日本語、韓国語に対応しています。既定では Windows の言語に従い、右上の地球のボタンで変更できます。

### 共有フォルダー

PC と iOS で 1 つのフォルダーを共有します。iOS では「ファイル」アプリの「この iPhone 内」→「Windows」にあります。Windows では、コントロールウィンドウの「共有フォルダー」をクリックすると開きます。[コマンド](#フォルダーの共有)も使用できます。初めて使用する前に、iOS で「ファイル」アプリを一度開いてください。

### コマンドライン

コマンドラインプログラムは、インストール先フォルダーの `bin\ibolo64.exe` です。PowerShell で次の行を実行すると、ターミナルを閉じるまで `ibolo64` という名前で使用できます。

```powershell
Set-Alias ibolo64 "$env:LOCALAPPDATA\Programs\iBolo64\bin\ibolo64.exe"
```

#### 起動と操作

```powershell
ibolo64 start
ibolo64 install app.ipa
ibolo64 tap 0.5 0.83 type "hello" key return shot picture.png
ibolo64 stop
ibolo64 help                        # すべてのコマンド
```

座標は左上を原点とし、0 から 1 の値で指定します。`type` で入力できるのは US キーボードの文字だけです。日本語などを入力するには `copy 文字列 key cmd+v` を使用してください。

#### アプリとクラッシュ

```powershell
ibolo64 apps                        # アプリと識別子の一覧
ibolo64 launch com.example.app      # アプリを起動
ibolo64 launch com.example.app --log  # 起動して出力をリアルタイムで表示
ibolo64 close com.example.app       # アプリを終了
ibolo64 crash                       # iOS の起動後に発生したクラッシュ
```

#### フォルダーの共有

```powershell
ibolo64 share open                  # エクスプローラーで開く
ibolo64 share put photo.jpg         # ファイルを追加
ibolo64 share get notes.txt         # 現在のディレクトリにコピー
```

#### 設定の変更

```powershell
ibolo64 camera on                   # カメラ。オフにするには off
ibolo64 microphone on               # マイク
ibolo64 sound on                    # サウンド
ibolo64 memory 8                    # メモリ上限（GB）
ibolo64 refresh 120                 # リフレッシュレート（Hz）
ibolo64 graphics off                # グラフィック高速化、on でオン
ibolo64 language ja                 # iOS の言語
ibolo64 serial NUMBER               # シリアル番号
ibolo64 folder D:\iOS               # システムの保存場所
ibolo64 folder C:\iOS move          # 既存のシステムも移動
ibolo64 clean                       # キャッシュを消去
```

## ビルドとパッケージ化

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

x64 版の Windows 10 または 11 が必要です。スクリプトは依存関係（約 530 MB、ほかに Rust と Go のモジュール）をダウンロードし、ビルド、テスト、パッケージ化を行います。結果は `_build\package` に保存されます。

- `iBolo64-setup.exe`：インストーラー。更新する前に iOS を終了し、コントロールウィンドウを閉じてください。アンインストールしても、iOS システムとそのデータは残ります。
- `iBolo64.zip`：インストール不要版。展開して `iBolo64.exe` を開きます。

プログラムにはコード署名がないため、Windows で「不明な発行元」と表示される場合があります。一部のツールは 260 文字を超えるパスに対応していないため、プロジェクトは短いパスに置いてください。

各手順を個別に実行することもできます。

| スクリプト | 内容 |
|---|---|
| `scripts\fetch-deps.ps1` | 依存関係をダウンロード（iOS 用のインストールコンポーネント `idroid-installd` とカメラコンポーネント `ISP.mediacapture` を含む） |
| `scripts/build-guest.sh` | Xcode 27.2 を入れた Mac で、iOS で動作するコンポーネントをソースからビルド。GitHub でのビルド時に実行され、Windows ではダウンロードしたものを使用 |
| `scripts\build-graphics.ps1` | グラフィックスライブラリをビルド |
| `scripts\build-fwprep.ps1`、`scripts\build-register.ps1` | ファームウェア展開ツールとアプリ登録コンポーネントをビルド |
| `scripts\collect-licenses.ps1` | サードパーティのライセンスを収集 |
| `scripts\package.ps1` | 本体をビルドし、テストとパッケージ化を実行 |

## ライセンス

[GPL-3.0-or-later](../LICENSE) で公開しています。サードパーティのコードには、それぞれのライセンスが適用されます。

- [iDroid](https://github.com/tiann/iDroid)（変更あり）：GPL-3.0-or-later
- [reims-vgpu](https://github.com/steelbrain/reims-vgpu)、[metal2vulkan](https://github.com/steelbrain/metal2vulkan)（変更あり）：GPL-2.0-or-later または LGPL-3.0-or-later
- [dynarmic](https://github.com/azahar-emu/dynarmic)（変更あり）：0BSD

その他のコンポーネント、正確なバージョン、ソースの入手先、ライセンス全文は [THIRD_PARTY_LICENSES.txt](../third_party/licenses/THIRD_PARTY_LICENSES.txt) にあります。

GPL 第 7 条 (e) に基づき、本プロジェクトのライセンスは、iBolo64 の名称とアイコンについて商標法上の権利を許諾するものではありません。

本プロジェクトは Apple および Microsoft とは関係ありません。iOS システム、ファームウェア、Apple の非公開ソースコードは含まれていません。
