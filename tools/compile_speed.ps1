# How fast messer compiles: best-of-N wall times in milliseconds.
#   powershell -File tools/compile_speed.ps1 [-Messer build\messer.exe] [-Runs 5]
# Run it before and after a compiler change; the numbers should not go up.
param(
    [string]$Messer = "build\messer.exe",
    [int]$Runs = 5
)
$ErrorActionPreference = "Continue"   # warnings on stderr are not failures; exit codes are checked
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$tmp = Join-Path $root "build\speed"
New-Item -ItemType Directory -Force $tmp | Out-Null
$m = (Resolve-Path $Messer).Path
$env:MESSER_CACHE = "off"   # time the real work, not the build cache

function Measure-Best([string]$label, [int]$n, [scriptblock]$body) {
    $best = [double]::MaxValue
    for ($i = 0; $i -lt $n; $i++) {
        $t = [System.Diagnostics.Stopwatch]::StartNew()
        & $body
        if ($LASTEXITCODE -ne 0) { throw "$label failed (exit $LASTEXITCODE)" }
        $t.Stop()
        if ($t.Elapsed.TotalMilliseconds -lt $best) { $best = $t.Elapsed.TotalMilliseconds }
    }
    "{0,-44} {1,8:N0} ms" -f $label, $best
}

$programs = Get-ChildItem tests\programs\*.msr | ForEach-Object { $_.FullName }

& $m version
Measure-Best "emit-c compiler/ (36k lines, C)" $Runs { & $m emit-c compiler\messerc.msr -o "$tmp\c.c" }
Measure-Best "emit-c compiler/ --native (assembly)" $Runs { & $m emit-c compiler\messerc.msr --native -o "$tmp\n.asm" }
Measure-Best "emit-c every tests/programs file" ([Math]::Max(1, [int]($Runs / 2))) {
    foreach ($p in $programs) { & $m emit-c $p -o "$tmp\p.c" 2>$null | Out-Null }
    $global:LASTEXITCODE = 0
}
Measure-Best "build examples/tiny (C, gcc)" $Runs { & $m build examples\tiny\tiny.msr -o "$tmp\tiny_c.exe" }
Measure-Best "build examples/tiny --release (C, gcc)" $Runs { & $m build examples\tiny\tiny.msr --release -o "$tmp\tiny_r.exe" }
if ($env:PROCESSOR_ARCHITECTURE -eq "AMD64") {
    Measure-Best "build examples/tiny --native" $Runs { & $m build examples\tiny\tiny.msr --native -o "$tmp\tiny_n.exe" }
}
Measure-Best "build compiler/ --release (C, gcc)" 1 { & $m build compiler\messerc.msr --release -o "$tmp\self.exe" }
