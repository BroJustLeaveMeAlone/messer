# Removes Messer: its folder, its PATH entry, its Settings > Apps entry and
# the VS Code extension. Your own .msr files are not touched.
$ErrorActionPreference = "Continue"
$dest = Split-Path -Parent $PSCommandPath
$bin = Join-Path $dest "bin"

$path = [Environment]::GetEnvironmentVariable("Path", "User")
$keep = ($path -split ";") | Where-Object { $_ -and $_ -ne $bin }
[Environment]::SetEnvironmentVariable("Path", ($keep -join ";"), "User")

Remove-Item -Recurse -Force "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Messer" -ErrorAction SilentlyContinue

$code = Get-Command code -ErrorAction SilentlyContinue
if ($code) { & $code.Source --uninstall-extension messer-lang.messer *> $null }

# the folder holds this script: delete it once the script has exited
Start-Process cmd -ArgumentList "/c timeout /t 2 > nul & rmdir /s /q `"$dest`"" -WindowStyle Hidden
Write-Host "Messer has been removed."
