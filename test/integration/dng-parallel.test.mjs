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
  if (req.url === '/') return res.end('<!doctype html><title>Colorplane tiled DNG regression</title>');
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
  if (process.env.DNG_TEST_DEBUG) page.on('console', message => console.log(message.text()));
  const results = await (async () => {
    await page.goto(`http://127.0.0.1:${server.address().port}/`);
    return page.evaluate(async () => {
      const {default: LibRaw} = await import('/dist/index.js');
      const check = (condition, message) => { if (!condition) throw Error(message); };
      const sample = (x, y) => ((x * 2027 + y * 733) ^ ((x + y) * 43)) & 65535;

      // Independent JPEG-92 encoder: fixed five-bit Huffman codes for categories
      // 0..16, all seven predictors, signed residuals, byte stuffing and wraparound.
      const jpeg = (tx, ty, components, predictor) => {
        const bytes = [255,216];
        const marker = (id, body) => bytes.push(255,id,(body.length+2)>>8,(body.length+2)&255,...body);
        marker(196, [0,0,0,0,0,17,...Array(11).fill(0),...Array.from({length:17},(_,i)=>i)]);
        const wide = 256, high = 256 / components;
        marker(195, [16,high>>8,high&255,wide>>8,wide&255,components,
          ...Array.from({length:components},(_,c)=>[c,17,0]).flat()]);
        marker(218, [components,...Array.from({length:components},(_,c)=>[c,0]).flat(),predictor,0,0]);
        let pending=0, bits=0;
        const put = (value, count) => {
          for(let bit=count-1;bit>=0;bit--) {
            pending=(pending<<1)|((value>>>bit)&1);
            if(++bits===8) {bytes.push(pending);if(pending===255)bytes.push(0);bits=0;pending=0;}
          }
        };
        const values = new Uint16Array(65536);
        for(let i=0;i<values.length;i++) values[i]=sample(tx*256+i%256,ty*256+Math.floor(i/256));
        const stride=wide*components;
        for(let y=0;y<high;y++) for(let x=0;x<wide;x++) for(let c=0;c<components;c++) {
          const i=y*stride+x*components+c;
          let predicted;
          if(!x) predicted=y?values[i-stride]:32768;
          else if(!y) predicted=values[i-components];
          else {
            const left=values[i-components], above=values[i-stride], corner=values[i-stride-components];
            predicted=[0,left,above,corner,left+above-corner,left+((above-corner)>>1),above+((left-corner)>>1),(left+above)>>1][predictor];
          }
          const diff=((values[i]-predicted+32768)&65535)-32768;
          const length=diff===-32768?16:diff===0?0:32-Math.clz32(Math.abs(diff));
          put(length,5);
          if(length!==16) put(diff<0?diff+(1<<length)-1:diff,length);
        }
        if(bits)put((1<<(8-bits))-1,8-bits);
        bytes.push(255,217);
        return new Uint8Array(bytes);
      };
      const fixture = ({predictor=7,components=2,little=true,width=769,height=517,curve=false}={}) => {
        const columns=Math.ceil(width/256),rows=Math.ceil(height/256);
        const tiles=Array.from({length:columns*rows},(_,i)=>jpeg(i%columns,Math.floor(i/columns),components,predictor));
        const tags=[
          [254,4,[0]],[256,4,[width]],[257,4,[height]],[258,3,[16]],[259,3,[7]],[262,3,[32803]],
          [277,3,[1]],[322,4,[256]],[323,4,[256]],[324,4,tiles.map(()=>0)],[325,4,tiles.map(t=>t.length)],
          [33421,3,[2,2]],[33422,1,[0,1,1,2]],[50706,1,[1,4,0,0]],[50707,1,[1,3,0,0]],
          [50713,3,[2,2]],[50714,3,[512,512,512,512]],
          [50717,4,[65535]],[50778,3,[21]],
          [50721,10,[1,1,0,1,0,1,0,1,1,1,0,1,0,1,0,1,1,1]]
        ];
        if(curve)tags.push([50712,3,Array.from({length:65536},(_,i)=>(i*7)&65535)]);
        tags.sort((a,b)=>a[0]-b[0]);
        let position=8+2+tags.length*12+4;
        const locations=tags.map(([,type,values],i)=>{
          const length=values.length*({1:1,3:2,4:4,10:4}[type]);
          if(length<=4)return 10+i*12+8;
          const at=position;position+=length;position+=position%2;return at;
        });
        const offsets=tags.find(t=>t[0]===324)[2];
        tiles.forEach((tile,i)=>{offsets[i]=position;position+=tile.length;});
        const bytes=new Uint8Array(position),view=new DataView(bytes.buffer);
        bytes.set(little?[73,73]:[77,77]);view.setUint16(2,42,little);view.setUint32(4,8,little);view.setUint16(8,tags.length,little);
        tags.forEach(([tag,type,values],i)=>{
          const at=10+i*12,size={1:1,3:2,4:4,10:4}[type];
          view.setUint16(at,tag,little);view.setUint16(at+2,type,little);view.setUint32(at+4,values.length/(type===10?2:1),little);
          if(values.length*size>4)view.setUint32(at+8,locations[i],little);
          values.forEach((value,j)=>{
            if(size===1)view.setUint8(locations[i]+j,value);
            else if(size===2)view.setUint16(locations[i]+j*2,value,little);
            else view.setInt32(locations[i]+j*4,value,little);
          });
        });
        tiles.forEach((tile,i)=>bytes.set(tile,offsets[i]));
        return {bytes,width,height,curve,tileCount:tiles.length,sizesAt:locations[tags.findIndex(t=>t[0]===325)],offsetsAt:locations[tags.findIndex(t=>t[0]===324)]};
      };
      const cases=[...Array.from({length:7},(_,i)=>({predictor:i+1})),
        {components:1},{components:4},{little:false},{curve:true},{width:256,height:256}];
      const fixtures=cases.map(fixture);
      const NativeWorker=globalThis.Worker,results=[];
      for(const cores of [1,3,navigator.hardwareConcurrency]) {
        const urls=[];
        globalThis.Worker=class extends NativeWorker {
          constructor(url,options) {
            const script=`Object.defineProperty(navigator,'hardwareConcurrency',{value:${cores}}); await import(${JSON.stringify(String(url))}); self.postMessage({testBootstrapReady:true});`;
            const blob=URL.createObjectURL(new Blob([script],{type:'text/javascript'}));
            urls.push(blob);super(blob,options);this.queue=[];
            this.addEventListener('message',event=>{
              if(!event.data?.testBootstrapReady)return;
              const queued=this.queue;this.queue=null;queued.forEach(args=>super.postMessage(...args));
            });
          }
          postMessage(...args) {if(this.queue)this.queue.push(args);else super.postMessage(...args);}
        };
        const raw=new LibRaw();
        try {
          for(let i=0;i<fixtures.length;i++) {
            const f=fixtures[i];
            await raw.open(f.bytes.slice());
            const sensor=await raw.rawImageData();
            const {color_data:color}=await raw.metadata(true);
            check(color.cblack.join(',')==='0,0,0,0,2,2,512,512,512,512','DNG repeat black levels');
            check(color.black===0 && color.phase_one_black===0,'Separate scalar and IIQ black levels');
            check(sensor.raw_width===f.width && sensor.raw_height===f.height,'Sensor dimensions');
            for(let y=0;y<f.height;y++)for(let x=0;x<f.width;x++) {
              const expected=f.curve?(sample(x,y)*7)&65535:sample(x,y);
              check(sensor.data[y*f.width+x]===expected,`Pixel mismatch cores=${cores} case=${i} x=${x} y=${y}`);
            }
            results.push({cores,case:i,unpackMs:sensor.timings.unpackMs});
            console.log(JSON.stringify(results.at(-1)));
          }
          for(const damage of ['truncate','offset','owner-entropy','worker-entropy']) {
            const f=fixtures[0],bytes=f.bytes.slice(0,damage==='truncate'?f.bytes.length-512:undefined);
            const view=new DataView(bytes.buffer);
            if(damage==='offset')view.setUint32(f.offsetsAt,bytes.length+1,true);
            if(damage.endsWith('entropy'))view.setUint32(f.sizesAt+(damage==='worker-entropy'?4*(f.tileCount-1):0),100,true);
            let rejected=false;
            try {
              await raw.open(bytes);
              const value=await raw.rawImageData();
              rejected=!value?.data?.length;
            } catch {rejected=true;}
            console.log('damaged input',cores,damage,rejected);
            // Serial LibRaw can return partial pixels and ignores TileByteCounts;
            // the new parallel path must reject truncated or out-of-range tiles.
            if(cores>1)check(rejected,`Did not reject ${damage} with ${cores} cores`);
          }
          await raw.open(fixtures[0].bytes.slice());
          const recovered=await raw.rawImageData();
          check(recovered?.data?.[123]===sample(123,0),`Decoder reuse after damaged input: ${cores} cores`);
        } finally {raw.dispose();urls.forEach(url=>URL.revokeObjectURL(url));globalThis.Worker=NativeWorker;}
      }
      return results;
    });
  })();
  assert.equal(results.length,36);
  console.log(`PASS ${results.length} tiled DNG comparisons: predictors 1–7, 1/2/4 JPEG components, odd edges, byte order, linearization, single-tile fallback, 1/3/all cores, damaged input and decoder recovery.`);
} finally {
  await browser.close();
  server.closeAllConnections();
  await new Promise(done=>server.close(done));
}
