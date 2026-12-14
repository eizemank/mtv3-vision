const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');
const page = fs.readFileSync(path.join(__dirname, '../src/main.cpp'), 'utf8');
const js = page.slice(page.indexOf('let streamsOn='), page.indexOf("window.addEventListener('resize',resizeSelectionOverlay)"));
const buttons = ['0', '1', 'both'].map(source => ({
  dataset: {source}, setAttribute(name, value) { this[name] = value; }
}));
const nodes = {};
function getElementById(id) {
  return nodes[id] ??= {
    style: {}, classList: {toggle(name,on) { this[name] = on; }},
    hasAttribute(name) { return name in this; },
    removeAttribute(name) { delete this[name]; },
    querySelectorAll: () => buttons
  };
}
const timers = new Set();
const ctx = {
  document: {getElementById}, cfgObj: {web_preview: {}},
  clearTimeout: fn => timers.delete(fn), setTimeout(fn) { timers.add(fn); return fn; },
  requestAnimationFrame: fn => fn(), resizeSelectionOverlay() {}
};
vm.runInNewContext(js, ctx);
ctx.startVideoStream('v','/preview.mjpg');
const result = nodes.v.src;
buttons[0].onclick();
assert.match(nodes.src.src, /^\/source\.mjpg\?/);
assert.equal(nodes.src1Cell.hidden, true);
buttons[1].onclick();
assert.equal(nodes.src.src, undefined);
assert.equal(nodes.srcCell.hidden, true);
assert.match(nodes.src1.src, /^\/source1\.mjpg\?/);
const camera1 = nodes.src1.src;
buttons[2].onclick();
assert.equal(nodes.src1.src, camera1);
assert.ok(nodes.src.src && nodes.sources.classList.both);
assert.equal(nodes.v.src, result);
assert.deepEqual(buttons.map(b => b['aria-pressed']), ['false','false','true']);
nodes.src1.onerror();
assert.equal(timers.size, 1);
buttons[0].onclick();
assert.equal(timers.size, 0);
assert.equal(nodes.src1.src, undefined);
buttons[2].onclick();
ctx.cfgObj.web_preview.enabled = false;
ctx.updateStreams();
assert.ok(!nodes.src.src && !nodes.src1.src && !nodes.v.src);
ctx.cfgObj.web_preview.enabled = true;
ctx.updateStreams();
assert.ok(nodes.src.src && nodes.src1.src && nodes.v.src);
