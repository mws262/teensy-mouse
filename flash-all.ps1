param(
    [switch]$NoBuild,
    [switch]$PeerOnly,
    [switch]$LocalOnly,
    [int]$LocalNode = 0
)

$ErrorActionPreference = "Stop"
$ProjectDir = $PSScriptRoot
$TeensyPorts = "$env:LOCALAPPDATA\Arduino15\packages\teensy\tools\teensy-tools\1.62.0\teensy_ports.exe"

function Build-Node([int]$NodeId) {
    $cfgPath = Join-Path $ProjectDir "NodeConfig.h"
    $outDir  = Join-Path $ProjectDir "build\teensy$NodeId"
    $content = @"
#pragma once
// Set to 1 for Teensy 1 (Desktop / Master / Serial2 on Pins 7 & 8)
// Set to 2 for Teensy 2 (Laptop  / Peer   / Serial4 on Pins 16 & 17)
#define NODE_ID $NodeId
"@
    Set-Content -Path $cfgPath -Value $content -Encoding ASCII
    Write-Host "==> Compiling NODE_ID=$NodeId -> $outDir" -ForegroundColor Cyan
    & arduino-cli compile --warnings all --output-dir $outDir $ProjectDir
    if ($LASTEXITCODE -ne 0) { throw "Compile failed for NODE_ID=$NodeId" }
}

function Get-TeensyPort {
    $lines = & $TeensyPorts -L
    foreach ($line in $lines) {
        if ($line -match '^(usb:\S+)\s+(COM\d+)\s+') {
            return @{ Usb = $Matches[1]; Com = $Matches[2] }
        }
    }
    return $null
}

function Query-TeensyInfo([string]$ComPort) {
    $p = New-Object System.IO.Ports.SerialPort $ComPort, 115200
    $p.ReadTimeout = 500
    $p.WriteTimeout = 500
    $p.DtrEnable = $true
    $p.Open()
    try {
        Start-Sleep -Milliseconds 80
        $null = $p.ReadExisting()
        $p.Write("i")
        Start-Sleep -Milliseconds 120
        return $p.ReadExisting().Trim()
    } finally {
        $p.Close()
    }
}

function Parse-IntelHex([string]$HexPath) {
    $baseAddr = [uint32]0x60000000
    $upperAddr = [uint32]0
    $minAddr = [uint32]::MaxValue
    $maxAddr = [uint32]0
    $chunks = New-Object System.Collections.Generic.List[object]

    foreach ($rawLine in [System.IO.File]::ReadLines($HexPath)) {
        $line = $rawLine.Trim()
        if (-not $line.StartsWith(":")) { continue }
        $byteCount = [Convert]::ToInt32($line.Substring(1, 2), 16)
        $addr16    = [Convert]::ToUInt32($line.Substring(3, 4), 16)
        $recType   = [Convert]::ToInt32($line.Substring(7, 2), 16)

        if ($recType -eq 4) {
            $upperAddr = ([Convert]::ToUInt32($line.Substring(9, 4), 16)) -shl 16
        } elseif ($recType -eq 0 -and $byteCount -gt 0) {
            $absAddr = $upperAddr + $addr16
            if ($absAddr -lt $baseAddr -or $absAddr -ge ($baseAddr + 0x00100000)) {
                continue
            }
            $off = $absAddr - $baseAddr
            $bytes = New-Object byte[] $byteCount
            for ($i = 0; $i -lt $byteCount; $i++) {
                $bytes[$i] = [Convert]::ToByte($line.Substring(9 + $i * 2, 2), 16)
            }
            $chunks.Add(@{ Offset = $off; Bytes = $bytes })
            if ($off -lt $minAddr) { $minAddr = $off }
            if (($off + $byteCount) -gt $maxAddr) { $maxAddr = $off + $byteCount }
        } elseif ($recType -eq 1) {
            break
        }
    }

    if ($minAddr -ne 0 -or $maxAddr -lt 4096) {
        throw "Invalid Teensy 4.1 hex image ($HexPath): min=$minAddr max=$maxAddr"
    }

    $img = New-Object byte[] $maxAddr
    for ($i = 0; $i -lt $maxAddr; $i++) { $img[$i] = 0xFF }
    foreach ($c in $chunks) {
        [Array]::Copy($c.Bytes, 0, $img, [int]$c.Offset, $c.Bytes.Length)
    }

    # Verify Teensy 4.1 FCFB header ("FCFB" = 0x42464346 little-endian)
    $magic = [BitConverter]::ToUInt32($img, 0)
    if ($magic -ne 0x42464346) {
        throw ("Unexpected Teensy 4.1 FCFB magic: 0x{0:X8}" -f $magic)
    }
    return ,$img
}

function Compute-Crc32([byte[]]$Data) {
    $table = New-Object uint32[] 256
    for ($i = 0; $i -lt 256; $i++) {
        [uint32]$c = $i
        for ($b = 0; $b -lt 8; $b++) {
            if (($c -band 1) -ne 0) { $c = ($c -shr 1) -bxor ([uint32]"0xEDB88320") }
            else                    { $c = $c -shr 1 }
        }
        $table[$i] = $c
    }
    [uint32]$crc = [uint32]::MaxValue
    for ($i = 0; $i -lt $Data.Length; $i++) {
        $crc = $table[($crc -bxor $Data[$i]) -band 0xFF] -bxor ($crc -shr 8)
    }
    return ($crc -bxor [uint32]::MaxValue)
}

function Open-OtaPort([string]$ComPort) {
    $p = New-Object System.IO.Ports.SerialPort $ComPort, 115200
    $p.ReadTimeout = 2000
    $p.WriteTimeout = 2000
    $p.NewLine = "`n"
    $p.DtrEnable = $true
    $p.RtsEnable = $true
    $p.Open()
    Start-Sleep -Milliseconds 50
    $null = $p.ReadExisting()
    return $p
}

function Send-OtaLine([ref]$PortRef, [string]$ComPort, [string]$Line) {
    $bytes = [System.Text.Encoding]::ASCII.GetBytes($Line + "`n")
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            $PortRef.Value.BaseStream.Write($bytes, 0, $bytes.Length)
            $resp = $PortRef.Value.ReadLine().Trim()
            if (-not $resp.StartsWith("OK")) {
                throw "OTA command '$($Line.Substring(0, [Math]::Min(24, $Line.Length)))...' failed: $resp"
            }
            return $resp
        } catch {
            if ($attempt -eq 3 -or ($_.Exception.Message -like "OTA command *")) { throw }
            Write-Host ("    (USB CDC retry {0} at {1}...)" -f $attempt, $Line.Substring(0, [Math]::Min(12, $Line.Length))) -ForegroundColor DarkYellow
            try { $PortRef.Value.Close() } catch {}
            Start-Sleep -Milliseconds 150
            $PortRef.Value = Open-OtaPort $ComPort
        }
    }
}

function Flash-PeerOverUart([string]$ComPort, [string]$HexPath) {
    $img = Parse-IntelHex $HexPath
    $size = $img.Length
    $crc  = Compute-Crc32 $img
    Write-Host ("==> Streaming peer firmware ({0} bytes, CRC32=0x{1:X8}) via {2} -> UART..." -f $size, $crc, $ComPort) -ForegroundColor Cyan

    $p = Open-OtaPort $ComPort
    try {
        $null = Send-OtaLine ([ref]$p) $ComPort ("O:B:{0:X}:{1:X}" -f $size, $crc)

        $chunkSize = 32
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $lastPct = -1
        for ($off = 0; $off -lt $size; $off += $chunkSize) {
            $n = [Math]::Min($chunkSize, $size - $off)
            $hex = [BitConverter]::ToString($img, $off, $n).Replace("-", "")
            try {
                $null = Send-OtaLine ([ref]$p) $ComPort ("O:D:{0:X}:{1}" -f $off, $hex)
            } catch {
                throw ("Failed at offset 0x{0:X} ({0}/{1} bytes): {2}" -f $off, $size, $_.Exception.Message)
            }

            $pct = [int](($off + $n) * 100 / $size)
            if ($pct -ge $lastPct + 10 -or ($off + $n) -eq $size) {
                $lastPct = $pct
                Write-Host ("    {0,3}% ({1}/{2} bytes)" -f $pct, ($off + $n), $size)
            }
        }

        $commitResp = Send-OtaLine ([ref]$p) $ComPort ("O:C:{0:X}:{1:X}" -f $size, $crc)
        $sw.Stop()
        Write-Host ("==> Peer OTA committed ({0}) in {1:N2}s!" -f $commitResp, $sw.Elapsed.TotalSeconds) -ForegroundColor Green
    } finally {
        try { $p.Close() } catch {}
    }
}

# 1. Build both nodes unless -NoBuild
if (-not $NoBuild) {
    Build-Node 1
    Build-Node 2
}

# 2. Detect connected local Teensy
$port = Get-TeensyPort
if (-not $port) { throw "No Teensy 4.1 detected on USB." }

if ($LocalNode -eq 0) {
    $info = Query-TeensyInfo $port.Com
    if ($info -match 'Node=(\d)') {
        $LocalNode = [int]$Matches[1]
    } else {
        throw "Could not determine LocalNode from $($port.Com) (pass -LocalNode 1 or -LocalNode 2). Got: $info"
    }
}
$PeerNode = if ($LocalNode -eq 1) { 2 } else { 1 }
Write-Host "==> Detected local Teensy: NODE_ID=$LocalNode ($($port.Com) / $($port.Usb)); peer: NODE_ID=$PeerNode" -ForegroundColor Yellow

# 3. Flash local Teensy over USB
if (-not $PeerOnly) {
    $localDir = Join-Path $ProjectDir "build\teensy$LocalNode"
    Write-Host "==> Flashing local NODE_ID=$LocalNode via USB..." -ForegroundColor Cyan
    & arduino-cli upload --input-dir $localDir -p $port.Usb -l teensy --discovery-timeout 5s
    if ($LASTEXITCODE -ne 0) { throw "Local USB upload failed" }

    Write-Host "==> Waiting for local Teensy to reboot..."
    Start-Sleep -Seconds 2
    $port = $null
    for ($i = 0; $i -lt 15; $i++) {
        $port = Get-TeensyPort
        if ($port) { break }
        Start-Sleep -Milliseconds 300
    }
    if (-not $port) { throw "Local Teensy did not re-enumerate after flash." }
}

# 4. Flash peer Teensy over UART
if (-not $LocalOnly) {
    $peerHex = Join-Path $ProjectDir "build\teensy$PeerNode\teensy-mouse.ino.hex"
    Flash-PeerOverUart $port.Com $peerHex
    Start-Sleep -Milliseconds 2500
    $finalInfo = Query-TeensyInfo $port.Com
    Write-Host "==> Final status: $finalInfo" -ForegroundColor Green
}
