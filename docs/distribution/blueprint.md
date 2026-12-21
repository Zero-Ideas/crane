# Crane · Launcher and distribution

**Architecture decision record 05 · Proposed design**  
Keep the portable app useful by itself. Add capabilities through a per-user launcher that owns Crane components. Let the optional Packages engine manage other publishers’ applications. A network may suggest software. Only the local owner can approve a change on this device.

**Current boundary.** Today the desktop has a single peer worker, manual transfers, cache and resume. The prototype below changes only in-memory examples. This proposal introduces no installed menu, live catalog, update server or daemon. Section 7 defines the server-independent network model. Sections A–E settle the engineering decisions. The numbered sections that follow cover individual workflows.

## A. From Settings to a running feature

**Settings → Features** opens the Features page of Crane Launcher without closing the main app. A second click focuses the existing page. The launcher shows what is running, what would change and what still needs approval. It can be closed without cancelling an accepted job. A transfer in progress stays visible and keeps running.

### The boundary that keeps Core small

Ship two entry paths. **Portable** is the current single executable. An embedded, off-by-default handoff screen can locate a verified launcher or offer to obtain one with explicit consent. **Managed** installs a small recovery bootstrap, one working launcher, and Core in the user's application directory. The launcher can install its first optional feature using a pinned first-party catalog and HTTPS alone. No dependency on Networks, Packages, a peer or an account is allowed for this path.

~~~text
Desktop → Settings → Features ─┐
Launcher GUI / CLI ────────────┴→ Lifecycle coordinator → immutable generations
                                      │                      │
                                  plan + journal        Ready / rollback
                                      │                      │
Desktop / client CLI ─────────────→ Profile engine ←───────────┘
                                      ├─ Manual transfers and Inbox
                                      ├─ Packages ──────── optional peer adapter
                                      ├─ Networks ──────── signed peer replicas
                                      └─ Studio / Admin ─ scoped local commands

Publisher CI → release repository → trusted descriptors → receiver's job queue
GitHub / origin / peers / mailbox ──────── verified bytes → staging → receipt
~~~

| Owner | Sole write authority | Survives its failure |
| --- | --- | --- |
| Recovery bootstrap | Launcher slot and last known working launcher | Core can still start directly. A failed launcher cannot strand the user |
| Lifecycle coordinator | First-party module selection, versions, activation and recovery journal | The running engine retains the old generation until cutover |
| Profile engine | Transfer state, grants, receipts, module leases and event history | Either UI may restart or disconnect. Jobs survive in the local journal |
| Packages worker | Third-party subscriptions and install transactions under its own namespace | Manual transfers and first-party repairs remain usable |
| Sole network admin | Signed membership and policy history, owner-only invite ledger | Enrolled peers sync and transfer within policy validity while the owner is offline |
| Publisher | Release descriptors and branch revisions for its delegated namespace | A mirror outage leaves other verified sources usable |

Use a common library for artifact checks, storage accounting and transaction primitives. Build it into the launcher and Packages worker. Keep their roots, databases and destination paths separate. No third-party plan can target Core, the bootstrap or a first-party module. An optional launcher is compatible with a required lifecycle coordinator because the coordinator ships with managed installs only.

### Desktop handoff and return

1. Add a top-level Settings menu alongside View and Help in **Desktop::menu**. Keep the connection preferences under **Settings → Preferences** and preserve the existing File shortcut. Keep title-bar drag and window buttons outside menu hit areas.
2. Dispatch **OpenFeatures(profileId, requestId, returnView)**. Resolve a profile-owned endpoint. If active, send a focus request. Otherwise start the verified absolute launcher path with a fixed Features argument and hand off context through local IPC. No shell, token-bearing command line or executable lookup through PATH. Validate the endpoint peer and protocol before sending local data.
3. A portable install with no launcher shows **Get Launcher**, expected size, installation path and **Keep portable**. Choosing Get requires a verified first-party host build. If offline, offer a verified local bundle or Retry. Do not modify the original executable or move the cache. An OS-managed installation delegates protected changes to its owner.
4. Acknowledge opening within a proposed two seconds. If it takes longer, show **Opening launcher…** with Retry and diagnostics. Reuse the request ID. Keep the existing transfer window responsive. Temporarily lower Always on top while the child owns focus, and restore the prior choice when it closes.
5. After commit send **FeaturesChanged(profile, revision, generation)**. The desktop requests the full active capability snapshot and rebuilds menus. A missing event is corrected on focus or reconnect. Restore focus to Features or the initiating task. If a removed view was open, return to Transfers with a short explanation.

### Feature graph and ownership

The catalog publishes a **compatible release set** per platform and Core API major. One set pins exactly one version and digest per optional component. The first implementation does not solve arbitrary version ranges on clients. CI validates the graph and host matrix before signing. If no set satisfies Core and the requested selection, report the blocking component and the required Core upgrade. Never silently downgrade another feature or switch branches.

| Component | Hard dependency | What it contributes | Removal rule |
| --- | --- | --- | --- |
| Core | None | Manual send, cache, consent, integrity and resume | Always present |
| Packages | Core | Library, subscriptions, HTTPS sources and managed installs | Peers and Studio must be removed or retained with it |
| Networks | Core | Membership, channels, private offers and member picker | Admin requires it. Pause private subscriptions and revoke device sessions |
| Peer distribution | Packages | Additional package source provider | Drain reservations, stop seeding and keep approved HTTPS routes |
| Publisher Studio | Packages | Project UI and publisher CLI | Keep projects and external signing credentials |
| Administration | Networks | Administration UI and CLI | Installation never grants a role |

Networks and Packages integrate through optional capabilities. Networks alone can show a package reference with **Review required features**. Packages alone can fetch public and approved independent catalogs. A private network subscription needs both at execution time. Removing Networks cannot turn it into a public subscription. Existing one-to-one WebRTC is built into Core and does not depend on the peer distribution module.

**Selection algorithm.** Persist the explicitly requested set separately from its transitive closure. Walk dependencies in stable order, reject cycles, missing IDs, unsupported hosts and API conflicts. Add dependencies first, remove in reverse order. Keep a dependency selected when another feature requires it. If the user selected it separately, keep it even after the last dependent goes away. Show why each locked control is required. Review removals, cached bytes, network download, peak disk space including backups, new access and jobs that must drain. A pinned dependency becoming explicit is a durable change even if zero bytes move.

**Three different actions.** Enable adds a module to the active generation. Disable stops its jobs and removes its UI but retains verified files and settings. Uninstall also releases unreferenced binaries after the rollback window. Forget data is a separate confirmation listing exactly which data would be deleted. Never include user projects, received files or unrelated installs by default. The demo models selection changes and delayed binary removal only.

## B. Lifecycle protocol and failure recovery

### Protocol, storage and activation

Use one local coordinator per installation with a single writer lock. Serialize changes to shared binaries across profiles. Store each profile's explicitly requested features and active generation separately. Use per-user authenticated named pipes on Windows or owner-only Unix sockets on macOS and Linux. The reference protocol uses length-prefixed UTF-8 JSON with a 1 MiB message limit, API major negotiation, request IDs and typed errors. Send byte streams over separate bounded channels. Scope operations to the calling principal, profile and approved capability handles.

~~~text
Application data/
  bootstrap/                recovery executable and embedded first-party trust root
  launcher/A/ B/            active and fallback launcher binaries
  objects/<digest>/         immutable installed components
  generations/<id>/         exact component lock and capability declarations
  lifecycle.sqlite          active generation per profile, trials, plans and requests
  profiles/<id>/            jobs, subscriptions and module-specific state
  staging/<operation>/      temporary content on the destination volume
~~~

Keep the existing cache, profile and resume records in place through the first migration. A profile mapping references those locations. Configuration files and user data never live under version directories. Database secrets are credential-store handles. Installed modules are signed executables with a manifest declaring ID, release, target, digest, entry point, API interval, dependencies, capabilities and state schema. The desktop owns navigation and renders known view types. No downloaded library is loaded into the GUI process.

| Operation | Input | Result and invariant |
| --- | --- | --- |
| Features.Get | Profile and last seen revision | Actual, requested, unavailable and required components with reasons |
| Features.Plan | Desired explicit IDs, base revision, release set, host and policy | Immutable plan ID, dependency reasons, exact hashes, permission diff, downloads, peak space, restart and blocked jobs |
| Features.Apply | Plan ID, expected revision, approval and idempotency key | One operation ID. Changed inputs yield PLAN_STALE and a fresh review |
| Jobs.Watch | Operation ID and last sequence | Ordered events or a replacement snapshot if the cursor expired |
| Jobs.Cancel | Operation ID | Cancel before trial. During trial finish or roll back, then report the actual outcome |
| Features.Recover | Profile and failed operation | Reconcile staged objects and roll back an unacknowledged generation |

A plan binds the machine target, policy revision, catalog version, profile revision, artifact digests and permission ceiling. Expire it after a proposed ten minutes or sooner if metadata expires. A repeated Apply with identical input returns the original operation. Reusing its key for different input fails. Capture the approved plan before scheduling. A later release cannot change a queued job's bytes. Recheck revocation and grants before activation.

### Concrete request and error handling

This is a proposed v1 exchange. The IDs and totals are fixture values. The coordinator looks up the complete immutable plan by its opaque ID. The GUI cannot supply an executable path, signing key or replacement digest when applying.

~~~json
{
  "api": 1,
  "method": "Features.Plan",
  "profile": "local-1",
  "requestId": "req-18",
  "params": {"requested": ["peers"], "baseRevision": 7, "releaseSet": "stable-42"}
}
~~~

~~~json
{
  "plan": "plan-19",
  "baseRevision": 7,
  "target": "windows-arm64",
  "requested": ["peers"],
  "requiredBy": {"packages": ["peers"]},
  "add": ["packages", "peers"],
  "remove": [],
  "networkBytes": 17825792,
  "peakAdditionalBytes": 46137344,
  "newAccess": ["managed-app-storage", "catalog-https", "peer-discovery", "peer-connect"],
  "seeding": false,
  "restart": "none",
  "blockedBy": []
}
~~~

The desktop and CLI use the same review text derived from this response. A change in requested ownership alone must say which features will disappear with their last dependent. Approval is a local user decision recorded against the exact plan, distinct from a network grant. The coordinator checks the approval, scope and revision again on Apply. A headless agent may apply only changes covered by a pre-existing bounded local policy.

| Result | Client behavior | Safe retry |
| --- | --- | --- |
| PLAN_STALE | Fetch actual state and show the new diff, preserving the user's draft | Require fresh approval |
| JOBS_ACTIVE | List blocking job IDs and the capability each holds | Wait for release, then recheck plan expiry |
| STORAGE_LOW | Show missing bytes and reclaimable cache, never auto-delete personal files | Recheck space before resuming |
| API_INCOMPATIBLE | State required Core version and offer a separate Core update | Resolve again against the new release set |
| VERIFY_FAILED | Quarantine suspect bytes, identify the failed stage and show diagnostics | Another authorized source for bad bytes only. Invalid metadata requires a trust refresh |
| WORKER_NOT_READY | Restore the previous generation and show the failed worker and log ID | New operation after rollback, with the failed digest explicitly acknowledged |

### The commit point

1. **Prepare.** Acquire the writer lock briefly, compare revisions, record the plan and reserve disk. Release it while downloading. Verify artifacts and inventories, flush staged files, and place immutable component directories on the same filesystem before referencing them. Download and verification are restartable.
2. **Drain.** Recheck the plan under lock. Stop accepting new work for affected capabilities, request lease release and display the blocking job IDs. An unrelated transfer never requires draining. Offer **Apply when idle** or **Cancel change**. Core changes wait for an approved restart.
3. **Trial.** Start candidates with credentials and side effects disabled. Check API negotiation, declared capabilities and read compatibility with a copy of module state. In one [SQLite transaction](https://www.sqlite.org/atomiccommit.html), record the previous generation, trial ID, candidate generation and incremented revision. Keep normal dispatch gated during the trial. No second active pointer file.
4. **Commit.** Require a matching Ready acknowledgment with generation, process identity, trial nonce and negotiated API within a proposed 30 seconds. Run a health probe. In one transaction mark the trial committed and append the capability-change event. Only now issue live handles and resume dispatch. Consumers recover missed events by revision.
5. **Recover.** On failure or startup with an unacknowledged trial, restore the previous generation, increment revision again, stop the candidate and report the reason. Ignore stale acknowledgments. Keep the previous generation leased until the next successful startup. Garbage-collect only unreferenced objects. A schema migration must preserve old readers or use a separate copy until rollback expires.

SQLite cannot atomically commit filesystem changes or external installer effects. Resolve a crash before trial by ignoring orphan staging. After trial, select the recorded previous generation until candidate health is proven. After commit, rebuild the UI from the database. For external installers record intent before launch, then probe their documented installed-version contract. If the result is unknown, display **Needs review** and never blindly repeat it.

**Self-update without a loop.** Only the bootstrap switches launcher slots. The running launcher stages its successor, checks the Crane root and OS identity, and requests a handoff after active writes finish. The bootstrap runs the inactive slot with a one-time health challenge, promotes on success and restores the previous slot after failure. Lock out the failed digest until a new version or explicit retry. Updating the bootstrap requires a distinct OS-owned replacement path. Core, launcher and modules each have their own version and rollback decision.

## C. From a publisher build to one verified delivery

### Publish an immutable snapshot

1. A publisher commits **atlas.toml** with package identity, install intent and platform paths. Studio and CI call the same parser. Validate schema, unique targets, version, license, relative entry paths and permission declarations. Fail the release if the selected platform matrix is incomplete.
2. Build once per target in isolated CI. Produce an immutable archive, normalized inventory, dependency lock, byte length, SHA-256 and a chunk map of ordered lengths and hashes. Bind those outputs, the install plan and platform constraints into the release descriptor. The signing service receives exact descriptors after approval, never a rebuild command.
3. Upload assets to draft storage. Read them back through a clean client and verify size and digest. Record exact GitHub asset IDs or private object keys. Publish immutable objects first. Only then advance the signed branch pointer with a compare-and-swap on its previous revision. If publication fails halfway, keep the old pointer and retry against the staged digests. A losing concurrent publisher must fetch and review the winning revision.
4. Publish delegated targets and a consistent metadata snapshot, then refresh timestamp metadata last per [TUF](https://theupdateframework.github.io/specification/latest/). Promotion changes the branch pointer to an existing digest. A network curator can list that release but cannot replace it. Push notifications carry a catalog revision hint. Clients re-fetch and verify authoritative metadata on a hint, startup or scheduled refresh with jitter.

### Worked trace · Workshop promotes Atlas

| Step | Concrete decision | Durable outcome |
| --- | --- | --- |
| 1 | Workshop recommends Atlas beta revision 41 to Sam and Jo | Catalog reference only. Neither device has granted execution |
| 2 | Both already subscribe to beta with download permission | Resolve one release. Sam selects Windows ARM64, Jo selects Linux x64 glibc. Each gets a distinct artifact digest |
| 3 | Sam permits direct, TURN and HTTPS. Jo permits HTTPS only | Each device plans independently. Sam cannot obtain Linux chunks from Jo for a Windows artifact |
| 4 | A permitted seed supplies chunk 0. GitHub supplies chunk 1. The seed disconnects on chunk 2 | Keep 0 and 1. Expire only the outstanding reservation for 2 and offer it to GitHub |
| 5 | GitHub replies with a full body instead of the requested range | Switch that provider to sequential streaming, discard already verified ranges and never treat byte zero as chunk 2 |
| 6 | The process exits after the last verified chunk | Reopen the pinned job, revalidate stored bytes and permissions, recompute the whole digest and stage the inventory |
| 7 | A newer beta arrives during this operation | Queue a separate revision. Finish or explicitly supersede the old job. Never combine their chunk maps |
| 8 | Sam's download completes | Library shows Ready to install. No installer runs. Jo's result is independent |

### Wire and scheduler invariants

A network grant identifies the network, artifact or delivery, issuer, device, permitted action, expiry and session. Peers exchange scoped provider hints. Each source enforces current signed policy locally. Each connection negotiates the package protocol separately from manual transfer v1. Use **Have** with chunk ranges, **Want** with transfer ID, reservation ID and index, **Data** with index, bounded offset and bytes, then **Cancel** or **Ack**. Split 4 MiB verification units into frames within the negotiated transport limit. A frame is never a filesystem path. Enforce authenticated bounds before allocating memory.

- Key progress by **authorization scope + artifact digest + chunk index**. One active reservation per missing index. Prefer scarce chunks when several peers offer different ranges. Select among eligible sources using observed throughput, cost and the shared bandwidth budget. Start with three concurrent providers per job and four active peer payload sessions per device. Reserve scheduling time for manual transfers.
- Write to a private temporary object, check exact length and digest, flush, then rename into its scoped store and commit the verified index. Ignore late duplicate responses. Count unique verified bytes once. Recheck the actual disk content on recovery. An interrupted database write may cost a recheck or re-download but must never yield a false receipt.
- Refresh a stalled reservation after a proposed 15 seconds without progress. Back off on source failure, obey server retry hints and mark a corrupt source ineligible for the attempt. A route loss reschedules only affected chunks. A revoked grant stops the scoped job. Never use a public mirror to bypass a revoked private job.
- Use a bounded fair queue per network and recipient. A stalled device cannot hold a group commit. At completion verify the entire digest and inventory, recheck authorization, record publication intent, publish atomically and persist a receipt keyed by delivery ID. Recover lost acknowledgments by returning that receipt. If the destination exists after a crash, verify it against the journal before completing or asking the user how to proceed.
- If no source is available, keep verified bytes and give a concrete next action. A TURN relay carries a live session. An offline recipient needs the sender later or an explicitly approved durable copy. Model storage, transfer and seeding permissions separately.

## D. UX acceptance contract

**The task stays in context.** Show the chosen result first, explain blocked choices inline and place advanced source controls behind Details. A stock user sees no package prompts during a file transfer. Following an invite can open a review for a missing feature. Joining, subscribing, downloading, installing, granting elevation and seeding are independent decisions. Preserve the original task locally and ask before continuing it.

| Situation | Message and primary action | What must remain intact |
| --- | --- | --- |
| Peers selected on stock Core | “Peer distribution needs Packages. Download 17 MiB.” Review changes | No account creation or seeding consent |
| Peer worker in use | “Two downloads are using this feature.” Apply when idle | Visible jobs and verified data |
| Device offline | “12 MiB still needed. Last checked at 14:32.” Retry | Working version and staged bytes |
| Another interface changes selection | “Features changed in another window.” Compare changes | User's draft, revalidated before approval |
| Failed startup | “Previous features restored.” View details or retry | Last working generation and user data |
| Update requests more access | “This version wants to run an external installer.” Review | Existing version. No headless escalation |
| Content changed on disk | “Three managed files differ.” Preview repair | User files, local settings and backups |

**Interaction rules.** Show explicit and automatic choices separately. Provide a reason for every unavailable action and a way to remove the blocking dependent. Review lists target version, source, verified publisher, download size, temporary disk requirement, restart, data retention and changed permissions. Applying must name the action. Show download, verification, installation and startup as separate stages. Do not call 100% downloaded “installed”. Closing a window and cancelling a job are different commands. Show a persistent activity link when jobs continue.

**Accessibility and research gates.** Keyboard users must reach every action, read reasons, go back without committing and recover focus. Announce stage changes without reading every byte count. Test 200% scaling, narrow windows, contrast, text clipping, screen reader names and high-contrast themes. Native ImGui controls require a verified accessibility bridge or an accessible system UI for the launcher. Use [WCAG 2.2](https://www.w3.org/WAI/WCAG22/quickref/) and [focus guidance](https://www.w3.org/WAI/ARIA/apg/patterns/dialog-modal/) as test references. Do not infer accessibility from a passing headless render.

Before release, observe five first-time users adding a feature, recovering from an offline error and removing it without losing data. Proposed gate is four of five completing each task without guidance, zero accidental installations, and everyone correctly identifying whether seeding is active. Repeat with keyboard-only and assistive-technology users. Measure time to open, abandoned reviews and recovery success in opt-in studies. Keep telemetry off by default.

## E. Developer contract and delivery plan

**One source of truth.** A versioned schema generates the GUI editor, CLI validation and SDK types. Keep author input separate from generated locks, signed metadata and device-specific plans. Studio preserves unknown optional annotations on save. Reject unsupported required semantics. Only an explicit migration command changes schema major versions. Maintain sample projects for portable apps, CLI tools, bundles and external installers. The v1 first-party component SDK remains internal.

| Stage | Developer input and output | Failure experience |
| --- | --- | --- |
| Init and validate | Folder → TOML and typed diagnostics | Highlight exact path, target and suggested correction in both tools |
| Build and inspect | TOML and binaries → reproducible inventory and release lock | Show changed bytes, new permissions and missing platform builds |
| Test locally | Lock → disposable profile and simulated install, repair, downgrade and uninstall | No real credentials, elevation, public publication or production trust |
| Publish | Reviewed lock and expected branch revision → immutable release ID and audit receipt | Resume uploads by digest. Never re-sign changed bytes on retry |
| Promote or withdraw | Existing digest and expected revision → new approved branch revision or revocation | Explain which subscribers and installed versions are affected |

Suggested diagnostic, carrying the same code through CLI, Studio and CI.

~~~json
{
  "code": "TARGET_ENTRY_MISSING",
  "field": "artifact[1].entry",
  "target": "windows-arm64",
  "message": "Atlas.exe is absent from the selected archive.",
  "action": "Choose the packaged entry point or rebuild this target.",
  "retryable": false
}
~~~

Use a stable JSON envelope with schema version, request ID, result and diagnostics. Reserve stdout for machine output and stderr for progress. CI must fail on missing approval and return a reason without waiting for input. Maintain golden fixtures for every command and a compatibility matrix across the current and previous supported API versions. An older client must reject unrecognized mandatory permissions. Provide a local doctor command that reports host target, catalog age, free space and capability versions without exporting secrets.

**Prove it in this order**

1. **Vertical slice.** From a stock Windows profile, open Features and install one harmless first-party sample worker from a local test repository. Require the same plan from CLI and GUI. Disable it during a transfer, interrupt startup, restart and confirm recovery. No public signing keys or live releases in the fixture.
2. **Distribution slice.** Build a test release through CI, resolve two targets, stage by digest from two providers and fail over mid-chunk. Test stale branch revisions, wrong platform, bad manifests, denied permissions, corrupted bytes and a crash between publication and receipt.
3. **Production boundary.** Choose and review the TUF client, signing and recovery ceremony, catalog hosting, OS signing identities, module isolation and accessible UI toolkit. Verify signed updates, rollback and uninstall on each native OS and CPU. Do not publish an unsupported build to the channel.
4. **Network rollout.** Add signed peer replication, public admission rules and owner-only limited invitation transactions, scoped private grants and recipient fan-out. Test rate limits, lost devices, replayed events and concurrent revocation. Treat offline encrypted storage and external installers as later threat-model reviews.

### How the existing code changes

| Existing code | First change | Compatibility rule |
| --- | --- | --- |
| app.cpp and its worker | Extract profile jobs from the render loop. Add a view adapter for the local command interface and launcher focus request | Keep the existing window controls, File menu preferences shortcut, send queue and cache |
| crane.hpp, transfer.cpp and resume.hpp | Wrap one peer in a session keyed by session ID. Move durable job and delivery IDs above sessions | Read existing resume records. Never reinterpret them as package authorization |
| net.cpp and broker.cpp | Negotiate a separate package protocol and keep peer replication independent from optional signaling helpers | An old peer can still send a manual batch. Unsupported package capabilities remain off |
| CMakeLists.txt and build.py | Build the launcher, sample worker and Core separately. Emit one inventory per target and a combined compatibility fixture | Portable Core must pass startup and transfer tests with the module directory absent |
| desktop.yml | Keep CI test artifacts separate from an approval-gated release workflow | A pull request can exercise a test repository only. No production publication from PR jobs |

### Reproduce the design locally

The downloadable kit includes the code behind the examples. Run these from the extracted directory with Node.js and Python 3.11 or newer.

~~~text
node planner.js peers admin
node test-design.js
node test-network.js
python test-invites.py
python reference.py
~~~

The first command demonstrates the same dependency resolver used by the launcher panel. The second exercises the embedded examples. The network fixtures use ephemeral test keys and a temporary issuer database. The last command tests SQLite transaction recovery, duplicate requests, simulated provider changes and content verification using temporary data. No command installs software. The fixtures assume already authenticated metadata. They do not exercise live WebRTC, a TUF repository, native window handoff or OS installation. For optional DOM interaction tests, install **jsdom 26.1.0** with npm and run **node test-ui.js** and **node test-desktop.js**. To regenerate the HTML and archive, install Python Markdown 3.8.2 and run **python render.py**.


