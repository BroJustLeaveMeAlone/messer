# Runs every benchmark in Messer (--release, with the C backend and the
# native backend), C (gcc -O2), JavaScript (Node) and Python, checks they all
# print the same result, and reports the best of 3 runs in milliseconds
# (Python: 1 run) and each one's peak memory (MB, working set).
#   powershell -File bench\run.ps1 [names...]
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Only)
$ErrorActionPreference = "Continue"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$messer = Join-Path $here "..\build\messer.exe"
$out = Join-Path $here "out"
New-Item -ItemType Directory -Force $out | Out-Null
$names = Get-ChildItem "$here\*.msr" | ForEach-Object { $_.BaseName } | Sort-Object
if ($Only) { $names = $names | Where-Object { $Only -contains $_ } }
$peak = "$out\peakmem.exe"
& gcc -O2 -o $peak "$here\peakmem.c" -lpsapi | Out-Null
$stats = "$out\stats.txt"

# best wall time (ms) and the peak memory (MB) of that run, plus the output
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
foreach ($n in $names) {
    & $messer build "$here\$n.msr" --release -o "$out\$n.msr.exe" | Out-Null
    & $messer build "$here\$n.msr" --release --native -o "$out\$n.nat.exe" | Out-Null
    & gcc -O2 -o "$out\$n.c.exe" "$here\$n.c" -lm | Out-Null
    $m = Best @("$out\$n.msr.exe")
    $v = Best @("$out\$n.nat.exe")
    $c = Best @("$out\$n.c.exe")
    $j = Best @("node", "$here\$n.js")
    $p = Best @("python", "$here\$n.py") 1
    $same = ($m[2] -eq $c[2]) -and ($m[2] -eq $v[2]) -and ($m[2] -eq $j[2]) -and ($m[2] -eq $p[2])
    $rows += [pscustomobject]@{ Benchmark = $n; Messer = $m[0]; Native = $v[0]; C = $c[0]; Node = $j[0]; Python = $p[0];
        "vs C" = "{0:N2}x" -f ($m[0] / [math]::Max($c[0], 1)); "Native vs C" = "{0:N2}x" -f ($v[0] / [math]::Max($c[0], 1));
        "MB Messer" = $m[1]; "MB Native" = $v[1]; "MB C" = $c[1]; "MB Node" = $j[1]; "MB Python" = $p[1];
        Output = $(if ($same) { "same" } else { "DIFFERENT: messer=$($m[2]) native=$($v[2]) c=$($c[2]) node=$($j[2]) py=$($p[2])" }) }
    Write-Host "$n done"
}
$rows | Format-Table -AutoSize | Out-String -Width 300
$rows | Export-Csv "$out\results.csv" -NoTypeInformation
