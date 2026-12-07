param([string]$inPath, [string]$outPath)
Add-Type -AssemblyName System.Drawing
$bytes = [System.IO.File]::ReadAllBytes($inPath)
$text = [System.Text.Encoding]::ASCII.GetString($bytes[0..60])
$m = [regex]::Match($text, 'P5\s+(\d+)\s+(\d+)\s+(\d+)\s')
$w = [int]$m.Groups[1].Value; $h = [int]$m.Groups[2].Value
$off = $m.Index + $m.Length
$bmp = New-Object System.Drawing.Bitmap($w, $h)
for ($y = 0; $y -lt $h; $y++) {
  for ($x = 0; $x -lt $w; $x++) {
    $g = $bytes[$off + $y * $w + $x]
    $bmp.SetPixel($x, $y, [System.Drawing.Color]::FromArgb($g, $g, $g))
  }
}
$bmp.Save($outPath, [System.Drawing.Imaging.ImageFormat]::Png)
Write-Host "OK $inPath -> $outPath ($w x $h)"
