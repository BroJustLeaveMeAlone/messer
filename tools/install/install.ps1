# Installs Messer for the current user (no administrator rights needed).
#
# From the internet, in PowerShell:
#   irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex
# From an unpacked download: run this file from that folder.
#
# Puts Messer in %LOCALAPPDATA%\Programs\Messer, adds it to your PATH, installs
# the VS Code extension when VS Code is there, and adds Messer to Settings >
# Apps so it can be uninstalled from there (or run uninstall.ps1).
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
$repo = "BroJustLeaveMeAlone/messer"
$dest = Join-Path $env:LOCALAPPDATA "Programs\Messer"

function Say($text) { Write-Host "  $text" }

# 1. Where the files come from: this folder, or the latest release.
$here = if ($PSCommandPath) { Split-Path -Parent $PSCommandPath } else { $null }
$tmp = $null
if ($here -and (Test-Path (Join-Path $here "bin\messer.exe"))) {
    $src = $here
} else {
    Write-Host "Downloading Messer..."
    # The latest version: github.com/<repo>/releases/latest redirects to .../tag/v<version>
    # (no GitHub API, so no API rate limit).
    $req = [Net.HttpWebRequest]::Create("https://github.com/$repo/releases/latest")
    $req.AllowAutoRedirect = $false
    $req.UserAgent = "messer-installer"
    $res = $req.GetResponse()
    $location = $res.Headers["Location"]
    $res.Close()
    if ($location -notmatch "/tag/v([0-9][0-9A-Za-z.\-]*)$") { throw "couldn't find the latest Messer release" }
    $version = $Matches[1]
    $name = "messer-$version-windows-x64.zip"
    $base = "https://github.com/$repo/releases/download/v$version"
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ("messer-install-" + [guid]::NewGuid())
    New-Item -ItemType Directory $tmp | Out-Null
    $zip = Join-Path $tmp $name
    Invoke-WebRequest "$base/$name" -OutFile $zip -UseBasicParsing
    $sumFile = Join-Path $tmp "sum.txt"   # (served as bytes: read it as a file, as text)
    Invoke-WebRequest "$base/$name.sha256" -OutFile $sumFile -UseBasicParsing
    $want = ((Get-Content $sumFile -Raw).Trim() -split "\s+")[0].ToLower()
    $got = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    if ($want -ne $got) { throw "the download is damaged (its SHA-256 doesn't match); nothing was installed" }
    Say "checksum ok"
    Expand-Archive $zip $tmp
    $src = (Get-ChildItem $tmp -Directory | Select-Object -First 1).FullName
}

# 2. Copy into place (replacing an older version).
Write-Host "Installing Messer to $dest"
if ((Resolve-Path $src).Path.TrimEnd("\") -ne $dest.TrimEnd("\")) {
    if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
    New-Item -ItemType Directory -Force $dest | Out-Null
    Copy-Item (Join-Path $src "*") $dest -Recurse -Force
}
if ($tmp) { Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue }

# 3. PATH (for this user).
$bin = Join-Path $dest "bin"
$path = [Environment]::GetEnvironmentVariable("Path", "User")
if (-not (($path -split ";") -contains $bin)) {
    [Environment]::SetEnvironmentVariable("Path", (($path, $bin) -join ";").Trim(";"), "User")
    Say "added $bin to your PATH"
}
$env:Path = "$bin;$env:Path"

# 4. Settings > Apps entry, with the uninstaller.
$key = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Messer"
$version = (& (Join-Path $bin "messer.exe") version) -replace "[^0-9.]", ""
New-Item -Force $key | Out-Null
$props = @{
    DisplayName = "Messer"; DisplayVersion = $version; Publisher = "BroJustLeaveMeAlone"
    InstallLocation = $dest; DisplayIcon = (Join-Path $bin "messer.exe")
    UninstallString = "powershell -NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $dest 'uninstall.ps1')`""
    URLInfoAbout = "https://github.com/$repo"
}
foreach ($p in $props.Keys) { Set-ItemProperty $key $p $props[$p] }
Set-ItemProperty $key NoModify 1 -Type DWord
Set-ItemProperty $key NoRepair 1 -Type DWord

# 5. The VS Code extension.
$code = Get-Command code -ErrorAction SilentlyContinue
$vsix = Get-ChildItem (Join-Path $dest "editors\*.vsix") -ErrorAction SilentlyContinue | Select-Object -First 1
# (Windows PowerShell turns a program's warnings on stderr into errors under "Stop")
$ErrorActionPreference = "Continue"
if ($code -and $vsix) {
    & $code.Source --install-extension $vsix.FullName --force *> $null
    if ($LASTEXITCODE -eq 0) { Say "installed the VS Code extension" }
    else { Say "couldn't install the VS Code extension (install $($vsix.FullName) from VS Code)" }
}

# 6. Check it works.
$test = Join-Path ([IO.Path]::GetTempPath()) "messer-hello-$PID.msr"
'print("Messer works!")' | Set-Content $test -Encoding utf8
$out = & (Join-Path $bin "messer.exe") run $test 2>&1
Remove-Item $test -ErrorAction SilentlyContinue
Remove-Item ($test -replace "\.msr$", ".exe") -ErrorAction SilentlyContinue
if ("$out" -match "Messer works") { Say "test program: ok" } else { Say "test program failed: $out" }

Write-Host ""
Write-Host "Done. Open a new terminal and try:  messer run $dest\examples\hello.msr"
