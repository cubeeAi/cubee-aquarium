# Windows 开发机按需重新生成设备配网字模。只输出固定文案的 2 位覆盖率，不打包字体。
# 字模顺序对应 reef_setup_screen.cpp 的 Label，改动后应运行本脚本并提交产物。
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$main = Join-Path $PSScriptRoot '../esp-idf/main'
$source = Get-Content -LiteralPath (Join-Path $main 'reef_http.cpp') -Raw -Encoding UTF8
# 仅使用产品公开的配网热点信息，家庭 Wi-Fi 凭据始终留在设备 NVS 内。
$apName = [regex]::Match($source, 'kSsid\[\] = "([^"]+)"').Groups[1].Value
$apKey = [regex]::Match($source, 'kPassword\[\] = "([^"]+)"').Groups[1].Value
if (!$apName -or !$apKey) { throw '未找到固定的配网热点参数' }

function Get-SetupLabel([string]$Text, [int]$Pixels) {
    $image = [System.Drawing.Bitmap]::new(320, 160)
    $graphics = [System.Drawing.Graphics]::FromImage($image)
    $font = [System.Drawing.Font]::new('Noto Sans SC', $Pixels, 'Bold', 'Pixel')
    try {
        if ($font.Name -ne 'Noto Sans SC') { throw '请先安装 Noto Sans SC' }
        $graphics.Clear([System.Drawing.Color]::Black)
        $graphics.TextRenderingHint = 'AntiAliasGridFit'
        $graphics.DrawString($Text, $font, [System.Drawing.Brushes]::White, 1, 0)
        $l = 320; $r = 0; $t = 160; $b = 0
        for ($y=0; $y -lt [Math]::Min(160, $Pixels*2+6); ++$y) {
            for ($x=0; $x -lt 320; ++$x) {
                if ($image.GetPixel($x,$y).R -lt 43) { continue }
                $l=[Math]::Min($x,$l); $r=[Math]::Max($x,$r)
                $t=[Math]::Min($y,$t); $b=[Math]::Max($y,$b)
            }
        }
        $w=$r-$l+1; $h=$b-$t+1
        if ($w -le 0 -or $w -gt 220 -or $h -gt 100) { throw '配网页字号越界' }
        $bytes = [byte[]]::new(2 + $h * (($w+3) -shr 2))
        $bytes[0]=$w; $bytes[1]=$h
        # 每行独立对齐，渲染条带直接定位到所在行，无需解码整幅字模。
        for ($y=0; $y -lt $h; ++$y) {
            for ($x=0; $x -lt $w; ++$x) {
                $a = [int][Math]::Round($image.GetPixel($l+$x,$t+$y).R/85)
                $i = 2+$y*(($w+3) -shr 2)+($x -shr 2)
                $bytes[$i] = $bytes[$i] -bor ($a -shl (2*($x -band 3)))
            }
        }
        return ,$bytes
    } finally { $font.Dispose(); $graphics.Dispose(); $image.Dispose() }
}

$labels = @(
    Get-SetupLabel '设备配网' 20
    Get-SetupLabel '手机连接热点' 16
    Get-SetupLabel $apName 24
    Get-SetupLabel $apKey 19
    Get-SetupLabel '浏览器打开' 16
    Get-SetupLabel '192.168.4.1' 27
    Get-SetupLabel '再敲两下' 25
    Get-SetupLabel '再敲一下' 25
    Get-SetupLabel '停下取消' 16
    Get-SetupLabel '准备配网' 25
    Get-SetupLabel '正在连接' 25
    Get-SetupLabel '请稍候' 16
    Get-SetupLabel '配网成功' 25
    Get-SetupLabel '正在返回鱼缸' 16
    Get-SetupLabel '请重试' 20
    Get-SetupLabel '热点已开启' 13
    Get-SetupLabel '密码' 14
    foreach ($n in 0..9) { Get-SetupLabel "$n" 16 }
    foreach ($n in 1..2) { Get-SetupLabel "$n" 78 }
)
$blob = [System.Collections.Generic.List[byte]]::new()
$offset=2*$labels.Count
foreach ($label in $labels) {
    $blob.AddRange([BitConverter]::GetBytes([uint16]$offset))
    $offset+=$label.Length
}
foreach ($label in $labels) { $blob.AddRange([byte[]]$label) }
[IO.File]::WriteAllBytes((Join-Path $main 'assets/setup_text.bin'), $blob.ToArray())
Write-Output "setup_text.bin $($labels.Count) labels, $($blob.Count) bytes"
