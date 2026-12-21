// Offline trust-boundary fixtures. Not production serialization, credential storage or TUF.
const assert=require("node:assert/strict");
const {generateKeyPairSync,sign,verify,createHash}=require("node:crypto");
const key=()=>generateKeyPairSync("ed25519");
const [root,owner,member,publisher,replacement]=Array.from({length:5},key);
const hash=bytes=>createHash('sha256').update(bytes).digest('hex');
const pub=pair=>pair.publicKey.export({format:'pem',type:'spki'});
const network=hash(pub(root));
function seal(pair,body){
 const bytes=Buffer.from(JSON.stringify(body));
 return {bytes,signature:sign(null,bytes,pair.privateKey)};
}
function read(record,publicKey){
 if(!verify(null,record.bytes,publicKey,record.signature))throw Error('BAD_SIGNATURE');
 return JSON.parse(record.bytes);
}
const check=(ok,reason)=>{if(!ok)throw Error(reason)};
function rotate(replica,certificate){
 const c=read(certificate,pub(root));
 check(c.kind==='admin'&&c.network===replica.network,'WRONG_SCOPE');
 check(c.epoch===replica.epoch+1,'BAD_EPOCH');
 Object.assign(replica,{admin:c.key,epoch:c.epoch,seq:0,head:hash(certificate.bytes),policy:null,frozen:false});
}
function sync(r,event){
 const e=read(event,r.admin);
 check(e.kind==='policy'&&e.network===r.network&&e.epoch===r.epoch,'WRONG_SCOPE');
 if(e.seq===r.seq){
  if(hash(event.bytes)===r.head)return;
  r.frozen=true;throw Error('FORK');
 }
 check(!r.frozen,'FROZEN');
 check(e.seq===r.seq+1&&e.prev===r.head,'BAD_CHAIN');
 Object.assign(r,{policy:e,seq:e.seq,head:hash(event.bytes)});
}
function fetchPrivate(r,descriptor,bytes,now,approvedPublisher){
 check(!r.frozen&&r.policy&&r.policy.expires>now,'STALE_POLICY');
 check(r.policy.members.includes(pub(member)),'REMOVED');
 check(r.policy.publisher===approvedPublisher,'UNAPPROVED_PUBLISHER');
 const release=read(descriptor,approvedPublisher);
 check(release.kind==='release'&&release.id===r.policy.id&&release.branch===r.policy.branch,'WRONG_PACKAGE');
 check(release.expires>now,'STALE_RELEASE');
 check(hash(bytes)===release.digest,'DAMAGED');
 return bytes;
}
const r={epoch:0,network};
const cert=(epoch,pair)=>seal(root,{kind:'admin',network,epoch,key:pub(pair)});
rotate(r,cert(1,owner));
const policy={kind:'policy',network,epoch:1,seq:1,prev:r.head,members:[pub(member)],publisher:pub(publisher),id:'studio.atlas',branch:'beta',expires:200};
const event=seal(owner,policy);
for(const k of [member,publisher,replacement])assert.throws(()=>sync(r,seal(k,policy)),/BAD_SIGNATURE/);
assert.throws(()=>rotate(r,seal(member,{kind:'admin',network,epoch:2,key:pub(member)})),/BAD_SIGNATURE/);
assert.throws(()=>sync(r,seal(owner,{...policy,network:'other'})),/WRONG_SCOPE/);
sync(r,event);sync(r,event);
const bytes=Buffer.from("Atlas ARM64 from a peer");
const release={kind:'release',id:policy.id,branch:'beta',expires:150,digest:hash(bytes)};
const signed=seal(publisher,release);
const fetch=(d=signed,b=bytes,t=100)=>fetchPrivate(r,d,b,t,pub(publisher));
assert.deepEqual(fetch(),bytes); // No owner or network lookup
assert.throws(()=>fetch(seal(owner,release)),/BAD_SIGNATURE/);
assert.throws(()=>fetch(seal(member,release)),/BAD_SIGNATURE/);
assert.throws(()=>fetch(seal(publisher,{...release,branch:'nightly'})),/WRONG_PACKAGE/);
assert.throws(()=>fetch(signed,Buffer.from('altered')),/DAMAGED/);
assert.throws(()=>fetch(signed,bytes,160),/STALE_RELEASE/);
assert.throws(()=>fetch(signed,bytes,201),/STALE_POLICY/);
sync(r,seal(owner,{...policy,seq:2,prev:r.head,members:[]}));
assert.throws(()=>fetch(),/REMOVED/);
assert.throws(()=>sync(r,event),/BAD_CHAIN/);
assert.throws(()=>sync(r,seal(owner,{...policy,seq:2})),/FORK/);
assert.throws(()=>fetch(),/STALE_POLICY/);
rotate(r,cert(2,replacement));
assert.throws(()=>rotate(r,cert(1,owner)),/BAD_EPOCH/);
assert.throws(()=>sync(r,event),/BAD_SIGNATURE/);
sync(r,seal(replacement,{...policy,epoch:2,prev:r.head,publisher:pub(member)}));
assert.throws(()=>fetch(),/UNAPPROVED_PUBLISHER/);
console.log("Offline authority, rotation, revocation and package separation fixtures passed.");
