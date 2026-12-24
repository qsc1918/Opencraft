# copy_mingw_runtime.ps1 - 把 MinGW 构建的 opencraft.exe 依赖的非系统 DLL 拷到 exe 旁边
# 用法: powershell -File tools\copy_mingw_runtime.ps1 -ExePath build\opencraft.exe -CompilerDir C:\msys64\mingw64\bin
# 说明: 直接解析 PE 导入表并递归追踪依赖，不依赖 objdump/ldd；
#       只从构建目录和编译器目录里找得到才复制，系统 DLL 自然会跳过。
#       以后链接了新的 MinGW 运行库（libgomp、libatomic 等）也会自动跟上。

param(
    [Parameter(Mandatory=$true)][string]$ExePath,
    [Parameter(Mandatory=$true)][string]$CompilerDir
)

$ErrorActionPreference = 'Stop'

$exe = (Resolve-Path -LiteralPath $ExePath).Path
$exeDir = Split-Path $exe -Parent
$compilerRoot = (Resolve-Path -LiteralPath $CompilerDir).Path
$searchDirs = @($compilerRoot, $exeDir)

# 读取 PE32/PE32+ 的导入表，返回导入的 DLL 文件名列表。
function Get-ImportedDlls([string]$path) {
    $bytes = [IO.File]::ReadAllBytes($path)
    if ($bytes.Length -lt 0x40) { return @() }
    if ($bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) { return @() }
    $peOff = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOff -lt 0 -or $peOff + 24 -gt $bytes.Length) { return @() }
    if ($bytes[$peOff] -ne 0x50 -or $bytes[$peOff + 1] -ne 0x45) { return @() }
    $numSections = [BitConverter]::ToUInt16($bytes, $peOff + 6)
    $optSize = [BitConverter]::ToUInt16($bytes, $peOff + 20)
    $optOff = $peOff + 24
    if ($optOff + $optSize -gt $bytes.Length) { return @() }
    $magic = [BitConverter]::ToUInt16($bytes, $optOff)
    if ($magic -eq 0x20B) { $ddOff = $optOff + 112 }
    elseif ($magic -eq 0x10B) { $ddOff = $optOff + 96 }
    else { return @() }
    if ($ddOff + 16 -gt $bytes.Length) { return @() }
    $impRva = [BitConverter]::ToUInt32($bytes, $ddOff + 8)
    if ($impRva -eq 0) { return @() }

    $sections = @()
    $secOff = $optOff + $optSize
    for ($i = 0; $i -lt $numSections; $i++) {
        $o = $secOff + $i * 40
        if ($o + 40 -gt $bytes.Length) { break }
        $vsize = [BitConverter]::ToUInt32($bytes, $o + 8)
        $va = [BitConverter]::ToUInt32($bytes, $o + 12)
        $rawSize = [BitConverter]::ToUInt32($bytes, $o + 16)
        $rawPtr = [BitConverter]::ToUInt32($bytes, $o + 20)
        $size = [Math]::Max($vsize, $rawSize)
        if ($size -gt 0) {
            $sections += [pscustomobject]@{ Va = $va; Size = $size; Raw = $rawPtr }
        }
    }

    $rvaToOff = {
        param([uint32]$rva)
        foreach ($s in $sections) {
            if ($rva -ge $s.Va -and $rva -lt ($s.Va + $s.Size)) {
                return [int]($s.Raw + ($rva - $s.Va))
            }
        }
        return -1
    }

    $names = New-Object System.Collections.Generic.List[string]
    $off = & $rvaToOff $impRva
    while ($off -ge 0 -and $off + 20 -le $bytes.Length) {
        $nameRva = [BitConverter]::ToUInt32($bytes, $off + 12)
        if ($nameRva -eq 0) { break }
        $noff = & $rvaToOff $nameRva
        if ($noff -lt 0 -or $noff -ge $bytes.Length) { break }
        $end = $noff
        while ($end -lt $bytes.Length -and $bytes[$end] -ne 0) { $end++ }
        $name = [Text.Encoding]::ASCII.GetString($bytes, $noff, $end - $noff)
        if ($name) { $names.Add($name) }
        $off += 20
    }
    return $names.ToArray()
}

$seenPaths = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
$seenNames = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
$queue = New-Object 'System.Collections.Generic.Queue[string]'
[void]$seenPaths.Add($exe)
$queue.Enqueue($exe)

while ($queue.Count -gt 0) {
    $cur = $queue.Dequeue()
    foreach ($name in (Get-ImportedDlls $cur)) {
        if (-not $seenNames.Add($name)) { continue }
        $src = $null
        foreach ($dir in $searchDirs) {
            $cand = Join-Path $dir $name
            if (Test-Path -LiteralPath $cand -PathType Leaf) {
                $src = (Resolve-Path -LiteralPath $cand).Path
                break
            }
        }
        if (-not $src) { continue }   # 系统 DLL 不在搜索目录里，跳过
        $dst = Join-Path $exeDir $name
        $srcInfo = Get-Item -LiteralPath $src
        $needCopy = $true
        if (Test-Path -LiteralPath $dst) {
            $dstInfo = Get-Item -LiteralPath $dst
            if ($dstInfo.Length -eq $srcInfo.Length -and
                $dstInfo.LastWriteTimeUtc -eq $srcInfo.LastWriteTimeUtc) {
                $needCopy = $false
            }
        }
        if ($needCopy) {
            Copy-Item -LiteralPath $src -Destination $dst -Force
            Write-Host "复制 MinGW 运行库 $name"
        }
        if ($seenPaths.Add($dst)) { $queue.Enqueue($dst) }
    }
}