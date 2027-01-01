<#
.SYNOPSIS
    Bootstraps all third-party dependencies and prebuilds static libjpeg-turbo and dav1d
    for MangaMeeyaX64 (llvm-mingw / MinGW-w64 x86_64 UCRT).

.PARAMETER RootDir
    Repository root directory (defaults to parent directory of scripts\).

.PARAMETER Force
    Re-download/extract existing third_party\<dep> directories and rebuild build_deps\*.a.
#>
[CmdletBinding()]
param(
    [string]$RootDir = '',
    [switch]$Force
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# 1. Resolve Root & Pinned Upstream Sources
if ([string]::IsNullOrWhiteSpace($RootDir)) {
    $RootDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
} else {
    $RootDir = (Resolve-Path -LiteralPath $RootDir).Path
}

$ThirdPartyDir = Join-Path $RootDir 'third_party'
$BuildDepsDir  = Join-Path $RootDir 'build_deps'
$DownloadDir   = Join-Path $BuildDepsDir '_downloads'
$ExtractTmpDir = Join-Path $BuildDepsDir '_extract_tmp'

# Exact pinned official releases (stb has no release tags, so it is pinned to an immutable commit SHA containing v2.34).
$Dependencies = @(
    @{ Name = 'zlib';          Version = '1.3.1';   Url = 'https://github.com/madler/zlib/archive/refs/tags/v1.3.1.tar.gz';                                                  Type = 'tar.gz'; Sha256 = '17E88863F3600672AB49182F217281B6FC4D3C762BDE361935E436A95214D05C' },
    @{ Name = 'libpng';        Version = '1.6.59';  Url = 'https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.59.tar.gz';                                             Type = 'tar.gz'; Sha256 = '2540302A1844AD2B2B501977ABECFA850F265F97B78F065A712AB4074A89F5B5' },
    @{ Name = 'libjpeg-turbo'; Version = '3.2.2';   Url = 'https://github.com/libjpeg-turbo/libjpeg-turbo/archive/refs/tags/3.2.2.tar.gz';                                   Type = 'tar.gz'; Sha256 = '4472C52069C5E42CEB073ECF56CFB88C832227C7E04A6D2B53FE32CD47C7E4D9' },
    @{ Name = 'libwebp';       Version = '1.6.0';   Url = 'https://github.com/webmproject/libwebp/archive/refs/tags/v1.6.0.tar.gz';                                          Type = 'tar.gz'; Sha256 = '93A852C2B3EFAFEE3723EFD4636DE855B46F9FE1EFDDD607E1F42F60FC8F2136' },
    @{ Name = 'lcms2';         Version = '2.20';    Url = 'https://github.com/mm2/Little-CMS/archive/refs/tags/lcms2.20.tar.gz';                                             Type = 'tar.gz'; Sha256 = '49908A4492FE7FC886517D636474BD953EBE698D38ECD3EE5862DFA308DD43AE' },
    @{ Name = 'libavif';       Version = '1.2.1';   Url = 'https://github.com/AOMediaCodec/libavif/archive/refs/tags/v1.2.1.tar.gz';                                         Type = 'tar.gz'; Sha256 = '9C859C7C12CCB0F407511BFE303E6A7247F5F6738F54852662C6DF8048DADDF4' },
    @{ Name = 'dav1d';         Version = '1.5.1';   Url = 'https://github.com/videolan/dav1d/archive/refs/tags/1.5.1.tar.gz';                                                Type = 'tar.gz'; Sha256 = 'FA635E2BDB25147B1384007C83E15DE44C589582BB3B9A53FC1579CB9D74B695' },
    @{ Name = 'stb';           Version = 'v2.34 (21866938dc82)'; Url = 'https://github.com/nothings/stb/archive/21866938dc8288aec83f31bb02e655a0d3847cd7.tar.gz';            Type = 'tar.gz'; Sha256 = '53ACAE7521C3456309E5CA44A738819040E2C458B1A8E808D2950ABBEA5E146C' },
    @{ Name = 'sqlite';        Version = '3.55.0';  Url = 'https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip';                                                     Type = 'zip';    Sha256 = 'C3408626159420E3096FF78825648787EB92E3E1250ECBAE1EA096CFEB1FD782' },
    @{ Name = '7zip';          Version = '26.06';   Url = 'https://github.com/ip7z/7zip/archive/refs/tags/26.06.tar.gz';                                                     Type = 'tar.gz'; Sha256 = '63BBF0EDE83E4286EC8A2905ED732A12ACC36DD4771984D870B054240CE761FA' }
)

function Write-Step {
    param([string]$Message)
    $ts = (Get-Date).ToString('HH:mm:ss')
    Write-Host "[$ts] $Message" -ForegroundColor Cyan
}

function Assert-LastExit {
    param([string]$What)
    if ($LASTEXITCODE -ne 0) {
        throw "$What failed with exit code $LASTEXITCODE"
    }
}

# 2. Toolchain Preflight Check
Write-Step "Checking required build tools on PATH (RootDir: $RootDir)..."

$ToolSpecs = @(
    @{ Cmd = 'cmake';   Winget = 'Kitware.CMake' },
    @{ Cmd = 'ninja';   Winget = 'Ninja-build.Ninja' },
    @{ Cmd = 'clang';   Winget = 'MartinStorsjo.LLVM-MinGW.UCRT' },
    @{ Cmd = 'clang++'; Winget = 'MartinStorsjo.LLVM-MinGW.UCRT' },
    @{ Cmd = 'nasm';    Winget = 'NASM.NASM' },
    @{ Cmd = 'meson';   Winget = 'mesonbuild.meson' }
)

$MissingTools = @()
$ToolPaths = @{}
foreach ($spec in $ToolSpecs) {
    $found = Get-Command $spec.Cmd -ErrorAction SilentlyContinue
    if (-not $found -and $spec.Cmd -eq 'nasm') {
        # WinGet's NASM.NASM installs here without always refreshing an already-open terminal PATH.
        $candidates = @(
            (Join-Path $env:LOCALAPPDATA 'bin\NASM\nasm.exe'),
            'C:\Program Files\NASM\nasm.exe'
        )
        foreach ($cand in $candidates) {
            if ($cand -and (Test-Path -LiteralPath $cand)) {
                $nasmDir = Split-Path -Parent $cand
                $env:PATH = "$nasmDir;$env:PATH"
                $found = Get-Command 'nasm' -ErrorAction SilentlyContinue
                Write-Step "Found nasm outside current PATH at '$cand'; added to process PATH."
                break
            }
        }
    }
    if (-not $found) {
        $MissingTools += $spec
    } else {
        $ToolPaths[$spec.Cmd] = $found.Source
    }
}

if ($MissingTools.Count -gt 0) {
    Write-Host ''
    Write-Host 'ERROR: Missing required build tool(s):' -ForegroundColor Red
    foreach ($m in $MissingTools) {
        Write-Host ("  - {0}" -f $m.Cmd) -ForegroundColor Red
    }
    Write-Host ''
    Write-Host 'Install the required toolchain via official winget packages (then open a new terminal):' -ForegroundColor Yellow
    $uniquePkgs = $ToolSpecs | ForEach-Object { $_.Winget } | Select-Object -Unique
    foreach ($pkg in $uniquePkgs) {
        Write-Host "  winget install --id $pkg -e"
    }
    exit 1
}

$CurlExe = (Get-Command 'curl.exe' -ErrorAction SilentlyContinue)
$TarExe  = (Get-Command 'tar.exe' -ErrorAction SilentlyContinue)
if (-not $TarExe) {
    throw "Built-in Windows tar.exe was not found on PATH."
}

New-Item -ItemType Directory -Force -Path $ThirdPartyDir | Out-Null
New-Item -ItemType Directory -Force -Path $BuildDepsDir  | Out-Null

# 3. Download & Extract Pinned Dependencies
Write-Step "Phase 1/3: Fetching pinned third_party/ sources..."

foreach ($dep in $Dependencies) {
    $destDir = Join-Path $ThirdPartyDir $dep.Name
    if ((Test-Path -LiteralPath $destDir) -and -not $Force) {
        Write-Step "  [SKIP] third_party/$($dep.Name) already exists (use -Force to replace)."
        continue
    }

    New-Item -ItemType Directory -Force -Path $DownloadDir | Out-Null
    $ext = if ($dep.Type -eq 'zip') { 'zip' } else { 'tar.gz' }
    $archivePath = Join-Path $DownloadDir ("$($dep.Name).$ext")
    if (Test-Path -LiteralPath $archivePath) {
        Remove-Item -LiteralPath $archivePath -Force
    }

    Write-Step "  [GET ] $($dep.Name) $($dep.Version) <- $($dep.Url)"
    if ($CurlExe) {
        & $CurlExe.Source -fSL --retry 3 --retry-delay 2 -o $archivePath $dep.Url
        Assert-LastExit "Download $($dep.Name)"
    } else {
        Invoke-WebRequest -Uri $dep.Url -OutFile $archivePath -UseBasicParsing
    }

    if (-not (Test-Path -LiteralPath $archivePath) -or (Get-Item -LiteralPath $archivePath).Length -eq 0) {
        throw "Downloaded archive for $($dep.Name) is missing or empty: $archivePath"
    }

    $actualHash = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash
    if ($actualHash -ne $dep.Sha256) {
        Remove-Item -LiteralPath $archivePath -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for $($dep.Name) ($($dep.Version)): expected $($dep.Sha256), got $actualHash"
    }
    Write-Step "  [HASH] $($dep.Name) SHA-256 verified ($($actualHash.Substring(0, 12))...)"

    if (Test-Path -LiteralPath $ExtractTmpDir) {
        Remove-Item -LiteralPath $ExtractTmpDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $ExtractTmpDir | Out-Null

    Write-Step "  [UNPK] $($dep.Name) -> third_party/$($dep.Name)"
    if ($dep.Type -eq 'zip') {
        Expand-Archive -LiteralPath $archivePath -DestinationPath $ExtractTmpDir -Force
    } else {
        & $TarExe.Source -xzf $archivePath -C $ExtractTmpDir
        Assert-LastExit "Extract $($dep.Name)"
    }

    # Unwrap single top-level archive folder (standard for GitHub & sqlite-amalgamation archives).
    $entries = @(Get-ChildItem -LiteralPath $ExtractTmpDir -Force)
    $srcRoot = if ($entries.Count -eq 1 -and $entries[0].PSIsContainer) {
        $entries[0].FullName
    } else {
        $ExtractTmpDir
    }

    if (Test-Path -LiteralPath $destDir) {
        Remove-Item -LiteralPath $destDir -Recurse -Force
    }
    Move-Item -LiteralPath $srcRoot -Destination $destDir
    if (Test-Path -LiteralPath $ExtractTmpDir) {
        Remove-Item -LiteralPath $ExtractTmpDir -Recurse -Force
    }
}

# Verify minimum expected files exist in third_party/ before compiling.
$SanityFiles = @(
    'zlib\zlib.h',
    'libpng\png.h',
    'libjpeg-turbo\CMakeLists.txt',
    'libwebp\CMakeLists.txt',
    'lcms2\CMakeLists.txt',
    'libavif\CMakeLists.txt',
    'dav1d\meson.build',
    'stb\stb_image.h',
    'sqlite\sqlite3.c',
    'sqlite\sqlite3.h',
    '7zip\CPP\7zip\Archive\IArchive.h'
)
foreach ($rel in $SanityFiles) {
    $full = Join-Path $ThirdPartyDir $rel
    if (-not (Test-Path -LiteralPath $full)) {
        throw "Expected dependency file missing after extraction: $full"
    }
}

# 4. Prebuild Static libjpeg-turbo (NASM SIMD)
$JpegSrcDir   = Join-Path $ThirdPartyDir 'libjpeg-turbo'
$JpegBuildDir = Join-Path $BuildDepsDir 'libjpeg-turbo'
$JpegLibPath  = Join-Path $JpegBuildDir 'libjpeg.a'

Write-Step "Phase 2/3: Building static libjpeg-turbo with NASM SIMD..."
if ((Test-Path -LiteralPath $JpegLibPath) -and -not $Force) {
    Write-Step "  [SKIP] build_deps/libjpeg-turbo/libjpeg.a already exists (use -Force to rebuild)."
} else {
    if ($Force -and (Test-Path -LiteralPath $JpegBuildDir)) {
        Remove-Item -LiteralPath $JpegBuildDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $JpegBuildDir | Out-Null

    $clangFwd = $ToolPaths['clang'].Replace('\', '/')
    $nasmFwd  = $ToolPaths['nasm'].Replace('\', '/')
    & $ToolPaths['cmake'] `
        -S $JpegSrcDir `
        -B $JpegBuildDir `
        -G Ninja `
        -DCMAKE_BUILD_TYPE=Release `
        "-DCMAKE_C_COMPILER=$clangFwd" `
        "-DCMAKE_ASM_NASM_COMPILER=$nasmFwd" `
        -DENABLE_SHARED=OFF `
        -DENABLE_STATIC=ON `
        -DWITH_SIMD=ON `
        -DWITH_TURBOJPEG=OFF
    Assert-LastExit 'CMake configure libjpeg-turbo'

    & $ToolPaths['cmake'] --build $JpegBuildDir --parallel --target jpeg-static
    Assert-LastExit 'CMake build libjpeg-turbo'

    if (-not (Test-Path -LiteralPath $JpegLibPath)) {
        throw "libjpeg-turbo build succeeded but expected archive is missing: $JpegLibPath"
    }
    Write-Step "  [OK  ] Built $JpegLibPath"
}

# 5. Prebuild Static dav1d (Meson + Ninja)
$Dav1dSrcDir   = Join-Path $ThirdPartyDir 'dav1d'
$Dav1dBuildDir = Join-Path $BuildDepsDir 'dav1d'
$Dav1dLibPath  = Join-Path $Dav1dBuildDir 'src\libdav1d.a'

Write-Step "Phase 3/3: Building static dav1d via Meson + Ninja..."
if ((Test-Path -LiteralPath $Dav1dLibPath) -and -not $Force) {
    Write-Step "  [SKIP] build_deps/dav1d/src/libdav1d.a already exists (use -Force to rebuild)."
} else {
    # Always wipe any partial dav1d build directory so interrupted runs self-heal without -Force.
    if (Test-Path -LiteralPath $Dav1dBuildDir) {
        Remove-Item -LiteralPath $Dav1dBuildDir -Recurse -Force
    }

    $prevCC = $env:CC
    $prevAR = $env:AR
    try {
        $mingwBin = Split-Path -Parent $ToolPaths['clang']
        $mingwGcc = Join-Path $mingwBin 'x86_64-w64-mingw32-gcc.exe'
        if (Test-Path -LiteralPath $mingwGcc) {
            $env:CC = $mingwGcc
        } else {
            $env:CC = $ToolPaths['clang']
        }
        $env:AR = $null

        & $ToolPaths['meson'] setup $Dav1dBuildDir $Dav1dSrcDir `
            '-Dbuildtype=release' `
            '-Ddefault_library=static' `
            '-Denable_tools=false' `
            '-Denable_tests=false' `
            '-Denable_examples=false' `
            '-Denable_docs=false' `
            '-Dbitdepths=8,16'
        Assert-LastExit 'Meson setup dav1d'

        & $ToolPaths['ninja'] -C $Dav1dBuildDir
        Assert-LastExit 'Ninja build dav1d'
    } finally {
        $env:CC = $prevCC
        $env:AR = $prevAR
    }

    if (-not (Test-Path -LiteralPath $Dav1dLibPath)) {
        throw "dav1d build succeeded but expected archive is missing: $Dav1dLibPath"
    }
    Write-Step "  [OK  ] Built $Dav1dLibPath"
}

# Clean up temporary download/extract caches to keep the workspace lean.
if (Test-Path -LiteralPath $DownloadDir) {
    Remove-Item -LiteralPath $DownloadDir -Recurse -Force
}
if (Test-Path -LiteralPath $ExtractTmpDir) {
    Remove-Item -LiteralPath $ExtractTmpDir -Recurse -Force
}

Write-Host ''
Write-Step 'Dependency bootstrap complete!'
Write-Host 'Next step — configure and build MangaMeeyaX64:' -ForegroundColor Green
Write-Host '  cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release'
Write-Host '  cmake --build build --parallel'
Write-Host ''
Write-Host 'Runtime note: 7z.dll (x64) is loaded dynamically at runtime from either:' -ForegroundColor Yellow
Write-Host '  1) the same directory as MangaMeeyaX64.exe, or' -ForegroundColor Yellow
Write-Host '  2) C:\Program Files\7-Zip\7z.dll' -ForegroundColor Yellow
