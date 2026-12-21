from pathlib import Path
import sys,json,tomllib
sys.path.insert(0,'design-tools')
import markdown
src=Path(__file__).resolve().parent
config=(src/'atlas.toml').read_text(encoding='utf-8-sig')
artifacts=tomllib.loads(config)['artifact']
fixture=json.dumps(dict(config=tomllib.loads(config),toml=config)).replace('<',r'\u003c').replace('>',r'\u003e').replace('&',r'\u0026')
desktop=(src/'desktop.html').read_text(encoding='utf8').replace('__APP__',(src/'desktop.js').read_text(encoding='utf8')).replace('__DATA__',fixture)
Path('Crane-Desktop.html').write_text(desktop,encoding='utf8')
if (src/'atlas.toml').resolve()!=Path('atlas.toml').resolve():
 Path('atlas.toml').write_bytes((src/'atlas.toml').read_bytes())
reference=(src/'README.md').read_text(encoding='utf-8-sig')
md=(src/'blueprint.md').read_text(encoding='utf8')+'\n'+reference[reference.index('## 1. What it feels like'):]
md+='\n\n'+(src/'decisions.md').read_text(encoding='utf8')
md=md.replace('## 12.', '### Example publisher configuration\n\n~~~toml\n'+config+'\n~~~\n\n## 12.')
m=markdown.Markdown(extensions=['tables','fenced_code','toc'])
body=m.convert(md)
demo=(src/'delivery-demo.html').read_text(encoding='utf8')
body=body.replace('<h3 id="who-connects-to-whom">', demo+'<h3 id="who-connects-to-whom">')
assert 'id="delivery-demo"' in body
mesh='<h3 id="a-concrete-offline-example">'
assert mesh in body
body=body.replace(mesh,(src/'network-demo.html').read_text(encoding='utf8')+mesh)
anchor='<h3 id="the-boundary-that-keeps-core-small">'
assert anchor in body
body=body.replace(anchor,(src/'launcher.html').read_text(encoding='utf8')+anchor)
body=body.replace('<h2 id="1-','<p class="eyebrow">Reference · Workflows and policies</p><h2 id="1-')
toc=''.join('<a href="#'+x['id']+'">'+x['name']+'</a>' for x in m.toc_tokens[0]['children'])
page="""<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Crane · Launcher and distribution</title>
<style>
*{box-sizing:border-box}body{background:#f6f7f4;color:#1f3240;margin:0;font:16px/1.65 system-ui}main{max-width:1280px;margin:auto;display:grid;grid-template-columns:265px minmax(0,1fr);gap:42px;padding:36px 26px}nav{max-height:calc(100vh - 50px);overflow-y:auto;position:sticky;top:26px;align-self:start}nav a{display:block;padding:5px 0;font-size:13px;text-decoration:none;color:#345364}nav strong,label,.eyebrow{font:700 12px system-ui;letter-spacing:.1em;text-transform:uppercase}nav strong{display:block;padding:12px 0;color:#10726c}h1,h2,h3{line-height:1.16;letter-spacing:-.035em}h1{font-size:clamp(34px,5vw,58px);margin:0}h2{font-size:30px;border-top:1px solid #bfcfcd;margin-top:42px;padding-top:28px}a{color:#006961}a:hover{text-decoration:underline}table{width:100%;border-collapse:collapse;background:white;font-size:14px}td,th{border:1px solid #d5e0db;padding:11px;text-align:left;vertical-align:top;overflow-wrap:anywhere}th{background:#dfebe7}li{margin:10px 0}pre,section{border-radius:14px;background:#122f40;color:#edf5f4;padding:24px;overflow:auto}section h3{font-size:24px;margin:9px 0 20px}section .eyebrow,output b{color:#80ebce}form{display:grid;grid-template-columns:repeat(2,1fr);gap:12px}select{display:block;color:white;background:#22465a;border:1px solid #567587;border-radius:6px;padding:10px;width:100%;font:15px system-ui;margin-top:5px}output{display:block;padding-top:16px;border-top:1px solid #567587;margin-top:20px;overflow-wrap:anywhere}output b{display:block}output span{font-size:15px}code{font-size:.94em}td code{white-space:normal}#roster{margin:8px 0;font-weight:600}fieldset{border:1px solid #567587;border-radius:8px;min-width:0;margin:0;padding:12px}fieldset label{display:block;letter-spacing:0;text-transform:none;font:15px/1.8 system-ui}input[type=checkbox]{accent-color:#80ebce}fieldset label:has(:disabled){opacity:.5}output div{margin:8px 0;font-size:14px}#reason{display:block;margin:12px 0}form{grid-template-columns:repeat(2,minmax(0,1fr))}article{min-width:0;overflow-wrap:anywhere}pre{font-size:14px}section small{opacity:.76} @media(max-width:850px){main{display:block;padding:22px 15px}nav{display:none}td,th{padding:6px}form{grid-template-columns:1fr}}@media print{nav{display:none}main{display:block;padding:0}section{display:none}tr{break-inside:avoid}pre{white-space:pre-wrap;color:black}}
</style><main><nav><strong>Crane / Architecture</strong>"""+toc+"""</nav><article>"""+body.replace('<h2 id="2-', '''<section><div class="eyebrow">Interactive example · Atlas 2.4.0 beta</div><h3>Which release would I get?</h3>
<form id="demo">
<label>Operating system<select id="os"><option value="windows">Windows 11</option><option value="macos">macOS 14</option><option value="linux">Linux · glibc 2.35</option><option value="musl">Linux · musl</option></select></label>
<label>Native CPU<select id="arch"><option>arm64</option><option>x64</option><option>x86</option></select></label>
<fieldset><legend>Available sources</legend>
<label><input type="checkbox" id="github" checked> GitHub</label>
<label><input type="checkbox" id="peers" checked> Authorized peers</label>
</fieldset>
<label>Subscription<select id="policy"><option>Download automatically</option><option>Follow only</option><option>Keep updated</option><option>Paused</option></select></label>
<label>Publisher verification<select id="trust"><option>Verified</option><option>Failed or expired</option></select></label>
<label>Install permissions<select id="permissions"><option>Already approved</option><option>New permissions</option></select></label>
</form><output aria-live="polite"><b id="file"></b><span id="action"></span></output><small>Illustrative selection only. No network requests or downloads.</small></section>
<h2 id="2-''',1)+"""</article></main>
<script>
const artifacts="""+json.dumps(artifacts)+""";
function choose(os,arch,sources,policy,trust,permissions){
 if(trust)return ['Update blocked','Refresh trusted metadata before using any source.'];
 const a=artifacts.find(x=>x.os===os&&(x.arch===arch||(x.arch==='universal'&&['x64','arm64'].includes(arch))));
 if(!a)return ['No compatible build','Stay on the current version. No fallback to another CPU or ABI.'];
 const name=a.file.slice(5);
 if(policy===3)return [name,'Subscription paused.'];
 if(policy===1)return [name,'Notify only. No automatic download.'];
 if(sources===3)return [name,'Queued until an approved source becomes available.'];
 const route=['Use peers and GitHub.','Fetch from GitHub.','Fetch from authorized peers.'][sources];
 return [name,route+' Verify every chunk and the final file. '+(policy===0?'Wait for Install.':permissions?'Ask before granting new permissions.':'Stage, activate and check health. Revert on failure.')];
}
function render(){
 const $=id=>document.getElementById(id);
 const [file,msg]=choose($('os').value,$('arch').value,($('github').checked?0:2)+($('peers').checked?0:1),...['policy','trust','permissions'].map(id=>$(id).selectedIndex));
 $('file').textContent=file;$('action').textContent=msg;
}
document.getElementById('demo').addEventListener('change',render);render();
</script></html>"""
page=page.replace('</script>',(src/'delivery-demo.js').read_text(encoding='utf8')+'</script>')
assert len(artifacts)==5 and page.count('<section>')==1 and len(m.toc_tokens[0]['children'])==24
page=page.replace('</style>',(src/'launcher.css').read_text(encoding='utf8')+'</style>')
page=page.replace('<article>', '<article><div class="quick"><a href="#14-decisions-and-compatibility">V1 decisions</a> &nbsp;|&nbsp; <a href="Crane-Desktop.html">Open desktop preview</a> &nbsp;|&nbsp; <a href="#mesh">Try offline networks</a> &nbsp;&middot;&nbsp; <a href="#features">Try Features</a> &nbsp;·&nbsp; <a href="#delivery-demo">Test delivery</a> &nbsp;·&nbsp; <a href="#reproduce-the-design-locally">Run the models</a></div>')
page=page.replace('</style>','.quick{font-size:14px;margin-bottom:20px}h1{font-size:clamp(30px,4vw,49px)}h2,h3,section{scroll-margin-top:18px}th,td{text-align:left}pre{tab-size:2}</style>')
page=page.replace('</html>', '<script>\n'+(src/'planner.js').read_text(encoding='utf8')+'\n'+(src/'network-demo.js').read_text(encoding='utf8')+'\n'+(src/'launcher-ui.js').read_text(encoding='utf8')+'\n</script></html>')
Path('Crane-Architecture.html').write_text(page,encoding='utf8')
import zipfile
extras=['decisions.md','package.schema.json','check-package.py']
for n in extras:
 if (src/n).resolve()!=Path(n).resolve():
  Path(n).write_bytes((src/n).read_bytes())
with zipfile.ZipFile('Crane-Architecture.zip','w',zipfile.ZIP_DEFLATED) as z:
 for n in extras+['README.md','atlas.toml','delivery-demo.js','delivery-demo.html','render.py','test-design.js','blueprint.md','planner.js','launcher.html','launcher-ui.js','launcher.css','reference.py','test-ui.js','test-network.js','network-demo.html','network-demo.js','test-invites.py','desktop.js','desktop.html','test-desktop.js']: z.write(src/n,n)
 z.write('Crane-Architecture.html')
 z.write('Crane-Desktop.html')

