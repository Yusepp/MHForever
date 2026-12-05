# install-helixsr.ps1 - fetch and build HelixSR's Vulkan upscalers for MHForever (Windows x64).
#
# HelixSR (https://github.com/lonewolf0622/HelixSR, HelixSR Freeware License) is not shipped with MHForever: this
# script downloads its official release, checks it, runs its own build (which downloads NVIDIA's DLSS 310.7.0 DLL from
# NVIDIA and builds the DLSS network and its Vulkan kernels on this PC), copies what MHForever loads into the plugin
# folder and deletes everything else it made. Nothing outside its work folder and the plugin folder is written: the
# build's tools (Python, numpy, Microsoft's DirectX Shader Compiler, which HelixSR's helixsr-setup.ps1 keeps in
# %LOCALAPPDATA%\HelixSR) and caches stay in the work folder, and HelixSR is not installed into any game.
# The Linux version is install-helixsr.sh; both take the same arguments and print the same lines.
#
# Installed (<dest>, default <MHForever data>\plugins\helixsr):
#   dlss\helixsr.dll, dlss\helixsr.ini        HLX DLSS (NVIDIA's DLSS network, built here: for this PC only)
#   fsr4\amd_fidelityfx_upscaler_vk.dll       HLX FSR 4 (AMD's FSR 4.1.2 Lite network)
#   LICENSE, SOURCE.md, THIRD_PARTY_NOTICES.md, manifest.json
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File install-helixsr.ps1 --accept-licenses [--fsr4-only]
#            [--dest DIR] [--from-release DIR] [--keep-work] [--status]
#   --accept-licenses   required: you accept HelixSR's Freeware License and NVIDIA's DLSS SDK license
#                       (https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt) for the DLL the build downloads
#                       (with --fsr4-only: HelixSR's license only)
#   --fsr4-only         install HLX FSR 4 alone (it comes built: no NVIDIA download, no build, a minute or two); an
#                       HLX DLSS already installed is kept
#   --dest DIR          the plugin folder (default: %MHF_DATA_DIR% or %APPDATA%\MHForever, then \plugins\helixsr)
#   --from-release DIR  take an extracted HelixSR release whose setup has already been run (no download, no build)
#   --keep-work         keep the work folder (for debugging a failed build)
#   --status            print "installed=0|1 dlss=0|1 fsr4=0|1 version=... dest=..." and exit
# Environment: HELIXSR_ZIP=<path> uses an already downloaded release zip (checked like a download).
#
# Output for the launcher: lines starting "@@" - "@@stage <percent> <text>", "@@done <dest>", "@@error <text>".
# Exit codes: 0 done, 1 failed, 2 licenses not accepted.

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is much faster without its progress bar

$Version = '3.4.1'
$ZipUrl = "https://github.com/lonewolf0622/HelixSR/releases/download/v$Version/HelixSR-$Version.zip"
$ZipSha256 = '31ab3fcee0aa385712c123c6717dc579c60aeaeff40f705dbe91753f96ac46da'   # the release's SHA256SUMS.txt
$HlxFsr4Rel = 'helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll'
# The build's tools, as HelixSR's helixsr-setup.ps1 $Version fetches them (its URLs and checksums)
$BuildTools = @{
    python  = @{ url = 'https://www.python.org/ftp/python/3.14.8/python-3.14.8-embed-amd64.zip'
                 sha = 'a93abe456ab01bd96d7a085b3cdb6566b3063f4241360d114142fbdb07f0a310' }
    numpy   = @{ url = 'https://files.pythonhosted.org/packages/a4/73/d2c08231e4fde7e415501fd02c715d96e98599b2d8384445933944152984/numpy-2.5.3-cp314-cp314-win_amd64.whl'
                 sha = '2c25dfa72943e4336ddb6b0ee4277b47a0c85bede0807530ec68103bf58e2c10' }
    dxc     = @{ url = 'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2607/dxc_2026_07_29.zip'
                 sha = 'a1dfb116ba3eeae6a1582291b53a8e7bf65ad760676bd3194685c8f7367cd241' }
    dxc2609 = @{ url = 'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/dxc_2026_09_29.zip'
                 sha = 'ad31b1fc8443175d204f77a611fdb3ef2ec42759bdc2f1167368de24a4a7e7f1' }
}

# (lines end in LF and are flushed at once: the launcher reads them from the file it sends this output to)
$script:LogFile = $null
function Emit([string]$line) {
    [Console]::Out.Write($line + "`n")
    [Console]::Out.Flush()
    if ($script:LogFile) { [IO.File]::AppendAllText($script:LogFile, $line + "`r`n") }
}
function Say([string]$m) { Emit "[helixsr] $m" }
function Stage([int]$percent, [string]$m) { Emit "@@stage $percent $m"; Say $m }

$Accept = $false; $Fsr4Only = $false; $Dest = ''; $From = ''; $Keep = $false; $Status = $false
for ($i = 0; $i -lt $args.Count; $i++) {
    $a = [string]$args[$i]
    if ($a -ceq '--accept-licenses') { $Accept = $true }
    elseif ($a -ceq '--fsr4-only') { $Fsr4Only = $true }
    elseif ($a -ceq '--keep-work') { $Keep = $true }
    elseif ($a -ceq '--status') { $Status = $true }
    elseif ($a -ceq '--dest' -or $a -ceq '--from-release') {
        if ($i + 1 -ge $args.Count) { Emit "@@error $a needs a folder"; exit 1 }
        $i++
        if ($a -ceq '--dest') { $Dest = [string]$args[$i] } else { $From = [string]$args[$i] }
    }
    elseif ($a -ceq '-h' -or $a -ceq '--help') {
        Get-Content -LiteralPath $PSCommandPath | Select-Object -Skip 1 -First 29 | ForEach-Object { $_ -replace '^# ?', '' }
        exit 0
    }
    else { Emit "@@error unknown argument: $a (see --help)"; exit 1 }
}
if (-not $Dest) {
    $data = if ($env:MHF_DATA_DIR) { $env:MHF_DATA_DIR } else { Join-Path $env:APPDATA 'MHForever' }
    $Dest = Join-Path $data 'plugins/helixsr'
}
$Dest = [IO.Path]::GetFullPath($Dest)

function Has-Dlss { (Test-Path -LiteralPath "$Dest/dlss/helixsr.dll") -and (Test-Path -LiteralPath "$Dest/manifest.json") }
function Has-Fsr4 { (Test-Path -LiteralPath "$Dest/fsr4/amd_fidelityfx_upscaler_vk.dll") -and (Test-Path -LiteralPath "$Dest/manifest.json") }
if ($Status) {
    $d = [int](Has-Dlss); $f = [int](Has-Fsr4)
    $v = ''
    if (Test-Path -LiteralPath "$Dest/manifest.json") {
        try { $v = (Get-Content -Raw -LiteralPath "$Dest/manifest.json" | ConvertFrom-Json).version } catch { }
    }
    Emit ("installed={0} dlss={1} fsr4={2} version={3} dest={4}" -f [int]($d -and $f), $d, $f, $v, $Dest)
    exit 0
}
if (-not $Accept) {
    Emit '@@error licenses not accepted'
    Say "HelixSR's Freeware License and NVIDIA's DLSS SDK license must be accepted: run with --accept-licenses"
    exit 2
}

function Check-Sha256([string]$file, [string]$sha, [string]$what) {
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash.ToLowerInvariant() -ne $sha) {
        throw "$what does not match its checksum"
    }
}
function Fetch([string]$url, [string]$file) {
    try { Invoke-WebRequest -Uri $url -OutFile $file -UseBasicParsing }
    catch { throw "the download of $(Split-Path -Leaf $url) failed: $($_.Exception.Message)" }
}
# one of the build's tools: downloaded, checked and unpacked into $to (a zip's bin\x64 only, for the compilers)
function Fetch-Tool([string]$name, [string]$to, [switch]$BinX64) {
    $t = $BuildTools[$name]
    $zip = Join-Path $Work "$name.zip"
    Fetch $t.url $zip
    Check-Sha256 $zip $t.sha (Split-Path -Leaf $t.url)
    if ($BinX64) {
        $unpacked = Join-Path $Work "$name-unpack"
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $unpacked)
        New-Item -ItemType Directory -Force -Path $to | Out-Null
        Copy-Item -Path (Join-Path $unpacked 'bin/x64/*') -Destination $to -Force
        Remove-Item -LiteralPath $unpacked -Recurse -Force
    } else {
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $to)
    }
    Remove-Item -LiteralPath $zip -Force
}
# the release zip: downloaded (or $env:HELIXSR_ZIP) and checked
function Release-Zip {
    if ($env:HELIXSR_ZIP) { $zip = $env:HELIXSR_ZIP }
    else {
        $zip = Join-Path $Work "HelixSR-$Version.zip"
        Stage 2 "downloading HelixSR $Version (about 280 MB)"
        Fetch $ZipUrl $zip
    }
    Check-Sha256 $zip $ZipSha256 'the HelixSR release'
    return $zip
}
function File-Sha256([string]$file) { (Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash.ToLowerInvariant() }

$Parent = Split-Path -Parent $Dest
New-Item -ItemType Directory -Force -Path $Parent | Out-Null
# (a work folder left by a cancelled install: the launcher's Cancel ends this script before it can clean up)
Get-ChildItem -LiteralPath $Parent -Directory -Force -Filter '.helixsr-work.*' -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue }
$Work = Join-Path $Parent ('.helixsr-work.' + [IO.Path]::GetRandomFileName().Replace('.', ''))
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$script:LogFile = Join-Path $Parent 'helixsr-install.log'
[IO.File]::WriteAllText($script:LogFile, '')

$rc = 0
try {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    # (Windows PowerShell 5.1 offers TLS 1.2 to GitHub and python.org only when asked)
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $arch = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
    if ($arch -ne 'AMD64') { throw 'HelixSR needs an x64 PC' }
    $needBytes = if ($Fsr4Only) { 1GB } else { 3GB }
    $drive = New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Work))
    if ($drive.AvailableFreeSpace -lt $needBytes) { throw "about $($needBytes / 1GB) GB of free disk space is needed next to $Dest" }
    if (-not $Fsr4Only) {
        try {
            $freeMb = [int]((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1024)
            if ($freeMb -lt 4000) { Say "warning: only $freeMb MB of memory is free; the build may be slow or fail" }
        } catch { }
    }

    if ($From) {
        $Rel = (Resolve-Path -LiteralPath $From).Path
        if (-not (Test-Path -LiteralPath "$Rel/HelixSR/helixsr.dll")) { throw "not a HelixSR release folder: $From" }
    } elseif ($Fsr4Only) {
        # --- HLX FSR 4 alone: it comes built, only it is taken out of the release ---
        $zip = Release-Zip
        Stage 80 'unpacking HLX FSR 4'
        $prefix = "HelixSR-$Version/"
        $z = [IO.Compression.ZipFile]::OpenRead($zip)
        try {
            foreach ($name in @($HlxFsr4Rel, 'LICENSE', 'SOURCE.md', 'THIRD_PARTY_NOTICES.md')) {
                $entry = $z.GetEntry($prefix + $name)
                if (-not $entry) { continue }
                $out = Join-Path $Work ('pkg/' + $prefix + $name)
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $out) | Out-Null
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $out, $true)
            }
        } finally { $z.Dispose() }
        if (-not $env:HELIXSR_ZIP) { Remove-Item -LiteralPath $zip -Force }
        $Rel = Join-Path $Work "pkg/HelixSR-$Version"
    } else {
        # --- download and check the release ---
        $zip = Release-Zip
        Stage 10 'unpacking HelixSR'
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, (Join-Path $Work 'pkg'))
        if (-not $env:HELIXSR_ZIP) { Remove-Item -LiteralPath $zip -Force }
        $Rel = Join-Path $Work "pkg/HelixSR-$Version"
        if (-not (Test-Path -LiteralPath "$Rel/setup/helixsr_setup.py")) { throw 'unexpected release layout' }

        # --- the build's tools, where helixsr-setup.ps1 keeps them (%LOCALAPPDATA%\HelixSR), here in the work folder ---
        Stage 12 "fetching the build's tools: Python, numpy and Microsoft's DirectX Shader Compiler (about 80 MB)"
        $Data = Join-Path $Work 'localappdata'
        $Tools = Join-Path $Data 'HelixSR'
        Fetch-Tool 'python' (Join-Path $Tools 'python')
        Fetch-Tool 'numpy' (Join-Path $Tools 'python')   # (a wheel is a zip)
        Fetch-Tool 'dxc' (Join-Path $Tools 'dxc') -BinX64
        if (Test-Path -LiteralPath "$Rel/setup/hlxfsr4") { Fetch-Tool 'dxc2609' (Join-Path $Tools 'dxc2609') -BinX64 }

        # --- the build: HelixSR's own (helixsr_setup.py, as helixsr-setup.ps1 runs it) with its data, caches and
        #     temporary files in the work folder, NVIDIA's DLL accepted, the Vulkan kernels, no frame generation. Not
        #     built: Preset K and HLX FSR 4 Full (D3D12 only: unusable in MHForever's Vulkan renderer). Not run: its game
        #     installer (helixsr_install.py) ---
        Stage 15 "building HLX DLSS (NVIDIA's DLSS network and its Vulkan kernels: this takes a while)"
        $temp = Join-Path $Work 'tmp'
        New-Item -ItemType Directory -Force -Path $temp | Out-Null
        $env:LOCALAPPDATA = $Data
        $env:TEMP = $temp
        $env:TMP = $temp
        $py = Join-Path $Tools 'python/python.exe'
        $pass = @("$Rel/HelixSR", '--dxc', (Join-Path $Tools 'dxc/dxc.exe'), '--dxc-dir', (Join-Path $Tools 'dxc'),
                  '--dxc2609-dir', (Join-Path $Tools 'dxc2609'), '--no-fg', '--vulkan', '--yes')
        # (its error output is part of the log: as text, not as PowerShell errors that would stop this script)
        $ErrorActionPreference = 'Continue'
        & $py "$Rel/setup/helixsr_setup.py" @pass 2>&1 | ForEach-Object {
            $line = "$_"
            Emit $line
            # the setup's progress bars: "[helixsr-setup] [####----]   41%  0:12  label"
            if ($line -match '\]\s+(\d+)%\s+[0-9:]+\s+(.*)$') {
                Emit ('@@stage {0} {1}' -f (15 + [math]::Floor([int]$Matches[1] * 80 / 100)), $Matches[2])
            }
        }
        $setupRc = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        # (3, 4 and 5: the network is built, one of its optional parts is not - as helixsr-setup.ps1 takes them)
        if ($setupRc -ne 0 -and $setupRc -ne 3 -and $setupRc -ne 4 -and $setupRc -ne 5) { throw "HelixSR's setup stopped (exit $setupRc)" }
    }

    # --- check what was built (with --fsr4-only: an HLX DLSS installed before is kept as it is) ---
    Stage 96 'checking the build'
    $dll = "$Rel/HelixSR/helixsr.dll"
    $ini = "$Rel/HelixSR/helixsr.ini"
    $fsr4 = Join-Path $Rel $HlxFsr4Rel
    if (-not (Test-Path -LiteralPath $fsr4)) { throw "HLX FSR 4's Vulkan DLL is missing from the release" }
    if ($Fsr4Only) {
        $dll = "$Dest/dlss/helixsr.dll"; $ini = "$Dest/dlss/helixsr.ini"
    } else {
        # (the setup writes helixsr_setup.json when it has built the network; the release's own helixsr.dll names
        # hx_vk_pak too, so that alone does not tell a built one)
        if (-not (Test-Path -LiteralPath "$Rel/helixsr_setup.json")) { throw "HelixSR's network is not built (no helixsr_setup.json)" }
        if (-not (Select-String -LiteralPath "$Rel/helixsr_setup.json" -Pattern '"vulkan": *true' -Quiet)) {
            throw 'the network was built without its Vulkan kernels'
        }
        if (-not (Select-String -LiteralPath $dll -Pattern 'hx_vk_pak' -SimpleMatch -Encoding ascii -Quiet)) {
            throw 'helixsr.dll carries no Vulkan kernels (the network was not built with --vulkan)'
        }
    }

    # --- install: a complete new folder, then swapped in ---
    Stage 98 "installing into $Dest"
    $new = Join-Path $Work 'install'
    New-Item -ItemType Directory -Force -Path "$new/fsr4" | Out-Null
    if (Test-Path -LiteralPath $dll) {
        New-Item -ItemType Directory -Force -Path "$new/dlss" | Out-Null
        Copy-Item -LiteralPath $dll -Destination "$new/dlss/helixsr.dll"
        if (Test-Path -LiteralPath $ini) { Copy-Item -LiteralPath $ini -Destination "$new/dlss/helixsr.ini" }
    }
    Copy-Item -LiteralPath $fsr4 -Destination "$new/fsr4/amd_fidelityfx_upscaler_vk.dll"
    foreach ($f in @('LICENSE', 'SOURCE.md', 'THIRD_PARTY_NOTICES.md')) {
        if (Test-Path -LiteralPath "$Rel/$f") { Copy-Item -LiteralPath "$Rel/$f" -Destination "$new/$f" }
    }
    $dlssSha = if (Test-Path -LiteralPath "$new/dlss/helixsr.dll") { File-Sha256 "$new/dlss/helixsr.dll" } else { '' }
    $manifest = @"
{
  "version": "$Version",
  "installed": "$((Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))",
  "dlss_sha256": "$dlssSha",
  "fsr4_sha256": "$(File-Sha256 "$new/fsr4/amd_fidelityfx_upscaler_vk.dll")",
  "note": "dlss/helixsr.dll contains NVIDIA's DLSS network built on this PC: do not share it"
}
"@
    [IO.File]::WriteAllText("$new/manifest.json", $manifest.Replace("`r`n", "`n") + "`n", (New-Object Text.UTF8Encoding $false))
    if (Test-Path -LiteralPath $Dest) { Move-Item -LiteralPath $Dest -Destination (Join-Path $Work 'previous') }
    Move-Item -LiteralPath $new -Destination $Dest
    Emit "@@done $Dest"
    Say "done: $Dest"
} catch {
    $ErrorActionPreference = 'Continue'
    $message = $_.Exception.Message
    Emit "@@error $message"
    Say "error: $message"
    Say "log: $script:LogFile"
    $rc = 1
} finally {
    if ($Keep) { Say "work folder kept: $Work" }
    else { Remove-Item -LiteralPath $Work -Recurse -Force -ErrorAction SilentlyContinue }
}
exit $rc
