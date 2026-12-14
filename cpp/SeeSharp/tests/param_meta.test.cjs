// Run with: node cpp/SeeSharp/tests/param_meta.test.cjs
// Проверяет метаданные параметров web UI (include/web/param_meta_js.hpp):
// списки допустимых значений, шаг дробных полей и полноту русских
// подписей/подсказок относительно английских таблиц из src/main.cpp.
const fs=require('node:fs');
const path=require('node:path');
const vm=require('node:vm');
const assert=require('node:assert/strict');
const root=path.resolve(__dirname,'..');
function embedded(file,tag){return fs.readFileSync(path.join(root,file),'utf8').split(`R"${tag}(`)[1].split(`)${tag}"`)[0];}
const main=fs.readFileSync(path.join(root,'src/main.cpp'),'utf8');
// Таблицы labels/hints/ruLabels + modes/modeNames страницы.
const tables=main.slice(main.indexOf("const modes=['off'"),main.indexOf('const modeNames='))
  +main.slice(main.indexOf('const modeNames='),main.indexOf('function tr(key)'))
  +main.slice(main.indexOf('const labels={'),main.indexOf('function fieldLabel('));
const context={console,JSON,Math,Number,Object,Array,String,language:'ru',uiText:{ru:{},en:{}}};
vm.createContext(context);
// const/let не попадают в глобальный объект контекста — возвращаем их явно.
// Объекты из контекста vm — другого realm: сравниваем через JSON.
const eq=(actual,expected,message)=>assert.equal(JSON.stringify(actual),JSON.stringify(expected),message);
const{labels,hints,ruLabels,ruHints,fieldMeta,decimalStep,paramOptions}=vm.runInContext(
  tables+'\n'+embedded('include/web/param_meta_js.hpp','PARAMJS')+'\n;({labels,hints,ruLabels,ruHints,fieldMeta,decimalStep,paramOptions})',context);

// Полнота перевода: у каждого английского ключа есть русская подпись и подсказка.
const missingLabels=Object.keys(labels).filter(k=>!ruLabels[k]);
eq(missingLabels,[],'ruLabels missing: '+missingLabels.join(', '));
const missingHints=Object.keys(hints).filter(k=>!ruHints[k]);
eq(missingHints,[],'ruHints missing: '+missingHints.join(', '));
const hintsWithoutLabel=Object.keys(ruLabels).filter(k=>!ruHints[k]&&!/_detection$|^general_params$|^transports$|^uart_binary$|^classification$|^training$|^format$/.test(k));
eq(hintsWithoutLabel,[],'ruHints missing for labelled keys: '+hintsWithoutLabel.join(', '));

// Canny: только 3/5/7 (иначе cv::Canny бросает исключение и роняет процесс).
eq(fieldMeta('canny_aperture_size',['line_detection','canny_aperture_size'],3).options,[[3,'3'],[5,'5'],[7,'7']]);
eq(fieldMeta('camera_rotation',['general_params','camera_rotation'],90).options.map(o=>o[0]),[0,90,180,270]);
eq(fieldMeta('ui_language',['general_params','ui_language'],'ru').options,[['ru','Русский'],['en','English']]);
eq(fieldMeta('processing_mode',['general_params','processing_mode'],'off').options[1],['aruco_detection','ArUco-маркеры']);
assert.equal(fieldMeta('size_measure',['blob_detection','multicolor_patterns',0,'size_measure'],'area').options.length,5);
assert.ok(paramOptions.dictionary.includes('DICT_ARUCO_ORIGINAL'));

// Дробные параметры: шаг не должен быть целым.
eq(fieldMeta('confidence_threshold',['object_detection','confidence_threshold'],0.35),{step:0.01,min:0,max:1});
eq(fieldMeta('min_circularity',['blob_detection','one_color_patterns',0,'min_circularity'],0),{step:0.01,min:0,max:1});
assert.equal(fieldMeta('contrast',['general_params','contrast'],1).step,0.05);
assert.equal(fieldMeta('hough_theta',['line_detection','hough_theta'],0.017453292519943295).step,0.0001);
// Критерии связанных объектов: min/max/goal зависят от родителя.
eq(fieldMeta('goal',['blob_detection','multicolor_patterns',0,'nodes',0,'circularity','goal'],0.5),{step:0.01,min:0,max:1});
eq(fieldMeta('goal',['blob_detection','multicolor_patterns',0,'nodes',0,'size','goal'],350),{step:1,min:0});
eq(fieldMeta('goal',['blob_detection','multicolor_patterns',0,'nodes',1,'size','goal'],1),{step:0.01,min:0});   // относительный размер
eq(fieldMeta('max',['blob_detection','multicolor_patterns',0,'links',0,'angle_absolute','max'],180),{step:1,min:-180,max:180});
// Неизвестный ключ: шаг по числу знаков после запятой.
eq(fieldMeta('custom',['x','custom'],84.85),{step:0.01});
eq(fieldMeta('custom',['x','custom'],7),{step:1});
assert.equal(decimalStep(0.1234567),0.0001);
assert.equal(decimalStep(1e-7),0.0001);
eq(fieldMeta('name',['x','name'],'text'),{});
eq(fieldMeta('flag',['x','flag'],true),{});
console.log('param meta tests: PASS');

// --- fieldRow (src/main.cpp): список вместо свободного ввода, шаг числовых полей.
// Минимальная заглушка DOM: достаточно для createElement/appendChild/dataset.
function fakeElement(tag){const e={tagName:tag,children:[],dataset:{},appendChild(c){this.children.push(c);return c;},classList:{add(){}}};return e;}
// fieldRow — последняя функция своего фрагмента страницы: дальше подключается web/linked_editor_js.hpp
const rowStart=main.indexOf('function fieldRow('),rowSource=main.slice(rowStart,main.indexOf(')HTML"',rowStart));
const rowContext={console,JSON,String,Number,Array,Object,Math,language:'ru',modes:context.modes,modeNames:context.modeNames,
  el:(t,c)=>{const e=fakeElement(t);if(c)e.className=c;return e;},
  contextualFieldLabel:k=>k,fieldHint:k=>'hint '+k,t2:(ru,en)=>ru,setLanguage:()=>{},addBlobColorPicker:()=>{},
  fieldMeta:context.fieldMeta};
vm.createContext(rowContext);
const fieldRow=vm.runInContext(rowSource+'\n;fieldRow',rowContext);
function control(key,val,path){return fieldRow(key,val,path).children[1];}
let c=control('canny_aperture_size',3,['line_detection','canny_aperture_size']);
assert.equal(c.tagName,'select');assert.equal(c.dataset.t,'n');
eq(c.children.map(o=>[o.value,o.selected]),[['3',true],['5',false],['7',false]]);
c=control('canny_aperture_size',4,['line_detection','canny_aperture_size']);   // недопустимое сохранённое значение видно и выбрано
eq(c.children.map(o=>o.textContent),['4 (недопустимо)','3','5','7']);assert.equal(c.children[0].selected,true);
c=control('ui_language','ru',['general_params','ui_language']);
assert.equal(c.tagName,'select');assert.equal(c.dataset.t,'s');assert.equal(typeof c.onchange,'function');
c=control('confidence_threshold',0.35,['object_detection','confidence_threshold']);
assert.equal(c.tagName,'input');assert.equal(c.type,'number');assert.equal(c.step,'0.01');assert.equal(c.min,0);assert.equal(c.max,1);
c=control('hough_threshold',50,['line_detection','hough_threshold']);
assert.equal(c.step,'1');assert.equal(c.min,1);assert.equal(c.max,undefined);
c=control('white_balance_bgr',[1,1,1],['general_params','white_balance_bgr']);
assert.equal(c.type,'text');assert.equal(c.dataset.t,'a');assert.equal(c.dataset.num,'1');
c=control('debug_mode',true,['general_params','debug_mode']);
assert.equal(c.type,'checkbox');assert.equal(c.dataset.t,'b');
// Подсказка и курсор «?» — только на тексте подписи и только при наличии описания
let row=fieldRow('debug_mode',true,['general_params','debug_mode']),caption=row.children[0].children[0];
assert.equal(caption.className,'help');assert.equal(caption.title,'hint debug_mode JSON key: debug_mode');assert.equal(row.children[0].title,undefined);
rowContext.fieldHint=()=>'';
row=fieldRow('debug_mode',true,['general_params','debug_mode']);caption=row.children[0].children[0];
assert.equal(caption.className,undefined);assert.equal(caption.title,undefined);assert.equal(row.children[1].title,'JSON key: debug_mode');
console.log('fieldRow tests: PASS');

// Older boards omit camera fields. Exercise the same defaults and controls
// used by the General Parameters tab without a browser dependency.
const panelSource=main.slice(main.indexOf('const cameraDefaults='),main.indexOf('function render(){'));
const normalizeSource=main.slice(main.indexOf('function normalizeConfig('),main.indexOf('function load(){fetch'));
rowContext.classColorSections={};
rowContext.drawColorDefaults={};
const {normalizeConfig,renderCameraControls}=vm.runInContext(
  panelSource+normalizeSource+';({normalizeConfig,renderCameraControls})',rowContext);
const old=normalizeConfig({general_params:{debug_mode:true}}).general_params;
eq(old,{brightness:0,contrast:1,color_preset:'natural',debug_mode:true});
const adjusted=normalizeConfig({general_params:{brightness:12,contrast:1.2,color_preset:'warm'}}).general_params;
const makeElement=rowContext.el;
rowContext.el=(tag,cls)=>Object.assign(makeElement(tag,cls),{
  querySelector(selector){return this.children.find(e=>selector==='label'?e.tagName==='label':e.dataset.path);},
  insertBefore(child,next){this.children.splice(this.children.indexOf(next),0,child);},
  setAttribute(name,value){this[name]=value;}
});
const panel=fakeElement('div');
renderCameraControls(panel,adjusted);
const [,brightness,contrast,presets,,reset]=panel.children[0].children;
const [,slider,number]=brightness.children;
assert.equal(slider.type,'range');
assert.equal(number.value,12);
slider.value='42';slider.oninput();assert.equal(number.value,'42');
number.value='-5';number.oninput();assert.equal(slider.value,'-5');
const select=presets.children[1];
eq(select.children.map(o=>o.value),['natural','warm','cool','grayscale','sepia','negative']);
assert.equal(select.children[1].selected,true);
reset.onclick();
assert.equal(+number.value,0);assert.equal(+contrast.children[2].value,1);
assert.equal(select.value,'natural');
console.log('camera controls: PASS');

rowContext.platformBoard='mtv3';
const config=normalizeConfig({general_params:{brightness:18,white_balance_bgr:[1.2,1,1],
  camera1:{contrast:1.1,sensor:{exposure:'manual',gain:96}}}});
const g=config.general_params;
assert.equal(g.camera1.brightness,0);
assert.equal(g.sensor.exposure,'auto');
assert.equal(g.camera1.sensor.awb,'auto');
const dual=fakeElement('div');
renderCameraControls(dual,g,0);
renderCameraControls(dual,g.camera1,1);
const fields=[],parents={};
function walk(node){
  for(const c of node.children){
    if(c.dataset.path){fields.push(c);parents[c.id]=node;}
    if(c.tagName==='select'&&c.value===undefined)c.value=c.children.find(v=>v.selected).value;
    walk(c);
  }
}
walk(dual);
assert.equal(new Set(fields.map(i=>i.dataset.path)).size,fields.length);
const get=id=>fields.find(c=>c.id===id);
const auto1=get('general_params-camera1-sensor-awb');
assert.equal(parents['general_params-camera1-sensor-red'].hidden,true);
auto1.value='manual';auto1.onchange();
assert.equal(parents['general_params-camera1-sensor-red'].hidden,false);
assert.equal(parents['general_params-sensor-red'].hidden,true);
assert.equal(parents['general_params-camera1-sensor-target'].hidden,true);
assert.equal(parents['general_params-sensor-exposure_us'].hidden,true);
get('general_params-camera1-sensor-red').value='375';
get('camera1-brightness').value='-7';
rowContext.cfgObj=config;rowContext.document={querySelectorAll:()=>fields};
const collect=vm.runInContext(main.slice(main.indexOf('function collect(){'),main.indexOf('const drawColorDefaults='))+';collect',rowContext);
const saved=collect().general_params;
assert.equal(saved.brightness,18);assert.equal(saved.camera1.brightness,-7);
assert.equal(saved.sensor.awb,'auto');assert.equal(saved.camera1.sensor.red,375);
assert.equal(saved.camera1.sensor.gain,96);
eq(saved.white_balance_bgr,[1.2,1,1]);eq(saved.camera1.white_balance_bgr,[1,1,1]);
dual.children[1].children.at(-1).onclick();
assert.equal(collect().general_params.camera1.sensor.exposure,'auto');
assert.equal(collect().general_params.brightness,18);
console.log('MTV3 independent camera controls: PASS');

async function checkEqualizer(){
  const parent=fakeElement('div');
  rowContext.document.getElementById=get;
  rowContext.fetch=async(path,options)=>{
    assert.equal(path,'/equalize-brightness');
    assert.equal(options.method,'POST');
    return {ok:true,json:async()=>({camera0:103.5,camera1:103.8,brightness:-9})};
  };
  rowContext.renderEqualizer(parent);
  const [button,status]=parent.children[0].children;
  await button.onclick();
  assert.equal(get('camera1-brightness').value,-9);
  assert.equal(collect().general_params.camera1.brightness,-9);
  assert.equal(collect().general_params.brightness,18);
  assert.match(status.textContent,/103\.5.*103\.8/);
  rowContext.fetch=async()=>({ok:false,json:async()=>({error:'frames'})});
  await button.onclick();
  assert.equal(button.disabled,false);
  assert.equal(get('camera1-brightness').value,-9);
  assert.doesNotMatch(status.textContent,/103\.5/);
  console.log('Brightness equalizer: PASS');
}
checkEqualizer().catch(error=>{console.error(error);process.exitCode=1;});
