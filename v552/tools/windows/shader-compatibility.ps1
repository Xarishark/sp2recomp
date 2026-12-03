function Write-ShaderCompatibilitySource {
    param([string]$Project, [string]$OutputDirectory)
    # Changes to input/windowing code must not invalidate prepared shaders.
    # Hash normalized source text for the native shader format, discovery,
    # capture, keying, reflection and compilation paths instead. External
    # compiler dependencies and game content are tracked by the launcher.
    $files=@(
        'runtime/src/nvn/nvn_shader_assets.cpp','runtime/src/nvn/nvn_shader_assets.h',
        'runtime/src/nvn/nvn_shader_compile.cpp','runtime/src/nvn/nvn_shader_compile.h',
        'runtime/src/nvn/nvn_shader_input_key.h',
        'runtime/src/nvn/nvn_shader_warmup.cpp','runtime/src/nvn/nvn_shader_warmup.h',
        'runtime/src/nvn/nvn_shaders.cpp','runtime/src/nvn/nvn_shaders.h',
        'runtime/include/nx/game.h','runtime/src/aoc_content.h',
        'runtime/src/recomp_paths.h'
    )
    $text=New-Object System.Text.StringBuilder
    [void]$text.Append("sp2-shader-compatibility-v1`n")
    foreach($relative in $files) {
        $content=[IO.File]::ReadAllText((Join-Path $Project $relative)).Replace("`r`n","`n")
        [void]$text.Append($relative).Append("`n").Append($content).Append("`n")
    }
    $hash=[Security.Cryptography.SHA256]::Create()
    try {$digest=([BitConverter]::ToString($hash.ComputeHash([Text.Encoding]::UTF8.GetBytes($text.ToString())))).Replace('-','').ToLowerInvariant()}
    finally {$hash.Dispose()}
    $path=Join-Path $OutputDirectory 'ShaderCompatibility.g.cs'
    $code='namespace Sp2Recomp.Launcher { public static class ShaderCompatibility { public const string Identity = "sp2-shaders-v1:'+ $digest +'"; } }'
    [IO.File]::WriteAllText($path,$code+[Environment]::NewLine,(New-Object Text.UTF8Encoding($false)))
    return $path
}
