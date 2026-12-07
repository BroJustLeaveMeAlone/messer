# Builds the Windows download: dist/messer-<version>-windows-x64.zip, its SHA-256,
# and the installers that go next to it in a release.
#   powershell -File tools\package.ps1            (run tools\toolchain.ps1 once first)
# Inside: bin\ (messer.exe and the native runtime), toolchain\ (gcc and NASM, so
# nothing else needs installing), lib\ (the standard library), docs, examples,
# the VS Code extension, install.ps1 and uninstall.ps1.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root

$dist = Join-Path $root "dist"
$toolchain = Join-Path $dist "toolchain"
if (-not (Test-Path "$toolchain\bin\gcc.exe")) { throw "no toolchain yet: run tools\toolchain.ps1 first" }

& mingw32-make | Out-Null
if ($LASTEXITCODE -ne 0) { throw "the build failed" }
$version = (& build\messer.exe version) -replace '[^0-9.]', ''
$name = "messer-$version-windows-x64"
$out = Join-Path $dist $name
& powershell -File editors\vscode\package.ps1 | Out-Null
$vsix = Get-ChildItem editors\vscode\*.vsix | Sort-Object LastWriteTime -Descending | Select-Object -First 1

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\bin", "$out\lib", "$out\docs", "$out\examples", "$out\editors" | Out-Null
Copy-Item build\messer.exe "$out\bin\"
Copy-Item build\native_rt*.o "$out\bin\"
Copy-Item build\messer_tls.o, build\libmesser_mbedtls.a "$out\bin\"  # TLS, for programs that use the network
Copy-Item build\sqlite3.o, build\messer_sqlite.o "$out\bin\"  # SQLite, for programs that use sqlite
Copy-Item $toolchain "$out\toolchain" -Recurse
New-Item -ItemType Directory -Force "$out\runtime" | Out-Null
Copy-Item runtime\messer_rt.h, runtime\messer_window.c, runtime\messer_window_mac.c, runtime\native_window.c, runtime\messer_wasi.mjs, runtime\messer_wasi_net.h "$out\runtime\"  # the runtime the C backend puts into every program
# crypto and SQLite as WebAssembly, for --wasm programs (make wasm-libs, or a release's build\wasm and build\wasm-mt)
foreach ($d in "wasm", "wasm-mt") { if (Test-Path "build\$d\messer_tls.o") { New-Item -ItemType Directory -Force "$out\bin\$d" | Out-Null; Copy-Item "build\$d\*.o", "build\$d\*.a" "$out\bin\$d\" } }
# only what the repository holds (not local scratch files next to the examples)
foreach ($f in git ls-files examples lib docs) {
    $dst = Join-Path $out ($f -replace "/", "\")
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    Copy-Item $f $dst
}
Copy-Item $vsix.FullName "$out\editors\"
Copy-Item assets\logo\messer.svg, assets\logo\messer-256.png, assets\logo\messer.ico "$out\"
Copy-Item tools\install\install.ps1, tools\install\uninstall.ps1 "$out\"
foreach ($f in "README.md", "CHANGELOG.md", "SECURITY.md", "LICENSE") { Copy-Item $f "$out\" }
New-Item -ItemType Directory -Force "$out\licenses" | Out-Null
Copy-Item runtime\vendor\mbedtls\LICENSE "$out\licenses\mbedtls.txt"  # inside every program that uses the network
Copy-Item runtime\vendor\sqlite\README.md "$out\licenses\sqlite.txt"  # SQLite is in the public domain

@"
Messer $version for Windows (x64)

Install (no administrator rights needed): right-click install.ps1 and choose
"Run with PowerShell", or in PowerShell in this folder:

    powershell -ExecutionPolicy Bypass -File install.ps1

That puts Messer in %LOCALAPPDATA%\Programs\Messer, adds it to your PATH and
installs the VS Code extension if you have VS Code. Then open a new terminal:

    messer run hello.msr

Everything Messer needs is included: the C compiler and NASM it uses to make
executables are in toolchain\ (free software; licenses in toolchain\licenses).

Uninstall: Settings > Apps > Messer, or run uninstall.ps1 in the install folder.
Docs: README.md, docs\GETTING_STARTED.md, docs\CHEATSHEET.md.
"@ | Set-Content "$out\INSTALL.txt" -Encoding utf8

$zip = "$out.zip"
if (Test-Path $zip) { Remove-Item $zip }
Get-ChildItem $out -Recurse -File | Where-Object IsReadOnly | ForEach-Object { $_.IsReadOnly = $false }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($out, $zip, [IO.Compression.CompressionLevel]::Optimal, $true)
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
"$hash  $name.zip" | Set-Content "$zip.sha256" -Encoding ascii
# the one-line installers are release files of their own
Copy-Item tools\install\install.ps1, tools\install\install.sh $dist
"built $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
"sha256 $hash"
