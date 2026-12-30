// S (station index) and JETZT (local time of the server) are set by web.py.
const $=id=>document.getElementById(id);
const P=t=>t.trim().split('\n').slice(1).filter(l=>l).map(l=>l.split(';'));
const Z=s=>Date.parse(s.length>10?s:s+'T12:00:00');
const z2=n=>String(n).padStart(2,'0');
const uhr=t=>{const d=new Date(t);return z2(d.getHours())+':'+z2(d.getMinutes());};
const tag=t=>{const d=new Date(t);return z2(d.getDate())+'.'+z2(d.getMonth()+1)+'.';};
const eur=v=>v.toFixed(3);
const gross=v=>{const s=eur(v);return s.slice(0,-1)+'<sup>'+s.slice(-1)+'</sup>';};
const farbe=n=>getComputedStyle(document.documentElement).getPropertyValue(n).trim();
const merk=(k,v)=>{try{if(v===undefined)return localStorage.getItem(k);
 v===null?localStorage.removeItem(k):localStorage.setItem(k,v);}catch(e){}return null;};

const TAGE='Daily low bold, daily high faint';
const ANSICHT={
 h24:{leg:'Price changes of the last 24 hours',x:uhr,tip:uhr,stufe:1},
 t7:{leg:TAGE,x:tag,tip:tag,band:1},
 t30:{leg:TAGE,x:tag,tip:tag,band:1},
 alle:{leg:TAGE,x:tag,tip:tag,band:1},
 prog:{leg:'Forecast bold, price at that time faint',x:tag,
  tip:t=>tag(t)+' '+uhr(t)}};
const D={};
let AN=ANSICHT[merk('tank-monitor.ansicht')]?merk('tank-monitor.ansicht'):'t30',HL=null;

function marken(a,pts,x0,x1){
 const m=[];
 if(a.stufe){const d=new Date(x0);d.setMinutes(0,0,0);
  for(let t=d.getTime()+36e5;t<x1;t+=36e5)if(new Date(t).getHours()%6===0)m.push(t);
  return m;}
 const n=Math.min(pts.length,5);
 for(let k=0;k<n;k++)m.push(pts[Math.round(k*(pts.length-1)/((n-1)||1))][0]);
 return m;
}
function zeichne(){
 const cv=$('kurve'),a=ANSICHT[AN],pts=D[AN]||[];
 kopf();
 const dpr=devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;
 cv.width=w*dpr;cv.height=h*dpr;cv._k=null;
 const g=cv.getContext('2d');g.scale(dpr,dpr);
 const dim=farbe('--dim'),rand=farbe('--rand'),akz=farbe('--akzent');
 g.font='11px system-ui';g.fillStyle=dim;
 const vs=pts.flatMap(p=>p.slice(1)).filter(Number.isFinite);
 if(vs.length<2){$('spanne').textContent='';
  g.fillText(D[AN]?'no data yet':'loading …',8,h/2);return;}
 let lo=Math.min(...vs),hi=Math.max(...vs);
 $('spanne').textContent='min '+eur(lo)+' · max '+eur(hi);
 const luft=(hi-lo)/8||0.01;lo-=luft;hi+=luft;
 const x1=a.stufe?Z(JETZT):pts[pts.length-1][0],x0=a.stufe?x1-864e5:pts[0][0];
 const L=4,R=46,O=8,U=20,iw=w-L-R,ih=h-O-U,B=O+ih;
 const X=t=>L+iw*(t-x0)/((x1-x0)||1),Y=v=>O+ih*(1-(v-lo)/(hi-lo));
 g.lineWidth=1;g.strokeStyle=rand;
 for(let k=0;k<=4;k++){const y=Math.round(O+ih*k/4)+.5;
  g.beginPath();g.moveTo(L,y);g.lineTo(L+iw,y);g.stroke();
  g.fillText(eur(hi-(hi-lo)*k/4),L+iw+6,y+4);}
 // week boundaries (Monday 0:00) dashed; not if they would be too dense
 if(!a.stufe&&iw*6048e5/((x1-x0)||1)>=6){
  const d=new Date(x0);d.setHours(0,0,0,0);d.setDate(d.getDate()+(8-d.getDay())%7);
  g.strokeStyle=dim;g.globalAlpha=.45;g.setLineDash([3,4]);
  for(;d.getTime()<x1;d.setDate(d.getDate()+7)){if(d.getTime()<=x0)continue;
   const x=Math.round(X(d.getTime()))+.5;
   g.beginPath();g.moveTo(x,O);g.lineTo(x,B);g.stroke();}
  g.setLineDash([]);g.globalAlpha=1;}
 let zuletzt='';
 for(const t of marken(a,pts,x0,x1)){const s=a.x(t),b=g.measureText(s).width;
  if(s===zuletzt)continue;zuletzt=s;
  g.fillText(s,Math.min(Math.max(X(t)-b/2,L),L+iw-b),h-5);}
 g.fillStyle=akz;g.globalAlpha=.12;
 if(a.stufe){
  // area per connected section; a gap marker (price 0) separates
  let offen=false,vor=0;
  const zu=x=>{g.lineTo(x,Y(vor));g.lineTo(x,B);g.closePath();g.fill();offen=false;};
  for(const p of pts){const x=X(p[0]);
   if(!Number.isFinite(p[1])){if(offen)zu(x);continue;}
   if(!offen){g.beginPath();g.moveTo(x,B);offen=true;}else g.lineTo(x,Y(vor));
   g.lineTo(x,Y(p[1]));vor=p[1];}
  if(offen)zu(X(x1));
 }else if(a.band){
  // band per connected section; a gap (NaN) separates
  let ab=[];
  const zu=()=>{if(ab.length>1){g.beginPath();
    ab.forEach((p,i)=>i?g.lineTo(X(p[0]),Y(p[1])):g.moveTo(X(p[0]),Y(p[1])));
    for(let i=ab.length-1;i>=0;i--)g.lineTo(X(ab[i][0]),Y(ab[i][2]));
    g.closePath();g.fill();}ab=[];};
  for(const p of pts){if(Number.isFinite(p[1]))ab.push(p);else zu();}
  zu();}
 const linie=(k,al)=>{g.strokeStyle=akz;g.globalAlpha=al;g.lineWidth=2;g.lineJoin='round';
  g.beginPath();let stift=false,vor=0;
  for(const p of pts){const v=p[k],x=X(p[0]);
   if(!Number.isFinite(v)){if(a.stufe&&stift)g.lineTo(x,Y(vor));stift=false;continue;}
   if(!stift)g.moveTo(x,Y(v));else{if(a.stufe)g.lineTo(x,Y(vor));g.lineTo(x,Y(v));}
   stift=true;vor=v;}
  if(a.stufe&&stift)g.lineTo(X(x1),Y(vor));
  g.stroke();g.globalAlpha=1;};
 if(!a.stufe)linie(2,.4);
 linie(1,1);
 cv._k={X,x0,x1,L,iw};
 if(!HL)return;
 const x=X(HL.t);
 g.strokeStyle=dim;g.lineWidth=1;
 g.beginPath();g.moveTo(x,O);g.lineTo(x,B);g.stroke();
 const ws=HL.w.filter(Number.isFinite);
 for(const v of ws){g.fillStyle=farbe('--fl');g.beginPath();g.arc(x,Y(v),5,0,7);g.fill();
  g.fillStyle=akz;g.beginPath();g.arc(x,Y(v),3.5,0,7);g.fill();}
}
// The value under the finger is shown large above the curve, without a
// finger the latest value of the view.
function kopf(){
 const a=ANSICHT[AN],pts=(D[AN]||[]).filter(p=>Number.isFinite(p[1]));
 const p=HL?[HL.t,...HL.w]:pts[pts.length-1];
 if(!p){$('wert').textContent='\u2013';$('wann').textContent=a.leg;return;}
 $('wert').innerHTML=gross(p[1]);
 let s=HL?a.tip(p[0]):a.leg;
 if(HL&&Number.isFinite(p[2]))s+=' \u00b7 '+(a.band?'high ':'price ')+eur(p[2]);
 $('wann').textContent=s;
}
function zeig(ev){
 const cv=$('kurve'),k=cv._k,pts=D[AN]||[];if(!k)return;
 const mx=ev.clientX-cv.getBoundingClientRect().left;
 HL=null;
 if(ANSICHT[AN].stufe){
  const t=Math.min(Math.max(k.x0+(mx-k.L)/k.iw*(k.x1-k.x0),k.x0),k.x1);
  const p=pts.filter(p=>p[0]<=t).pop();
  if(p&&Number.isFinite(p[1]))HL={t,w:[p[1]]};
 }else{
  let nah=null,ab=1e9;
  for(const p of pts){if(!Number.isFinite(p[1]))continue;
   const d=Math.abs(k.X(p[0])-mx);if(d<ab){ab=d;nah=p;}}
  if(nah)HL={t:nah[0],w:nah.slice(1)};}
 zeichne();
}
function waehle(a){
 AN=a;HL=null;merk('tank-monitor.ansicht',a);
 for(const b of document.querySelectorAll('.ansichten button'))
  b.classList.toggle('an',b.dataset.a===a);
 zeichne();
}
// A missing calendar day between two daily values means the collector had
// no data there. A NaN point in the middle breaks line and band instead of
// bridging the gap.
function luecken(d){
 const r=[];
 for(const p of d){const v=r[r.length-1];
  if(v&&p[0]-v[0]>1.5*864e5)r.push([(v[0]+p[0])/2,NaN,NaN]);
  r.push(p);}
 return r;
}
async function lade(){try{
 const [roh,tage,wetten]=await Promise.all(['raw.csv?h=24','daily.csv','forecast.csv']
  .map(u=>fetch(u).then(r=>r.text()).then(P)));
 D.h24=roh.filter(r=>+r[1]===S).map(r=>[Z(r[0]),+r[2]>0?+r[2]:NaN]);
 const d=tage.filter(r=>+r[1]===S).map(r=>[Z(r[0]),+r[2],+r[3]]);
 D.t7=luecken(d.slice(-7));D.t30=luecken(d.slice(-30));D.alle=luecken(d);
 const fa=wetten.filter(r=>(+(r[4]||0))===S);
 const fq=fa.some(r=>r[5]==='nuc')?'nuc':'esp';
 D.prog=fa.filter(r=>(r[5]||'esp')===fq).map(r=>[Z(r[0]),+r[2],+r[1]]);
 zeichne();
}catch(e){$('spanne').textContent='Error: '+e;}}

const cv=$('kurve');
cv.onpointerdown=e=>{cv.setPointerCapture(e.pointerId);zeig(e);};
cv.onpointermove=zeig;
cv.onpointerup=cv.onpointercancel=cv.onpointerleave=()=>{HL=null;zeichne();};
for(const b of document.querySelectorAll('.ansichten button'))b.onclick=()=>waehle(b.dataset.a);
waehle(AN);lade();
addEventListener('resize',zeichne);
matchMedia('(prefers-color-scheme: dark)').addEventListener('change',zeichne);

// theme per device: auto -> light -> dark
(function(){const k=$('thema'),z=['auto','hell','dunkel'],
 s={auto:'◐',hell:'☀',dunkel:'☾'};
 const akt=()=>{const t=merk('tank-monitor.theme');return z.indexOf(t)>0?t:'auto';};
 const zeig=()=>{k.textContent=s[akt()];};zeig();
 k.onclick=e=>{e.preventDefault();const n=z[(z.indexOf(akt())+1)%3];
  merk('tank-monitor.theme',n==='auto'?null:n);
  if(n==='auto')delete document.documentElement.dataset.theme;
  else document.documentElement.dataset.theme=n;
  zeig();zeichne();};})();

// The page is a snapshot: reload after a longer pause
const GELADEN=Date.now();
document.addEventListener('visibilitychange',()=>{
 if(!document.hidden&&Date.now()-GELADEN>3e5)location.reload();});
if('serviceWorker' in navigator&&window.isSecureContext)navigator.serviceWorker.register('/sw.js');
