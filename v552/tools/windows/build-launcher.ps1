param(
    [string]$OutputDirectory = (Join-Path $PSScriptRoot '../../build/windows-launcher'),
    [string]$SourceDirectory = (Join-Path $PSScriptRoot 'launcher')
)
$ErrorActionPreference = 'Stop'
$frameworkDirectory = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319'
$compiler = Join-Path $frameworkDirectory 'csc.exe'
if (!(Test-Path -LiteralPath $compiler)) { throw 'Install .NET Framework 4.8 to build the Windows launcher.' }
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$OutputDirectory = (Resolve-Path -LiteralPath $OutputDirectory).Path
. (Join-Path $PSScriptRoot 'shader-compatibility.ps1')
$compatibility=Write-ShaderCompatibilitySource -Project (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) -OutputDirectory $OutputDirectory
$output = Join-Path $OutputDirectory 'sp2recomp-Launcher.exe'
$references = @('System.dll', 'System.Core.dll', 'System.Xml.dll', 'System.Runtime.Serialization.dll', 'System.Windows.Forms.dll', 'System.Drawing.dll', 'System.Xaml.dll')
$arguments = @('/nologo', '/target:winexe', '/platform:x64', '/optimize+', '/warn:4', "/out:$output", "/win32manifest:$sourceDirectory/launcher.manifest", "/win32icon:$sourceDirectory/assets/launcher-icon.ico", "/resource:$sourceDirectory/assets/launcher-icon.png,LauncherIcon.png", "/resource:$sourceDirectory/MainWindow.xaml,MainWindow.xaml", "/resource:$sourceDirectory/assets/session-art.png,SessionArt.png")
foreach ($reference in $references) { $arguments += "/reference:$frameworkDirectory/$reference" }
foreach ($reference in @('WindowsBase.dll', 'PresentationCore.dll', 'PresentationFramework.dll')) { $arguments += "/reference:$frameworkDirectory/WPF/$reference" }
$arguments += @((Join-Path $sourceDirectory 'Launcher.cs'), (Join-Path $sourceDirectory 'LauncherTests.cs'), (Join-Path $sourceDirectory 'InputOptions.cs'), (Join-Path $sourceDirectory 'Development.cs'), (Join-Path $sourceDirectory 'Preparation.cs'), (Join-Path $sourceDirectory 'LaunchProgress.cs'), (Join-Path $sourceDirectory 'Hactool.cs'), (Join-Path $sourceDirectory 'HactoolPage.cs'), (Join-Path $sourceDirectory 'RecompLauncher.cs'), (Join-Path $sourceDirectory 'Nup.cs'), (Join-Path $sourceDirectory 'Nso.cs'))
$arguments+=$compatibility
try {
    & $compiler @arguments
    if ($LASTEXITCODE -ne 0) { throw 'Launcher compilation failed.' }
} finally {Remove-Item -LiteralPath $compatibility}
Write-Output "Built: $output"
