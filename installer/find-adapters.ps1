# Lists the RTL8812BU adapters plugged in, for setup-adapters.cmd. Changes nothing.
#   find-adapters.ps1        one line per adapter, in plain words
#   find-adapters.ps1 -Ids   their USB IDs only, one per line: 0x0bda 0xb812
# Exit code: 0 found; 1 none; 3 found, and at least one is built into this PC or carries its network connection
# right now (setting that one up would take the PC's Wi-Fi away); 9 could not look.
# The driver tool works by USB ID, so it cannot tell two devices with the same ID apart: hence the warning.
param([switch]$Ids, [string]$Match = 'VID_0BDA&PID_B812|VID_2357&PID_(0115|0116|012D|0138)')
$ErrorActionPreference = 'Stop'
try {
  $found = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match "^USB\\($Match)\\" })
  if (-not $found.Count) { exit 1 }
  $online = @()
  try { $online = @(Get-NetAdapter | Where-Object Status -eq 'Up' | ForEach-Object PnPDeviceID) } catch { }
  $care = $false
  $list = @()
  foreach ($d in $found) {
    $null = $d.InstanceId -match 'VID_([0-9A-F]{4})&PID_([0-9A-F]{4})'
    $v = $Matches[1]; $p = $Matches[2]
    $list += "0x$v 0x$p".ToLower()
    # Windows' own mark for a device that is part of the computer (a laptop's Wi-Fi card, say), not plugged in
    $inside = [bool](Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_InLocalMachineContainer').Data
    $net = $online -contains $d.InstanceId
    if ($inside -or $net) { $care = $true }
    if (-not $Ids) {
      $name = if ($d.FriendlyName) { $d.FriendlyName } else { 'RTL8812BU' }
      $note = if ($inside) { ' - BUILT INTO THIS PC' } elseif ($net) { ' - IN USE AS THIS PC''S WI-FI NOW' } else { '' }
      Write-Output "  $name (USB ID ${v}:$p)$note"
    }
  }
  if ($Ids) { $list | Sort-Object -Unique | Write-Output }
  if ($care) { exit 3 }
  exit 0
} catch { exit 9 }
