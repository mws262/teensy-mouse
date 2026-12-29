$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$csc = "C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
$dir = $PSScriptRoot
$out = Join-Path $dir "TeensyKmHelper.exe"
$manifest = Join-Path $dir "app.manifest"
$ico = Join-Path $dir "app.ico"
$src = Join-Path $dir "TeensyKmHelper.cs"

# Generate multi-resolution PNG-in-ICO matching the tray & taskbar monitor icon
function New-AppIconFile([string]$Path) {
    $sizes = @(16, 32, 48, 256)
    $pngBlobs = @()

    foreach ($sz in $sizes) {
        $bmp = New-Object System.Drawing.Bitmap($sz, $sz)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
        $g.Clear([System.Drawing.Color]::Transparent)

        $s = $sz / 32.0
        $b1 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(46, 108, 196))
        $b2 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(42, 152, 104))
        $border = New-Object System.Drawing.Pen([System.Drawing.Color]::White, [single]([Math]::Max(1.0, 1.5 * $s)))
        $arrow = New-Object System.Drawing.Pen([System.Drawing.Color]::Gold, [single]([Math]::Max(1.5, 2.2 * $s)))
        $arrow.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
        $arrow.EndCap = [System.Drawing.Drawing2D.LineCap]::Round

        # PC1 (Desktop, blue) & PC2 (Laptop, green)
        $g.FillRectangle($b1, [single](2*$s), [single](6*$s), [single](13*$s), [single](18*$s))
        $g.DrawRectangle($border, [single](2*$s), [single](6*$s), [single](13*$s), [single](18*$s))
        $g.FillRectangle($b2, [single](17*$s), [single](6*$s), [single](13*$s), [single](18*$s))
        $g.DrawRectangle($border, [single](17*$s), [single](6*$s), [single](13*$s), [single](18*$s))

        # Gold crossover arrow
        $g.DrawLine($arrow, [single](10*$s), [single](15*$s), [single](22*$s), [single](15*$s))
        $g.DrawLine($arrow, [single](19*$s), [single](11*$s), [single](23*$s), [single](15*$s))
        $g.DrawLine($arrow, [single](19*$s), [single](19*$s), [single](23*$s), [single](15*$s))

        $ms = New-Object System.IO.MemoryStream
        $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
        $pngBlobs += ,$ms.ToArray()

        $ms.Dispose(); $arrow.Dispose(); $border.Dispose(); $b2.Dispose(); $b1.Dispose(); $g.Dispose(); $bmp.Dispose()
    }

    $fs = [System.IO.File]::Create($Path)
    $bw = New-Object System.IO.BinaryWriter($fs)
    # ICONDIR header: reserved(0), type(1=ICO), count
    $bw.Write([uint16]0)
    $bw.Write([uint16]1)
    $bw.Write([uint16]$sizes.Count)

    $offset = 6 + (16 * $sizes.Count)
    for ($i = 0; $i -lt $sizes.Count; $i++) {
        $dim = if ($sizes[$i] -ge 256) { [byte]0 } else { [byte]$sizes[$i] }
        $blob = $pngBlobs[$i]
        $bw.Write($dim)              # Width
        $bw.Write($dim)              # Height
        $bw.Write([byte]0)           # Palette count
        $bw.Write([byte]0)           # Reserved
        $bw.Write([uint16]1)         # Color planes
        $bw.Write([uint16]32)        # Bits per pixel
        $bw.Write([uint32]$blob.Length)
        $bw.Write([uint32]$offset)
        $offset += $blob.Length
    }
    foreach ($blob in $pngBlobs) {
        $bw.Write($blob)
    }
    $bw.Close()
    $fs.Close()
}

New-AppIconFile $ico

& $csc `
    /nologo `
    /target:winexe `
    /optimize+ `
    "/out:$out" `
    "/win32manifest:$manifest" `
    "/win32icon:$ico" `
    /reference:System.Windows.Forms.dll `
    /reference:System.Drawing.dll `
    /reference:System.Management.dll `
    $src

if ($LASTEXITCODE -ne 0) { throw "C# compile failed" }
Write-Host "Built $out ($((Get-Item $out).Length) bytes) with embedded $ico" -ForegroundColor Green
