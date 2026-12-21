'use strict';
const $=id=>document.getElementById(id), fixture=JSON.parse($('data').textContent);
const config=fixture.config, page=config.page;
const escapeText=x=>String(x).replaceAll('&','&amp;').replaceAll('<','&lt;').replaceAll('>','&gt;').replaceAll('"','&quot;').replaceAll("'","&#39;");
const icons={
 Networks:'M6 7a3 3 0 1 0 0-.1M18 7a3 3 0 1 0 0-.1M12 19a3 3 0 1 0 0-.1M9 7h6M7 10l4 6M17 10l-4 6',
 Packages:'M3 7l9-5 9 5v10l-9 5-9-5ZM3 7l9 5 9-5M12 12v10M7.5 4.5l9 5v4',
 Studio:'M14 5l5 5M4 20l5-1L21 7l-5-5L4 14Z',
 play:'M7 4v16l13-8Z',people:'M9 12a4 4 0 1 0 0-.1M2 21v-2a5 5 0 0 1 5-5h4a5 5 0 0 1 5 5v2M16 5a4 4 0 0 1 0 7M18 15q4 0 4 6',
 pin:'M9 3h6v6l4 5H5l4-5ZM12 14v8',back:'M20 12H4m7-7-7 7 7 7',hash:'M10 3 6 21M18 3l-4 18M4 9h17M3 15h17'
};
const icon=k=>`<svg class="icon" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linejoin="round" stroke-linecap="round" aria-hidden="true"><path d="${icons[k]}"/></svg>`;
const btn=(a,label,cls='',extra='')=>`<button class="${cls}" data-action="${a}" ${extra}>${label}</button>`;
const tag=(label,tone='')=>`<span class="tag ${tone}">${escapeText(label)}</span>`;
const apps={
 atlas:{name:config.package.name,publisher:'Studio Works',version:config.package.version,branch:config.release.branch,size:184,installed:true,sub:true,pin:true,source:'Workshop',get color(){return page.accent},get desc(){return page.summary},get about(){return page.about},get notes(){return config.release.notes}},
 pulse:{name:'Pulse',publisher:'Northline Audio',version:'1.8.2',branch:'stable',size:62,installed:false,sub:false,color:'violet',source:'Workshop',desc:'Record and trim audio with a compact multitrack editor.',about:'Arrange takes, mark loops and mix stems in a low-distraction audio workspace.',notes:'Improved waveform rendering on large files.'},
 ember:{name:'Ember',publisher:'Field Notes',version:'3.1.0',branch:'stable',size:28,installed:true,sub:false,color:'apricot',source:'Workshop',desc:'Collect sketches and notes in a local project notebook.',about:'Organize references, link ideas and keep private working notes offline.',notes:'Added Markdown export for notebooks.'}
};
const palettes={lagoon:['#1a727c','#75d7be','#165768','#12354e','#ffde98'],violet:['#503d94','#b88fec','#503a89','#292752','#ffc8e7'],apricot:['#b65848','#f8b477','#a5483d','#532e41','#ffedb4']};
function art(id,banner=false){
 const p=apps[id], [sky,light,mid,dark,sun]=palettes[p.color];
 const motif=id==='pulse'?Array.from({length:62},(_,i)=>{let n=12+Math.abs(Math.sin(i*.34)*Math.cos(i*.08))*138;return `<rect x="${i*17}" y="${160-n}" width="9" rx="5" height="${n*2}" fill="${i%3?dark:light}"/>`}).join(''):
 id==='ember'?Array.from({length:11},(_,i)=>`<path d="M-20 ${135+i*23} Q 270 ${-45+i*28} 530 ${132+i*25} T 1100 ${70+i*22}" fill="none" stroke="${i<3?sun:dark}" stroke-width="13"/>`).join(''):
 `<path d="M0 208 172 72 291 166 405 91 540 193 708 59 810 143 923 75 1000 115V320H0" fill="${mid}"/>
 <path d="M655 101 708 59 756 99 715 83 703 100 695 88Z M132 104 172 72 209 101 170 90Z" fill="#d5f4e7"/>
 <path fill="${dark}" d="M0 206 135 158 255 216 363 173 500 243 615 184 692 211 883 128 1000 172V320H0"/>
 <path fill="${light}" d="M431 320Q725 267 564 254T539 231Q490 236 560 246T526 274L260 320Z"/>
 <path fill="#071c2c" d="M0 230 195 257 335 320H0M548 320 802 250 1000 224V320Z"/>
 <g fill="#071c2c">${[0,26,55,108,142,173,796,828,867,882,945,981].map((x,i)=>`<path transform="translate(${x} ${x>500?265:278}) scale(${.4+(i%4)*.28})" d="M-22 0 -9-31 -18-31 -7-56 -13-56 0-106 12-56 6-56 18-31 10-31 23 0Z"/>`).join('')}</g>`;
 return `<div class="art ${banner?'banner':''}" style="--sky:${sky}"><svg viewBox="0 0 1000 320" preserveAspectRatio="xMidYMid slice" aria-hidden="true"><path fill="${light}" opacity=".25" d="M0 100 1000 15V320H0Z"/><circle cx="785" cy="90" r="51" fill="${sun}"/>${motif}</svg>${banner?`<div><div class="cap">Published by ${p.publisher}</div><h1>${p.name}</h1><p>${escapeText(p.desc)}</p></div>`:`<span class="mark">${p.name[0]}</span>`}</div>`
}
let current='networks',section='announcements',filter='all',detail='',origin='',query='',busy=null,role='member';
const nav=(action,label,yes)=>btn(action,label,yes?'on':'',yes?'aria-current="page"':'');
function status(msg){$('message').textContent=msg}
function networkNav(){
 return `<div class="cap">Your network</div><div class="row" style="padding:10px"><span class="bubble">W</span><div><strong>Workshop</strong><div class="hint">4 of 6 online</div></div></div>
 <div class="cap">Channels</div>${['announcements','releases','maintenance'].map(x=>nav('net:'+x,icon('hash')+x,section===x)).join('')}
 <div class="cap">Network</div>${nav('net:catalog',icon('Packages')+'Packages',section==='catalog')}${nav('net:members',icon('people')+'Members',section==='members')}
 <div class="cap">Preview as</div>${btn('role',role==='member'?'Member · Switch':'Owner · Switch')}
 ${role==='owner'?nav('net:admin','Administration',section==='admin'):''}
 <div class="hint">Public membership<br>Synced with 3 peers</div>`
}
const people=[['Alex Kim','Editor'],['Sam Rivers','You'],['Bea Chen','Member'],['Jo Reis','Member'],['Nora West','Owner'],['Ari Stone','Member']];
function members(limit=6){
 return people.slice(0,limit).map(([n,r],i)=>`<div class="row listrow"><span class="bubble avatar">${n.split(' ').map(x=>x[0]).join('')}</span><div class="grow"><strong>${n}</strong><div class="hint">${r==='Editor'?'Member':r}</div></div><span class="${i<4?'online':'muted'} hint">${i<4?'Online':'Offline'}</span></div>`).join('')
}
function post(title,text,when,linked=false){
 return `<div class="panel feed"><div class="bar"><div class="row"><span class="bubble avatar">NW</span><strong>Nora West</strong>${tag('Owner','green')}</div><small>${when}</small></div><h2>${title}</h2><p>${text}</p>${linked?`<div class="row packageFocus">${art('atlas')}<div class="grow"><h3>Atlas 2.4.0</h3><small>Studio Works · Beta</small></div>${btn('open:atlas','View package','mini')}</div>`:''}</div>`
}
function network(){
 const key=section;
 const heading={announcements:'Announcements',catalog:'Workshop packages',members:'Members',admin:'Administration',releases:'Releases',maintenance:'Maintenance'}[key];
 const news=post('Atlas 2.4 is ready to try','The new map editor is available on <strong>beta</strong>. Open the package to read what changed or subscribe to future builds.','Today · 09:40',true);
 let inner=key==='catalog'?`<p class="muted">Recommended by Workshop. Your subscriptions stay under Packages.</p><div class="cards">${Object.keys(apps).map(card).join('')}</div>`:
 key==='members'?`<div class="panel">${members()}</div>`:
 key==='admin'?`<div class="panel"><h2>Owner controls</h2><p>Public join is open. Invitations, announcements and catalog changes require the owner’s signature.</p><p>Role switching is illustrative. This preview cannot grant access or issue invitations.</p></div>`:
 `<div class="split"><div>${key==='maintenance'?post('Community seed maintenance','One mirror will be offline on Sunday. Peer transfers can continue.','Yesterday'):key==='releases'?news:news+post('Welcome to Workshop','Find our tools in <strong>Network → Packages</strong>. Subscribe to the ones you want to keep up with.','Monday')}</div>
 <div><div class="panel"><div class="bar"><h3>Members</h3>${btn('net:members','All 6','plain link')}</div>${members(4)}</div><div class="panel space"><h3>Network status</h3><p>Owner offline · 3 peers reachable</p><small>Signed policy current. Public joins available.</small></div></div></div>`;
 return `<div class="cap">Workshop / ${role==='member'?'Public member':'Owner preview'}</div><div class="bar tight"><h1>${heading}</h1>${tag('●  Synced','green')}</div><div class="space">${inner}</div>`
}
function card(id){
 const p=apps[id];
 return `<div class="card">${btn('open:'+id,art(id),'open','aria-label="View '+p.name+'"')}<div class="body"><div class="bar"><h3>${btn('open:'+id,p.name,'plain link')}</h3>${tag(p.installed?'Installed':p.sub?'Subscribed':'Available',p.installed?'green':'')}</div><small>${p.publisher} · ${p.version} · ${p.branch}</small><div class="light truncate">${escapeText(p.desc)}</div><div class="bar">${btn('open:'+id,'Details','mini')}${p.installed?btn('launch:'+id,icon('play')+'Launch','primary mini'):btn('install:'+id,'Install','primary mini')}</div></div></div>`
}
function libraryNav(){
 return `<div class="cap">Library</div>${Object.entries({all:'All packages',installed:'Installed',sub:'Subscriptions',pin:'Pinned'}).map(([id,n])=>nav('lib:'+id,n+`<span class="num">${Object.values(apps).filter(p=>id==='all'||p[id]).length}</span>`,!detail&&filter===id)).join('')}
 <div class="cap">Pinned apps</div>${Object.keys(apps).filter(id=>apps[id].pin).map(id=>nav('open:'+id,`<span class="bubble">${apps[id].name[0]}</span> ${apps[id].name}`,id===detail)).join('')||'<div class="hint">Pin a package for quick access.</div>'}`
}
function cards(){
 return Object.keys(apps).filter(id=>(filter==='all'||apps[id][filter])&&(apps[id].name+' '+apps[id].publisher).toLowerCase().includes(query.toLowerCase())).map(card).join('')||'<p class="muted">No matches. Try All packages or clear your search.</p>'
}
function library(){
 return `<div class="cap">Windows · ARM64</div><div class="bar tight"><h1>Packages</h1><input aria-label="Search packages" class="search" id="search" placeholder="Search apps or publishers" value="${escapeText(query)}"></div><p class="muted tight">Your apps and subscriptions across networks.</p><div class="cards" id="cards">${cards()}</div>`
}
const artifact=config.artifact.find(x=>x.os==='windows'&&x.arch==='arm64');
const installedDefault=config.launch.default_profile;
const profiles=config.launch.profile;
function options(list,selected){return list.map(x=>`<option value="${x.id}" ${x.id===selected?'selected':''}>${escapeText(x.label)}</option>`).join('')}
function packagePage(id){
 const p=apps[id],atlas=id==='atlas',launchable=!atlas||config.launch.kind==='application';
 return `${btn('back',icon('back')+(origin==='networks'?'Workshop':origin==='studio'?'Studio':'Packages'),'plain back')}
 ${art(id,true)}
 <div class="bar headline"><div><div class="row">${tag('Publisher verified','green')}${tag(p.branch,p.branch==='beta'?'gold':'')}</div><div class="hint tight">${p.name} ${p.version} · Windows ARM64 · ${p.size} MiB</div></div>
 <div class="actions">${atlas&&launchable&&p.installed?`<select aria-label="Launch profile" id="profile">${options(profiles,p.profile||installedDefault)}</select>`:''}
 ${p.installed?(launchable?btn('launch:'+id,icon('play')+'Launch','primary'):tag('Installed · Files only')):btn('install:'+id,'Install','primary')}
 ${btn('sub:'+id,p.sub?'Subscribed ✓':'Subscribe')}${btn('pin:'+id,icon('pin')+(p.pin?'Pinned':'Pin'))}</div></div>
 <div class="split space"><div><div class="panel"><h2>About ${p.name}</h2><p class="truncate">${escapeText(p.about)}</p><div class="actions space">${atlas?page.highlights.map(x=>tag(x)).join(''):''}</div>
 ${atlas?`<div class="actions space">${btn('docs','Documentation ↗','plain link')}${btn('support','Support ↗','plain link')}</div>`:''}</div>
 <div class="panel space"><div class="bar"><h2>Release notes</h2><small>${p.version}</small></div><p class="truncate">${escapeText(p.notes)}</p></div></div>
 <div><div class="panel"><h3>Package details</h3><div class="details space"><span>Publisher</span><span>${p.publisher}</span><span>Channel</span><span>${p.branch}</span><span>Network</span><span>${p.source}</span><span>Status</span><span>${p.installed?'Installed':'Available'}</span><span>Updates</span><span>${p.sub?'Download only':'Manual'}</span><span>Sources</span><span>GitHub + peers</span></div>
 ${p.installed?`<div class="actions space">${btn('verify:'+id,'Verify files','mini')}${btn('remove:'+id,'Uninstall','mini')}</div>`:''}</div>
 ${atlas?`<div class="panel space"><div class="cap">Developer preview</div><p>See how this page was built.</p>${btn('studio','Edit in Studio','tight wide')}</div>`:''}</div></div>`
}
function exportText(){
 const original=fixture.toml;
 return original.split('\n').map(line=>{
  const key=line.split(' = ')[0];
  const values={summary:page.summary,about:page.about,accent:page.accent,notes:config.release.notes,default_profile:config.launch.default_profile};
  return Object.hasOwn(values,key)?key+' = '+JSON.stringify(values[key]):line;
 }).join('\n');
}
function studio(){
 return `<div class="cap">Studio Works / studio.atlas</div><div class="bar tight"><h1>Package editor</h1><div class="actions">${btn('export','Export TOML') }${btn('open:atlas','View full page','primary')}</div></div>
 <p class="muted tight">Edit the local draft. Export saves a package manifest, not a published release.</p>
 <div class="studio space"><div class="panel"><h2>Page content</h2>
 <label class="field">Short description<textarea id="summary" maxlength="140" rows="3">${escapeText(page.summary)}</textarea></label>
 <label class="field">About<textarea id="about" maxlength="1000" rows="5">${escapeText(page.about)}</textarea></label>
 <label class="field">Artwork palette<select id="accent">${options(['lagoon','violet','apricot'].map(id=>({id,label:id[0].toUpperCase()+id.slice(1)})),page.accent)}</select></label>
 <label class="field">Release notes<textarea id="notes" rows="3" maxlength="500">${escapeText(config.release.notes)}</textarea></label>
 <h3 class="space">Launch behavior</h3><label class="field">Default profile<select id="default_profile">${options(profiles,config.launch.default_profile)}</select></label>
 <p class="hint">Windows ARM64 resolves to ${escapeText(artifact.entry)}. Edit artifact paths and arguments in the manifest before packaging.</p></div>
 <div><div class="cap">Live preview · Sample data</div><div class="tight" id="live"></div><details class="panel space"><summary>Generated atlas.toml</summary><pre id="manifest"></pre></details></div></div>`
}
function preview(){
 $('live').innerHTML=art('atlas',true)+`<div class="panel space"><h3>About Atlas</h3><p class="truncate">${escapeText(page.about)}</p><h3 class="space">Release notes</h3><p class="truncate">${escapeText(config.release.notes)}</p></div>`;
 $('manifest').textContent=exportText()
}
function render(){
 $('tabs').innerHTML=['Networks','Packages','Studio'].map(name=>nav(name.toLowerCase(),icon(name)+name,current===name.toLowerCase())).join('');
 $('side').innerHTML=current==='networks'?networkNav():current==='packages'?libraryNav():`<div class="cap">Project</div>${nav('studio','Atlas · Draft',true)}${btn('open:atlas','Preview page')}${btn('export','Export atlas.toml')}<div class="hint">One manifest · Five build targets</div>`;
 $('view').innerHTML=current==='networks'?network():current==='studio'?studio():detail?packagePage(detail):library();
 if(current==='studio')preview();
 status('');
}
function ask(title,body,label,done){
 $('question').textContent=title;$('explanation').textContent=body;$('yes').textContent=label;busy=done;$('confirm').showModal()
}
$('no').onclick=()=>$('confirm').close();
$('yes').onclick=()=>{const fn=busy;$('confirm').close();if(fn)fn()};
$('confirm').onclose=()=>{busy=null};
function command(action){
 const [a,id]=action.split(':'),p=apps[id];
 if(a==='reset'){location.reload();return}
 if(a==='role'){role=role==='member'?'owner':'member';if(section==='admin')section='announcements'}
 if(a==='net'){section=id;current='networks';detail=''}
 if(a==='lib'||a==='packages'){filter=id||'all';query='';detail='';current='packages'}
 if(a==='networks'||a==='studio'){current=a;detail=''}
 if(a==='open'){if(!detail)origin=current;detail=id;current='packages'}
 if(a==='back'){detail='';current=origin||'packages'}
 if(a==='pin'){p.pin=!p.pin;render();status(p.pin?'Pinned to your library.':'Removed from pinned apps.');return}
 if(a==='sub')return ask(p.sub?'Unsubscribe from '+p.name+'?':'Subscribe to '+p.name+'?',p.sub?'Keep installed files and stop automatic downloads.':'Download verified '+p.branch+' releases automatically. You choose when to install.',p.sub?'Unsubscribe':'Subscribe',()=>{p.sub=!p.sub;render();status(p.sub?'Subscription added.':'Subscription removed.')});
 if(a==='install'||a==='remove'){
  const add=a==='install';
  return ask((add?'Install ':'Uninstall ')+p.name+'?',add?`${p.publisher} · ${p.version} · ${p.branch} · Windows ARM64. Download ${p.size} MiB, verify and stage per user. Launch separately.`:'Remove managed program files. Keep project data and subscriptions.',add?'Simulate install':'Simulate removal',()=>{p.installed=add;render();status(add?'Installed in this preview.':'Removed in this preview.')})
 }
 if(a==='launch'&&p.installed){
  const profile=profiles.find(x=>x.id===(p.profile||installedDefault));
  const target=id==='atlas'?[artifact.entry,...profile.args].join(' '):p.name+'.exe';
  return ask('Launch '+p.name+'?',`Simulation only. Crane would verify the installed entry and start ${target} from version ${p.version}.`,'Simulate launch',()=>status('Launch simulated · '+target+' · No process started.'))
 }
 if(a==='verify'){status('Preview result · Installed files match the sample manifest. No files were scanned.');return}
 if(a==='docs'||a==='support'){status('Example link only · '+(a==='docs'?page.documentation:page.support));return}
 if(a==='export'){
  const link=document.createElement('a');link.href=URL.createObjectURL(new Blob([exportText()],{type:'application/toml'}));link.download='atlas.toml';link.click();setTimeout(()=>URL.revokeObjectURL(link.href),1000);status('Exported atlas.toml. Validate the build files before publishing.');return
 }
 render();window.scrollTo(0,0);
}
document.addEventListener('click',e=>{const b=e.target.closest('[data-action]');if(b)command(b.dataset.action)});
document.addEventListener('input',e=>{
 const {id,value}=e.target;
 if(id==='search'){query=value;$('cards').innerHTML=cards();return}
 if(id==='profile'){apps.atlas.profile=value;return}
 if(current!=='studio')return;
 if(['summary','about','accent'].includes(id))page[id]=value;
 else if(id==='notes')config.release.notes=value;
 else if(id==='default_profile')config.launch.default_profile=value;
 preview()
});
if(location.hash==='#studio')current='studio';
if(location.hash==='#packages')current='packages';
if(location.hash==='#atlas'){current='packages';origin='packages';detail='atlas'}
render();
