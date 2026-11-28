# Builds the download: dist/messer-<version>-windows-x64.zip (and its SHA-256).
#   powershell -File tools\package.ps1
# Inside: bin\messer.exe and the native runtime next to it, lib\ (the standard
# library), examples, docs, the VS Code extension, and install.ps1.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

$version = (Select-String -Path src\main.c -Pattern '#define MESSER_VERSION "([^"]+)"').Matches[0].Groups[1].Value
$name = "messer-$version-windows-x64"
$dist = Join-Path $root "dist"
$out = Join-Path $dist $name

& mingw32-make | Out-Null
if ($LASTEXITCODE -ne 0) { throw "the build failed" }
& powershell -File editors\vscode\package.ps1 | Out-Null
$vsix = Get-ChildItem editors\vscode\*.vsix | Sort-Object LastWriteTime -Descending | Select-Object -First 1

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\bin", "$out\lib", "$out\docs", "$out\examples", "$out\editors" | Out-Null
Copy-Item build\messer.exe "$out\bin\"
Copy-Item build\native_rt*.o "$out\bin\"
Copy-Item lib\*.msr "$out\lib\"
Copy-Item docs\*.md "$out\docs\"
Copy-Item examples\* "$out\examples\" -Recurse -Exclude *.exe, *.out
Copy-Item $vsix.FullName "$out\editors\"
Copy-Item assets\logo\messer.svg, assets\logo\messer-256.png "$out\"
foreach ($f in "README.md", "CHANGELOG.md", "SECURITY.md", "DESIGN.md", "LICENSE") {
    if (Test-Path $f) { Copy-Item $f "$out\" }
}

@"
Messer $version for Windows (x64)

1. Messer turns programs into C (or assembly) and needs gcc, plus NASM for
   --native. The easiest way: install MSYS2 from https://www.msys2.org, open
   its "UCRT64" shell and run
       pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-nasm
   then add C:\msys64\ucrt64\bin to your PATH.

2. In this folder run (PowerShell):
       powershell -ExecutionPolicy Bypass -File install.ps1
   It adds bin\ to your PATH and installs the VS Code extension if VS Code is
   there. Or do it by hand: add bin\ to PATH; in VS Code, Extensions > ... >
   Install from VSIX > editors\$($vsix.Name).

3. Open a new terminal:
       messer run examples\hello.msr

Docs: README.md, docs\CHEATSHEET.md. Security: SECURITY.md.
"@ | Set-Content "$out\INSTALL.txt" -Encoding utf8

@'
# Adds Messer's bin folder to your PATH (for your user) and installs the VS Code
# extension when VS Code is installed. Run it from the folder you unpacked.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $here "bin"
$path = [Environment]::GetEnvironmentVariable("Path", "User")
if (-not (($path -split ";") -contains $bin)) {
    [Environment]::SetEnvironmentVariable("Path", ($path.TrimEnd(";") + ";" + $bin).TrimStart(";"), "User")
    "Added $bin to your PATH (open a new terminal to use it)."
} else {
    "$bin is already on your PATH."
}
if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
    "Note: gcc isn't on your PATH yet; see INSTALL.txt step 1."
}
$code = Get-Command code -ErrorAction SilentlyContinue
$vsix = Get-ChildItem (Join-Path $here "editors\*.vsix") | Select-Object -First 1
if ($code -and $vsix) {
    & code --install-extension $vsix.FullName --force | Out-Null
    "Installed the VS Code extension. In VS Code set messer.compilerPath to:"
    "  " + (Join-Path $bin "messer.exe")
    "(or leave it empty: the extension finds messer on your PATH)."
}
'@ | Set-Content "$out\install.ps1" -Encoding utf8

$zip = "$out.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $out -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
"$hash  $name.zip" | Set-Content "$zip.sha256" -Encoding ascii
"built $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
"sha256 $hash"
