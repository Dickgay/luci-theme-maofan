"""Adapt the upstream dashboard and RPC wiring in the staged APK only."""
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
version = sys.argv[2]


def replace(text, old, new):
    if text.count(old) != 1:
        raise SystemExit(f'Upstream updater code changed near: {old[:100]}')
    return text.replace(old, new, 1)


def section(text, start, end, new=''):
    first = text.index(start)
    last = text.index(end, first + len(start))
    return text[:first] + new + text[last:]


def edit(path, transform):
    file = root / path
    file.write_text(transform(file.read_text()))


def dashboard(text):
    text = replace(text, "var VERSION = '" + version.split('-')[0] + "';", f"var VERSION = '{version}';")
    text = section(text, '\tfunction normalizeUpdatePayload', '\tfunction copyText')
    text = section(text, '\tfunction selectElementText', '\tfunction createUpdateModal')
    text = section(text, '\t\tvar mirrorCheck', '\t\tvar upgStageEl')
    text = section(text, '\t\tvar cmdLabel', '\t\tvar body =', '''\t\tvar keyHelp = el('p', 'mf-note', '在线升级需要先在「系统 → 管理权 → 软件包仓库公钥」导入本项目的发布公钥。');

''')
    text = replace(text, 'notesList,\n\t\t\tmirrorRow,\n\t\t\tupgBox,\n\t\t\tcmdWrap', 'notesList,\n\t\t\tkeyHelp,\n\t\t\tupgBox')
    text = replace(text, "localStorage.removeItem('maofan-update-cache')", "localStorage.removeItem('maofan-apk-update-cache')")
    text = replace(text, '\t\t\tmirrorCheck.disabled = upgrading;\n', '')
    text = replace(text, "\t\t\t\tif (st && st.ok !== false)\n\t\t\t\t\trenderUpgradeState(st);", """\t\t\t\tif (st && st.ok !== false && st.state !== 'idle' &&
				    (st.state === 'running' || (currentInfo && st.version === currentInfo.version)))
					renderUpgradeState(st);
				else if (upgrading)
					pollTimer = setTimeout(pollUpgradeStatus, 1000);""")
    text = replace(text, '\t\t\t\t\tuse_mirror: !!mirrorCheck.checked,\n', '')
    text = section(text, '\t\tcopyCmdBtn.onclick', '\t\tignoreBtn.onclick')
    text = replace(text, "\t\t\t\tmirrorRow.style.display = canOnline ? '' : 'none';\n", '')
    text = section(text, '\t\t\t\tif (info.install_cmd)', '\t\t\t\tif (info.release_url)')
    text = replace(text, "'包含界面优化与问题修复，建议升级到最新版本。'", "'此版本与当前 ImmortalWrt 系统匹配。'")
    text = replace(text, "'https://github.com/huladabang/luci-theme-maofan'", "'https://github.com/Dickgay/luci-theme-maofan'")
    text = section(text, '\t\t\t\tvar updUrl', '\t\t\t} finally {\n\t\t\t\tcheckUpdBtn.disabled', '''\t\t\t\tvar result = await fetchUpdateInfo();
				if (result.available) {
					try { localStorage.removeItem('maofan-update-dismissed'); } catch (e) {}
					applyUpdateInfo(result.update);
					close();
					if (updateModal)
						updateModal.open(result.update);
				} else {
					applyUpdateInfo(null);
					setMsg('没有适用于当前系统的新版 APK（已安装 v' + result.current + '）', false);
				}
			} catch (e) {
				setMsg(e.message || '检查更新失败，请确认路由器的外网连接后重试', true);
''')
    text = replace(text, '''		if (!info || !ui || !ui.updatePill)
			return;
		if (core.compareVersion(info.version, VERSION) <= 0) {''', '''		if (!ui || !ui.updatePill)
			return;
		if (!info) {
			latestUpdateInfo = null;''')
    return section(text, '\tfunction fetchUpdateInfo(', '\tasync function triggerNat()', '''	async function fetchUpdateInfo() {
		var result = await api.upgradeCheck();
		if (!result || result.ok !== true)
			throw Error((result && result.error) || '未能读取 APK 更新信息');
		try {
			localStorage.setItem('maofan-apk-update-cache', JSON.stringify({
				version: VERSION, ts: Date.now(), info: result.update
			}));
		} catch (e) {}
		return result;
	}

	function maybeCheckUpdate(cfgObj) {
		if (updateChecked || !cfgObj || cfgObj.enabled === false || !api.upgradeCheck)
			return;
		updateChecked = true;
		try {
			var cached = JSON.parse(localStorage.getItem('maofan-apk-update-cache'));
			if (cached && cached.version === VERSION && Date.now() - cached.ts < 86400000) {
				applyUpdateInfo(cached.info);
				return;
			}
		} catch (e) {}
		setTimeout(function() {
			if (!stopped)
				fetchUpdateInfo().then(function(result) {
					if (!stopped)
						applyUpdateInfo(result.update);
				}).catch(function() {});
		}, 1500);
	}

''')


def overview(text):
    text = replace(text, "params: ['use_mirror', 'target'],", "params: ['target'],")
    text = replace(text, 'var upgradeStatus =', '''var upgradeCheck = rpc.declare({
	object: 'maofan',
	method: 'upgrade_check',
	expect: {}
});

var upgradeStatus =''')
    return replace(text, "return upgradeStart(opts.use_mirror !== false, opts.target ? String(opts.target) : '');\n\t\t\t},", "return upgradeStart(opts.target ? String(opts.target) : '');\n\t\t\t},\n\t\t\tupgradeCheck: upgradeCheck,")


def rpc(text):
    text = replace(text, '"upgrade_start":{"use_mirror":true,"target":""}', '"upgrade_check":{},"upgrade_start":{"target":""}')
    return replace(text, '   upgrade_start)', '   upgrade_check) exec /usr/libexec/maofan-upgrade.sh check ;;\n   upgrade_start)')


def upgrade(text):
    text = replace(text, '请查看日志或改用 SSH 命令升级', '请查看日志后重试')
    text = section(text, '\tlet use_mirror', '\t// Run detached', '''	let target = (type(req.target) == 'string') ? trim(req.target) : '';
	if (!match(target, /^[0-9]+\\.[0-9]+\\.[0-9]+-r[0-9]+$/))
		reply({ ok: false, error: '目标 APK 版本号格式不正确' });

	let args = "install '" + target + "'";

''')
    return replace(text, '\t\tuse_mirror: use_mirror,\n\t\ttarget: length(target) ? target : null', '\t\ttarget: target')


edit('www/luci-static/resources/maofan/dashboard.js', dashboard)
edit('www/luci-static/resources/view/maofan/overview.js', overview)
edit('usr/libexec/rpcd/maofan', rpc)
edit('usr/share/maofan/upgrade.uc', upgrade)
acl_file = root / 'usr/share/rpcd/acl.d/luci-app-maofan.json'
acl = json.loads(acl_file.read_text())
acl['luci-app-maofan']['read']['ubus']['maofan'].append('upgrade_check')
acl_file.write_text(json.dumps(acl, indent='\t') + '\n')
edit('usr/share/maofan/snapshot.uc', lambda text: replace(text, ",\n\t\turl: trim(cfg.get('maofan', 'main', 'update_url') ?? '') || 'https://mao.fan/openwrt/theme/latest.json'", ''))
edit('etc/config/maofan', lambda text: replace(text, "\toption update_url 'https://mao.fan/openwrt/theme/latest.json'\n", ''))
