param([Parameter(Mandatory=$true)][string]$Launcher)
$ErrorActionPreference='Stop'
$launcherPath=(Resolve-Path -LiteralPath $Launcher).Path
$fixtureRoot=Join-Path ([System.IO.Path]::GetTempPath()) ('sp2recomp-input-tests-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $fixtureRoot | Out-Null
Copy-Item -LiteralPath $launcherPath -Destination (Join-Path $fixtureRoot 'sp2recomp-RecompLauncher.exe')
$compiler=Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
if(!(Test-Path -LiteralPath $compiler)){throw '.NET Framework 4.8 compiler is required.'}
$captureSource=Join-Path $fixtureRoot 'capture-input-environment.cs'
@'
using System;
using System.IO;
using System.Linq;
public static class CaptureInputEnvironment {
    public static int Main(string[] args) {
        File.WriteAllLines(args[0],Environment.GetEnvironmentVariables().Keys.Cast<string>().Where(k=>k.StartsWith("NX_BIND_")).OrderBy(k=>k).Select(k=>k+"="+Environment.GetEnvironmentVariable(k)).ToArray());
        return 0;
    }
}
'@ | Set-Content -LiteralPath $captureSource -Encoding UTF8
& $compiler /nologo /target:exe /platform:x64 ('/out:'+(Join-Path $fixtureRoot 'capture-input-environment.exe')) $captureSource
if($LASTEXITCODE -ne 0){throw 'Environment fixture compilation failed.'}
$testSource=Join-Path $PSScriptRoot '../../windows/recomplauncher/PortableControlsTests.cs'
& $compiler /nologo /target:exe /platform:x64 ('/out:'+(Join-Path $fixtureRoot 'portable-controls-tests.exe')) ('/reference:'+(Join-Path $fixtureRoot 'sp2recomp-RecompLauncher.exe')) /reference:System.Runtime.Serialization.dll $testSource
if($LASTEXITCODE -ne 0){throw 'Input test compilation failed.'}
& (Join-Path $fixtureRoot 'portable-controls-tests.exe') (Join-Path $fixtureRoot 'data')
if($LASTEXITCODE -ne 0){throw "Input regression failed. Inspect $fixtureRoot"}
Write-Output "Fixture evidence: $fixtureRoot"
