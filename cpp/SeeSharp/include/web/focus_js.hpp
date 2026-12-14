R"FOCUSJS(
let focusInfo=null,focusTimer=0,focusRequest=0,focusDrag=null;
const focusFrame=document.querySelector('#srcCell .selectFrame');
const focusMark=el('span','focusMark');
focusMark.hidden=true;
focusFrame.appendChild(focusMark);

function showFocus(){
  if(!focusInfo)return;
  const f=focusInfo,s=f.settings,automatic=s.mode==='auto';
  const names={
    pending:t2('Ожидание','Waiting'),manual:t2('Ручной','Manual'),
    scanning:t2('Поиск фокуса…','Focusing…'),settling:t2('Установка…','Settling…'),
    locked:t2('В фокусе','Focused'),low_contrast:t2('Мало деталей','Low contrast'),
    error:t2('Ошибка фокусировки','Focus error')
  };
  const msg=f.error||names[f.state]||f.state;
  const status=document.getElementById('focusStatus');
  if(status)status.textContent=msg+(f.position>=0?' · '+f.position:'');
  const mode=document.getElementById('focusMode');
  if(mode)mode.value=s.mode;
  for(const id of ['focusRange','focusNumber']){
    const control=document.getElementById(id);
    if(control&&document.activeElement!==control)
      control.value=automatic&&f.position>=0?f.position:s.position;
  }
  focusMark.hidden=!automatic||f.state==='error';
  focusMark.style.left=(100*s.x)+'%';focusMark.style.top=(100*s.y)+'%';
  focusMark.dataset.state=f.state;
  focusMark.title=msg;
  const hint=document.getElementById('focusHint');
  hint.hidden=false;
  hint.textContent=t2('Нажмите на изображение для автофокуса','Click the image to autofocus')+' · '+msg;
}

async function requestFocus(settings){
  if(platformBoard!=='mtv3')return;
  const serial=++focusRequest;
  clearTimeout(focusTimer);
  if(settings&&cfgObj.general_params)cfgObj.general_params.focus=settings;
  try{
    const r=await fetch('/focus',settings?{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify(settings)}:{cache:'no-store'});
    const f=await r.json();
    if(serial!==focusRequest)return;
    if(!r.ok||!f.settings)throw Error(f.error||'Focus unavailable');
    focusInfo=f;
    if(settings&&cfgObj.general_params)cfgObj.general_params.focus=f.settings;
    showFocus();
    const moving=['pending','scanning','settling'].includes(f.state);
    if(moving||f.settings.mode==='auto'&&f.state!=='error')
      focusTimer=setTimeout(()=>requestFocus(),moving?350:1500);
  }catch(e){if(serial===focusRequest)st.textContent=e.message;}
}

function setFocus(mode,position,x,y){
  const old=focusInfo?.settings||{position:0,x:.5,y:.5};
  requestFocus({mode,position:position??old.position,x:x??old.x,y:y??old.y});
}

function renderFocusControls(parent){
  const box=el('section','linkedEditor cameraControls');
  box.id='focusPanel';box.hidden=platformBoard!=='mtv3';
  const title=el('h4');title.textContent=t2('Фокус объектива','Lens focus');box.appendChild(title);
  const row=el('div','row'),mode=el('select'),again=el('button');
  mode.id='focusMode';mode.setAttribute('aria-label',title.textContent);
  for(const [key,text] of [['manual',t2('Ручной','Manual')],['auto',t2('Автофокус','Autofocus')]]){
    const option=el('option');option.value=key;option.textContent=text;mode.appendChild(option);
  }
  mode.onchange=()=>setFocus(mode.value,mode.value==='manual'&&focusInfo?.position>=0?focusInfo.position:undefined);
  again.type='button';again.textContent=t2('Фокус по центру','Focus center');
  again.onclick=()=>setFocus('auto',undefined,.5,.5);
  row.appendChild(mode);row.appendChild(again);box.appendChild(row);
  const manual=el('div','row'),label=el('label'),range=el('input'),number=el('input');
  label.textContent=t2('Положение линзы','Lens position');label.htmlFor='focusNumber';
  manual.appendChild(label);
  range.id='focusRange';range.type='range';number.id='focusNumber';number.type='number';
  for(const input of [range,number]){
    input.min=0;input.max=focusInfo?.max||800;input.step=1;input.value=0;
    input.setAttribute('aria-label',label.textContent);
    input.onchange=()=>{
      if(input.value===''||!input.checkValidity()){input.reportValidity();return;}
      setFocus('manual',Number(input.value));
    };
    manual.appendChild(input);
  }
  range.oninput=()=>{number.value=range.value;};
  number.oninput=()=>{if(number.checkValidity())range.value=number.value;};
  const status=el('span','hint');status.id='focusStatus';status.setAttribute('role','status');
  const note=el('span','hint');
  note.textContent=t2('Изменение положения включает ручной режим. Нажмите на исходное видео для автофокуса. Нажмите «Сохранить» для записи настроек.',
    'Changing position switches to manual. Click the source video to autofocus. Save keeps these settings after restart.');
  box.appendChild(manual);box.appendChild(status);box.appendChild(note);parent.appendChild(box);
  showFocus();
}

// A tap focuses. A drag remains a blob contour, and linked editing keeps its own clicks.
focusFrame.addEventListener('pointerdown',e=>{
  focusDrag=null;
  if(platformBoard!=='mtv3'||linkedAction||!e.isPrimary||e.button!==0||document.getElementById('raw').checked)return;
  focusDrag={id:e.pointerId,x:e.clientX,y:e.clientY};
},true);
focusFrame.addEventListener('pointercancel',()=>{focusDrag=null;});
focusFrame.addEventListener('pointermove',e=>{
  if(focusDrag&&Math.hypot(e.clientX-focusDrag.x,e.clientY-focusDrag.y)>5)focusDrag=null;
});
focusFrame.addEventListener('pointerup',e=>{
  const start=focusDrag;focusDrag=null;
  if(!start||start.id!==e.pointerId||linkedAction||Math.hypot(e.clientX-start.x,e.clientY-start.y)>5)return;
  const img=document.getElementById('src'),rect=img.getBoundingClientRect();
  if(!img.naturalWidth||!rect.width||!rect.height)return;
  const x=(e.clientX-rect.left)/rect.width,y=(e.clientY-rect.top)/rect.height;
  if(x>=0&&x<=1&&y>=0&&y<=1)setFocus('auto',undefined,x,y);
});
)FOCUSJS"
