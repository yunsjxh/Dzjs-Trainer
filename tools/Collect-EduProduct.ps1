# 采集某个电子教室产品的识别信息，用来给 EduProducts.h 加规则。
#
# 在目标机器上、教师端正在广播时运行，输出一份可直接粘贴的规则草稿。
# 只读取进程/服务/窗口信息，不修改系统，不需要管理员（服务列表建议管理员运行）。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File scripts\Collect-EduProduct.ps1
#   powershell -ExecutionPolicy Bypass -File scripts\Collect-EduProduct.ps1 -Output edu-report.txt

[CmdletBinding()]
param(
    [string]$Output = ''
)

$ErrorActionPreference = 'SilentlyContinue'
$lines = New-Object System.Collections.Generic.List[string]
function Add-Line([string]$text = '') { $lines.Add($text) }

Add-Line "Edu product collection report"
Add-Line ("generated: " + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss'))
Add-Line ("computer : " + $env:COMPUTERNAME)
Add-Line ''

# --- 可疑进程 ---------------------------------------------------------------
Add-Line '== candidate student processes =='
$keywords = 'student|agent|monitor|class|teach|edu|school|red|spider|gaka|veyon|seewo|lingbo|keyouda|jifang|assistant|guard|ghost|jfglzs|jfglzsp|jfglzsn|prozs|przs|zmserv'
Get-CimInstance Win32_Process | ForEach-Object {
    $name = $_.Name
    if ($name -notmatch $keywords) { return }
    $path = $_.ExecutablePath
    if (-not $path) { return }
    $file = Get-Item -LiteralPath $path
    $signer = (Get-AuthenticodeSignature -LiteralPath $path).SignerCertificate.Subject
    [pscustomobject]@{
        Name = $name
        Path = $path
        Company = $file.VersionInfo.CompanyName
        Product = $file.VersionInfo.ProductName
        Signer = $signer
    }
} | Sort-Object Name -Unique | Format-Table -AutoSize | Out-String -Width 240 | ForEach-Object { Add-Line $_ }

# --- 非微软服务 -------------------------------------------------------------
Add-Line '== non-Microsoft services =='
Get-CimInstance Win32_Service | Where-Object {
    $_.PathName -and $_.PathName -notmatch 'system32|SysWOW64'
} | Select-Object Name, DisplayName, State, StartMode, PathName |
    Sort-Object Name | Format-Table -AutoSize | Out-String -Width 240 | ForEach-Object { Add-Line $_ }

# --- 顶层窗口 ---------------------------------------------------------------
Add-Line '== top-level windows =='
Add-Type -TypeDefinition @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class WinEnum {
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr p);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr hWnd, StringBuilder s, int n);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr hWnd, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
}
"@
$rows = New-Object System.Collections.Generic.List[object]
[WinEnum]::EnumWindows({
    param($hWnd, $lParam)
    if (-not [WinEnum]::IsWindowVisible($hWnd)) { return $true }
    $title = New-Object System.Text.StringBuilder 256
    $cls = New-Object System.Text.StringBuilder 256
    [void][WinEnum]::GetWindowTextW($hWnd, $title, 256)
    [void][WinEnum]::GetClassNameW($hWnd, $cls, 256)
    $procId = [uint32]0
    [void][WinEnum]::GetWindowThreadProcessId($hWnd, [ref]$procId)
    $proc = Get-Process -Id $procId
    if ($proc) {
        $rows.Add([pscustomobject]@{ Process = $proc.ProcessName; Class = $cls.ToString(); Title = $title.ToString() })
    }
    return $true
}, [IntPtr]::Zero) | Out-Null
$rows | Where-Object { $_.Class -or $_.Title } | Sort-Object Process |
    Format-Table -AutoSize | Out-String -Width 240 | ForEach-Object { Add-Line $_ }

# --- 已安装程序 -------------------------------------------------------------
Add-Line '== installed programs matching keywords =='
$uninstallRoots = @(
    'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*',
    'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*',
    'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*'
)
Get-ItemProperty $uninstallRoots | Where-Object {
    $_.DisplayName -and $_.DisplayName -match '课堂|教学|机房|电子教室|class|teach|school|edu|veyon|spider|gaka'
} | Select-Object DisplayName, DisplayVersion, InstallLocation, Publisher |
    Sort-Object DisplayName | Format-Table -AutoSize | Out-String -Width 240 | ForEach-Object { Add-Line $_ }

# --- 规则草稿 ---------------------------------------------------------------
Add-Line '== rule draft =='
Add-Line 'static const EduProcessRule kProductRules[] = {'
Add-Line '    // { L"<exe>", L"<install dir fragment>" },'
Add-Line '};'
Add-Line ''
Add-Line 'Paste the process/path pairs above into DzjsTrainer/EduProducts.h and keep'
Add-Line 'the path fragment specific (install directory name, not "Program Files").'

$text = $lines -join [Environment]::NewLine
if ($Output) {
    $full = [IO.Path]::GetFullPath((Join-Path (Get-Location) $Output))
    [IO.File]::WriteAllText($full, $text, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host "written: $full"
}
else {
    Write-Output $text
}
