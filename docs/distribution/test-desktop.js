const {JSDOM}=require('jsdom'), assert=require('node:assert/strict');
const {window:w}=new JSDOM(require('fs').readFileSync('Crane-Desktop.html','utf8'),{
 runScripts:'dangerously',url:'https://preview.invalid/',beforeParse(w){
 w.scrollTo=()=>{};
 w.HTMLDialogElement.prototype.showModal=function(){this.open=true};
 w.HTMLDialogElement.prototype.close=function(){this.open=false};
}});
const get=id=>w.document.getElementById(id);
function click(action){
 const b=w.document.querySelector('[data-action="'+action+'"]');
 assert.ok(b,action);b.click()
}
function input(id,value){get(id).value=value;get(id).dispatchEvent(new w.Event('input',{bubbles:true}))}
click('open:atlas'); assert.equal(get('profile').value,'standard'); click('studio');input('default_profile','safe');click('networks');click('open:atlas');assert.equal(get('profile').value,'standard');click('launch:atlas');assert.doesNotMatch(get('explanation').textContent,/--safe-mode/);get('no').click();input('profile','safe');click('launch:atlas');
assert.match(get('explanation').textContent,/Atlas.exe --safe-mode/);
get('yes').click();assert.match(get('message').textContent,/simulated/);
click('back');click('net:members');click('net:catalog');click('packages');
click('lib:installed');click('lib:all');click('install:pulse');get('no').click();
click('install:pulse');get('yes').click();click('lib:installed');click('open:pulse');
click('sub:pulse');get('yes').click();click('back');click('lib:sub');click('open:pulse');
click('studio');
const title='Explore "Earth" <img src=x>';
input('summary',title);input('default_profile','safe');
assert.ok(get('live').textContent.includes(title));assert.equal(get('live').querySelector('img'),null);
const draft=JSON.parse(require('child_process').execFileSync('python',['-c','import sys,tomllib,json;print(json.dumps(tomllib.loads(sys.stdin.buffer.read().decode())))'],{input:get('manifest').textContent}));
assert.equal(draft.page.summary,title);assert.equal(draft.launch.default_profile,'safe');assert.equal(draft.artifact.length,5);
click('open:atlas');assert.ok(get('view').textContent.includes(title));click('back');assert.ok(get('live'));
console.log('Desktop navigation, launch, library, Studio and TOML round trip passed');w.close();
