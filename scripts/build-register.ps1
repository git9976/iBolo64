# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds what makes iDroid's installer register only the app it installs (src/guest/register_app.m),
# and answer the command line (src/guest/requests.m), into _build/register/ibolo64-register.dylib.
# The linker learns which library has which symbol from stubs written here, instead of from an iOS SDK.
# "fwprep install-app" signs it.
param([string]$Clang)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $Clang) { $Clang = "$root\_deps\llvm-mingw\*\bin" }
$bin = (Resolve-Path $Clang).Path
$work = "$root\_build\register"
New-Item -ItemType Directory -Force $work | Out-Null

function Write-Stub([string]$Name, [string]$Install, [string]$Symbols, [string]$Classes) {
  $classList = if ($Classes) { "`n    objc-classes: [ $Classes ]" }
  $symbolList = if ($Symbols) { "`n    symbols: [ $Symbols ]" }
  [IO.File]::WriteAllText("$work\$Name.tbd", @"
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-ios ]
install-name: '$Install'
exports:
  - targets: [ arm64-ios ]$symbolList$classList
...
"@.Replace("`r`n", "`n"))
}
$system = '/System/Library'
Write-Stub System /usr/lib/libSystem.B.dylib 'dyld_stub_binder, ___stack_chk_fail, ___stack_chk_guard, _getuid, _open, _close, _read, _write, _malloc, _realloc, _free, _memcpy, _strlen, _strcmp, _pthread_create, _pthread_detach, __Unwind_Resume'
Write-Stub objc /usr/lib/libobjc.A.dylib '_objc_msgSend, _objc_getClass, _class_getInstanceMethod, _method_setImplementation, _objc_opt_new, _objc_retain, _objc_release, _objc_autoreleasePoolPush, _objc_autoreleasePoolPop, _objc_storeStrong, _objc_retainAutoreleasedReturnValue, _objc_autoreleaseReturnValue, _objc_claimAutoreleasedReturnValue, _objc_unsafeClaimAutoreleasedReturnValue, ___objc_personality_v0, _objc_begin_catch, _objc_end_catch, _OBJC_EHTYPE_id' 'NSObject'
Write-Stub CoreFoundation "$system/Frameworks/CoreFoundation.framework/CoreFoundation" '___CFConstantStringClassReference' 'NSArray, NSDictionary, NSData'
Write-Stub Foundation "$system/Frameworks/Foundation.framework/Foundation" '_NSLog' 'NSString, NSPropertyListSerialization, NSFileManager, NSUUID, NSNumber'
Write-Stub CoreServices "$system/Frameworks/CoreServices.framework/CoreServices" '' 'LSApplicationWorkspace, LSOperationRequestContext'
Write-Stub MobileInstallation "$system/PrivateFrameworks/MobileInstallation.framework/MobileInstallation" '_MobileInstallationGetContainerizedAppBundleRecordsForLaunchServices'

$objects = foreach ($name in 'register_app', 'requests') {
  & "$bin\clang.exe" -no-canonical-prefixes '--target=arm64-apple-ios17.0' '-fobjc-runtime=ios-17.0' -fobjc-arc -O1 -Wall -Wno-objc-root-class -c "$root\src\guest\$name.m" -o "$work\$name.o"
  if ($LASTEXITCODE -ne 0) { throw 'clang failed' }
  "$work\$name.o"
}
$stubs = 'System', 'objc', 'CoreFoundation', 'Foundation', 'CoreServices', 'MobileInstallation' | ForEach-Object { "$work\$_.tbd" }
$out = "$work\ibolo64-register.dylib"
& "$bin\ld.lld.exe" -flavor darwin -dylib -arch arm64 -platform_version ios '17.0' '17.0' -no_adhoc_codesign -headerpad 0x100 -install_name /usr/libexec/ibolo64-register.dylib -needed_library "$work\CoreServices.tbd" -o $out $objects $stubs
if ($LASTEXITCODE -ne 0) { throw 'the linker failed' }
# The installer is an arm64e program, which loads arm64e libraries only. ikernel's processor takes
# pointers that are not signed, so the code can stay as it is.
$b = [IO.File]::ReadAllBytes($out)
[BitConverter]::GetBytes([Convert]::ToUInt32('80000002', 16)).CopyTo($b, 8)
[IO.File]::WriteAllBytes($out, $b)
Write-Host "built $out"