param(
    [ValidateRange(24, 2880)][int]$Frames = 288,
    [string]$OutputDirectory = "",
    [switch]$Wait
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$engine = Join-Path $repo 'bin\engine.exe'
if (-not (Test-Path -LiteralPath $engine)) { throw 'Build the engine target first.' }
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $repo ('.runtime\script-showcase-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
}
$OutputDirectory = [System.IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
if (Get-ChildItem -LiteralPath $OutputDirectory -Force | Select-Object -First 1) {
    throw 'Use an empty output directory to keep frame sequences and reports from different runs separate.'
}
$previousOutput = $env:SCRIPT_SHOWCASE_OUTPUT
$previousFrames = $env:SCRIPT_SHOWCASE_FRAMES
try {
    $env:SCRIPT_SHOWCASE_OUTPUT = $OutputDirectory
    $env:SCRIPT_SHOWCASE_FRAMES = [string]$Frames
    # Hides the console. --script-showcase independently creates its SDL/Vulkan
    # window with SDL_WINDOW_HIDDEN, so no application window flashes on startup.
    $process = Start-Process -FilePath $engine -ArgumentList '--script-showcase' `
        -WorkingDirectory (Join-Path $repo 'bin') -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput (Join-Path $OutputDirectory 'stdout.log') `
        -RedirectStandardError (Join-Path $OutputDirectory 'stderr.log')
    @{ pid = $process.Id; output = $OutputDirectory; frames = $Frames } |
        ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutputDirectory 'process.json') -Encoding UTF8
    Write-Output "Background showcase PID $($process.Id); output: $OutputDirectory"
    if ($Wait) {
        $process.WaitForExit()
        $process.Refresh()
        if ($process.ExitCode -ne 0) { throw "Showcase exited with $($process.ExitCode); inspect stdout.log and stderr.log." }
        $reportName = if ($env:SCRIPT_SHOWCASE_SHADOWS) { 'shadow-report.json' }
            elseif ($env:SCRIPT_SHOWCASE_STABILITY) { 'stability.json' } else { 'report.json' }
        Get-Content -LiteralPath (Join-Path $OutputDirectory $reportName)
    }
} finally {
    $env:SCRIPT_SHOWCASE_OUTPUT = $previousOutput
    $env:SCRIPT_SHOWCASE_FRAMES = $previousFrames
}
