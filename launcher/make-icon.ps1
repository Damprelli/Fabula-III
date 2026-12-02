# Renders the launcher icon (gold crown on a dark rounded tile) into
# Fable3Launcher\app.ico with 16..256 px images. Original artwork; same crown
# shape as CrownGeometry in App.xaml (viewbox 36x37).
Add-Type -AssemblyName System.Drawing
$sizes = 16, 24, 32, 48, 64, 128, 256
$pngs = @()
foreach ($s in $sizes) {
  $bmp = New-Object System.Drawing.Bitmap $s, $s
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.SmoothingMode = 'AntiAlias'
  $g.Clear([System.Drawing.Color]::Transparent)
  $r = [Math]::Max(2, $s * 0.18)
  $tile = New-Object System.Drawing.Drawing2D.GraphicsPath
  $d = 2 * $r
  $tile.AddArc(0, 0, $d, $d, 180, 90); $tile.AddArc($s - $d - 1, 0, $d, $d, 270, 90)
  $tile.AddArc($s - $d - 1, $s - $d - 1, $d, $d, 0, 90); $tile.AddArc(0, $s - $d - 1, $d, $d, 90, 90)
  $tile.CloseFigure()
  $bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush (New-Object System.Drawing.Point 0, 0), (New-Object System.Drawing.Point $s, $s), ([System.Drawing.Color]::FromArgb(255, 0x2A, 0x20, 0x16)), ([System.Drawing.Color]::FromArgb(255, 0x0F, 0x0C, 0x09))
  $g.FillPath($bg, $tile)
  if ($s -ge 32) {
    $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::FromArgb(140, 0xD4, 0xAF, 0x5A)), ([Math]::Max(1, $s / 64))
    $g.DrawPath($pen, $tile)
  }
  # Crown, scaled into the middle 64% of the tile.
  $k = $s * 0.64 / 37.0
  $ox = ($s - 36 * $k) / 2; $oy = ($s - 37 * $k) / 2
  function P($x, $y) { New-Object System.Drawing.PointF ([single]($ox + $x * $k)), ([single]($oy + $y * $k)) }
  $crown = [System.Drawing.PointF[]]@((P 3 30), (P 1 10), (P 10.5 18), (P 18 4), (P 25.5 18), (P 35 10), (P 33 30))
  $gold = New-Object System.Drawing.Drawing2D.LinearGradientBrush (P 0 4), (P 0 37), ([System.Drawing.Color]::FromArgb(255, 0xF3, 0xDF, 0xA2)), ([System.Drawing.Color]::FromArgb(255, 0x9C, 0x7A, 0x32))
  $g.FillPolygon($gold, $crown)
  $band = [System.Drawing.PointF[]]@((P 3 33), (P 33 33), (P 33 37), (P 3 37))
  $g.FillPolygon($gold, $band)
  $g.Dispose()
  $ms = New-Object System.IO.MemoryStream
  $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
  $pngs += , $ms.ToArray()
  $bmp.Dispose()
}
# ICO container with PNG-compressed entries.
$out = New-Object System.IO.MemoryStream
$w = New-Object System.IO.BinaryWriter $out
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
  $s = $sizes[$i]; $dim = if ($s -ge 256) { 0 } else { $s }
  $w.Write([byte]$dim); $w.Write([byte]$dim); $w.Write([byte]0); $w.Write([byte]0)
  $w.Write([uint16]1); $w.Write([uint16]32)
  $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$offset)
  $offset += $pngs[$i].Length
}
foreach ($p in $pngs) { $w.Write($p) }
$w.Flush()
[System.IO.File]::WriteAllBytes((Join-Path $PSScriptRoot "Fable3Launcher\app.ico"), $out.ToArray())
[System.IO.File]::WriteAllBytes((Join-Path $PSScriptRoot "Fable3Launcher\app-256.png"), $pngs[-1])
"icon written"
