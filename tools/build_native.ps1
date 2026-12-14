param([switch] $Silent)
$ErrorActionPreference = 'Stop'
# Reconfigure explicitly: changing an environment switch alone is not a Ninja
# input and otherwise can leave a previous quiet/normal variant unchanged.
$previous = $env:AMOLED_SILENT_QA
try {
    $env:AMOLED_SILENT_QA = if ($Silent) { '1' } else { '0' }
    & (Join-Path $PSScriptRoot 'idf.ps1') -B build/native -D 'SDKCONFIG=build/native/sdkconfig' reconfigure build
} finally {
    $env:AMOLED_SILENT_QA = $previous
}
