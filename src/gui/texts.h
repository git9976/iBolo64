// SPDX-License-Identifier: GPL-3.0-or-later

// What the control window says, in each of its languages. {0} and {1} are filled in.
#pragma once
#include <atomic>
#include <initializer_list>
#include <iterator>
#include <string>

namespace idw::texts {

struct Language {
  const char* code;
  const wchar_t* name;
  const wchar_t* font;
};
inline constexpr Language kLanguages[] = {{"zh-Hans", L"简体中文", L"Microsoft YaHei UI"},
                                          {"zh-Hant", L"繁體中文", L"Microsoft JhengHei UI"},
                                          {"en", L"English", L"Segoe UI"},
                                          {"ja", L"日本語", L"Yu Gothic UI"},
                                          {"ko", L"한국어", L"Malgun Gothic"}};
inline constexpr int kHans = 0, kHant = 1, kEnglish = 2, kJapanese = 3, kKorean = 4;
inline std::atomic<int> g_language = kEnglish;  // of kLanguages

struct Text {
  // All of them, or it does not compile.
  consteval Text(const wchar_t* hans, const wchar_t* hant, const wchar_t* en, const wchar_t* ja, const wchar_t* ko) : in{hans, hant, en, ja, ko} {}
  const wchar_t* in[std::size(kLanguages)];
};
inline const wchar_t* say(const Text& text) { return text.in[g_language]; }
inline std::wstring fill(const Text& text, std::initializer_list<std::wstring> values) {
  std::wstring out;
  for (const wchar_t* c = say(text); *c; ++c) {
    const size_t which = *c == L'{' ? static_cast<size_t>(c[1] - L'0') : values.size();
    if (which < values.size() && c[2] == L'}') {
      out += values.begin()[which];
      c += 2;
    } else {
      out += *c;
    }
  }
  return out;
}

// ---- labels -------------------------------------------------------------------------------------

inline constexpr Text kTitle{L"iBolo64 控制", L"iBolo64 控制", L"iBolo64 Control", L"iBolo64 コントロール", L"iBolo64 제어"};
inline constexpr Text kInterfaceLanguage{L"界面语言", L"介面語言", L"Display language", L"表示言語", L"표시 언어"};
inline constexpr Text kLikeWindows{L"跟随 Windows", L"跟隨 Windows", L"Same as Windows", L"Windows に合わせる", L"Windows 설정 따르기"};
inline constexpr Text kSystems{L"系统", L"系統", L"Systems", L"システム", L"시스템"};
inline constexpr Text kNamedSystem{L"指定的系统", L"指定的系統", L"Specified system", L"指定されたシステム", L"지정한 시스템"};
inline constexpr Text kGetStarted{L"开始使用", L"開始使用", L"Get started", L"使い始める", L"시작하기"};
inline constexpr Text kAppsAndFiles{L"应用和文件", L"App 與檔案", L"Apps and files", L"アプリとファイル", L"앱 및 파일"};
inline constexpr Text kCameraAndSound{L"相机和声音", L"相機與聲音", L"Camera and sound", L"カメラとサウンド", L"카메라 및 소리"};
inline constexpr Text kSystemSettings{L"系统设置", L"系統設定", L"System settings", L"システム設定", L"시스템 설정"};
inline constexpr Text kProcesses{L"进程", L"處理程序", L"Processes", L"プロセス", L"프로세스"};
inline constexpr Text kOwnMemory{L"内存占用（不含共享）", L"記憶體用量（不含共用）", L"Memory (excl. shared)", L"メモリ（共有を除く）", L"메모리(공유 제외)"};
inline constexpr Text kUsedMemory{L"电脑内存占用", L"電腦記憶體使用量", L"PC memory in use", L"PC のメモリ使用量", L"PC 메모리 사용량"};
inline constexpr Text kDownload{L"下载 IPSW", L"下載 IPSW", L"Download IPSW", L"IPSW をダウンロード", L"IPSW 다운로드"};
inline constexpr Text kDownloadOpened{L"已在浏览器中打开 Apple 的下载链接，文件约 11.4 GB。下载完成后，请将文件拖放到此窗口。",
                                      L"已在瀏覽器中開啟 Apple 的下載連結，檔案約 11.4 GB。下載完成後，請將檔案拖放到此視窗。",
                                      L"Apple's download link was opened in the browser (about 11.4 GB). When it is done, drop the file on this window.",
                                      L"Apple のダウンロードリンクをブラウザーで開きました（約 11.4 GB）。完了後、ファイルをこのウィンドウにドロップしてください。",
                                      L"브라우저에서 Apple 다운로드 링크를 열었습니다(약 11.4GB). 완료되면 파일을 이 창에 끌어다 놓으십시오."};
inline constexpr Text kNoBrowser{L"无法打开浏览器。", L"無法開啟瀏覽器。", L"The browser could not be opened.", L"ブラウザーを開けませんでした。", L"브라우저를 열 수 없습니다."};
inline constexpr Text kAbout{L"关于", L"關於", L"About", L"バージョン情報", L"정보"};
inline constexpr Text kVersion{L"版本 {0}", L"版本 {0}", L"Version {0}", L"バージョン {0}", L"버전 {0}"};
inline constexpr Text kCheckUpdate{L"检查更新", L"檢查更新", L"Check for updates", L"更新を確認", L"업데이트 확인"};
inline constexpr Text kCheckingUpdate{L"正在检查…", L"正在檢查…", L"Checking…", L"確認しています…", L"확인하는 중…"};
inline constexpr Text kUpToDate{L"已是最新版本", L"已是最新版本", L"Up to date", L"最新バージョンです", L"최신 버전입니다"};
inline constexpr Text kNewVersion{L"发现新版本 {0}", L"發現新版本 {0}", L"Version {0} is available", L"新バージョン {0} があります", L"새 버전 {0}이(가) 있습니다"};
inline constexpr Text kCheckFailed{L"检查失败，请稍后重试", L"檢查失敗，請稍後重試", L"Check failed. Try again later.", L"確認できませんでした", L"확인하지 못했습니다"};
inline constexpr Text kGetUpdate{L"前往下载", L"前往下載", L"Download", L"ダウンロード", L"다운로드"};
inline constexpr Text kAskStar{L"好用的话，就去 GitHub 点个星支持本项目。", L"好用的話，就去 GitHub 點個星支持本專案。", L"Like it? Give the project a star on GitHub.",
                               L"気に入ったら、GitHub でスターをお願いします。", L"마음에 드시면 GitHub에서 스타를 눌러 주십시오."};
inline constexpr Text kCopyLink{L"复制链接", L"複製連結", L"Copy link", L"リンクをコピー", L"링크 복사"};
inline constexpr Text kImport{L"导入 IPSW", L"匯入 IPSW", L"Import IPSW", L"IPSW をインポート", L"IPSW 가져오기"};
inline constexpr Text kLocation{L"存放位置", L"存放位置", L"Storage location", L"保存場所", L"저장 위치"};
inline constexpr Text kStart{L"启动系统", L"啟動系統", L"Start", L"起動", L"시작"};
inline constexpr Text kRestart{L"重启", L"重新啟動", L"Restart", L"再起動", L"재시동"};
inline constexpr Text kShutDown{L"关机", L"關機", L"Shut down", L"システム終了", L"종료"};
inline constexpr Text kChooseIpa{L"选择要安装的 IPA", L"選擇要安裝的 IPA", L"Choose an IPA to install", L"インストールする IPA を選択", L"설치할 IPA 선택"};
inline constexpr Text kSharedFolder{L"共享文件夹", L"共享資料夾", L"Shared folder", L"共有フォルダー", L"공유 폴더"};
inline constexpr Text kScreenshot{L"截图", L"截圖", L"Screenshot", L"スクリーンショット", L"스크린샷"};
inline constexpr Text kMemory{L"内存上限", L"記憶體上限", L"Memory limit", L"メモリ上限", L"메모리 한도"};
inline constexpr Text kRefreshRate{L"刷新率", L"更新頻率", L"Refresh rate", L"リフレッシュレート", L"주사율"};
inline constexpr Text kLanguage{L"语言", L"語言", L"Language", L"言語", L"언어"};
inline constexpr Text kSerial{L"序列号", L"序號", L"Serial no.", L"シリアル番号", L"일련 번호"};
inline constexpr Text kClean{L"清理缓存", L"清理快取", L"Clear cache", L"キャッシュを消去", L"캐시 지우기"};
inline constexpr Text kCamera{L"相机", L"相機", L"Camera", L"カメラ", L"카메라"};
inline constexpr Text kMicrophone{L"麦克风", L"麥克風", L"Microphone", L"マイク", L"마이크"};
inline constexpr Text kSound{L"声音", L"聲音", L"Sound", L"サウンド", L"소리"};
inline constexpr Text kGraphics{L"显卡加速", L"顯示卡加速", L"Graphics acceleration", L"グラフィック高速化", L"그래픽 가속"};
inline constexpr Text kSwitchedOn{L"{0}：开", L"{0}：開", L"{0}: on", L"{0}：オン", L"{0}: 켬"};  // for screen readers
inline constexpr Text kSwitchedOff{L"{0}：关", L"{0}：關", L"{0}: off", L"{0}：オフ", L"{0}: 끔"};
inline constexpr Text kDropHere{L"将 IPA 拖放到此处安装，或点击选择", L"將 IPA 拖放到此處安裝，或點按選擇", L"Drop an IPA here to install it, or click to choose one",
                                L"IPA をここにドロップ、またはクリックして選択", L"IPA를 여기에 끌어다 놓거나 클릭하여 선택"};
inline constexpr Text kOtherFiles{L"其他文件将添加到共享文件夹", L"其他檔案將加入共享資料夾", L"Other files go to the shared folder", L"その他のファイルは共有フォルダーに追加されます",
                                  L"다른 파일은 공유 폴더에 추가됩니다"};
inline constexpr Text kInstallingNow{L"正在安装：{0}", L"正在安裝：{0}", L"Installing: {0}", L"インストール中：{0}", L"설치 중: {0}"};
inline constexpr Text kInstalledAtStart{L"启动时安装：{0}", L"啟動時安裝：{0}", L"Installs at the next start: {0}", L"起動時にインストール：{0}", L"시작할 때 설치: {0}"};
inline constexpr Text kAndOthers{L"{0} 等 {1} 个", L"{0} 等 {1} 個", L"{0} ({1} in total)", L"{0} など {1} 件", L"{0} 등 {1}개"};
inline constexpr Text kShowInFolder{L"在文件夹中显示", L"在資料夾中顯示", L"Show in folder", L"フォルダーに表示", L"폴더에서 보기"};
inline constexpr Text kShowInExplorer{L"在资源管理器中显示", L"在檔案總管中顯示", L"Show in File Explorer", L"エクスプローラーで表示", L"파일 탐색기에서 보기"};
inline constexpr Text kCancel{L"取消", L"取消", L"Cancel", L"キャンセル", L"취소"};
inline constexpr Text kSave{L"保存", L"儲存", L"Save", L"保存", L"저장"};

// ---- macOS ---------------------------------------------------------------------------------------

inline constexpr Text kTabIos{L"iOS", L"iOS", L"iOS", L"iOS", L"iOS"};
inline constexpr Text kTabMac{L"macOS", L"macOS", L"macOS", L"macOS", L"macOS"};
inline constexpr Text kFilesAndLogin{L"文件和登录", L"檔案與登入", L"Files and login", L"ファイルとログイン", L"파일 및 로그인"};
inline constexpr Text kScreenAndMouse{L"屏幕和鼠标", L"螢幕與滑鼠", L"Screen and mouse", L"画面とマウス", L"화면 및 마우스"};
inline constexpr Text kResolution{L"分辨率", L"解析度", L"Resolution", L"解像度", L"해상도"};
inline constexpr Text kMouse{L"鼠标", L"滑鼠", L"Mouse", L"マウス", L"마우스"};
inline constexpr Text kScaling{L"缩放", L"縮放", L"Scaling", L"表示倍率", L"배율"};
inline constexpr Text kAutomaticScale{L"自动", L"自動", L"Automatic", L"自動", L"자동"};
inline constexpr Text kAtOnce{L"立即生效。", L"立即生效。", L"It applies at once.", L"すぐに有効になります。", L"바로 적용됩니다."};
inline constexpr Text kScalingSet{L"缩放已设为 {0}。{1}", L"縮放已設為 {0}。{1}", L"Scaling is now {0}. {1}", L"表示倍率を {0} にしました。{1}", L"배율을 {0}(으)로 설정했습니다. {1}"};
inline constexpr Text kKeyboard{L"键盘", L"鍵盤", L"Keyboard", L"キーボード", L"키보드"};
inline constexpr Text kAsInWindows{L"与 Windows 相同", L"與 Windows 相同", L"Same as Windows", L"Windows と同じ", L"Windows와 동일"};
inline constexpr Text kKeyboardSet{L"键盘已设为 {0}。{1}", L"鍵盤已設為 {0}。{1}", L"The keyboard is now {0}. {1}", L"キーボードを {0} にしました。{1}", L"키보드를 {0}(으)로 설정했습니다. {1}"};
inline constexpr Text kAsMouse{L"传统鼠标", L"傳統滑鼠", L"Classic mouse", L"通常のマウス", L"일반 마우스"};
inline constexpr Text kAsTouch{L"触摸屏", L"觸控螢幕", L"Touch screen", L"タッチ画面", L"터치 화면"};
inline constexpr Text kAsOnMac{L"{0}（默认）", L"{0}（預設）", L"{0} (default)", L"{0}（既定）", L"{0}(기본값)"};
inline constexpr Text kSipOn{L"已启用", L"已啟用", L"Enabled", L"有効", L"켜짐"};
inline constexpr Text kSipOff{L"⚠ 已停用", L"⚠ 已停用", L"⚠ Disabled", L"⚠ 無効", L"⚠ 꺼짐"};
inline constexpr Text kSipQuestion{L"要完全停用 SIP 吗？", L"要完全停用 SIP 嗎？", L"Disable SIP completely?", L"SIP を完全に無効にしますか？", L"SIP를 완전히 끄시겠습니까?"};
inline constexpr Text kSipDisable{L"停用 SIP", L"停用 SIP", L"Disable SIP", L"SIP を無効にする", L"SIP 끄기"};
inline constexpr Text kSipWarning{
    L"系统完整性保护 (SIP) 防止 macOS 自身的文件被更改。停用后，这台 Mac 上的任何程序（包括恶意程序）都能更改或删除系统，系统卷也可写入。\n\n• 某些更改可能使 macOS 无法启动，只能重新安装。\n• 重新启用 SIP 不会撤销已做的更改。\n• 仅在清楚自己为何需要时使用。",
    L"系統完整性保護 (SIP) 防止 macOS 自身的檔案被更改。停用後，這台 Mac 上的任何程式（包括惡意程式）都能更改或刪除系統，系統卷宗也可寫入。\n\n• 某些更改可能使 macOS 無法啟動，只能重新安裝。\n• 重新啟用 SIP 不會復原已做的更改。\n• 僅在清楚自己為何需要時使用。",
    L"System Integrity Protection keeps macOS's own files from being changed. With it off, every program of this Mac, harmful ones too, can change or delete the system, and the system volume can be written.\n\n• A change can keep macOS from starting. Then only installing it again helps.\n• Turning SIP on again does not undo changes already made.\n• Turn it off only if you know why you need that.",
    L"システム整合性保護 (SIP) は macOS 自体のファイルを変更から守ります。無効にすると、この Mac のすべてのプログラム（悪意のあるものも含む）がシステムを変更・削除でき、システムボリュームも書き込み可能になります。\n\n• 変更によって macOS が起動しなくなることがあります。その場合は再インストールが必要です。\n• SIP を再び有効にしても、行われた変更は元に戻りません。\n• 必要な理由が分かっている場合にのみ無効にしてください。",
    L"시스템 무결성 보호(SIP)는 macOS 자체 파일이 변경되지 않도록 지킵니다. 끄면 이 Mac의 모든 프로그램(악성 프로그램 포함)이 시스템을 변경하거나 삭제할 수 있고, 시스템 볼륨에도 쓸 수 있습니다.\n\n• 변경에 따라 macOS가 시작되지 않을 수 있으며, 이 경우 다시 설치해야 합니다.\n• SIP를 다시 켜도 이미 이루어진 변경은 되돌려지지 않습니다.\n• 필요한 이유를 알 때만 끄십시오."};
inline constexpr Text kSipSet{L"SIP：{0}。{1}", L"SIP：{0}。{1}", L"SIP: {0}. {1}", L"SIP：{0}。{1}", L"SIP: {0}. {1}"};
inline constexpr Text kMacMemoryTitle{L"macOS 需要较大内存", L"macOS 需要較大記憶體", L"macOS needs a lot of memory", L"macOS には多くのメモリが必要です", L"macOS는 메모리가 많이 필요합니다"};
inline constexpr Text kMacMemory{
    L"要流畅使用 macOS，电脑需要至少 24 GB 内存。本机内存：{0} GB。",
    L"要順暢使用 macOS，電腦需要至少 24 GB 記憶體。本機記憶體：{0} GB。",
    L"For comfortable use, macOS needs a PC with 24 GB of RAM or more. This PC has {0} GB.",
    L"macOS を快適に使うには、24 GB 以上のメモリを搭載した PC が必要です。この PC は {0} GB です。",
    L"macOS를 편하게 사용하려면 RAM이 24GB 이상인 PC가 필요합니다. 이 PC는 {0}GB입니다."};
inline constexpr Text kGlass{L"启用 Liquid Glass", L"啟用 Liquid Glass", L"Enable Liquid Glass", L"Liquid Glass を有効にする", L"Liquid Glass 켜기"};
inline constexpr Text kGlassOn{L"开", L"開", L"On", L"オン", L"켜짐"};
inline constexpr Text kGlassOff{L"关（建议）", L"關（建議）", L"Off (recommended)", L"オフ（推奨）", L"꺼짐(권장)"};
inline constexpr Text kGlassQuestion{L"要启用 Liquid Glass 吗？", L"要啟用 Liquid Glass 嗎？", L"Enable Liquid Glass?", L"Liquid Glass を有効にしますか？", L"Liquid Glass를 켜시겠습니까?"};
inline constexpr Text kGlassEnable{L"启用", L"啟用", L"Enable", L"有効にする", L"켜기"};
inline constexpr Text kGlassWarning{
    L"Liquid Glass 可能降低图形性能：菜单栏、程序坞和窗口后面的模糊效果会给显卡增加负担。建议保持关闭。",
    L"Liquid Glass 可能降低圖形效能：選單列、Dock 和視窗後方的模糊效果會增加顯示卡負擔。建議保持關閉。",
    L"Liquid Glass may reduce graphics performance: the blurs behind the menu bar, the Dock and windows are extra work for the graphics card. It is best left off.",
    L"Liquid Glass はグラフィックス性能を下げることがあります。メニューバー、Dock、ウインドウの背後のぼかしがグラフィックカードの負担になります。オフのままにすることをおすすめします。",
    L"Liquid Glass는 그래픽 성능을 떨어뜨릴 수 있습니다. 메뉴 막대, Dock, 윈도우 뒤의 흐림 효과가 그래픽 카드에 부담을 줍니다. 꺼 두는 것이 좋습니다."};
inline constexpr Text kGlassSet{L"Liquid Glass：{0}。{1}", L"Liquid Glass：{0}。{1}", L"Liquid Glass: {0}. {1}", L"Liquid Glass：{0}。{1}", L"Liquid Glass: {0}. {1}"};
inline constexpr Text kFullScreen{L"全屏", L"全螢幕", L"Full screen", L"全画面", L"전체 화면"};
inline constexpr Text kOn{L"开", L"開", L"On", L"オン", L"켜짐"};
inline constexpr Text kOff{L"关", L"關", L"Off", L"オフ", L"꺼짐"};
inline constexpr Text kFullScreenSet{L"全屏：{0}。F11 可随时切换。{1}", L"全螢幕：{0}。F11 可隨時切換。{1}", L"Full screen: {0}. F11 switches it at any time. {1}", L"全画面：{0}。F11 でいつでも切り替えられます。{1}", L"전체 화면: {0}. F11 키로 언제든 전환합니다. {1}"};
inline constexpr Text kResolutionSet{L"分辨率已设为 {0}。{1}", L"解析度已設為 {0}。{1}", L"The resolution is now {0}. {1}", L"解像度を {0} にしました。{1}", L"해상도를 {0}(으)로 설정했습니다. {1}"};
inline constexpr Text kMouseSet{L"鼠标模式：{0}。{1}", L"滑鼠模式：{0}。{1}", L"The PC mouse now works as: {0}. {1}", L"マウスの動作：{0}。{1}", L"마우스 모드: {0}. {1}"};
inline constexpr Text kMacDrop{L"将文件拖放到此处，复制到“下载”", L"將檔案拖放到此處，拷貝到「下載項目」", L"Drop files here: they go to Downloads", L"ファイルをドロップすると「ダウンロード」に入ります", L"파일을 끌어다 놓으면 다운로드로 복사됩니다"};
inline constexpr Text kMacLogin{L"用户 darwin，密码 darwin", L"使用者 darwin，密碼 darwin", L"Login: user darwin, password darwin", L"ログイン：ユーザー darwin、パスワード darwin", L"로그인: 사용자 darwin, 암호 darwin"};
inline constexpr Text kDownloads{L"“下载”文件夹", L"「下載項目」資料夾", L"Downloads folder", L"ダウンロードフォルダー", L"다운로드 폴더"};
inline constexpr Text kMacKeys{L"Ctrl = ⌘ Command，Alt = ⌥ Option，右 Ctrl = ⌃ Control", L"Ctrl = ⌘ Command，Alt = ⌥ Option，右 Ctrl = ⌃ Control", L"Ctrl = ⌘ Command, Alt = ⌥ Option, right Ctrl = ⌃ Control", L"Ctrl = ⌘ Command、Alt = ⌥ Option、右 Ctrl = ⌃ Control", L"Ctrl = ⌘ Command, Alt = ⌥ Option, 오른쪽 Ctrl = ⌃ Control"};
inline constexpr Text kNoMacYet{L"尚无 macOS，请先导入 UniversalMac IPSW", L"尚無 macOS，請先匯入 UniversalMac IPSW", L"No macOS yet. Import a UniversalMac IPSW.", L"macOS がありません。UniversalMac IPSW をインポートしてください", L"macOS가 없습니다. UniversalMac IPSW를 가져오십시오"};
inline constexpr Text kDownloadOpenedMac{L"已在浏览器中打开 Apple 的下载链接（约 25.6 GB）。下载完成后，请将文件拖放到此窗口。", L"已在瀏覽器中開啟 Apple 的下載連結（約 25.6 GB）。下載完成後，請將檔案拖放到此視窗。", L"Apple's download link was opened in the browser (about 25.6 GB). When it is done, drop the file on this window.", L"Apple のダウンロードリンクを開きました（約 25.6 GB）。完了後、このウィンドウにドロップしてください。", L"브라우저에서 Apple 다운로드 링크를 열었습니다(약 25.6GB). 완료되면 파일을 이 창에 끌어다 놓으십시오."};
// Shown before the first start of a Mac.
inline constexpr Text kMacFirstStart{L"首次启动 macOS", L"首次啟動 macOS", L"First start of macOS", L"macOS の初回起動", L"macOS 첫 시작"};
inline constexpr Text kMacFirstStartMore{
    L"刚开始的几分钟可能较慢，之后系统会更稳定。输入密码后，请在几分钟内不要重新启动或关闭 macOS，让它完成索引和准备工作。\n\nmacOS 会通知“osascript”可以在后台运行。这是 iBolo64 的脚本，用于共享剪贴板并让屏幕适应窗口，请保持启用。",
    L"剛開始的幾分鐘可能較慢，之後系統會更穩定。輸入密碼後，請在幾分鐘內不要重新啟動或關閉 macOS，讓它完成索引和準備工作。\n\nmacOS 會通知「osascript」可以在背景執行。這是 iBolo64 的指令碼，用於共享剪貼板並讓螢幕配合視窗大小，請保持啟用。",
    L"The first minutes may be slow; the system then becomes more stable. After you enter the password, do not restart or shut down macOS for a few minutes, while it indexes and settles.\n\nmacOS will say that \"osascript\" can run in the background. This is iBolo64's script, which shares the clipboard and fits the screen to the window: leave it on.",
    L"最初の数分は動作が遅いことがありますが、その後は安定します。パスワードを入力した後、インデックス作成などが終わるまで数分間は macOS を再起動したり終了したりしないでください。\n\nmacOS に「osascript」がバックグラウンドで実行できると表示されます。これはクリップボードを共有し、画面をウインドウに合わせる iBolo64 のスクリプトです。オンのままにしてください。",
    L"처음 몇 분은 느릴 수 있으며 이후에는 더 안정적으로 동작합니다. 암호를 입력한 뒤 몇 분 동안은 인덱싱 등이 끝나도록 macOS를 다시 시작하거나 종료하지 마십시오.\n\nmacOS에서 \"osascript\"가 백그라운드에서 실행될 수 있다고 알립니다. 클립보드를 공유하고 화면을 창에 맞추는 iBolo64의 스크립트이므로 켜 두십시오."};
inline constexpr Text kMacStarted{L"macOS 正在启动，登录窗口需要几分钟。", L"macOS 正在啟動，登入視窗需要幾分鐘。", L"macOS is starting. The login window takes a few minutes.", L"macOS を起動しています。ログイン画面まで数分かかります。", L"macOS를 시작하는 중입니다. 로그인 화면까지 몇 분 걸립니다."};
inline constexpr Text kMacImported{L"已导入 {0}。用户和密码均为 darwin。", L"已匯入 {0}。使用者與密碼皆為 darwin。", L"{0} has been imported. User and password: darwin.", L"{0} をインポートしました。ユーザーとパスワードは darwin です。", L"{0}을(를) 가져왔습니다. 사용자와 암호는 darwin입니다."};
inline constexpr Text kCopiedToDownloads{L"已将 {0} 项复制到“下载”。", L"已將 {0} 個項目拷貝到「下載項目」。", L"{0} item(s) copied to Downloads.", L"{0} 項目を「ダウンロード」にコピーしました。", L"{0}개 항목을 다운로드에 복사했습니다."};
inline constexpr Text kMacFirmware{L"macOS 固件", L"macOS 韌體", L"macOS firmware", L"macOS ファームウェア", L"macOS 펌웨어"};
inline constexpr Text kChooseMacFirmware{L"选择 UniversalMac 27.2.1 固件（IPSW）", L"選擇 UniversalMac 27.2.1 韌體（IPSW）", L"Choose the macOS 27.2.1 firmware (UniversalMac IPSW)", L"UniversalMac 27.2.1 ファームウェア（IPSW）を選択", L"UniversalMac 27.2.1 펌웨어(IPSW) 선택"};

// ---- how a system is ------------------------------------------------------------------------------

inline constexpr Text kReading{L"正在读取…", L"正在讀取…", L"Reading…", L"読み込み中…", L"읽는 중…"};
inline constexpr Text kNotFound{L"未找到该系统", L"找不到該系統", L"System not found", L"システムが見つかりません", L"시스템을 찾을 수 없음"};
inline constexpr Text kNoSystem{L"尚无系统，请先导入 IPSW", L"尚無系統，請先匯入 IPSW", L"No system yet. Import an IPSW first.", L"システムがありません。IPSW をインポートしてください", L"시스템이 없습니다. 먼저 IPSW를 가져오십시오"};
inline constexpr Text kBusy{L"正在运行，另一个命令正在执行", L"正在執行，另一個命令尚未完成", L"Running. Another command is in progress.", L"実行中（別のコマンドを処理しています）", L"실행 중(다른 명령 처리 중)"};
inline constexpr Text kNotRunning{L"未运行", L"未執行", L"Not running", L"停止中", L"실행되지 않음"};
inline constexpr Text kComingUp{L"正在启动，请等待主屏幕出现", L"正在啟動，請等待主畫面出現", L"Starting. Wait for the Home Screen.", L"起動中です。ホーム画面が表示されるまでお待ちください", L"시작 중입니다. 홈 화면이 나타날 때까지 기다리십시오"};
inline constexpr Text kRunning{L"正在运行", L"正在執行", L"Running", L"実行中", L"실행 중"};
inline constexpr Text kImporting{L"正在导入", L"正在匯入", L"Importing", L"インポート中", L"가져오는 중"};
inline constexpr Text kIncomplete{L"不完整", L"不完整", L"Incomplete", L"不完全", L"불완전함"};

// ---- what is being done, and how it went ------------------------------------------------------------

inline constexpr Text kStarting{L"正在启动…", L"正在啟動…", L"Starting…", L"起動しています…", L"시작하는 중…"};
inline constexpr Text kShuttingDown{L"正在关机…", L"正在關機…", L"Shutting down…", L"終了しています…", L"종료하는 중…"};
inline constexpr Text kRestarting{L"正在重启…", L"正在重新啟動…", L"Restarting…", L"再起動しています…", L"재시동하는 중…"};
inline constexpr Text kShooting{L"正在截图…", L"正在截圖…", L"Taking a screenshot…", L"スクリーンショットを撮影しています…", L"스크린샷을 찍는 중…"};
inline constexpr Text kInstalling{L"正在安装应用…", L"正在安裝 App…", L"Installing…", L"アプリをインストールしています…", L"앱을 설치하는 중…"};
inline constexpr Text kHandling{L"正在处理文件：{0} 个…", L"正在處理檔案：{0} 個…", L"Processing files: {0}…", L"ファイルを処理しています（{0} 件）…", L"파일을 처리하는 중({0}개)…"};
inline constexpr Text kMoving{L"正在移动系统…", L"正在移動系統…", L"Moving the systems…", L"システムを移動しています…", L"시스템을 이동하는 중…"};
inline constexpr Text kChangingLocation{L"正在更改位置…", L"正在更改位置…", L"Changing the location…", L"保存場所を変更しています…", L"위치를 변경하는 중…"};
inline constexpr Text kDeleteSystem{L"删除系统…", L"刪除系統…", L"Delete system…", L"システムを削除…", L"시스템 삭제…"};
inline constexpr Text kAskDelete{L"是否删除“{0}”？", L"是否刪除「{0}」？", L"Delete “{0}”?", L"「{0}」を削除しますか？", L"“{0}”을(를) 삭제하시겠습니까?"};
inline constexpr Text kAskDeleteMore{L"其中的应用和数据将一并删除，且无法恢复。", L"其中的 App 和資料將一併刪除，且無法復原。",
                                     L"Its apps and data will be deleted, too. This cannot be undone.", L"アプリとデータも削除され、元に戻せません。",
                                     L"앱과 데이터도 함께 삭제되며 복구할 수 없습니다."};
inline constexpr Text kDelete{L"删除", L"刪除", L"Delete", L"削除", L"삭제"};
inline constexpr Text kDeleting{L"正在删除系统…", L"正在刪除系統…", L"Deleting the system…", L"システムを削除しています…", L"시스템을 삭제하는 중…"};
inline constexpr Text kBeingDeleted{L"正在删除", L"正在刪除", L"Deleting", L"削除中", L"삭제하는 중"};
inline constexpr Text kDeleted{L"已删除 {0}。", L"已刪除 {0}。", L"{0} has been deleted.", L"{0} を削除しました。", L"{0}을(를) 삭제했습니다."};
inline constexpr Text kCleaning{L"正在清理缓存…", L"正在清理快取…", L"Clearing the cache…", L"キャッシュを消去しています…", L"캐시를 지우는 중…"};
inline constexpr Text kCameraGoesOn{L"正在开启相机…", L"正在開啟相機…", L"Turning the camera on…", L"カメラをオンにしています…", L"카메라를 켜는 중…"};
inline constexpr Text kCameraGoesOff{L"正在关闭相机…", L"正在關閉相機…", L"Turning the camera off…", L"カメラをオフにしています…", L"카메라를 끄는 중…"};

inline constexpr Text kStarted{L"iOS 已启动，请等待主屏幕出现。首次运行、首次打开应用、更新软件时，CPU 占用高并会卡顿，通常需要几分钟才会流畅。",
                               L"iOS 已啟動，請等待主畫面出現。首次執行、首次打開 App、更新軟體時，CPU 使用率高並會卡頓，通常需要幾分鐘才會流暢。",
                               L"iOS has started. Wait for the Home Screen. First runs, new apps and updates cause high CPU use and stutter. It usually gets smooth in a few minutes.",
                               L"iOS を起動しました。ホーム画面の表示をお待ちください。初回の起動時、アプリを初めて開くとき、更新後は CPU 使用率が高くなり、カクつきます。通常、数分で滑らかになります。",
                               L"iOS를 시작했습니다. 홈 화면을 기다리십시오. 첫 실행, 앱을 처음 열 때, 업데이트 후에는 CPU 사용량이 높고 버벅거리며, 보통 몇 분 후 부드러워집니다."};
inline constexpr Text kStartedFirst{L"首次启动约需 5 分钟才能进入桌面，进入桌面后通常使用 15 分钟才会变得流畅。",
                                    L"首次啟動約需 5 分鐘才能進入桌面，進入桌面後通常使用 15 分鐘才會變得流暢。",
                                    L"The first start takes about 5 minutes. After that, it usually takes 15 minutes of use to become smooth.",
                                    L"初回の起動には約 5 分かかります。その後、通常 15 分ほど使用すると滑らかになります。",
                                    L"첫 시작에는 약 5분이 걸리며, 그 후 보통 15분 정도 사용하면 부드러워집니다."};
inline constexpr Text kIsOff{L"iOS 已关机。", L"iOS 已關機。", L"iOS has shut down.", L"iOS を終了しました。", L"iOS를 종료했습니다."};
inline constexpr Text kQueued{L"已加入安装队列，启动 iOS 后自动安装。", L"已加入安裝佇列，啟動 iOS 後自動安裝。", L"Queued. It will be installed when iOS starts.",
                              L"インストール待ちに追加しました。iOS の起動時に自動でインストールされます。", L"설치 대기열에 추가했습니다. iOS를 시작하면 자동으로 설치됩니다."};
inline constexpr Text kInstalled{L"已安装 {0} 个应用，可在主屏幕上打开。", L"已安裝 {0} 個 App，可在主畫面上打開。", L"Apps installed: {0}. Open them from the Home Screen.",
                                 L"アプリを {0} 個インストールしました。ホーム画面から開けます。", L"앱 {0}개를 설치했습니다. 홈 화면에서 열 수 있습니다."};
inline constexpr Text kShared{L"已添加到共享文件夹：{0} 项。", L"已加入共享資料夾：{0} 項。", L"Items added to the shared folder: {0}.", L"共有フォルダーに {0} 項目を追加しました。", L"공유 폴더에 {0}개 항목을 추가했습니다."};
inline constexpr Text kCleaned{L"缓存已清理，释放 {0} 空间。", L"快取已清理，釋放 {0} 空間。", L"Cache cleared. {0} freed.", L"キャッシュを消去しました。{0} の空き容量が増えました。", L"캐시를 지웠습니다. {0}의 공간을 확보했습니다."};
inline constexpr Text kShotSaved{L"截图已保存。", L"截圖已儲存。", L"Screenshot saved.", L"スクリーンショットを保存しました。", L"스크린샷을 저장했습니다."};
inline constexpr Text kLocationChanged{L"iOS 系统存放位置已更改为 {0}", L"iOS 系統存放位置已更改為 {0}", L"iOS systems are now stored in {0}", L"iOS システムの保存場所を {0} に変更しました", L"iOS 시스템 저장 위치를 {0}(으)로 변경했습니다"};
inline constexpr Text kAfterRestart{L"重启 iOS 后生效。", L"重新啟動 iOS 後生效。", L"Restart iOS to apply it.", L"iOS の再起動後に有効になります。", L"iOS를 재시동하면 적용됩니다."};
inline constexpr Text kAtNextStart{L"下次启动时生效。", L"下次啟動時生效。", L"It applies from the next start.", L"次回の起動時に有効になります。", L"다음에 시작할 때 적용됩니다."};
inline constexpr Text kMemorySet{L"内存上限已更改为 {0}，{1}", L"記憶體上限已更改為 {0}，{1}", L"Memory limit changed to {0}. {1}", L"メモリ上限を {0} に変更しました。{1}", L"메모리 한도를 {0}(으)로 변경했습니다. {1}"};
inline constexpr Text kRefreshSet{L"刷新率已更改为 {0}，{1}", L"更新頻率已更改為 {0}，{1}", L"Refresh rate changed to {0}. {1}", L"リフレッシュレートを {0} に変更しました。{1}", L"주사율을 {0}(으)로 변경했습니다. {1}"};
inline constexpr Text kGraphicsOn{L"显卡加速已开启，{0}", L"顯示卡加速已開啟，{0}", L"Graphics acceleration is on. {0}", L"グラフィック高速化をオンにしました。{0}", L"그래픽 가속을 켰습니다. {0}"};
inline constexpr Text kGraphicsOff{L"显卡加速已关闭，画面会变慢，{0}", L"顯示卡加速已關閉，畫面會變慢，{0}", L"Graphics acceleration is off. iOS will be slower. {0}",
                                  L"グラフィック高速化をオフにしました。動作は遅くなります。{0}", L"그래픽 가속을 껐습니다. 속도가 느려집니다. {0}"};
inline constexpr Text kLanguageSet{L"iOS 语言已更改为{0}，{1}", L"iOS 語言已更改為{0}，{1}", L"iOS language changed to {0}. {1}", L"iOS の言語を{0}に変更しました。{1}", L"iOS 언어를 {0}(으)로 변경했습니다. {1}"};
inline constexpr Text kSerialSet{L"序列号已更改为 {0}，{1}", L"序號已更改為 {0}，{1}", L"Serial number changed to {0}. {1}", L"シリアル番号を {0} に変更しました。{1}", L"일련 번호를 {0}(으)로 변경했습니다. {1}"};
inline constexpr Text kCameraOn{L"{0} 的相机已开启，仅在使用时启用摄像头。", L"{0} 的相機已開啟，僅在使用時啟用攝影機。", L"The camera of {0} is on. The webcam runs only while an app uses it.",
                                L"{0} のカメラをオンにしました。Web カメラは使用中のみ動作します。", L"{0}의 카메라를 켰습니다. 웹캠은 사용 중에만 작동합니다."};
inline constexpr Text kCameraOff{L"{0} 的相机已关闭，iOS 不再接收摄像头画面。", L"{0} 的相機已關閉，iOS 不再接收攝影機畫面。", L"The camera of {0} is off. iOS no longer receives the webcam's picture.",
                                 L"{0} のカメラをオフにしました。iOS は Web カメラの映像を受信しなくなります。", L"{0}의 카메라를 껐습니다. iOS는 더 이상 웹캠 영상을 받지 않습니다."};
inline constexpr Text kMicrophoneOn{L"{0} 的麦克风已开启，仅在录音时使用。", L"{0} 的麥克風已開啟，僅在錄音時使用。", L"The microphone of {0} is on. It is used only while an app records.",
                                    L"{0} のマイクをオンにしました。録音中のみ使用されます。", L"{0}의 마이크를 켰습니다. 녹음 중에만 사용됩니다."};
inline constexpr Text kMicrophoneOff{L"{0} 的麦克风已关闭，录音内容将为静音。", L"{0} 的麥克風已關閉，錄音內容將為靜音。", L"The microphone of {0} is off. Recordings will be silent.",
                                     L"{0} のマイクをオフにしました。録音は無音になります。", L"{0}의 마이크를 껐습니다. 녹음하면 무음으로 저장됩니다."};
inline constexpr Text kSoundOn{L"{0} 的声音已开启。", L"{0} 的聲音已開啟。", L"The sound of {0} is on.", L"{0} のサウンドをオンにしました。", L"{0}의 소리를 켰습니다."};
inline constexpr Text kSoundOff{L"{0} 的声音已关闭，iOS 中的播放不受影响。", L"{0} 的聲音已關閉，iOS 中的播放不受影響。", L"The sound of {0} is off. Playback in iOS continues.",
                                L"{0} のサウンドをオフにしました。iOS での再生は続きます。", L"{0}의 소리를 껐습니다. iOS의 재생은 계속됩니다."};

// ---- importing ------------------------------------------------------------------------------------

inline constexpr Text kChecking{L"正在检查 {0}", L"正在檢查 {0}", L"Checking {0}", L"{0} を確認中", L"{0} 확인 중"};
inline constexpr Text kStepSystem{L"安装实例", L"安裝實例", L"Installing the instance", L"インスタンスをインストール中", L"인스턴스 설치 중"};
inline constexpr Text kStepCryptex{L"安装系统库", L"安裝系統程式庫", L"Installing libraries", L"ライブラリをインストール中", L"라이브러리 설치 중"};
inline constexpr Text kStepCache{L"处理系统库", L"處理系統程式庫", L"Processing libraries", L"ライブラリを処理中", L"라이브러리 처리 중"};
inline constexpr Text kStepRegistry{L"准备设备信息", L"準備裝置資訊", L"Preparing device info", L"デバイス情報を準備中", L"기기 정보 준비 중"};
inline constexpr Text kStepData{L"准备数据", L"準備資料", L"Preparing data", L"データを準備中", L"데이터 준비 중"};
inline constexpr Text kStepGraphics{L"添加图形驱动", L"加入圖形驅動程式", L"Adding graphics driver", L"描画ドライバーを追加中", L"그래픽 추가 중"};
inline constexpr Text kStepDisk{L"创建数据盘", L"建立資料磁碟", L"Creating the disk", L"データディスクを作成中", L"데이터 디스크 생성 중"};
inline constexpr Text kImportTime{L"正在导入固件，约需 5 分钟。", L"正在匯入韌體，約需 5 分鐘。", L"Importing the firmware. This takes about 5 minutes.", L"ファームウェアをインポートしています。約 5 分かかります。", L"펌웨어를 가져오는 중입니다. 약 5분이 걸립니다."};
inline constexpr Text kImported{L"已导入 {0}。", L"已匯入 {0}。", L"{0} has been imported.", L"{0} をインポートしました。", L"{0}을(를) 가져왔습니다."};
inline constexpr Text kImportedPlain{L"已导入 {0}，但未找到图形驱动，画面可能缓慢或显示不完整。", L"已匯入 {0}，但找不到圖形驅動程式，畫面可能緩慢或顯示不完整。",
                                     L"{0} has been imported without its graphics driver. The picture may be slow or incomplete.",
                                     L"{0} をインポートしましたが、描画ドライバーが見つかりません。表示が遅い、または不完全な場合があります。",
                                     L"{0}을(를) 가져왔지만 그래픽 드라이버를 찾지 못했습니다. 화면이 느리거나 불완전할 수 있습니다."};
inline constexpr Text kImportCancelled{L"已取消导入。", L"已取消匯入。", L"Import cancelled.", L"インポートをキャンセルしました。", L"가져오기를 취소했습니다."};
inline constexpr Text kCancelImport{L"取消导入", L"取消匯入", L"Cancel import", L"インポートを中止", L"가져오기 취소"};
inline constexpr Text kKeepImporting{L"继续导入", L"繼續匯入", L"Keep importing", L"インポートを続ける", L"계속 가져오기"};
inline constexpr Text kAskCancelImport{L"是否取消导入？", L"是否取消匯入？", L"Cancel the import?", L"インポートを中止しますか？", L"가져오기를 취소하시겠습니까?"};
inline constexpr Text kAskCancelImportMore{L"已安装的内容将被删除，IPSW 文件和其他系统不受影响。", L"已安裝的內容將被刪除，IPSW 檔案和其他系統不受影響。",
                                           L"What has been installed so far will be deleted. The IPSW file and other systems are not affected.",
                                           L"インストール済みの内容は削除されます。IPSW ファイルとほかのシステムには影響しません。", L"설치된 내용은 삭제됩니다. IPSW 파일과 다른 시스템에는 영향을 주지 않습니다."};
inline constexpr Text kImportFirst{L"正在导入固件，请在完成后再导入下一个。", L"正在匯入韌體，請在完成後再匯入下一個。", L"An import is in progress. Wait until it finishes before importing another.",
                                   L"インポート中です。完了してから次のファイルをインポートしてください。", L"가져오는 중입니다. 완료된 후 다음 파일을 가져오십시오."};
inline constexpr Text kNotImportedYet{L"该系统尚未导入完成。", L"該系統尚未匯入完成。", L"This system is still being imported.", L"このシステムはまだインポート中です。", L"이 시스템은 아직 가져오는 중입니다."};
inline constexpr Text kImportBroken{L"该系统导入中断，内容不完整。请删除其文件夹后重新导入。", L"該系統匯入中斷，內容不完整。請刪除其資料夾後重新匯入。",
                                    L"The import of this system was interrupted. Delete its folder and import it again.", L"インポートが中断されたため不完全です。フォルダーを削除して、もう一度インポートしてください。",
                                    L"가져오기가 중단되어 불완전합니다. 해당 폴더를 삭제한 후 다시 가져오십시오."};

// ---- questions and boxes ----------------------------------------------------------------------------

inline constexpr Text kAskShutDown{L"是否关闭 iOS？", L"是否關閉 iOS？", L"Shut down iOS?", L"iOS を終了しますか？", L"iOS를 종료하시겠습니까?"};
inline constexpr Text kAskRestart{L"是否重启 iOS？", L"是否重新啟動 iOS？", L"Restart iOS?", L"iOS を再起動しますか？", L"iOS를 재시동하시겠습니까?"};
inline constexpr Text kUnsavedIsLost{L"iOS 中未保存的内容将会丢失。", L"iOS 中未儲存的內容將會遺失。", L"Unsaved work in iOS will be lost.", L"iOS で保存していない内容は失われます。", L"iOS에서 저장하지 않은 내용은 사라집니다."};
inline constexpr Text kChooseLocation{L"选择存放 iOS 系统的文件夹", L"選擇存放 iOS 系統的資料夾", L"Choose the folder for iOS systems", L"iOS システムを保存するフォルダーを選択", L"iOS 시스템을 저장할 폴더 선택"};
inline constexpr Text kIosApps{L"iOS 应用", L"iOS App", L"iOS apps", L"iOS アプリ", L"iOS 앱"};
inline constexpr Text kAllFiles{L"所有文件", L"所有檔案", L"All files", L"すべてのファイル", L"모든 파일"};
inline constexpr Text kIosFirmware{L"iOS 固件", L"iOS 韌體", L"iOS firmware", L"iOS ファームウェア", L"iOS 펌웨어"};
inline constexpr Text kChooseFirmware{L"选择 iPhone 14 的 iOS 27.2.1 固件（IPSW）", L"選擇 iPhone 14 的 iOS 27.2.1 韌體（IPSW）", L"Choose the iOS 27.2.1 firmware (IPSW) for iPhone 14",
                                      L"iPhone 14 用 iOS 27.2.1 ファームウェア（IPSW）を選択", L"iPhone 14용 iOS 27.2.1 펌웨어(IPSW) 선택"};
inline constexpr Text kOpenFolder{L"打开文件夹", L"打開資料夾", L"Open folder", L"フォルダーを開く", L"폴더 열기"};
inline constexpr Text kChangeLocation{L"更改位置…", L"更改位置…", L"Change location…", L"場所を変更…", L"위치 변경…"};
inline constexpr Text kUsualLocation{L"恢复默认位置", L"還原預設位置", L"Use the default location", L"既定の場所に戻す", L"기본 위치로 복원"};
inline constexpr Text kKeysSaved{L"固件密钥：已保存", L"韌體金鑰：已儲存", L"Firmware keys: saved", L"ファームウェアのキー：保存済み", L"펌웨어 키: 저장됨"};
inline constexpr Text kKeysNotSaved{L"固件密钥：未保存", L"韌體金鑰：未儲存", L"Firmware keys: not saved", L"ファームウェアのキー：未保存", L"펌웨어 키: 저장되지 않음"};
inline constexpr Text kAskMove{L"是否移动现有系统？", L"是否移動現有系統？", L"Move the existing systems?", L"既存のシステムを移動しますか？", L"기존 시스템을 이동하시겠습니까?"};
inline constexpr Text kAskMoveMore{L"新位置：{0}\n\n如不移动，现有系统将保留在原位置，恢复原位置后可继续使用。", L"新位置：{0}\n\n如不移動，現有系統將保留在原位置，還原原位置後可繼續使用。",
                                   L"New location: {0}\n\nIf you do not move them, they stay where they are. You can use them again after changing back.",
                                   L"新しい場所：{0}\n\n移動しない場合、既存のシステムは元の場所に残ります。元の場所に戻すと再び使用できます。",
                                   L"새 위치: {0}\n\n이동하지 않으면 기존 시스템은 원래 위치에 남습니다. 원래 위치로 되돌리면 다시 사용할 수 있습니다."};
inline constexpr Text kAskOtherDrive{L"是否更改到其他磁盘？", L"是否更改到其他磁碟？", L"Change to another drive?", L"別のドライブに変更しますか？", L"다른 드라이브로 변경하시겠습니까?"};
inline constexpr Text kAskOtherDriveMore{L"新位置：{0}\n\n新位置位于其他磁盘，无法移动现有系统。现有系统将保留在原位置，恢复原位置后可继续使用。",
                                         L"新位置：{0}\n\n新位置位於其他磁碟，無法移動現有系統。現有系統將保留在原位置，還原原位置後可繼續使用。",
                                         L"New location: {0}\n\nExisting systems cannot be moved to another drive. They stay where they are, and you can use them again after changing back.",
                                         L"新しい場所：{0}\n\n別のドライブには既存のシステムを移動できません。システムは元の場所に残り、元の場所に戻すと再び使用できます。",
                                         L"새 위치: {0}\n\n다른 드라이브로는 기존 시스템을 이동할 수 없습니다. 시스템은 원래 위치에 남으며, 원래 위치로 되돌리면 다시 사용할 수 있습니다."};
inline constexpr Text kMoveSystems{L"移动系统", L"移動系統", L"Move systems", L"移動する", L"시스템 이동"};
inline constexpr Text kOnlyLocation{L"仅更改位置", L"僅更改位置", L"Change location only", L"場所のみ変更", L"위치만 변경"};
inline constexpr Text kAsOnPhone{L"{0}（默认，与 iPhone 14 相同）", L"{0}（預設，與 iPhone 14 相同）", L"{0} (default, as on iPhone 14)", L"{0}（既定、iPhone 14 と同じ）", L"{0}(기본값, iPhone 14와 동일)"};
inline constexpr Text kSmoother{L"{0}（更流畅，处理器占用更高）", L"{0}（更流暢，處理器使用率更高）", L"{0} (smoother, uses more CPU)", L"{0}（より滑らか、CPU 使用率は上昇）", L"{0}(더 부드러움, CPU 사용량 증가)"};
inline constexpr Text kSerialNote{L"iOS“关于本机”中显示的序列号，仅限英文字母和数字。", L"iOS「關於本機」中顯示的序號，僅限英文字母和數字。", L"The serial number shown under About in iOS. Letters and digits only.",
                                  L"iOS の「情報」に表示されるシリアル番号です。英字と数字のみ使用できます。", L"iOS의 '정보'에 표시되는 일련 번호입니다. 영문자와 숫자만 사용할 수 있습니다."};
inline constexpr Text kSerialWrong{L"请输入 1 到 32 位英文字母或数字。", L"請輸入 1 到 32 位英文字母或數字。", L"Enter 1 to 32 letters or digits.", L"英字または数字を 1〜32 文字で入力してください。", L"영문자 또는 숫자를 1~32자로 입력하십시오."};
inline constexpr Text kRandom{L"随机生成", L"隨機產生", L"Random", L"ランダム", L"무작위"};
inline constexpr Text kDefault{L"恢复默认", L"還原預設", L"Default", L"既定値", L"기본값"};

// ---- what went wrong --------------------------------------------------------------------------------

inline constexpr Text kNoSystemYet{L"尚无系统，请先导入 IPSW。", L"尚無系統，請先匯入 IPSW。", L"There is no system yet. Import an IPSW first.", L"システムがありません。先に IPSW をインポートしてください。", L"시스템이 없습니다. 먼저 IPSW를 가져오십시오."};
inline constexpr Text kStillWorking{L"上一项操作尚未完成，请稍后重试。", L"上一項操作尚未完成，請稍後重試。", L"The previous action has not finished. Try again later.", L"前の操作がまだ完了していません。しばらくしてからやり直してください。", L"이전 작업이 아직 끝나지 않았습니다. 잠시 후 다시 시도하십시오."};
inline constexpr Text kCloseAfterImport{L"正在导入固件，请在完成或取消后关闭窗口。", L"正在匯入韌體，請在完成或取消後關閉視窗。", L"An import is in progress. Close the window after it finishes or is cancelled.",
                                        L"インポート中です。完了またはキャンセルしてからウィンドウを閉じてください。", L"가져오는 중입니다. 완료하거나 취소한 후 창을 닫으십시오."};
inline constexpr Text kCloseAfterWork{L"请在当前操作完成后关闭窗口。", L"請在目前的操作完成後關閉視窗。", L"Close the window after the current action finishes.", L"現在の操作が完了してからウィンドウを閉じてください。", L"현재 작업이 끝난 후 창을 닫으십시오."};
inline constexpr Text kNotSaved{L"设置保存失败。", L"設定儲存失敗。", L"The setting could not be saved.", L"設定を保存できませんでした。", L"설정을 저장하지 못했습니다."};
inline constexpr Text kNoCameraPart{L"缺少相机组件 {0}，获取方法见 README。", L"缺少相機元件 {0}，取得方法見 README。", L"The camera component {0} is missing. See the README.", L"カメラコンポーネント {0} がありません。README を参照してください。", L"카메라 구성 요소 {0}이(가) 없습니다. README를 참고하십시오."};
inline constexpr Text kUnknownFailure{L"操作失败，原因未知。", L"操作失敗，原因不明。", L"The action failed for an unknown reason.", L"不明な理由で操作に失敗しました。", L"알 수 없는 이유로 작업에 실패했습니다."};
inline constexpr Text kFailure{L"操作失败：{0}", L"操作失敗：{0}", L"The action failed: {0}", L"操作に失敗しました：{0}", L"작업에 실패했습니다: {0}"};

// What the command line says (a part of it), and what the window says then. {0} is the log's place.
inline constexpr struct {
  const char* part;
  Text text;
} kKnownFailures[] = {
    {"open the app Files", {L"请先在 iOS 中打开一次“文件”应用，然后重试。", L"請先在 iOS 中打開一次「檔案」App，然後重試。", L"Open the Files app in iOS once, then try again.",
                            L"iOS で「ファイル」アプリを一度開いてから、やり直してください。", L"iOS에서 '파일' 앱을 한 번 연 후 다시 시도하십시오."}},
    {"is there already", {L"共享文件夹中已存在同名文件，未覆盖。", L"共享資料夾中已有同名檔案，未覆寫。", L"The shared folder already has a file of that name. It was not replaced.",
                          L"共有フォルダーに同じ名前のファイルがあるため、上書きしませんでした。", L"공유 폴더에 같은 이름의 파일이 있어 덮어쓰지 않았습니다."}},
    {"no picture yet", {L"尚无画面，请在主屏幕出现后截图。", L"尚無畫面，請在主畫面出現後截圖。", L"There is no picture yet. Try again when the Home Screen has appeared.",
                        L"まだ画面が表示されていません。ホーム画面が表示されてから撮影してください。", L"아직 화면이 없습니다. 홈 화면이 나타난 후 찍으십시오."}},
    {"shut iOS down first", {L"请先将 iOS 关机，再清理缓存。", L"請先將 iOS 關機，再清理快取。", L"Shut down iOS before clearing the cache.", L"iOS を終了してからキャッシュを消去してください。", L"iOS를 종료한 후 캐시를 지우십시오."}},
    {"files could not be deleted", {L"部分缓存未能清理，请稍后重试。", L"部分快取未能清理，請稍後重試。", L"Part of the cache could not be cleared. Try again later.", L"一部のキャッシュを消去できませんでした。しばらくしてからやり直してください。",
                                    L"캐시 일부를 지우지 못했습니다. 잠시 후 다시 시도하십시오."}},
    {"still at work", {L"另一个命令正在执行，请稍后重试。", L"另一個命令正在執行，請稍後重試。", L"Another command is in progress. Try again later.", L"別のコマンドを処理しています。しばらくしてからやり直してください。",
                       L"다른 명령을 처리하고 있습니다. 잠시 후 다시 시도하십시오."}},
    {"has ended", kIsOff},
    {"is not running", {L"iOS 未运行。", L"iOS 未執行。", L"iOS is not running.", L"iOS は実行されていません。", L"iOS가 실행되고 있지 않습니다."}},
    {"did not start", {L"iOS 启动失败，详见 {0}", L"iOS 啟動失敗，詳見 {0}", L"iOS did not start. See {0}", L"iOS を起動できませんでした。詳細：{0}", L"iOS를 시작하지 못했습니다. 자세한 내용: {0}"}},
    {"does not answer", {L"iOS 无响应，详见 {0}", L"iOS 沒有回應，詳見 {0}", L"iOS does not respond. See {0}", L"iOS が応答しません。詳細：{0}", L"iOS가 응답하지 않습니다. 자세한 내용: {0}"}},
    {"not ended yet", {L"iOS 尚未完全关机，请稍后重试。", L"iOS 尚未完全關機，請稍後重試。", L"iOS has not shut down completely. Try again later.", L"iOS がまだ終了していません。しばらくしてからやり直してください。",
                       L"iOS가 아직 완전히 종료되지 않았습니다. 잠시 후 다시 시도하십시오."}},
    {"camera could not be prepared", {L"相机组件安装失败，相机设置未更改。", L"相機元件安裝失敗，相機設定未更改。", L"The camera component could not be installed. The setting was not changed.",
                                      L"カメラコンポーネントをインストールできませんでした。設定は変更されていません。", L"카메라 구성 요소를 설치하지 못했습니다. 설정은 변경되지 않았습니다."}},
    {"unknown request", {L"当前运行的是旧版本，相机设置将在重启 iOS 后生效。", L"目前執行的是舊版本，相機設定將在重新啟動 iOS 後生效。", L"An older version is running. The camera setting applies after iOS restarts.",
                         L"古いバージョンが実行中です。カメラの設定は iOS の再起動後に有効になります。", L"이전 버전이 실행 중입니다. 카메라 설정은 iOS를 재시동한 후 적용됩니다."}},
    {"wrong IPSW size", {L"不支持此固件，或文件不完整。目前仅支持 iPhone 14 的 iOS 27.2.1（24B156）完整 IPSW。", L"不支援此韌體，或檔案不完整。目前僅支援 iPhone 14 的 iOS 27.2.1（24B156）完整 IPSW。",
                         L"This firmware is not supported, or the file is incomplete. Only the full IPSW of iOS 27.2.1 (24B156) for iPhone 14 is supported.",
                         L"未対応のファームウェアか、ファイルが不完全です。対応しているのは iPhone 14 用 iOS 27.2.1（24B156）の完全な IPSW のみです。",
                         L"지원하지 않는 펌웨어이거나 파일이 불완전합니다. iPhone 14용 iOS 27.2.1(24B156) 전체 IPSW만 지원합니다."}},
    {"not a valid zip", {L"此文件不是有效的 IPSW，或已损坏。", L"此檔案不是有效的 IPSW，或已損毀。", L"This file is not a valid IPSW, or it is damaged.", L"有効な IPSW ではないか、ファイルが破損しています。", L"올바른 IPSW가 아니거나 파일이 손상되었습니다."}},
    {"not enough space", {L"磁盘空间不足：导入系统至少需要 22 GB 可用空间。可在“存放位置”中选择其他磁盘。", L"磁碟空間不足：匯入系統至少需要 22 GB 可用空間。可在「存放位置」中選擇其他磁碟。",
                          L"Not enough disk space: importing needs at least 22 GB free. You can choose another drive in Storage location.",
                          L"ディスクの空き容量が不足しています。インポートには 22 GB 以上必要です。「保存場所」で別のドライブを選択できます。",
                          L"디스크 공간이 부족합니다. 가져오려면 22GB 이상의 여유 공간이 필요합니다. '저장 위치'에서 다른 드라이브를 선택할 수 있습니다."}},
    {"firmware cannot be installed", {L"固件安装失败，详见用户目录下的 iBolo64\\logs\\import.log。", L"韌體安裝失敗，詳見使用者資料夾下的 iBolo64\\logs\\import.log。",
                                     L"The firmware could not be installed. See iBolo64\\logs\\import.log in your user folder.",
                                     L"ファームウェアをインストールできませんでした。ユーザーフォルダーの iBolo64\\logs\\import.log を参照してください。",
                                     L"펌웨어를 설치하지 못했습니다. 사용자 폴더의 iBolo64\\logs\\import.log를 참고하십시오."}},
    {"disk cannot be made", {L"数据盘创建失败，详见用户目录下的 iBolo64\\logs\\import.log。", L"資料磁碟建立失敗，詳見使用者資料夾下的 iBolo64\\logs\\import.log。",
                             L"The data disk could not be created. See iBolo64\\logs\\import.log in your user folder.",
                             L"データディスクを作成できませんでした。ユーザーフォルダーの iBolo64\\logs\\import.log を参照してください。",
                             L"데이터 디스크를 만들지 못했습니다. 사용자 폴더의 iBolo64\\logs\\import.log를 참고하십시오."}},
    {"is not NTFS", {L"此磁盘不是 NTFS 格式，无法存放 iOS 系统，请选择其他磁盘。", L"此磁碟不是 NTFS 格式，無法存放 iOS 系統，請選擇其他磁碟。", L"This drive is not NTFS and cannot hold iOS systems. Choose another drive.",
                     L"このドライブは NTFS ではないため、iOS システムを保存できません。別のドライブを選択してください。", L"이 드라이브는 NTFS가 아니므로 iOS 시스템을 저장할 수 없습니다. 다른 드라이브를 선택하십시오."}},
    {"cannot write to", {L"无法写入此文件夹，可能受 Windows“受控文件夹访问”保护，请选择其他文件夹。", L"無法寫入此資料夾，可能受 Windows「受控資料夾存取權」保護，請選擇其他資料夾。",
                         L"This folder cannot be written to. Controlled folder access in Windows may protect it. Choose another folder.",
                         L"このフォルダーに書き込めません。Windows の「コントロールされたフォルダー アクセス」で保護されている可能性があります。別のフォルダーを選択してください。",
                         L"이 폴더에 쓸 수 없습니다. Windows의 '제어된 폴더 액세스'로 보호되고 있을 수 있습니다. 다른 폴더를 선택하십시오."}},
    {"shut it down first", {L"有系统正在运行，请关机后再移动。", L"有系統正在執行，請關機後再移動。", L"A system is running. Shut it down before moving.", L"実行中のシステムがあります。終了してから移動してください。", L"실행 중인 시스템이 있습니다. 종료한 후 이동하십시오."}},
    {"of this name", {L"目标位置已存在同名系统，未移动。", L"目標位置已有同名系統，未移動。", L"The new location already has a system of that name. Nothing was moved.", L"移動先に同じ名前のシステムがあるため、移動しませんでした。",
                      L"대상 위치에 같은 이름의 시스템이 있어 이동하지 않았습니다."}},
    {"cannot be moved", {L"系统移动失败，仍保留在原位置。请关闭正在使用其中文件的程序，然后重试。", L"系統移動失敗，仍保留在原位置。請關閉正在使用其中檔案的程式，然後重試。",
                         L"The systems could not be moved and remain where they were. Close programs that use their files, then try again.",
                         L"移動できなかったため、システムは元の場所に残っています。ファイルを使用しているプログラムを閉じてやり直してください。",
                         L"이동하지 못해 시스템이 원래 위치에 남아 있습니다. 해당 파일을 사용하는 프로그램을 닫은 후 다시 시도하십시오."}},
    {"system is in use", {L"该系统正在使用，无法删除。", L"該系統正在使用，無法刪除。", L"The system is in use and cannot be deleted.", L"システムは使用中のため、削除できません。", L"시스템이 사용 중이므로 삭제할 수 없습니다."}},
    {"system could not be deleted", {L"系统未能完全删除。请关闭正在使用其中文件的程序，然后重试。", L"系統未能完全刪除。請關閉正在使用其中檔案的程式，然後重試。",
                                     L"The system could not be deleted completely. Close programs that use its files, then try again.",
                                     L"システムを完全に削除できませんでした。ファイルを使用しているプログラムを閉じてやり直してください。",
                                     L"시스템을 완전히 삭제하지 못했습니다. 해당 파일을 사용하는 프로그램을 닫은 후 다시 시도하십시오."}},
    {"fcs-key URL", {L"无法从 Apple 获取固件解密密钥，请检查网络后重试。", L"無法從 Apple 取得韌體解密金鑰，請檢查網路後重試。", L"The firmware keys could not be obtained from Apple. Check the network and try again.",
                      L"Apple からファームウェアの復号キーを取得できません。ネットワークを確認してやり直してください。", L"Apple에서 펌웨어 복호화 키를 가져올 수 없습니다. 네트워크를 확인한 후 다시 시도하십시오."}},
    {"iOS takes too long", {L"安装超时，详见 {0}", L"安裝逾時，詳見 {0}", L"The installation timed out. See {0}", L"インストールがタイムアウトしました。詳細：{0}", L"설치 시간이 초과되었습니다. 자세한 내용: {0}"}},
    {"idroid-installd", {L"缺少安装组件，获取方法见 README。", L"缺少安裝元件，取得方法見 README。", L"The installation component is missing. See the README.", L"インストール用コンポーネントがありません。README を参照してください。",
                         L"설치 구성 요소가 없습니다. README를 참고하십시오."}},
    {"encrypted", {L"此 IPA 已加密（来自 App Store），无法安装。", L"此 IPA 已加密（來自 App Store），無法安裝。", L"This IPA is encrypted (from the App Store) and cannot be installed.",
                   L"この IPA は暗号化されているため（App Store 版）、インストールできません。", L"이 IPA는 암호화되어 있어(App Store) 설치할 수 없습니다."}},
    {"fwprep.exe", {L"缺少安装工具，获取方法见 README。", L"缺少安裝工具，取得方法見 README。", L"The installation tool is missing. See the README.", L"インストール用ツールがありません。README を参照してください。", L"설치 도구가 없습니다. README를 참고하십시오."}},
};

}  // namespace idw::texts
