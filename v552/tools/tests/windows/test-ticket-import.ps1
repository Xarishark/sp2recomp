param([Parameter(Mandatory=$true)][string]$Launcher)
$ErrorActionPreference='Stop'
$launcherPath=(Resolve-Path -LiteralPath $Launcher).Path
$fixtureRoot=Join-Path ([System.IO.Path]::GetTempPath()) ('sp2recomp-ticket-tests-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $fixtureRoot | Out-Null
Copy-Item -LiteralPath $launcherPath -Destination (Join-Path $fixtureRoot 'sp2recomp-RecompLauncher.exe')
$compiler=Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
& $compiler /nologo /target:exe /platform:x64 ('/out:'+(Join-Path $fixtureRoot 'ticket-import-tests.exe')) ('/reference:'+(Join-Path $fixtureRoot 'sp2recomp-RecompLauncher.exe')) /reference:System.Runtime.Serialization.dll (Join-Path $PSScriptRoot 'TicketImportTests.cs')
if($LASTEXITCODE -ne 0){throw 'Ticket test compilation failed.'}
& (Join-Path $fixtureRoot 'ticket-import-tests.exe') (Join-Path $fixtureRoot 'data')
if($LASTEXITCODE -ne 0){throw "Ticket import regression failed. Inspect $fixtureRoot"}
Write-Output "Fixture evidence: $fixtureRoot"
