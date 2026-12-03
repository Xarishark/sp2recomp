param([Parameter(Mandatory=$true)][string]$OutputDirectory,[switch]$SeparateLauncher)
$ErrorActionPreference='Stop'
$project=Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$source=Join-Path $PSScriptRoot 'launcher'
$presentation=if($SeparateLauncher){Join-Path $PSScriptRoot 'recomplauncher'}else{$source}
$launcherName=if($SeparateLauncher){'sp2recomp-RecompLauncher.exe'}else{'sp2recomp-Launcher.exe'}
$tests=Join-Path $project 'tests'
$framework=Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319'
$compiler=Join-Path $framework 'csc.exe'
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$OutputDirectory=(Resolve-Path -LiteralPath $OutputDirectory).Path
$fixture=Join-Path $OutputDirectory 'fixture.exe'
& $compiler /nologo /target:exe /platform:x64 "/out:$fixture" (Join-Path $tests 'launcher_fixture.cs')
if($LASTEXITCODE -ne 0){throw 'Legacy fixture compilation failed.'}
& $compiler /nologo /target:exe /platform:x64 "/out:$OutputDirectory/hactool-fixture.exe" "/reference:$OutputDirectory/$launcherName" (Join-Path $tests 'hactool_fixture.cs')
if($LASTEXITCODE -ne 0){throw 'hactool fixture compilation failed.'}
$arguments=@('/nologo','/target:exe','/platform:x64','/main:ImportTests',"/out:$OutputDirectory/import-tests.exe", "/resource:$presentation/MainWindow.xaml,MainWindow.xaml", "/resource:$source/assets/launcher-icon.png,LauncherIcon.png", "/resource:$source/assets/session-art.png,SessionArt.png")
if($SeparateLauncher){$arguments+='/define:SEPARATE_RECOMPLAUNCHER';$arguments+=Join-Path $presentation 'Entry.cs'}
foreach($name in @('System','System.Core','System.Xml','System.Runtime.Serialization','System.Windows.Forms','System.Xaml')){$arguments+="/reference:$framework/$name.dll"}
foreach($name in @('WindowsBase','PresentationCore','PresentationFramework')){$arguments+="/reference:$framework/WPF/$name.dll"}
$arguments+=Get-ChildItem -LiteralPath $source -Filter '*.cs' | ForEach-Object FullName
$arguments+=Join-Path $tests 'launcher_import_tests.cs'
& $compiler @arguments
if($LASTEXITCODE -ne 0){throw 'Import test compilation failed.'}
$fixtures=Join-Path $OutputDirectory ('test files-'+[Guid]::NewGuid().ToString('N'))
python (Join-Path $tests 'make_import_fixtures.py') $fixtures
if($LASTEXITCODE -ne 0){throw 'Fixture generation needs Python and zstandard.'}
$previousPortableData=$env:RECOMPLAUNCHER_DATA
try {
    if($SeparateLauncher){$env:RECOMPLAUNCHER_DATA=Join-Path $fixtures 'gui data'}
    & "$OutputDirectory/import-tests.exe" $fixtures "$OutputDirectory/hactool-fixture.exe" $fixture
} finally {if($SeparateLauncher){$env:RECOMPLAUNCHER_DATA=$previousPortableData}}
if($LASTEXITCODE -ne 0){throw 'Import regression tests failed.'}
