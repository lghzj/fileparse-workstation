param(
    [string]$QtPrefix = $env:QT_PREFIX,
    [string]$Generator = "Ninja",
    [string]$BuildType = "Release",
    [switch]$SkipPython
)

$ErrorActionPreference = "Stop"

# Pinned portable Python runtime for the local parse plugin chain. The
# workstation starts parser plugins in a separate Python process, so the
# package must ship an interpreter for target machines without Python.
$PythonVersion = "3.11.18"
$PythonReleaseTag = "20261201"
$PythonArchiveSha256 = "d43c7fd5ee3382cc92cdc4f7de18d075f9d8354565a7d47b2ca8d83ae0750e0d"
$PyodbcVersion = "5.5.0"
$PyodbcWheelSha256 = "4daa866e9e417b47179bb5c480767e126917e2388d60375781d1a6a0f71d4221"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$ProjectDir = Resolve-Path (Join-Path $ScriptDir "../..")
$BuildDir = Join-Path $ProjectDir "build-windows"
$PackageRoot = Join-Path $ProjectDir "dist/windows"
$StageDir = Join-Path $PackageRoot "NetStarWorkstation"
$ArchivePath = Join-Path $PackageRoot "NetStarWorkstation-windows-x64.zip"

if (-not $QtPrefix) {
    $qtBin = Get-Command windeployqt -ErrorAction SilentlyContinue
    if ($qtBin) {
        $QtPrefix = Split-Path -Parent (Split-Path -Parent $qtBin.Source)
    }
}

if (-not $QtPrefix) {
    throw "QtPrefix is required. Pass -QtPrefix C:\Qt\6.x.x\msvc2022_64 or set QT_PREFIX."
}

function Get-PinnedFile {
    param(
        [string]$Url,
        [string]$TargetPath,
        [string]$Sha256
    )

    if (Test-Path $TargetPath) {
        $existing = (Get-FileHash -Path $TargetPath -Algorithm SHA256).Hash.ToLower()
        if ($existing -eq $Sha256) {
            return
        }
        Remove-Item $TargetPath -Force
    }

    Write-Host "Downloading $Url"
    Invoke-WebRequest -Uri $Url -OutFile $TargetPath -UseBasicParsing
    $actual = (Get-FileHash -Path $TargetPath -Algorithm SHA256).Hash.ToLower()
    if ($actual -ne $Sha256) {
        Remove-Item $TargetPath -Force
        throw "Checksum mismatch for ${Url}: expected $Sha256, got $actual"
    }
}

$RequiredVcRuntimeDlls = @(
    "vcruntime140.dll",
    "vcruntime140_1.dll",
    "msvcp140.dll"
)

function Resolve-VcRuntimeDir {
    $candidates = New-Object System.Collections.Generic.List[string]

    if ($env:VCToolsRedistDir) {
        $candidates.Add((Join-Path $env:VCToolsRedistDir "x64\Microsoft.VC143.CRT"))
    }

    $vsRoots = @()
    if ($env:ProgramFiles) {
        $vsRoots += (Join-Path $env:ProgramFiles "Microsoft Visual Studio\2022")
    }
    $programFilesX86 = ${env:ProgramFiles(x86)}
    if ($programFilesX86) {
        $vsRoots += (Join-Path $programFilesX86 "Microsoft Visual Studio\2022")
    }
    foreach ($vsRoot in $vsRoots) {
        if (-not (Test-Path $vsRoot)) {
            continue
        }
        $redistDirs = Get-ChildItem -Path (Join-Path $vsRoot "*\VC\Redist\MSVC") -Directory -ErrorAction SilentlyContinue |
            Sort-Object { try { [version]$_.Name } catch { [version]"0.0" } } -Descending
        foreach ($redistDir in $redistDirs) {
            $candidates.Add((Join-Path $redistDir.FullName "x64\Microsoft.VC143.CRT"))
        }
    }

    foreach ($candidate in $candidates) {
        if (Test-Path (Join-Path $candidate "vcruntime140.dll")) {
            return $candidate
        }
    }

    throw "VC++ 2022 x64 runtime (Microsoft.VC143.CRT) not found. Install Visual Studio 2022 Build Tools on the build machine."
}

function Copy-VcRuntimeTo {
    param(
        [string]$SourceDir,
        [string]$TargetDir
    )

    New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
    $dlls = Get-ChildItem -Path $SourceDir -Filter "*.dll" -File
    Copy-Item -Path (Join-Path $SourceDir "*.dll") -Destination $TargetDir -Force

    foreach ($name in $RequiredVcRuntimeDlls) {
        if (-not (Test-Path (Join-Path $TargetDir $name))) {
            throw "Required VC runtime DLL $name is missing in $TargetDir"
        }
    }

    Write-Host "VC runtime copied from $SourceDir to ${TargetDir}: $(($dlls | ForEach-Object { $_.Name }) -join ', ')"
}

function Install-BundledPython {
    param([string]$StageBinDir)

    $workDir = Join-Path $BuildDir "python-bundle"
    New-Item -ItemType Directory -Force -Path $workDir | Out-Null

    $archiveName = "cpython-$PythonVersion+$PythonReleaseTag-x86_64-pc-windows-msvc-install_only.tar.gz"
    $archivePath = Join-Path $workDir $archiveName
    $archiveUrl = "https://github.com/astral-sh/python-build-standalone/releases/download/$PythonReleaseTag/" + [uri]::EscapeDataString($archiveName)
    Get-PinnedFile -Url $archiveUrl -TargetPath $archivePath -Sha256 $PythonArchiveSha256

    $extractDir = Join-Path $workDir "extract"
    if (Test-Path $extractDir) {
        Remove-Item $extractDir -Recurse -Force
    }
    New-Item -ItemType Directory -Path $extractDir | Out-Null
    tar -xzf $archivePath -C $extractDir
    $sourcePython = Join-Path $extractDir "python"
    if (-not (Test-Path (Join-Path $sourcePython "python.exe"))) {
        throw "python.exe not found in Python runtime archive"
    }

    $targetPython = Join-Path $StageBinDir "python"
    if (Test-Path $targetPython) {
        Remove-Item $targetPython -Recurse -Force
    }
    Move-Item -Path $sourcePython -Destination $targetPython

    $wheelName = "pyodbc-$PyodbcVersion-cp311-cp311-win_amd64.whl"
    $wheelPath = Join-Path $workDir $wheelName
    $wheelUrl = "https://files.pythonhosted.org/packages/9d/e3/1d74c1e3dd9771467907f1de5398578d1684c711256d699d9761c800b99b/$wheelName"
    Get-PinnedFile -Url $wheelUrl -TargetPath $wheelPath -Sha256 $PyodbcWheelSha256

    $pythonExe = Join-Path $targetPython "python.exe"
    & $pythonExe -m pip install --no-index --no-cache-dir --disable-pip-version-check --no-warn-script-location $wheelPath
    if ($LASTEXITCODE -ne 0) {
        throw "pip install pyodbc failed with exit code $LASTEXITCODE"
    }
    & $pythonExe -c "import pyodbc, sys; print('Bundled Python', sys.version.split()[0], 'pyodbc', pyodbc.version)"
    if ($LASTEXITCODE -ne 0) {
        throw "bundled pyodbc import failed"
    }
}

$CMakeArgs = @(
    "-S", $ProjectDir,
    "-B", $BuildDir,
    "-G", $Generator,
    "-DCMAKE_BUILD_TYPE=$BuildType",
    "-DCMAKE_PREFIX_PATH=$QtPrefix"
)

cmake @CMakeArgs
cmake --build $BuildDir --config $BuildType

if (Test-Path $StageDir) {
    Remove-Item $StageDir -Recurse -Force
}
New-Item -ItemType Directory -Path $StageDir | Out-Null

cmake --install $BuildDir --config $BuildType --prefix $StageDir

$ExePath = Join-Path $StageDir "bin/netstar-workstation.exe"
if (-not (Test-Path $ExePath)) {
    throw "Executable not found: $ExePath"
}

$WinDeployQt = Join-Path $QtPrefix "bin/windeployqt.exe"
if (-not (Test-Path $WinDeployQt)) {
    throw "windeployqt.exe not found under QtPrefix: $WinDeployQt"
}

& $WinDeployQt --release --no-translations $ExePath

# Deploy the x64 VC++ runtime app-locally so the package starts on Windows
# machines that only have the 32-bit (SysWOW64) runtime installed. DLLs next
# to the exe take precedence over System32 and do not affect other programs.
$VcRuntimeDir = Resolve-VcRuntimeDir
Copy-VcRuntimeTo -SourceDir $VcRuntimeDir -TargetDir (Join-Path $StageDir "bin")

if (-not $SkipPython) {
    Install-BundledPython -StageBinDir (Join-Path $StageDir "bin")
    # python.exe runs from bin/python and does not search the parent bin
    # directory for DLLs; deploy the runtime next to it for pyodbc.
    Copy-VcRuntimeTo -SourceDir $VcRuntimeDir -TargetDir (Join-Path $StageDir "bin/python")
}

if (Test-Path $ArchivePath) {
    Remove-Item $ArchivePath -Force
}
Compress-Archive -Path (Join-Path $StageDir "*") -DestinationPath $ArchivePath

Write-Host "Windows package generated: $ArchivePath"
