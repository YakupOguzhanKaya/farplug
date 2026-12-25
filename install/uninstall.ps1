# Remove the farplug client from Windows, for the current user. The usbip-win2
# driver stays; remove it under Settings > Apps if you no longer need it.
#
#   irm https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/uninstall.ps1 | iex
#
# Devices are detached first. Saved servers and devices are kept unless you
# pass -Purge:
#
#   & ([scriptblock]::Create((irm https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/uninstall.ps1))) -Purge
#
# install-client.ps1 -Uninstall still works and does the same.
param([switch]$Purge)

$ErrorActionPreference = 'Stop'
# The progress bar makes Invoke-WebRequest many times slower on Windows PowerShell 5.
$ProgressPreference = 'SilentlyContinue'

$Dir = Join-Path $env:LOCALAPPDATA 'Programs\farplug'
$DataDir = Join-Path $env:LOCALAPPDATA 'farplug'
$StartMenuLink = Join-Path ([Environment]::GetFolderPath('Programs')) 'farplug.lnk'
$StartupLink = Join-Path ([Environment]::GetFolderPath('Startup')) 'farplug tray.lnk'

# Exit code of a console program, without PowerShell 5 turning its stderr
# into terminating errors under ErrorActionPreference=Stop.
function Invoke-Quiet([string]$Exe, [string[]]$Arguments) {
    (Start-Process -FilePath $Exe -ArgumentList $Arguments -Wait -PassThru -WindowStyle Hidden).ExitCode
}

function Stop-Farplug {
    Get-Process -Name farplug-gui, farplug -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($Dir, [StringComparison]::OrdinalIgnoreCase) } |
        Stop-Process -Force
    Start-Sleep -Milliseconds 500
}

function Set-UserPath([bool]$Present) {
    $path = [Environment]::GetEnvironmentVariable('Path', 'User')
    $parts = @(if ($path) { $path -split ';' | Where-Object { $_ -and $_ -ne $Dir } })
    if ($Present) { $parts += $Dir }
    [Environment]::SetEnvironmentVariable('Path', ($parts -join ';'), 'User')
}

if (-not (Test-Path $Dir) -and -not (Test-Path $StartMenuLink) -and -not (Test-Path $StartupLink)) {
    if ($Purge -and (Test-Path $DataDir)) {
        Remove-Item -Recurse -Force $DataDir
        Write-Host 'nothing installed; removed the saved servers and devices'
    } else {
        Write-Host 'nothing to remove: farplug is not installed for this user'
    }
    return
}

$cli = Join-Path $Dir 'farplug.exe'
if (Test-Path $cli) {
    # Let the agent detach cleanly before it is killed.
    try { Invoke-Quiet $cli @('detach', '--all') | Out-Null } catch { }
    Start-Sleep -Seconds 2
}
Stop-Farplug
Remove-Item -Force -ErrorAction SilentlyContinue $StartMenuLink, $StartupLink
Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $Dir
Set-UserPath $false

if ($Purge) {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $DataDir
    Write-Host 'farplug removed, with its saved servers and devices.'
} else {
    Write-Host 'farplug removed; kept its saved servers and devices (add -Purge to delete them).'
}
Write-Host 'usbip-win2 is still installed; remove it under Settings > Apps if you no longer need it.'
