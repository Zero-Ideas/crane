// Executable design model. Inputs represent already authenticated, host-specific records.
// All sizes, IDs and version numbers are illustrative. No network or install actions.
const catalog = [
 {id:"packages",label:"Packages",detail:"Subscribe to releases and manage installed apps.",size:12,requires:[],access:"Catalog and managed app storage"},
 {id:"networks",label:"Networks",detail:"Join communities, read posts and send to members.",size:7,requires:[],access:"Peer discovery and local device credentials"},
 {id:"peers",label:"Peer distribution",detail:"Fetch package chunks from peers. Seeding stays off.",size:5,requires:["packages"],access:"Peer discovery and outbound connections"},
 {id:"studio",label:"Publisher Studio",detail:"Build and validate releases in Studio or the CLI.",size:18,requires:["packages"],access:"Selected project folders"},
 {id:"admin",label:"Network administration",detail:"Manage invitations, members and posts with the owner device.",size:4,requires:["networks"],access:"Local management API, owner signature required"}
];
function plan(request,installed=[],entries=catalog) {
 const registry=new Map(entries.map(e=>[e.id,e]));
 if(registry.size!==entries.length)throw Error("DUPLICATE_ID");
 const explicit=new Set(request),active=new Set(),stack=new Set(),reason={};
 function visit(id,parent){
  const m=registry.get(id);
  if(!m)throw Error("UNKNOWN_FEATURE "+id);
  if(stack.has(id))throw Error("DEPENDENCY_CYCLE "+[...stack,id].join(" -> "));
  if(parent)(reason[id]??=[]).push(parent);
  if(active.has(id))return;
  stack.add(id);
  for(const dep of m.requires)visit(dep,id);
  stack.delete(id);
  active.add(id);
 }
 for(const id of [...explicit].sort())visit(id);
 const add=[...active].filter(id=>!installed.includes(id));
 const remove=installed.filter(id=>!active.has(id)).reverse();
 const mib=add.reduce((n,id)=>n+registry.get(id).size,0);
 return {requested:[...explicit].sort(),active:[...active],required:[...active].filter(id=>!explicit.has(id)),
         reason,add,remove,mib,access:add.map(id=>registry.get(id).access)};
}
function applyPlan(before,proposal,condition){
 if(condition==='stale')return {state:'Review again',active:before,message:'The profile changed in another window. Reload the current selection before applying.'};
 if(condition==='offline'&&proposal.add.length)return {state:'Waiting for connection',active:before,message:'These files are missing locally. Reconnect and retry. Your current features are unchanged.'};
 if(condition==='busy'&&proposal.remove.length)return {state:'Waiting for jobs',active:before,message:'A feature being removed is busy. Finish its jobs, then retry. Manual transfers continue.'};
 if(condition==='bad'&&proposal.add.length)return {state:'Verification failed',active:before,message:'Rejected the damaged download. Retry using a verified source.'};
 if(condition==='crash'&&proposal.add.length)return {state:'Rolled back',active:before,message:'A new component failed its startup check. Crane restored the previous selection.'};
 return {state:'Applied',active:proposal.active,message:'The simulated profile changed. Your files and account data are untouched.'};
}
if(typeof module!=='undefined'&&module.exports){
 module.exports={catalog,plan,applyPlan};
 if(require.main===module){
  try{console.log(JSON.stringify(plan(process.argv.slice(2)),null,2))}
  catch(error){console.error(JSON.stringify({error:error.message}));process.exitCode=2}
 }
}
