<img src="icon.png" width="128" alt="iBolo64">

# iBolo64

[English](../README.md) | [日本語](README.ja.md) | [한국어](README.ko.md) | [简体中文](README.zh-Hans.md) | **繁體中文**

iBolo64 以 iDroid 為基礎開發，可在 x64 Windows 電腦上執行 iOS，無需虛擬機器。

- 每個 iOS 處理程序對應一個 Windows 處理程序。
- JIT 將 arm64 指令轉譯為 x86-64，ikernel 代替 XNU 回應系統呼叫。
- Metal 圖形轉換為 Vulkan，由顯示卡繪製。

目前可進入 iOS 27.2.1 的主畫面，支援滑鼠和鍵盤操作、網路、聲音、相機和麥克風。

<p align="center">
  <img src="images/window-zh-Hant.png" width="560" alt="iBolo64 控制視窗">
  <img src="images/home.jpg" width="254" alt="在 Windows 上執行的 iOS 27 主畫面">
</p>

## 安裝方法

### 電腦需求

- x64 處理器，64 位元 Windows。目前僅在 Windows 11 上完成測試。
- 支援 Vulkan 1.3 的 NVIDIA 顯示卡。其他顯示卡未經測試。
- 16 GB 記憶體（建議 32 GB），固態硬碟（NTFS 格式）有 32 GB 可用空間。

### 安裝步驟

1. 從 [Releases](https://github.com/git9976/iBolo64/releases/latest) 下載 `iBolo64-setup.exe`，或[自行編譯](#編譯和打包)，然後執行。僅為目前的使用者安裝，無需系統管理員權限。
2. 打開 iBolo64，將[**本程式支援的韌體**](https://github.com/git9976/iBolo64/releases/latest)（完整 IPSW）拖放到控制視窗。IPSW 須自行準備。匯入需要網路連線和至少 22 GB 可用磁碟空間，約需 5 分鐘。
3. 在控制視窗中按一下「啟動系統」，iOS 會在單獨的視窗中顯示。首次啟動較慢，約 5 分鐘後進入主畫面。
4. **等待編譯**。iOS 及其 App 採用 ARM 架構，需要轉譯為 x86 指令才能執行。因此首次進入主畫面時，可能出現 CPU 使用率高、桌布變黑、App 載入緩慢和卡頓。轉譯結果會保留，如果沒有其他相容性問題，通常使用約 **15 分鐘**後會變得流暢。

## 使用方法

### 安裝 App

將已解密的 IPA 拖放到控制視窗（不是 iOS 視窗）即可安裝，無需重新啟動 iOS。iOS 未執行時，App 會在下次啟動 iOS 時安裝。未解密的 IPA 無法安裝。

### 滑鼠和鍵盤操作

以下操作在 iOS 視窗中使用：

| 操作 | 方法 |
|---|---|
| 點按、長按、滑動 | 按一下、按住、拖曳滑鼠左鍵 |
| 捲動頁面 | 捲動滾輪 |
| 兩指縮放 | 按住左鍵並捲動滾輪，向上放大，向下縮小 |
| 返回主畫面 | 按一下右鍵，或按 Esc |
| 查看已打開的 App | 按一下滾輪，或按 F8 |
| 橫向、直向切換 | F7，或按一下控制視窗的「旋轉」 |
| 鎖定或點亮螢幕 | F9 |
| 音量鍵 | PgUp、PgDn |
| 拷貝、貼上 | Ctrl+C、Ctrl+V，可與 Windows 互相複製文字 |

### 設定

以下設定均可在控制視窗中更改，也可透過[命令列](#命令列)更改：

| 設定 | 預設 | 生效時間 |
|---|---|---|
| 相機 | 關閉 | 立即 |
| 麥克風 | 關閉 | 立即 |
| 聲音 | 開啟 | 立即 |
| 記憶體上限（4 到 16 GB） | 6 GB | 下次啟動 |
| 更新頻率（60、90 或 120 Hz） | 60 Hz | 下次啟動 |
| 顯示卡加速 | 開啟 | 下次啟動 |
| iOS 語言 | — | 下次啟動 |
| 序號 | 內建序號 | 下次啟動 |
| 系統存放位置 | 使用者資料夾下的 `iBolo64\instances` | 立即 |

- **相機：** 使用電腦的攝影機，僅在 iOS App 使用相機時啟用，不支援閃光燈。首次開啟後，已打開的 App 需重新打開。
- **存放位置：** 更改後，控制視窗只顯示新位置中的系統；原有系統不會刪除，改回原位置即可重新顯示。如需將原有系統一併移動，請先關閉 iOS，再執行 `ibolo64 folder C:\iOS move`。原有系統只能在同一磁碟內移動，不能移到其他磁碟。
- **清理快取：** 刪除 iOS 以往啟動時留下的暫存檔案，可使用控制視窗中的按鈕。App 和資料不受影響。清理前須將 iOS 關機。
- **控制視窗語言：** 支援簡體中文、繁體中文、英文、日文和韓文，預設跟隨 Windows，可透過右上角的地球按鈕更改。

### 共享資料夾

電腦和 iOS 共用一個資料夾。在 iOS 中，位於「檔案」App 的「我的 iPhone」→「Windows」；在 Windows 中，點擊控制視窗的「共享資料夾」即可打開。也可以使用[命令](#資料夾共享)。首次使用前，請先在 iOS 中打開一次「檔案」App。

### 命令列

命令列程式是安裝資料夾中的 `bin\ibolo64.exe`。在 PowerShell 中先執行下面這一行，即可直接使用 `ibolo64`，關閉終端機後失效：

```powershell
Set-Alias ibolo64 "$env:LOCALAPPDATA\Programs\iBolo64\bin\ibolo64.exe"
```

#### 啟動和操作

```powershell
ibolo64 start
ibolo64 install app.ipa
ibolo64 tap 0.5 0.83 type "hello" key return shot 截圖.png
ibolo64 stop
ibolo64 help                        # 全部命令
```

座標取值為 0 到 1，以左上角為原點。`type` 僅支援美式鍵盤上的字元，輸入中文請使用 `copy 文字 key cmd+v`。

#### App 和當機

```powershell
ibolo64 apps                        # 列出 App 及其識別碼
ibolo64 launch com.example.app      # 啟動 App
ibolo64 launch com.example.app --log  # 啟動並即時顯示 App 輸出
ibolo64 close com.example.app       # 關閉 App
ibolo64 crash                       # 本次啟動 iOS 以來的當機
```

#### 資料夾共享

```powershell
ibolo64 share open                  # 在檔案總管中開啟
ibolo64 share put 照片.jpg           # 加入檔案
ibolo64 share get 筆記.txt           # 匯出到目前的目錄
```

#### 更改設定

```powershell
ibolo64 camera on                   # 相機，關閉用 off
ibolo64 microphone on               # 麥克風
ibolo64 sound on                    # 聲音
ibolo64 memory 8                    # 記憶體上限（GB）
ibolo64 refresh 120                 # 更新頻率（Hz）
ibolo64 graphics off                # 顯示卡加速，on 為開啟
ibolo64 language zh-Hant            # iOS 語言
ibolo64 serial 新序號               # 序號
ibolo64 folder D:\iOS               # 系統存放位置
ibolo64 folder C:\iOS move          # 同時移動原有系統
ibolo64 clean                       # 清理快取
```

## 編譯和打包

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

需要 x64 的 Windows 10 或 11。指令碼會下載相依元件（約 530 MB，另有 Rust 和 Go 的模組），編譯、測試並打包，結果在 `_build\package`：

- `iBolo64-setup.exe`：安裝程式。更新前須將 iOS 關機，並關閉控制視窗；解除安裝時保留 iOS 系統和其中的資料。
- `iBolo64.zip`：免安裝版，解壓縮後打開 `iBolo64.exe`。

程式沒有程式碼簽章，Windows 可能提示「未知的發行者」。請將專案放在較短的路徑下，部分工具不支援超過 260 個字元的路徑。

各步驟也可以單獨執行：

| 指令碼 | 作用 |
|---|---|
| `scripts\fetch-deps.ps1` | 下載相依元件，包括 iOS 中的安裝元件 `idroid-installd` 和相機元件 `ISP.mediacapture` |
| `scripts/build-guest.sh` | 在裝有 Xcode 27.2 的 Mac 上，從原始碼編譯在 iOS 中執行的元件。GitHub 編譯時會執行；在 Windows 上則直接下載這些元件 |
| `scripts\build-graphics.ps1` | 編譯圖形程式庫 |
| `scripts\build-fwprep.ps1`、`scripts\build-register.ps1` | 編譯韌體解包工具和 App 登記元件 |
| `scripts\collect-licenses.ps1` | 收集第三方授權條款 |
| `scripts\package.ps1` | 編譯主程式、測試並打包 |

## 授權

以 [GPL-3.0-or-later](../LICENSE) 授權發布。第三方程式碼沿用各自的授權：

- [iDroid](https://github.com/tiann/iDroid)（有修改）：GPL-3.0-or-later
- [reims-vgpu](https://github.com/steelbrain/reims-vgpu)、[metal2vulkan](https://github.com/steelbrain/metal2vulkan)（有修改）：GPL-2.0-or-later 或 LGPL-3.0-or-later
- [dynarmic](https://github.com/azahar-emu/dynarmic)（有修改）：0BSD

其他元件、具體版本、原始碼位址和授權全文見 [THIRD_PARTY_LICENSES.txt](../third_party/licenses/THIRD_PARTY_LICENSES.txt)。

依據 GPL 第 7(e) 條，本專案的授權不授予 iBolo64 名稱和圖示的商標使用權。

本專案與 Apple、Microsoft 均無關聯，不包含 iOS 系統、韌體和 Apple 的閉源程式碼。
