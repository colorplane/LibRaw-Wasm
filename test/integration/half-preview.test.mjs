// The queued half-size opening, exact X-Trans averaging, and the shadow-color
// correction, all against small synthetic DNGs and plain JavaScript references.
import assert from 'node:assert/strict';
import {createServer} from 'node:http';
import {readFile} from 'node:fs/promises';
import {resolve, dirname, extname} from 'node:path';
import {fileURLToPath} from 'node:url';
import {chromium, webkit} from 'playwright';

const root = resolve(process.env.RAW_MODULE_ROOT || resolve(dirname(fileURLToPath(import.meta.url)), '../..'));
const server = createServer(async (req, res) => {
  res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
  if (req.url === '/') return res.end('<!doctype html><title>Colorplane half-size preview regression</title>');
  const path = resolve(root, '.' + req.url);
  if (!path.startsWith(root + '/')) return res.writeHead(403).end();
  try {
    res.setHeader('Content-Type', {'.js': 'text/javascript', '.wasm': 'application/wasm'}[extname(path)] || 'application/octet-stream');
    res.end(await readFile(path));
  } catch { res.writeHead(404).end(); }
});
await new Promise(done => server.listen(0, '127.0.0.1', done));
const browser = await (process.env.PW_BROWSER === 'webkit' ? webkit : chromium).launch({headless: true});
try {
  const page = await browser.newPage();
  page.on('pageerror', error => console.error(error));
  await page.goto(`http://127.0.0.1:${server.address().port}/`);
  const results = await page.evaluate(async () => {
    const {default: LibRaw} = await import('/dist/index.js');
    const check = (condition, message) => { if (!condition) throw Error(message); };
    const equal = (a, b, message) => {
      check(a.length === b.length, `${message}: length ${a.length} and ${b.length}`);
      for (let i = 0; i < a.length; i++) check(a[i] === b[i], `${message}: sample ${i} is ${a[i]}, not ${b[i]}`);
    };
    const xtrans = [1,1,0,1,1,2, 1,1,2,1,1,0, 2,0,1,0,2,1, 1,1,2,1,1,0, 1,1,0,1,1,2, 0,2,1,2,0,1];
    const bayer = [0,1,1,2];
    let seed = 1;
    const random = () => (seed = Math.imul(seed, 48271) >>> 0) / 4294967296;

    // One uncompressed 16-bit strip with a repeating color filter array.
    const dng = (width, height, cfa, sample) => {
      const side = Math.sqrt(cfa.length), entries = [], extra = [];
      const count = 14, dataStart = 8 + 2 + count * 12 + 4;
      const add = (tag, type, values) => {
        const size = {1: 1, 3: 2, 4: 4}[type], bytes = new Uint8Array(Math.max(4, values.length * size));
        const view = new DataView(bytes.buffer);
        values.forEach((value, i) => size === 1 ? view.setUint8(i, value) : size === 2
          ? view.setUint16(i * 2, value, true) : view.setUint32(i * 4, value, true));
        entries.push({tag, type, count: values.length, bytes});
      };
      add(254, 4, [0]); add(256, 4, [width]); add(257, 4, [height]); add(258, 3, [16]); add(259, 3, [1]);
      add(262, 3, [32803]); add(273, 4, [4096]); add(277, 3, [1]); add(278, 4, [height]);
      add(279, 4, [width * height * 2]); add(33421, 3, [side, side]); add(33422, 1, cfa);
      add(50706, 1, [1, 4, 0, 0]); add(50717, 4, [16383]);
      check(entries.length === count, 'The test DNG has an unexpected tag count');
      const file = new Uint8Array(4096 + width * height * 2), view = new DataView(file.buffer);
      file.set([73, 73, 42, 0, 8, 0, 0, 0]);
      view.setUint16(8, count, true);
      let next = dataStart;
      entries.forEach((entry, i) => {
        const at = 10 + i * 12;
        view.setUint16(at, entry.tag, true); view.setUint16(at + 2, entry.type, true); view.setUint32(at + 4, entry.count, true);
        if (entry.bytes.length > 4) { view.setUint32(at + 8, next, true); file.set(entry.bytes, next); next += entry.bytes.length + (entry.bytes.length & 1); }
        else file.set(entry.bytes, at + 8);
      });
      check(next <= 4096, 'The test DNG header is too large');
      const plane = new Uint16Array(width * height);
      for (let y = 0; y < height; y++) for (let x = 0; x < width; x++) plane[y * width + x] = sample(x, y);
      file.set(new Uint8Array(plane.buffer), 4096);
      return {plane, blob: new Blob([file])};
    };
    const average = (plane, width, height, cfa) => {
      const side = Math.sqrt(cfa.length), out = new Uint16Array(width * height);
      for (let y = 0, o = 0; y < height; y += 2) for (let x = 0; x < width; x += 2, o += 4) {
        const sums = [0, 0, 0, 0], counts = [0, 0, 0, 0];
        for (let site = 0; site < 4; site++) {
          const row = y + (site >> 1), column = x + (site & 1), value = plane[row * width + column];
          const channel = cfa[row % side * side + column % side];
          sums[channel] += value; counts[channel]++; sums[3] += value; counts[3]++;
        }
        for (let c = 0; c < 4; c++) out[o + c] = counts[c] ? Math.floor(sums[c] / counts[c]) : Math.floor(sums[3] / 4);
      }
      return out;
    };

    // Colorplane's rawMosaicColorRow(), for the whole mosaic.
    const balance = (source, stride, plan) => {
      const {left, top, width, height, black, white, xtrans, noise, redGain, blueGain, redOffset, greenOffset, blueOffset} = plan;
      const output = source.slice(), right = left + width, bottom = top + height;
      for (let y = top; y < bottom; y++) for (let x = left; x < right; x++) {
        const i = (y * stride + x) * 4;
        const r = source[i] - redOffset, g = source[i + 1] - greenOffset, b = source[i + 2] - blueOffset;
        if (source[i] < white) output[i] = Math.max(0, r);
        if (source[i + 1] < white) output[i + 1] = Math.max(0, g);
        if (source[i + 2] < white) output[i + 2] = Math.max(0, b);
        if (xtrans && r === g && b === g && g === source[i + 3] && g > black && g < white) {
          let red = 0, green = 0, blue = 0;
          for (let dy = -1; dy <= 1; dy++) for (let dx = -1; dx <= 1; dx++) {
            if (y + dy < top || y + dy >= bottom || x + dx < left || x + dx >= right || (!dx && !dy)) continue;
            const j = ((y + dy) * stride + x + dx) * 4;
            const weight = 1 / (1 + Math.abs(source[j + 1] - g) / (g - black));
            red += weight * (source[j] - black); green += weight * (source[j + 1] - black); blue += weight * (source[j + 2] - black);
          }
          if (green > 0) {
            const scale = (g - black) / green;
            output[i] = Math.round(Math.min(white, black + Math.max(0, red * scale)));
            output[i + 2] = Math.round(Math.min(white, black + Math.max(0, blue * scale)));
          }
          continue;
        }
        if (!noise || source[i] >= white || source[i + 1] >= white || source[i + 2] >= white) continue;
        const level = ((r - black) * redGain + 2 * (g - black) + (b - black) * blueGain) / 4;
        if (level >= 20 * noise) continue;
        let red = 0, green = 0, blue = 0, count = 0;
        for (let dy = -2; dy <= 2; dy++) for (let dx = -2; dx <= 2; dx++) {
          if (y + dy < top || y + dy >= bottom || x + dx < left || x + dx >= right) continue;
          const j = ((y + dy) * stride + x + dx) * 4, near = source[j + 1];
          if (Math.abs(near - source[i + 1]) > 4 * noise + Math.max(0, level) * .5) continue;
          if (xtrans && source[j] === near && source[j + 2] === near && source[j + 3] === near) continue;
          red += source[j] - redOffset - black; green += near - greenOffset - black; blue += source[j + 2] - blueOffset - black; count++;
        }
        if (!count) continue;
        const mean = (red * redGain + 2 * green + blue * blueGain) / (4 * count);
        const spread = Math.max(Math.abs(red * redGain - green), Math.abs(blue * blueGain - green)) / count;
        const confidence = Math.min(1, Math.max(0, mean / noise), Math.max(mean / (6 * noise), spread / (3 * noise)));
        const signal = Math.max(0, level), scale = mean > 0 ? confidence * signal / (mean * count) : 0;
        const gray = (1 - confidence) * signal, t = Math.min(1, Math.max(0, (level / noise - 4) / 16));
        const blend = 1 - t * t * (3 - 2 * t), clip = value => Math.round(Math.min(white, Math.max(0, value)));
        output[i] = clip(r + blend * (black + red * scale + gray / redGain - r));
        output[i + 1] = clip(g + blend * (black + green * scale + gray - g));
        output[i + 2] = clip(b + blend * (black + blue * scale + gray / blueGain - b));
      }
      return output;
    };

    const raw = new LibRaw(), passed = [];
    // 3 * 2 + 1 output columns past a whole vector, and a height that is not a multiple of six.
    const width = 1238, height = 1010, half = width / 2, halfHeight = height / 2;
    for (const [name, cfa, pattern] of [['X-Trans', xtrans, 9], ['Bayer', bayer, 0xb4b4b4b4]]) {
      const {plane, blob} = dng(width, height, cfa, (x, y) => {
        // Noise around a black level of 512, a gradient, and clipped patches.
        const value = 512 + (x * .8 | 0) + (random() + random() - 1) * 90 + (cfa[(y % Math.sqrt(cfa.length)) * Math.sqrt(cfa.length) + x % Math.sqrt(cfa.length)] === 1 ? y * .3 : 0);
        return x > 1100 && y < 60 ? 65535 : Math.max(0, Math.min(65535, Math.round(value)));
      });
      const [opened, before, preview, after] = await Promise.all([
        raw.openBlob(blob), raw.metadata(true), raw.rawImageHalfPreview({shared: true}), raw.metadata(true)
      ]);
      check(opened.openMs >= 0 && before.raw_width === width && after.raw_height === height, `${name}: metadata`);
      check((after.filters >>> 0) === pattern, `${name}: filters ${after.filters >>> 0}`);
      check(preview.data.buffer instanceof SharedArrayBuffer, `${name}: the mosaic is not shared`);
      check(preview.preview_width === half && preview.preview_height === halfHeight && preview.max_dimension === half, `${name}: size`);
      const expected = average(plane, width, height, cfa);
      equal(preview.data, expected, `${name} half-size mosaic`);
      const ordinary = await raw.rawImagePreview(half);
      check(ordinary.data.buffer instanceof ArrayBuffer, `${name}: the ordinary mosaic is shared`);
      equal(ordinary.data, expected, `${name} ordinary mosaic`);
      const bounded = await raw.rawImageHalfPreview({maxDimension: 300});
      check(bounded.preview_width === 300, `${name}: bounded size`);
      equal(bounded.data, (await raw.rawImagePreview(300)).data, `${name} bounded mosaic`);

      const base = {left: 3, top: 2, width: half - 5, height: halfHeight - 3, black: 512, white: 16383,
        xtrans: pattern === 9, noise: 0, redGain: 2.13, blueGain: 1.57, redOffset: 0, greenOffset: 0, blueOffset: 0};
      for (const [label, change] of Object.entries({
        clean: {}, noisy: {noise: 37.25}, strong: {noise: 180.5}, offsets: {redOffset: 3, greenOffset: 1, blueOffset: 2},
        both: {noise: 61.9, redOffset: 5, greenOffset: 2, blueOffset: 4}, narrow: {noise: 44, left: 10, width: 3, top: 100, height: 2}
      })) {
        // Only Bayer sensors have per-channel offsets.
        const plan = {...base, ...change};
        if (plan.xtrans) plan.redOffset = plan.greenOffset = plan.blueOffset = 0;
        equal((await raw.rawImageBalancedPreview(half, plan)).data, balance(expected, half, plan), `${name} ${label} correction`);
      }
      // The worker reports C++ exceptions as an empty result or a rejection.
      const oversized = await raw.rawImageBalancedPreview(half, {...base, width: half}).catch(() => null);
      check(!oversized?.data, `${name}: an oversized plan was accepted`);
      passed.push(name);
    }

    // A failed open must not give the calls queued behind it an older mosaic.
    const failed = await Promise.allSettled([raw.openBlob(new Blob([new Uint8Array(5000)])), raw.rawImageHalfPreview({shared: true})]);
    check(!failed[0].value, 'A damaged file opened');
    check(!failed[1].value?.data, 'A damaged file returned a mosaic');
    const {plane, blob} = dng(64, 64, bayer, (x, y) => x * 900 + y);
    const [, small] = await Promise.all([raw.openBlob(blob), raw.rawImageHalfPreview()]);
    equal(small.data, average(plane, 64, 64, bayer), 'The mosaic after a failed open');
    // The same for a file that disappears before the worker reads it.
    const folder = await navigator.storage?.getDirectory?.().catch(() => null);
    const entry = await folder?.getFileHandle('missing.dng', {create: true}).catch(() => null);
    if (entry?.createWritable) {
      const writer = await entry.createWritable();
      await writer.write(blob);
      await writer.close();
      const missing = await entry.getFile();
      await folder.removeEntry('missing.dng');
      const [opened, metadata, mosaic] = await Promise.allSettled([
        raw.openBlob(missing), raw.metadata(true), raw.rawImageHalfPreview()
      ]);
      check(!opened.value && !mosaic.value?.data, 'A missing file opened');
      check(!metadata.value?.raw_width, 'A missing file returned the metadata of the previous one');
      await raw.openBlob(blob);
      equal((await raw.rawImageHalfPreview()).data, average(plane, 64, 64, bayer), 'The mosaic after a missing file');
      passed.push('missing file');
    }
    raw.dispose();
    return passed;
  });
  assert.deepEqual(results.slice(0, 2), ['X-Trans', 'Bayer']);
  console.log(`PASS half-size opening, X-Trans averaging and shadow correction match their references (${results.join(', ')}).`);
} finally {
  await browser.close();
  server.close();
}
