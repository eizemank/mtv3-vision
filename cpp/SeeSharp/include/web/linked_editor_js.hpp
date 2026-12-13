// Редактор связанных (составных) объектов режима blobs в web UI. Подключается в
// kPage (main.cpp). Объект собирается щелчками по областям, которые детектор
// уже нашёл на кадре (GET /blobs.json), а под каждым шаблоном показано, какая
// проверка не сошлась на текущем кадре. Часть до метки «интерфейс» — чистые
// функции, их проверяет tests/linked_editor.test.cjs (блок LINKEDJS в node:vm).
R"LINKEDJS(
// Допуски кнопки «Собрать по кадру»: доля длины/размера и градусы угла.
const linkedTolerances={strict:{length:.15,angle:10},normal:{length:.3,angle:20},loose:{length:.5,angle:35}};
function linkedDefaults(){return{
  node:id=>({id,blob_id:[id],threshold:.06,weight:255,size:{min:0,max:5000,goal:350,weight:255},circularity:{min:0,max:1,goal:.5,weight:0},inertia:{min:0,max:1,goal:.5,weight:0},convexity:{min:0,max:1,goal:.5,weight:0},angle:{min:-180,max:180,goal:0,weight:0}}),
  link:(a,b)=>({id:a+'-'+b,threshold:0,weight:255,length_absolute:{min:0,max:100000,goal:350,weight:0},length_relative:{min:0,max:10000,goal:.5,weight:0},angle_absolute:{min:-180,max:180,goal:0,weight:0},angle_relative:{min:-180,max:180,goal:0,weight:0}})
};}
function linkedRound(value,digits){const k=Math.pow(10,digits);return Math.round(value*k)/k;}
// Угол связи — направление ненаправленной линии: значение приводится к ближайшему
// к goal с шагом 180° (так же поступает сервер, см. fitAngleToRange).
function linkedWrapAngle(value,goal){return value-180*Math.round((value-goal)/180);}
// Размер области по способу измерения; ключи совпадают с /blobs.json.
function linkedBlobSize(blob,measure){return Number(blob[measure]);}
// Как сервер: длина между центрами и угол к оси X в диапазоне [0, 180].
function linkedGeometry(a,b){const dx=b.x-a.x,dy=b.y-a.y;let angle=Math.atan2(dy,dx)*180/Math.PI;if(angle<0)angle+=180;return{length:Math.hypot(dx,dy),angle};}
// Связи, жёстко задающие фигуру: базовая 0–1, затем каждый компонент k
// привязан к обоим базовым (треугольник 0–1–k).
function linkedLinkIds(count){const ids=[];if(count>=2)ids.push([0,1]);for(let k=2;k<count;k++){ids.push([0,k]);ids.push([1,k]);}return ids;}

// Шаблон связанного объекта по областям кадра. picked — области /blobs.json в
// порядке компонентов (первая — базовая). options: tolerance — strict|normal|loose;
// rotate — объект может поворачиваться в кадре (углы связей считаются от базовой
// связи, а не от оси кадра); scale — расстояние до камеры меняется (длины
// считаются относительно базового компонента и базовой связи, а не в пикселях).
function teachLinkedPattern(pattern,picked,options){
  const tolerance=linkedTolerances[options.tolerance]||linkedTolerances.normal,t=tolerance.length,d=tolerance.angle;
  // Относительная длина базовой связи = длина / размер базового компонента: от
  // масштаба она не зависит только при линейной мере размера.
  const measure=options.scale?'max_axis':(pattern.size_measure||'area');
  const power=measure==='area'||measure==='convex_area'?2:1;
  const defaults=linkedDefaults(),baseSize=linkedBlobSize(picked[0],measure);
  const result=Object.assign({},pattern,{size_measure:measure,overall_threshold:.3});
  result.nodes=picked.map((blob,index)=>{
    const node=defaults.node(index),base=index===0;node.blob_id=[blob.pattern];node.threshold=0;
    const size=base?baseSize:linkedBlobSize(blob,measure)/baseSize,digits=base?1:3;
    // Размер базового компонента при меняющемся расстоянии — в 4 раза в обе стороны.
    const low=base&&options.scale?Math.pow(.25,power):Math.pow(1-t,power),high=base&&options.scale?Math.pow(4,power):Math.pow(1+t,power);
    node.size={min:linkedRound(size*low,digits),max:linkedRound(size*high,digits),goal:linkedRound(size,digits),weight:255};
    return node;});
  const baseLink=linkedGeometry(picked[0],picked[1]);
  result.links=linkedLinkIds(picked.length).map(([a,b])=>{
    const link=defaults.link(a,b),g=linkedGeometry(picked[a],picked[b]),base=a===0&&b===1;
    const relativeLength=base?g.length/baseSize:g.length/baseLink.length;
    const absoluteAngle=linkedWrapAngle(g.angle,0),relativeAngle=base?0:linkedWrapAngle(g.angle-baseLink.angle,0);
    link.length_absolute.goal=linkedRound(g.length,1);link.length_relative.goal=linkedRound(relativeLength,4);
    link.angle_absolute.goal=linkedRound(absoluteAngle,1);link.angle_relative.goal=linkedRound(relativeAngle,1);
    if(options.scale)Object.assign(link.length_relative,{min:linkedRound(relativeLength*(1-t),4),max:linkedRound(relativeLength*(1+t),4),weight:255});
    else Object.assign(link.length_absolute,{min:linkedRound(g.length*(1-t),1),max:linkedRound(g.length*(1+t),1),weight:255});
    if(!options.rotate)Object.assign(link.angle_absolute,{min:linkedRound(absoluteAngle-d,1),max:linkedRound(absoluteAngle+d,1),weight:255});
    // Поворот базовой связи отсчитывался бы от оси базового компонента, а у
    // круглой области она случайна — поэтому её угол не ограничивается.
    else if(!base)Object.assign(link.angle_relative,{min:linkedRound(relativeAngle-d,1),max:linkedRound(relativeAngle+d,1),weight:255});
    return link;});
  return result;
}

function linkedWiden(criterion,value,margin,digits){
  if(!criterion||value===null||value===undefined||!Number.isFinite(value))return false;
  let changed=false;
  if(value<criterion.min){criterion.min=linkedRound(value-margin,digits);changed=true;}
  if(value>criterion.max){criterion.max=linkedRound(value+margin,digits);changed=true;}
  return changed;
}
// Расширяет допуски шаблона так, чтобы лучшая комбинация областей текущего кадра
// (diagnostic — элемент patterns из /blobs.json) прошла все проверки. Возвращает
// число изменённых параметров.
function widenLinkedPattern(pattern,diagnostic){
  let changes=0;const low=(settings,score)=>{if(settings&&Number.isFinite(score)&&score<settings.threshold){settings.threshold=linkedRound(Math.max(0,score*.9),3);changes++;}};
  (diagnostic.nodes||[]).forEach((node,index)=>{const settings=pattern.nodes[index];if(!settings)return;
    if(linkedWiden(settings.size,node.size,Math.abs(node.size)*.15,3))changes++;
    // Ось области почти круглой формы случайна: угол компонента, если он мешает, отключается целиком.
    if(Number.isFinite(node.angle)&&settings.angle&&(node.angle<settings.angle.min||node.angle>settings.angle.max)&&(settings.angle.min>-180||settings.angle.max<180)){settings.angle.min=-180;settings.angle.max=180;changes++;}
    low(settings,node.score);});
  (diagnostic.links||[]).forEach((link,index)=>{const settings=pattern.links[index];if(!settings||!link.valid||settings.id!==link.id)return;
    if(linkedWiden(settings.length_absolute,link.length,Math.abs(link.length)*.15,1))changes++;
    if(linkedWiden(settings.length_relative,link.relative_length,Math.abs(link.relative_length)*.15,4))changes++;
    if(linkedWiden(settings.angle_absolute,link.angle,10,1))changes++;
    if(linkedWiden(settings.angle_relative,link.relative_angle,10,1))changes++;
    low(settings,link.score);});
  if(Number.isFinite(diagnostic.overall)&&diagnostic.overall<pattern.overall_threshold){pattern.overall_threshold=linkedRound(Math.max(0,diagnostic.overall*.9),3);changes++;}
  return changes;
}

function linkedFormat(value){return value===null||value===undefined||!Number.isFinite(value)?'—':String(Number(value.toPrecision(3)));}
// Что показать под шаблоном: {state:'ok'|'fail'|'info', title, lines:[{ok,text}]}.
// pattern — шаблон из формы, snapshot — ответ /blobs.json, index — номер шаблона.
function linkedStatus(pattern,snapshot,index,ru){
  const T=(a,b)=>ru?a:b;
  if(!snapshot||!snapshot.patterns)return{state:'info',title:T('Нет данных от детектора: включите режим «Цветовые blobs» и дождитесь кадра.','No data from the detector: switch to the blob mode and wait for a frame.'),lines:[]};
  const diagnostic=snapshot.patterns[index];
  if(!diagnostic)return{state:'info',title:T('Шаблон ещё не применён: нажмите «Применить».','The pattern is not applied yet: press Apply.'),lines:[]};
  const lines=[],out=(name,value,criterion,unit)=>name+' '+linkedFormat(value)+(unit||'')+T(' вне допуска ',' outside ')+linkedFormat(criterion.min)+'…'+linkedFormat(criterion.max);
  if(!snapshot.multicolor_enabled)lines.push({ok:false,text:T('Детекция связанных объектов выключена: включите её в параметрах и нажмите «Применить».','Composite-object detection is disabled: enable it in the parameters and press Apply.')});
  (diagnostic.candidates||[]).forEach((count,node)=>{if(count===0)lines.push({ok:false,text:T('Компонент N','Component N')+node+T(': на кадре нет подходящих областей цветового шаблона ',': no matching regions of color pattern ')+((pattern.nodes[node]||{}).blob_id||[]).join(', ')+'.'});});
  let failed=lines.length;
  (diagnostic.nodes||[]).forEach((node,i)=>{const settings=pattern.nodes[i];if(!settings)return;const problems=[];
    if(settings.size&&Number.isFinite(node.size)&&(node.size<settings.size.min||node.size>settings.size.max))problems.push(out(T('размер','size'),node.size,settings.size));
    if(settings.angle&&Number.isFinite(node.angle)&&(node.angle<settings.angle.min||node.angle>settings.angle.max))problems.push(out(T('угол','angle'),node.angle,settings.angle,'°'));
    if(Number.isFinite(node.score)&&node.score<settings.threshold)problems.push(T('оценка ','score ')+linkedFormat(node.score)+T(' ниже порога ',' below threshold ')+linkedFormat(settings.threshold));
    failed+=problems.length;
    lines.push({ok:!problems.length,text:'N'+i+T(' · шаблон ',' · pattern ')+node.pattern+T(' · размер ',' · size ')+linkedFormat(node.size)+(problems.length?' — '+problems.join('; '):'')});});
  (diagnostic.links||[]).forEach((link,i)=>{const settings=pattern.links[i];if(!settings)return;
    if(!link.valid){failed++;lines.push({ok:false,text:T('Связь ','Link ')+link.id+T(': нет такого компонента.',': no such component.')});return;}
    const problems=[],check=(key,name,value,unit)=>{const criterion=settings[key];if(criterion&&Number.isFinite(value)&&(value<criterion.min||value>criterion.max))problems.push(out(name,value,criterion,unit));};
    check('length_absolute',T('длина','length'),link.length,T(' пикс',' px'));check('length_relative',T('относительная длина','relative length'),link.relative_length);
    check('angle_absolute',T('угол','angle'),link.angle,'°');check('angle_relative',T('относительный угол','relative angle'),link.relative_angle,'°');
    if(Number.isFinite(link.score)&&link.score<settings.threshold)problems.push(T('оценка ','score ')+linkedFormat(link.score)+T(' ниже порога ',' below threshold ')+linkedFormat(settings.threshold));
    failed+=problems.length;
    const relative=(settings.length_relative||{}).weight>0?T(' (отн. ',' (rel. ')+linkedFormat(link.relative_length)+')':'',turn=(settings.angle_relative||{}).weight>0?T(' (отн. ',' (rel. ')+linkedFormat(link.relative_angle)+'°)':'';
    lines.push({ok:!problems.length,text:T('Связь ','Link ')+link.id.replace('-','–')+T(' · длина ',' · length ')+linkedFormat(link.length)+T(' пикс',' px')+relative+T(' · угол ',' · angle ')+linkedFormat(link.angle)+'°'+turn+(problems.length?' — '+problems.join('; '):'')});});
  if(Number.isFinite(diagnostic.overall)&&diagnostic.overall<pattern.overall_threshold){failed++;lines.push({ok:false,text:T('Общая оценка ','Overall score ')+linkedFormat(diagnostic.overall)+T(' ниже общего порога ',' below the overall threshold ')+linkedFormat(pattern.overall_threshold)+'.'});}
  if(diagnostic.matched&&snapshot.multicolor_enabled)return{state:'ok',title:T('Найден на текущем кадре · оценка ','Found on the current frame · score ')+linkedFormat(diagnostic.overall),lines};
  return{state:'fail',title:failed?T('Не найден · не сошлось проверок: ','Not found · failed checks: ')+failed:T('Не найден: форма отличается от применённой конфигурации — нажмите «Применить».','Not found: the form differs from the applied configuration — press Apply.'),lines};
}

// ---- интерфейс ----
let blobDiagnostics=null,blobDiagnosticsTimer=null;
const linkedTeachOptions={tolerance:'normal',rotate:true,scale:true};
// Диагностика нужна только режиму blobs и только пока страницу видно: каждый
// запрос продлевает её расчёт на сервере на несколько секунд.
function pollBlobDiagnostics(){
  clearTimeout(blobDiagnosticsTimer);
  if(cur!=='blob_detection'||document.hidden){blobDiagnostics=null;blobDiagnosticsTimer=setTimeout(pollBlobDiagnostics,1000);return;}
  fetch('/blobs.json').then(r=>r.json()).then(j=>{blobDiagnostics=j;}).catch(()=>{blobDiagnostics=null;})
    .then(()=>{updateLinkedStatus();drawSelection();blobDiagnosticsTimer=setTimeout(pollBlobDiagnostics,400);});
}
function updateLinkedStatus(){
  const patterns=((cfgObj||{}).blob_detection||{}).multicolor_patterns||[];
  document.querySelectorAll('.linkedStatus').forEach(box=>{
    const index=Number(box.dataset.pattern),pattern=patterns[index];if(!pattern)return;
    const status=linkedStatus(pattern,blobDiagnostics,index,language==='ru');
    box.className='linkedStatus '+status.state;box.innerHTML='';
    const title=el('div','title');title.textContent=(status.state==='ok'?'✔ ':status.state==='fail'?'✖ ':'')+status.title;box.appendChild(title);
    status.lines.forEach(line=>{const row=el('div',line.ok?'good':'bad');row.textContent=(line.ok?'✔ ':'✖ ')+line.text;box.appendChild(row);});});
}
function syncLinkedEdit(change){cfgObj=collect();change(cfgObj.blob_detection);render();}
function setLinkedNodeCount(patternIndex,value){syncLinkedEdit(blob=>{
  const pattern=blob.multicolor_patterns[patternIndex],count=Math.max(2,Math.min(5,Number(value)||2)),colors=blob.one_color_patterns||[];
  while(pattern.nodes.length<count){const id=pattern.nodes.length,node=linkedDefaults().node(id);if(colors.length)node.blob_id=[colors[Math.min(id,colors.length-1)].id];pattern.nodes.push(node);}
  if(pattern.nodes.length>count)pattern.nodes.length=count;
  pattern.nodes.forEach((node,index)=>node.id=index);pattern.links=pattern.links.filter(link=>link.id.split('-').every(id=>Number(id)<count));
  if(count>=2&&!pattern.links.some(link=>link.id==='0-1'))pattern.links.unshift(linkedDefaults().link(0,1));
});}
// «Выбрать на видео» у компонента: обвести контур — перенастроить цветовой шаблон компонента.
function startLinkedPartSelection(patternIndex,nodeIndex){
  cfgObj=collect();linkedAction={type:'part',patternIndex,nodeIndex};selectionPolygon=null;st.textContent=t2('Обведите контур объекта для компонента N'+nodeIndex+'.','Trace the object contour for component N'+nodeIndex+'.');render();
}
function assignLinkedPartFromSelection(patternIndex,nodeIndex){
  if(!selectionPolygon||selectionPolygon.length<3){st.textContent=t2('Сначала обведите контур компонента.','Trace the component contour first.');return;}
  cfgObj=collect();const node=cfgObj.blob_detection.multicolor_patterns[patternIndex].nodes[nodeIndex],colorId=(node.blob_id||[])[0];
  document.getElementById('blobPattern').value=colorId;
  linkedAction=null;configureBlobFromSelection();selectionPolygon=null;st.textContent=t2('Цветовой шаблон '+colorId+' компонента N'+nodeIndex+' перенастроен по контуру. Нажмите «Применить», чтобы область появилась на видео.','Color pattern '+colorId+' of component N'+nodeIndex+' was reconfigured from the contour. Press Apply to see the region on the video.');drawSelection();
}

// «Собрать по кадру»: щелчки по областям исходного видео задают компоненты.
function startLinkedTeach(patternIndex){
  cfgObj=collect();linkedAction={type:'teach',patternIndex,picked:[]};selectionPolygon=null;
  st.textContent=t2('Щёлкайте части объекта на исходном видео: первая станет базовой.','Click the object parts on the source video: the first one becomes the base.');render();
}
function linkedBlobAt(point){
  const snapshot=blobDiagnostics;if(!snapshot||!snapshot.blobs||!snapshot.frame)return null;
  const sx=selectionCanvas.width/snapshot.frame[0],sy=selectionCanvas.height/snapshot.frame[1],pad=6;let best=null,bestArea=Infinity;
  snapshot.blobs.forEach(blob=>{const x=blob.box[0]*sx,y=blob.box[1]*sy,w=blob.box[2]*sx,h=blob.box[3]*sy;
    if(point.x>=x-pad&&point.x<=x+w+pad&&point.y>=y-pad&&point.y<=y+h+pad&&w*h<bestArea){best=blob;bestArea=w*h;}});
  return best;
}
// Объект в кадре движется: выбранная область ищется заново в свежем снимке —
// единственная область того же цветового шаблона, иначе ближайшая к месту щелчка.
function linkedResolve(picked){
  const blobs=((blobDiagnostics||{}).blobs||[]).filter(blob=>blob.pattern===picked.pattern);
  if(!blobs.length)return null;
  return blobs.reduce((best,blob)=>Math.hypot(blob.x-picked.x,blob.y-picked.y)<Math.hypot(best.x-picked.x,best.y-picked.y)?blob:best);
}
function pickLinkedBlob(point){
  const blob=linkedBlobAt(point),picked=linkedAction.picked;
  if(!blob){st.textContent=t2('Здесь детектор не видит области. Сначала настройте цветовой шаблон этой части и нажмите «Применить».','The detector sees no region here. Configure the color pattern of this part first and press Apply.');return;}
  const same=picked.findIndex(item=>{const current=linkedResolve(item);return current&&current.pattern===blob.pattern&&current.x===blob.x&&current.y===blob.y;});
  if(same>=0)picked.splice(same,1);
  else if(picked.length>=5){st.textContent=t2('Связанный объект может содержать не более 5 частей.','A linked object may contain at most 5 parts.');return;}
  else picked.push(blob);
  st.textContent=t2('Выбрано частей: ','Parts selected: ')+picked.length+'.';cfgObj=collect();render();
}
function finishLinkedTeach(){
  const action=linkedAction;if(!action||action.type!=='teach')return;
  const picked=action.picked.map(linkedResolve);
  if(picked.length<2||picked.some(blob=>!blob)){st.textContent=t2('Нужно не меньше двух частей, и все они должны быть видны на кадре.','At least two parts are needed, and all of them must be visible in the frame.');return;}
  cfgObj=collect();const blob=cfgObj.blob_detection;
  blob.multicolor_patterns[action.patternIndex]=teachLinkedPattern(blob.multicolor_patterns[action.patternIndex],picked,linkedTeachOptions);
  blob.enable_multicolor_detection=true;linkedAction=null;render();send('/apply');
}
function cancelLinkedTeach(){cfgObj=collect();linkedAction=null;st.textContent='';render();}
function widenLinkedFromFrame(patternIndex){
  const diagnostic=((blobDiagnostics||{}).patterns||[])[patternIndex];
  if(!diagnostic||!diagnostic.nodes){st.textContent=t2('На кадре нет областей для всех компонентов: расширять нечего. Проверьте цветовые шаблоны.','The frame has no regions for all components: nothing to widen. Check the color patterns.');return;}
  cfgObj=collect();const changes=widenLinkedPattern(cfgObj.blob_detection.multicolor_patterns[patternIndex],diagnostic);
  if(!changes){st.textContent=t2('Все проверки на текущем кадре уже проходят.','All checks already pass on the current frame.');render();return;}
  render();send('/apply');
}
function linkedMarker(x,y,text,color){
  const c=selectionContext;c.fillStyle=color;c.strokeStyle='#111';c.lineWidth=1.5;c.beginPath();c.arc(x,y,10,0,Math.PI*2);c.fill();c.stroke();
  c.fillStyle='#111';c.font='bold 11px sans-serif';c.textAlign='center';c.textBaseline='middle';c.fillText(text,x,y+.5);c.textAlign='start';c.textBaseline='alphabetic';
}
function linkedLine(a,b,color,dash){
  const c=selectionContext;c.setLineDash(dash||[]);c.lineCap='round';c.strokeStyle='#111';c.lineWidth=5;c.beginPath();c.moveTo(a.x,a.y);c.lineTo(b.x,b.y);c.stroke();
  c.strokeStyle=color;c.lineWidth=3;c.beginPath();c.moveTo(a.x,a.y);c.lineTo(b.x,b.y);c.stroke();c.setLineDash([]);
}
// Поверх исходного видео: при сборке — все области кадра и выбранные части,
// иначе — лучшая комбинация каждого шаблона (зелёное сошлось, красное нет).
function drawLinkedOverlay(){
  const snapshot=blobDiagnostics;if(!snapshot||!snapshot.frame)return;
  const c=selectionContext,sx=selectionCanvas.width/snapshot.frame[0],sy=selectionCanvas.height/snapshot.frame[1],at=p=>({x:p.x*sx,y:p.y*sy});
  if(linkedAction&&linkedAction.type==='teach'){
    (snapshot.blobs||[]).forEach(blob=>{c.setLineDash([5,4]);c.strokeStyle='#111';c.lineWidth=4;c.strokeRect(blob.box[0]*sx,blob.box[1]*sy,blob.box[2]*sx,blob.box[3]*sy);
      c.strokeStyle='#28b4ff';c.lineWidth=2;c.strokeRect(blob.box[0]*sx,blob.box[1]*sy,blob.box[2]*sx,blob.box[3]*sy);c.setLineDash([]);});
    const picked=linkedAction.picked.map(linkedResolve);
    linkedLinkIds(picked.length).forEach(([a,b])=>{if(picked[a]&&picked[b])linkedLine(at(picked[a]),at(picked[b]),a===0&&b===1?'#ffa500':'#00e5ff');});
    picked.forEach((blob,index)=>{if(blob){const p=at(blob);linkedMarker(p.x,p.y,'N'+index,'#fff');}});
    return;
  }
  if(paramTab!=='detector')return;
  (snapshot.patterns||[]).forEach(pattern=>{if(!pattern.nodes)return;
    (pattern.links||[]).forEach(link=>{if(!link.valid)return;const ids=link.id.split('-').map(Number),a=pattern.nodes[ids[0]],b=pattern.nodes[ids[1]];if(!a||!b)return;
      linkedLine(at(a),at(b),Object.values(link.ok).every(Boolean)?'#3ddc84':'#ff5a5a',pattern.matched?null:[7,5]);});
    pattern.nodes.forEach((node,index)=>{const p=at(node);linkedMarker(p.x,p.y,'N'+index,Object.values(node.ok).every(Boolean)?'#b9f5cd':'#ffb3b3');});});
}

function addLinkedNode(patternIndex){syncLinkedEdit(blob=>{
  const pattern=blob.multicolor_patterns[patternIndex];
  if(pattern.nodes.length>=5){st.textContent=t2('Связанный объект может содержать не более 5 blobs.','A linked object may contain at most 5 blobs.');return;}
  const id=pattern.nodes.length,colors=blob.one_color_patterns||[];
  pattern.nodes.push(linkedDefaults().node(id));
  if(colors.length)pattern.nodes[id].blob_id=[colors[Math.min(id,colors.length-1)].id];
});}
function removeLinkedNode(patternIndex,nodeIndex){syncLinkedEdit(blob=>{
  const pattern=blob.multicolor_patterns[patternIndex];
  if(pattern.nodes.length<=2){st.textContent=t2('Связанный объект должен содержать не менее двух blobs.','A linked object must contain at least two blobs.');return;}
  pattern.nodes.splice(nodeIndex,1);pattern.nodes.forEach((node,index)=>node.id=index);
  pattern.links=pattern.links.map(link=>{const ids=link.id.split('-').map(Number);if(ids.includes(nodeIndex))return null;
    link.id=(ids[0]-(ids[0]>nodeIndex?1:0))+'-'+(ids[1]-(ids[1]>nodeIndex?1:0));return link;}).filter(Boolean);
});}
function addLinkedRelation(patternIndex){syncLinkedEdit(blob=>{
  const pattern=blob.multicolor_patterns[patternIndex];if(pattern.nodes.length<2)return;
  for(let a=0;a<pattern.nodes.length;a++)for(let b=a+1;b<pattern.nodes.length;b++)if(!pattern.links.some(link=>link.id===a+'-'+b)){pattern.links.push(linkedDefaults().link(a,b));return;}
  st.textContent=t2('Все пары компонентов уже связаны.','All component pairs are already linked.');
});}
function updateLinkedRelation(patternIndex,linkIndex,side,value){syncLinkedEdit(blob=>{
  const link=blob.multicolor_patterns[patternIndex].links[linkIndex],ids=link.id.split('-').map(Number);ids[side]=Number(value);
  if(ids[0]===ids[1]){st.textContent=t2('Компонент нельзя связать сам с собой.','A component cannot be linked to itself.');return;}link.id=ids.join('-');
});}
function renderLinkedTeachPanel(body,patternIndex){
  const panel=el('div','linkedTeach'),picked=linkedAction.picked,note=el('div');
  note.textContent=t2('Щёлкайте части объекта на исходном видео (пунктирные рамки — области, которые видит детектор). Первая часть — базовая. Повторный щелчок снимает выбор.','Click the object parts on the source video (dashed boxes are the regions the detector sees). The first part is the base one. Click again to deselect.');panel.appendChild(note);
  const list=el('div','hint');list.textContent=picked.length?t2('Выбрано: ','Selected: ')+picked.map((blob,index)=>'N'+index+t2(' — цветовой шаблон ',' — color pattern ')+blob.pattern).join(', '):t2('Пока ничего не выбрано.','Nothing selected yet.');panel.appendChild(list);
  const options=el('div','row'),toleranceLabel=el('label'),tolerance=el('select');toleranceLabel.textContent=t2('Допуски: ','Tolerances: ');
  [['strict',t2('строгие (±15 %, ±10°)','strict (±15%, ±10°)')],['normal',t2('обычные (±30 %, ±20°)','normal (±30%, ±20°)')],['loose',t2('свободные (±50 %, ±35°)','loose (±50%, ±35°)')]].forEach(([value,text])=>{const option=el('option');option.value=value;option.textContent=text;option.selected=linkedTeachOptions.tolerance===value;tolerance.appendChild(option);});
  tolerance.onchange=()=>linkedTeachOptions.tolerance=tolerance.value;toleranceLabel.appendChild(tolerance);options.appendChild(toleranceLabel);
  [['rotate',t2('объект может поворачиваться','the object may rotate'),t2('Углы связей считаются от базовой связи 0–1, а не от оси кадра: объект находится при любом повороте. Снимите, если ориентация объекта в кадре постоянна, — проверка станет строже.','Link angles are measured from the base link 0–1 instead of the frame axis: the object is found at any rotation. Clear it when the object orientation in the frame is constant: the check gets stricter.')],
   ['scale',t2('расстояние до камеры меняется','the distance to the camera changes'),t2('Длины связей считаются относительно размера базовой части и базовой связи, а не в пикселях: объект находится и вблизи, и вдали. Снимите, если объект всегда на одном расстоянии.','Link lengths are measured relative to the base part size and the base link instead of pixels: the object is found both near and far. Clear it when the object is always at the same distance.')]].forEach(([key,text,hint])=>{
    const label=el('label'),box=el('input');box.type='checkbox';box.checked=linkedTeachOptions[key];box.onchange=()=>linkedTeachOptions[key]=box.checked;label.title=hint;label.appendChild(box);label.appendChild(document.createTextNode(' '+text));options.appendChild(label);});
  panel.appendChild(options);
  const done=el('button','selecting');done.textContent=t2('Готово: собрать и применить','Done: build and apply');done.disabled=picked.length<2;done.onclick=finishLinkedTeach;panel.appendChild(done);
  const cancel=el('button');cancel.textContent=t2('Отмена','Cancel');cancel.onclick=cancelLinkedTeach;panel.appendChild(cancel);body.appendChild(panel);
}
function renderLinkedBlobEditor(parent){
  const blob=cfgObj.blob_detection;if(!blob)return;
  const editor=el('div','linkedEditor'),title=el('h4');title.textContent=tr('linkedEditor');editor.appendChild(title);
  const guide=el('div','hint');guide.textContent=t2('1. Настройте цветовые шаблоны так, чтобы каждая часть объекта обводилась на видео. 2. Нажмите «Собрать по кадру» и щёлкните части объекта на исходном видео. 3. Подвигайте объект: если он теряется, под шаблоном видно, какая проверка не сошлась, а «Расширить допуски под текущий кадр» поправит её.','1. Configure the color patterns so that every part of the object is outlined on the video. 2. Press "Build from frame" and click the object parts on the source video. 3. Move the object: when it is lost, the failed check is shown under the pattern, and "Widen tolerances to the current frame" fixes it.');editor.appendChild(guide);
  (blob.multicolor_patterns||[]).forEach((pattern,patternIndex)=>{
    const teaching=linkedAction&&linkedAction.type==='teach'&&linkedAction.patternIndex===patternIndex;
    const section=el('details');keepOpen(section,'linked:'+patternIndex,true);const summary=el('summary');summary.textContent=t2('Составной объект ','Composite object ')+pattern.id+' — '+pattern.nodes.length+t2(' частей, ',' parts, ')+pattern.links.length+t2(' связей',' links');section.appendChild(summary);
    const body=el('div','body'),status=el('div','linkedStatus info');status.dataset.pattern=patternIndex;body.appendChild(status);
    if(teaching)renderLinkedTeachPanel(body,patternIndex);
    else{
      const teach=el('button');teach.textContent=t2('Собрать по кадру','Build from frame');teach.title=t2('Задать части объекта щелчками по областям на исходном видео: компоненты, связи и допуски рассчитываются по текущему кадру и сразу применяются.','Define the object parts by clicking regions on the source video: components, links and tolerances are computed from the current frame and applied at once.');teach.onclick=()=>startLinkedTeach(patternIndex);body.appendChild(teach);
      const widen=el('button');widen.textContent=t2('Расширить допуски под текущий кадр','Widen tolerances to the current frame');widen.title=t2('Если объект не найден, расширяет ровно те допуски, которые не сошлись на текущем кадре, и применяет. Используйте, когда объект в кадре, но потерян после сдвига или поворота.','When the object is not found, widens exactly the tolerances that failed on the current frame and applies. Use it when the object is in the frame but lost after a move or a turn.');widen.onclick=()=>widenLinkedFromFrame(patternIndex);body.appendChild(widen);
    }
    const manual=el('details');keepOpen(manual,'linkedManual:'+patternIndex,false);const manualSummary=el('summary');manualSummary.textContent=t2('Части и связи вручную','Parts and links by hand');manual.appendChild(manualSummary);
    const manualBody=el('div','body'),countRow=el('div','row'),countLabel=el('label');countLabel.textContent=tr('components');countRow.appendChild(countLabel);
    const count=el('input');count.type='number';count.min='2';count.max='5';count.value=pattern.nodes.length;count.onchange=()=>setLinkedNodeCount(patternIndex,count.value);countRow.appendChild(count);manualBody.appendChild(countRow);
    const grid=el('div','linkedGrid');
    pattern.nodes.forEach((node,nodeIndex)=>{const card=el('div','linkedCard'),caption=el('div');caption.textContent=t2('Компонент ','Component ')+nodeIndex+(nodeIndex===0?t2(' (базовый)',' (base)'):'');card.appendChild(caption);
      const select=el('select');(blob.one_color_patterns||[]).forEach(color=>{const option=el('option');option.value=color.id;option.textContent=t2('Шаблон блоба ','Blob pattern ')+color.id+(color.enabled===false?t2(' (отключён)',' (disabled)'):'');option.selected=(node.blob_id||[]).includes(color.id);select.appendChild(option);});
      select.title=t2('Назначьте шаблон цвета или блоба для этого компонента.','Assign the detected color/blob pattern used by this component.');select.onchange=()=>syncLinkedEdit(b=>b.multicolor_patterns[patternIndex].nodes[nodeIndex].blob_id=[Number(select.value)]);card.appendChild(select);
      const pick=el('button',linkedAction&&linkedAction.type==='part'&&linkedAction.patternIndex===patternIndex&&linkedAction.nodeIndex===nodeIndex?'selecting':'');pick.textContent=tr('selectVideo');pick.title=tr('selectVideoHint');pick.onclick=()=>startLinkedPartSelection(patternIndex,nodeIndex);card.appendChild(pick);
      const remove=el('button','danger');remove.textContent=tr('remove');remove.disabled=pattern.nodes.length<=2||nodeIndex<2;remove.title=nodeIndex<2?t2('Компоненты 0 и 1 задают базовую связь.','Components 0 and 1 define the base link.'):t2('Удалить компонент и его связи.','Remove this component and its links.');remove.onclick=()=>removeLinkedNode(patternIndex,nodeIndex);card.appendChild(remove);grid.appendChild(card);});
    manualBody.appendChild(grid);const addNode=el('button');addNode.textContent=t2('+ Добавить компонент','+ Add component');addNode.disabled=pattern.nodes.length>=5;addNode.onclick=()=>addLinkedNode(patternIndex);manualBody.appendChild(addNode);
    const linksTitle=el('div');linksTitle.textContent=t2('Пространственные связи','Spatial links');linksTitle.style.marginTop='8px';manualBody.appendChild(linksTitle);
    pattern.links.forEach((link,linkIndex)=>{const ids=link.id.split('-').map(Number),row=el('div','linkedRow');
      const baseLink=link.id==='0-1';
      [0,1].forEach(side=>{const select=el('select');pattern.nodes.forEach((node,index)=>{const option=el('option');option.value=index;option.textContent=t2('Компонент ','Component ')+index;option.selected=ids[side]===index;select.appendChild(option);});select.disabled=baseLink;select.onchange=()=>updateLinkedRelation(patternIndex,linkIndex,side,select.value);row.appendChild(select);if(side===0){const arrow=el('span');arrow.textContent='↔';row.appendChild(arrow);}});
      if(baseLink){const base=el('span','hint');base.textContent=t2('Базовая связь','Base link');row.appendChild(base);}const remove=el('button','danger');remove.textContent=t2('Удалить связь','Remove link');remove.disabled=baseLink;remove.title=baseLink?t2('Связь 0–1 необходима алгоритму сопоставления.','The 0-1 base link is required by the matcher.'):'';remove.onclick=()=>syncLinkedEdit(b=>b.multicolor_patterns[patternIndex].links.splice(linkIndex,1));manualBody.appendChild(row);row.appendChild(remove);});
    const addLink=el('button');addLink.textContent='+ '+tr('manualLink');addLink.onclick=()=>addLinkedRelation(patternIndex);manualBody.appendChild(addLink);
    manual.appendChild(manualBody);body.appendChild(manual);section.appendChild(body);editor.appendChild(section);
  });parent.appendChild(editor);
  updateLinkedStatus();
}
)LINKEDJS"
