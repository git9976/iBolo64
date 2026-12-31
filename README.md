<img src="docs/icon.png" width="128" alt="iBolo64">

# iBolo64

**English** | [日本語](docs/README.ja.md) | [한국어](docs/README.ko.md) | [简体中文](docs/README.zh-Hans.md) | [繁體中文](docs/README.zh-Hant.md)

iBolo64 is based on iDroid and runs iOS on x64 Windows PCs without a virtual machine.

- Each iOS process is a Windows process.
- A JIT translates arm64 instructions to x86-64, and ikernel answers system calls in place of XNU.
- Metal graphics are converted to Vulkan and drawn by the graphics card.

It currently reaches the Home Screen of iOS 27.2.1 and supports mouse and keyboard, network, sound, camera and microphone.

<p align="center">
  <img src="docs/images/window-en.png" width="560" alt="iBolo64 control window">
  <img src="docs/images/home.jpg" width="254" alt="iOS 27 Home Screen on Windows">
</p>

## Installation

### Requirements

- An x64 processor and 64-bit Windows. Tested only on Windows 11 so far.
- An NVIDIA graphics card with Vulkan 1.3. Others have not been tested.
- 16 GB of memory, and 32 GB of free space on an SSD formatted with NTFS.

### Steps

1. Download `iBolo64-setup.exe` from [Releases](https://github.com/git9976/iBolo64/releases/latest), or [build it yourself](#building-and-packaging), and run it. It installs for the current user, without administrator rights.
2. Open iBolo64 and drop the full IPSW of the [**firmware this app supports**](https://github.com/git9976/iBolo64/releases/latest) on the control window. You need to provide the IPSW yourself. Importing needs a network connection and at least 22 GB of free disk space, and takes about 5 minutes.
3. Click "Start" in the control window. iOS opens in a window of its own. The first start is slower: the Home Screen appears after about 5 minutes.
4. **Wait for compilation.** iOS and its apps are built for ARM and have to be translated into x86 instructions to run. When the Home Screen first appears, CPU usage may be high, the wallpaper may be black, apps may load slowly and the system may stutter. The translations are kept, so unless there are other compatibility issues, it usually becomes smooth after about **15 minutes** of use.

## Usage

### Installing apps

Drop a decrypted IPA on the control window, not on the iOS window, to install it without restarting iOS. If iOS is not running, the app is installed the next time iOS starts. An IPA that has not been decrypted cannot be installed.

### Mouse and keyboard

In the iOS window:

| Action | How |
|---|---|
| Tap, touch and hold, swipe | Click, hold or drag with the left button |
| Scroll a page | Turn the wheel |
| Pinch to zoom | Hold the left button and turn the wheel: up to zoom in, down to zoom out |
| Go to the Home Screen | Right-click, or press Esc |
| Show the open apps | Click the wheel, or press F8 |
| Lock or wake the screen | F9 |
| Volume buttons | PgUp, PgDn |
| Copy and paste | Ctrl+C, Ctrl+V; text can be copied between iOS and Windows |

### Settings

These settings can be changed in the control window or from the [command line](#command-line):

| Setting | Default | Takes effect |
|---|---|---|
| Camera | Off | At once |
| Microphone | Off | At once |
| Sound | On | At once |
| Memory limit (4 to 16 GB) | 6 GB | Next start |
| Refresh rate (60, 90 or 120 Hz) | 60 Hz | Next start |
| Language of iOS | — | Next start |
| Serial number | Built-in | Next start |
| Storage location of systems | `iBolo64\instances` in your user folder | At once |

- **Camera:** uses the PC's webcam, which runs only while an iOS app uses the camera. The flash is not supported. After turning the camera on for the first time, reopen apps that were already open.
- **Storage location:** after a change, the control window shows only the systems in the new location. Existing systems are not deleted; they appear again when you change back. To move them too, shut down iOS first, then run `ibolo64 folder C:\iOS move`. They can be moved only within the same drive, not to another one.
- **Clear cache:** deletes the temporary files left by earlier starts of iOS, with the button in the control window. Apps and data are kept. Shut down iOS first.
- **Language of the control window:** Simplified Chinese, Traditional Chinese, English, Japanese and Korean. It follows Windows by default; the globe button at the top right changes it.

### Shared folder

The PC and iOS share one folder. In iOS, it is in the Files app under On My iPhone → Windows. In Windows, click **Shared folder** in the control window to open it. You can also use [commands](#folder-sharing). Open the Files app in iOS once before the first use.

### Command line

The command-line program is `bin\ibolo64.exe` in the installation folder. In PowerShell, run the line below to use it as `ibolo64` until the terminal is closed:

```powershell
Set-Alias ibolo64 "$env:LOCALAPPDATA\Programs\iBolo64\bin\ibolo64.exe"
```

#### Starting and operating

```powershell
ibolo64 start
ibolo64 install app.ipa
ibolo64 tap 0.5 0.83 type "hello" key return shot picture.png
ibolo64 stop
ibolo64 help                        # all commands
```

Coordinates go from 0 to 1, starting at the upper left corner. `type` supports only the characters of a US keyboard; for other text use `copy TEXT key cmd+v`.

#### Folder sharing

```powershell
ibolo64 share open                  # opens it in File Explorer
ibolo64 share put photo.jpg         # adds a file
ibolo64 share get notes.txt         # copies a file to the current directory
```

#### Changing settings

```powershell
ibolo64 camera on                   # camera; off turns it off
ibolo64 microphone on               # microphone
ibolo64 sound on                    # sound
ibolo64 memory 8                    # memory limit in GB
ibolo64 refresh 120                 # refresh rate in Hz
ibolo64 language en                 # language of iOS
ibolo64 serial NUMBER               # serial number
ibolo64 folder D:\iOS               # storage location of systems
ibolo64 folder C:\iOS move          # move the existing systems too
ibolo64 clean                       # clear the cache
```

## macOS (experimental)

For comfortable use, macOS needs a PC with 24 GB of RAM or more.

iBolo64 can also start macOS 27.2.1, as iDroid does. It is slow and unfinished: the login window takes several minutes, and much of the system is untested.

1. Open the **macOS** tab of the control window and drop Apple's `UniversalMac_27.2.1_26B131_Restore.ipsw` on it. You need to provide the IPSW yourself (about 25.6 GB). Importing it needs 55 GB of free disk space.
2. Click "Start". The login is user `darwin`, password `darwin`. The first minutes may be slow. After entering the password, do not restart or shut down macOS for a few minutes, while it indexes and settles. macOS also says that `osascript` can run in the background: this is iBolo64's script, which shares the clipboard and fits the screen to the window. Leave it on.

| Setting on the macOS tab | Default | Takes effect |
|---|---|---|
| Screen size (1440 × 900 to 3840 × 2160): the most pixels macOS draws | 2560 × 1600 | Next start |
| Scaling, the size of things: automatic (as in Windows), or 100 % to 300 % | Automatic | At once |
| Refresh rate (60, 90 or 120 Hz) | 60 Hz | Next start |
| Mouse: the PC's mouse is the Mac's pointer, or a finger on its screen | Mouse | Next start |
| Keyboard layout | The one of Windows | Next start |
| System Integrity Protection | On | Next start |
| Enable Liquid Glass (may reduce graphics performance) | Off | Next start |

Ctrl is ⌘ Command, Alt is ⌥ Option, the right Ctrl is ⌃ Control.

Once logged in, the Mac's screen takes the shape of the window, also over the whole screen (16:9, 16:10 or another). The size of things also changes from the menu of the window's title bar, or with the two magnifiers of the bar at the top of the screen in full screen.

Turning System Integrity Protection off lets programs of the Mac change, and break, its system. The command line has the same settings: `ibolo64 resolution`, `ibolo64 scale auto|100|125|150|175|200|250|300` (at once, while the Mac runs), `ibolo64 keyboard`, `ibolo64 pointer mouse|touch`, `ibolo64 sip on|off`, `ibolo64 glass on|off`. `ibolo64 type` presses the keys of a U.S. keyboard.

## Building and packaging

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

This needs x64 Windows 10 or 11. The script downloads the dependencies (about 530 MB, plus Rust and Go modules), builds, tests and packages. The results are in `_build\package`:

- `iBolo64-setup.exe`: the installer. Shut down iOS and close the control window before updating. Uninstalling keeps the iOS systems and their data.
- `iBolo64.zip`: the portable version. Unpack it and open `iBolo64.exe`.

The programs are not code-signed, so Windows may warn about an unknown publisher. Keep the project in a short path, as some of the tools do not support paths longer than 260 characters.

The steps can also be run separately:

| Script | Purpose |
|---|---|
| `scripts\fetch-deps.ps1` | Downloads the dependencies, including the installation component `idroid-installd` and the camera component `ISP.mediacapture` for iOS |
| `scripts\build-graphics.ps1` | Builds the graphics libraries |
| `scripts\build-fwprep.ps1`, `scripts\build-register.ps1` | Build the firmware unpacking tool and the app registration component |
| `scripts\collect-licenses.ps1` | Collects the third-party licenses |
| `scripts\package.ps1` | Builds the main programs, tests and packages |

## License

Released under [GPL-3.0-or-later](LICENSE). Third-party code stays under its own licenses:

- [iDroid](https://github.com/tiann/iDroid) (modified): GPL-3.0-or-later
- [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (modified): GPL-2.0-or-later or LGPL-3.0-or-later
- [dynarmic](https://github.com/azahar-emu/dynarmic) (modified): 0BSD

The other components, exact versions, source addresses and license texts are in [THIRD_PARTY_LICENSES.txt](third_party/licenses/THIRD_PARTY_LICENSES.txt).

As section 7(e) of the GPL allows, the license grants no rights under trademark law to the iBolo64 name and icon.

This project is not affiliated with Apple or Microsoft. It contains no iOS system, no firmware and no closed-source code from Apple.
