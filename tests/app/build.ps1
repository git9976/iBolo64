# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds an unsigned app (main.m) into an IPA file, to try "ibolo64 install" with. The linker
# learns which library has which symbol from stubs written here, instead of from an iOS SDK.
#
#   tests/app/build.ps1 [-Out FILE.ipa] [-Clang DIRECTORY] [-Version N] [-Crash]
param([string]$Out, [string]$Clang, [int]$Version = 1, [switch]$Crash)
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (-not $Out) { $Out = "$root\_build\app\Sample.ipa" }
if (-not $Clang) { $Clang = "$root\_deps\llvm-mingw\*\bin" }
$bin = (Resolve-Path $Clang).Path
$work = "$root\_build\app"
$app = "$work\Payload\Sample.app"
New-Item -ItemType Directory -Force $app, (Split-Path -Parent $Out) | Out-Null

function Write-Text([string]$File, [string]$Text) { [IO.File]::WriteAllText($File, $Text.Replace("`r`n", "`n")) }
function Write-Stub([string]$Name, [string]$Install, [string]$Symbols, [string]$Classes) {
  $classList = if ($Classes) { "`n    objc-classes: [ $Classes ]" }
  $symbolList = if ($Symbols) { "`n    symbols: [ $Symbols ]" }
  Write-Text "$work\$Name.tbd" @"
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-ios ]
install-name: '$Install'
exports:
  - targets: [ arm64-ios ]$symbolList$classList
...
"@
}
$frameworks = '/System/Library/Frameworks'
Write-Stub System /usr/lib/libSystem.B.dylib 'dyld_stub_binder, ___stack_chk_fail, ___stack_chk_guard, _printf, _abort'
Write-Stub objc /usr/lib/libobjc.A.dylib '_objc_msgSend, _objc_alloc, _objc_alloc_init, _objc_retain, _objc_release, _objc_storeStrong, _objc_getProperty, _objc_setProperty_atomic, _objc_setProperty_nonatomic, _objc_retainAutoreleasedReturnValue, _objc_autoreleaseReturnValue, _objc_claimAutoreleasedReturnValue, __objc_empty_cache' 'NSObject'
Write-Stub CoreFoundation "$frameworks/CoreFoundation.framework/CoreFoundation" '___CFConstantStringClassReference' 'NSDictionary'
Write-Stub Foundation "$frameworks/Foundation.framework/Foundation" '_NSLog' 'NSString, NSUserDefaults'
Write-Stub Security "$frameworks/Security.framework/Security" '_SecItemAdd, _kSecClass, _kSecClassGenericPassword, _kSecAttrAccount, _kSecAttrService'
Write-Stub UIKit "$frameworks/UIKit.framework/UIKit" '_UIApplicationMain' 'UIColor, UIScreen, UILabel, UIViewController, UIWindow, UIResponder'

& "$bin\clang.exe" -no-canonical-prefixes '--target=arm64-apple-ios16.0' '-fobjc-runtime=ios-16.0' -O1 -Wno-objc-root-class $(if ($Crash) { '-DCRASH' }) -c "$PSScriptRoot\main.m" -o "$work\main.o"
if ($LASTEXITCODE -ne 0) { throw 'clang failed' }
$stubs = 'System', 'objc', 'CoreFoundation', 'Foundation', 'Security', 'UIKit' | ForEach-Object { "$work\$_.tbd" }
& "$bin\ld.lld.exe" -flavor darwin -arch arm64 -platform_version ios '16.0' '16.0' -no_adhoc_codesign -headerpad 0x100 -o "$app\Sample" "$work\main.o" $stubs
if ($LASTEXITCODE -ne 0) { throw 'the linker failed' }
Write-Text "$app\Info.plist" @"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.example.idroid.sample</string>
<key>CFBundleExecutable</key><string>Sample</string>
<key>CFBundleName</key><string>Sample</string>
<key>CFBundleDisplayName</key><string>Sample $Version</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
<key>CFBundleShortVersionString</key><string>$Version.0</string>
<key>CFBundleVersion</key><string>$Version</string>
<key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
<key>DTPlatformName</key><string>iphoneos</string>
<key>LSRequiresIPhoneOS</key><true/>
<key>MinimumOSVersion</key><string>16.0</string>
<key>UIDeviceFamily</key><array><integer>1</integer></array>
<key>UILaunchScreen</key><dict/>
<key>UISupportedInterfaceOrientations</key><array><string>UIInterfaceOrientationPortrait</string></array>
</dict></plist>
"@
# Compress-Archive of Windows PowerShell writes names with backslashes.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path $Out) { Remove-Item $Out }
$zip = [IO.Compression.ZipFile]::Open($Out, 'Create')
try {
  foreach ($file in 'Info.plist', 'Sample') {
    [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, "$app\$file", "Payload/Sample.app/$file")
  }
} finally { $zip.Dispose() }
Write-Host "built $Out"