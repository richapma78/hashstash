# Sets up (or updates) an always-on hashstash hub from this build.
#
#   cmake -B build -G Ninja; cmake --build build      # build first
#   .\tools\install-hub.ps1                            # -> C:\Projects\hashstash-hub
#   .\tools\install-hub.ps1 -HubDir D:\hshub -NoStart
#   .\tools\install-hub.ps1 -Autostart                 # also start it whenever you log in
#
# The hub runs from copies of hshub.exe / hs.exe in <HubDir>\bin, so rebuilding
# hashstash never needs it stopped. Its data lives in <HubDir>\data and is kept
# when updating. LAN discovery and LocalSubnet firewall rules are enabled on start.
param(
  [string]$HubDir = "C:\Projects\hashstash-hub",
  [switch]$NoStart,
  [switch]$Autostart
)
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$build = Join-Path $repo "build"
foreach ($exe in "hshub.exe", "hs.exe") {
  if (-not (Test-Path (Join-Path $build $exe))) { throw "build\$exe not found: build hashstash first (cmake --build build)" }
}
New-Item -ItemType Directory -Force (Join-Path $HubDir "bin"), (Join-Path $HubDir "data") | Out-Null
Copy-Item (Get-ChildItem (Join-Path $repo "tools\hub\*.ps1")).FullName $HubDir -Force
$running = Get-CimInstance Win32_Process -Filter "Name='hshub.exe'" |
  Where-Object { $_.ExecutablePath -like "$HubDir\bin\*" -and $_.CommandLine -match '\sserve\s' }
if ($running) { & (Join-Path $HubDir "stop-hub.ps1") }
Copy-Item (Join-Path $build "hshub.exe"), (Join-Path $build "hs.exe") (Join-Path $HubDir "bin") -Force
Write-Output "hub installed in $HubDir (data kept in $HubDir\data)"
if ($Autostart) { & (Join-Path $HubDir "autostart-hub.ps1") }
if (-not $NoStart) { & (Join-Path $HubDir "start-hub.ps1") }
Write-Output "Add yourself as a person who can sign in to the pages:"
Write-Output "  $HubDir\bin\hshub.exe user add <your name> --root $HubDir\data"
