const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');
const src = fs.readFileSync(path.join(__dirname, '../include/web/stereo.hpp'), 'utf8');
const script = src.split('<script>')[1].split('</script>')[0];
new vm.Script(script);
const {match, model, depth} = vm.runInNewContext(script.slice(0, script.indexOf('  const id=name')) +
  'return {match,model,depth};})(); stereo;');
const w=320,h=160;
const a=new Uint8Array(w*h),b=new Uint8Array(w*h);
let seed=18;
for(let i=0;i<a.length;i++){
  seed=(Math.imul(seed,1664525)+1013904223)>>>0;
  a[i]=seed>>>25;
}
for(let y=0;y<h-5;y++)for(let x=0;x<w-32;x++)b[y*w+x]=a[(y+5)*w+x+32]+29;
const q=match(a,b,w,h,{x:165,y:84});
assert.ok(q && Math.abs(q.x-133)<.1 && q.y===79);
assert.equal(match(a,b,w,h,{x:2,y:4}),null);
assert.equal(match(a,new Uint8Array(w*h),w,h,{x:165,y:84}),null);
for(let y=0;y<h;y++)b.copyWithin(y*w+85,y*w+118,y*w+149);
assert.equal(match(a,b,w,h,{x:165,y:84}),null);
const A={d:36/w,z:240}, B={d:20/w,z:480};
const m=model({A,B});
assert.ok(Math.abs(depth(28,w,m)-320)<1e-6);
assert.ok(Math.abs(depth(56,2*w,m)-320)<1e-6);
assert.ok(Math.abs(depth(36,w,model({A}))-240)<1e-6);
assert.equal(model({A,B:A}),null);
assert.equal(depth(4,w,m),null);
assert.equal(depth(-2,w,model({})),null);
