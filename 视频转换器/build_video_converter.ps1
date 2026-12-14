param(
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$engine = Join-Path $root 'external/media-tools/imageio_ffmpeg/binaries/ffmpeg-win-x86_64-v9.0.2.exe'
$notice = Join-Path $PSScriptRoot 'video-converter/FFmpeg-许可.txt'
$dndNotice = Join-Path $PSScriptRoot 'video-converter/TkDnD-许可.txt'
$work = Join-Path $root 'build/video-converter'
$release = Join-Path $root 'releases/视频转换器'
$name = 'AMOLED-Media-Converter'
if (!(Test-Path -LiteralPath $engine) -or !(Test-Path -LiteralPath $notice) -or !(Test-Path -LiteralPath $dndNotice)) {
    throw '缺少 FFmpeg 9.0.2 或对应的许可证文件'
}
New-Item -ItemType Directory -Force $work, $release | Out-Null
$pillowLicense = & $Python -c "from importlib.metadata import distribution; d=distribution('Pillow'); print(next(d.locate_file(p) for p in d.files if p.name=='LICENSE'))"
if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $pillowLicense)) {
    throw '缺少 Pillow 或对应的许可证文件'
}
$embeddedPillowLicense = Join-Path $work 'Pillow-LICENSE.txt'
Copy-Item -LiteralPath $pillowLicense -Destination $embeddedPillowLicense
$embeddedEngine = Join-Path $work 'ffmpeg.exe'
Copy-Item -LiteralPath $engine -Destination $embeddedEngine
$options = @(
    '--noconfirm', '--onefile', '--windowed', '--noupx', '--name', $name, '--exclude-module', 'numpy',
    '--distpath', $release, '--workpath', $work, '--specpath', $work,
    '--add-data', "$embeddedEngine;.", '--add-data', "$notice;.", '--add-data', "$embeddedPillowLicense;.",
    '--add-data', "$dndNotice;.",
    (Join-Path $PSScriptRoot 'video_converter_gui.py')
)
& $Python -m PyInstaller @options
if ($LASTEXITCODE -ne 0) { throw "PyInstaller 编译失败 ($LASTEXITCODE)" }
Get-Item -LiteralPath (Join-Path $release "$name.exe") | Select-Object FullName, Length
