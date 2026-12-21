function paths(p, recipient) {
 const result=[];
 const live=recipient==='Alex' && p.direct ? 'direct' : p.relay ? 'relay' : '';
 if(p.origin && !p.sender && live) result.push('Sender ('+live+')');
 if(!p.kind && p.seed && (p.direct||p.relay)) result.push(p.direct?'Seed (direct)':'Seed (relay)');
 if(!p.kind && p.mirror) result.push('GitHub');
 if(p.mailbox) result.push('Encrypted mailbox');
 return result;
}
function delivery(p) {
 const stopped=(state,reason)=>({state,reason,used:[],reserve:[]});
 function transfer(who,check){
  const candidates=paths(p,who);
  if(!candidates.length)return stopped('Waiting','No permitted source is reachable. Keep verified progress.');
  const rejected=check===2?candidates.shift():null;
  if(!candidates.length)return stopped('Retry','Rejected a damaged chunk from '+rejected+'. Wait for another permitted source.');
  const failed=check===3;
  return {state:failed?'Blocked':'Delivered',used:candidates.slice(0,3),reserve:candidates.slice(3),
    reason:failed?'Final hash failed. Keep staging hidden and withhold the receipt.':
     (rejected?'Excluded '+rejected+' and reassigned its missing chunks. ':'')+
     'Chen kept the verified 62%, completed the remaining 38% and acknowledged the delivery.'};
 }
 function chen(){
  if(p.recipient===2)return stopped('Revoked','Stop all paths for this delivery. Do not switch to a public source.');
  if(p.recipient===1)return stopped('Waiting','Chen is offline. Preserve the checkpoint until expiry.');
  if(p.consent===2)return stopped('Declined','Discard Chen’s incomplete delivery. Other recipients are unaffected.');
  if(p.consent===1)return stopped('Waiting','Keep the verified 62% until Chen accepts.');
  if(p.integrity===1)return stopped('Blocked','Manifest authentication failed. Block every source.');
  return transfer('Chen',p.integrity);
 }
 return {alex:transfer('Alex',0),bea:stopped('Declined',''),chen:chen()};
}
function renderDelivery(){
 const $=id=>document.getElementById(id);
 const p={};
 for(const key of ['kind','sender','recipient','integrity','consent'])p[key]=$(key).selectedIndex;
 for(const key of ['seed','mirror'])$(key).disabled=!!p.kind;
 for(const key of ['origin','direct','relay','seed','mirror','mailbox'])p[key]=$(key).checked;
 const d=delivery(p);
 $('summary').textContent=Object.values(d).filter(x=>x.state==='Delivered').length+' of 3 delivered';
 for(const [key,name] of [['alex','Alex'],['chen','Chen']]){
  const r=d[key];
  $(key+'Row').textContent=[name,r.state,r.used.join(' + '),r.reserve.length?'Standby: '+r.reserve.join(', '):''].filter(Boolean).join(' · ');
 }
 $('reason').textContent=d.chen.reason;
}
document.getElementById('delivery').addEventListener('change',renderDelivery);renderDelivery();
