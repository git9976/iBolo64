# SPDX-License-Identifier: GPL-3.0-or-later
#
# From a fresh copy of the repository to the finished app: gets what is needed, builds everything,
# runs the tests and makes _build\package\iBolo64.zip and iBolo64-setup.exe.
# Needs Windows 10 or 11 for x64, nothing else. Run it through a short path: some tools stop at 260
# characters.
#
#   scripts/build-all.ps1 [-Root DIRECTORY]
param([string]$Root = (Split-Path -Parent $PSScriptRoot))
$ErrorActionPreference = 'Stop'

# Each in a process of its own: they set the environment for their compilers.
function Invoke-Step([string]$Script, [string[]]$Words) {
  $began = Get-Date
  "=== $Script"
  # Compilers report warnings and progress as errors.
  $ErrorActionPreference = 'Continue'
  & "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root "scripts\$Script") @Words
  $ErrorActionPreference = 'Stop'
  if ($LASTEXITCODE) { throw "$Script failed" }
  "=== $Script took $([int]((Get-Date) - $began).TotalSeconds) s"
}
Invoke-Step 'fetch-deps.ps1' '-Root', $Root
# The programs link to the graphics library, so it comes first.
Invoke-Step 'build-graphics.ps1' '-Root', $Root
Invoke-Step 'build-fwprep.ps1' '-Test'
Invoke-Step 'build-register.ps1'
Invoke-Step 'build-devagent.ps1'
Invoke-Step 'collect-licenses.ps1' '-Root', $Root
Invoke-Step 'package.ps1' '-Root', $Root
