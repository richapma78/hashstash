# Keeps the hub serving: this is what the "hashstash hub" logon task runs (set it
# up with autostart-hub.ps1). It starts the hub with start-hub.ps1, waits while it
# serves, and starts it again 30 s after it stops, until stop-hub.ps1 stops the task.
# Settings come from the environment, as for start-hub.ps1: HS_HUB_PORT,
# HS_HUB_DISCOVERY_PORT, HS_HUB_HOST, HS_HUB_NAME. Each restart is noted in hub-restarts.log.
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$journal = Join-Path $here 'hub-restarts.log'
function Write-Journal([string]$text) {
  Add-Content -LiteralPath $journal -Value ('{0:yyyy-MM-dd HH:mm:ss}  {1}' -f (Get-Date), $text) -Encoding utf8
}
function Get-HubServer {
  Get-CimInstance Win32_Process -Filter "Name='hshub.exe'" |
    Where-Object { $_.ExecutablePath -like "$here\bin\*" -and $_.CommandLine -match '\sserve\s' }
}
Write-Journal 'keeper started'
while ($true) {
  try {
    if (-not (Get-HubServer)) { & (Join-Path $here 'start-hub.ps1') -Direct | Out-Null; Write-Journal 'hub started' }
    foreach ($server in @(Get-HubServer)) { Wait-Process -Id $server.ProcessId -ErrorAction SilentlyContinue }
    $errors = Get-Content -LiteralPath (Join-Path $here 'hub-errors.log') -Tail 5 -ErrorAction SilentlyContinue
    Write-Journal ("hub stopped; starting it again in 30 s. Last errors: " + ($errors -join ' | '))
  } catch {
    Write-Journal ("hub did not start; trying again in 30 s: " + $_.Exception.Message)
  }
  Start-Sleep -Seconds 30
}
