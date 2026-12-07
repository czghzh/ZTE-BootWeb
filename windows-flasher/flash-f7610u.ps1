# ZTE F7610U / F4610U 网页版 U-Boot (BootWeb) 一键刷机脚本（Windows PowerShell 版，免串口/免防火墙入站拦截）
$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$SupportDir = Join-Path $Here "support"
$RecvPort = 18089

# Fast C# CRC32 helper (PS 5.1 safe, ~20ms); falls back to pure-PS lookup table if Add-Type is blocked.
try {
    if (-not ('ZxF7610uCrc32' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
public static class ZxF7610uCrc32 {
    private static readonly uint[] Table = BuildTable();
    private static uint[] BuildTable() {
        uint[] t = new uint[256];
        for (uint i = 0; i < 256; i++) {
            uint c = i;
            for (int k = 0; k < 8; k++)
                c = ((c & 1u) != 0) ? ((c >> 1) ^ 3988292384u) : (c >> 1);
            t[i] = c;
        }
        return t;
    }
    public static string ComputeHex(byte[] data) {
        uint crc = 4294967295u;
        for (int i = 0; i < data.Length; i++)
            crc = (crc >> 8) ^ Table[(crc ^ data[i]) & 255u];
        crc ^= 4294967295u;
        return crc.ToString("x8");
    }
}
'@ -ErrorAction Stop | Out-Null
    }
} catch {}

$Script:Crc32Table = $null
function Get-Crc32Hex([byte[]]$Data) {
    if ('ZxF7610uCrc32' -as [type]) {
        return [ZxF7610uCrc32]::ComputeHex($Data)
    }
    if ($null -eq $Script:Crc32Table) {
        $tbl = New-Object uint32[] 256
        $poly = [uint32]3988292384
        for ($i = 0; $i -lt 256; $i++) {
            $c = [uint32]$i
            for ($k = 0; $k -lt 8; $k++) {
                if (($c -band [uint32]1) -ne 0) {
                    $c = [uint32](($c -shr 1) -bxor $poly)
                } else {
                    $c = [uint32]($c -shr 1)
                }
            }
            $tbl[$i] = $c
        }
        $Script:Crc32Table = $tbl
    }
    $crc = [uint32]4294967295
    $tblRef = $Script:Crc32Table
    foreach ($b in $Data) {
        $idx = [int](($crc -bxor [uint32]$b) -band [uint32]255)
        $crc = [uint32](($crc -shr 8) -bxor $tblRef[$idx])
    }
    $crc = [uint32]($crc -bxor [uint32]4294967295)
    return ("{0:x8}" -f $crc)
}

class TelnetClient {
    [System.Net.Sockets.TcpClient]$Tcp
    [System.Net.Sockets.NetworkStream]$Stream
    [string]$Buf = ""
    [int]$Seq = 1000

    TelnetClient([string]$HostIp, [int]$Port) {
        $this.Tcp = New-Object System.Net.Sockets.TcpClient
        $ar = $this.Tcp.BeginConnect($HostIp, $Port, $null, $null)
        if (-not $ar.AsyncWaitHandle.WaitOne(4000, $false)) {
            $this.Tcp.Close()
            throw "无法连接 Telnet $HostIp`:$Port"
        }
        $this.Tcp.EndConnect($ar)
        $this.Stream = $this.Tcp.GetStream()
        $this.Stream.ReadTimeout = 500
    }

    [void] Pump([int]$WaitMs) {
        $raw = New-Object byte[] 4096
        $deadline = [DateTime]::UtcNow.AddMilliseconds($WaitMs)
        while ([DateTime]::UtcNow -lt $deadline) {
            if ($this.Stream.DataAvailable) {
                $n = $this.Stream.Read($raw, 0, $raw.Length)
                if ($n -le 0) { break }
                $clean = New-Object System.Collections.Generic.List[byte]
                for ($i = 0; $i -lt $n; ) {
                    if ($raw[$i] -eq 255 -and ($i + 2) -lt $n) {
                        $cmd = $raw[$i + 1]; $opt = $raw[$i + 2]
                        if ($cmd -eq 251 -or $cmd -eq 252) {
                            $this.Stream.Write([byte[]]@(255, 254, $opt), 0, 3)
                        } elseif ($cmd -eq 253 -or $cmd -eq 254) {
                            $this.Stream.Write([byte[]]@(255, 252, $opt), 0, 3)
                        }
                        $i += 3
                    } else {
                        if ($raw[$i] -ne 0) { $clean.Add($raw[$i]) }
                        $i++
                    }
                }
                if ($clean.Count -gt 0) {
                    $this.Buf += [System.Text.Encoding]::UTF8.GetString($clean.ToArray())
                }
                break
            }
            Start-Sleep -Milliseconds 30
        }
    }

    [string] ReadUntil([string]$Pat, [int]$TimeoutMs) {
        $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMs)
        while ($this.Buf.IndexOf($Pat) -lt 0) {
            if ([DateTime]::UtcNow -ge $deadline) {
                $tmp = $this.Buf; $this.Buf = ""
                throw "等待 '$Pat' 超时。已有输出: $tmp"
            }
            $this.Pump(250)
        }
        $idx = $this.Buf.IndexOf($Pat) + $Pat.Length
        $res = $this.Buf.Substring(0, $idx)
        $this.Buf = $this.Buf.Substring($idx)
        return $res
    }

    [void] WriteLine([string]$Line) {
        $b = [System.Text.Encoding]::ASCII.GetBytes($Line + "`n")
        $this.Stream.Write($b, 0, $b.Length)
    }

    [void] Login([string]$User, [string]$Pass) {
        $null = $this.ReadUntil("ogin:", 8000)
        $this.WriteLine($User)
        $null = $this.ReadUntil("assword:", 8000)
        $this.WriteLine($Pass)
        $null = $this.ReadUntil("# ", 8000)
    }

    [hashtable] Exec([string]$Cmd, [int]$TimeoutMs) {
        $this.Seq++
        $tag = "$($this.Seq)"
        $begPat = "__BEG_${tag}__"
        $pat = "__DONE_${tag}__:"
        $this.WriteLine("echo __BEG_''${tag}__; ${Cmd}; _rc=`$?; echo __DONE_''${tag}__:`$_rc")
        $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMs)
        while ($true) {
            $di = $this.Buf.IndexOf($pat)
            if ($di -ge 0) {
                $afterDone = $di + $pat.Length
                if ($afterDone -lt $this.Buf.Length -and $this.Buf.IndexOfAny([char[]]@("`r", "`n"), $afterDone) -ge 0) {
                    break
                }
            }
            if ([DateTime]::UtcNow -ge $deadline) { throw "命令超时: $Cmd" }
            $this.Pump(250)
        }
        $idx = $this.Buf.IndexOf($pat)
        $bodyStart = 0
        $begIdx = $this.Buf.IndexOf($begPat)
        if ($begIdx -ge 0 -and $begIdx -lt $idx) {
            $bodyStart = $begIdx + $begPat.Length
            if ($bodyStart -lt $idx -and $this.Buf[$bodyStart] -eq "`r") { $bodyStart++ }
            if ($bodyStart -lt $idx -and $this.Buf[$bodyStart] -eq "`n") { $bodyStart++ }
        }
        $body = $this.Buf.Substring($bodyStart, $idx - $bodyStart)
        $this.Buf = $this.Buf.Substring($idx + $pat.Length)
        $tail = $this.ReadUntil("# ", 5000)
        $rc = 0
        if ($tail -match '^(\d+)') { $rc = [int]$matches[1] }
        return @{ Output = $body; Code = $rc }
    }

    [void] Close() {
        try { $this.Stream.Close(); $this.Tcp.Close() } catch {}
    }
}

function Get-HttpRoot([string]$HostIp) {
    try {
        $req = [System.Net.WebRequest]::Create("http://$HostIp/")
        $req.Timeout = 1500
        $resp = $req.GetResponse()
        $sr = New-Object System.IO.StreamReader($resp.GetResponseStream())
        $txt = $sr.ReadToEnd()
        $resp.Close()
        return $txt
    } catch { return "" }
}

function Test-BootWebUp([string]$HostIp) {
    $txt = Get-HttpRoot $HostIp
    return ($txt -match "BootWeb")
}

function Test-PonWrtUp([string]$HostIp) {
    $txt = Get-HttpRoot $HostIp
    return ($txt -match "luci|PonWrt") -and ($txt -notmatch "BootWeb")
}

function Push-FileOut([TelnetClient]$Tn, [string]$HostIp, [string]$RemoteName, [byte[]]$Data) {
    $crc = Get-Crc32Hex $Data
    $null = $Tn.Exec("killall zx_recv 2>/dev/null || true; ( /tmp/zx_recv $RecvPort /tmp/$RemoteName </dev/null >/dev/null 2>&1 & )", 8000)
    $tcp = $null
    for ($t = 0; $t -lt 25; $t++) {
        try {
            $cand = New-Object System.Net.Sockets.TcpClient
            $ar = $cand.BeginConnect($HostIp, $RecvPort, $null, $null)
            if ($ar.AsyncWaitHandle.WaitOne(300, $false)) {
                $cand.EndConnect($ar); $tcp = $cand; break
            }
            $cand.Close()
        } catch {}
        Start-Sleep -Milliseconds 100
    }
    if (-not $tcp) { throw "连接接收端口 ${HostIp}:${RecvPort} 失败" }
    $st = $tcp.GetStream()
    $off = 0
    while ($off -lt $Data.Length) {
        $chunk = [Math]::Min(65536, $Data.Length - $off)
        $st.Write($Data, $off, $chunk)
        $off += $chunk
    }
    $tcp.Client.Shutdown([System.Net.Sockets.SocketShutdown]::Send)
    $sr = New-Object System.IO.StreamReader($st)
    $reply = $sr.ReadToEnd().Trim()
    $tcp.Close()
    if ($reply -ne "$($Data.Length) $crc") {
        throw "传输 $RemoteName CRC32 校验失败! 期望 '$($Data.Length) $crc', 实际 '$reply'"
    }
    Write-Host ("  [OK] {0} ({1} 字节, CRC32={2})" -f $RemoteName, $Data.Length, $crc) -ForegroundColor Green
}

function Wait-BootWebReady([string]$HostIp) {
    Start-Sleep -Seconds 8
    $deadline = [DateTime]::UtcNow.AddSeconds(60)
    while ([DateTime]::UtcNow -lt $deadline) {
        if (Test-BootWebUp $HostIp) {
            Write-Host "`n[成功] BootWeb 网页恢复控制台已就绪: http://$HostIp/" -ForegroundColor Green
            Write-Host "请在打开的网页中选择 PonWrt 固件（*factory-ubi.bin 或 *sysupgrade.bin）上传刷入。" -ForegroundColor Cyan
            try { Start-Process "http://$HostIp/" } catch {}
            return
        }
        Start-Sleep -Milliseconds 1200
    }
    throw "等待 BootWeb 上线超时，请手动尝试在浏览器打开 http://$HostIp/"
}

Write-Host "==============================================================" -ForegroundColor Cyan
Write-Host "  ZTE F7610U / F4610U / F7610M0 网页版 U-Boot (BootWeb) 一键刷机脚本" -ForegroundColor Cyan
Write-Host "==============================================================" -ForegroundColor Cyan

$HostIp = Read-Host "光猫 IP (直接回车默认 192.168.1.1)"
if ([string]::IsNullOrWhiteSpace($HostIp)) { $HostIp = "192.168.1.1" }
$User = Read-Host "Telnet 用户名 (直接回车默认 root)"
if ([string]::IsNullOrWhiteSpace($User)) { $User = "root" }
$Pass = Read-Host "Telnet 密码 (直接回车默认 Zte521)"
if ([string]::IsNullOrWhiteSpace($Pass)) { $Pass = "Zte521" }

Write-Host "`n请选择操作:"
Write-Host "  [1] 一键刷入网页版 U-Boot (BootWeb) 并进入网页控制台"
Write-Host "  [2] 检测当前设备状态"
Write-Host "  [3] 从原厂系统重启进入 BootWeb 网页控制台"
$Choice = Read-Host "输入数字 (默认 1)"
if ([string]::IsNullOrWhiteSpace($Choice)) { $Choice = "1" }

if ($Choice -eq "2") {
    if (Test-BootWebUp $HostIp) {
        Write-Host "`n[状态] 设备当前已处于 BootWeb 网页恢复控制台 (http://$HostIp/)" -ForegroundColor Green
        exit 0
    }
    if (Test-PonWrtUp $HostIp) {
        Write-Host "`n[状态] 设备当前已运行在 PonWrt 系统 (http://$HostIp/)" -ForegroundColor Green
        Write-Host "提示：如需进入 BootWeb，可在 SSH 中执行 zte-boot bootweb && reboot，或按住 WiFi/LED 键插电。"
        exit 0
    }
    $tn = [TelnetClient]::new($HostIp, 23)
    $tn.Login($User, $Pass)
    $r1 = $tn.Exec("cat /proc/mtd", 8000)
    $tn.Close()
    Write-Host $r1.Output
    exit 0
}

if ($Choice -eq "3") {
    if (Test-BootWebUp $HostIp) {
        Write-Host "`n[状态] 设备当前已在 BootWeb (http://$HostIp/)" -ForegroundColor Green
        exit 0
    }
    $RecvB64 = ([System.IO.File]::ReadAllText((Join-Path $SupportDir "zx_recv.b64"))).Trim()
    $RecvBytes = [System.Convert]::FromBase64String($RecvB64)
    $tn = [TelnetClient]::new($HostIp, 23)
    $tn.Login($User, $Pass)
    $null = $tn.Exec("rm -f /tmp/zx_recv /upgtempfile/zx_recv && : > /tmp/zx_recv", 5000)
    for ($off = 0; $off -lt $RecvBytes.Length; $off += 96) {
        $chunk = [Math]::Min(96, $RecvBytes.Length - $off)
        $sb = New-Object System.Text.StringBuilder("printf '")
        for ($i = 0; $i -lt $chunk; $i++) {
            $b = $RecvBytes[$off + $i]
            if ($b -eq 37) { [void]$sb.Append("%%") }
            elseif ($b -ge 32 -and $b -le 126 -and $b -ne 39 -and $b -ne 92) { [void]$sb.Append([char]$b) }
            else { [void]$sb.AppendFormat("\x{0:x2}", $b) }
        }
        [void]$sb.Append("' >> /tmp/zx_recv")
        $r = $tn.Exec($sb.ToString(), 8000)
        if ($r.Code -ne 0) { $tn.Close(); throw "注入 zx_recv 失败" }
    }
    $null = $tn.Exec("chmod 755 /tmp/zx_recv && iptables -I INPUT -p tcp --dport $RecvPort -j ACCEPT 2>/dev/null || true", 8000)
    $ctlBytes = [System.IO.File]::ReadAllBytes((Join-Path $SupportDir "zx_bootweb_ctl"))
    Push-FileOut $tn $HostIp "zx_bootweb_ctl" $ctlBytes
    $st = $tn.Exec("chmod 755 /tmp/zx_bootweb_ctl && /tmp/zx_bootweb_ctl status", 8000)
    if ($st.Output -notmatch "bootweb: installed") {
        $null = $tn.Exec("rm -f /tmp/zx_recv /tmp/zx_bootweb_ctl /upgtempfile/zx_recv", 5000)
        $tn.Close(); throw "未检测到 BootWeb 引导，请先执行选项 [1] 刷入。"
    }
    $null = $tn.Exec("/tmp/zx_bootweb_ctl bootweb && rm -f /tmp/zx_recv /tmp/zx_bootweb_ctl /upgtempfile/zx_recv", 8000)
    Write-Host "正在重启进入 BootWeb 网页恢复控制台（约 20~25 秒）..."
    $tn.WriteLine("sync; reboot")
    Start-Sleep -Seconds 2
    $tn.Close()
    Wait-BootWebReady $HostIp
    exit 0
}

# Choice 1: BootWeb-only installation
if (Test-BootWebUp $HostIp) {
    Write-Host "`n[状态] 设备当前已在 BootWeb 网页恢复控制台 (http://$HostIp/)" -ForegroundColor Green
    try { Start-Process "http://$HostIp/" } catch {}
    exit 0
}

$RecvB64 = ([System.IO.File]::ReadAllText((Join-Path $SupportDir "zx_recv.b64"))).Trim()
$RecvBytes = [System.Convert]::FromBase64String($RecvB64)

$tn = [TelnetClient]::new($HostIp, 23)
$tn.Login($User, $Pass)
$mtd = $tn.Exec("cat /proc/mtd", 8000)
$isU = ($mtd.Output -match 'mtd1: 000e0000.*"u-boot"') -and ($mtd.Output -match 'mtd6: 00100000.*"middleware"') -and ($mtd.Output -match 'mtd8: 03000000.*"kernel2"')
$isM0 = ($mtd.Output -match 'mtd1: 000e0000.*"u-boot"') -and ($mtd.Output -match 'mtd6: 00100000.*"middle"') -and ($mtd.Output -match 'mtd7: 02300000.*"kernel1"') -and ($mtd.Output -match 'mtd8: 02300000.*"kernel2"')
if (-not ($isU -or $isM0)) {
    $tn.Close(); throw "安全校验失败：/proc/mtd 与 F7610U / F4610U / F7610M0 预期不符！`n$($mtd.Output)"
}
Write-Host "[1/3] 注入高速接收器 zx_recv..."
$null = $tn.Exec("rm -f /tmp/zx_recv /upgtempfile/zx_recv && : > /tmp/zx_recv", 5000)
for ($off = 0; $off -lt $RecvBytes.Length; $off += 96) {
    $chunk = [Math]::Min(96, $RecvBytes.Length - $off)
    $sb = New-Object System.Text.StringBuilder("printf '")
    for ($i = 0; $i -lt $chunk; $i++) {
        $b = $RecvBytes[$off + $i]
        if ($b -eq 37) { [void]$sb.Append("%%") }
        elseif ($b -ge 32 -and $b -le 126 -and $b -ne 39 -and $b -ne 92) { [void]$sb.Append([char]$b) }
        else { [void]$sb.AppendFormat("\x{0:x2}", $b) }
    }
    [void]$sb.Append("' >> /tmp/zx_recv")
    $r = $tn.Exec($sb.ToString(), 8000)
    if ($r.Code -ne 0) { $tn.Close(); throw "注入 zx_recv 失败" }
}
$null = $tn.Exec("chmod 755 /tmp/zx_recv && iptables -I INPUT -p tcp --dport $RecvPort -j ACCEPT 2>/dev/null || true", 8000)

Write-Host "[2/3] 推送 BootWeb 引导组件（带 CRC32 校验）并安装到 mtd6..."
foreach ($name in @("bootweb.uImage", "zx_bootweb_ctl")) {
    $bytes = [System.IO.File]::ReadAllBytes((Join-Path $SupportDir $name))
    Push-FileOut $tn $HostIp $name $bytes
}

$inst = $tn.Exec("chmod 755 /tmp/zx_bootweb_ctl && /tmp/zx_bootweb_ctl install /tmp/bootweb.uImage", 30000)
if ($inst.Code -ne 0) { $tn.Close(); throw "安装 BootWeb 失败:`n$($inst.Output)" }
$st = $tn.Exec("/tmp/zx_bootweb_ctl status", 8000)
Write-Host $st.Output
$null = $tn.Exec("rm -f /tmp/zx_recv /tmp/bootweb.uImage /tmp/zx_bootweb_ctl /upgtempfile/zx_recv", 5000)
if ($st.Output -notmatch "boot_mode: bootweb" -or $st.Output -notmatch "bootweb: installed") { $tn.Close(); throw "zx_bootweb_ctl status 校验异常" }

Write-Host "[3/3] 正在重启设备，约 20~25 秒后将自动进入 BootWeb 网页刷机台..."
$tn.WriteLine("sync; reboot")
Start-Sleep -Seconds 2
$tn.Close()

Wait-BootWebReady $HostIp
