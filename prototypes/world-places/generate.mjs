import fs from 'fs'; import zlib from 'zlib'; import assert from 'assert'
const [,, GEO, TZ, OUT, ZONESRC] = process.argv
const rd=f=>fs.readFileSync(f,'utf8')
// ---- tz rules from IANA source: current std offset + rule set, per zone
const MON='Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec'.split(' '),DAY='Sun Mon Tue Wed Thu Fri Sat'.split(' ')
const idx=(a,s)=>a.findIndex(x=>x.toLowerCase().startsWith(s.slice(0,3).toLowerCase()))
const hms=s=>{const n=s[0]=='-';const p=s.replace(/^-/,'').replace(/[a-z]$/,'').split(':').map(Number);const v=p[0]*3600+(p[1]||0)*60+(p[2]||0);return n?-v:v}
const rules={},zones={},links={};let cur=null
for(const f of ['africa','antarctica','asia','australasia','europe','northamerica','southamerica','etcetera','backward'])
 for(const raw of rd(`${TZ}/${f}`).split('\n')){const l=raw.replace(/#.*/,'').trimEnd();if(!l.trim())continue
  const t=l.trim().split(/\s+/)
  if(t[0]=='Rule'){const from=+t[2],to=t[3]=='only'?from:t[3].startsWith('ma')?9999:+t[3];if(to>=2025)(rules[t[1]]??=[]).push({from,to,mon:idx(MON,t[5]),on:t[6],at:hms(t[7]),ref:/[uzg]$/.test(t[7])?2:/s$/.test(t[7])?1:0,save:hms(t[8])});cur=null}
  else if(t[0]=='Link'){links[t[2]]=t[1];cur=null}
  else{let z=t;if(t[0]=='Zone'){cur=t[1];z=t.slice(2)}
   zones[cur]={std:hms(z[0]),rule:z[1],until:z.slice(3).join(' ')}}}
for(const z in zones)assert(!zones[z].until,z)
const canon=z=>{while(links[z])z=links[z];return z}
const dayOf=(y,m,on)=>{if(/^\d+$/.test(on))return Date.UTC(y,m,+on)/864e5
 const wd=d=>((d+4)%7+7)%7
 if(on.startsWith('last')){let d=Date.UTC(y,m+1,0)/864e5;while(wd(d)!=idx(DAY,on.slice(4)))d--;return d}
 const [,w,op,n]=on.match(/(\w+)([<>])=(\d+)/);let d=Date.UTC(y,m,+n)/864e5;while(wd(d)!=idx(DAY,w))d+=op=='>'?1:-1;return d}
function offAt(z,t){const {std,rule}=zones[canon(z)];if(rule=='-')return std;if(!rules[rule])return /^\d|^-\d/.test(rule)?std+hms(rule):std
 const y=new Date(t*1000).getUTCFullYear();const ev=[]
 for(const r of rules[rule])for(const yy of[y-1,y,y+1])if(yy>=r.from&&yy<=r.to)ev.push({r,d:dayOf(yy,r.mon,r.on)})
 ev.sort((a,b)=>a.d-b.d);let save=0;if(ev.length)save=ev[0].r.save?0:3600
 for(const{r,d}of ev){const at=d*86400+r.at-(r.ref==2?0:std)-(r.ref==0?save:0);if(at<=t)save=r.save;else break}
 return std+save}
// ---- places
const fold=s=>s.normalize('NFD').replace(/[\u0300-\u036f]/g,'').toLowerCase().replace(/ß/g,'ss').replace(/ł/g,'l').replace(/ø/g,'o').replace(/đ/g,'d').replace(/ı/g,'i').replace(/æ/g,'ae').replace(/[’‘`]/g,"'").replace(/\s+/g,' ').trim()
const cities=rd(`${GEO}/cities15000.txt`).trim().split('\n').map(l=>{const c=l.split('\t');return{id:c[0],name:c[1],ascii:c[2],alt:c[3]?c[3].split(','):[],code:c[7],cc:c[8],a1:c[10],pop:+c[14],tz:c[17]}}).filter(c=>!/^PPL[XQWH]$/.test(c.code))
const countries=rd(`${GEO}/countryInfo.txt`).split('\n').filter(l=>l&&l[0]!='#').map(l=>{const c=l.split('\t');return{id:c[16],cc:c[0],name:c[4],pop:+c[7],iso3:c[1]}})
const admin=rd(`${GEO}/admin1.txt`).trim().split('\n').map(l=>{const c=l.split('\t');return{gid:c[3],id:c[0],name:c[1],ascii:c[2]}})
const popBy=(f)=>{const m={};for(const c of cities){const k=f(c);((m[k]??={})[c.tz]??=0);m[k][c.tz]+=c.pop+1}return m}
const cz=popBy(c=>c.cc),az=popBy(c=>c.cc+'.'+c.a1)
const top=(m)=>Object.entries(m??{}).sort((a,b)=>b[1]-a[1]).map(e=>e[0])
const latin=s=>/^[\p{Script=Latin}\p{M}\s\-'’.0-9()]+$/u.test(s)
const ALIAS={uk:'GB',britain:'GB',england:'GB',usa:'US',us:'US',america:'US',uae:'AE',holland:'NL',korea:'KR',czechia:'CZ',turkey:'TR'}

const tight=s=>fold(s).replace(/[\s\-'.,]/g,'')
const alt={};for(const l of rd(OUT+'/alt.tsv').split('\n')){const[i,g,n]=l.split('\t');(alt[i]??=[]).push([g.split('-')[0],n])}
const LAT='en es pt fr de it nl pl tr sv da no nb fi cs ro hu id vi ca'.split(' '),ALL=[...LAT,...'ru uk ja zh ko ar hi he th el fa'.split(' ')]
const tab={};for(const l of rd(TZ+'/zone.tab').split('\n'))if(l&&l[0]!='#'){const c=l.split('\t');(tab[c[0]]??=new Set()).add(canon(c[2]))}
const multi=new Set(Object.keys(tab).filter(c=>new Set([...tab[c]].map(z=>zones[z].std+zones[z].rule)).size>1))
const EXTRA={netherlands:'NL',scotland:'GB',wales:'GB',northernireland:'GB',czechrepublic:'CZ',saudi:'SA',ksa:'SA',nz:'NZ',hk:'HK'}
let BB=15;const RB=19
function hash(b,seed){let h=seed|0,g=~seed|0;for(const c of b){h=Math.imul(h^c,0x01000193);g=Math.imul(g+c|0,0x85ebca6b);g^=g>>>13}h^=h>>>16;h=Math.imul(h,0x7feb352d);h^=h>>>15;g=Math.imul(g^(g>>>16),0xc2b2ae35);g^=g>>>16;return[h>>>(32-BB),g>>>(32-RB)]}
function build(min,langs){
 const L=new Set(langs),names=(id,...m)=>[...m,...(alt[id]??[]).filter(a=>L.has(a[0])&&!/^[A-Z]{2,3}$/.test(a[1])).map(a=>a[1])]
 const P=[];let nc=0
 for(const c of countries){let z=top(cz[c.cc]);if(!z.length)continue;const ok=z.filter(x=>tab[c.cc]?.has(canon(x)));if(ok.length)z=ok
  const main=[c.name,...Object.keys(ALIAS).filter(a=>ALIAS[a]==c.cc),...Object.keys(EXTRA).filter(a=>EXTRA[a]==c.cc)];P.push({name:c.name,cc:c.cc,zs:[...new Set(z.map(canon))].slice(0,6),pop:1e10+c.pop,main:main.length,ks:names(c.id,...main)})}
 for(const a of admin){const cc=a.id.slice(0,2),z=top(az[a.id]);if(!z.length||!multi.has(cc))continue;P.push({name:a.name,cc,zs:[canon(z[0])],pop:3e5,main:2,ks:names(a.gid,a.name,a.ascii)})}
 for(const c of cities)if(c.pop>=min||c.code=='PPLC'){nc++;P.push({name:c.name,cc:c.cc,zs:[canon(c.tz)],pop:c.pop,main:2,ks:names(c.id,c.name,c.ascii)})}
 const zl=[...new Set(P.flatMap(p=>p.zs))].sort(),ccs=[...new Set(P.map(p=>p.cc))].sort()
 P.forEach(p=>{p.g=zl.indexOf(p.zs[0])*256+ccs.indexOf(p.cc);p.b=Buffer.from(p.name)});P.sort((a,b)=>a.g-b.g||Buffer.compare(a.b,b.b))
 assert(P.length<=1<<13||RB<=18,'places '+P.length)
 const groups=[],nb=[],ni=[],ex=[];let no=0,prev=Buffer.alloc(0)
 P.forEach((p,i)=>{if(!i||P[i-1].g!=p.g)groups.push(Buffer.from([i&255,i>>8,p.g>>8&255,p.g>>16,p.g&255]))
  let s=0;if(i%16==0)ni.push(Buffer.from([no&255,no>>8&255,no>>16]));else while(s<15&&s<prev.length&&s<p.b.length&&prev[s]==p.b[s])s++
  const l=p.b.length-s;const e=Buffer.concat([Buffer.from(l<15?[s<<4|l]:[s<<4|15,l]),p.b.subarray(s)]);nb.push(e);no+=e.length;prev=p.b
  if(p.zs.length>1)ex.push(Buffer.from([i&255,i>>8,p.zs.length-1,...p.zs.slice(1).flatMap(z=>{const x=zl.indexOf(z);return[x&255,x>>8]})]))})
 const K=new Map();P.forEach((p,i)=>p.ks.forEach((k,j)=>{k=tight(k);const n=Buffer.byteLength(k);if(n<2||n>60)return;let m=K.get(k);if(!m)K.set(k,m=new Map());const r=j<p.main?0:1;if(!m.has(i)||m.get(i)>r)m.set(i,r)}))
 const ids=v=>[...v].sort((a,b)=>a[1]-b[1]||P[b[0]].pop-P[a[0]].pop).map(x=>x[0]).slice(0,4)
 const keys=[...K].map(([k,v])=>[Buffer.from(k),ids(v)])
 let seed=1,recs;for(;;seed++){recs=Array.from({length:1<<BB},()=>[]);const seen=new Set();let bad=0;for(const[k,v]of keys){const[b,r]=hash(k,seed);const u=b*2**RB+r;if(seen.has(u)){bad=1;break}seen.add(u);for(const i of v)recs[b].push(r*8192+i)}if(!bad&&recs.every(x=>x.length<16))break;assert(seed<500)}
 const flat=recs.flat(),kb=Buffer.alloc(flat.length*4);flat.forEach((x,i)=>kb.writeUInt32LE(x>>>0,i*4))
 const gb=Buffer.alloc((1<<BB)/8*3),cb=Buffer.alloc((1<<BB)/2);let c=0;recs.forEach((x,i)=>{if(i%8==0)gb.writeUIntLE(c,i/8*3,3);cb[i>>1]|=x.length<<(i&1)*4;c+=x.length})
 const rn=[...new Set(zl.map(z=>zones[z].rule).filter(r=>rules[r]))],ro=[],rr=[];let rc=0
 for(const n of rn){ro.push(Buffer.from([rc&255,rc>>8]));for(const r of rules[n]){rc++;const m=r.on.match(/^(\w{3})([<>])=(\d+)$/);const kind=/^\d+$/.test(r.on)?0:m?(m[2]=='>'?2:3):1;const wd=kind==0?0:idx(DAY,kind==1?r.on.slice(4):m[1]),dom=kind==0?+r.on:m?+m[3]:0;const at=Buffer.alloc(2);assert(r.at%60==0&&r.save%900==0);at.writeInt16LE(r.at/60);rr.push(Buffer.concat([Buffer.from([r.from<2000?0:r.from-2000,r.to==9999?255:r.to-2000,r.mon|kind<<4|r.ref<<6,wd<<5|dom]),at,Buffer.from([r.save/900&255])]))}}
 ro.push(Buffer.from([rc&255,rc>>8]))
 const zr=Buffer.from(zl.flatMap(z=>{assert(zones[z].std%900==0,z);return[zones[z].std/900&255,rn.indexOf(zones[z].rule)&255]}))
 const parts={hdr:Buffer.alloc(56),keys:kb,bucketBase:gb,bucketCount:cb,groups:Buffer.concat(groups),names:Buffer.concat(nb),nameIndex:Buffer.concat(ni),extraZones:Buffer.concat(ex),zoneNames:Buffer.from(zl.join('\0')+'\0'),zoneRules:zr,ruleOffsets:Buffer.concat(ro),rules:Buffer.concat(rr),countries:Buffer.from(ccs.join(''))}
 let o=56;Object.values(parts).slice(1).forEach((p,i)=>{parts.hdr.writeUInt32LE(o,i*4);o+=p.length});parts.hdr.writeUInt32LE(o,48);parts.hdr.writeUInt32LE(seed,52)
 return{blob:Buffer.concat(Object.values(parts)),parts,P,keys,cities:nc,recs:flat.length,rn,zl}}
// ---- independent reader: sees only the packed bytes
function reader(B){const o=i=>B.readUInt32LE(i*4),seed=o(13)
 const zoneNames=B.subarray(o(7),o(8)).toString().split('\0').slice(0,-1)
 const find=q=>{const b=Buffer.from(tight(q));const[u,r]=hash(b,seed);let s=B.readUIntLE(o(1)+(u>>3)*3,3);for(let i=u&~7;i<u;i++)s+=B[o(2)+(i>>1)]>>(i&1)*4&15;const n=B[o(2)+(u>>1)]>>(u&1)*4&15;const out=[];for(let i=s;i<s+n;i++){const x=B.readUInt32LE(o(0)+i*4);if(x>>>13==r)out.push(x&8191)}return out}
 const place=id=>{let p=o(4)+B.readUIntLE(o(5)+(id>>4)*3,3),prev=Buffer.alloc(0);for(let i=id&~15;i<=id;i++){let h=B[p++],l=h&15;if(l==15)l=B[p++];prev=Buffer.concat([prev.subarray(0,h>>4),B.subarray(p,p+l)]);p+=l}
  let g=o(3);while(g+5<o(4)&&B.readUInt16LE(g+5)<=id)g+=5;const zs=[B.readUInt16LE(g+2)];for(let e=o(6);e<o(7);e+=3+B[e+2]*2)if(B.readUInt16LE(e)==id)for(let k=0;k<B[e+2];k++)zs.push(B.readUInt16LE(e+3+k*2))
  const c=o(11)+B[g+4]*2;return{name:prev.toString(),cc:B.subarray(c,c+2).toString(),zs:zs.map(z=>zoneNames[z])}}
 const rule=z=>{const i=zoneNames.indexOf(z),std=B.readInt8(o(8)+i*2)*900,r=B[o(8)+i*2+1];if(r==255)return{std,rs:null};const a=B.readUInt16LE(o(9)+r*2),e=B.readUInt16LE(o(9)+r*2+2),rs=[];for(let k=a;k<e;k++){const p=o(10)+k*7,m=B[p+2],d=B[p+3],kind=m>>4&3,w=DAY[d>>5];rs.push({from:B[p]+2000,to:B[p+1]==255?9999:B[p+1]+2000,mon:m&15,on:kind==0?String(d&31):kind==1?'last'+w:w+(kind==2?'>=':'<=')+(d&31),at:B.readInt16LE(p+4)*60,ref:m>>6,save:B.readInt8(p+6)*900})}return{std,rs}}
 return{find,place,rule}}
const gz=b=>zlib.gzipSync(b,{level:9}).length,K1=b=>(b/1024).toFixed(0).padStart(5)
console.log('cutoff names   cities places  keys  raw KB gzip KB');let pick
for(const[min,ln]of[[100000,'latin'],[100000,'all']]){BB=ln=="all"?15:13;const r=build(min,ln=='all'?ALL:LAT)
 console.log(String(min).padEnd(7),ln.padEnd(6),r.cities,r.P.length,r.keys.length,K1(r.blob.length),K1(gz(r.blob)));fs.writeFileSync(OUT+'/c_'+ln+'.bin',r.blob)
 const R=reader(r.blob);let bad=0;for(const[k,v]of r.keys){const g=R.find(k.toString());if(g.length!=v.length||g.some((x,i)=>x!=v[i]))bad++}
 let bp=0;r.P.forEach((p,i)=>{const d=R.place(i);if(d.name!=p.name||d.cc!=p.cc||d.zs.join()!=p.zs.join())bp++})
 let bz=0;for(const z of r.zl){const d=R.rule(z),s=rules[zones[z].rule];if(d.std!=zones[z].std||JSON.stringify(d.rs)!=JSON.stringify(s?s.map(x=>({...x,from:Math.max(x.from,2000)})):null))bz++}
 const set=new Set(r.keys.map(k=>k[0].toString()));let fp=0,N=3000000;for(let i=0;i<N;i++){const q='q'+i.toString(36)+'x';if(!set.has(q)&&R.find(q).length)fp++}
 console.log('  decoded wrong: keys',bad,'places',bp,'zones',bz,'| false hits',fp,'of',N)
 pick={r,R}
 for(const q of['monterrey','chile','canada','usa','são paulo','BOGOTÁ','CANCÚN','cancun','merida','münchen','tokio','kiev','la paz','georgia','japon','alemania','nueva york','londres','東京','москва','北京','st louis','texas'])if(ln=='all'||q=='tokio')console.log('   ',q.padEnd(11),R.find(q).map(i=>R.place(i)).map(p=>p.name+', '+p.cc+' ['+p.zs.slice(0,3)+']').join(' | ')||'NONE')
 const old=[...rd(ZONESRC).split('priv fn dt_zone(')[1].split('_ =>')[0].matchAll(/^\s+("[^=]*) =>/gm)].flatMap(m=>[...m[1].matchAll(/"([^"]+)"/g)].map(x=>x[1]));assert(old.length,'no names parsed');const miss=old.filter(q=>!R.find(q).length);console.log('  current names missing',miss.length,'of',old.length+':',miss.join(', '))
 console.log('  KB by part',JSON.stringify(Object.fromEntries(Object.entries(r.parts).map(([k,v])=>[k,+(v.length/1024).toFixed(1)]))))
 fs.writeFileSync(OUT+'/q_'+ln+'.txt',r.keys.map(k=>k[0].toString()+'\t'+k[1][0]).join('\n'))}
