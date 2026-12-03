param([Parameter(Mandatory=$true)][string]$OutputDirectory)
$ErrorActionPreference='Stop'
& (Join-Path $PSScriptRoot 'test-launcher-import.ps1') -OutputDirectory $OutputDirectory -SeparateLauncher
if($LASTEXITCODE -ne 0){throw 'Separate launcher tests failed.'}
