function meshModel(owner,peer,policy,release,mode=0,rule=0){
 let join;
 if(!mode){
  if(rule===2)join='Public code revoked. Request a new link.';
  else if(rule===1)join='Waiting for a fresh signed public rule.';
  else if(!owner&&peer===2)join='Waiting for a reachable peer.';
  else join='Joined as a public member. Public channels and packages only.';
 }else if(owner)join=mode===1?'Issuer redeems one use.':'Owner approves this device.';
 else join='Request queued for the owner. No membership yet.';
 const access=policy===2?'Membership revoked':policy===1?'Policy refresh required':'Enrolled member · policy valid';
 const result=policy?'Private delivery paused.':peer===2?'Waiting for a reachable source.':release===1?'Blocked. The network admin cannot sign for the publisher.':release===2?'Waiting for fresh publisher metadata.':peer===1?'Verified progress retained. Waiting for the missing chunk.':'Atlas available from Alex after verification.';
 return {access,join,result};
}
function renderNetwork(){
 const el=id=>document.getElementById(id);
 el('ruleState').disabled=el('joinMode').selectedIndex!==0;
 const s=meshModel(...['ownerState','peerState','policyState','releaseState','joinMode','ruleState'].map(id=>el(id).selectedIndex));
 el('networkAccess').textContent=s.access;
 el('joinAccess').textContent=s.join;
 el('packageAccess').textContent=s.result;
}
document.getElementById('topology').addEventListener('change',renderNetwork);renderNetwork();
