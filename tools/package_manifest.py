"""Update the manifest using the same explicit files as the native project bundle."""
from pathlib import Path
import json
from package_project import collect_files, make_manifest, project_version
root = Path(__file__).resolve().parents[1]
version = project_version(root)
manifest = make_manifest(collect_files(root, version), version)
(root / 'PACKAGE-MANIFEST.json').write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
print(f"PACKAGE-MANIFEST.json: version={version} files={len(manifest['files'])}")
