# Runs every benchmark in Messer (--release), C (gcc -O2), Python and
# JavaScript (Node), checks they print the same result, and reports the best
# of 3 runs in milliseconds.  Usage:  powershell -File bench\run.ps1 [names...]
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Only)
$ErrorActionPreference = "Continue"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$messer = Join-Path $here "..\build\messer.exe"
$out = Join-Path $here "out"
New-Item -ItemType Directory -Force $out | Out-Null
$names = Get-ChildItem "$here\*.msr" | ForEach-Object { $_.BaseName } | Sort-Object
if ($Only) { $names = $names | Where-Object { $Only -contains $_ } }

function Best([scriptblock]$cmd, [int]$runs = 3) {
    $best = [double]::MaxValue; $result = ""
    for ($i = 0; $i -lt $runs; $i++) {
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $result = (& $cmd 2>&1 | Out-String).Trim()
        $sw.Stop()
        if ($sw.Elapsed.TotalMilliseconds -lt $best) { $best = $sw.Elapsed.TotalMilliseconds }
    }
    return @([math]::Round($best), $result)
}

$rows = @()
foreach ($n in $names) {
    & $messer build "$here\$n.msr" --release -o "$out\$n.msr.exe" | Out-Null
    & gcc -O2 -o "$out\$n.c.exe" "$here\$n.c" -lm | Out-Null
    $m = Best { & "$out\$n.msr.exe" }
    $c = Best { & "$out\$n.c.exe" }
    $j = Best { & node "$here\$n.js" }
    $p = Best { & python "$here\$n.py" } 1
    $same = ($m[1] -eq $c[1]) -and ($m[1] -eq $j[1]) -and ($m[1] -eq $p[1])
    $rows += [pscustomobject]@{ Benchmark = $n; Messer = $m[0]; C = $c[0]; Node = $j[0]; Python = $p[0];
        "vs C" = "{0:N2}x" -f ($m[0] / [math]::Max($c[0], 1)); "vs Python" = "{0:N0}x faster" -f ($p[0] / [math]::Max($m[0], 1));
        Output = $(if ($same) { "same" } else { "DIFFERENT: messer=$($m[1]) c=$($c[1]) node=$($j[1]) py=$($p[1])" }) }
    Write-Host "$n done"
}
$rows | Format-Table -AutoSize | Out-String -Width 250