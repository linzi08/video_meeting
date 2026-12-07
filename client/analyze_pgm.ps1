param([string]$inPath)
$bytes = [System.IO.File]::ReadAllBytes($inPath)
$text = [System.Text.Encoding]::ASCII.GetString($bytes[0..60])
$m = [regex]::Match($text, 'P5\s+(\d+)\s+(\d+)\s+(\d+)\s')
$w = [int]$m.Groups[1].Value; $h = [int]$m.Groups[2].Value
$off = $m.Index + $m.Length
function ColMean([int]$x, [int]$y0, [int]$y1, [byte[]]$b, [int]$o, [int]$w) {
  $s = 0.0; for ($y = $y0; $y -lt $y1; $y++) { $s += $b[$o + $y * $w + $x] }
  return $s / ($y1 - $y0)
}
# 1) 彩条区列剖面（y 240..340：文字之下，纯彩条）
Write-Host "== 列亮度剖面(y240-340) 每16px =="
$line = ""
for ($x = 0; $x -lt $w; $x += 16) { $line += ("{0,4}" -f [int](ColMean $x 240 340 $bytes $off $w)) }
Write-Host $line
# 2) 边缘检测（delta>10）
Write-Host "== 边缘位置(相邻16px均值差>10) =="
$prev = ColMean 0 240 340 $bytes $off $w
for ($x = 16; $x -lt $w; $x += 4) {
  $cur = ColMean $x 240 340 $bytes $off $w
  if ([Math]::Abs($cur - $prev) -gt 10) { Write-Host ("x={0}  {1:F0}->{2:F0}" -f $x, $prev, $cur) }
  $prev = $cur
}
# 3) 行剖面（x 60..200：黑条区，看有没有内容）
Write-Host "== 行亮度剖面(x60-200) 每20px =="
$line2 = ""
for ($y = 0; $y -lt $h; $y += 20) {
  $s = 0.0; for ($x = 60; $x -lt 200; $x += 4) { $s += $bytes[$off + $y * $w + $x] }
  $line2 += ("{0,4}" -f [int]($s / 35))
}
Write-Host $line2
