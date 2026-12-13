# Starts the installed hub with LAN discovery and LocalSubnet firewall rules.
# First LAN start may show Windows administrator consent for firewall setup.
# Optional defaults: HS_HUB_HOST, HS_HUB_NAME, HS_HUB_PORT, HS_HUB_DISCOVERY_PORT.
param(
  [string]$BindAddress,
  [string]$AdvertisedName,
  [ValidateRange(1,65535)][int]$Port = $(if ($env:HS_HUB_PORT) { [int]$env:HS_HUB_PORT } else { 7420 }),
  [ValidateRange(1,65535)][int]$DiscoveryPort = $(if ($env:HS_HUB_DISCOVERY_PORT) { [int]$env:HS_HUB_DISCOVERY_PORT } else { 7420 }),
  [switch]$NoDiscovery,
  [switch]$NoFirewall,
  [switch]$NoElevate,
  [switch]$AllowRemote
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (Get-Process hshub -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$here\bin\*" }) {
  Write-Output 'hub already running; restart it to apply changed settings'
  exit 0
}
$hubArguments = @('serve', '--root', ('"{0}"' -f (Join-Path $here 'data')), '--port', "$Port", '--discovery-port', "$DiscoveryPort")
foreach ($entry in @(@('--host', $BindAddress), @('--name', $AdvertisedName))) {
  if ($entry[1]) {
    if ($entry[1] -notmatch '^[a-zA-Z0-9.-]+$') { throw "Invalid $($entry[0]) value" }
    $hubArguments += $entry
  }
}
if ($NoDiscovery) { $hubArguments += '--no-discovery' }
if ($NoFirewall) { $hubArguments += '--no-firewall' }
if ($NoElevate) { $hubArguments += '--no-elevate' }
if ($AllowRemote) { $hubArguments += '--allow-remote' }
$hubProcess = Start-Process -FilePath "$here\bin\hshub.exe" -ArgumentList $hubArguments `
  -WorkingDirectory $here -WindowStyle Hidden -PassThru `
  -RedirectStandardOutput "$here\hub.log" -RedirectStandardError "$here\hub-errors.log"
$deadline = (Get-Date).AddSeconds(75)
do {
  Start-Sleep -Milliseconds 400
  $hubProcess.Refresh()
  if ($hubProcess.HasExited) {
    $failure = Get-Content -LiteralPath "$here\hub-errors.log" -Raw -ErrorAction SilentlyContinue
    throw "hub startup failed: $failure"
  }
  $listener = Get-NetTCPConnection -State Listen -LocalPort $Port -ErrorAction SilentlyContinue |
    Where-Object OwningProcess -EQ $hubProcess.Id
  if ($listener -and (Select-String -LiteralPath "$here\hub.log" -Pattern 'HTTP access:|HTTP remote clients:' -Quiet)) {
    Get-Content -LiteralPath "$here\hub.log"
    Write-Output 'On another LAN machine run: hs discover'
    exit 0
  }
} while ((Get-Date) -lt $deadline)
throw "hub startup has not completed; inspect $here\hub-errors.log and any pending Windows consent prompt"
