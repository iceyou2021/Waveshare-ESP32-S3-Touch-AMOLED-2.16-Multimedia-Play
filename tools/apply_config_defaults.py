"""Apply selected project defaults to an existing generated sdkconfig."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument('keys', nargs='+')
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
settings = {}
for line in (root / 'sdkconfig.defaults').read_text().splitlines():
    if line.startswith('CONFIG_') and '=' in line:
        key, value = line.split('=', 1)
        if key.removeprefix('CONFIG_') in args.keys:
            settings[key] = value
if len(settings) != len(set(args.keys)):
    raise SystemExit('Requested setting missing from sdkconfig.defaults')
path = root / 'sdkconfig'
lines = path.read_text().splitlines()
lines = [line for line in lines if not any(
    line.startswith(key + '=') or line == '# ' + key + ' is not set'
    for key in settings)]
for key, value in settings.items():
    lines.append('# ' + key + ' is not set' if value == 'n' else key + '=' + value)
path.write_text('\n'.join(lines) + '\n')
print('Applied settings:', ', '.join(settings))
