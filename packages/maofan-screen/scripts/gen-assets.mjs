#!/usr/bin/env node
// Generates packages/maofan-screen/src/assets.h with 4-bit anti-aliased
// PingFang SC / SF Pro Display glyphs and MaoFan Cat logo bitmaps.
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import os from 'node:os';

const CHROME = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const ROOT = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..');
const OUT_H = path.join(ROOT, 'src', 'assets.h');
const CAT_SVG_PATH = path.resolve(ROOT, '../luci-theme-maofan/htdocs/luci-static/maofan/cat-logo.svg');

const catSvg = fs.readFileSync(CAT_SVG_PATH, 'utf8');
const pathMatch = catSvg.match(/d="([^"]+)"/);
if (!pathMatch) throw new Error('Cannot extract cat-logo.svg path');
const CAT_D = pathMatch[1];

const ASCII = Array.from({ length: 95 }, (_, i) => String.fromCharCode(32 + i)).join('');
const SYMS = '↑↓↩●☀☾·°—';
const CN = '实时流量上传下载今日总量上网状态在线离线类型全锥形极佳受限端口对称公网直连检测中未知网关延迟硬件加速软件卸载关闭开启拥塞算法监控核内存闪温度云帆桌搭周一二三四五六日月台亮度息屏返回原厂无可用未暂';

function uniqueSorted(str) {
  return [...new Set([...str])].sort((a, b) => a.codePointAt(0) - b.codePointAt(0));
}

const FONTS = [
  { name: 'font_46', size: 46, weight: 800, family: '"SF Pro Display", -apple-system, sans-serif', chars: uniqueSorted('0123456789:') },
  { name: 'font_36', size: 36, weight: 800, family: '"SF Pro Display", "PingFang SC", -apple-system, sans-serif', chars: uniqueSorted('0123456789NAT 公网直连未检测') },
  { name: 'font_34', size: 34, weight: 800, family: '"SF Pro Display", -apple-system, sans-serif', chars: uniqueSorted('0123456789.-') },
  { name: 'font_20', size: 20, weight: 800, family: '"SF Pro Display", "PingFang SC", -apple-system, sans-serif', chars: uniqueSorted('0123456789.%°msKMGTPB/- 无') },
  { name: 'font_15', size: 15, weight: 700, family: '"PingFang SC", -apple-system, sans-serif', chars: uniqueSorted(ASCII + SYMS + CN) },
  { name: 'font_13', size: 13, weight: 700, family: '"PingFang SC", -apple-system, sans-serif', chars: uniqueSorted(ASCII + SYMS + CN) },
];

const ICONS = [
  { name: 'icon_cat_sm', w: 15, h: 17 },
  { name: 'icon_cat_lg', w: 40, h: 44 },
];

const html = `<!doctype html><html><head><meta charset="utf-8"></head><body><pre id="out"></pre><script>
const FONTS = ${JSON.stringify(FONTS)};
const ICONS = ${JSON.stringify(ICONS)};
const CAT_D = ${JSON.stringify(CAT_D)};

function pack4(alphaArr) {
  const bytes = [];
  for (let i = 0; i < alphaArr.length; i += 2) {
    const a = alphaArr[i] & 0x0f;
    const b = (i + 1 < alphaArr.length) ? (alphaArr[i + 1] & 0x0f) : 0;
    bytes.push((a << 4) | b);
  }
  return bytes;
}

function renderFonts() {
  const c = document.createElement('canvas');
  c.width = 128; c.height = 128;
  const ctx = c.getContext('2d', { willReadFrequently: true });
  const results = [];

  for (const f of FONTS) {
    ctx.font = f.weight + ' ' + f.size + 'px ' + f.family;
    ctx.textBaseline = 'alphabetic';
    const baseY = 84;
    const baseX = 24;
    const glyphs = [];
    const bitmapBytes = [];
    let ascent = Math.round(f.size * 0.85);
    let descent = Math.round(f.size * 0.2);

    for (const ch of f.chars) {
      const cp = ch.codePointAt(0);
      ctx.clearRect(0, 0, c.width, c.height);
      ctx.font = f.weight + ' ' + f.size + 'px ' + f.family;
      ctx.fillStyle = '#ffffff';
      const m = ctx.measureText(ch);
      const adv = Math.max(1, Math.round(m.width));
      ctx.fillText(ch, baseX, baseY);

      const img = ctx.getImageData(0, 0, c.width, c.height).data;
      let minX = c.width, minY = c.height, maxX = -1, maxY = -1;
      for (let y = 0; y < c.height; y++) {
        for (let x = 0; x < c.width; x++) {
          const a = img[(y * c.width + x) * 4 + 3];
          if (a >= 12) {
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
          }
        }
      }
      if (maxX < minX) {
        glyphs.push({ cp, w: 0, h: 0, ox: 0, oy: 0, adv, off: 0 });
      } else {
        const w = maxX - minX + 1;
        const h = maxY - minY + 1;
        const ox = minX - baseX;
        const oy = minY - baseY;
        const raw = [];
        for (let y = minY; y <= maxY; y++) {
          for (let x = minX; x <= maxX; x++) {
            const a = img[(y * c.width + x) * 4 + 3];
            raw.push(Math.min(15, Math.round(a / 17)));
          }
        }
        const off = bitmapBytes.length;
        const packed = pack4(raw);
        for (const b of packed) bitmapBytes.push(b);
        glyphs.push({ cp, w, h, ox, oy, adv, off });
      }
    }
    results.push({ name: f.name, size: f.size, ascent, descent, glyphs, data: bitmapBytes });
  }
  return results;
}

function renderIcons() {
  const results = [];
  const p = new Path2D(CAT_D);
  for (const ic of ICONS) {
    const c = document.createElement('canvas');
    c.width = ic.w; c.height = ic.h;
    const ctx = c.getContext('2d', { willReadFrequently: true });
    ctx.clearRect(0, 0, ic.w, ic.h);
    const sx = ic.w / 166.0;
    const sy = ic.h / 184.0;
    ctx.scale(sx, sy);
    ctx.fillStyle = '#ffffff';
    ctx.fill(p, 'evenodd');
    const img = ctx.getImageData(0, 0, ic.w, ic.h).data;
    const raw = [];
    for (let i = 0; i < ic.w * ic.h; i++) {
      raw.push(Math.min(15, Math.round(img[i * 4 + 3] / 17)));
    }
    results.push({ name: ic.name, w: ic.w, h: ic.h, data: pack4(raw) });
  }
  return results;
}

const payload = { fonts: renderFonts(), icons: renderIcons() };
document.getElementById('out').textContent = JSON.stringify(payload);
</script></body></html>`;

const tmpHtml = path.join(os.tmpdir(), 'maofan_gen_assets.html');
fs.writeFileSync(tmpHtml, html, 'utf8');
const dom = execFileSync(CHROME, [
  '--headless=new', '--disable-gpu', '--dump-dom', `file://${tmpHtml}`
], { maxBuffer: 64 * 1024 * 1024 }).toString('utf8');
fs.unlinkSync(tmpHtml);

const m = dom.match(/<pre id="out">([\s\S]*?)<\/pre>/);
if (!m) throw new Error('Failed to extract rendered glyph JSON from Chrome DOM');
const payload = JSON.parse(m[1].replace(/&amp;/g, '&').replace(/&lt;/g, '<').replace(/&gt;/g, '>'));

function formatByteArray(arr) {
  const lines = [];
  for (let i = 0; i < arr.length; i += 20) {
    lines.push('    ' + arr.slice(i, i + 20).map(b => '0x' + b.toString(16).padStart(2, '0')).join(','));
  }
  return lines.join(',\n');
}

let out = `/* Auto-generated by scripts/gen-assets.mjs - DO NOT EDIT MANUALLY */\n`;
out += `#ifndef MAOFAN_SCREEN_ASSETS_H\n#define MAOFAN_SCREEN_ASSETS_H\n#include <stdint.h>\n\n`;
out += `typedef struct {\n    uint32_t cp;\n    uint8_t w, h;\n    int8_t ox, oy;\n    uint8_t adv;\n    uint32_t off;\n} mf_glyph_t;\n\n`;
out += `typedef struct {\n    uint8_t size;\n    uint8_t ascent;\n    uint16_t count;\n    const mf_glyph_t *glyphs;\n    const uint8_t *data;\n} mf_font_t;\n\n`;
out += `typedef struct {\n    uint8_t w, h;\n    const uint8_t *data;\n} mf_icon_t;\n\n`;

let totalBytes = 0;
for (const ic of payload.icons) {
  totalBytes += ic.data.length;
  out += `static const uint8_t ${ic.name}_data[${ic.data.length}] = {\n${formatByteArray(ic.data)}\n};\n`;
  out += `static const mf_icon_t ${ic.name} = { ${ic.w}, ${ic.h}, ${ic.name}_data };\n\n`;
}

for (const f of payload.fonts) {
  totalBytes += f.data.length;
  out += `static const uint8_t ${f.name}_data[${f.data.length}] = {\n${formatByteArray(f.data)}\n};\n`;
  out += `static const mf_glyph_t ${f.name}_glyphs[${f.glyphs.length}] = {\n`;
  for (const g of f.glyphs) {
    out += `    { 0x${g.cp.toString(16)}, ${g.w}, ${g.h}, ${g.ox}, ${g.oy}, ${g.adv}, ${g.off} },\n`;
  }
  out += `};\n`;
  out += `static const mf_font_t ${f.name} = { ${f.size}, ${f.ascent}, ${f.glyphs.length}, ${f.name}_glyphs, ${f.name}_data };\n\n`;
}

out += `#endif\n`;
fs.mkdirSync(path.dirname(OUT_H), { recursive: true });
fs.writeFileSync(OUT_H, out, 'utf8');
console.log(`Generated ${OUT_H} (${payload.fonts.length} fonts, ${payload.icons.length} icons, raw bitmap bytes: ${(totalBytes/1024).toFixed(1)} KB)`);
