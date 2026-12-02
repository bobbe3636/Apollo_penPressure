# Is the SudoVDA virtual display driver installed and working, in the version next to this script?
#
# Exit code 0: exactly one SudoVDA device is present and started, with the driver version of the SudoVDA.inf in
# this folder, so install.bat leaves it alone. Anything else (no device, a problem code, disabled, another
# version, duplicates, or this check failing): 1, and install.bat reinstalls the driver.
#
# -WaitSeconds: keep checking that long for the device to start (after an install).
param([int]$WaitSeconds = 0)

$ErrorActionPreference = 'Stop'
try {
  $inf = Join-Path $PSScriptRoot 'SudoVDA.inf'
  $match = Select-String -Path $inf -Pattern '^\s*DriverVer\s*=\s*[^,]*,\s*([0-9][0-9.]*)' | Select-Object -First 1
  if (-not $match) {
    Write-Output 'SudoVDA check: no DriverVer in SudoVDA.inf'
    exit 1
  }
  $bundled = $match.Matches[0].Groups[1].Value

  $deadline = (Get-Date).AddSeconds($WaitSeconds)
  while ($true) {
    # -contains compares without case, as Windows does for hardware IDs
    $devices = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
      Where-Object { $_.HardwareID -contains 'ROOT\SudoMaker\SudoVDA' })

    if ($devices.Count -eq 0) {
      $state = 'no SudoVDA device'
    } elseif ($devices.Count -gt 1) {
      $state = "$($devices.Count) SudoVDA devices"
    } elseif ($devices[0].Status -ne 'OK') {
      $state = "the SudoVDA device isn't working (status $($devices[0].Status), problem $($devices[0].Problem))"
    } else {
      $installed = (Get-PnpDeviceProperty -InstanceId $devices[0].InstanceId -KeyName 'DEVPKEY_Device_DriverVersion').Data
      if ($installed -eq $bundled) {
        Write-Output "SudoVDA check: driver $installed installed and working"
        exit 0
      }
      $state = "driver $installed installed"
    }

    if ((Get-Date) -ge $deadline) {
      Write-Output "SudoVDA check: $state (this installer has $bundled)"
      exit 1
    }
    Start-Sleep -Seconds 1
  }
} catch {
  Write-Output "SudoVDA check failed: $($_.Exception.Message)"
  exit 1
}
