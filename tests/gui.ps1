# SPDX-License-Identifier: GPL-3.0-or-later
#
# The control window, kept hidden, against a session that runs a waiting guest program.
param([Parameter(Mandatory)][string]$Build)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace Test -Name User -MemberDefinition @"
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, IntPtr kind, IntPtr title);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr window, System.Text.StringBuilder name, int size);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
[DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr window, int id);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr window, System.Text.StringBuilder text, int size);
[DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr window);
[DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr window, uint message, IntPtr w, IntPtr l);
"@
$start = 100; $shot = 105; $sound = 118; $interface = 119; $graphics = 123; $rotate = 125; $close = 0x10; $command = 0x111; $key = 0x100
$base = Join-Path $Build 'gui-test'
if (Test-Path $base) { Remove-Item -Recurse -Force $base }
$root = Join-Path $base 'root'
New-Item -ItemType Directory (Join-Path $root 'dev') | Out-Null
Set-Content "$base\A b.ipa" 'x'
$env:IBOLO64_HOME = Join-Path $base 'home'
New-Item -ItemType Directory $env:IBOLO64_HOME | Out-Null
$language = Join-Path $env:IBOLO64_HOME 'window-language'
Set-Content $language 'en'
$script:bad = 0
function Wait-For([string]$Name, [scriptblock]$Holds) {
  for ($i = 0; $i -lt 60; ++$i) {
    if (& $Holds) { "ok $Name"; return }
    Start-Sleep -Milliseconds 100
  }
  ++$script:bad; "FAILED $Name"
}
function Find-Control {
  $script:window = [IntPtr]::Zero
  $name = New-Object Text.StringBuilder 200
  for ($w = [IntPtr]::Zero; ($w = [Test.User]::FindWindowExW([IntPtr]::Zero, $w, [IntPtr]::Zero, [IntPtr]::Zero)) -ne [IntPtr]::Zero;) {
    [uint32]$owner = 0
    $null = [Test.User]::GetWindowThreadProcessId($w, [ref]$owner)
    $null = [Test.User]::GetClassNameW($w, $name, 200)
    if ($owner -eq $gui.Id -and "$name" -like 'iBolo64Control*') { $script:window = $w; return $true }
  }
  $false
}
function Test-Enabled([int]$Id) { [Test.User]::IsWindowEnabled([Test.User]::GetDlgItem($window, $Id)) }
function Get-Title { $text = New-Object Text.StringBuilder 200; $null = [Test.User]::GetWindowTextW($window, $text, 200); "$text" }
$session = $null
$gui = Start-Process "$Build\ibolo64w.exe" "--root `"$root`"" -WindowStyle Hidden -PassThru
try {
  Wait-For 'window' { Find-Control }
  Wait-For 'not running: start, no screenshot' { (Test-Enabled $start) -and -not (Test-Enabled $shot) }
  Wait-For 'in English' { (Get-Title) -eq 'iBolo64 Control' }
  $script:asked = 0
  Wait-For 'another language' {
    # Again every second: other windows of the desktop can close the menu.
    if ($script:asked++ % 10 -eq 0 -and (Get-Content $language) -ne 'ko') {
      $null = [Test.User]::PostMessageW($window, $command, [IntPtr]$interface, [IntPtr]::Zero)
      foreach ($press in 0x26, 0x0D) { $null = [Test.User]::PostMessageW($window, $key, [IntPtr]$press, [IntPtr]::Zero) }  # up: the last one, Korean
    }
    (Get-Content $language) -eq 'ko' -and (Get-Title) -like 'iBolo64 ?*' -and (Get-Title) -ne 'iBolo64 Control'
  }
  $null = [Test.User]::PostMessageW($window, $command, [IntPtr]$sound, [IntPtr]::Zero)
  Wait-For 'sound off' { (Test-Path "$base\sound") -and (Get-Content "$base\sound") -eq 'off' }
  $null = [Test.User]::PostMessageW($window, $command, [IntPtr]$sound, [IntPtr]::Zero)
  Wait-For 'sound on' { -not (Get-Content "$base\sound" -ErrorAction SilentlyContinue) }
  $null = [Test.User]::PostMessageW($window, $command, [IntPtr]$graphics, [IntPtr]::Zero)
  Wait-For 'graphics off' { (Test-Path "$base\graphics") -and (Get-Content "$base\graphics") -eq 'off' }
  $null = [Test.User]::PostMessageW($window, $command, [IntPtr]$graphics, [IntPtr]::Zero)
  Wait-For 'graphics on' { -not (Get-Content "$base\graphics" -ErrorAction SilentlyContinue) }
  $session = Start-Process "$Build\ikernel.exe" "--no-window --root `"$root`" `"$Build\guest\waits`"" -WindowStyle Hidden -PassThru
  Wait-For 'running: screenshot, rotation' { (Test-Enabled $shot) -and (Test-Enabled $rotate) }
  $second = Start-Process "$Build\ibolo64w.exe" "--root `"$root`" `"$base\A b.ipa`"" -WindowStyle Hidden -PassThru
  if (-not $second.WaitForExit(5000)) { $second.Kill(); ++$bad; 'FAILED a second window' }
  Wait-For 'work is over' { Test-Enabled $shot }
  $session.Kill()
  Wait-For 'ended: no screenshot, no rotation' { -not (Test-Enabled $shot) -and -not (Test-Enabled $rotate) }
  $null = [Test.User]::PostMessageW($window, $close, [IntPtr]::Zero, [IntPtr]::Zero)
  Wait-For 'closes' { $gui.HasExited }
} finally { foreach ($p in $gui, $session) { if ($p -and -not $p.HasExited) { $p.Kill() } } }
exit [int]($bad -gt 0)