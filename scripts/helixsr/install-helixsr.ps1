# install-helixsr.ps1 - fetch HelixSR's Vulkan FSR 4 upscaler for MHForever (Windows x64).
#
# HelixSR (https://github.com/lonewolf0622/HelixSR, HelixSR Freeware License) is not shipped with MHForever: this
# script downloads its official release, checks it, copies HLX FSR 4 (which comes built) into the plugin folder and
# deletes everything else it made. Nothing outside its work folder and the plugin folder is written.
# The Linux version is install-helixsr.sh; both take the same arguments and print the same lines.
#
# Installed (<dest>, default <MHForever data>\plugins\helixsr):
#   fsr4\amd_fidelityfx_upscaler_vk.dll       HLX FSR 4 (AMD's FSR 4.1.2 Lite network)
#   LICENSE, SOURCE.md, THIRD_PARTY_NOTICES.md, manifest.json
# A folder from an earlier MHForever that also held HLX DLSS (dlss\) is replaced whole.
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File install-helixsr.ps1 --accept-licenses [--dest DIR]
#            [--from-release DIR] [--keep-work] [--status]
#   --accept-licenses   required: you accept HelixSR's Freeware License
#   --dest DIR          the plugin folder (default: %MHF_DATA_DIR% or %APPDATA%\MHForever, then \plugins\helixsr)
#   --from-release DIR  take an extracted HelixSR release (no download)
#   --keep-work         keep the work folder (for debugging a failed install)
#   --status            print "installed=0|1 fsr4=0|1 version=... dest=..." and exit
#   (--fsr4-only, from when HLX DLSS could be built too, is accepted and changes nothing)
# Environment: HELIXSR_ZIP=<path> uses an already downloaded release zip (checked like a download).
#
# Output for the launcher: lines starting "@@" - "@@stage <percent> <text>", "@@done <dest>", "@@error <text>".
# Exit codes: 0 done, 1 failed, 2 license not accepted.

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is much faster without its progress bar

$Version = '3.4.1'
$ZipUrl = "https://github.com/lonewolf0622/HelixSR/releases/download/v$Version/HelixSR-$Version.zip"
$ZipSha256 = '31ab3fcee0aa385712c123c6717dc579c60aeaeff40f705dbe91753f96ac46da'   # the release's SHA256SUMS.txt
$HlxFsr4Rel = 'helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll'

# (lines end in LF and are flushed at once: the launcher reads them from the file it sends this output to)
$script:LogFile = $null
function Emit([string]$line) {
    [Console]::Out.Write($line + "`n")
    [Console]::Out.Flush()
    if ($script:LogFile) { [IO.File]::AppendAllText($script:LogFile, $line + "`r`n") }
}
function Say([string]$m) { Emit "[helixsr] $m" }
function Stage([int]$percent, [string]$m) { Emit "@@stage $percent $m"; Say $m }

$Accept = $false; $Dest = ''; $From = ''; $Keep = $false; $Status = $false
for ($i = 0; $i -lt $args.Count; $i++) {
    $a = [string]$args[$i]
    if ($a -ceq '--accept-licenses') { $Accept = $true }
    elseif ($a -ceq '--fsr4-only') { }
    elseif ($a -ceq '--keep-work') { $Keep = $true }
    elseif ($a -ceq '--status') { $Status = $true }
    elseif ($a -ceq '--dest' -or $a -ceq '--from-release') {
        if ($i + 1 -ge $args.Count) { Emit "@@error $a needs a folder"; exit 1 }
        $i++
        if ($a -ceq '--dest') { $Dest = [string]$args[$i] } else { $From = [string]$args[$i] }
    }
    elseif ($a -ceq '-h' -or $a -ceq '--help') {
        Get-Content -LiteralPath $PSCommandPath | Select-Object -Skip 1 -First 23 | ForEach-Object { $_ -replace '^# ?', '' }
        exit 0
    }
    else { Emit "@@error unknown argument: $a (see --help)"; exit 1 }
}
if (-not $Dest) {
    $data = if ($env:MHF_DATA_DIR) { $env:MHF_DATA_DIR } else { Join-Path $env:APPDATA 'MHForever' }
    $Dest = Join-Path $data 'plugins/helixsr'
}
$Dest = [IO.Path]::GetFullPath($Dest)

if ($Status) {
    $f = [int]((Test-Path -LiteralPath "$Dest/fsr4/amd_fidelityfx_upscaler_vk.dll") -and
               (Test-Path -LiteralPath "$Dest/manifest.json"))
    $v = ''
    if (Test-Path -LiteralPath "$Dest/manifest.json") {
        try { $v = (Get-Content -Raw -LiteralPath "$Dest/manifest.json" | ConvertFrom-Json).version } catch { }
    }
    Emit ("installed={0} fsr4={1} version={2} dest={3}" -f $f, $f, $v, $Dest)
    exit 0
}
if (-not $Accept) {
    Emit '@@error licenses not accepted'
    Say "HelixSR's Freeware License must be accepted: run with --accept-licenses"
    exit 2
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
    # (Windows PowerShell 5.1 offers TLS 1.2 to GitHub only when asked)
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $arch = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
    if ($arch -ne 'AMD64') { throw 'HelixSR needs an x64 PC' }
    $drive = New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Work))
    if ($drive.AvailableFreeSpace -lt 1GB) { throw "about 1 GB of free disk space is needed next to $Dest" }

    if ($From) {
        $Rel = (Resolve-Path -LiteralPath $From).Path
    } else {
        # --- download and check the release; only HLX FSR 4 and the license files are taken out of it ---
        if ($env:HELIXSR_ZIP) { $zip = $env:HELIXSR_ZIP }
        else {
            $zip = Join-Path $Work "HelixSR-$Version.zip"
            Stage 2 "downloading HelixSR $Version (about 280 MB)"
            try { Invoke-WebRequest -Uri $ZipUrl -OutFile $zip -UseBasicParsing }
            catch { throw "the HelixSR download failed: $($_.Exception.Message)" }
        }
        if ((File-Sha256 $zip) -ne $ZipSha256) { throw 'the HelixSR release does not match its checksum' }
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
    }
    $fsr4 = Join-Path $Rel $HlxFsr4Rel
    if (-not (Test-Path -LiteralPath $fsr4)) { throw "HLX FSR 4's Vulkan DLL is missing from the release" }

    # --- install: a complete new folder, then swapped in ---
    Stage 98 "installing into $Dest"
    $new = Join-Path $Work 'install'
    New-Item -ItemType Directory -Force -Path "$new/fsr4" | Out-Null
    Copy-Item -LiteralPath $fsr4 -Destination "$new/fsr4/amd_fidelityfx_upscaler_vk.dll"
    foreach ($f in @('LICENSE', 'SOURCE.md', 'THIRD_PARTY_NOTICES.md')) {
        if (Test-Path -LiteralPath "$Rel/$f") { Copy-Item -LiteralPath "$Rel/$f" -Destination "$new/$f" }
    }
    $manifest = @"
{
  "version": "$Version",
  "installed": "$((Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))",
  "fsr4_sha256": "$(File-Sha256 "$new/fsr4/amd_fidelityfx_upscaler_vk.dll")"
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
