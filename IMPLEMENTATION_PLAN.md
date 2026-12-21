# Crane implementation plan

## Integration update, December 20, 2026

The PR notes below describe earlier checkpoints. [Launcher preview](docs/distribution/launcher-preview.md) covers the integrated commands, test channel, and remaining boundaries. The Windows development build connects the desktop Features menu, package and network workflows, managed updates and multi-recipient transfers. See `tests/launcher_cli.py`, `tests/test_cli.py` and `tests/tuf/run_conformance.py`. The [upstream verifier results](docs/distribution/conformance.md) supersede earlier notes about an unrun suite. Production promotion is still blocked.

**Baseline reviewed 2026-12-20 · Proposed work order**

Start with **PR 01**. The first release candidate is a portable Windows x64 client that can opt into a per-user launcher, receive a signed Crane beta, survive an interrupted download and recover from a bad startup. It must work without Networks, Packages or Studio installed. Keep the existing portable desktop releases available throughout.

Read the [system boundaries](docs/distribution/blueprint.md), [workflow reference](docs/distribution/README.md), [v1 decisions](docs/distribution/decisions.md) and [manifest schema](docs/distribution/package.schema.json) alongside this plan. The numbered items are proposed review units. Mark an item complete only with its exit evidence. Split large items into smaller reviews without changing the dependencies.

## What to keep

| Observed in the current tree | Implementation consequence |
| --- | --- |
| CMake already builds crane_core from net/net.cpp and transfer/transfer.cpp. core/crane.hpp exposes Peer, Tunnel, Config and View. | Keep the directory split. Add targets alongside these. Keep legacy connections working during the transition. |
| app/app.cpp uses SDL3 and Dear ImGui. Worker owns a single Peer, queues actions and publishes a View snapshot. | Extract the worker before adding new controls. Preserve the custom title bar, resizable panes, cache detail and file dialogs. The older Win32 and DX11 notes in ARCHITECTURE.md describe a historical design. |
| transfer/resume.hpp is included inside transfer.cpp. storage/cache.hpp handles received data. The current reconnect flow uses a new tunnel and two decisions. | Preserve existing files, paths, tickets, verification and prompts. Keep ResumeStore private during extraction. Never migrate partial deliveries into the package cache. |
| broker/broker.cpp provides optional signaling. | Leave the broker optional. Add no network ownership, membership or publisher authority to it. |
| build.py builds, tests, installs and archives Crane. CMake currently installs only the desktop. .github/workflows/desktop.yml declares six OS and CPU runners. | Extend the current build. Keep CI archives separate from signed publication. Build host coverage alone does not prove release readiness. |
| docs/distribution contains models, a package checker and HTML prototypes. | Port their fixtures into native tests. Treat simulated states and the Python checker as design aids. Production verification belongs in the engine. |

The four tests broker_transfer, crash_recovery, peer_transfer and desktop_startup passed locally against the existing Windows Release build. This baseline does not cover a fresh build, the other operating systems or any new feature.

**Resolve these differences before changing behavior.** Today Deny or Cancel can discard an incomplete delivery. Preserve that for legacy sessions. Introduce keep-partial versus discard as a negotiated change in PR 10, with clear wording for old peers. Keep File → Settings available when adding Settings → Features. Use Packages for the tab and Library for its contents. Use separate installation slots for independently tracked branches. Build separate native archives first. Offer one OS entry point only where it can actually start on the supported CPUs.

## Dependencies and ownership

~~~text
01 worker → 02 durable jobs → 03 command API
03 → 04 release verification → 05 recovery launcher → 06 Features → 07 release pilot
04 + 06 → 08 package transactions → 09 Studio and app library
03 → 10 concurrent transfers → 11 network replica → 12 admission and admin
08 + 10 + 12 → 13 mixed distribution
06 + 10 → 14 optional background host
07 + 09 + 12 + 13 + 14 → 15 integrated release
~~~

Numbers identify work, not concurrent writers. Keep one owner per review for CMakeLists.txt, app/app.cpp and shared API definitions. Agree on interface fixtures first. Parallel work may use isolated test targets. Recheck current files and active edits before applying a patch. Preserve unrelated edits and reconcile renamed paths before introducing a second implementation.

| Proposed area | Owns | Must stay independent |
| --- | --- | --- |
| engine/ and storage/ | Profile jobs, session handles, events, migrations, durable receipts | No SDL or ImGui dependency |
| ipc/ and cli/ | Local transport, version negotiation, CLI formatting and exit codes | No second job scheduler |
| release/ and launcher/ | First-party trust, platform detection, slot switching, module transactions | No third-party publisher execution |
| packages/ and studio/ | Author schema, locks, package receipts, process supervision, publishing tools | Separate trust roots and storage from the launcher |
| networks/ and providers/ | Verified membership, replicated events, authorized source discovery and ranges | No compulsory directory or central issuer service for public joins |
| app/ and tests/ | Desktop adapters, focus and navigation, contract and platform fixtures | Views cannot grant privileges or commit jobs |

## Phase A · Extract the existing engine

### PR 01 · Move one worker without changing behavior

- [x] Capture the current Peer calls, dispatch ordering, snapshot cadence, error propagation and shutdown in tests. Include closing during send, receiver decline, simultaneous send and receive, and a fresh tunnel after a crash.
- [x] Move Worker out of app/app.cpp into an engine target. Pass the profile home explicitly. Keep one thread and one Peer at first. Expose a read-only snapshot and typed operations for the existing buttons. Keep Peer access on its owning thread.
- [x] Switch Desktop to that adapter. Leave transport framing, cache paths and resume files untouched. No launcher dependency.

**Exit** — existing CTest suite plus a headless worker test pass. Compare a profile created by the previous binary with the new binary, resume a partial delivery and verify the resulting folder. Reverting this review requires no data migration.

**Status** — Done 2026-12-20. engine/worker holds the Worker with typed operations that return whether they applied. Covered by tests/worker_tests.cpp (worker_headless) and the existing suite. **Not yet shown:** an explicit comparison of a profile written by the previous binary. The crash_recovery test passes and no resume code changed.

### PR 02 · Persist jobs and receipts

- [x] Introduce stable job, session, delivery and recipient IDs. Use a per-profile SQLite journal with a single writer, versioned migrations, revisions, idempotency records and ordered events. Store credential handles separately from public job data.
- [x] Reference existing Resume records by opaque IDs. Let the transfer layer remain authoritative for verified offsets. Reconcile after restart before advertising a job as complete. Store one outcome per recipient.
- [x] Inject interruption before and after each durable write and final folder publication. Test duplicate submissions, read-only profiles, full disk and a failed migration. Keep a compatible backup and refuse destructive downgrade.

**Exit** — repeated start and restart produce one job, one published delivery and one receipt. Received files remain browseable offline.

**Status** — Done 2026-12-20. engine/journal (SQLite, schema v2 with backup before migrating, downgrade refused, revisions, idempotency, ordered events, one outcome per recipient, opaque resume references via View::Job::ref). Covered by journal and worker_headless. **Not yet shown:** a full-disk failure. Interruption before and after commit, a failed migration, a read-only profile and a refused downgrade are tested.

### PR 03 · Deliver CLI and desktop parity

- [x] Add engine methods for status, offer, accept, decline, resume, cancel and watch. Define typed results, request IDs, expected revisions, command limits and redacted logs. Keep in-process access for a standalone GUI.
- [x] Add per-user named pipes or owner-only Unix sockets. Validate caller and profile. A second client attaches to the existing engine. Use a distinct CLI binary name on Windows to avoid colliding with Crane.exe. Read private invites from standard input.
- [x] Add JSON output, progress on stderr and noninteractive approval failures. Route the GUI through the same handlers. Check CLI cancellation of a GUI job and concurrent approval from two clients.

**Exit** — one decision wins a race, a disconnected observer recovers from an event cursor, and starting portable Crane still needs no background service.

**Status** — Done 2026-12-20. engine/engine (versioned JSON commands, request IDs, expected revisions, idempotency, limits, redacted logs, APPROVAL_REQUIRED), engine/ipc (owner-only named pipe, version and profile handshake) and cranectl. The desktop hosts the endpoint while it runs. Covered by engine_ipc and cli_end_to_end. **Not yet shown:** the Unix-socket transport was written but not compiled or run (no non-Windows host here). The GUI and CLI share the Worker operations that arbitrate decisions. The GUI does not yet call the JSON handlers.

## Phase B · Make Crane the first managed release

### PR 04 · Verify releases and select a target

- [x] Install python-tuf 7.0.1 in a development environment and generate eight signed reference scenarios. See the [C++ TUF implementation guide](docs/distribution/TUF_IMPLEMENTATION.md) and [offline fixture runner](tests/tuf/reference.py).
- [x] Implement the guide's native replay harness and reviews A–D in order. Compare the C++20 client with Python (done). Run the official conformance suite and record deviations before production adoption (**not done**, see status).
- [x] Add a shared release reader with separate test and production trust stores, immutable descriptors and platform facts. (**Cost on all six targets not recorded.** The `Source` and `TargetSource` interfaces keep an established client swappable.)
- [x] Resolve native OS, CPU, minimum OS, libc and ABI. Rank compatible builds deterministically. Refuse ambiguous or unavailable targets. Reuse Atlas cases and add unsupported hosts. (ABI beyond libc family and version is not modelled.)
- [ ] Implement GitHub and local fixture sources behind the same read interface. Persist verified ranges, check complete artifact and inventory, reject unsafe archives and recheck authorization before activation. (Done: verified ranges, whole-file check, inventory rules, recheck. **Not done:** the GitHub source, and comparing an archive's real contents with its signed inventory, which belongs with the installer in PR 08.)

**Exit** — an unsigned build, corrupt chunk, stale branch, expired metadata, mismatched target and revoked release all leave the installed version unchanged. Retry downloads only missing verified ranges.

**Status** — Native verifier and release pipeline done 2026-12-20. Code is in release/tuf (codec, roles, store, updater), release/target, release/download and release/reader. Evidence: tuf_native (101 checks across reviews A–D, including crash and reopen at each key-rotation commit point), tuf_reference_replay (all eight python-tuf cases agree on decision, failure stage and persisted role versions) and release_pipeline (76 checks: Atlas targets, unsupported hosts, each exit scenario, resume by content, trust moving during a download, test and production separation). The "installed version" in those scenarios is a stand-in, since the real installed state arrives with PR 05.
**Not done, and why it matters:** (1) The official tuf-conformance suite has not been run. It needs an HTTP client and a CLI adapter, and the guide forbids enabling updates before it passes. (2) There is no GitHub or other network source, only in-memory and local ones. (3) No sanitizer, fuzzing or independent review. (4) Only Windows x64 is built and tested. Dependency and size cost on the other five targets is unmeasured. (5) The Python reference reports no HTTP 403 as end of chain, while Crane treats it as an error. That is a recorded intentional difference. (6) Crane rejects a repeated signature for one key id as malformed, where python-tuf silently collapses it. Also intentional.

### PR 05 · Build the per-user launcher and recovery path

- [x] Define a stable bootstrap, versioned launcher and Core slots, atomic active generation record and health acknowledgment. Stage on the destination volume. Keep profiles outside version directories. Verify new installs before first start. (Health is the candidate's process exit code, not an acknowledgment over IPC.)
- [ ] Start with a local signed Windows x64 fixture. Test first install, portable adoption by explicit choice, launcher self-update, failed startup, interrupted switch, offline launch and rollback. Preserve the original portable binary. (Tested: all of these except signing. Slots are installed from an already-verified folder. Nothing yet connects the TUF-verified stage from PR 04 to a slot install, and there is no signed fixture.)
- [x] Separate bootstrap replacement from launcher updates. Defer to the OS manager for externally owned installations. Restore a compatible binary and database pair on failure without rewinding trust state. (Rollback is refused when the older build cannot read the profile database schema. Trust state lives under the profile and is never touched.)

**Exit** — an unprivileged user can recover from power loss at every cutover point. A failed trial restores the last working desktop without touching Received or Resume.

**Status** — Activation core done 2026-12-20 (launcher/slots, tests/launcher_tests.cpp, 90 checks). One atomic rename of active.json is the only commit point, so `current` changes only there. A crash injected before install publish, before and after each activation step, during adoption and during bootstrap replacement always recovers to a complete, launchable version with Received, Resume and trust files byte-identical. A crashing candidate and a hanging one (killed at the timeout) both leave the previous version active.
**Not done:** (1) The "power loss" is simulated by throwing at named steps. It is not a real power cut and does not test the OS honouring fsync. (2) There is no launcher program and no bootstrap executable. The bootstrap is a replaceable file, and nothing yet starts the active version at login. (3) The link from PR 04's verified staging to a slot install now exists (launcher/update, tests/update_tests.cpp, 20 checks: interrupted first install resumes, a damaged range is refused, a failed trial keeps the old version, a second update commits, offline launch works, and stale, revoked, expired and unsigned releases leave the install unchanged). It uses throwaway keys and a real executable, not a signed production fixture, and it handles single-file builds only. (4) Windows x64 only. The POSIX process code is written but was never compiled or run. (5) Portable adoption exists as a function with no UI or "Get Launcher" flow, and nothing is wired into the desktop.

### PR 06 · Implement Settings → Features

- [ ] Add the menu entry to the desktop. Focus an existing verified launcher or offer reviewed acquisition. Preserve the current transfer and return location. Route the CLI through the same feature planner. (**Not done:** there is no launcher program to focus, no menu entry and no CLI command.)
- [x] Implement requested versus required features, compatible release sets, lease draining, review, apply, restart, disable, uninstall and separate data removal. Test with one inert sample module before real modules. (Apply-time restart is not modelled.)
- [x] Bind the displayed plan to the profile revision, target, package digests and permissions. Recalculate on changes. Never silently close a running transfer.

**Exit** — rapid repeated clicks focus one launcher. A stale plan requests review. A failed module rolls back. Disabling the module removes its UI while keeping data. Portable startup succeeds with no modules present.

**Status** — Planner done 2026-12-20 (features/planner, tests/features_tests.cpp, 43 checks) against an inert sample module. A plan lists required-but-unrequested features, dependency-ordered steps, new permissions and blockers, and carries a digest bound to the profile revision, platform and exact component digests. Apply refuses a stale plan, an unapproved digest, a blocked plan and running work (or defers it), and any failure undoes every completed step and leaves the stored profile as it was. Disabling keeps data. **Not done:** everything user-facing (menu, launcher focus, CLI, acquisition review), real modules, and the "rapid repeated clicks focus one launcher" exit item, which needs the launcher program.

### PR 07 · Publish a test channel

- [ ] Add explicit CMake install components. Fresh packaging uses a temporary staging directory, and the desktop workflow uploads the exact archive emitted by build.py. The full build must pass before publishing its output.
- [ ] Keep pull request builds read-only. Create a separately approved release workflow that collects tested artifacts, records provenance, applies required platform signing, hashes final bytes, verifies uploaded assets and publishes the signed branch pointer last.
- [ ] Pilot one Windows x64 beta in a test repository. Repeat on Windows ARM64, macOS Intel and Apple silicon, Linux x64 and ARM64 before offering each target. Verify native selection and first run on clean machines.

**First release gate** — show an interrupted update resuming, a failed trial recovering, a successful second update and a usable offline launch. Archive a redacted receipt and test results for each supported target. Freeze promotion if any required artifact or signature is missing.

## Phase C · Deliver the package experience

### PR 08 · Resolve, install and recover applications

- [ ] Implement schema validation, publisher onboarding, branch resolution and signed dependency locks. Use the same fixtures in Studio, CLI and CI. Test unknown required extensions, cycles, incompatible pins and identity collisions.
- [ ] Deliver portable and archive installs first. Add content, declarative components, add-ons and collections in separate reviews. Each kind needs ownership, permission, repair, rollback and uninstall tests before enabling it.
- [ ] Implement per-slot receipts and process leases, storage reservations, immutable object references, scoped cache cleanup, safe moves and verified import. Preserve user data. Recheck revocation and permissions under the commit lock.

**Exit** — install Atlas locally, update beside a running process, defer activation until exit, repair a changed binary and uninstall while keeping user data. Simulate a missing drive during move and a package that tries to overwrite another app.

### PR 09 · Connect Studio, Packages and Launch

- [ ] Add publisher CLI and Studio screens for init, validate, preview, build, test, publish, promote and withdraw. Build once and promote by digest. Keep signing credentials outside the project.
- [ ] Build the Packages tab with search, subscriptions, pins, updates and slots. Render bounded page components inside trusted Crane controls. Separate draft, viewed release, subscription and installed receipt in the data model.
- [ ] Route Launch through the installed receipt and a selected profile. Add focus, graceful stop, shortcuts and process tracking. Require review for changed permissions. Block execution from a draft or deep link.

**Exit** — publish a test beta, subscribe from the CLI, review it in the GUI and launch the stable installation. Editing Studio cannot alter its arguments. An unavailable page still provides safe local controls.

## Phase D · Deliver decentralized networks

### PR 10 · Support concurrent deliveries

- [x] Replace the single Peer holder with a bounded session registry. Preserve the old one-to-one route. Track one immutable offer with independent recipients, queues, approvals, progress and receipts. Reserve capacity for interactive sends. (engine/hub. The one-to-one Worker is unchanged. Each recipient still has its own Peer and tunnel, and the offer is enumerated once per recipient rather than once for all.)
- [ ] Negotiate resume capabilities. Bind reconnection to the same authorized recipient and inventory. For updated peers separate declining resume from deleting partials. Preserve existing consent on both ends. Clearly label destructive legacy behavior. (**Not done.** This changes the wire protocol and needs both ends. The hub does not yet surface or answer a resume prompt after a reconnect.)

**Exit** — send to 20 recipients with slow clients, declines, one crash and a sender restart. No payload reaches a declined recipient. Reconnect without duplicate publication or resetting unrelated transfers.

**Status** — Registry done 2026-12-20 (engine/hub, tests/hub_tests.cpp, 84 checks, 6 of 6 clean runs). With 20 loopback recipients: one declines, one answers late, one crashes, and 18 deliveries verify with receipts. The decliner's folder never receives the payload, and the slow client holds no one up. Active transfers never exceed the limit, and a person's own send runs while a fan-out is in flight. The journal holds one job per delivery and one outcome per recipient. A sender restart leaves recipients interrupted, with any published file whole and no duplicate jobs after a second restart. An unanswered offer is withdrawn after a timeout and re-queued behind others. **Not done:** resume after reconnect and the keep-partial negotiation (above), real-network slow links (clients are slow only because they answer late), and more than 20 recipients.

### PR 11 · Replicate network state without a central service

- [ ] Implement genesis, offline recovery root, one active admin, device credentials, checkpoint validation, epochs, replay handling and fork quarantine. Keep owner secrets out of ordinary replicas.
- [ ] Add saved hints, direct contact, opt-in LAN discovery, optional rendezvous and relay policy. Exchange bounded authenticated summaries, then missing signed records. Implement presence, member lists and signed announcement channels.

**Exit** — form a three-device network without a hosted directory, take the owner offline, restart peers and reconcile a partition. Test expired checkpoints, conflicting histories, wrong-network records and recovery with a replacement owner key.

### PR 12 · Ship admission, administration and catalogs

- [ ] Implement public self-enrollment under a signed standing rule, issuer-only atomic redemption for limited codes and pending approval for private requests. Add rotation, removal, device linking, abuse limits and audit history.
- [ ] Build Networks navigation, invite preview, member details, administration and scoped catalog references. Provide matching CLI commands. Check authority at every write. Handle absent Packages through the feature review route.

**Exit** — a reachable replica admits a public member while the owner is offline. No public code grants private or admin rights. Race 100 requests against the final private use, restore stale issuer state and test a revoked rule across a partition.

## Phase E · Combine features and qualify releases

### PR 13 · Combine GitHub and peer delivery

- [ ] Add authorized provider discovery, chunk reservations, integrity verification and source switching. Reuse PR 04 verification and PR 10 budgets. Intersect publisher, network, user and device restrictions at reservation and commit.
- [ ] Enable public seeding first with explicit consent. Add restricted scopes only after access-control review. Stop on revocation, network departure or consent withdrawal. Never use a public mirror to bypass a private restriction.

**Exit** — receive one artifact from both sources, lose each source in turn, reject a corrupt chunk, pause with zero providers and finish with one verified receipt. Removing membership mid-download stops private work while independently authorized public releases continue.

### PR 14 · Add the optional background host

- [ ] Reuse the profile engine for tray and headless operation. Separate close, quit, login startup, scheduling, presence, incoming offers and seeding preferences. Keep unattended first trust and private approvals disabled.
- [ ] Add metering and battery controls, quiet hours, redacted notifications, storage quotas, sleep recovery and volunteer seed configuration. Join the existing engine on GUI restart. Keep local control private.

**Exit** — a headless node with no admin credentials serves only permitted content. Sleep, logout, a locked credential store and a second GUI cannot bypass consent or duplicate jobs. Removing the host restores portable behavior.

### PR 15 · Qualify the combined release

- [ ] Convert every row of section 19 in [the decisions](docs/distribution/decisions.md) into a named integration test with a failure trace. Exercise stock, Packages-only, Networks-only, combined, publisher and headless profiles. Verify CLI and GUI observe the same jobs.
- [ ] Test current and previous supported versions together, unknown fields, unavailable modules and failed database migrations. Register each new capability with an owner, version, permission list, test fixtures and removal behavior.
- [ ] Run native installation, update, rollback, transfer, keyboard navigation, scaled layout and process tests per advertised platform. Review key custody, remote parsing, archive handling, IPC and restricted distribution before promotion. Document limitations and recovery steps.

**Exit** — publish only tested feature and platform combinations. On a failed rollout stop branch promotion, quarantine compromised digests and direct clients to a verified recovery generation. Never revert policy history to restore an application.

## Review checklist

From the repository root use the existing build driver for source changes. The CTest command alone checks already built binaries. Run the design models separately with their dependencies installed as described in the blueprint and decisions.

~~~text
python build.py
ctest --test-dir build/desktop -C Release --output-on-failure
cd build
python ../docs/distribution/render.py
node ../docs/distribution/test-design.js
node ../docs/distribution/test-network.js
python ../docs/distribution/test-invites.py
python ../docs/distribution/reference.py
python ../docs/distribution/check-package.py --test
cd ..
~~~

For each review record the changed interfaces, before and after state, supported targets, tests actually run, failure evidence and rollback steps. Update the source documents before regenerating HTML. Never treat a model test as a native release gate.

**Deferred beyond v1** — third-party executable providers, external installer execution, custom wizard runtime, shared mutable runtimes and unattended irreversible migrations. Require a separate capability contract, isolation review, compatibility fixtures and recovery tests before enabling each. No schedule estimate assumes those features are available.
