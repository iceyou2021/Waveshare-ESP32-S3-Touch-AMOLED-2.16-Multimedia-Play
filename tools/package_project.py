"""Bundle the current native project, with explicit dependency/data boundaries."""
from pathlib import Path
import hashlib
import json
import re
import shutil
import zipfile


def project_version(root):
    return re.search(r'project\(amoled_media VERSION ([\d.]+)\)',
                     (root / 'CMakeLists.txt').read_text(encoding='utf-8'))[1]


def collect_files(root, version):
    files = {}
    directories = ['firmware', 'managed_components', 'tools', 'docs',
                   'external/fonts', 'test-media', f'releases/{version}', 'config',
                   '完整16MB闪存备份', '视频转换器']
    for directory in directories:
        for path in (root / directory).rglob('*'):
            if not path.is_file():
                continue
            relative = path.relative_to(root)
            if any(x in {'.git', '__pycache__'} for x in relative.parts):
                continue
            if path.suffix.lower() in {'.log', '.zip', '.pyc'}:
                continue
            if relative.parts[0] == 'docs' and path.name.startswith('PXA'):
                continue
            files[relative.as_posix()] = path
    for name in ['.gitignore', 'CMakeLists.txt', 'README.md', 'RELEASE_NOTES.md',
                 '00-先看我-发布包说明.md', 'dependencies.lock',
                 'partitions.csv', 'sdkconfig.defaults', '归档说明.md', '改动列表.md',
                 'releases/视频转换器/AMOLED-Media-Converter.exe']:
        path = root / name
        if path.is_file():
            files[name] = path
    assert not any('/pxa_games/' in n or '/wamr/' in n or n.endswith('.pxa') or
                   'publisher-private' in n or n.startswith('backups/') for n in files)
    return files


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def make_manifest(files, version):
    return {'version': version, 'release': f'{version}-native-no-pxa',
            'files': {name: {'size': path.stat().st_size, 'sha256': digest(path)}
                      for name, path in sorted(files.items())}}


def main():
    root = Path(__file__).resolve().parents[1]
    version = project_version(root)
    files = collect_files(root, version)
    folder = root / 'releases' / f'AMOLED-Media-Project-{version}'
    archive = Path(str(folder) + '.zip')
    # A fresh directory avoids silently retaining files from an older snapshot.
    folder.mkdir(exist_ok=False)
    manifest = make_manifest(files, version)
    manifest_path = root / 'PACKAGE-MANIFEST.json'
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    files['PACKAGE-MANIFEST.json'] = manifest_path
    for name, source in files.items():
        target = folder / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as output:
        for name in sorted(files):
            output.write(folder / name, f'{folder.name}/{name}')
    with zipfile.ZipFile(archive) as package:
        members = {n for n in package.namelist() if not n.endswith('/')}
        assert members == {f'{folder.name}/{name}' for name in files}
        for name, expected in manifest['files'].items():
            data = package.read(f'{folder.name}/{name}')  # Also verifies ZIP CRC.
            assert len(data) == expected['size']
            assert hashlib.sha256(data).hexdigest() == expected['sha256'], name
        assert json.loads(package.read(f'{folder.name}/PACKAGE-MANIFEST.json')) == manifest
    sha = digest(archive)
    Path(str(archive) + '.sha256').write_text(f'{sha}  {archive.name}\n', encoding='utf-8')
    print(json.dumps({'archive': str(archive), 'bytes': archive.stat().st_size,
                      'files': len(files), 'sha256': sha, 'verified': True}, ensure_ascii=False))


if __name__ == '__main__':
    main()
