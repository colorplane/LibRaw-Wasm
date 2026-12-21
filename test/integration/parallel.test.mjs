import assert from 'node:assert/strict';
import {createServer} from 'node:http';
import {readFile} from 'node:fs/promises';
import {resolve, dirname, extname} from 'node:path';
import {fileURLToPath} from 'node:url';
import {chromium, webkit} from 'playwright';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
const server = createServer(async (req, res) => {
  res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
  if (req.url === '/') return res.end('<!doctype html><title>Parallel RAW regression</title>');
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
  page.on('console', message => console.log(message.text()));
  page.on('pageerror', error => console.error(error));
  await page.goto(`http://127.0.0.1:${server.address().port}/`);
  const results = await page.evaluate(async () => {
    const {default: LibRaw} = await import('/dist/index.js');
    const assert = (condition, message) => { if (!condition) throw Error(message); };
    // Minimal uncompressed CFA DNGs exercise all four Bayer phases and odd sizes.
    const dng = (width, height, pattern) => {
      const tags = [
        [254,4,[0]], [256,4,[width]], [257,4,[height]], [258,3,[16]],
        [259,3,[1]], [262,3,[32803]], [273,4,[0]], [277,3,[1]],
        [278,4,[height]], [279,4,[width*height*2]],
        [33421,3,[2,2]], [33422,1,pattern], [50706,1,[1,4,0,0]],
        [50707,1,[1,3,0,0]], [50717,4,[65535]], [50778,3,[21]],
        [50721,10,[1,1,0,1,0,1,0,1,1,1,0,1,0,1,0,1,1,1]]
      ].sort((a,b) => a[0]-b[0]);
      const extra = 8 + 2 + tags.length*12 + 4;
      const offset = extra + 72;
      const bytes = new Uint8Array(offset + width*height*2);
      const view = new DataView(bytes.buffer);
      bytes.set([73,73,42,0,8,0,0,0]); view.setUint16(8,tags.length,true);
      tags.forEach(([tag,type,values],i) => {
        const p=10+i*12, count=type===10 ? values.length/2 : values.length;
        view.setUint16(p,tag,true); view.setUint16(p+2,type,true); view.setUint32(p+4,count,true);
        if(tag===273) view.setUint32(p+8,offset,true);
        else if(type===10) {
          view.setUint32(p+8,extra,true);
          values.forEach((v,j) => view.setInt32(extra+j*4,v,true));
        } else values.forEach((v,j) => {
          if(type===1) view.setUint8(p+8+j,v);
          else if(type===3) view.setUint16(p+8+j*2,v,true);
          else view.setUint32(p+8+j*4,v,true);
        });
      });
      for(let i=0;i<width*height;i++) view.setUint16(offset+i*2,(i*2027+Math.floor(i/width)*37)&65535,true);
      return bytes;
    };
    const reference = (sensor, metadata, preview, step = 1) => {
      const w=preview.preview_width, h=preview.preview_height;
      for(let y=0;y<h;y++) for(let x=0;x<w;x+=step) {
        const left=Math.floor(x*sensor.raw_width/w), top=Math.floor(y*sensor.raw_height/h);
        const right=Math.min(Math.max(left+1,Math.floor((x+1)*sensor.raw_width/w)),left+2);
        const bottom=Math.min(Math.max(top+1,Math.floor((y+1)*sensor.raw_height/h)),top+2);
        const sums=[0,0,0], counts=[0,0,0]; let mono=0,n=0;
        for(let sy=top;sy<bottom;sy++) for(let sx=left;sx<right;sx++) {
          const v=sensor.data[sy*sensor.raw_width+sx]; mono+=v; n++;
          const color=(metadata.filters >>> (((((sy<<1)&14)+(sx&1))<<1)))&3;
          const c=color===3?1:color; sums[c]+=v; counts[c]++;
        }
        mono=Math.floor(mono/n);
        for(let c=0;c<4;c++) {
          const expected=c===3 || !counts[c] ? mono : Math.floor(sums[c]/counts[c]);
          assert(preview.data[(y*w+x)*4+c]===expected,`Pixel mismatch ${x},${y},${c}`);
        }
      }
    };
    const NativeWorker=globalThis.Worker;
    const results=[];
    for(const cores of [1,3,navigator.hardwareConcurrency]) {
      const urls=[];
      globalThis.Worker=class extends NativeWorker {
        constructor(url,options) {
          const script=`Object.defineProperty(navigator,'hardwareConcurrency',{value:${cores}}); await import(${JSON.stringify(String(url))}); self.postMessage({testBootstrapReady:true});`;
          const blob=URL.createObjectURL(new Blob([script],{type:'text/javascript'}));
          urls.push(blob); super(blob,options);
          this.queue=[];
          this.addEventListener('message', event => {
            if (!event.data?.testBootstrapReady) return;
            const queued=this.queue; this.queue=null;
            queued.forEach(args=>super.postMessage(...args));
          });
        }
        postMessage(...args) { if(this.queue) this.queue.push(args); else super.postMessage(...args); }
      };
      const raw=new LibRaw();
      raw.worker.addEventListener('error', event => console.error('RAW worker error', event.message));
      try {
        for(const [width,height,pattern] of [
          [1024,514,[0,1,1,2]], [1024,514,[1,0,2,1]],
          [1024,514,[1,2,0,1]], [1024,514,[2,1,1,0]],
          [1025,515,[0,1,1,2]]
        ]) {
          console.log(`Checking ${cores} cores: ${width}x${height} ${pattern}`);
          await Promise.race([raw.open(dng(width,height,pattern)),new Promise((_,reject)=>setTimeout(()=>reject(Error('RAW open timed out')),15000))]);
          const metadata=await raw.metadata(true), sensor=await raw.rawImageData();
          for(const size of [Math.ceil(width/2),317,1]) {
            const preview=await raw.rawImagePreview(size);
            reference(sensor,metadata,preview);
            const expectedThreads=preview.data.byteLength>=256*1024 ? Math.min(cores,preview.preview_height) : 1;
            assert(preview.timings.preparationThreads===expectedThreads,`Expected ${expectedThreads} threads, got ${preview.timings.preparationThreads}`);
            results.push({cores,width,height,size,threads:preview.timings.preparationThreads});
          }
        }
        // Cross the 32 MiB scratch limit with both an exact Bayer reduction
        // and a nonintegral one. Check every row, including the final short band.
        if (cores === 3) {
          await raw.open(dng(4130,4090,[0,1,1,2]));
          const metadata=await raw.metadata(true), sensor=await raw.rawImageData();
          for(const size of [2065,2064]) {
            const preview=await raw.rawImagePreview(size);
            assert(preview.data.byteLength>32*1024*1024,'Expected multiple preview bands');
            reference(sensor,metadata,preview,43);
          }
          const intact=await raw.rawImageData();
          assert(intact.data.every((v,i)=>v===sensor.data[i]),'Preview modified sensor pixels');
        }
      } finally { raw.dispose(); urls.forEach(url=>URL.revokeObjectURL(url)); globalThis.Worker=NativeWorker; }
    }
    return results;
  });
  assert.equal(results.length,45);
  console.log(`PASS ${results.length} scalar-reference comparisons: all Bayer phases, odd dimensions, reduced sizes, 1/3/all available CPU cores.`);
} finally {
  await browser.close();
  await new Promise(done=>server.close(done));
}
