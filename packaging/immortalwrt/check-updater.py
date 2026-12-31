"""Run release selection tests with the ucode shipped in the built image."""
import json
from pathlib import Path
import subprocess
import sys

root = Path(sys.argv[1])
firmware = sys.argv[2]
script = '/usr/share/maofan/apk-release.uc'

# The signed x86 APK has one update operation. In particular, the optional
# upstream screen installer must never turn into a full dashboard update.
resources = root / 'www/luci-static/resources'
dashboard = (resources / 'maofan/dashboard.js').read_text()
overview = (resources / 'view/maofan/overview.js').read_text()
assert dashboard.count('api.upgradeStart(') == 1 and 'api.upgradeCheck()' in dashboard
assert "params: ['target']," in overview and 'upgradeCheck: upgradeCheck' in overview
assert all(name not in dashboard + overview for name in ('screen_only', 'use_mirror'))
methods = json.loads(subprocess.check_output(['chroot', root, '/usr/libexec/rpcd/maofan', 'list']))
assert methods['upgrade_start'] == {'target': ''} and methods['upgrade_check'] == {}


def release(version, target=firmware, **overrides):
    return {
        'draft': False,
        'prerelease': False,
        'published_at': '2026-12-07T00:00:00Z',
        'tag_name': f'v{version}-immortalwrt-{target}-x86-64',
        'assets': [
            {'name': name, 'state': 'uploaded', 'digest': 'sha256:' + 'b' * 64, 'size': 12}
            for name in (f'luci-maofan-bundle-{version}.apk', 'SHA256SUMS')
        ],
        **overrides,
    }


fixture = '/tmp/maofan-release-fixture.json'
(root / fixture.lstrip('/')).write_text(json.dumps([
    release('99.1.0-r1', '99.0.1'),
    release('99.1.1-r1', draft=True),
    release('99.1.2-r1', prerelease=True),
    release('99.1.3-r1', assets=[]),
    release('1.2.0-r2'),
    release('1.2.0-r10'),
    release('1.1.9-r99'),
]))


def check(current, target, expected):
    result = json.loads(subprocess.check_output([
        'chroot', root, '/usr/bin/ucode', script, fixture, firmware, current, target,
    ]))
    assert result['ok'] and result['current'] == current, result
    assert result['available'] == (expected is not None), result
    assert (result['update'] or {}).get('version') == expected, result


check('1.2.0-r1', '', '1.2.0-r10')
check('1.2.0-r1', '1.2.0-r2', '1.2.0-r2')
check('1.2.0-r2', '1.2.0-r2', None)
check('1.2.0-r10', '', None)
print('MaoFan native APK release selection passed')
