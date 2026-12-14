[string[]] $IdfArguments = @($args)
if (-not $IdfArguments.Count) { $IdfArguments = @('build') }
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$sdkRoot = Join-Path $projectRoot 'external\idf\esp-idf-v6.0.2'
if (-not (Test-Path -LiteralPath (Join-Path $sdkRoot 'export.ps1'))) {
    # The in-tree copy is excluded from the source package (it is a multi-GB
    # checkout), so fall back to the machine's own IDF before giving up.
    $candidates = @($env:IDF_PATH, (Join-Path $env:USERPROFILE 'esp\esp-idf-6.0.2'))
    $found = $candidates | Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'export.ps1')) } |
        Select-Object -First 1
    if (-not $found) {
        throw 'ESP-IDF v6.0.2 is missing. Set IDF_PATH, place it at external\idf\esp-idf-v6.0.2, or see README.md.'
    }
    $sdkRoot = $found
}
Push-Location $projectRoot
try {
    $toolsRoot = if ($env:IDF_TOOLS_PATH) { $env:IDF_TOOLS_PATH } else { Join-Path $env:USERPROFILE '.espressif' }
    $toolManifest = Get-Content -Raw (Join-Path $sdkRoot 'tools\tools.json') | ConvertFrom-Json
    $toolPaths = @()
    foreach ($name in @('xtensa-esp-elf', 'esp32ulp-elf', 'cmake', 'ninja', 'esp-rom-elfs')) {
        $tool = $toolManifest.tools | Where-Object name -eq $name
        $version = $tool.versions | Where-Object status -eq 'recommended' | Select-Object -First 1
        $toolRoot = Join-Path $toolsRoot "tools\$name\$($version.name)"
        if (-not (Test-Path -LiteralPath $toolRoot)) { throw "Required tool missing: $name" }
        foreach ($parts in $tool.export_paths) {
            $toolPaths += Join-Path $toolRoot ($parts -join '\')
        }
        if ($name -eq 'esp-rom-elfs') { $env:ESP_ROM_ELF_DIR = $toolRoot }
    }
    $pythonEnv = Get-ChildItem (Join-Path $toolsRoot 'python_env') -Directory -Filter 'idf6.0_py*_env' |
        Sort-Object Name -Descending | Select-Object -First 1
    if (-not $pythonEnv) { throw 'ESP-IDF Python environment missing' }
    $env:IDF_PATH = $sdkRoot
    $env:ESP_IDF_VERSION = '6.0.2'
    $env:IDF_TARGET = 'esp32s3'
    $env:IDF_PYTHON_ENV_PATH = $pythonEnv.FullName
    $env:PATH = (($toolPaths + (Join-Path $pythonEnv.FullName 'Scripts')) -join ';') + ';' + $env:PATH
    # Build tools write warnings to stderr; with ErrorActionPreference Stop that
    # would abort on the first Kconfig note. Judge success by the exit code only.
    $ErrorActionPreference = 'Continue'
    & (Join-Path $pythonEnv.FullName 'Scripts\python.exe') (Join-Path $sdkRoot 'tools\idf.py') @IdfArguments
    $exitCode = $LASTEXITCODE
    if ($exitCode -ne 0) { throw "ESP-IDF failed with exit code $exitCode" }
} finally {
    Pop-Location
}
