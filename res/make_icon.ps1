# Generates res\replay.ico (all Windows icon sizes, PNG-compressed).
# Run:  powershell -ExecutionPolicy Bypass -File res\make_icon.ps1
Add-Type -AssemblyName System.Drawing
$ErrorActionPreference = 'Stop'

function New-RoundRect([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $p = New-Object Drawing.Drawing2D.GraphicsPath
    $d = 2 * $r
    $p.AddArc($x, $y, $d, $d, 180, 90); $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90); $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $p.CloseFigure(); return $p
}

function Draw-Icon([int]$s) {
    $bmp = New-Object Drawing.Bitmap $s, $s, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'; $g.PixelOffsetMode = 'HighQuality'; $g.Clear([Drawing.Color]::Transparent)

    # dark rounded tile
    $m = [math]::Max(0.5, $s * 0.03)
    $tile = New-RoundRect $m $m ($s - 2 * $m) ($s - 2 * $m) ($s * 0.22)
    $bg = New-Object Drawing.Drawing2D.LinearGradientBrush ([Drawing.PointF]::new(0, 0)), ([Drawing.PointF]::new(0, $s)), ([Drawing.Color]::FromArgb(255, 48, 48, 56)), ([Drawing.Color]::FromArgb(255, 18, 18, 22))
    $g.FillPath($bg, $tile)

    $c = $s / 2.0
    if ($s -ge 32) {
        # white "replay" arrow circling the dot
        $r = $s * 0.315; $wid = [math]::Max(1.5, $s * 0.075)
        $pen = New-Object Drawing.Pen ([Drawing.Color]::White), $wid
        $pen.StartCap = 'Round'
        $g.DrawArc($pen, [float]($c - $r), [float]($c - $r), [float](2 * $r), [float](2 * $r), -60, -270)
        # arrow head at the end of the arc (angle -330 = +30 deg), pointing along the turn
        $a = 30 * [math]::PI / 180
        $tip = [Drawing.PointF]::new($c + $r * [math]::Cos($a), $c + $r * [math]::Sin($a))
        $h = $s * 0.16
        $dir = $a - [math]::PI / 2  # tangent direction (counter-clockwise travel)
        $p1 = [Drawing.PointF]::new($tip.X + $h * [math]::Cos($dir + 0.0), $tip.Y + $h * [math]::Sin($dir + 0.0))
        $p2 = [Drawing.PointF]::new($tip.X - $h * 0.55 * [math]::Cos($a) , $tip.Y - $h * 0.55 * [math]::Sin($a))
        $p3 = [Drawing.PointF]::new($tip.X + $h * 0.55 * [math]::Cos($a) , $tip.Y + $h * 0.55 * [math]::Sin($a))
        $g.FillPolygon([Drawing.Brushes]::White, [Drawing.PointF[]]@($p1, $p2, $p3))
        $dot = $s * 0.17
    } else {
        # tiny sizes: just a white ring + red dot so it stays readable
        $r = $s * 0.34; $wid = [math]::Max(1.2, $s * 0.09)
        $pen = New-Object Drawing.Pen ([Drawing.Color]::White), $wid
        $g.DrawEllipse($pen, [float]($c - $r), [float]($c - $r), [float](2 * $r), [float](2 * $r))
        $dot = $s * 0.2
    }
    $red = New-Object Drawing.Drawing2D.LinearGradientBrush ([Drawing.PointF]::new(0, $c - $dot)), ([Drawing.PointF]::new(0, $c + $dot)), ([Drawing.Color]::FromArgb(255, 255, 82, 82)), ([Drawing.Color]::FromArgb(255, 214, 30, 40))
    $g.FillEllipse($red, [float]($c - $dot), [float]($c - $dot), [float](2 * $dot), [float](2 * $dot))
    $g.Dispose()
    return $bmp
}

$sizes = 16, 20, 24, 32, 40, 48, 64, 96, 128, 256
$pngs = foreach ($s in $sizes) {
    $b = Draw-Icon $s; $ms = New-Object IO.MemoryStream; $b.Save($ms, [Drawing.Imaging.ImageFormat]::Png); $b.Dispose(); , $ms.ToArray()
}
$out = Join-Path $PSScriptRoot 'replay.ico'
$fs = [IO.File]::Create($out); $w = New-Object IO.BinaryWriter $fs
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $s = $sizes[$i]; $len = $pngs[$i].Length
    $w.Write([byte]($(if ($s -ge 256) { 0 } else { $s }))); $w.Write([byte]($(if ($s -ge 256) { 0 } else { $s })))
    $w.Write([byte]0); $w.Write([byte]0); $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([uint32]$len); $w.Write([uint32]$offset); $offset += $len
}
foreach ($p in $pngs) { $w.Write($p) }
$w.Close()
# also a 256px preview for looking at
$prev = Draw-Icon 256; $prev.Save((Join-Path $PSScriptRoot 'icon_preview.png')); $prev.Dispose()
"wrote $out"
