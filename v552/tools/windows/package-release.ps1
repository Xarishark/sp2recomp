param(
    [Parameter(Mandatory=$true)][string]$Version,
    [Parameter(Mandatory=$true)][string]$GameExecutable,
    [Parameter(Mandatory=$true)][string]$ControllerRuntime,
    [Parameter(Mandatory=$true)][string]$ShaderCompilerDirectory,
    [Parameter(Mandatory=$true)][string]$HactoolPath,
    [Parameter(Mandatory=$true)][string]$ZstdDll,
    [Parameter(Mandatory=$true)][string]$ModuleManifest,
    [Parameter(Mandatory=$true)][string]$ThirdPartyLicenses,
    [Parameter(Mandatory=$true)][string]$OutputDirectory
)
$ErrorActionPreference='Stop'
if($Version -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$'){throw 'Use a version safe for a release filename.'}
$project=Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$name="sp2recomp-v$Version-Windows-x64"
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$folder=Join-Path (Resolve-Path -LiteralPath $OutputDirectory).Path $name
$zip="$folder.zip"
if((Test-Path -LiteralPath $folder) -or (Test-Path -LiteralPath $zip)){throw 'Release output already exists. Choose a new output directory or version.'}
New-Item -ItemType Directory -Path $folder | Out-Null
try {
    & (Join-Path $PSScriptRoot 'build-recomplauncher.ps1') -OutputDirectory $folder
    Copy-Item -LiteralPath $GameExecutable -Destination (Join-Path $folder 'sp2-v552.exe')
    Copy-Item -LiteralPath $ControllerRuntime -Destination (Join-Path $folder 'SDL3.dll')
    Copy-Item -LiteralPath $ZstdDll -Destination (Join-Path $folder 'libzstd.dll')
    Copy-Item -LiteralPath $ModuleManifest -Destination (Join-Path $folder 'modules.json')
    Copy-Item -LiteralPath (Join-Path $project 'recomplauncher.json') -Destination $folder
    Copy-Item -LiteralPath (Join-Path $project 'docs/PORTABLE-WINDOWS.md') -Destination (Join-Path $folder 'README.md')
    Copy-Item -LiteralPath (Join-Path $project 'docs/RECOMPLAUNCHER.md') -Destination $folder
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Prepare Shaders.cmd') -Destination $folder
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Verify Repair.cmd') -Destination $folder
    New-Item -ItemType Directory -Path (Join-Path $folder 'maintenance') | Out-Null
    foreach($file in @('Verify Repair.cmd','README.txt')){Copy-Item -LiteralPath (Join-Path $PSScriptRoot ('maintenance/'+$file)) -Destination (Join-Path $folder 'maintenance')}
    Copy-Item -LiteralPath (Join-Path $project 'CHANGELOG.md') -Destination $folder
    Copy-Item -LiteralPath (Join-Path $project 'tools/windows/launcher/LICENSE') -Destination (Join-Path $folder 'launcher-LICENSE.txt')
    Copy-Item -LiteralPath (Join-Path $project 'LICENSE-Wonder-MIT') -Destination (Join-Path $folder 'runtime-LICENSE.txt')
    $licenses=Get-ChildItem -LiteralPath $ThirdPartyLicenses -File
    foreach($required in @('hactool-LICENSE.txt','zstd-LICENSE.txt','SDL-LICENSE.txt','shader-compiler-NOTICES.txt')) {
        if(!(Test-Path -LiteralPath (Join-Path $ThirdPartyLicenses $required))){throw "Missing third-party license: $required"}
    }
    New-Item -ItemType Directory -Path (Join-Path $folder 'licenses') | Out-Null
    foreach($file in $licenses){if($file.Extension -ne '.txt'){throw 'License folder must contain only text notices.'};Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $folder 'licenses')}
    $tools=Join-Path $folder 'tools';New-Item -ItemType Directory -Path $tools | Out-Null
    Copy-Item -LiteralPath $HactoolPath -Destination (Join-Path $tools 'hactool.exe')
    $shader=Join-Path $tools 'shader-compiler';New-Item -ItemType Directory -Path $shader | Out-Null
    # Explicitly ship programs/dependencies only. Never copy an installation or
    # private data tree: no keys, saves, ROMs, extracted assets, or shader caches.
    foreach($file in @('Gommon.dll','Humanizer.dll','Microsoft.IO.RecyclableMemoryStream.dll','MsgPack.dll','Ryujinx.Common.dll','Ryujinx.Graphics.Shader.dll','Spv.Generator.dll','System.CodeDom.dll','spirv_harness.dll','spirv_harness.deps.json','spirv_harness.runtimeconfig.json','spirv-val.exe')) {
        Copy-Item -LiteralPath (Join-Path $ShaderCompilerDirectory $file) -Destination $shader
    }
    $manifest=Get-Content -LiteralPath (Join-Path $folder 'recomplauncher.json') -Raw | ConvertFrom-Json
    foreach($program in @($manifest.start.program)+@($manifest.prepare.program)) {if(!(Test-Path -LiteralPath (Join-Path $folder $program))){throw "Manifest entry point missing: $program"}}
    $forbidden=Get-ChildItem -LiteralPath $folder -Recurse -Force | Where-Object { $_.Name -match '^(recompdata|private|prod\.keys|title\.keys|save\.dat)$' -or $_.Extension -in @('.nsp','.xci','.nca','.nup') }
    if($forbidden){throw 'A prohibited input or player-data path was staged.'}
    Compress-Archive -LiteralPath $folder -DestinationPath $zip -CompressionLevel Optimal
    Get-FileHash -LiteralPath $zip -Algorithm SHA256 | ForEach-Object { "$($_.Hash.ToLowerInvariant())  $name.zip" } | Set-Content -LiteralPath "$zip.sha256" -Encoding ASCII
    Write-Output "Portable release: $zip"
} catch { throw "Packaging stopped; inspect the incomplete folder '$folder'. $($_.Exception.Message)" }
