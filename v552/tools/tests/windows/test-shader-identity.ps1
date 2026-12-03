$ErrorActionPreference='Stop'
$repo=(Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../..')).Path
$work=Join-Path ([IO.Path]::GetTempPath()) ('sp2-shader-identity-'+[guid]::NewGuid().ToString('N'))
$fixture=Join-Path $work 'identity-source-fixture'
New-Item -ItemType Directory -Path $fixture -Force | Out-Null
. (Join-Path $repo 'tools\windows\shader-compatibility.ps1')
$scriptText=Get-Content -LiteralPath (Join-Path $repo 'tools\windows\shader-compatibility.ps1') -Raw
$paths=[regex]::Matches($scriptText,"'runtime/[^']+'") | ForEach-Object {$_.Value.Trim("'")}
foreach($relative in @($paths)+@('runtime/src/platform_win.cpp')) {
    $dest=Join-Path $fixture $relative
    New-Item -ItemType Directory -Path (Split-Path -Parent $dest) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $repo $relative) -Destination $dest
}
$generated=Write-ShaderCompatibilitySource -Project $fixture -OutputDirectory $fixture
$before=Get-Content -LiteralPath $generated -Raw
Add-Content -LiteralPath (Join-Path $fixture 'runtime/src/platform_win.cpp') -Value '// input-only change'
$generated=Write-ShaderCompatibilitySource -Project $fixture -OutputDirectory $fixture
if((Get-Content -LiteralPath $generated -Raw) -ne $before){throw 'Input-only source changed shader identity'}
$path=Join-Path $fixture 'runtime/src/nvn/nvn_shader_compile.cpp'
$content=[IO.File]::ReadAllText($path)
[IO.File]::WriteAllText($path,$content.Replace("`r`n","`n").Replace("`n","`r`n"))
$generated=Write-ShaderCompatibilitySource -Project $fixture -OutputDirectory $fixture
if((Get-Content -LiteralPath $generated -Raw) -ne $before){throw 'Line endings changed shader identity'}
Add-Content -LiteralPath $path -Value '// shader compiler change'
$generated=Write-ShaderCompatibilitySource -Project $fixture -OutputDirectory $fixture
if((Get-Content -LiteralPath $generated -Raw) -eq $before){throw 'Shader compiler source did not change identity'}
Write-Output 'PASS: input-only update preserves identity; shader source changes identity; line endings do not affect identity'
