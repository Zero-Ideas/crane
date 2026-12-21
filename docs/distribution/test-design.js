// Run with node test-design.js from the folder containing the rendered HTML.
const fs=require("node:fs"),assert=require("node:assert/strict");
const page=fs.readFileSync("Crane-Architecture.html","utf8");
const ids=[...page.matchAll(/\bid="([^"]+)"/g)].map(x=>x[1]);
assert.equal(ids.length,new Set(ids).size);
for(const [,id] of page.matchAll(/href="#([^"]+)"/g))assert(ids.includes(id));
const elements=new Map(ids.map(id=>[id,{selectedIndex:0,checked:page.includes('id="'+id+'" checked'),addEventListener(){}}]));
elements.get("os").value="windows";elements.get("arch").value="arm64";
const {choose,delivery}=Function('document',page.split('<script>')[1].split('</script>')[0]+'; return {choose,delivery};')({getElementById:id=>elements.get(id)});
assert.match(elements.get('summary').textContent,/2 of 3/);
assert.match(elements.get('file').textContent,/arm64/);
let releases=0,transfers=0;
for(let os of ["windows","macos","linux","musl"])for(let arch of ["x64","arm64","x86"])for(let src=0;src<4;src++)for(let policy=0;policy<4;policy++)for(let t=0;t<2;t++)for(let p=0;p<2;p++){
 const [file,msg]=choose(os,arch,src,policy,t,p);
 if(t)assert.equal(file,"Update blocked");
 else if(arch==="x86"||os==="musl")assert.equal(file,"No compatible build");
 else{assert(file.includes(os==="macos"?"universal":arch));assert.equal(msg.includes("activate"),policy===2&&src!==3&&!p);}
 releases++;
}
assert.match(elements.get('action').textContent,/peers and GitHub/);
assert.match(elements.get('chenRow').textContent,/Sender .relay.*Seed .direct.*GitHub/);
for(let mask=0;mask<256;mask++)for(let recipient=0;recipient<3;recipient++)for(let integrity=0;integrity<4;integrity++)for(let consent=0;consent<3;consent++){
 const p={recipient,integrity,consent};
 ['kind','sender','origin','direct','relay','seed','mirror','mailbox'].forEach((k,i)=>p[k]=(mask>>i)&1);
 const d=delivery(p);
 const shared=Number(!p.kind&&p.seed&&(p.direct||p.relay))+Number(!p.kind&&p.mirror)+p.mailbox;
 const alex=shared+Number(!p.sender&&p.origin&&(p.direct||p.relay));
 const chen=shared+Number(!p.sender&&p.origin&&p.relay);
 assert.equal(d.alex.state==='Delivered',alex>0);
 assert.equal(d.alex.used.length,Math.min(3,alex));
 assert.equal(d.alex.reserve.length,Math.max(0,alex-3));
 assert.equal(d.bea.state,'Declined');
 assert.equal(d.bea.used.length,0);
 const expected=recipient===2?'Revoked':recipient===1?'Waiting':consent===2?'Declined':consent===1?'Waiting':
   integrity===1?'Blocked':!chen?'Waiting':integrity===3?'Blocked':integrity===2&&chen===1?'Retry':'Delivered';
 assert.equal(d.chen.state,expected);
 if(recipient||consent||integrity===1||!chen)assert.equal(d.chen.used.length,0);
 else assert.equal(d.chen.used.length,Math.min(3,chen-Number(integrity===2)));
 for(const r of Object.values(d)){
  const all=r.used.concat(r.reserve);
  assert.equal(new Set(all).size,all.length);
  if(p.kind)assert(!all.some(x=>x.startsWith('Seed')||x==='GitHub'));
  if(!p.direct)assert(!all.some(x=>x.includes('direct')));
  if(!p.relay)assert(!all.some(x=>x.includes('relay')));
  if(p.sender)assert(!all.some(x=>x.startsWith('Sender')));
 }
 transfers++;
}
console.log(releases+' release scenarios and '+transfers+' delivery scenarios passed.');
const {plan,catalog,applyPlan}=require("./planner.js");
let plans=0;
const pick=mask=>catalog.filter((_,i)=>mask&(1<<i)).map(x=>x.id);
for(let from=0;from<32;from++)for(let to=0;to<32;to++){
 const before=plan(pick(from)).active;
 const p=plan(pick(to),before);
 assert.deepEqual(plan(pick(to).reverse(),before),p);
 assert.equal(p.mib,catalog.filter(x=>p.add.includes(x.id)).reduce((sum,x)=>sum+x.size,0));
 for(const f of catalog.filter(x=>p.active.includes(x.id))){
  for(const dep of f.requires)assert(p.active.includes(dep)&&p.active.indexOf(dep)<p.active.indexOf(f.id));
 }
 assert.deepEqual(applyPlan(before,p,"ok").active,p.active);
 assert.deepEqual(applyPlan(before,p,"stale").active,before);
 if(p.add.length)for(const condition of ["bad","offline","crash"])assert.deepEqual(applyPlan(before,p,condition).active,before);
 if(p.remove.length)assert.deepEqual(applyPlan(before,p,"busy").active,before);
 plans++;
}
assert.throws(()=>plan(["unknown"]),/UNKNOWN_FEATURE/);
assert.throws(()=>plan(["a"],[],[{id:"a",requires:["b"]},{id:"b",requires:["a"]}]),/DEPENDENCY_CYCLE/);
assert.throws(()=>plan([],[],[catalog[0],catalog[0]]),/DUPLICATE_ID/);
console.log(plans+" feature transitions passed.");

const mesh=Function(pageSafeModel()+";return meshModel;")();
function pageSafeModel(){return page.slice(page.indexOf('function meshModel('),page.indexOf('function renderNetwork('));}
for(let owner=0;owner<2;owner++)for(let peer=0;peer<3;peer++)for(let policy=0;policy<3;policy++)for(let release=0;release<3;release++){
 for(let mode=0;mode<3;mode++)for(let rule=0;rule<3;rule++){
  const state=mesh(owner,peer,policy,release,mode,rule);
  assert.equal(state.result.startsWith('Atlas available'),!peer&&!policy&&!release);
  assert.equal(state.join.startsWith('Joined as a public member'),!mode&&!rule&&(!!owner||peer!==2));
  assert.equal(state.join.includes('queued'),!!mode&&!owner);
  if(!mode&&rule===2)assert.match(state.join,/revoked/);
  if(!mode&&rule===1)assert.match(state.join,/fresh signed/);
 }
}
console.log('486 offline network and admission cases passed.');
