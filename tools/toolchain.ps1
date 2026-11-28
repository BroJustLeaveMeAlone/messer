# Builds dist\toolchain: the C compiler (gcc), linker and NASM that the Windows
# download carries, so Messer works without installing anything else.
#   powershell -File tools\toolchain.ps1 [-Msys C:\msys64]
# Copies the files of the MSYS2 UCRT64 packages gcc needs (no docs, no
# translations, no C++/Fortran), keeping their layout so gcc finds its parts.
# gcc, binutils and NASM are free software: their licenses go in
# toolchain\licenses, and their sources are at https://packages.msys2.org.
param([string]$Msys = "C:\msys64")
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$out = Join-Path $root "dist\toolchain"
$pacman = Join-Path $Msys "usr\bin\pacman.exe"
if (-not (Test-Path $pacman)) { throw "MSYS2 not found at $Msys (pass -Msys)" }

$packages = "gcc", "gcc-libs", "binutils", "crt", "headers", "winpthreads", "libwinpthread",
    "windows-default-manifest", "gmp", "mpfr", "mpc", "isl", "zlib", "zstd",
    "libiconv", "gettext-runtime", "nasm" | ForEach-Object { "mingw-w64-ucrt-x86_64-$_" }

# what a C-only toolchain doesn't need
$skip = '^/ucrt64/(share/(doc|man|info|locale|gcc-\d|gdb|bash-completion)|include/c\+\+|lib/pkgconfig|lib/cmake|etc/)' +
    '|/(cc1plus|cc1obj|f951|g\+\+|c\+\+|x86_64-w64-mingw32-(g\+\+|c\+\+)|gfortran|lto-dump|gcov[^/]*|ndisasm|gprof|dlltool|windres|windmc|addr2line|elfedit|readelf|size|strings|c\+\+filt)(\.exe)?$' +
    '|/libstdc\+\+|/libsupc\+\+|/libgfortran|/libquadmath|/libssp\.a|/libgomp|/libatomic|/libasan|/libubsan|/libitm' +
    # link-time optimization and the plugin SDK (Messer uses neither); MIDL sources
    # (the linker plugin and lto-wrapper stay: gcc always loads them to link)
    '|/lto1\.exe$|/plugin/|\.idl$' +
    # the same gcc under other names, and archive tools for LTO
    '|/bin/(x86_64-w64-mingw32-gcc[^/]*|gcc-(ar|nm|ranlib)|cpp)\.exe$' +
    # Windows umbrella libraries (everything again, in one file): use the individual ones
    '|/lib/lib(onecore|onecoreuap|mincore|windowsapp|windowscoreheadless|nanosrv|wsmsvc)[^/]*\.a$|_apiset\.a$'

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
$n = 0
foreach ($p in $packages) {
    foreach ($line in & $pacman -Ql $p) {
        $rel = ($line -split " ", 2)[1]
        if ($rel.EndsWith("/") -or $rel -match $skip) { continue }
        $src = Join-Path $Msys ($rel -replace "/", "\")
        $dst = Join-Path $out ($rel -replace "^/ucrt64/", "" -replace "/", "\")
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dst)) | Out-Null
        [IO.File]::Copy($src, $dst, $true)
        $n++
    }
    $lic = Join-Path $Msys "ucrt64\share\licenses\$($p -replace 'mingw-w64-ucrt-x86_64-', '')"
    if (Test-Path $lic) { Copy-Item $lic (Join-Path $out "licenses\") -Recurse -Force }
}
# gcc's own programs (cc1, collect2, the assembler and linker it calls) need the
# DLLs in bin\. MSYS2 has bin\ on PATH; a plain PC doesn't, so each gets a copy.
$dlls = Get-ChildItem (Join-Path $out "bin\*.dll")
$homes = @(Get-ChildItem (Join-Path $out "lib\gcc\x86_64-w64-mingw32") -Directory | ForEach-Object FullName) +
    @(Join-Path $out "x86_64-w64-mingw32\bin")
foreach ($d in $homes) { Copy-Item $dlls.FullName $d }

@"
The C compiler (GCC), linker (GNU binutils), mingw-w64 runtime and NASM that
Messer uses to make executables, taken unchanged from the MSYS2 project's UCRT64
packages. They are free software under their own licenses (see this folder);
their sources are at https://packages.msys2.org and https://github.com/msys2/MINGW-packages.
Programs you build are yours: GCC's runtime library exception and the mingw-w64
runtime's licenses put no conditions on them.
"@ | Set-Content (Join-Path $out "licenses\README.txt") -Encoding utf8
$size = (Get-ChildItem $out -Recurse -File | Measure-Object Length -Sum).Sum
"toolchain: $n files, $([math]::Round($size / 1MB)) MB in $out"
