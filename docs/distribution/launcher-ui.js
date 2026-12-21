function featureDemo(){
 const get=id=>document.getElementById(id);
 const names=ids=>ids.map(id=>catalog.find(m=>m.id===id).label).join(', ')||'None';
 let before=[],selected=new Set(),prior=[],pending=false;
 function render(){
  const p=plan([...selected],before);
  const changed=JSON.stringify(prior)!==JSON.stringify(p.requested);
  for(const item of catalog){
   const input=get('pick-'+item.id),automatic=p.required.includes(item.id);
   input.checked=p.active.includes(item.id);
   input.disabled=automatic||pending;
   get('why-'+item.id).textContent=automatic?'Required by '+names(p.reason[item.id]):before.includes(item.id)?'Installed':item.size+' MiB';
  }
  const kept=p.requested.filter(id=>!prior.includes(id)&&before.includes(id));
  const automatic=prior.filter(id=>p.required.includes(id));
  const ownership=[kept.length?'Keep independently: '+names(kept):'',automatic.length?'Remove when no longer required: '+names(automatic):''].filter(Boolean);
  get('preview').textContent=changed&&!p.add.length&&!p.remove.length?'Selection only. '+ownership.join(' / '):changed?'Download '+p.mib+' MiB · Add '+p.add.length+' · Remove '+p.remove.length:'Installed · Core'+(before.length?', '+names(before):' only');
  get('review').disabled=!changed||pending;
  get('confirm').hidden=!pending;
  get('changes').textContent=['Install: '+names(p.add),'Remove after successful activation: '+names(p.remove),'Required automatically: '+names(p.required),...ownership,'New access: '+(p.access.join('. ')||'None'),'Keep user data and existing downloads.'].join('\n');
  get('trace').textContent='node planner.js '+p.requested.join(' ')+'\nCLI above assumes stock Core. Current session plan follows.\n'+JSON.stringify(p,null,2);
 }
 for(const item of catalog){
  const row=document.createElement('label'),input=document.createElement('input'),desc=document.createElement('span'),why=document.createElement('span');
  input.type='checkbox';input.id='pick-'+item.id;why.id='why-'+item.id;row.className='featureRow';
  const title=document.createElement('strong');title.textContent=item.label;desc.append(title,document.createTextNode(item.detail));
  row.append(input,desc,why);get('options').append(row);
  input.addEventListener('change',()=>{input.checked?selected.add(item.id):selected.delete(item.id);get('outcome').textContent='';render()});
 }
 get('review').onclick=()=>{pending=true;get('outcome').textContent='';render();get('reviewTitle').focus()};
 get('back').onclick=()=>{pending=false;get('outcome').textContent='';render();get('review').focus()};
 get('apply').onclick=()=>{
  const p=plan([...selected],before),result=applyPlan(before,p,get('fault').value);
  get('outcome').textContent=result.state+' · '+result.message;
  if(result.state==='Review again'){
   pending=false;get('fault').value='ok';render();get('review').focus();
  }
  if(result.state==='Applied'){
   before=result.active;prior=p.requested;pending=false;render();get('reset').focus();
  }
 };
 get('reset').onclick=()=>{before=[];prior=[];selected.clear();pending=false;get('outcome').textContent='';get('fault').value='ok';render();get('pick-packages').focus()};
 render();
}
featureDemo();
