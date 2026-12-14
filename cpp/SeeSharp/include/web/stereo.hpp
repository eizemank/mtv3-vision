R"STEREO(
<section id="stereoPanel" hidden>
<style>
#stereoPanel{margin:12px 0;padding:14px;border:1px solid #394750;background:#171c20;border-radius:8px}
#stereoPanel header{display:flex;align-items:center;gap:12px;flex-wrap:wrap}
#stereoPanel output{font-size:24px;color:#8ce5c0;font-variant-numeric:tabular-nums}
#stereoPair:not([hidden]){display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin:12px 0}
#stereoPanel canvas{display:block;width:100%;margin-top:5px;cursor:crosshair;touch-action:manipulation}
#stereoPanel p{font-size:14px;line-height:1.45;color:#c7d2dc}
#stereoPanel input{width:85px}
#stereoPanel summary{cursor:pointer}
@media(max-width:700px){#stereoPair:not([hidden]){grid-template-columns:1fr}}
</style>
<header><button id="takePair" data-en="Capture pair" data-ru="Снять пару">Capture pair</button>
<output id="depth">—</output><span class="hint" id="depthInfo"></span></header>
<p data-en="Keep the scene still. Click a distinct detail in camera 0. Check the marker in camera 1 or click there to correct it." data-ru="Используйте неподвижную сцену. Нажмите на чёткую деталь в камере 0. Проверьте метку в камере 1 или укажите точку вручную."></p>
<div id="stereoPair" hidden>
<div>0 · <span data-en="Select point" data-ru="Выберите точку"></span><canvas id="pair0"></canvas></div>
<div>1 · <span data-en="Match" data-ru="Совпадение"></span><canvas id="pair1"></canvas></div>
</div>
<p id="matchStatus" role="status"></p>
<details><summary data-en="Calibrate depth · 32 mm baseline" data-ru="Калибровка глубины · база 32 мм"></summary>
<p data-en="Measure from the lenses to a target near the image center. Select the same detail in both views, enter its depth and save A. Repeat at a different distance for B. Keep focus fixed. Saved in this browser." data-ru="Измерьте расстояние от объективов до мишени в центре. Выберите одну деталь на обоих кадрах, введите расстояние и сохраните A. Повторите на другой дистанции для B. Зафиксируйте фокус. Данные сохраняются в браузере."></p>
<label><span data-en="Known depth, mm" data-ru="Глубина, мм"></span> <input type="number" min="1" id="knownDepth"></label>
<button id="saveA" data-en="Save A" data-ru="Сохранить A"></button><button id="saveB" data-en="Save B" data-ru="Сохранить B"></button>
<button id="clearDepth" data-en="Reset" data-ru="Сброс"></button><p id="calInfo"></p>
</details>
</section>
<script>
const stereo=(()=>{
  // Signed disparities normalized to frame width. d = B*f/Z + offset.
  const baseline=32, nominal=1/(2*Math.tan(62.7*Math.PI/360));
  function model(refs){
    const {A,B}=refs;
    let f=nominal;
    if(A && B){
      f=(A.d-B.d)/(baseline*(1/A.z-1/B.z));
      if(!(f>nominal*.5 && f<nominal*1.5) || Math.abs(A.d-B.d)<.004)return null;
    }
    const p=A||B;
    return {f,offset:p?p.d-baseline*f/p.z:0};
  }
  function depth(d,w,m){
    const disparity=d-w*m.offset;
    return disparity>=2 ? baseline*w*m.f/disparity : null;
  }

  // Zero-mean normalized correlation tolerates independent exposure on the two sensors.
  function find(a,b,w,h,x,y,reverse){
    const r=14;
    if(x<r||y<r||x>=w-r||y>=h-r)return null;
    const offsets=[], patch=[];
    let sum=0,sq=0;
    for(let j=-r;j<=r;j+=2)for(let i=-r;i<=r;i+=2){
      const offset=j*w+i, v=a[y*w+x+offset];
      offsets.push(offset);patch.push(v);sum+=v;sq+=v*v;
    }
    const n=patch.length, energy=sq-sum*sum/n;
    if(energy<25*n)return null;
    for(let i=0;i<n;i++)patch[i]-=sum/n;
    function score(u,v){
      let s=0,q=0,c=0;
      const base=v*w+u;
      for(let i=0;i<n;i++){
        const t=b[base+offsets[i]];
        s+=t;q+=t*t;c+=t*patch[i];
      }
      const e=q-s*s/n;
      return e<25*n?-1:c/Math.sqrt(energy*e);
    }
    const near=Math.ceil(w*.36),back=Math.ceil(w*.06),dy=Math.ceil(h*.08);
    const lo=Math.max(r,x-(reverse?back:near)),hi=Math.min(w-r-1,x+(reverse?near:back));
    const top=Math.max(r,y-dy),bottom=Math.min(h-r-1,y+dy);
    const scores=new Float32Array((hi-lo+1)*(bottom-top+1));
    let best=-1,bx,by,k=0;
    for(let v=top;v<=bottom;v++)for(let u=lo;u<=hi;u++){
      const s=score(u,v);scores[k++]=s;
      if(s>best){best=s;bx=u;by=v;}
    }
    if(best<.77 || bx===lo || bx===hi || by===top || by===bottom)return null;
    k=0;
    for(let v=top;v<=bottom;v++)for(let u=lo;u<=hi;u++){
      if(scores[k++]>best-.05 && Math.hypot(u-bx,v-by)>6)return null;
    }
    const l=score(bx-1,by),t=score(bx+1,by);
    const delta=(t-l)/(2*Math.max(1e-8,2*best-l-t));
    return {x:bx+delta,y:by,score:best};
  }
  function match(a,b,w,h,p){
    const q=find(a,b,w,h,p.x,p.y,false);
    if(!q)return null;
    const check=find(b,a,w,h,Math.round(q.x),q.y,true);
    return check && Math.hypot(check.x-p.x,check.y-p.y)<=2 ? q:null;
  }

  const id=name=>document.getElementById(name), canvases=[id('pair0'),id('pair1')];
  const status=id('matchStatus'), button=id('takePair'), key='mtv3.stereo.v1';
  let refs={},image,w,h,gray=[],p,q;
  try{
    const stored=JSON.parse(localStorage.getItem(key));
    if(stored && Object.values(stored).every(v=>v.z>0&&Number.isFinite(v.z)&&Number.isFinite(v.d)) && model(stored))refs=stored;
  }catch{}
  function paint(i,point){
    const ctx=canvases[i].getContext('2d');
    ctx.drawImage(image,i*w,0,w,h,0,0,w,h);
    if(!point)return;
    const {x,y}=point;
    ctx.beginPath();ctx.arc(x,y,16,0,Math.PI*2);
    ctx.moveTo(x-25,y);ctx.lineTo(x+25,y);ctx.moveTo(x,y-25);ctx.lineTo(x,y+25);
    for(const [color,size] of [['#111',6],['#64ffce',3]]){
      ctx.strokeStyle=color;ctx.lineWidth=size;ctx.stroke();
    }
  }
  function show(){
    const m=model(refs);
    const mode=refs.A&&refs.B?t2('Две точки','Two references'):refs.A||refs.B?t2('Одна точка','One reference'):t2('Оценка без калибровки','Uncalibrated estimate');
    id('depthInfo').textContent=mode+' · 32 mm';
    id('calInfo').textContent=['A','B'].map(k=>k+' = '+(refs[k]?refs[k].z+' mm':'—')).join('   ·   ')+(w?'   ·   f = '+(w*m.f).toFixed(1)+' px   ·   Δ₀ = '+(w*m.offset).toFixed(1)+' px':'');
    id('saveA').disabled=id('saveB').disabled=!q;
    id('depth').textContent='—';
    status.textContent='';
    if(!image)return;
    paint(0,p);paint(1,q);
    if(!p)return;
    if(!q){status.textContent=t2('Нет надёжного совпадения. Укажите эту же точку в камере 1.','No reliable match. Click the same point in camera 1.');return;}
    const d=p.x-q.x,z=depth(d,w,m);
    if(z)id('depth').textContent='Z ≈ '+Math.round(z)+' mm';
    status.textContent=(q.score?'NCC '+q.score.toFixed(2):t2('Вручную','Manual'))+'   ·   Δx '+d.toFixed(2)+' px   ·   Δy '+(p.y-q.y)+' px'+(z?'':t2(' · Проверьте точки и калибровку',' · Check points and calibration'));
  }
  async function open(){
    if(button.disabled)return;
    button.disabled=true;
    if(image)image.close();
    image=p=q=null;gray=[];id('stereoPair').hidden=true;show();
    status.textContent=t2('Получение кадров…','Capturing…');
    try{
      const response=await fetch('/stereo.jpg',{cache:'no-store'});
      if(!response.ok)throw Error();
      image=await createImageBitmap(await response.blob());
      w=image.width/2;h=image.height;
      canvases.forEach((canvas,i)=>{
        canvas.width=w;canvas.height=h;paint(i);
        const data=canvas.getContext('2d').getImageData(0,0,w,h).data;
        gray[i]=Uint8Array.from({length:w*h},(_,j)=>data[4*j]);
      });
      id('stereoPair').hidden=false;show();
    }catch{status.textContent=t2('Проверьте обе камеры и веб-просмотр. Повторите снимок.','Check both cameras and web preview, then capture again.');}
    finally{button.disabled=false;}
  }
  button.onclick=open;
  canvases.forEach((canvas,i)=>canvas.onclick=e=>{
    const rect=canvas.getBoundingClientRect();
    const point={x:Math.min(w-1,Math.floor((e.clientX-rect.left)*w/rect.width)),y:Math.min(h-1,Math.floor((e.clientY-rect.top)*h/rect.height))};
    if(i===0){p=point;q=match(gray[0],gray[1],w,h,p);}
    else if(p)q=point;
    show();
  });
  function persist(next){
    refs=next;show();
    try{localStorage.setItem(key,JSON.stringify(refs));}
    catch{status.textContent=t2('Только для этой сессии','Calibration valid for this session only');}
  }
  for(const name of ['A','B'])id('save'+name).onclick=()=>{
    const z=Number(id('knownDepth').value);
    const next={...refs,[name]:{z,d:(p.x-q.x)/w}};
    if(!(z>0 && Number.isFinite(z)) || !model(next)){
      status.textContent=t2('Проверьте глубину и точки. Используйте две разные дистанции.','Check depth and matches. Use two distinct distances.');return;
    }
    persist(next);
  };
  id('clearDepth').onclick=()=>persist({});
  return {open,show};
})();
</script>
)STEREO"
