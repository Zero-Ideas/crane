# Crane distribution architecture

See the [v1 decisions and release gates](decisions.md) and [package schema](package.schema.json) for the proposed implementation contract.

**Workflow reference · 05**  
Read the [launcher and distribution blueprint](blueprint.md) first. It defines component boundaries, failure behavior, UX and developer contracts.  
One package can come from GitHub, a nearby peer or both. The publisher signs the release once. The client checks the same release regardless of who supplied the bytes.

## 1. What it feels like

A studio publishes **Atlas 2.4.0** to its beta branch. An admin recommends it in a network called Workshop. Sam joins on an ARM Windows laptop with an invitation that allows one use. Joining shows the roster, announcements and recommended packages. Nothing installs.

Sam opens Atlas, sees the verified publisher, current branch, selected Windows ARM64 build, size and requested permissions, then chooses **Subscribe → Download automatically**. A nearby member has part of the file. Crane can use that peer and fetch the remaining bytes from GitHub. The result appears in Library as **Ready to install**. If the admin later switches the recommendation to nightly, Sam stays on beta. If Atlas adds a driver, Crane asks separately.

A second user can subscribe to the public Atlas catalog directly without joining Workshop. A third user can keep using stock Crane to send a folder with no changes.

## 2. What ships

| Component | What it does | When it runs |
| --- | --- | --- |
| Crane Core | Desktop and CLI sharing a per-profile engine, manual transfers, cache, resume, small local module manager | Standalone, no account or required service |
| Packages | Catalogs, platform selection, subscriptions, verified storage, installation and rollback | Optional, usable without Networks |
| Networks | Persistent membership, invite management, roster, announcement channels, private catalog references | Optional, usable without Packages |
| Peer distribution | Finds authorized sources and exchanges verified package chunks over WebRTC | Optional, download and seeding switches are separate |
| Launcher | Finds the first compatible build, repairs and updates Crane and itself | Optional, per user, no always-on daemon required |
| Publisher tools | Build validation, signing, promotion, publishing, seeding and release reports | Optional Studio GUI, developer CLI and CI |
| Optional helpers | Rendezvous, live relay, encrypted mailbox or extra seed | Run on consenting member devices or independent hosts. Never required for membership |

**Module boundary.** Ship a small, signed module registry with Core. Load optional features as separate executables via a versioned, local named pipe or Unix socket restricted to the current user. Negotiate protocol versions and grant only the operations needed. The shell renders known controls and data. Modules cannot inject arbitrary UI code or submit shell strings. Only Crane-signed first-party modules in v1. Process separation alone does not sandbox native code. The package installer never gets network admin credentials.

Start a module when enabled, stop it when disabled, and show its storage and background activity. Removing Networks stops private sync and removes credentials. Removing Packages pauses jobs and offers to retain installed apps and data. No silent module installs when following an invite. Views appear only for enabled modules. Stock Crane makes no discovery, catalog or update requests unless the user enables that feature.

## 3. CLI and GUI for every role

**One profile engine owns transfer work.** A user can start a send in the desktop app, inspect it in a terminal and accept it from a headless machine. Both interfaces use typed commands and the same authorization checks, queue, database, transfer receipts and event stream. The GUI never parses command output. All commands below are proposed interfaces.

| Role | Graphical workflow | Terminal workflow |
| --- | --- | --- |
| Client | Crane Desktop → Networks, Inbox, Send, Library, Integrity | `crane network`, `crane send`, `crane inbox`, `crane package`, `crane verify` |
| Publisher | Crane Studio → create from a folder, preview install plan, validate, sign, publish, promote | `crane-pkg init`, `validate`, `build`, `publish`, `promote` |
| Network admin | Admin Console → members, devices, invites, posts, access, package catalog and audit log | `crane-admin members`, `invite`, `post`, `catalog`, `audit` |
| Optional helper operator | Local dashboard for relay, storage and bandwidth limits | `crane-helper status`, `serve`, `stop` |
| Launcher | Setup and Repair → install, update, roll back | `crane-launcher install`, `update`, `repair`, `rollback` |

### Example session

Sam sends one folder to three people. The sender confirms the expanded recipient list. The second terminal belongs to a recipient. Short names below are unique aliases resolved to immutable IDs before approval.

~~~text
crane network join --invite-stdin
crane network members --network workshop
crane send ./Build42 --network workshop --to alex,bea,chen --preview
crane send ./Build42 --network workshop --to alex,bea,chen
crane jobs watch tx_42 --json
crane jobs retry tx_42 --recipient chen

crane inbox list
crane inbox inspect offer_91
crane inbox accept offer_91 --dest ./Incoming
crane verify delivery del_91

crane package subscribe studio.atlas --branch beta --policy download
crane verify package studio.atlas --installed --json
crane package repair studio.atlas --preview
~~~

The admin GUI and CLI share a local owner signing interface. A publisher can use Studio locally and the CLI in CI. Signing uses the configured signing provider and requires the same approvals in either interface.

~~~text
crane-admin invite create --network workshop --uses 5 --expires 24h --role member
crane-admin post create --network workshop --channel releases --file notes.md
crane-pkg validate atlas.toml
crane-pkg publish studio.atlas 2.4.0 --branch beta --to github
crane-admin catalog add studio.atlas --network workshop --branch beta --recommend
~~~

### Process and automation contract

- In portable mode the first GUI or CLI starts the per-profile engine using the same executable in a separate process. A second interface attaches through an OS-protected local socket. Single-instance locking prevents duplicate work. The last interface offers to pause active work or keep the engine running. An opt-in user agent supports headless operation, scheduled downloads and seeding after logout from the GUI. Stock transfers require no service installation.
- Keep the local API off the public network. Authenticate local callers through OS credentials, restrict socket permissions, scope module capabilities, and check every operation. Administrative writes require the designated owner device. A network role never grants access to another member's local engine.
- Commands carry a schema version, request ID, profile, operation, idempotency key and expected revision for mutations. Events carry a job ID, recipient ID when applicable, increasing sequence number, progress and reason code. On a gap, fetch a snapshot and continue from its cursor. Duplicate approvals use an atomic state transition so a GUI click racing a CLI accept cannot write twice.
- Return a job ID immediately or wait with `--wait`. Use JSON for snapshots and newline-delimited JSON for event streams. Keep diagnostics on stderr. Proposed exit codes are 0 success, 2 invalid input, 3 permission or consent required, 4 temporarily unavailable, 5 integrity failure and 6 mixed recipient results. Success on enqueue means accepted for processing. Only a completed wait can assert delivery.
- In unattended mode, missing consent leaves a request pending. Optional headless inbox rules must name the network, permitted senders, destination, size and type limits, quota and expiry. Never execute an incoming file. A general confirmation flag cannot grant trust, approve elevation or override verification. Read secrets from a protected prompt, credential helper or stdin. Redact them from logs and shell examples.

## 4. Many clients, one network

A network of 100 devices can start with four neighbors per device, roughly 200 undirected links if the average degree is four. No central listener is required. Membership is durable, presence expires and data sessions open on demand.

### Combine delivery options

**Broadcast chooses the audience. Sources supply bytes. Routes connect devices.** A job can use all three at once. Hybrid delivery happens whenever multiple permitted sources contribute. There is no exclusive mode selector.

| Decision | Options that can coexist | Scope |
| --- | --- | --- |
| Who receives it? | Individual members, devices and groups | Expand at confirmation, deduplicate overlapping recipients and freeze the list |
| Who can supply bytes? | Original sender, authorized seeds, GitHub Release, approved private origin, encrypted mailbox | Resolve separately per recipient, artifact and chunk |
| How do devices connect? | Direct WebRTC and TURN relay, alongside HTTPS downloads | Choose a valid path per connection. Different connections can use different paths concurrently |
| How long is it available? | Live delivery plus an optional pre-positioned encrypted copy with a TTL | Requires storage permission, quota and a retention deadline |
| Who can redistribute it? | Sender only, approved hosts, opted-in network peers or public distribution | Publisher or sender sets a ceiling. Each contributing device must opt in |
| How does Crane prioritize work? | Locality, cost, bandwidth cap, maximum parallel sources and standby preferences | The local device can further restrict any job |

A **private send**, **team release** or **low-bandwidth** preset fills in these controls. Show the effective choices and explain disabled options before confirmation. The CLI accepts lists and the GUI offers checkboxes. Both submit the same delivery policy.

~~~text
crane send ./Build42 --network workshop --to alex,bea,chen --sources sender,mailbox --peer-routes direct,relay --mailbox-ttl 24h --preview
crane package fetch studio.atlas --branch beta --sources github,peers --peer-routes direct,relay --max-sources 3
~~~

**Planning rule.** Intersect publisher or sender permissions, network rules, device preferences, current grants and recipient consent. Filter available copies by the exact authenticated artifact digest and chunk map. Rank eligible paths by cost, latency and available bandwidth. Restrict peer discovery before contacting a peer. HTTPS origins do not need a WebRTC route. Selecting relay-only for peer connections still allows separately authorized HTTPS. For strict relay-only delivery, disable HTTPS sources too.

**During a job.** Assign distinct missing chunks to active sources with expiring reservations. A sender can reach Alex directly while reaching Chen over TURN, and Chen can also fetch chunks from a LAN seed and GitHub. A recipient on a different CPU resolves its own signed artifact first. Never mix builds. Reassign unfinished chunks as sources leave, join or become unreliable. Deduplicate verified data and progress by artifact and chunk index within the authorized scope. Keep one final verification and one receipt per delivery.

**Failure boundaries.** A damaged chunk removes that source from the current attempt. Retry elsewhere within policy. A bad manifest, revoked access, denied consent or mismatched final digest blocks that delivery across all routes. If no permitted source remains, wait. Switching transports never authorizes publication, seeding, a new trust root or storage in a mailbox. Adding a new hosting destination to an active job requires explicit authorization. Tightening restrictions cancels affected requests immediately.

### Who connects to whom

| Plane | Connections | Stored state |
| --- | --- | --- |
| Coordination | Authenticated neighbor links exchange signed heads and missing records | Replicated roster, tombstones, scoped offers, channel history and per-stream cursors |
| File delivery | Sender opens bounded, on-demand sessions to accepting devices. A TURN relay is an optional live fallback | Private staging and verified chunk progress on each endpoint |
| Package distribution | Subscribers request missing chunks from authorized peers, GitHub or an approved origin | Signed descriptors, source availability with short expiry, local verified chunks |
| Offline delivery | Optional encrypted store-and-forward service with quotas and expiration | Encrypted payload and sealed recipient access data until pickup or expiry |

Reuse [WebRTC data channels](https://www.rfc-editor.org/rfc/rfc8831.html) for live transfers. [TURN](https://www.rfc-editor.org/rfc/rfc8656.html) relays traffic while endpoints are connected. It does not provide an offline mailbox. If direct connections are blocked and no relay is available, report **Waiting for route**. A private file never silently falls back to GitHub.

### One send to many recipients

1. **Select.** Choose people, devices or a group. Expand groups to a fixed list with a recipient count, names and network. Require confirmation for large or network-wide sends. New group members do not inherit old offers. Recheck membership before opening each transfer.
2. **Freeze.** Create one immutable manifest for the selected files and a parent job. Read and hash the content once, subject to storage limits. Detect source mutation and stop that snapshot if it changes. A durable snapshot requires local spool space. Without a spool, the sender must keep the source available and unchanged.
3. **Offer.** Create a delivery per member by default. The original sender serializes device claims and persists the accepted device before releasing its grant. When the sender is unavailable, queue a new claim. A previously authorized device can finish from an approved copy. For offline pickup preselect the receiving device. An explicit every-device selection creates separate IDs. A decline affects only that delivery. Wait for an old lease to expire before reassignment.
4. **Authorize.** Bind a short-lived delivery grant to network, snapshot, intended recipient device, sender device, expiry and allowed operations. Use an established authenticated session with enrolled device keys. For private offers, keep filenames and content manifests inside authenticated encrypted envelopes. Forwarders may observe routing metadata.
5. **Schedule.** Begin with four active peer sessions per device and up to three sources per package, within a shared bandwidth and disk budget. Reserve capacity for interactive sends. Use fair scheduling across networks and recipients with bounded queues and receiver backpressure. Batch large fan-outs and test before raising limits.
6. **Deliver.** Each recipient independently accepts, declines, pauses, retries or resumes. Preserve the existing manual resume confirmation. Use transfer IDs and per-recipient verified chunk maps. A slow recipient cannot block others. Suppress duplicate deliveries after a reconnect by returning the previously stored receipt for the same committed delivery ID.
7. **Report.** Show per-recipient bytes, route, status and reason. Count a delivery as complete only after verification, atomic publication and an authenticated receipt. Distinguish **Delivered**, **Declined**, **Waiting**, **Expired**, **Revoked** and **Failed**. A receipt indicates a device reported completion. It does not prove the person opened the file.

If the sender goes offline, queued offers remain visible until expiry. A recipient can finish only if an authorized copy is available. Default personal sends use the sender as the only source, with direct and relayed connections allowed. Optional offline storage requires explicit sender consent, vetted envelope encryption, deletion after pickup or TTL, and per-network quotas. Peer redistribution of personal files is disabled by default. Package seeding permission never extends to the Inbox.

### Distribution economics

A 1 GiB folder sent privately to 20 recipients requires about 20 GiB of sender payload uploads without replication. Hashing once saves CPU. It does not remove those uploads. For an approved distributable package, the publisher could seed one complete copy to a few peers or an origin. Peers can exchange different verified chunks in parallel. The 20 recipients still need about 20 GiB of aggregate payload downloads. There is no guarantee of a specific bandwidth saving, especially if peers disappear.

For many senders targeting one device, enforce per-sender quotas and inbox limits before reserving storage. Never merge unrelated deliveries by filename. For one device in several networks, partition private discovery, receipts, permissions and caches by network. A member leaving a network invalidates future grants. Already copied bytes may remain.

### Concrete job model

~~~text
Network ── Member ── Device
Snapshot ── File ── Chunk map
Send job ── Delivery per recipient ── Attempts ── Verified receipt
Subscription ── Branch revision ── Release ── Target artifact ── Chunks

tx_42    3 recipients    1 delivered    1 declined    1 waiting
Alex     Delivered       100%           Direct        Receipt verified
Bea      Declined          0%           No session    No bytes sent
Chen     Waiting          62%           Offline       Resume available
~~~

Persist the recipient set and unique delivery IDs before sending offers. Deduplicate requests by sender and idempotency key. Store attempts separately so retries retain history. Jobs close when all children reach a terminal state. Report mixed outcomes explicitly. A membership ban takes priority over a queued retry. On network separation, stop private work when authorization expires. Resume only after a fresh check.

## 5. Integrity Center

Make **Verify**, **Repair**, **View receipt** and **Export report** available in both interfaces. Present evidence separately so a matching hash cannot be mistaken for publisher approval or proof that software is safe.

| Check | What Crane compares | On failure |
| --- | --- | --- |
| Origin | Trusted publisher delegation for a package or enrolled sender device for a network file | Block untrusted package activation. Show temporary tunnel senders as session-only |
| Freshness | Trusted repository revision, expiry, revocations, branch and approved digest | Reject rollback or expired metadata. Keep a working installation available |
| In transit | Chunk index, expected length and SHA-256 from the authenticated manifest | Drop the chunk, retry a different authorized source and record repeated failures |
| Before publishing | Whole-file hashes, manifest paths, sizes and complete inventory in staging | Keep the delivery hidden. Block installation, inspect the source and retry if authorized |
| Installed files | Current bytes and inventory against the trusted signed installation manifest for this exact version | List missing, modified and unexpected paths. Mark unverifiable external installations separately |
| Build origin | Optional verified GitHub attestation against expected repository, workflow and source revision | If policy requires provenance, block a missing or mismatched attestation |
| Audit | Authenticated receipt, actor, device, job, time, digest and verification result | Flag gaps or invalid evidence. Retain a redacted diagnostic report |

Use [TUF metadata](https://theupdateframework.io/docs/metadata/) for authenticated package targets and [GitHub artifact attestations](https://docs.github.com/en/actions/concepts/security/artifact-attestations) as additional build evidence. For network files bind a canonical, versioned manifest to the sender's enrolled device and delivery scope using maintained signing libraries. Include the exact chunk order, lengths and whole-file digests. A temporary invite authenticates the session only. Never give it a persistent identity badge.

**Repair policy.** Start with a read-only scan. Separate managed program files from mutable user data, configuration, saves and add-ons. Show a diff, required download and available backup. Reacquire only missing or damaged chunks from approved sources when a trusted file-to-chunk map exists. Otherwise fetch the original signed artifact. Reconstruct in staging, verify the complete result, then atomically swap versions with rollback. Never overwrite user files, automatically delete unknown files or silently replace a revoked build. A damaged personal delivery needs a retained authorized source and recipient approval. Restore to a new folder or keep both copies.

**Status language.** Show the last check time and exact scope. Examples include “Publisher verified · bytes match”, “Session only · bytes match”, “Modified since installation”, “Offline · freshness unknown” and “Verification failed · blocked”. A valid signature cannot establish that a program is harmless. Preserve OS protections and optionally invoke local malware scanning according to [file handling guidance](https://cheatsheetseries.owasp.org/cheatsheets/File_Upload_Cheat_Sheet.html). Do not upload private samples to external scanners without explicit authorization.

**Audit and privacy.** Save minimal receipts locally and offer redacted JSON export. Do not log codes, access tokens, absolute paths or unrelated recipient identities. Operators can enable append-only audit storage with independently retained signed checkpoints. A compromised endpoint can falsify its own local reports. Integrity checks cannot recover a file when no trusted copy exists.


## 6. Trust and release identity

Use four independent authorities.

| Authority | May authorize | Cannot authorize by itself |
| --- | --- | --- |
| Crane release maintainers | Core, launcher, module updates | Third-party publisher releases |
| Publisher | Its own package IDs, branch promotion, signed artifacts and install plans | Execution or elevated permissions on a device |
| Sole network admin | Membership, announcements, access and recommendations | A publisher key replacement or a forced installation |
| Local device owner | Subscriptions, sources, install policy, seeding and elevation | A release signed by someone else |

Identify a package by **publisher root fingerprint + package ID**. Display names, GitHub handles and URLs may change. A subscription binds the publisher, package, branch, access scope and local policy. Treat a network's recommendation as a reference. On first use show the trust origin and fingerprint. Pin official roots in signed clients. For new independent publishers import a verified root or explicitly approve its fingerprint through an independent channel. A catalog cannot silently introduce a replacement signer.

Use an established implementation of [The Update Framework](https://theupdateframework.github.io/specification/latest/) for the updater and repositories. Give Crane itself a separate root. Keep root keys offline with a proposed two-of-three threshold, delegate package namespaces to publishers, and isolate short-lived online metadata credentials. Use the [root, targets, snapshot and timestamp roles](https://theupdateframework.io/docs/metadata/) as designed. Persist trusted metadata versions and enforce expiry, delegation, size and rollback checks. Rotate keys using the framework's supported procedure. Freeze new installs on an invalid or expired trust chain. Keep previously installed applications usable offline and show the age of the last successful refresh.

The signed repository covers three different records.

- **Release** contains publisher, ID, version, immutable release digest, dependency lock, supported targets, permission declarations, install plan digest, release notes digest and artifact descriptors. Each descriptor binds its byte length, SHA-256, chunk map digest and platform constraints.
- **Branch** points to an immutable release digest with a monotonically increasing revision. Stable, beta, nightly and custom names are supported. A package branch is a release stream independent of a Git branch. Promote the same tested digest by signing a new branch revision. Reject an unexpected version downgrade even with a newer branch revision. Emergency rollback needs explicit signed authorization and a visible reason.
- **Network catalog** maps an approved publisher and package to visible branches, audience, default suggestion, hosting sources and redistribution policy. It can restrict access further but cannot expand the publisher's rights.

A publisher may yank a release to stop new downloads or revoke a compromised digest. Recheck before activation, quarantine revoked cached artifacts, stop seeding them and notify affected users. Flag an already installed application for remediation. Recovery of a compromised publisher root requires independent re-verification. Never silently trust the mirror as a replacement root.

## 7. Persistent networks without a central server

**Decision.** Every enrolled device stores a local network replica. One owner controls one administrative identity. Ordinary connections, reading the roster, syncing posts, sending files and fetching authorized packages do not pass through the owner. No hosted account, public directory, GitHub repository, elected leader or continuously running machine is required for the network.

**What must wait.** Changing network policy requires the owner's signature. An open public code works from a reachable peer under a valid owner-signed policy. Limited-use and individually approved invitations wait for the issuer. Two isolated groups cannot independently guarantee a global one-use limit. They can carry pending requests until the owner's device processes them. Previously granted device-bound membership can also be imported offline.

### A concrete offline example

Workshop's owner signs roster revision 42 and authorizes the Studio publisher for Atlas beta. Alex caches the roster, the catalog, fresh publisher metadata and the ARM64 artifact. The owner shuts down. Sam returns to the LAN with an enrolled ARM laptop. The two devices authenticate, Sam verifies revision 42 and requests the missing Atlas chunks from Alex. No request goes to the owner, a broker or GitHub. If Alex has only the x64 build, Sam sees **Waiting for an ARM64 source**. A signed announcement cannot manufacture missing bytes.

### Identities and administrative authority

| Credential | Where it lives | What a peer will accept from it |
| --- | --- | --- |
| Network recovery root | Offline, controlled by the owner, distinct from daily keys | Genesis and replacement of the one active admin key in a higher epoch |
| Active admin key | One designated owner device, non-exportable hardware-backed storage where available | Membership, removals, policy, invite decisions, channel posts and network catalog bindings |
| Member device key | Each enrolled device's own secure storage, including the owner's ordinary client | Proof of identity, scoped offers, peer availability and receipts |
| Publisher key | Independently pinned repository and its delegated release keys | Releases within an approved namespace and branch |
| Crane project root | Bootstrap trust store | First-party launcher, Core and module updates only |

**Creation.** Generate distinct network-specific keys. Derive a stable network ID from a versioned genesis document binding the offline root and network nonce. Verify a recovery backup before enabling administration. The root certifies exactly one daily admin public key for epoch 1. Pin the full genesis fingerprint when joining. Verify it against the owner through a second trusted channel, especially before first installation. A copied network name, avatar or invitation from an unknown sender is insufficient. A user may be admin of their own separate network without gaining any rights in Workshop.

**Every endpoint enforces this.** No writable role flag, GUI toggle, invitation, count of votes, host address, relay or seed confers authority. Admin Console is a client of the owner's signing agent. Installing it elsewhere gives a read-only diagnostic until that device can prove the correct authority. Normal member enrollment never issues an admin credential. Privileged changes require an unlocked key and confirmation showing network, action, recipient fingerprint and effect. Provide no generic “sign arbitrary bytes” operation. Keep signing keys out of the launcher, module API, package installers, logs and replicated state.

Use a reviewed signing implementation and a defined signed object format such as [COSE Sign1](https://www.rfc-editor.org/rfc/rfc9052.html). Specify deterministic encoding, supported algorithms and key usage per record type. Bind network ID, epoch, sequence, parent digest, action type, payload digest and relevant validity limits into the signed record. Treat key identifiers as lookup hints only. Enforce schema limits and reject ambiguous encodings. This is a design requirement. The included Node fixture signs test bytes only and is not a wire protocol.

### Synchronization and the only writer of policy

1. **Find peers.** Start from locally saved endpoints, a direct address, a QR invitation with contact hints, or opt-in [local link discovery](https://www.rfc-editor.org/rfc/rfc6762) advertising a rotating opaque service instance. Keep names, credentials and inventories out of discovery broadcasts. Remote peers can exchange signaling out of band or via a reachable member. Use [ICE](https://www.rfc-editor.org/rfc/rfc8445) where available. STUN, TURN and rendezvous helpers are optional. With incompatible NATs and no usable path, show **Waiting for route**.
2. **Authenticate.** Establish encrypted transport, bind fresh device proofs to the session, check the pinned network and device credential, and exchange signed control heads before disclosing a private inventory. Before enrollment, permit only rate-limited public discovery, public join proofs and sealed private join requests. A relay cannot grant membership.
3. **Sync policy first.** Each replica stores the root certificate chain, highest accepted admin epoch, committed control sequence, head digest, signed snapshots and deny records in persistent local state. Only the current admin writes the ordered control log. Exchange head summaries and request missing ranges or an authenticated checkpoint over an existing peer connection. Peers can forward records in any order. Buffer gaps within a limit and verify a contiguous chain before applying it transactionally. Reject stale epochs, invalid actions, duplicate grants and cross-network replays. Duplicated identical events are harmless.
4. **Handle forks.** Two otherwise valid different heads at the same position are evidence of conflicting state. Keep evidence, suspend privileged operations and new private sharing, and ask for owner recovery. Never select by wall clock, peer count or fastest arrival. A fresh device needs a trusted checkpoint from enrollment. Resetting storage does not authorize silent re-enrollment. A partitioned peer cannot know a newer head exists until it reconnects.
5. **Sync content.** Use separate bounded streams for signed Markdown posts, member presence, provider advertisements, sealed recipient offers and receipts. Persist per-stream cursors. Content references the authorizing control revision. Reject unauthorized events even if a trusted peer relays them. Apply post edits and deletions by signed revision. Expire presence and provider records. Replicate payloads only on explicit retention or seeding consent. No member is required to hold every file.
6. **Connect sparsely.** Start with a target of four authenticated neighbors, rotate stale contacts and exchange limited peer hints among authorized members. Open payload sessions on demand with separate connection budgets. Cache recent contacts and show last sync time, reachable neighbors and what is actually available. Membership persists through a full shutdown if a valid replica survives.

### Public join codes

**Anyone with the code can join.** Under Admin → Invitations → Create, choose **Public · unlimited**. The owner authorizes a standing admission rule once. Each applicant enrolls a device under that rule without a round trip to the owner. No member receives the power to sign membership grants for other people.

| Choice | Who can join | When the owner is offline |
| --- | --- | --- |
| Public · unlimited | Anyone presenting a valid public link or code | Any reachable replica with the signed open policy can accept |
| Private · limited uses | Holders of a one-use or fixed-count secret | Queue the decision at the issuer to avoid overspending |
| Approval required | Only devices approved individually, even with an unlimited invitation | Queue for the owner |

**Create.** Show the audience before publishing. The public rule binds the network ID, admin epoch, admission ID, revision, public role, allowed resources and validity window. Sign it with the current admin key. Distribute a copyable link, QR or invite file with the pinned genesis fingerprint, rule reference and optional peer contact hints. No usage counter, bearer secret or admin credential is needed. Treat the link as freely forwardable. A short human-readable alias is a lookup hint within reachable peers or an optional directory. It cannot locate a network globally by itself. Show **Waiting for a peer** when no route exists. Never accept a similarly named network in its place.

**Join.** Preview the network fingerprint, public channels, package catalog, visibility of the member profile and direct connection implications. On Join, create a device key, prove possession in the authenticated session and submit a signed self-enrollment referencing the rule and device ID. Each replica checks the owner's chain, network, rule validity, device proof, deny list and scope. Derive the role locally from the rule. Ignore client-supplied privilege claims. Deduplicate by network, admission ID and device key. Merge independently accepted records when partitions reconnect. If the rule or policy checkpoint is stale, wait for a fresh owner-signed copy. A peer can relay a decision but cannot mint a rule.

**Public membership.** The default grants read access to public announcements, browsing and subscribing to public packages and a place on the public member list. Keep the private roster, private packages, unsolicited sends, posting and administration disabled. Members may opt into direct offers under normal consent rules. Subscribing, installing and seeding remain separate choices. Public releases retain independent publisher verification, even if every available copy comes from a member. Public membership alone cannot authorize a private download. Explicitly public releases may remain accessible outside the network.

**Close or rotate.** Stop new joins by revoking the old admission ID and optionally creating a fresh link. With no global admission ledger, self-enrollments under the revoked rule lose access on synchronization or expiry. To preserve selected members, first issue device-bound grants independent of that rule. Show how many devices this affects before confirmation. Deleting a posted link cannot revoke copies. A disconnected peer can accept the old rule until it learns the revocation or reaches expiry. Device bans are limited because a person can create another key. Rate-limit requests, bound roster sync, allow blocking and switch to approval when person-level exclusion is required. Follow [deny-by-default and per-request authorization](https://cheatsheetseries.owasp.org/cheatsheets/Authorization_Cheat_Sheet.html).

### Limited-use and approval invitations

**Admin → Invitations → Create.** Choose one use, a fixed count or unlimited with approval. Set expiry and confirmation policy. Default to one use, 24 hours and confirmation. Codes can enroll members only. Bind invitation ID, network, maximum uses, scope, expiry and admin epoch to a signed authorization. Keep a high-entropy bearer secret separate from public metadata. Store a protected verifier only on the issuer. Never place the secret in logs, command arguments or relay-visible URLs.

**Member → Join.** Confirm the network fingerprint and proposed device. Send the owner an encrypted request with an idempotency ID, invitation proof and proof of possession of the new key. A peer can queue or forward that envelope without seeing the secret. Until a signed decision arrives, show **Pending owner approval** with Cancel. Pending applicants cannot see member lists or private packages. A manual request can also be carried to the owner by file and the signed response returned by file.

**Owner → Approve.** On the designated issuer device, serialize decisions with one durable transaction. Recheck expiry, epoch, revocation, device identity, existing membership, use limit and request ID. Consume capacity only for a successful enrollment. Persist the exact signed membership event, updated counter, control head and replayable response before releasing it to the network. Retries return the committed decision. Two offline applicants for the last use yield one grant at most when reconciled. A declined or expired request grants nothing. Blindly restoring an old invite database could resurrect spent codes. Recovery changes epoch and invalidates all outstanding codes instead.

**Strictness boundary.** Single-use accounting assumes one honest issuer with durable, non-rolled-back state. Do not clone its key or allow active-active issuer replicas. Require a protected monotonic state anchor where available. Where rollback cannot be excluded, require reissuance after recovery or loss of continuity. No serverless system can guarantee against a malicious owner signing conflicting approvals. Fork detection helps expose conflicts after peers compare histories.

### Revocation, recovery and limits

- **Remove a member.** Publish a signed tombstone covering its enrolled devices. Receiving peers terminate affected private sessions and refuse new grants. Members check eligibility at connection, periodic renewal and publication. A rejoin requires a fresh explicit grant. Never remove tombstones just because a peer went offline.
- **Bound stale access.** The owner issues a signed policy checkpoint with a proposed seven-day maximum offline window for private operations. A local session authorization lasts at most five minutes and never outlives the checkpoint or device credential. Member peers can renew locally only within that window. A forwarded checkpoint retains its original expiry. Treat clock rollback or uncertainty as stale. Offer a shorter window for sensitive networks. After expiry retain local installed apps, cached history and public subscriptions. Pause new private sharing until a fresh checkpoint arrives. No automatic switch to a public mirror.
- **Lost admin device.** Use the offline owner-held root to authorize a new admin key in a higher epoch and bind a reviewed roster snapshot, deny list and previous trusted head. Revoke old invites and sessions. Re-enroll devices whose status cannot be established. Peers that learn the new epoch permanently reject old administrative signatures for new changes. Require explicit owner approval to hand authority to another person. For v1 disable in-place ownership transfer and migrate to a newly pinned network instead.
- **Lost recovery root.** Without an independently trusted recovery path there is no password reset by peers. Preserve existing verified data and create a new network with a new fingerprint. A compromised root requires independent re-pinning. A compromised active admin can act as admin until recovery reaches a client. A disconnected peer can miss revocation until its checkpoint expires. Already downloaded plaintext cannot be recalled. See [OWASP key management guidance](https://cheatsheetseries.owasp.org/cheatsheets/Key_Management_Cheat_Sheet.html).
- **Channel privacy.** Keep admin-only announcement, release and maintenance channels in v1. Replicate their signed content over authenticated encrypted member connections. Escape Markdown and disable raw HTML, scripts, automatic links and remote images. A valid signature identifies an author, it does not make content safe. Members can copy what they read. Do not claim end-to-end group secrecy against other members.

### Server-independent package subscriptions

A **network catalog binding** names the publisher fingerprint, package ID, allowed branches, permitted audience, redistribution rights and optional mirrors. Only the active admin can change this binding. The **publisher** independently signs releases and branch revisions. The **subscriber** chooses the branch and install policy. A single person may fill more than one role with distinct credentials. An admin signing a catalog entry does not satisfy publisher verification.

| What is reachable? | Expected behavior |
| --- | --- |
| Member peers only, valid private policy and fresh repository metadata | Retrieve signed metadata and chunks directly. Complete when the union of authorized peers covers the artifact |
| GitHub only | Public subscriptions work independently. A network-scoped job still requires current policy and an explicitly allowed origin |
| Both | Use the same authenticated artifact digest and combine eligible GitHub and peer chunks |
| No live source, verified local cache | Install from the cache only if all required metadata, permissions and freshness checks still pass |
| Missing chunks or expired evidence | Show exactly what is missing. Keep the verified checkpoint, installed version and subscription. Retry on a verified change |

A publisher may export a portable repository snapshot containing the necessary root transitions, timestamp, snapshot, delegated targets, branch pointers, chunk maps and artifacts. Peers can mirror the exact bytes. Supply a peer or removable-media fetch adapter to the same [TUF verifier](https://theupdateframework.github.io/specification/latest/). Persist trusted versions per publisher and reject rollback, expired metadata and missing delegations. A peer cannot refresh a timestamp by copying it. A long-lived disconnected community needs its publisher to periodically provide fresh signed metadata, even on removable media.

The Packages module supports external repositories without Networks. With Networks installed, peers may advertise authorized signed metadata within that network. The optional Peer distribution module adds package chunk exchange and opt-in seeding. Without it, use a permitted origin or local repository import. Keep unapproved private artifacts off public hosts. Show **Last verified revision** instead of “up to date” when no fresh publisher evidence is reachable.

### Operations and release gates

Use local commands **Network.Create**, **Invite.Issue**, **Join.Submit**, **Join.Decide**, **Policy.Revoke** and **Catalog.Bind**. The wire exchanges **Hello**, **Proof**, **Heads**, **GetRange**, **SignedEvent**, **JoinEnvelope**, **ProviderHint** and **Receipt**. Every receiver enforces scope locally. Forwarding has no authority. Devices rate-limit unknown connections, cap pending join queues and validate sizes before storing data. Treat relays, discovery hints, removable media and GitHub as untrusted inputs.

Test with WAN blocked, DNS unavailable, GitHub absent, broker disabled and the owner offline. Two enrolled peers should reconnect by a local address and fetch a complete approved release. Then isolate both sides, race a one-use invitation, replay old state, simulate a compromised relay, rotate the admin key and expire the policy checkpoint. Require one committed approval, no elevation through a member or publisher signature, no rollback, no silent public fallback and no new private transfer after expiry.

## 8. Getting the right build

Start with one download choice per OS. Offer manual OS and architecture selectors beside any browser recommendation. The running launcher detects the actual machine and requests only compatible targets. Do not send the whole machine profile to a catalog.

| Platform | Detection and delivery |
| --- | --- |
| Windows | A small x86 bootstrap can cover supported Windows x64 and ARM64 systems with x86 support. Query the native machine via [IsWow64Process2](https://learn.microsoft.com/en-us/windows/win32/api/wow64apiset/nf-wow64apiset-iswow64process2). Check OS build, required runtime and CPU features. The x86 bootstrap does not imply an x86 Crane client exists. |
| macOS | Distribute a signed and notarized [universal launcher](https://developer.apple.com/documentation/apple-silicon/building-a-universal-macos-binary). Prefer native slices and detect translation. Validate deployment target, signing identity and bundle ID. |
| Linux | Offer one download page and native x64 and ARM64 launchers. Detect kernel architecture, userspace ABI, libc family and minimum version. Provide a reviewed bootstrap script as an optional convenience. Do not require piping a remote script into a shell. |

Resolve in order. Verify trust and branch, filter OS and minimum version, CPU and ABI, dependencies and capabilities, then rank exact native above universal above explicitly allowed emulation. Refuse ambiguous, unsupported or missing builds with an actionable explanation. Never substitute a different branch, publisher or libc silently. Preserve a manual download option for another machine without enabling local execution.

## 9. GitHub and peer delivery

**One published artifact, several sources.** Build each target once. Create signed release descriptors and chunk maps. Upload artifacts to a draft GitHub Release, verify the uploaded bytes, publish with [immutable releases](https://docs.github.com/en/code-security/supply-chain-security/understanding-your-software-supply-chain/immutable-releases) enabled where available, then publish the new trusted branch metadata last. Distribute TUF metadata through versioned signed peer snapshots, offline bundles or an optional HTTPS repository, with an explicit process for refreshing expiry. Hosting only a ZIP in GitHub Releases does not provide that process.

The GitHub adapter retrieves exact asset IDs, handles streamed responses and redirects per the [release assets API](https://docs.github.com/en/rest/releases/assets), strips authorization on cross-origin redirects, refreshes expiring URLs and respects [conditional requests and rate limits](https://docs.github.com/en/rest/using-the-rest-api/best-practices-for-using-the-rest-api). Use scoped user authorization for private GitHub access. Never share GitHub tokens with peers or embed them in packages. Do not use the latest badge, editable release notes or a checksum from the same unsigned download as an approval signal.

**Transfer flow**

1. Fetch the signed descriptor and verify the chunk map. Start with 4 MiB chunks and a bounded number of concurrent sources. Store jobs and verified chunk indices in SQLite. Keep package storage separate from the manual Received cache.
2. Request scoped provider hints from authenticated neighbors. Use optional rendezvous or LAN discovery when enabled. Never broadcast private inventory. Direct paths may expose IP addresses. Restrict allowed contacts before discovery.
3. Use a separate versioned WebRTC package protocol. Serving peers check device proof, current signed policy, scope, expiry and redistribution consent locally before granting a short-lived session. Serve only known indices from verified storage.
4. Schedule missing chunks from approved peers and HTTPS. Verify each chunk before recording it. Retry bad chunks elsewhere and temporarily exclude bad sources. If a server ignores HTTP ranges, stream and verify the whole artifact. Recheck the final length and digest before staging.
5. After a crash, reload the job, revalidate existing chunks and renew authorization. Resume automatically only under an existing subscription policy. Existing manual transfers keep their consent popup.
6. Seed only if the publisher permits redistribution, local user opts in and the network allows it. Limit upload speed, metered use, cache size and retention. Private caches are scoped per network. Check grants throughout transfers, expire them quickly and stop on revocation.

**Private packages.** Require an authorized private origin or approved peers, with authenticated encrypted transport. Enforce both publisher licensing and network access. A public GitHub mirror would expose plaintext. A restricted GitHub repository does not automatically grant redistribution rights to network members. Disable private peer sharing by default. If an optional storage provider must be blind to package contents, make end-to-end encrypted private artifacts a later, separately reviewed feature with per-release keys and device enrollment. Do not promise this in v1.

## 10. Subscriptions and installation

| User setting | Behavior |
| --- | --- |
| Follow | Notify when the chosen branch changes |
| Download automatically | Fetch and verify updates. Leave them in Library until the user installs |
| Keep updated | Activate eligible updates after explicit opt-in for this publisher, package, branch and permission ceiling |
| Pin or pause | Hold a specific version or stop automatic work. Continue to show security warnings |

Start with automatic download when a user subscribes. Expose branch switching, release notes, storage budget, download schedule, bandwidth, seeding and uninstall in Library. A network may suggest a collection. Show a preview and require approval before subscribing. Leaving a network cancels scoped jobs and seeding. Keep installed apps by default. Public subscriptions can be retained by explicit choice.

Use one shared state machine for third-party applications. First-party feature changes follow the lifecycle protocol in section B.

**Resolve → verify metadata → fetch → verify bytes → plan → approve → stage → activate → health check → commit**

Persist every transition. Resolve version constraints to a signed lock of exact publisher identities and digests. Reject cycles and conflicting pins with a readable explanation. Start with private dependencies per app. Do not let a network override a dependency source by name. On an incompatible branch change, show the migration and require explicit confirmation.

Stage in a new version directory on the same volume. Reject absolute paths, traversal, device names, duplicate paths, unsafe links, excessive expansion and unexpected executables. Preserve OS quarantine and signing checks. Lock per package, verify free space and preconditions again, then atomically change the active version pointer. Keep one known-good version, log receipts and recover interrupted transactions on startup. Never overwrite user data during rollback. Back up data before migrations and block unattended irreversible migrations. Rolling back files cannot undo arbitrary installer side effects.

**Launcher updates.** Keep a small recovery bootstrap separate from versioned launcher slots A and B. Download a Crane-signed compatible launcher into the inactive slot, test it, switch the pointer and require a successful startup acknowledgment. On failure revert to the last known-good slot. Update the bootstrap itself only through a separate signed replacement after exit or the OS package manager. Do not interrupt active transfers. If offline, launch the working copy. If installed by an OS package manager, respect its ownership and delegate updates to it.

## 11. Developer experience

### From network discovery to a personal library

[Try the desktop](Crane-Desktop.html) or jump to [Packages](Crane-Desktop.html#packages), [Atlas](Crane-Desktop.html#atlas) or [Studio](Crane-Desktop.html#studio). The preview uses one fictional network and in-memory state. Switch roles to inspect the owner view. Real clients derive permissions from verified network records. Reset discards edits.

**Networks** opens the last selected network. The left column holds the network picker, announcement channels, Packages and Members. The center shows the selected feed or catalog. A member panel collapses on narrow windows. Show last sync separately from live presence. Keep cached announcements readable while disconnected. Only the owner sees administration for invitations, channel policy and catalog changes. Public join codes grant the configured baseline membership. Every peer checks authority on writes.

**Packages** is a personal library with search, installed apps, subscriptions and pins. A catalog listing is a recommendation. Joining a network leaves downloads, installs and execution opt-in. An announcement links to a publisher identity, package ID, branch and optional release digest. Display the originating network on arrival. Back restores its channel, position and selection.

Use one local package service for both tabs and the CLI. Resolve a listing against verified release metadata, then join it to local receipts, subscriptions and jobs. Merge identical publisher and package identities across networks while keeping source permissions separate. Show similarly named packages from different signers separately. A beta link opened by a stable subscriber shows **Viewing beta** alongside **Installed stable**. Switching the subscription requires confirmation. Leaving removes that source, stops private sync and seeding, and pauses subscriptions without eligible sources. Keep local receipts and user data.

### Author a page once

Start with the portable manifest below. Studio opens the same TOML used by CI. Edit the description, highlights, artwork, links, release notes and profiles alongside a live preview. Save a reviewable diff and preserve untouched settings. The sample editor changes a subset of these fields and exports the complete fixture. Production Studio and CLI share a versioned schema, parser, validator and plan generator.

| Input | Build and runtime contract |
| --- | --- |
| `[page]` | Optional summary, about text, highlights, theme preset, artwork and HTTPS links. Fall back to a plain package card. Use built-in art or size-limited local raster assets bound by digest. Render a restricted Markdown subset with no scripts, raw HTML, forms or automatic remote loads. |
| `[release]` and `[[artifact]]` | Each signed release binds the page, asset hashes, branch metadata, platform descriptors and launch plan. GitHub and peers serve identical verified content. A network may add a separately labelled recommendation. |
| `[launch]` and `[[launch.profile]]` | Opt in to application launching. A profile has a unique ID, label and fixed argument array. Resolve the selected artifact entry first, then the install default. Packages without launch metadata offer **Open folder**. |

Add `crane-pkg preview atlas.toml --target windows-arm64` between validation and build. Preview each supported target with empty, installed, update and offline states. Report invalid fields by file, line and key. Reject unknown schema versions, missing default profiles, ambiguous targets, unsafe paths and missing executable entries before signing. Publisher keys stay outside Studio drafts. CI builds once and publishes the reviewed bytes.

### Launch from the package page

Crane renders the publisher identity, branch, installed and available versions, verification state, permissions and action bar outside author content. **Subscribe** follows a branch for downloads. **Install** reviews a plan. **Pin** puts the page in the sidebar. **Launch** runs the installed app. A download finishing never starts a process.

1. At install, record the signed release digest, selected target, managed root, executable identity, approved profiles and permissions in the local receipt. Resolve Windows executables, macOS bundle entries and Linux executables per target. Validate the resolved path stays inside the managed installation.
2. The page, pinned shortcut and proposed `crane package launch studio.atlas --profile safe` use that receipt. Recheck known revocations, file integrity and path containment. Block mismatches and offer repair. Pass arguments directly through a platform process API without a shell. Page links and network posts cannot supply arguments.
3. When offline, show the last verification time and use the last approved installation if policy allows. A new page cannot change an installed command. Review changes to entry points, arguments or privileges during update. Keep the previous receipt and files for rollback. The Crane bootstrap launcher continues to manage Crane itself separately.

### Installation options


| Level | Author provides | Crane allows |
| --- | --- | --- |
| Portable | Basic TOML, archive, entry point and platform targets | Verified extraction, shortcuts, per-user update and uninstall |
| Declarative | Optional components, allowed directories, prompts, dependencies and settings | A previewable plan with managed receipts and rollback |
| Custom wizard | Signed UI schema with pages, validation, localization and conditional choices | Native UI that emits the same declarative plan. No unrestricted scripting |
| Native installer | A separately signed installer, identity requirements, arguments, exit codes, version detection and uninstall contract | Explicit launch after reviewing publisher and permissions. OS handles elevation. Never silently run a downloaded custom installer |

For advanced logic, consider a sandboxed WebAssembly planner with no ambient filesystem, network or process access and hard resource limits. The planner returns data for the existing policy checker. A fully native installer has the authority of its process. Mark it **External installer** and state which rollback guarantees are unavailable. Never pass secrets to it through command-line arguments.

The companion **atlas.toml** is proposed authoring input. The publisher tool computes hashes, sizes, file inventories, target descriptors and permissions. Private signing keys stay outside the file. Suggested CLI, not implemented commands.

~~~text
crane-pkg init
crane-pkg validate atlas.toml
crane-pkg build atlas.toml
crane-pkg publish studio.atlas 2.4.0 --branch beta --to github
crane-pkg promote studio.atlas 2.4.0 --from beta --to stable
crane-pkg seed studio.atlas@2.4.0 --network workshop
~~~

## 12. Implementation map

The current desktop has a single peer worker, temporary codes, a WebRTC data channel and consent-based transfer recovery. The GitHub workflow uploads CI artifacts. No persistent network replica, publisher registry, package installer or self-updating launcher exists yet.

| Boundary | Proposed implementation |
| --- | --- |
| Desktop | Keep the existing transfer screens. Share the versioned command contract with the CLI. Add optional Library, Networks, Downloads and Modules views. Use a separate background queue so packages cannot starve manual transfers. |
| Core transport | Extract reusable WebRTC connection and scheduling interfaces from net.cpp. Keep transfer.cpp and resume.hpp for manual deliveries. Add protocol capability negotiation and separate package sessions. |
| Network replica | Peer-owned storage for signed heads, policy history, member devices, provider hints and event cursors. The owner alone keeps the invite ledger. CraneBroker remains an optional signaling helper. |
| Device database | SQLite tables for trusted roots, subscriptions, installed versions, transactions, jobs, chunk references, source health, credentials by handle and per-network event cursors. No raw device secrets in SQLite. |
| Publishing | Extend desktop.yml with a separate release workflow gated on all supported builds and tests. Collect digests, attest build provenance, approve signing independently, stage assets and publish the branch revision last. No release credentials on pull requests. |

See section 7 for peer messages, the single admin signing boundary, offline expiry and server-independent package delivery. No REST endpoint is required to create a network or join one.

## 13. Build order and release gates

1. **Make Crane its own first package.** Extract the shared job engine, ship GUI and headless CLI controls together and define verification receipts. Publish one signed Windows x64 archive on a test channel. Build a resolver, GitHub adapter, per-user portable installer and A/B launcher. Add native OS targets only after native testing. Gate on a clean machine, offline startup, rollback, interrupted update, malicious metadata, wrong CPU and expired keys.
2. **Open Packages to developers.** Pair Crane Studio with the publishing CLI. Add TOML validation, branch promotion, subscription policies, dependency locks, storage quotas and uninstall receipts. Gate on changed permissions, conflicting dependencies, malicious archives and downgrade attempts.
3. **Add Networks.** Implement signed replicas, replicated public admission and issuer-only limited invite redemption, channels and bounded parallel transfers. Race 100 requests for a single redemption. Validate owner-offline sync, removal, stale checkpoints and cross-network isolation.
4. **Add peer distribution.** Seed public content first. Test mixed GitHub and peer delivery, bad chunks, source disappearance, crash recovery, seeding consent, grant expiry and zero-source waiting. Enable restricted sharing only after access-control review.
5. **Add advanced installers.** Ship custom wizard schemas before native integration. Test process crashes, user denial, failed migrations, privilege changes and recovery. Keep the external installer boundary explicit.

### Additional release gates

- **Interface parity.** Start a job from each interface and control it from the other. Race two device claims and two approval clicks. Verify a single committed delivery and one receipt. Test headless refusal, redacted logs, JSON result codes and recovery after a lost event.
- **Concurrent transfers.** Switch sources mid-job, disable direct routes, exhaust all allowed sources and verify no privacy setting is relaxed. Test a 100-member network with 20 recipients, slow peers, a disconnected sender, mixed approvals, a device ban, relay failure and an exhausted disk. Check bounded connections, queue fairness, no cross-network discovery and no payload to declined recipients.
- **Integrity.** Inject a corrupt chunk, replace a manifest, replay stale metadata, alter an installed binary and modify a user save. Require detection, correct reporting, repair from trusted bytes and preservation of the save. Lose power during activation and recover the known-good version.

The first end-to-end milestone is a subscriber receiving a signed beta update for Crane, surviving an interrupted download and rolling back after a failed launch, on a machine with no Networks module installed.
