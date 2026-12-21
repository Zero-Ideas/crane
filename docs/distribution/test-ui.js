// Optional interaction tests. Run npm install --no-save jsdom@26.1.0 first.
const {JSDOM}=require("jsdom"), assert=require("node:assert/strict");
const fs=require("node:fs"), {execFileSync}=require("node:child_process");
const doc=new JSDOM(fs.readFileSync("Crane-Architecture.html","utf8"),{runScripts:"dangerously"}).window.document;
const el=id=>doc.getElementById(id);
const click=id=>el(id).click();
const trace=()=>JSON.parse(el("trace").textContent.split("\n").slice(2).join("\n"));
assert(el("review").disabled);
click("pick-peers");
assert(el("pick-packages").disabled&&el("pick-packages").checked);
assert.match(el("why-packages").textContent,/Required by Peer/);
assert.deepEqual(trace(),JSON.parse(execFileSync(process.execPath,[__dirname+"/planner.js","peers"],{encoding:"utf8"})));
click("review");
assert.equal(doc.activeElement.id,"reviewTitle");
assert.equal(el("confirm").hidden,false);
click("back");
assert.equal(doc.activeElement.id,"review");
click("review");
for(const [condition,expected] of [["offline","Waiting for connection"],["stale","Review again"],["bad","Verification failed"],["crash","Rolled back"]]){
 el("fault").value=condition;click("apply");
 assert(el("outcome").textContent.startsWith(expected));
 assert.equal(trace().mib,17);
 if(condition==="stale"){assert(el("confirm").hidden);click("review");}
}
el("fault").value="ok";click("apply");
assert.equal(trace().mib,0);
click("pick-peers");
assert.deepEqual(trace().remove,["peers","packages"]);
click("review");el("fault").value="busy";click("apply");
assert.match(el("outcome").textContent,/Waiting for jobs/);
click("reset");
click("pick-packages");click("pick-peers");click("pick-peers");
assert.deepEqual(trace().active,["packages"]);
click("pick-peers");click("review");click("apply");
click("pick-packages");
assert.match(el("preview").textContent,/Selection only/);
click("review");
assert.match(el("changes").textContent,/Remove when no longer required: Packages/);
el("kind").selectedIndex=1;el("kind").dispatchEvent(new doc.defaultView.Event("change",{bubbles:true}));
assert(el("mirror").disabled&&el("seed").disabled);
assert.doesNotMatch(el("chenRow").textContent,/GitHub|Seed/);
console.log("Feature selection, review, focus, rollback, removal, CLI parity and privacy controls passed.");

assert.match(el('joinAccess').textContent,/Joined as a public member/);
el('joinMode').selectedIndex=1;
el('joinMode').dispatchEvent(new doc.defaultView.Event('change',{bubbles:true}));
assert(el('ruleState').disabled);
assert.match(el('joinAccess').textContent,/queued/);
