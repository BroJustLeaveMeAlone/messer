# Renders the Messer mark (assets/logo/messer.svg, and messer-small.svg for
# 32 px and less) to PNGs and a Windows .ico, with the same shapes as the SVGs.
#   powershell -File tools\logo.ps1
# Writes assets/logo/messer-<size>.png, assets/logo/messer.ico and
# editors/vscode/images/icon.png.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$out = Join-Path $root "assets\logo"

$teal = [System.Drawing.Color]::FromArgb(255, 0x0F, 0x76, 0x6E)
$amber = [System.Drawing.Color]::FromArgb(255, 0xFB, 0xBF, 0x24)

function New-Pen($color, [float]$width) {
    $p = New-Object System.Drawing.Pen($color, $width)
    $p.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $p.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $p.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
    return $p
}

# One image of the mark, size x size pixels (coordinates are the SVG's 0..120).
function Draw-Mark([int]$size) {
    $small = $size -le 32
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)
    $k = $size / 120.0
    $g.ScaleTransform($k, $k)
    $r = if ($small) { 22 } else { 26 }
    $d = 2 * $r
    $tile = New-Object System.Drawing.Drawing2D.GraphicsPath
    $tile.AddArc(0, 0, $d, $d, 180, 90)
    $tile.AddArc(120 - $d, 0, $d, $d, 270, 90)
    $tile.AddArc(120 - $d, 120 - $d, $d, $d, 0, 90)
    $tile.AddArc(0, 120 - $d, $d, $d, 90, 90)
    $tile.CloseFigure()
    $g.FillPath((New-Object System.Drawing.SolidBrush($teal)), $tile)
    if ($small) {
        $mem = New-Pen ([System.Drawing.Color]::White) 17
        $g.DrawLines($mem, [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF(40, 34)), (New-Object System.Drawing.PointF(88, 34)), (New-Object System.Drawing.PointF(88, 86)), (New-Object System.Drawing.PointF(54, 86))))
        $g.DrawLine($mem, 46, 34, 40, 58)
        $chev = New-Pen $amber 12
        $g.DrawLines($chev, [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF(20, 70)), (New-Object System.Drawing.PointF(34, 80)), (New-Object System.Drawing.PointF(20, 90))))
    } else {
        $mem = New-Pen ([System.Drawing.Color]::White) 11
        $g.DrawLines($mem, [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF(38, 38)), (New-Object System.Drawing.PointF(84, 38)), (New-Object System.Drawing.PointF(84, 84)), (New-Object System.Drawing.PointF(52, 84))))
        $g.DrawLine($mem, 44, 38, 39, 60)
        $chev = New-Pen $amber 7
        $g.DrawLines($chev, [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF(26, 70)), (New-Object System.Drawing.PointF(38, 78)), (New-Object System.Drawing.PointF(26, 86))))
    }
    $g.Dispose()
    return $bmp
}

$sizes = 16, 24, 32, 48, 64, 128, 256, 512
$pngs = @{}
foreach ($s in $sizes) {
    $bmp = Draw-Mark $s
    $file = Join-Path $out "messer-$s.png"
    $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    $pngs[$s] = [System.IO.File]::ReadAllBytes($file)
}

# .ico: PNG images inside (Windows Vista and later read them)
$icoSizes = 16, 24, 32, 48, 64, 128, 256
$ms = New-Object System.IO.MemoryStream
$w = New-Object System.IO.BinaryWriter($ms)
$w.Write([UInt16]0); $w.Write([UInt16]1); $w.Write([UInt16]$icoSizes.Count)
$offset = 6 + 16 * $icoSizes.Count
foreach ($s in $icoSizes) {
    $b = if ($s -ge 256) { 0 } else { $s }
    $w.Write([byte]$b); $w.Write([byte]$b); $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([UInt16]1); $w.Write([UInt16]32)
    $w.Write([UInt32]$pngs[$s].Length); $w.Write([UInt32]$offset)
    $offset += $pngs[$s].Length
}
foreach ($s in $icoSizes) { $w.Write($pngs[$s]) }
$w.Flush()
[System.IO.File]::WriteAllBytes((Join-Path $out "messer.ico"), $ms.ToArray())

$img = Join-Path $root "editors\vscode\images"
New-Item -ItemType Directory -Force $img | Out-Null
Copy-Item (Join-Path $out "messer-128.png") (Join-Path $img "icon.png") -Force
Copy-Item (Join-Path $root "assets\logo\messer-small.svg") (Join-Path $img "file-icon.svg") -Force
"rendered: $($sizes -join ', ') px, messer.ico, editors/vscode/images/icon.png"
