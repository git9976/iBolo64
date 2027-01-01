<img src="icon.png" width="128" alt="iBolo64">

# iBolo64

[English](../README.md) | [日本語](README.ja.md) | **한국어** | [简体中文](README.zh-Hans.md) | [繁體中文](README.zh-Hant.md)

iBolo64는 iDroid를 기반으로 개발되었으며, x64 Windows PC에서 가상 머신 없이 iOS를 실행합니다.

- 각 iOS 프로세스는 Windows 프로세스로 실행됩니다.
- JIT가 arm64 명령어를 x86-64로 변환하고, ikernel이 XNU 대신 시스템 호출에 응답합니다.
- Metal 그래픽을 Vulkan으로 변환하여 그래픽 카드로 그립니다.

현재 iOS 27.2.1의 홈 화면까지 실행되며 마우스와 키보드, 네트워크, 소리, 카메라, 마이크를 지원합니다.

<p align="center">
  <img src="images/window-ko.png" width="560" alt="iBolo64 제어 창">
  <img src="images/home.jpg" width="254" alt="Windows에서 실행 중인 iOS 27 홈 화면">
</p>

## 설치 방법

### PC 요구 사항

- x64 프로세서와 64비트 Windows. 현재 Windows 11에서만 테스트했습니다.
- Vulkan 1.3을 지원하는 NVIDIA 그래픽 카드. 다른 그래픽 카드에서는 테스트하지 않았습니다.
- 16GB 메모리(32GB 권장)와 SSD(NTFS 형식) 여유 공간 32GB.

### 설치 단계

1. [Releases](https://github.com/git9976/iBolo64/releases/latest)에서 `iBolo64-setup.exe`를 다운로드하거나 [직접 빌드](#빌드-및-패키징)하여 실행합니다. 현재 사용자용으로 설치되며 관리자 권한이 필요하지 않습니다.
2. iBolo64를 열고 [**이 앱이 지원하는 펌웨어**](https://github.com/git9976/iBolo64/releases/latest)의 전체 IPSW를 제어 창에 끌어다 놓습니다. IPSW는 직접 준비해야 합니다. 가져오려면 네트워크 연결과 22GB 이상의 디스크 여유 공간이 필요하며, 약 5분이 걸립니다.
3. 제어 창에서 '시작'을 클릭합니다. iOS는 별도의 창에 표시됩니다. 첫 시작은 더 오래 걸리며, 약 5분 후 홈 화면이 표시됩니다.
4. **컴파일을 기다립니다.** iOS와 앱은 ARM용으로 만들어져 있어 실행하려면 x86 명령어로 변환해야 합니다. 따라서 처음 홈 화면이 표시될 때 CPU 사용률이 높아지거나, 배경화면이 검게 표시되거나, 앱이 느리게 로드되거나, 시스템이 끊길 수 있습니다. 변환 결과는 저장되므로 다른 호환성 문제가 없다면 보통 약 **15분** 정도 사용하면 원활해집니다.

## 사용 방법

### 앱 설치

복호화된 IPA를 제어 창(iOS 창이 아님)에 끌어다 놓으면 설치되며 iOS를 재시동할 필요가 없습니다. iOS가 실행 중이 아니면 다음에 iOS를 시작할 때 설치됩니다. 복호화되지 않은 IPA는 설치할 수 없습니다.

### 마우스와 키보드 조작

iOS 창에서 사용합니다.

| 동작 | 방법 |
|---|---|
| 탭, 길게 누르기, 스와이프 | 마우스 왼쪽 버튼으로 클릭, 길게 누르기, 드래그 |
| 페이지 스크롤 | 휠 돌리기 |
| 두 손가락 확대/축소 | 왼쪽 버튼을 누른 채 휠 돌리기(위로 확대, 아래로 축소) |
| 홈 화면으로 이동 | 오른쪽 클릭 또는 Esc |
| 열린 앱 보기 | 휠 클릭 또는 F8 |
| 화면을 가로 또는 세로로 회전 | F7 또는 제어 창의 "회전" |
| 화면 잠금 또는 켜기 | F9 |
| 음량 버튼 | PgUp, PgDn |
| 복사 및 붙여넣기 | Ctrl+C, Ctrl+V(Windows와 텍스트를 서로 복사 가능) |

### 설정

다음 설정은 제어 창이나 [명령줄](#명령줄)에서 변경할 수 있습니다.

| 설정 | 기본값 | 적용 시점 |
|---|---|---|
| 카메라 | 끔 | 즉시 |
| 마이크 | 끔 | 즉시 |
| 소리 | 켬 | 즉시 |
| 메모리 한도(4~16GB) | 6GB | 다음 시작 시 |
| 주사율(60, 90 또는 120Hz) | 60Hz | 다음 시작 시 |
| 그래픽 가속 | 켬 | 다음 시작 시 |
| iOS 언어 | — | 다음 시작 시 |
| 일련 번호 | 내장 번호 | 다음 시작 시 |
| 시스템 저장 위치 | 사용자 폴더의 `iBolo64\instances` | 즉시 |

- **카메라:** PC의 웹캠을 사용하며, iOS 앱이 카메라를 사용하는 동안에만 작동합니다. 플래시는 지원하지 않습니다. 처음 켠 후에는 이미 열려 있던 앱을 다시 열어야 합니다.
- **저장 위치:** 변경하면 제어 창에 새 위치의 시스템만 표시됩니다. 기존 시스템은 삭제되지 않으며, 원래 위치로 되돌리면 다시 표시됩니다. 기존 시스템도 함께 이동하려면 먼저 iOS를 종료한 다음 `ibolo64 folder C:\iOS move`를 실행하십시오. 같은 드라이브 안에서만 이동할 수 있으며 다른 드라이브로는 이동할 수 없습니다.
- **캐시 지우기:** 이전에 iOS를 시작할 때 남은 임시 파일을 제어 창의 버튼으로 삭제합니다. 앱과 데이터는 유지됩니다. 먼저 iOS를 종료하십시오.
- **제어 창 언어:** 중국어 간체, 중국어 번체, 영어, 일본어, 한국어를 지원합니다. 기본적으로 Windows 설정을 따르며, 오른쪽 위의 지구본 버튼으로 변경할 수 있습니다.

### 공유 폴더

PC와 iOS가 폴더 하나를 함께 사용합니다. iOS에서는 '파일' 앱의 '나의 iPhone' → 'Windows'에 있습니다. Windows에서는 제어 창의 '공유 폴더'를 클릭하여 엽니다. [명령](#폴더-공유)도 사용할 수 있습니다. 처음 사용하기 전에 iOS에서 '파일' 앱을 한 번 여십시오.

### 명령줄

명령줄 프로그램은 설치 폴더의 `bin\ibolo64.exe`입니다. PowerShell에서 아래 줄을 실행하면 터미널을 닫을 때까지 `ibolo64`로 사용할 수 있습니다.

```powershell
Set-Alias ibolo64 "$env:LOCALAPPDATA\Programs\iBolo64\bin\ibolo64.exe"
```

#### 시작 및 조작

```powershell
ibolo64 start
ibolo64 install app.ipa
ibolo64 tap 0.5 0.83 type "hello" key return shot picture.png
ibolo64 stop
ibolo64 help                        # 모든 명령
```

좌표는 왼쪽 위를 원점으로 하는 0에서 1 사이의 값입니다. `type`은 미국식 키보드의 문자만 지원하므로, 한글 등을 입력하려면 `copy 텍스트 key cmd+v`를 사용하십시오.

#### 앱과 충돌

```powershell
ibolo64 apps                        # 앱과 식별자 목록
ibolo64 launch com.example.app      # 앱 실행
ibolo64 launch com.example.app --log  # 실행하고 출력을 실시간으로 표시
ibolo64 close com.example.app       # 앱 종료
ibolo64 crash                       # iOS를 시작한 뒤 발생한 충돌
```

#### 폴더 공유

```powershell
ibolo64 share open                  # 파일 탐색기에서 열기
ibolo64 share put photo.jpg         # 파일 추가
ibolo64 share get notes.txt         # 현재 디렉터리로 복사
```

#### 설정 변경

```powershell
ibolo64 camera on                   # 카메라, 끄려면 off
ibolo64 microphone on               # 마이크
ibolo64 sound on                    # 소리
ibolo64 memory 8                    # 메모리 한도(GB)
ibolo64 refresh 120                 # 주사율(Hz)
ibolo64 graphics off                # 그래픽 가속, on은 켬
ibolo64 language ko                 # iOS 언어
ibolo64 serial NUMBER               # 일련 번호
ibolo64 folder D:\iOS               # 시스템 저장 위치
ibolo64 folder C:\iOS move          # 기존 시스템도 함께 이동
ibolo64 clean                       # 캐시 지우기
```

## 빌드 및 패키징

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1
```

x64용 Windows 10 또는 11이 필요합니다. 스크립트가 종속 항목(약 530MB, Rust 및 Go 모듈 별도)을 다운로드하고 빌드, 테스트, 패키징합니다. 결과는 `_build\package`에 저장됩니다.

- `iBolo64-setup.exe`: 설치 프로그램. 업데이트하기 전에 iOS를 종료하고 제어 창을 닫으십시오. 제거해도 iOS 시스템과 데이터는 유지됩니다.
- `iBolo64.zip`: 무설치 버전. 압축을 풀고 `iBolo64.exe`를 엽니다.

프로그램에 코드 서명이 없으므로 Windows에서 '알 수 없는 게시자'라고 표시할 수 있습니다. 일부 도구는 260자를 넘는 경로를 지원하지 않으므로 프로젝트를 짧은 경로에 두십시오.

각 단계를 따로 실행할 수도 있습니다.

| 스크립트 | 용도 |
|---|---|
| `scripts\fetch-deps.ps1` | 종속 항목 다운로드(iOS용 설치 구성 요소 `idroid-installd`와 카메라 구성 요소 `ISP.mediacapture` 포함) |
| `scripts/build-guest.sh` | Xcode 27.2가 설치된 Mac에서 iOS용 구성 요소를 소스로 빌드. GitHub 빌드에서 실행되며, Windows에서는 다운로드한 것을 사용 |
| `scripts\build-graphics.ps1` | 그래픽 라이브러리 빌드 |
| `scripts\build-fwprep.ps1`, `scripts\build-register.ps1` | 펌웨어 추출 도구와 앱 등록 구성 요소 빌드 |
| `scripts\collect-licenses.ps1` | 타사 라이선스 수집 |
| `scripts\package.ps1` | 주 프로그램 빌드, 테스트 및 패키징 |

## 라이선스

[GPL-3.0-or-later](../LICENSE)로 배포됩니다. 타사 코드에는 각각의 라이선스가 적용됩니다.

- [iDroid](https://github.com/tiann/iDroid)(수정됨): GPL-3.0-or-later
- [reims-vgpu](https://github.com/steelbrain/reims-vgpu), [metal2vulkan](https://github.com/steelbrain/metal2vulkan)(수정됨): GPL-2.0-or-later 또는 LGPL-3.0-or-later
- [dynarmic](https://github.com/azahar-emu/dynarmic)(수정됨): 0BSD

그 밖의 구성 요소, 정확한 버전, 소스 주소, 라이선스 전문은 [THIRD_PARTY_LICENSES.txt](../third_party/licenses/THIRD_PARTY_LICENSES.txt)에 있습니다.

GPL 제7조 (e)항에 따라, 이 프로젝트의 라이선스는 iBolo64 이름과 아이콘에 대한 상표법상의 권리를 부여하지 않습니다.

이 프로젝트는 Apple 및 Microsoft와 관련이 없습니다. iOS 시스템, 펌웨어 및 Apple의 비공개 소스 코드는 포함되어 있지 않습니다.
