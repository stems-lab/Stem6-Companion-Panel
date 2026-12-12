param(
    [string]$ToolchainDir = "",
    [string]$OutDir = "build"
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

if ($ToolchainDir -ne "") {
    $gpp = Join-Path $ToolchainDir "g++.exe"
    $windres = Join-Path $ToolchainDir "windres.exe"
} else {
    $gppCmd = Get-Command g++ -ErrorAction SilentlyContinue
    $wrCmd  = Get-Command windres -ErrorAction SilentlyContinue
    $gpp = if ($gppCmd) { $gppCmd.Source } else { "" }
    $windres = if ($wrCmd) { $wrCmd.Source } else { "" }
}

if (-not $gpp -or -not (Test-Path -LiteralPath $gpp)) {
    Write-Error "未找到 g++.exe。请安装 MinGW-w64 / w64devkit 并加入 PATH，或使用: .\build.ps1 -ToolchainDir '你的\w64devkit\bin'"
    exit 1
}

$outAbs = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $root $OutDir }
New-Item -ItemType Directory -Force -Path $outAbs | Out-Null

$resObj = Join-Path $outAbs "app_res.o"
$useRes = $false
if ($windres -and (Test-Path -LiteralPath $windres)) {
    Write-Host "[1/2] Compiling resource icon (app.rc) ..."
    Push-Location (Join-Path $root "src")
    try {
        & $windres "app.rc" -O coff -o $resObj
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        $useRes = $true
    } finally {
        Pop-Location
    }
}

$exePath = Join-Path $outAbs "伴唱分轨.exe"
Write-Host "[2/2] Compiling native C++17 binary -> $exePath ..."

Push-Location $root
try {
    $argsList = @(
        "-O3", "-s", "-DNDEBUG", "-mwindows", "-municode", "-std=c++17",
        "-ffile-prefix-map=$root=.",
        "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN",
        "src\stft_native.cpp",
        "src\stem_engine.cpp",
        "src\main_ui.cpp"
    )
    if ($useRes) { $argsList += $resObj }
    $argsList += @(
        "-o", $exePath,
        "-static", "-static-libgcc", "-static-libstdc++",
        "-lgdiplus", "-lgdi32", "-luser32", "-lole32", "-lshell32",
        "-lcomdlg32", "-lmfplat", "-lmfreadwrite", "-lmfuuid",
        "-lpsapi", "-lwinmm", "-luuid", "-lpthread"
    )

    & $gpp @argsList
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
    Pop-Location
}

$sizeMB = [math]::Round(((Get-Item -LiteralPath $exePath).Length / 1MB), 2)
Write-Host "Build succeeded: $exePath ($sizeMB MB)"
