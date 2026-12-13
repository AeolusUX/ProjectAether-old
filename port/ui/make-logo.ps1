# The setup screen's logo: assets/project-aether.png with the game's name under it.
#   powershell -ExecutionPolicy Bypass -File port/ui/make-logo.ps1 -Name "Chains of Olympus" [-Out FILE] [-Width 600] [-Font NAME]
param([string]$Name = "Chains of Olympus", [string]$Out = "$PSScriptRoot\logo.png", [int]$Width = 600, [string]$Font = "Palatino Linotype")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$art = New-Object Drawing.Bitmap "$PSScriptRoot\..\..\assets\project-aether.png"
$box = New-Object Drawing.Rectangle 150, 60, 1060, 576      # the artwork without its empty border
$band = 112                                                 # room for the name
$big = New-Object Drawing.Bitmap $box.Width, ($box.Height + $band), ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [Drawing.Graphics]::FromImage($big)
$g.SmoothingMode = 'AntiAlias'; $g.InterpolationMode = 'HighQualityBicubic'
$g.DrawImage($art, (New-Object Drawing.Rectangle 0, 0, $box.Width, $box.Height), $box, 'Pixel')
# the name in capitals, letter by letter for the wide spacing of the logo's "PROJECT"
$family = New-Object Drawing.FontFamily $Font
$style = if ($family.IsStyleAvailable('Bold')) { [Drawing.FontStyle]::Bold } else { [Drawing.FontStyle]::Regular }
$path = New-Object Drawing.Drawing2D.GraphicsPath
$x = 0.0
foreach ($ch in $Name.ToUpper().ToCharArray()) {
  if ($ch -eq ' ') { $x += 44; continue }
  $p = New-Object Drawing.Drawing2D.GraphicsPath
  $p.AddString([string]$ch, $family, [int]$style, 100, (New-Object Drawing.PointF 0, 0), [Drawing.StringFormat]::GenericTypographic)
  $b = $p.GetBounds()
  $m = New-Object Drawing.Drawing2D.Matrix; $m.Translate($x - $b.X, 0); $p.Transform($m)
  $path.AddPath($p, $false); $x += $b.Width + 15
}
$b = $path.GetBounds()
$scale = [Math]::Min(($box.Width * 0.86) / $b.Width, 62 / $b.Height)
$m = New-Object Drawing.Drawing2D.Matrix
$m.Translate(($box.Width - $b.Width * $scale) / 2, $box.Height + 22); $m.Scale($scale, $scale); $m.Translate(-$b.X, -$b.Y)
$path.Transform($m)
$b = $path.GetBounds()
$dark = New-Object Drawing.Pen ([Drawing.Color]::FromArgb(255, 34, 26, 40)), 11; $dark.LineJoin = 'Round'
$gold = New-Object Drawing.Pen ([Drawing.Color]::FromArgb(255, 176, 136, 78)), 5; $gold.LineJoin = 'Round'
$g.DrawPath($dark, $path); $g.DrawPath($gold, $path)
$fill = New-Object Drawing.Drawing2D.LinearGradientBrush (New-Object Drawing.RectangleF $b.X, ($b.Y - 1), $b.Width, ($b.Height + 2)), ([Drawing.Color]::White), ([Drawing.Color]::White), 90
$blend = New-Object Drawing.Drawing2D.ColorBlend 4
$blend.Colors = [Drawing.Color]::FromArgb(255, 250, 250, 255), [Drawing.Color]::FromArgb(255, 190, 205, 232), [Drawing.Color]::FromArgb(255, 150, 148, 205), [Drawing.Color]::FromArgb(255, 222, 218, 246)
$blend.Positions = 0.0, 0.45, 0.6, 1.0
$fill.InterpolationColors = $blend
$g.FillPath($fill, $path); $g.Dispose()
$h = [int]($big.Height * $Width / $big.Width)
$small = New-Object Drawing.Bitmap $Width, $h, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [Drawing.Graphics]::FromImage($small)
$g.InterpolationMode = 'HighQualityBicubic'; $g.PixelOffsetMode = 'HighQuality'
$g.DrawImage($big, (New-Object Drawing.Rectangle 0, 0, $Width, $h)); $g.Dispose()
$small.Save($Out); "$Out ${Width}x$h, $Font"
