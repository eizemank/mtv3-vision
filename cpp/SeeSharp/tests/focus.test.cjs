// node cpp/SeeSharp/tests/focus.test.cjs
const assert=require('node:assert/strict');
const fs=require('node:fs'),vm=require('node:vm'),path=require('node:path');
const js=fs.readFileSync(path.join(__dirname,'../include/web/focus_js.hpp'),'utf8')
  .split('R"FOCUSJS(')[1].split(')FOCUSJS"')[0];
const events={},secondary={},elements={},requests=[];
function el(){
  return {children:[],style:{},dataset:{},appendChild(c){this.children.push(c);if(c.id)elements[c.id]=c;},
    addEventListener(name,fn){events[name]=fn;},setAttribute(){},checkValidity:()=>true};
}
elements.src={naturalWidth:640,getBoundingClientRect:()=>({left:10,top:20,width:320,height:240})};
elements.raw={checked:false};elements.focusHint=el();
elements.focusHint1=el();elements.src1={naturalWidth:640,getBoundingClientRect:()=>({left:50,top:80,width:200,height:150})};
const frames=[el(),el()];
frames[1].addEventListener=(name,fn)=>secondary[name]=fn;
const ctx={el,document:{querySelector:s=>frames[Number(s.includes('src1Cell'))],getElementById:k=>elements[k]},t2:(ru,en)=>en,
  platformBoard:'mtv3',linkedAction:null,cfgObj:{general_params:{}},clearTimeout(){},setTimeout(){},
  fetch:async(url,opt)=>{
    assert.equal(url,'/focus');
    const settings=JSON.parse(opt.body);requests.push(settings);
    return {ok:true,json:async()=>({settings,max:800,position:settings.position,state:'manual'})};
  }};
vm.createContext(ctx);
vm.runInContext(js,ctx);
ctx.renderFocusControls(el());
const e={pointerId:1,isPrimary:true,button:0,clientX:90,clientY:200};
events.pointerdown(e);events.pointerup(e);
assert.deepEqual(requests[0],{mode:'auto',camera:0,position:0,x:.25,y:.75});
events.pointerdown(e);events.pointermove({...e,clientX:130});events.pointerup(e);
ctx.linkedAction={type:'teach'};events.pointerdown(e);events.pointerup(e);
ctx.linkedAction=null;ctx.platformBoard='host';events.pointerdown(e);events.pointerup(e);
assert.equal(requests.length,1);
ctx.platformBoard='mtv3';
elements.focusRange.value='425';elements.focusRange.oninput();elements.focusRange.onchange();
assert.equal(elements.focusNumber.value,'425');
assert.equal(requests[1].mode,'manual');assert.equal(requests[1].position,425);
assert.equal(ctx.cfgObj.general_params.focus.position,425);
secondary.pointerdown(e);secondary.pointerup(e);
assert.deepEqual(requests[2],{mode:'auto',camera:1,position:425,x:.2,y:.8});
secondary.pointerdown(e);secondary.pointermove({...e,clientY:180});secondary.pointerup(e);
assert.equal(requests.length,3);
elements.focusCamera.value='0';elements.focusCamera.onchange();
assert.deepEqual(requests[3],{mode:'auto',camera:0,position:425,x:.5,y:.5});
elements.focusCamera.value='1';elements.focusCamera.onchange();
assert.equal(requests[4].camera,1);
setImmediate(()=>{
  assert.equal(frames[0].children[0].hidden,true);
  assert.equal(frames[1].children[0].hidden,false);
  assert.equal(elements.focusCamera.value,'1');
});
console.log('Focus controls, scaled source coordinates and drag handling: PASS');
