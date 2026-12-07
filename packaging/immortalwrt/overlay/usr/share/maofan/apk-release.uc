'use strict';
import { readfile } from 'fs';

const REPO = 'https://github.com/Dickgay/luci-theme-maofan';
const PACKAGE = 'luci-maofan-bundle';
const version_pattern = /^([0-9]+)\.([0-9]+)\.([0-9]+)-r([0-9]+)$/;

function version_parts(version) {
	let parts = match(version, version_pattern);
	return parts && map(slice(parts, 1), (part) => +part);
}

function newer(left, right) {
	for (let i = 0; i < 4; i++) {
		if (left[i] != right[i])
			return left[i] > right[i];
	}
	return false;
}

function asset(release, name, limit) {
	for (let entry in release.assets ?? []) {
		if (entry.name == name && entry.state == 'uploaded' &&
		    entry.size > 0 && entry.size <= limit &&
		    match(entry.digest ?? '', /^sha256:[a-f0-9]{64}$/))
			return substr(entry.digest, 7);
	}
	return null;
}

function select_release(releases, firmware, current, requested) {
	let best = null;
	let max = version_parts(current);
	let suffix = '-immortalwrt-' + firmware + '-x86-64';
	for (let release in releases) {
		if (release.draft !== false || release.prerelease !== false || !release.published_at ||
		    type(release.tag_name) != 'string' || length(release.tag_name) <= length(suffix) + 1)
			continue;
		let tag = release.tag_name;
		let version = substr(tag, 1, length(tag) - length(suffix) - 1);
		if (tag != 'v' + version + suffix || (requested && version != requested))
			continue;
		let parts = version_parts(version);
		if (!parts || !newer(parts, max))
			continue;
		let apk = PACKAGE + '-' + version + '.apk';
		let apk_digest = asset(release, apk, 8 * 1024 * 1024);
		let sums_digest = asset(release, 'SHA256SUMS', 4096);
		if (!apk_digest || !sums_digest)
			continue;
		max = parts;
		best = {
			version,
			date: substr(release.published_at, 0, 10),
			release_url: REPO + '/releases/tag/' + tag,
			download_url: REPO + '/releases/download/' + tag,
			apk,
			apk_digest,
			sums_digest
		};
	}
	return best;
}

try {
	let source = ARGV[0], firmware = ARGV[1], current = ARGV[2], requested = ARGV[3];
	let releases = json(readfile(source));
	if (type(releases) != 'array' || !match(firmware, /^[0-9]+\.[0-9]+\.[0-9]+$/) ||
	    !version_parts(current))
		exit(1);
	let update = select_release(releases, firmware, current, requested);
	print({ ok: true, current, available: !!update, update }, '\n');
} catch (e) {
	exit(1);
}
