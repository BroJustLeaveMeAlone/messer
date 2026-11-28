# Library benchmarks: Messer's json / csv (written in Messer) against
# Python's json / csv (written in C). Best of 3 (Python too), ms and peak MB.
#   powershell -File bench\libs\run.ps1
$ErrorActionPreference = "Continue"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$messer = Join-Path $here "..\..\build\messer.exe"
$out = Join-Path $here "..\out"
New-Item -ItemType Directory -Force $out | Out-Null
$peak = "$out\peakmem.exe"
if (-not (Test-Path $peak)) { & gcc -O2 -o $peak "$here\..\peakmem.c" -lpsapi | Out-Null }
$stats = "$out\stats.txt"
function Best([string[]]$cmd, [int]$runs = 3) {
    $best = [double]::MaxValue; $mem = 0; $result = ""
    for ($i = 0; $i -lt $runs; $i++) {
        $result = (& $peak $stats @cmd 2>&1 | Out-String).Trim()
        $t, $kb = (Get-Content $stats).Split(" ")
        if ([double]$t -lt $best) { $best = [double]$t; $mem = [double]$kb / 1024 }
    }
    return @([math]::Round($best), [math]::Round($mem, 1), $result)
}
$rows = @()
foreach ($n in "json_parse", "json_dump", "csv_parse", "regex_search") {
    & $messer build "$here\$n.msr" --release -o "$out\$n.msr.exe" | Out-Null
    & $messer build "$here\$n.msr" --release --native -o "$out\$n.nat.exe" | Out-Null
    $m = Best @("$out\$n.msr.exe")
    $v = Best @("$out\$n.nat.exe")
    $p = Best @("python", "$here\$n.py")
    $rows += [pscustomobject]@{ Benchmark = $n; Messer = $m[0]; Native = $v[0]; Python = $p[0];
        "vs Python" = "{0:N2}x" -f ($m[0] / [math]::Max($p[0], 1));
        "MB Messer" = $m[1]; "MB Native" = $v[1]; "MB Python" = $p[1];
        Output = $(if ($m[2] -eq $p[2] -and $v[2] -eq $p[2]) { "same" } else { "DIFFERENT: messer=$($m[2]) native=$($v[2]) py=$($p[2])" }) }
}
$rows | Format-Table -AutoSize | Out-String -Width 250
