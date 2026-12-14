param([string] $Port = 'COM6', [switch] $Silent, [switch] $Full)
$ErrorActionPreference = 'Stop'
if ($Silent) {
    Write-Warning '-Silent builds the AMOLED_SILENT_QA variant: the speaker codec is never opened, so the music page shows "音频暂不可用". Drop the switch for a normal audio build.'
}
$projectRoot = Split-Path -Parent $PSScriptRoot
& (Join-Path $PSScriptRoot 'build_native.ps1') -Silent:$Silent
Push-Location (Join-Path $projectRoot 'build/native')
try {
    $idfPython = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
    # This board stayed in download mode with RTS reset. Watchdog reset boots it.
    # esptool reports progress on stderr, so judge success by the exit code only.
    $ErrorActionPreference = 'Continue'
    if ($Full) {
        & $idfPython -m esptool --chip esp32s3 --port $Port --baud 460800 --after watchdog-reset write-flash '@flash_args'
    } else {
        & $idfPython -m esptool --chip esp32s3 --port $Port --baud 460800 --after watchdog-reset write-flash 0x20000 amoled_media.bin
    }
    $exitCode = $LASTEXITCODE
    if ($exitCode -ne 0) { throw "Flash failed with exit code $exitCode" }
} finally {
    Pop-Location
}
