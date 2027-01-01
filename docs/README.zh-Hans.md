<img src="icon.png" width="128" alt="iBolo64">

# iBolo64

[English](../README.md) | [日本語](README.ja.md) | [한국어](README.ko.md) | **简体中文** | [繁體中文](README.zh-Hant.md)

iBolo64 基于 iDroid 开发，可在 x64 Windows 电脑上运行 iOS，无需虚拟机。

- 每个 iOS 进程对应一个 Windows 进程。
- JIT 将 arm64 指令转译为 x86-64，ikernel 代替 XNU 应答系统调用。
- Metal 图形转换为 Vulkan，由显卡绘制。

目前可进入 iOS 27.2.1 的主屏幕，支持鼠标和键盘操作、网络、声音、相机和麦克风。

<p align="center">
  <img src="images/window-zh-CN.png" width="560" alt="iBolo64 控制窗口">
  <img src="images/home.jpg" width="254" alt="在 Windows 上运行的 iOS 27 主屏幕">
</p>

## 安装方法

### 电脑要求

- x64 处理器，64 位 Windows。目前仅在 Windows 11 上完成测试。
- 支持 Vulkan 1.3 的 NVIDIA 显卡。其他显卡未经测试。
- 16 GB 内存（推荐 32 GB），固态硬盘（NTFS 格式）有 32 GB 可用空间。

### 安装步骤

1. 从 [Releases](https://github.com/git9976/iBolo64/releases/latest) 下载 `iBolo64-setup.exe`，或[自行编译](#编译和打包)，然后运行。仅为当前用户安装，无需管理员权限。
2. 打开 iBolo64，将[**本程序支持的固件**](https://github.com/git9976/iBolo64/releases/latest)（完整 IPSW）拖放到控制窗口。IPSW 须自行准备。导入需要联网和至少 22 GB 可用磁盘空间，约需 5 分钟。
3. 在控制窗口中点击“启动系统”，iOS 会在单独的窗口中显示。首次启动较慢，约 5 分钟后进入主屏幕。
4. **等待编译**。iOS 及其应用采用 ARM 架构，需要转译为 x86 指令才能运行。因此首次进入主屏幕时，可能出现 CPU 占用高、壁纸变黑、应用加载缓慢和卡顿。转译结果会保留，如果没有其他兼容性问题，通常使用约 **15 分钟**后会变得流畅。

## 使用方法

### 安装应用

将已解密的 IPA 拖放到控制窗口（不是 iOS 窗口）即可安装，无需重启 iOS。iOS 未运行时，应用会在下次启动 iOS 时安装。未解密的 IPA 无法安装。

### 鼠标和键盘操作

以下操作在 iOS 窗口中使用：

| 操作 | 方法 |
|---|---|
| 点击、长按、滑动 | 单击、按住、拖动鼠标左键 |
| 滚动页面 | 滚动滚轮 |
| 两指缩放 | 按住左键并滚动滚轮，向上放大，向下缩小 |
| 返回主屏幕 | 单击右键，或按 Esc |
| 查看已打开的应用 | 单击滚轮，或按 F8 |
| 横屏、竖屏切换 | F7，或点击控制窗口的“旋转” |
| 锁定或点亮屏幕 | F9 |
| 音量键 | PgUp、PgDn |
| 复制、粘贴 | Ctrl+C、Ctrl+V，可与 Windows 互相复制文字 |

### 设置

以下设置均可在控制窗口中更改，也可通过[命令行](#命令行)更改：

| 设置 | 默认 | 生效时间 |
|---|---|---|
| 相机 | 关闭 | 立即 |
| 麦克风 | 关闭 | 立即 |
| 声音 | 开启 | 立即 |
| 内存上限（4 到 16 GB） | 6 GB | 下次启动 |
| 刷新率（60、90 或 120 Hz） | 60 Hz | 下次启动 |
| 显卡加速 | 开启 | 下次启动 |
| iOS 语言 | — | 下次启动 |
| 序列号 | 内置序列号 | 下次启动 |
| 系统存放位置 | 用户目录下的 `iBolo64\instances` | 立即 |

- **相机：** 使用电脑的摄像头，仅在 iOS 应用使用相机时启用，不支持闪光灯。首次开启后，已打开的应用需重新打开。
- **存放位置：** 更改后，控制窗口只显示新位置中的系统；原有系统不会删除，改回原位置即可重新显示。如需将原有系统一并移动，请先关闭 iOS，再运行 `ibolo64 folder C:\iOS move`。原有系统只能在同一磁盘内移动，不能移到其他磁盘。
- **清理缓存：** 删除 iOS 以往启动时留下的临时文件，可使用控制窗口中的按钮。应用和数据不受影响。清理前须将 iOS 关机。
- **控制窗口语言：** 支持简体中文、繁体中文、英语、日语和韩语，默认跟随 Windows，可通过右上角的地球按钮更改。

### 共享文件夹

电脑和 iOS 共用一个文件夹。在 iOS 中，位于“文件”应用的“我的 iPhone”→“Windows”；在 Windows 中，点击控制窗口的“共享文件夹”即可打开。也可以使用[命令](#文件夹共享)。首次使用前，请先在 iOS 中打开一次“文件”应用。

### 命令行

命令行程序是安装文件夹中的 `bin\ibolo64.exe`。在 PowerShell 中先运行下面这一行，即可直接使用 `ibolo64`，关闭终端后失效：

```powershell
Set-Alias ibolo64 "$env:LOCALAPPDATA\Programs\iBolo64\bin\ibolo64.exe"
```

#### 启动和操作

```powershell
ibolo64 start
ibolo64 install 应用.ipa
ibolo64 tap 0.5 0.83 type "hello" key return shot 截图.png
ibolo64 stop
ibolo64 help                        # 全部命令
```

坐标取值为 0 到 1，以左上角为原点。`type` 仅支持美式键盘上的字符，输入中文请使用 `copy 文字 key cmd+v`。

#### 应用和崩溃

```powershell
ibolo64 apps                        # 列出应用及其标识符
ibolo64 launch com.example.app      # 启动应用
ibolo64 launch com.example.app --log  # 启动并实时显示应用输出
ibolo64 close com.example.app       # 关闭应用
ibolo64 crash                       # 本次启动 iOS 以来的崩溃
```

#### 文件夹共享

```powershell
ibolo64 share open                  # 在资源管理器中打开
ibolo64 share put 照片.jpg           # 添加文件
ibolo64 share get 笔记.txt           # 导出到当前目录
```

#### 更改设置

```powershell
ibolo64 camera on                   # 相机，关闭用 off
ibolo64 microphone on               # 麦克风
ibolo64 sound on                    # 声音
ibolo64 memory 8                    # 内存上限（GB）
ibolo64 refresh 120                 # 刷新率（Hz）
ibolo64 graphics off                # 显卡加速，on 为开启
ibolo64 language zh-Hans            # iOS 语言
ibolo64 serial 新序列号             # 序列号
ibolo64 folder D:\iOS               # 系统存放位置
ibolo64 folder C:\iOS move          # 同时移动原有系统
ibolo64 clean                       # 清理缓存
```

## 编译和打包

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

需要 x64 的 Windows 10 或 11。脚本会下载依赖（约 530 MB，另有 Rust 和 Go 的模块），编译、测试并打包，结果在 `_build\package`：

- `iBolo64-setup.exe`：安装程序。更新前须将 iOS 关机，并关闭控制窗口；卸载时保留 iOS 系统和其中的数据。
- `iBolo64.zip`：免安装版，解压后打开 `iBolo64.exe`。

程序没有代码签名，Windows 可能提示“未知发布者”。请将项目放在较短的路径下，部分工具不支持超过 260 个字符的路径。

各步骤也可以单独运行：

| 脚本 | 作用 |
|---|---|
| `scripts\fetch-deps.ps1` | 下载依赖，包括 iOS 中的安装组件 `idroid-installd` 和相机组件 `ISP.mediacapture` |
| `scripts/build-guest.sh` | 在装有 Xcode 27.2 的 Mac 上，从源码编译在 iOS 中运行的组件。GitHub 编译时会运行；在 Windows 上则直接下载这些组件 |
| `scripts\build-graphics.ps1` | 编译图形库 |
| `scripts\build-fwprep.ps1`、`scripts\build-register.ps1` | 编译固件解包工具和应用登记组件 |
| `scripts\collect-licenses.ps1` | 收集第三方许可证 |
| `scripts\package.ps1` | 编译主程序、测试并打包 |

## 许可证

以 [GPL-3.0-or-later](../LICENSE) 许可发布。第三方代码沿用各自的许可证：

- [iDroid](https://github.com/tiann/iDroid)（有修改）：GPL-3.0-or-later
- [reims-vgpu](https://github.com/steelbrain/reims-vgpu)、[metal2vulkan](https://github.com/steelbrain/metal2vulkan)（有修改）：GPL-2.0-or-later 或 LGPL-3.0-or-later
- [dynarmic](https://github.com/azahar-emu/dynarmic)（有修改）：0BSD

其他组件、具体版本、源码地址和许可证全文见 [THIRD_PARTY_LICENSES.txt](../third_party/licenses/THIRD_PARTY_LICENSES.txt)。

依据 GPL 第 7(e) 条，本项目的许可证不授予 iBolo64 名称和图标的商标使用权。

本项目与 Apple、Microsoft 均无关联，不包含 iOS 系统、固件和 Apple 的闭源代码。
