# 从 Git Tag 推导 SemVer 2.0.0 软件版本（规则与 cmake/ResolveVersion.cmake 保持一致）。
param(
    [string]$Fallback = "1.4.4"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

$git = Get-Command git -ErrorAction SilentlyContinue
if ($git) {
    $desc = & git -C $root describe --tags --long --dirty --match "v[0-9]*.[0-9]*.[0-9]*" 2>$null
    if ($LASTEXITCODE -eq 0 -and $desc) {
        $dirty = $false
        if ($desc -match '^(.*)-dirty$') {
            $dirty = $true
            $desc = $Matches[1]
        }
        if ($desc -match '^(.+)-([0-9]+)-g([0-9a-fA-F]+)$') {
            $tagRaw = $Matches[1]
            $commits = [int]$Matches[2]
            $hash = $Matches[3]
            $tagVer = $tagRaw -replace '^[vV]', ''
            if ($tagVer -match '^([0-9]+)\.([0-9]+)\.([0-9]+)(-[0-9A-Za-z.-]+)?$') {
                $baseSemver = "$($Matches[1]).$($Matches[2]).$($Matches[3])$($Matches[4])"
                if ($commits -eq 0 -and -not $dirty) {
                    return $baseSemver
                }
                $meta = @()
                if ($commits -gt 0) { $meta += "$commits" }
                $meta += "g$hash"
                if ($dirty) { $meta += "dirty" }
                return "$baseSemver+$($meta -join '.')"
            }
        }
    }

    $sha = & git -C $root rev-parse --short HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $sha) {
        $st = & git -C $root status --porcelain 2>$null
        $dirtySuffix = if ($LASTEXITCODE -eq 0 -and $st) { ".dirty" } else { "" }
        return "$Fallback+g$sha$dirtySuffix"
    }
}

return "$Fallback+unknown"
