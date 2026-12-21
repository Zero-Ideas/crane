## 14. Decisions and compatibility

**Proposed v1 contract · design only.** Sections 14–19 settle the choices left open in the earlier walkthroughs. Where an example differs, use these rules. Limits are initial product defaults to measure in pilots. A local policy may reduce resource budgets. Increasing a protocol maximum requires negotiation. The demos exercise subsets with fictional identities and sample data.

**Minimum useful product.** Portable Core keeps manual transfers, resume, integrity and cache. Settings → Features can acquire the launcher. The launcher owns only Crane updates. A user can add Packages without Networks, join Networks without Packages, or combine both with Studio, Admin and peer delivery. Background operation is an optional Core host with no network privileges of its own. Users can be consumers, publishers, seeders and owners concurrently. Role checks happen independently for each operation.

### One request, several interfaces

All commands use the profile engine. Desktop, CLI, tray and headless clients subscribe to the same jobs. A client requests a change, reviews a typed plan, approves the exact digest and observes the resulting operation. Reads never change subscriptions or start jobs. Destructive operations require an explicit decision. Default noninteractive result for missing consent is APPROVAL_REQUIRED with a review ID.

| Service | Commands | Durable key and owner |
| --- | --- | --- |
| Network | InspectInvite, Join, Sync, ListMembers, Post, Issue, Revoke, Leave | Network ID and epoch plus event sequence. The replica stores verified events. Only the issuer spends codes. |
| Library | Resolve, Subscribe, Pin, Plan, Apply, Repair, Move, Remove | Profile, publisher root, package ID, installation slot. Packages owns receipts. |
| Runtime | Launch, Focus, RequestStop, ListInstances | Receipt digest and process instance. The profile engine owns running leases. |
| Delivery | Offer, Accept, Decline, Resume, Pause, Cancel, Watch | Delivery ID plus recipient and immutable inventory digest. The sender tracks each decision. |
| Studio | Validate, Preview, Build, Test, Publish, Promote, Withdraw | Project and release digest plus expected branch revision. Publishing requires a separate signing approval. |

Each mutating request carries request ID, profile, method, base revision, idempotency key and parameters. Persist the normalized input digest and result with the write. A duplicate gets the existing result. A different payload using the same key fails with KEY_REUSED. Keep spend, signing and installation receipts until explicit archival. For ordinary jobs retain responses for 30 days, reject older retries and ask the client to reconcile. Events include operation ID, sequence, state, reason, progress and available actions. Reconnect from the last sequence or replace with a snapshot on CURSOR_EXPIRED. Recheck grants when reading results.

### Adding capabilities without breaking old clients

1. **Negotiate per interface.** Exchange supported major versions, maximum minor per major, capabilities and limits before any new operation. Select highest common major and lower minor, intersect capabilities and bind the result to the authenticated session. With no common major, disable only that interface. Never retry private traffic through the legacy transfer protocol.
2. **Version separately.** Core IPC, module API, peer streams, repository formats, manifest, receipt and database each have their own version. Minor revisions add optional fields with safe defaults. New required behavior, changed meanings or removal require a new major. Unknown optional display data can be skipped. Unknown commands, permissions, trust rules and required capabilities fail closed. Preserve original signed bytes when forwarding.
3. **Register modules.** A first-party descriptor adds a stable reverse-domain ID, supported Core API range, dependencies, conflicts, provided and consumed capabilities, entry point, declared grants, routes, commands, data version and health probe to the signed target. Install and test in isolation before exposure. Reject route collisions and dependency cycles. Remove the UI and stop accepting calls before draining leases. A module crash disables its routes after three failed starts in ten minutes. Keep repair available in the launcher.
4. **Constrain providers.** A source adapter offers Probe, ListCandidates, ReadRange and Cancel. It receives a scoped object ID, grant handle, range, deadline and byte cap. Core validates redirects, target policy and returned bytes. Importers emit proposed inventories. Storage providers expose reserve, write, verify, commit and release. No adapter decides trust, publishes, launches or changes permissions. V1 loads first-party providers only. Third-party executable providers require a separately reviewed isolated host, enforceable per-platform restrictions and user grants before enabling them.
5. **Evolve safely.** Maintain a registry of IDs, owners, versions, schema links, permissions, examples and retirement dates. Reserve removed names permanently. Test current and previous major where supported and explicitly report unsupported versions. Announce routine retirement two stable releases ahead. Security blocks take effect immediately on receipt. Migrate a shadow database, verify counts and references, journal the cutover and retain the old generation until health acknowledgment. Never restore older trust counters or spent invite state on binary rollback. Block rollback if the older reader would discard newer writes.

**Example extension.** To add object storage, register a provider with the existing range interface and a new source capability. Publish a manifest revision that supports the source. An old client can still use a separately compatible GitHub release descriptor. If the new provider is the only permitted route, show the required feature and leave the old installation usable. Never reinterpret an unfamiliar source as a URL.

## 15. Network formation and operations

### First contact and reconnection

An invitation file carries a format major, pinned genesis fingerprint, rule ID, expected epoch, signed checkpoint reference, expiry and up to eight contact hints. A QR link encodes the same public information or points to a digest-bound file. Keep limited-use secrets in the protected import flow described in section 7. A bare alias is local to a known directory. Preview the fingerprint before disclosing a member profile. A matching display name conveys no authority.

1. Try saved successful contacts and invitation hints, two in parallel with five-second connection budgets. Offer opt-in LAN discovery on trusted interfaces. Reject loopback, local network and link-local destinations from untrusted internet hints unless the user explicitly selects that local route. Recheck resolved addresses on each attempt.
2. Use configured signaling endpoints or manual offer/answer exchange to exchange WebRTC candidates. Use [ICE connectivity checks](https://www.rfc-editor.org/rfc/rfc8445.html) within the selected direct and relay policies. Relay-only suppresses direct candidates. Explain address exposure before enabling direct routes. No automatic fallback to a disallowed path.
3. Verify identity and policy before trusting referrals. Exchange at most eight recently reachable, shareable contacts per request. Refresh advertisements every ten minutes with a 30-minute lifetime. Retain up to 64 successful contacts per network for 30 days. A volunteer headless node may publish a stable contact and forward signed records. It gains no admin rights. Multiple independent nodes may serve the same network.
4. With no path, show **Waiting for a peer**, last success, next retry, Import updated invite, Add address and Retry. Back off from five seconds to five minutes with jitter. Reset on connectivity change. If every contact moved, obtain a new hint from a member or optional directory. An unreachable network cannot bootstrap itself from a short code.

### People, devices and recovery

A local profile owns separate identities per network. The default member is one enrolled device. To link a second device, scan a short-lived pairing request, compare the confirmation on both devices and have the existing member authorize the new public key as a proposed sibling. Require owner approval for private membership and a signed grouping record before merging identities. Until approved, public devices appear separately. Never copy a device private key, admin credential or private subscription in pairing. Show name, fingerprint suffix, enrolled devices and last seen with visibility restricted by membership scope. Duplicate names get distinct suffixes.

Lost device → revoke its grants from the active owner device, recovering owner authority first if necessary. A member without a surviving device requests fresh enrollment and owner-assisted relinking. The owner transfers administration by using the offline root to certify one replacement key in a higher epoch, revoking old codes and reissuing checkpoints. If that root is lost, the current admin may continue within its existing authority. With no remaining authority, export permitted content and create a new network with a new fingerprint. Members explicitly choose whether to migrate.

### Replication, moderation and administration

| Area | Initial behavior | Failure or limit |
| --- | --- | --- |
| Overlay | Target four authenticated neighbors, maximum eight ongoing control sessions and two provisional handshakes per network. Prefer diverse reachable contacts. | Rotate one stale neighbor at a time. Reject excess requests with retry guidance. No full mesh. |
| Sync | Compare epoch, sequence and digest, then request up to 128 events or 512 KiB per page. Limit pending gaps to 256 records per stream. | On overflow request a signed checkpoint and missing tail. Hold conflicting histories for recovery. Never trim security tombstones to meet a quota. |
| Channels | Admin posts signed Markdown up to 32 KiB. Keep 500 recent posts per channel locally, fetch earlier pages on demand. | Edits and deletions carry the previous digest. Show unavailable history if no archive remains. Deletion cannot recall copies. |
| Presence | Advertise every 30 seconds, mark unknown after 90 seconds. Roster pages contain 100 visible members. | Display observed counts and sync time. Hide private membership and precise endpoints from public views. |
| Admission | Per replica allow five attempts per minute per endpoint and 30 total per minute. Limit pending approvals to 100. | Apply cooldown, ignore duplicates, permit local blocking. Under abuse the owner can pause open admission or switch to approval. A fresh identity can evade a device ban. |
| Storage | Reserve 256 MiB per replica for control and channel data by default. Keep payload storage separate. | Evict old content first. If policy cannot be retained, suspend new admissions and private service. Offer more space or verified resync. |

**Admin navigation.** Overview shows reachability, policy expiry and last backup. Channels previews the rendered post and audience. Members groups linked devices and previews affected grants before removal. Invitations tracks rules and issuer decisions. Packages manages allowed roots, branches and audience. Hosting shows last known providers and missing targets. Security tests recovery and rotates credentials. Audit shows actor fingerprint, action, affected ID, old and new revision, result and local observation time. Redact secrets. Only signed changes become authoritative. An unconfirmed action stays a private draft.

**Owner absence.** Public admission requires a live rule and fresh checkpoint. Default checkpoint validity is seven days, refreshed daily by the owner when available. Private sessions renew within five minutes or sooner on credential expiry. Suspend new protected access on unreliable time or detected clock rollback until freshness can be established. Previously downloaded files cannot be withdrawn remotely. Public publisher updates may continue independently if their own trust and source policies permit.

## 16. Publisher and installation contract

### Author input and release identity

[Package schema](package.schema.json) validates the TOML data model using [JSON Schema 2020-12](https://json-schema.org/draft/2020-12). [Atlas](atlas.toml) is the portable example. Parse UTF-8 TOML up to 256 KiB, depth 16, with duplicate keys rejected. Restrict extension payloads to JSON values with safe integers and no floats. Validate structure, then semantics, then actual artifact contents. The accompanying checker demonstrates the first two stages for selected cases. Production must also verify trust, archives, permissions and platform compatibility.

**Trust onboarding.** Init creates a local publisher alias. A project trust file maps aliases to pinned repository roots and delegated namespaces. Obtain the initial root through the project's verified distribution channel or compare its fingerprint independently. Unknown roots show **Unverified publisher** with provenance, requested scopes and a manual trust action. Headless mode requires a preconfigured pin. No score, recommendation count, badge, host name or admin status substitutes for the pin. Trust applies only to the approved namespace. Maintain the original root fingerprint as the stable identity through verified [TUF root updates](https://theupdateframework.github.io/specification/latest/). An unverifiable replacement creates a separate identity requiring explicit migration. Freeze affected publishing or activation on conflicting metadata or expired trust.

**Release construction.** Resolve publisher aliases to fingerprints before signing. Use [SemVer precedence](https://semver.org/spec/v2.0.0.html) without build metadata for v1 package versions. Reserve each publisher, ID and version for one immutable digest. Include page and launch metadata, dependency locks per target and component selection, permissions, inventories and artifact digests. The author's release.branch selects the initial publication destination. Exclude that mutable pointer from the immutable release. A branch record carries its own revision, release digest and prior pointer digest. Promotion changes only the pointer. A deliberate downgrade needs a newer signed pointer and local approval. Equal revision with different bytes freezes the branch.

### Installation recipes

| Kind | Required input and actions | Repair and removal |
| --- | --- | --- |
| Archive | One base artifact per target. Extract under a user-selected managed directory. No launch or shortcuts. | Compare receipt, restore missing managed files, retain edits unless explicitly replaced. |
| Portable | One resolved executable or bundle per target. Per-user version directory and optional approved shortcuts. | Stage a clean copy, switch active receipt, restore owned shortcuts. |
| Declarative | Portable rules plus selected component archives and dependencies. Required components always selected. Optional defaults appear in review. | Recompute selection and inventory. Remove obsolete owned files after successful activation. |
| Content | Nonlaunchable assets in a library folder. No hooks, association changes or executable permissions. | Restore immutable assets. Preserve changed work separately. |
| Add-on | Exact publisher-bound host dependency matching install.host. Require an installed compatible host and explicit host-supported managed content directory. | Block incompatible host upgrades until user disables or updates the add-on. Remove only owned entries. |
| Collection | Dependencies only. Preview each child and permissions. Prestage all children and commit receipt references together. | Retain explicitly installed or still referenced children. Review orphan removal. |
| Custom wizard | Reserved capability for a later major or negotiated required extension. Native forms may select approved components, locale, destination and boolean options. No code or extra actions. | Compile to the same validated declarative plan, then use normal recovery. |
| External installer | Reserved, disabled in v1. Later require platform signature policy, exact installer digest, fixed arguments, detection rule, allowed exit codes, reboot behavior and uninstall contract. | Explicit interactive consent per run, OS elevation only. Recheck detection after interruption. Uncertain outcomes require manual inspection. No automatic rollback promise. |

**Semantic rules.** A target key is OS, architecture, libc and component. Allow universal only on macOS. Linux requires libc family and minimum. Every selected component must cover the selected base target. Component IDs, dependency IDs and profile IDs are unique in their respective lists. Required components must be selected. An entry must be a regular inventory item or validated macOS application bundle. An application launch requires an existing default profile. Only launchable packages may request shortcuts. Reject unknown component references, conflicting file ownership, paths that escape a root, filesystem aliases, unsafe links and reserved platform names. Stage with a verified output-size budget and a limit of 100,000 entries per artifact. Reject undeclared output. Map preserve entries into a separate writable data root. Never mark executable paths as mutable data.

**Permission model.** Core offers typed operations for managed extraction, data initialization, declared dependency attachment and user-approved shortcuts. No scripts, registry edits, autostart, services, driver changes, global PATH writes or system installers in managed v1. Display the proposed changes before approval. Installed native applications run with the user's OS rights. The installation plan does not sandbox the running application. Unknown permission stops the plan. Changing privileges, launch targets, arguments, dependency publishers or mutable paths requires review.

### Deterministic resolution

1. At build time snapshot eligible signed releases by publisher, ID, target and branch. Include only selected components. Each dependency interval includes minimum and excludes before. Prereleases require a prerelease minimum. Reject empty intervals. Exclude withdrawn, revoked, incompatible and untrusted candidates.
2. Group constraints by publisher and ID within an application. Require the same branch for each group. Visit groups in fingerprint and ID order. Try highest compatible version first, intersect transitive constraints and backtrack on conflict. Reject cycles. Stop at depth 32, 256 nodes or 10,000 candidate attempts with RESOLUTION_LIMIT. Report the two conflicting paths and their constraints. Never silently relax a pin.
3. Sign the resulting exact graph and artifact digests. Clients recheck eligibility and use only that lock. Missing bytes yield WAITING_FOR_SOURCE. Missing or revoked dependency requires a new publisher lock. A dependency already installed by another manager does not satisfy the lock. Keep mutable state private per application. Share immutable bytes only inside one authorized cache scope. Global shared runtimes are outside v1.
4. The default slot is main per publisher and package. One branch tracks each slot. Users may create another named slot after reviewing separate data, disk cost and shortcuts. Never share writable saves between slots automatically. Removing an app releases its exact references. Block removal of a required child and list its dependents.

### Studio and CI

In Studio, Project → Targets → Components → Installer → Page → Launch → Test → Releases maps to init, validate, build, preview, test, publish and promote. Project files stay in version control. Generate the editor and SDK types from the schema. Preserve comments and unknown optional extensions when saving. A project with unsupported required features opens read-only. Report diagnostics by stable code, field path, line, target, human message and suggested fix. CLI JSON and GUI use the same results.

Run tests against disposable profiles with fixture roots, disabled public upload and no real credentials. Simulate missing files, incompatible CPU, denied permission, full disk, interruption after each journal step, branch switch, migration failure, rollback and uninstall. Simulated targets exercise planning only. Require native install and launch tests before marking a target supported. CI publishes reviewed immutable bytes, verifies each enabled source, then updates the branch with an expected revision. A competing promotion yields REVISION_CHANGED and a fresh comparison. Staged orphan uploads never advance subscribers.

**Manifest extensions.** Reserve extensions under reverse-domain keys. Each value has a major, required flag and data. Unknown optional values round-trip without execution or effects. Optional extensions may only add presentation hints. Anything affecting trust, target selection, installation, dependencies or runtime must be required and explicitly supported. Reject unsupported required extensions before fetching payloads. Register validators against exact ID and major. Never auto-install code to interpret a manifest.

## 17. Delivery, storage and background jobs

**Policy intersection.** Per artifact intersect publisher redistribution rights, network audience, user source settings, current grants and device restrictions. Recompute before discovery, reservation, resume, serving and activation. GitHub and peers may jointly fill one job if the descriptor and scope match. A private source never inherits a public fallback. No eligible route means POLICY_BLOCKED. Eligible but unreachable means WAITING_FOR_SOURCE. Missing permission means REVIEW_REQUIRED.

**Scheduler.** Enforce a device-wide ceiling of four active peer payload sessions, separate from idle control connections. Up to three providers per artifact. Reserve one payload slot for interactive work when queued. Use weighted round-robin across manual transfers, foreground installs and background updates with weights 4, 2 and 1. Rotate recipients within a class. Use 4 MiB verified chunks, smaller final chunk, 15-second stalled reservations and retry delays of 2, 5, 15, 60 and 300 seconds with jitter. Respect longer provider retry hints. After five failures park that provider until a connectivity change, new advertisement or manual retry. Keep successful chunks. Never reassign a live reservation without cancelling it. Retain package jobs separately from one-to-many recipient decisions.

**Manual resume.** Reconnect to the same authenticated devices, compare delivery and inventory digests and offer **Resume previous transfer?** with verified progress, remaining size and destination. Accept resumes only missing verified ranges. Deny stops the attempt and offers separate partial-data cleanup. Changed inventory or recipient requires a new offer. A package subscription may resume approved bytes automatically. Neither flow implies permission to execute.

### Storage accounting and maintenance

| Operation | Rule |
| --- | --- |
| Layout | Keep received deliveries in distinct user folders. Keep jobs, immutable objects, installation slots, user data, receipts and rollback snapshots separate. Index by profile, authorization scope and digest. Never deduplicate private objects across networks. |
| Space | Start with a 5 GiB evictable cache per profile, configurable per volume. Reserve missing bytes plus expanded staging, data backup and 10% staging overhead before download. Require 512 MiB spare after reservation. Existing retained copies already count against free space. Oversize jobs require explicit budget review. |
| Collection | Evict least recently used unreferenced objects first. Protect active jobs, leases, installed references, explicit seed pins and the last known-good generation. Recheck references under lock before deletion. Offer tracked partial cleanup after seven idle days. Never purge received files or user data automatically. |
| Move | Wait for process exit, reserve destination space, copy into staging, rehash, atomically change the local receipt and shortcuts via a recovery journal, then delete only verified owned originals. A missing drive yields DRIVE_OFFLINE. Never silently reinstall elsewhere. |
| Import | Match the complete inventory to a trusted release. Show extra and modified paths. Copy verified items into staging and fetch missing bytes with approval. Leave the original directory untouched. Unmatched apps can be local shortcuts with no verification badge or automatic updates. |
| Seed | Off by default. Explicitly select scope, cap and retention. Initial cap 2 MiB/s aggregate. Stop on metered networks, battery saver, scope loss or consent withdrawal. Show missing chunks and observed providers per target. Zero observed copies means availability unknown. |

**Background lifecycle.** Portable mode exits on close after offering to pause active work. With the optional host, Close can keep approved jobs in the tray. Quit checkpoints jobs and stops listeners. Launch at login, update checks, downloads, seeding, network presence and incoming offers have independent switches. Login startup and background hosting default off. A subscription defaults to downloading while Crane runs. Check at startup and every six hours with jitter. Sleep flushes progress. Wake revalidates time, grants, reservations and connectivity before resuming. No unattended first trust, installation outside policy or acceptance of a manual transfer.

**Headless operation.** Run the same profile engine under a dedicated unprivileged OS user with local authenticated CLI access. A service manager may start it. Provision pinned roots, network enrollment, storage and bandwidth policy locally. If credentials are unavailable, remain locked. A volunteer NAS may cache signed network history and seed selected artifacts without owner credentials. No remote management listener by default. A second process attaches to the existing engine or fails with PROFILE_BUSY.

## 18. Desktop and launcher behavior

### Navigation and presentation

The top bar keeps Transfers, Networks, Packages and Studio in a stable order when installed. Settings → Features remains available from Core. Downloads and Integrity are shared activity views filtered to installed capabilities. Hide unavailable tabs. A deep link to a missing feature offers the reviewed feature plan and retains the intended destination after installation. Deep links can open reviews only. Never join, subscribe, install or launch on navigation.

Networks remembers the network, channel, selected post and scroll position. On narrow windows replace the network rail with a picker and the member panel with a drawer. Keep the selected channel, offline state and last sync visible. Show membership, source and scope on offers. Packages provides All, Installed, Subscriptions, Pinned and Updates, with search by title, publisher or ID and filters for network, branch, slot and status. Show the reason for an empty result and one relevant recovery action.

**Three independent records.** The selected listing identifies the page being viewed. A subscription chooses the branch and automatic policy. The installed receipt identifies exactly what Launch runs. Show all differing versions. For example, opening Workshop's Atlas beta page while stable is installed shows **Viewing beta**, **Following stable** and **Launch stable**. Offer Switch branch or Install separately. Pin stores identity and slot locally. Leaving a network removes its catalog and permissions, pauses affected jobs and keeps installed receipts. Never silently switch a private subscription to a public source.

### Page builder

Crane owns the identity bar, verification details, installed state, primary action, permissions and navigation. Render a bounded preset banner followed by Overview, Updates, Media, Add-ons and Settings. Hide empty tabs. Overview shows summary, highlights, about and ordered blocks. Updates uses verified release history. Media groups approved images. Add-ons lists eligible host-bound packages. Settings contains local launch profile, branch, storage, shortcuts, repair and removal. A missing page falls back to title, publisher, version and actions.

Version 1 supports up to 12 ordered blocks. Markdown and requirements blocks carry text. Image blocks contain a project-relative asset path and use the title as alt text. Accept PNG or JPEG up to 2 MiB each, 12 MiB total and 4096 pixels per side with bounded decoding. Verify each digest before display. Missing art produces a placeholder. No arbitrary fonts, CSS, embedded browser, tracking pixels, script, remote image loads or interactive author controls. Open user-selected HTTPS documentation and support links externally after showing the destination host. Cache page assets under the release scope. Offline pages show their version and last verification time.

Studio previews drafts in a separate context with simulated actions. Changes become authoritative through a new signed release. Never mutate an installed profile from draft metadata. Support keyboard traversal, visible focus, screen-reader action names, 200% text zoom, reduced motion and high contrast. A theme preset cannot override system accessibility choices. Restore focus to the invoking control after a dialog closes.

### Process and update coordination

1. **Start.** Resolve shortcuts through a stable Crane route carrying publisher, package, slot and profile IDs. Acquire a shared lease on the active receipt, validate integrity and known revocations, and resolve the platform entry. Use a fixed working directory under the version root and a sanitized environment without Crane credentials. Pass reviewed arguments through platform process APIs using [OWASP command and argument handling guidance](https://cheatsheetseries.owasp.org/cheatsheets/OS_Command_Injection_Defense_Cheat_Sheet.html). V1 allows profile selection. Free-form overrides require a future explicit local capability.
2. **Track.** Default to one managed instance per slot. A second launch requests focus or shows the running instance. Record OS process identity and creation time, receipt digest and lease. Use OS process groups or job tracking where supported. Keep the lease for observed children. If a launcher detaches or tracking is uncertain, show **Status unknown**, check file use and defer replacement until safe. Never stop a process based on PID alone. Closing Crane leaves the app running. On restart reconcile leases before cleanup.
3. **Stop.** Request normal exit. After 15 seconds offer Wait or a separate force-stop confirmation describing possible data loss. Never force-stop for updates. Local usage time is opt-in, counts confirmed running intervals once per slot, excludes sleep and unknown intervals, and can be erased.
4. **Update.** Download and stage beside a running app. Show **Update pending exit**. Obtain an exclusive slot lease, recheck approvals and eligibility, back up mutable data if affected and switch the active receipt. A managed health check validates files, dependencies and entry resolution without starting the program. First explicit launch records startup errors. Offer rollback after launch failure. Never infer failure from a normal short-lived process. The first-party launcher uses its separate startup acknowledgment.
5. **Remove.** Preview owned files, shortcuts, dependencies, retained data and subscription status. Default to stop subscription and preserve data. Confirm data erasure separately. Unknown or modified files remain with an itemized report. A revoked digest blocks managed launch and seeding even if the app is pinned. Explain remediation. Crane cannot stop a user executing files independently.

**Notifications.** Keep a local activity inbox for 30 days. Group update notices by slot and release, announcements by channel and progress by job. Default OS alerts only for incoming consent, security blocks and failed actions requiring attention. Let users opt into completion and announcement alerts per network. Quiet hours suppress banners and preserve inbox items. Hide sender, filenames and network names on the lock screen. One action consumes a pending decision across interfaces. Expired notifications open current state.

## 19. Interaction tests and release gates

Treat the following as acceptance criteria for real implementations. The included models exercise selected rules only. A passing model cannot establish platform safety or actual network interoperability.

| Concurrent events | Required result | Evidence to retain |
| --- | --- | --- |
| Public rule closes while disconnected | Stop admission when the checkpoint expires or revocation arrives. Re-evaluate memberships on sync. | Rule and head revisions, never codes |
| Owner restores old issuer state | Lock issuance until a new epoch. Reject old tickets. | Recovery epoch and invalidation count |
| Member loses access during a private download | Stop reservations, discard late bytes, clear grants, quarantine scoped cache pending cleanup. Keep unrelated jobs running. | Job reason, grant ID and scope |
| Network removed while public app runs | Drop that network's routes. Keep running instance and receipt. Continue only independently authorized public jobs. | Changed source set and leases |
| Source fails after partial delivery | Retain verified indices, expire missing reservation and select another approved source. | Verified byte count and retry cause |
| Subscription changes during install review | Invalidate old plan, show diff and request new approval. Keep previous active receipt. | Old and new revisions |
| Metadata expires between staging and activation | Hold staging and refresh metadata. Revocation wins over an approved plan. | Trust revision and decision |
| User launches as the updater commits | Serialize lease acquisition. Start exactly one complete eligible generation or show waiting. | Running receipt and committed generation |
| Module removed during transfer | Drain, wait or explicitly cancel affected work. Preserve resumable checkpoints. | Capability leases and job IDs |
| Drive disappears during move | Keep source authoritative until destination verification and durable commit. Reconcile interrupted cleanup on reconnect. | Journal phase and both volume IDs |
| GUI and CLI approve the same request | One decision wins by revision. Return existing result on identical retry. | Single receipt and operation ID |
| Unknown required extension reaches old client | Refuse before payload transfer and display upgrade requirement. Keep working version. | Capability ID and supported versions |
| Package page unavailable or malformed | Render safe fallback for missing optional assets. Reject invalid signed metadata. Never modify installed launch state. | Page digest and validation code |
| Bad update plus incompatible database | Recover matched binaries and data or enter read-only repair. Never rewind trust or invite counters. | Schema versions and recovery phase |

**Order of enforcement.** Apply known revocation and denied consent first, then trust and freshness, supported capabilities, expected revisions, active leases and finally resource budgets. Recheck under the committing writer lock. Persist one decision, expose the first actionable reason and preserve other blockers in details. Network loss alone never grants additional rights.

**Qualification before shipping.** Test each supported target on native hardware or an equivalent native runner. Exercise clean install, upgrade from the prior supported generation, crash after each durable write, clock skew, full disk, unreachable relay, concurrent clients, malformed input, accessibility and recovery from backups. Require independent review of key custody, remote parsing, isolation and installation boundaries before enabling private distribution or new executable capabilities. Publish supported limits, remaining risks and migration instructions per release.

### Reproduce the package checks

From the extracted kit, use Python 3.11 or later with jsonschema 4.25.1. Run `python check-package.py atlas.toml` and `python check-package.py --test`. These checks read local configuration only. The [decision record](decisions.md), [schema](package.schema.json) and [checker](check-package.py) are included in the kit. The offline HTML guide contains the complete design text.

