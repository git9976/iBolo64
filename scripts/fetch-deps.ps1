# SPDX-License-Identifier: GPL-3.0-or-later
#
# Gets everything the build needs into _deps/: compilers, tools, sources of others, the parts of
# iDroid that run in iOS, and Inno Setup for the installer. Each has a fixed version, and what is
# downloaded is checked. What is there already is kept, and replaced when its version here changes.
# About 550 MB of downloads; Rust crates and Go modules follow during the build.
#
#   scripts/fetch-deps.ps1 [-Root DIRECTORY] [-List]
#
# -List only says what is missing.
param([string]$Root = (Split-Path -Parent $PSScriptRoot), [switch]$List)
$ErrorActionPreference = 'Stop'
$deps = Join-Path $Root '_deps'
$downloads = Join-Path $deps 'downloads'
$ready = Join-Path $deps '.ready'
$tar = "$env:SystemRoot\System32\tar.exe"
$rust = 'https://static.rust-lang.org/dist/2026-11-03'

# To: what it becomes in _deps. From: the directories in the archive whose contents go there.
$archives = @(
  @{ Name = 'llvm-mingw'; To = 'llvm-mingw'; Files = @(
      @{ Url = 'https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-x86_64.zip'
        Hash = '3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797'; From = '.' }) }
  @{ Name = 'cmake'; To = 'cmake'; Files = @(
      @{ Url = 'https://github.com/Kitware/CMake/releases/download/v4.5.2/cmake-4.5.2-windows-x86_64.zip'
        Hash = '146cb18047db605762c0ac1297fc52236d6d03ac0b866a40bbd680534d96d01d'; From = '.' }) }
  @{ Name = 'ninja'; To = 'ninja'; Files = @(
      @{ Url = 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip'
        Hash = '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65'; From = '.' }) }
  @{ Name = 'mingit'; To = 'mingit'; Files = @(
      @{ Url = 'https://github.com/git-for-windows/git/releases/download/v2.56.1.windows.2/MinGit-2.56.1.2-64-bit.zip'
        Hash = 'e9a9cad9be796c049d2bf709aadb728d85615011675b8e0c67548bda66f30d28'; From = '.' }) }
  @{ Name = 'go'; To = 'go-toolchain'; Files = @(
      @{ Url = 'https://go.dev/dl/go1.26.12.windows-amd64.zip'
        Hash = '9c7ccefaccc9865cc5493fb02f6eddc053d45acbc6e86f30ab6c400613d7fcf4'; From = '.' }) }
  @{ Name = 'rust'; To = 'rust'; Files = @(
      @{ Url = "$rust/rustc-nightly-x86_64-pc-windows-gnullvm.tar.xz"
        Hash = '5c4800191d6590969dad752a2d83edb5bfd15ee3c90856536c274f98f7b46590'; From = 'rustc-nightly-x86_64-pc-windows-gnullvm/rustc' }
      @{ Url = "$rust/cargo-nightly-x86_64-pc-windows-gnullvm.tar.xz"
        Hash = '3e8169f18e72c231e961ca04aa1289968e592dd7f4fcef8adde6fc9340bb9e08'; From = 'cargo-nightly-x86_64-pc-windows-gnullvm/cargo' }
      @{ Url = "$rust/rust-std-nightly-x86_64-pc-windows-gnullvm.tar.xz"
        Hash = 'd7ab2c5f4514efad8d43a3d8c1225355cc7eca55eb352e73e204a8e45969555f'
        From = 'rust-std-nightly-x86_64-pc-windows-gnullvm/rust-std-x86_64-pc-windows-gnullvm' }) }
)
# These run in iOS and can only be built on a Mac: taken as iDroid built them.
$apk = @{ Url = 'https://github.com/tiann/iDroid/releases/download/v0.12.0/iDroid-v0.12.0.apk'
  Hash = '3990d036f47aebf5391faa9812a79b5ca5a536f70c7f93c8b4c9f528ff3fada8' }
$parts = [ordered]@{
  'reims-graphics.bundle' = 'assets/gpu/reims-graphics.bundle'
  'idroid-installd' = 'assets/daemons/idroid-installd'
  'ISP.mediacapture' = 'assets/camera/ISP.mediacapture'
  # For macOS, from iDroid's package.
  'reims-graphics-mac.bundle' = 'assets/gpu-mac/reims-graphics.bundle'
  'daemons-mac' = 'assets/daemons-mac'
}
$inno = @{ Url = 'https://github.com/jrsoftware/issrc/releases/download/is-7_1_1/innosetup-7.1.1-x64.exe'
  Hash = '8a5a6711c3766a6e5fb74f280ba0e3551e719ce94538d901fdbd1f8f9920b3f0' }
# Tree: of the sources with the patch in third_party/NAME, so that they are exactly the ones meant.
$sources = @(
  @{ Name = 'boost'; Url = 'https://github.com/azahar-emu/ext-boost.git'; Commit = '6a85c3100499e886e11c87a5c2109eedacea0a61' }
  @{ Name = 'idroid'; Url = 'https://github.com/tiann/iDroid.git'; Commit = '648bf35baa699f8a814e8c61c16670a692cc7757' }
  @{ Name = 'reims-vgpu'; Url = 'https://github.com/steelbrain/reims-vgpu.git'; Commit = 'e343e4c18365b9e0fcd17b6f6b4bdc8f9fa9fbf1'
    Tree = 'f7f46884aea8212006a70088c3986d7b21e969ee' }
  @{ Name = 'metal2vulkan'; Url = 'https://github.com/steelbrain/metal2vulkan.git'; Commit = 'e57bd01c3643bb89bf70814d7563ec0b1d899fa2'
    Tree = '82f764d63c716b2894c36c10fc14cc355d80d0a7' }
)

function Get-Leaf([string]$Url) { $Url.Substring($Url.LastIndexOf('/') + 1) }
function Get-Sum([string]$Path) { (Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash.ToLowerInvariant() }
# What was put there by hand has no mark: it is kept.
function Test-Ready([string]$Name, [string]$To, [string]$Version) {
  if (-not (Test-Path -LiteralPath (Join-Path $deps $To))) { return $false }
  $mark = Join-Path $ready $Name
  -not (Test-Path -LiteralPath $mark) -or [IO.File]::ReadAllText($mark) -ceq $Version
}
function Set-Ready([string]$Name, [string]$Version) { [IO.File]::WriteAllText((Join-Path $ready $Name), $Version) }
function Remove-Old([string]$Path) { if (Test-Path -LiteralPath $Path) { Remove-Item -Recurse -Force -LiteralPath $Path } }
# As a whole or not at all.
function Move-Into([string]$From, [string]$To) {
  Remove-Old (Join-Path $deps $To)
  New-Item -ItemType Directory -Force (Split-Path (Join-Path $deps $To)) | Out-Null
  Move-Item -LiteralPath $From (Join-Path $deps $To)
}

foreach ($a in $archives) { $a.Version = $a.Files.Hash -join ' ' }
$todo = @($archives | Where-Object { -not (Test-Ready $_.Name $_.To $_.Version) })
$todoParts = @($parts.Keys | Where-Object { -not (Test-Ready $_ $_ $apk.Hash) })
$todoInno = -not (Test-Ready 'innosetup' 'innosetup' $inno.Hash)
foreach ($s in $sources) { $s.Version = "$($s.Commit) $($s.Tree)".Trim() }
$todoSources = @($sources | Where-Object { -not (Test-Ready $_.Name "src\$($_.Name)" $_.Version) })
$missing = @($todo.Name) + $todoParts + @(if ($todoInno) { 'innosetup' }) + @($todoSources.Name) | Where-Object { $_ }
if (-not $missing) { 'everything is there'; exit 0 }
"to get: $($missing -join ', ')"
if ($List) { exit 0 }
New-Item -ItemType Directory -Force $downloads, $ready | Out-Null

# Several at once.
$files = @($todo | ForEach-Object { $_.Files }) + @(if ($todoParts) { $apk }) + @(if ($todoInno) { $inno }) | Where-Object { $_ }
$wanted = @($files | Where-Object { $p = Join-Path $downloads (Get-Leaf $_.Url); -not (Test-Path -LiteralPath $p) -or (Get-Sum $p) -cne $_.Hash })
if ($wanted) {
  $outputs = foreach ($f in $wanted) { '--output', (Join-Path $downloads "$(Get-Leaf $f.Url).part"), $f.Url }
  & "$env:SystemRoot\System32\curl.exe" --fail --location --silent --show-error --retry 3 --parallel @outputs
  if ($LASTEXITCODE) { throw 'a download failed' }
  foreach ($f in $wanted) {
    $path = Join-Path $downloads (Get-Leaf $f.Url)
    if ((Get-Sum "$path.part") -cne $f.Hash) { throw "$($f.Url) is not the expected file" }
    Move-Item -Force -LiteralPath "$path.part" $path
  }
}

$work = Join-Path $deps '.new'
Remove-Old $work
New-Item -ItemType Directory $work | Out-Null
foreach ($a in $todo) {
  "unpacking $($a.Name)"
  $new = Join-Path $work $a.Name
  New-Item -ItemType Directory $new | Out-Null
  foreach ($f in $a.Files) {
    $strip = if ($f.From -eq '.') { 0 } else { $f.From.Split('/').Count }
    & $tar -xf (Join-Path $downloads (Get-Leaf $f.Url)) -C $new --strip-components $strip $(if ($strip) { $f.From } else { '*' })
    if ($LASTEXITCODE) { throw "$($f.Url) cannot be unpacked" }
  }
  Move-Into $new $a.To
  Set-Ready $a.Name $a.Version
}
foreach ($name in $todoParts) {
  $new = Join-Path $work 'parts'
  New-Item -ItemType Directory -Force $new | Out-Null
  & $tar -xf (Join-Path $downloads (Get-Leaf $apk.Url)) -C $new --strip-components ($parts[$name].Split('/').Count - 1) $parts[$name]
  if ($LASTEXITCODE) { throw "no $name in $($apk.Url)" }
  Move-Into (Join-Path $new $parts[$name].Split('/')[-1]) $name
  Set-Ready $name $apk.Hash
}
if ($todoInno) {
  'unpacking innosetup'
  # Portable: it registers nothing. It does not go through junctions, which $Root may have: by way of TEMP.
  $new = Join-Path $env:TEMP "innosetup-$PID"
  $setup = Start-Process (Join-Path $downloads (Get-Leaf $inno.Url)) "/PORTABLE=1 /CURRENTUSER /VERYSILENT /SUPPRESSMSGBOXES /NORESTART `"/DIR=$new`"" -PassThru -Wait
  if ($setup.ExitCode -or -not (Test-Path "$new\ISCC.exe")) { throw 'Inno Setup cannot be unpacked' }
  Copy-Item -Recurse $new (Join-Path $work 'innosetup')
  Remove-Old $new
  Move-Into (Join-Path $work 'innosetup') 'innosetup'
  Set-Ready 'innosetup' $inno.Hash
}

$git = Join-Path $deps 'mingit\cmd\git.exe'
function Invoke-Git([string]$In, [string[]]$Words) {
  # Git reports its progress as errors.
  $ErrorActionPreference = 'Continue'
  & $git -C $In -c core.autocrlf=false -c core.longpaths=true @Words
  $ErrorActionPreference = 'Stop'
  if ($LASTEXITCODE) { throw "git $($Words[0]) failed for $In" }
}
foreach ($s in $todoSources) {
  "fetching $($s.Name)"
  $new = Join-Path $work $s.Name
  New-Item -ItemType Directory -Force $new | Out-Null
  Invoke-Git $new 'init', '-q'
  Invoke-Git $new 'fetch', '-q', '--depth', '1', $s.Url, $s.Commit
  Invoke-Git $new 'checkout', '-q', '--detach', 'FETCH_HEAD'
  if ($s.Tree) {
    Invoke-Git $new 'apply', '--index', '--whitespace=nowarn', (Join-Path $Root "third_party\$($s.Name)\$($s.Name).patch")
    if ((Invoke-Git $new 'write-tree') -cne $s.Tree) { throw "the patched sources of $($s.Name) are not the expected ones" }
  }
  Move-Into $new "src\$($s.Name)"
  Set-Ready $s.Name $s.Version
}
Remove-Old $work
'everything is there'
