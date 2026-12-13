// Run with: node cpp/SeeSharp/tests/linked_editor.test.cjs
// Проверяет чистые функции редактора связанных объектов
// (include/web/linked_editor_js.hpp): сборку шаблона по областям кадра,
// расширение допусков и текст диагностики. Блок LINKEDJS до метки
// «интерфейс» выполняется в node:vm.
const fs=require('node:fs');
const path=require('node:path');
const vm=require('node:vm');
const assert=require('node:assert/strict');
const root=path.resolve(__dirname,'..');
const source=fs.readFileSync(path.join(root,'include/web/linked_editor_js.hpp'),'utf8')
  .split('R"LINKEDJS(')[1].split(')LINKEDJS"')[0].split('// ---- интерфейс ----')[0];
const context={console,Math,Number,Object,String,Array};
vm.createContext(context);
const{linkedDefaults,linkedWrapAngle,linkedGeometry,linkedLinkIds,teachLinkedPattern,widenLinkedPattern,linkedStatus}=
  vm.runInContext(source+';({linkedDefaults,linkedWrapAngle,linkedGeometry,linkedLinkIds,teachLinkedPattern,widenLinkedPattern,linkedStatus})',context);
const plain=value=>JSON.parse(JSON.stringify(value));
const near=(actual,expected,tolerance,message)=>assert.ok(Math.abs(actual-expected)<=tolerance,`${message||''} ${actual} != ${expected}`);

// Угол ненаправленной линии: 178° рядом с целью 2° — это −2°
assert.equal(linkedWrapAngle(178,2),-2);assert.equal(linkedWrapAngle(10,0),10);assert.equal(linkedWrapAngle(-165,0),15);
// Как сервер: угол к оси X в [0, 180]
near(linkedGeometry({x:0,y:0},{x:10,y:10}).angle,45,1e-9);near(linkedGeometry({x:10,y:10},{x:0,y:0}).angle,45,1e-9);
near(linkedGeometry({x:0,y:0},{x:3,y:4}).length,5,1e-9);
// Базовая связь первая; каждый следующий компонент привязан к 0 и 1
assert.deepEqual(plain(linkedLinkIds(2)),[[0,1]]);
assert.deepEqual(plain(linkedLinkIds(4)),[[0,1],[0,2],[1,2],[0,3],[1,3]]);

const blob=(pattern,x,y,size)=>({pattern,x,y,area:size*size,width:size,height:size,max_axis:size,convex_area:size*size});
const picked=[blob(3,100,100,40),blob(5,200,100,20),blob(7,100,180,40)];
const old={id:9,overall_threshold:.5,size_measure:'area',nodes:[],links:[]};

// Объект поворачивается и приближается: только относительные критерии
let pattern=plain(teachLinkedPattern(old,picked,{tolerance:'normal',rotate:true,scale:true}));
assert.equal(pattern.id,9);assert.equal(pattern.size_measure,'max_axis');
assert.deepEqual(pattern.nodes.map(n=>n.blob_id),[[3],[5],[7]]);assert.deepEqual(pattern.nodes.map(n=>n.id),[0,1,2]);
assert.deepEqual(pattern.links.map(l=>l.id),['0-1','0-2','1-2']);
assert.deepEqual(pattern.nodes[0].size,{min:10,max:160,goal:40,weight:255});          // база: в 4 раза в обе стороны
assert.deepEqual(pattern.nodes[1].size,{min:.35,max:.65,goal:.5,weight:255});         // отношение к базе ±30 %
let base=pattern.links[0];
assert.equal(base.length_absolute.weight,0);assert.equal(base.angle_absolute.weight,0);assert.equal(base.angle_relative.weight,0);
assert.deepEqual(base.length_relative,{min:1.75,max:3.25,goal:2.5,weight:255});       // 100 пикс / размер базы 40
let side=pattern.links[1];                                                            // 0–2: перпендикулярно базовой связи
assert.deepEqual(side.length_relative,{min:.56,max:1.04,goal:.8,weight:255});
// 90° и −90° — одно направление линии; сервер приведёт измеренный угол к этому допуску
assert.deepEqual(side.angle_relative,{min:-110,max:-70,goal:-90,weight:255});
// Старые широкие диапазоны не должны отсекать объект: неиспользуемые критерии открыты
assert.ok(side.length_absolute.min===0&&side.length_absolute.max>=100000&&side.angle_absolute.min===-180&&side.angle_absolute.max===180);

// Объект неподвижен: пиксели и углы к оси кадра, мера размера не меняется
pattern=plain(teachLinkedPattern(old,picked,{tolerance:'strict',rotate:false,scale:false}));
assert.equal(pattern.size_measure,'area');
near(pattern.nodes[0].size.min,1600*.85*.85,.11);near(pattern.nodes[0].size.max,1600*1.15*1.15,.11);  // площадь: допуск в квадрате
base=pattern.links[0];
assert.deepEqual(base.length_absolute,{min:85,max:115,goal:100,weight:255});
assert.deepEqual(base.angle_absolute,{min:-10,max:10,goal:0,weight:255});
assert.equal(base.length_relative.weight,0);
assert.deepEqual(pattern.links[1].angle_absolute,{min:-100,max:-80,goal:-90,weight:255});   // вертикаль: −90° ≡ 90°
assert.equal(pattern.links[1].angle_relative.weight,0);
// Почти горизонтальная связь «справа налево» (178°) задаётся около 0°, а не у края диапазона
const flipped=plain(teachLinkedPattern(old,[blob(1,200,100,40),blob(2,100,104,40)],{tolerance:'strict',rotate:false,scale:false}));
near(flipped.links[0].angle_absolute.goal,-2.3,.1);assert.ok(flipped.links[0].angle_absolute.min<-12&&flipped.links[0].angle_absolute.max>7);

// Расширение допусков: меняется только то, что не сошлось
pattern=plain(teachLinkedPattern(old,picked,{tolerance:'strict',rotate:false,scale:false}));
const diagnostic={matched:false,candidates:[1,1,1],overall:.9,
  nodes:[{pattern:3,size:1600,angle:10,score:1},{pattern:5,size:.1,angle:300,score:1},{pattern:7,size:1,angle:0,score:1}],
  links:[{id:'0-1',valid:true,length:130,relative_length:1,angle:0,relative_angle:0,score:1},
         {id:'0-2',valid:true,length:80,relative_length:1,angle:-120,relative_angle:0,score:1},
         {id:'1-2',valid:true,length:128,relative_length:1,angle:linkedWrapAngle(linkedGeometry(picked[1],picked[2]).angle,0),relative_angle:0,score:1}]};
const before=plain(pattern);
assert.equal(widenLinkedPattern(pattern,diagnostic),3);
pattern=plain(pattern);
assert.equal(pattern.links[0].length_absolute.max,149.5);assert.equal(pattern.links[0].length_absolute.min,before.links[0].length_absolute.min);
assert.equal(pattern.links[1].angle_absolute.min,-130);assert.equal(pattern.links[1].angle_absolute.max,before.links[1].angle_absolute.max);
assert.deepEqual(pattern.links[2],before.links[2]);assert.deepEqual(pattern.nodes[0],before.nodes[0]);
assert.equal(pattern.nodes[1].size.min,.085);assert.equal(pattern.nodes[1].size.max,before.nodes[1].size.max);
// угол компонента 300° вне любого допуска: диапазон уже полный, менять нечего
assert.deepEqual(pattern.nodes[1].angle,before.nodes[1].angle);
assert.equal(widenLinkedPattern(pattern,diagnostic),0,'second pass has nothing to widen');
// Угол компонента вне допуска отключается целиком, порог опускается под оценку
const strictNode=plain(teachLinkedPattern(old,picked,{tolerance:'normal',rotate:true,scale:true}));
strictNode.nodes[1].angle={min:0,max:90,goal:45,weight:255};strictNode.nodes[1].threshold=.8;strictNode.overall_threshold=.95;
assert.equal(widenLinkedPattern(strictNode,{overall:.6,nodes:[{size:40,angle:0,score:1},{size:.5,angle:-30,score:.5}],links:[]}),3);
assert.deepEqual([strictNode.nodes[1].angle.min,strictNode.nodes[1].angle.max,strictNode.nodes[1].threshold,strictNode.overall_threshold],[-180,180,.45,.54]);

// Текст диагностики
pattern=plain(teachLinkedPattern(old,picked,{tolerance:'strict',rotate:false,scale:false}));
assert.equal(linkedStatus(pattern,null,0,true).state,'info');
assert.equal(linkedStatus(pattern,{multicolor_enabled:true,patterns:[]},0,true).state,'info');
let status=linkedStatus(pattern,{multicolor_enabled:true,patterns:[diagnostic]},0,true);
assert.equal(status.state,'fail');assert.match(status.title,/не сошлось проверок: 4/);
assert.deepEqual(plain(status.lines.map(line=>line.ok)),[true,false,true,false,false,true]);
assert.match(status.lines[3].text,/Связь 0–1 · длина 130 пикс.*длина 130 пикс вне допуска 85…115/);
status=linkedStatus(pattern,{multicolor_enabled:true,patterns:[{matched:false,candidates:[1,0,1]}]},0,true);
assert.equal(status.state,'fail');assert.match(status.lines[0].text,/Компонент N1: на кадре нет подходящих областей цветового шаблона 5/);
const good=plain(diagnostic);good.matched=true;good.nodes[1].size=.25;good.nodes[1].angle=0;good.links[0].length=100;good.links[1].angle=-90;
status=linkedStatus(pattern,{multicolor_enabled:true,patterns:[good]},0,false);
assert.equal(status.state,'ok');assert.match(status.title,/^Found on the current frame · score 0.9$/);assert.ok(status.lines.every(line=>line.ok));
status=linkedStatus(pattern,{multicolor_enabled:false,patterns:[good]},0,true);
assert.equal(status.state,'fail');assert.match(status.lines[0].text,/Детекция связанных объектов выключена/);
// Узел по умолчанию остаётся совместимым с прежним редактором
assert.equal(linkedDefaults().link(0,1).id,'0-1');assert.deepEqual(plain(linkedDefaults().node(2).blob_id),[2]);
console.log('linked editor tests: PASS');
