# Build KPM: src/kpm/*.c -> build/kpmbuild/prop_area_sync.kpm
#
# usage:
#   pwsh scripts/build_kpm.ps1
#   pwsh scripts/build_kpm.ps1 -clang "C:\path\to\clang.exe" -KpDir "C:\path\to\KernelPatch"
param(
    [string]$Out    = (Join-Path $PSScriptRoot '..\build\kpmbuild\prop_area_sync.kpm'),
    [string]$SrcDir = (Join-Path $PSScriptRoot '..\src\kpm'),
    [string]$KpDir  = (Join-Path $PSScriptRoot '..\build\KernelPatch'),
    [string]$clang  = ''
)

$ErrorActionPreference = 'Stop'

# 1. locate NDK clang
if (-not $clang -or -not (Test-Path $clang)) {
    $clang = 'D:\Android\AndroidStudioSDK\ndk\26.1.10909125\toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe'
}
if (-not (Test-Path $clang)) {
    $cand = Get-ChildItem 'D:\Android\AndroidStudioSDK\ndk' -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending |
        ForEach-Object { Join-Path $_.FullName 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe' } |
        Where-Object { Test-Path $_ } |
        Select-Object -First 1
    if ($cand) { $clang = $cand } else { throw 'NDK clang not found, use -clang' }
}

# 2. KernelPatch headers
if (-not (Test-Path $KpDir)) {
    $msg = 'KernelPatch source not found: ' + $KpDir
    $msg += [Environment]::NewLine + 'run: git clone --depth 1 https://github.com/bmax121/KernelPatch build/KernelPatch'
    throw $msg
}
$incs = @(
    "$KpDir\kernel\.",
    "$KpDir\kernel\include",
    "$KpDir\kernel\patch\include",
    "$KpDir\kernel\linux\include",
    "$KpDir\kernel\linux\arch\arm64\include",
    "$KpDir\kernel\linux\tools\arch\arm64\include"
) | Where-Object { Test-Path $_ } | ForEach-Object { "-I$_" }

$sources = @(
    'pa_kern.c',
    'pa_conf.c',
    'pa_image.c',
    'pa_prop.c',
    'pa_build.c',
    'pa_scan.c',
    'pa_main.c'
)

$dir = Split-Path $Out -Parent
$obj = Join-Path $dir 'obj'
New-Item -ItemType Directory -Force -Path $dir, $obj | Out-Null

$objs = @()
foreach ($s in $sources) {
    $o = Join-Path $obj ($s -replace '\.c$', '.o')
    & $clang --target=aarch64-none-elf -nostdinc -fno-pic -fno-PIC -fno-pie `
        -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables `
        -fno-exceptions -fno-builtin @incs -O2 -c -o $o (Join-Path $SrcDir $s)
    if ($LASTEXITCODE -ne 0) { throw ('compile failed: ' + $s) }
    $objs += $o
}

& $clang --target=aarch64-none-elf -nostdlib -r -o $Out @objs
if ($LASTEXITCODE -ne 0) { throw 'link failed' }

'{0}  {1} bytes  ({2} sources)' -f $Out, (Get-Item $Out).Length, $sources.Count
