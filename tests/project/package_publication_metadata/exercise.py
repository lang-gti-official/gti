"""Exercise local parsing and offline publication policy in an isolated Git tree."""
import json
import os
from pathlib import Path
import subprocess
import sys

GTI = str(Path(sys.argv[1]).resolve())
ROOT = Path.cwd()
PACKAGE = ROOT / 'producer'
PACKAGE.mkdir()
(PACKAGE / 'src').mkdir()
(PACKAGE / 'src/lib.gti').write_text('export module fixture;\nexport namespace fixture { int value() { return 1; } }\n')
BASE = 'manifest-version = 1\n[package]\nname = "fixture"\nversion = "1.0.0"\n'
GOOD = {'description': 'Publication fixture', 'license': 'MIT'}
ENV = dict(os.environ, GTI_REGISTRY_CONFIG=str(ROOT / 'must-not-read.toml'))


def manifest(fields):
    (PACKAGE / 'gti.toml').write_text(
        BASE + ''.join(f'{key} = {json.dumps(value)}\n' for key, value in fields.items()))


def git(*args):
    subprocess.run(['git', '-c', 'core.fsmonitor=false', *args], cwd=PACKAGE,
                   check=True, capture_output=True, timeout=10)


def run(*args, error=None):
    result = subprocess.run([GTI, *args], cwd=PACKAGE, env=ENV,
                            text=True, capture_output=True, timeout=10)
    output = result.stdout + result.stderr
    assert 'Internal compiler error' not in output, output
    if error:
        assert result.returncode != 0 and error in output, (args, output)
    else:
        assert result.returncode == 0, (args, output)
    return output if error else result.stdout


manifest({})
git('init', '-q')
git('add', 'gti.toml', 'src')
local = json.loads(run('metadata'))
assert all(local['package'][key] is None for key in ('description', 'license', 'licenseFile'))
run('check')
(PACKAGE / 'gti.toml').write_text(BASE.replace('fixture', 'Agency'))
for option in [('--publisher', 'gti-development'), ('--name', 'gti-development/Agency')]:
    error = run('publish', *option, '--dry-run', error='Shelf package names must be lowercase')
    assert "gti.toml:3:8:" in error and "Use 'agency'" in error, error
manifest({})
assert "gti.toml:2:1:" in run('publish', '--publisher', 'acme', '--dry-run',
                             error='requires a non-empty [package] description')
run('publish', '--dry-run', error='requires a non-empty [package] description')
manifest(GOOD)
(PACKAGE / 'gti.lock').write_text('local lock')
git('add', 'gti.lock')
error = run('publish', '--publisher', 'acme', '--dry-run', error='GTI-B1718')
assert 'gti.lock:1:1:' in error and 'Git-tracked lockfile' in error, error
git('rm', '--cached', '-f', 'gti.lock')
# The development path is mandatory and the registry is never a fallback.
manifest(GOOD)
path = PACKAGE / 'gti.toml'
helper = PACKAGE / 'packages/tailwind'
(helper / 'src').mkdir(parents=True)
(helper / 'gti.toml').write_text(BASE.replace('fixture', 'tailwind'))
(helper / 'src/lib.gti').write_text('export module main;\nexport int scale() { return 2; }\n')
(PACKAGE / 'packages/tailwind-extra').write_text('preserve sibling')
git('add', 'packages')
dual = (path.read_text() + '[dependencies]\n'
        'theme = { path = "packages/tailwind", registry = "shelf", '
        'package = "acme/tailwind", version = "^1.0" }\n')
path.write_text(dual)
preview = run('publish', '--publisher', 'acme', '--dry-run')
assert 'packages/tailwind/' not in preview and 'packages/tailwind-extra' in preview, preview
run('package', '--output', 'fixture.gtipkg')
run('package', 'verify', 'fixture.gtipkg')
assert path.read_text() == dual and (PACKAGE / 'gti.lock').read_text() == 'local lock'
for changed, message in [
    (dual.replace('^1.0', '=2.0.0'), 'does not satisfy publication requirement'),
    (dual.replace('^1.0', 'latest'), 'SemVer publication requirement'),
    (dual.replace('packages/tailwind', 'missing'), 'GTI-B1103'),
    (dual.replace('path =', 'git = "bad", path ='), 'GTI-B1006'),
    (dual.split(', registry')[0] + ' }\n', 'registry-only'),
]:
    path.write_text(changed)
    run('publish', '--publisher', 'acme', '--dry-run', error=message)
path.write_text(dual.replace('^1.0', '=2.0.0'))
run('metadata', error='does not satisfy publication requirement')
path.write_text(dual)
run('metadata')

manifest({'description': 'Description'})
run('publish', '--dry-run', error='requires [package] license')
for fields, error in [
    ({**GOOD, 'description': ' \t\n'}, 'non-empty'),
    ({**GOOD, 'description': 42}, 'GTI-B1004'),
    ({**GOOD, 'license': []}, 'GTI-B1004'),
    ({**GOOD, 'license-file': False}, 'GTI-B1004'),
]:
    manifest(fields)
    run('publish', '--dry-run', error=error)
for expression in ['MIT', 'mit', 'Apache-2.0 OR MIT', '(MIT OR BSD-3-Clause) AND Apache-2.0',
                   'GPL-2.0+ WITH Classpath-exception-2.0', '(MIT)OR(Apache-2.0)',
                   '(' * 32 + 'MIT' + ')' * 32]:
    manifest({**GOOD, 'license': expression})
    assert 'nothing uploaded' in run('publish', '--dry-run')
for expression in ['', 'M1T', 'MIT AND', 'AND MIT', 'MIT Apache-2.0', 'MIT or Apache-2.0',
                   'MIT WITH Unknown-exception', '(MIT OR BSD-3-Clause) WITH LLVM-exception',
                   'MIT +', 'MIT+AND MIT', 'MIT WITH(LLVM-exception)', 'MIT)', '(MIT',
                   'LicenseRef-Custom', 'DocumentRef-doc:LicenseRef-Custom',
                   '(' * 33 + 'MIT' + ')' * 33, 'MIT ' * 1025]:
    manifest({**GOOD, 'license': expression})
    run('publish', '--dry-run', error='valid SPDX expression')
for filename in ['', '../LICENSE', '/LICENSE', 'C:/LICENSE', 'dir/../LICENSE',
                 './LICENSE', 'dir\\LICENSE', 'dir//LICENSE', 'dir/']:
    manifest({**GOOD, 'license-file': filename})
    run('publish', '--dry-run', error='relative file path')
manifest({'description': GOOD['description'], 'license-file': 'LICENSE'})
run('publish', '--dry-run', error='Git-tracked regular file')
(PACKAGE / 'LICENSE').write_text('Custom licensing terms\n')
run('publish', '--dry-run', error='Git-tracked regular file')
git('add', 'LICENSE')
assert 'nothing uploaded' in run('publish', '--dry-run')
manifest({**GOOD, 'license': 'LicenseRef-Custom OR MIT', 'license-file': 'LICENSE'})
assert 'nothing uploaded' in run('publish', '--dry-run')
manifest({**GOOD, 'license': 'M1T', 'license-file': 'LICENSE'})
run('publish', '--dry-run', error='valid SPDX expression')
manifest({**GOOD, 'license-file': 'LICENSE'})
metadata = json.loads(run('metadata'))
for package in [metadata['package'], *metadata['workspace']['packages']]:
    assert package['description'] == GOOD['description']
    assert package['license'] == 'MIT' and package['licenseFile'] == 'LICENSE'
(PACKAGE / 'LICENSE').write_text(' \n\t')
run('publish', '--dry-run', error='non-empty Git-tracked regular file')
(PACKAGE / 'LICENSE').unlink()
(PACKAGE / 'LICENSE').mkdir()
run('publish', '--dry-run', error='GTI-B1722')
(PACKAGE / 'LICENSE').rmdir()
(ROOT / 'outside').write_text('Outside terms')
(PACKAGE / 'LICENSE').symlink_to(ROOT / 'outside')
run('publish', '--dry-run', error='GTI-B1718')
print('package publication metadata checks passed')
