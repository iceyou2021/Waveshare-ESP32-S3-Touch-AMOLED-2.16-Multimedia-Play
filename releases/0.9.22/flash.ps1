param([string] $Port = 'COM6', [switch] $Full)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    if ($Full) {
        python -m esptool --chip esp32s3 --port $Port --baud 460800 --before default-reset --after hard-reset `
            write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m `
            0x0 bootloader.bin 0x8000 partition-table.bin 0xf000 ota_data_initial.bin 0x20000 amoled_media.bin
    } else {
        python -m esptool --chip esp32s3 --port $Port --baud 460800 --before default-reset --after hard-reset `
            write-flash 0x20000 amoled_media.bin
    }
    if ($LASTEXITCODE -ne 0) { throw "Flash failed: $LASTEXITCODE" }
    Write-Host "Flashed AMOLED Media 0.9.22 to $Port"
} finally { Pop-Location }
